// SPDX-License-Identifier: GPL-3.0-or-later
// Real windows (#48): SDL3 windows drawn through SDL_GPU, screenshots, input and SDL's events. On Linux the tests use
// SDL's offscreen video driver unless SDL_VIDEO_DRIVER names another, so they need no display, only a Vulkan driver
// (Mesa's lavapipe in CI). Where SDL_GPU has no device, such as CI's macOS Intel runner, they are skipped, unless
// GNUBASE_REQUIRE_GPU=1 says this machine must have one. On Apple Silicon they run in .github/workflows/ui-macos.yml.
#include "elements.h"
#include "testutils/goldenimage.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/eventdisplay.h"
#include "ui/fonts.h"
#include "ui/gpurenderer.h"
#include "ui/pseudolocale.h"
#include "ui/rmlui.h"
#include "ui/sdlwindowsystem.h"
#include "ui/shell.h"
#include "ui/stringtable.h"
#include "ui/themes.h"
#include "ui/widgets.h"
#include "uiapp.h"

#include <RmlUi/Core/Box.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/SystemInterface.h>
#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace gnubase;
using std::chrono::milliseconds;

namespace
{
	using Color = std::array<uint8_t, 4>;
	constexpr Color g_black{0, 0, 0, 255};
	constexpr Color g_red{255, 0, 0, 255};
	constexpr Color g_green{0, 255, 0, 255};
	constexpr Color g_blue{0, 0, 255, 255};

	std::string document(const char* name)
	{
		return std::string(GNUBASE_TEST_DATA_DIR) + "/ui/" + name;
	}

	// SDL's video, the GPU renderer, RmlUi and the shell, made and destroyed in the app's order. Skips the test if
	// this machine has no SDL_GPU device.
	// GNUbase's bundled fonts (ui/fonts.h); RmlUi must be initialised.
	void loadFonts()
	{
		ui::Fonts(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "fonts").load();
	}

	struct Gpu
	{
		Gpu()
		{
			test::useTestDisplay();
			windows = std::make_unique<ui::SdlWindowSystem>();
			try
			{
				// Four samples per pixel, which every platform has, at the same positions: Mesa's rasterizers, which
				// made the golden images, have no two.
				renderer = std::make_unique<ui::GpuRenderer>(*windows, 4);
			}
			catch (const ui::GpuUnavailable& error)
			{
				test::gpuUnavailable(error);
			}
			test::keepVulkanDriversLoaded();
			rmlui = std::make_unique<ui::RmlUi>(*windows);
			shell = std::make_unique<ui::Shell>(*windows, *renderer);
		}

		~Gpu()
		{
			shell.reset();
			rmlui.reset();
			renderer.reset();
			windows.reset();
		}

		Gpu(const Gpu&) = delete;
		Gpu& operator=(const Gpu&) = delete;
		Gpu(Gpu&&) = delete;
		Gpu& operator=(Gpu&&) = delete;

		ui::Window& open(const char* name, int width = 400, int height = 300) const
		{
			ui::WindowSpec spec;
			spec.title = name;
			spec.size = {width, height};
			spec.hidden = true; // tests don't flash windows on the desktop
			ui::Window& window = shell->open(spec);
			Rml::ElementDocument* loaded = window.context().LoadDocument(document(name));
			REQUIRE(loaded != nullptr);
			loaded->Show();
			window.requestRender();
			return window;
		}

		// A screenshot of the window; written to the test output folder for a look when a check fails.
		ui::Image screenshot(const ui::Window& window, const std::string& name) const
		{
			const std::optional<ui::Image> captured = shell->screenshot(window.id());
			REQUIRE(captured.has_value());
			const ui::Image image = captured.value_or(ui::Image{});
			const std::filesystem::path folder = test::outputDirectory() / "ui";
			std::filesystem::create_directories(folder);
			CHECK(ui::writePng(image, folder / (name + ".png")));
			return image;
		}

		std::unique_ptr<ui::SdlWindowSystem> windows;
		std::unique_ptr<ui::GpuRenderer> renderer;
		std::unique_ptr<ui::RmlUi> rmlui;
		std::unique_ptr<ui::Shell> shell;
	};

	bool near(const Color& actual, const Color& expected)
	{
		for (size_t i = 0; i < actual.size(); ++i)
			if (std::abs(static_cast<int>(actual[i]) - static_cast<int>(expected[i])) > 2)
				return false;
		return true;
	}

	// The pixel at (x, y) dp in the window, for a window with the given dp ratio.
	Color at(const ui::Image& image, float dpRatio, float x, float y)
	{
		const auto column = static_cast<int>(std::floor(x * dpRatio));
		const auto row = static_cast<int>(std::floor(y * dpRatio));
		REQUIRE(column < image.width);
		REQUIRE(row < image.height);
		return image.pixel(column, row);
	}

	void push(SDL_Event event)
	{
		REQUIRE(SDL_PushEvent(&event));
	}

	// An SDL event of the given type for the window, without data.
	SDL_Event windowEvent(Uint32 type, const ui::Window& window)
	{
		SDL_Event event{};
		event.type = type;
		event.window.windowID = window.id();
		return event;
	}

	// SDL reports positions in window coordinates, which are points on a Retina display.
	float toWindowCoordinates(const ui::Window& window, float pixels)
	{
		return pixels / SDL_GetWindowPixelDensity(ui::SdlWindowSystem::sdlWindow(window.id()));
	}

	// An event parameter of the type it was given, read without RmlUi's type conversion.
	template <typename T> T parameter(const Rml::Event& event, const char* name)
	{
		const Rml::Dictionary& parameters = event.GetParameters();
		const auto it = parameters.find(name);
		REQUIRE(it != parameters.end());
		return it->second.GetReference<T>();
	}

	struct DropListener final : Rml::EventListener
	{
		void ProcessEvent(Rml::Event& event) override
		{
			target = event.GetTargetElement()->GetId();
			files = parameter<Rml::String>(event, "files");
		}

		std::string target;
		std::string files;
	};

	// A rectangle of the image.
	ui::Image crop(const ui::Image& image, int x, int y, int width, int height)
	{
		REQUIRE(x >= 0);
		REQUIRE(y >= 0);
		REQUIRE(image.width >= x + width);
		REQUIRE(image.height >= y + height);
		ui::Image cropped{width, height, {}};
		for (int row = y; row < y + height; ++row)
		{
			const auto begin =
				image.pixels.begin() + (((static_cast<ptrdiff_t>(row) * image.width) + x) * static_cast<ptrdiff_t>(4));
			cropped.pixels.insert(cropped.pixels.end(), begin, begin + (static_cast<ptrdiff_t>(width) * 4));
		}
		return cropped;
	}

	Rml::ElementFormControlInput& field(const ui::Window& window, const char* id)
	{
		auto* input = dynamic_cast<Rml::ElementFormControlInput*>(window.context().GetDocument(0)->GetElementById(id));
		REQUIRE(input != nullptr);
		return *input;
	}
}

TEST_CASE("windows draw their RmlUi documents through SDL_GPU at their dp ratio", "[ui]")
{
	Gpu gpu;
	const ui::Window& window = gpu.open("boxes.rml");
	gpu.shell->step(milliseconds(0));
	CHECK(window.frames() == 1);
	CHECK(gpu.renderer->msaaSamples() == 4); // as the tests ask for
	INFO("SDL_GPU " << gpu.renderer->driver() << " with " << gpu.renderer->msaaSamples() << "x MSAA on SDL's "
					<< ui::SdlWindowSystem::driver() << " video driver");

	for (const float uiScale : {1.0F, 2.0F})
	{
		gpu.shell->setUiScale(uiScale);
		const float ratio = window.dpRatio();
		INFO("dp ratio " << ratio);
		const ui::Image image = gpu.screenshot(window, "boxes-" + std::to_string(static_cast<int>(uiScale)) + "x");
		CHECK(image.width == window.pixelSize().width);
		CHECK(image.height == window.pixelSize().height);
		// The box covers 10 to 110 dp across and 20 to 70 dp down, sharp to the pixel at every ratio.
		CHECK(near(at(image, ratio, 60.0F, 45.0F), g_red));
		CHECK(near(at(image, ratio, 10.0F, 20.0F), g_red));
		CHECK(near(image.pixel(int(std::floor(110.0F * ratio)) - 1, int(std::floor(70.0F * ratio)) - 1), g_red));
		CHECK(near(image.pixel(int(std::floor(10.0F * ratio)) - 1, int(std::floor(45.0F * ratio))), g_black));
		CHECK(near(at(image, ratio, 110.0F, 45.0F), g_black));
		CHECK(near(at(image, ratio, 60.0F, 70.0F), g_black));
		CHECK(near(at(image, ratio, 180.0F, 120.0F), g_black));
	}
}

TEST_CASE("a sample document looks the same on every platform", "[ui]")
{
	Gpu gpu;
	loadFonts();
	const ui::Window& window = gpu.open("sample.rml", 640, 480);
	INFO("SDL_GPU " << gpu.renderer->driver() << " with " << gpu.renderer->msaaSamples() << "x MSAA on SDL's "
					<< ui::SdlWindowSystem::driver() << " video driver");
	const float monitorScale = window.dpRatio() / gpu.shell->uiScale();
	for (const int ratio : {1, 2})
	{
		// The same dp ratio gives the same pixels, whatever the monitor's scale.
		gpu.shell->setUiScale(static_cast<float>(ratio) / monitorScale);
		const std::string name = "sample-" + std::to_string(ratio) + "x";
		const ui::Image image = crop(gpu.screenshot(window, name), 0, 0, 320 * ratio, 240 * ratio);
		// GPUs may round a few edge pixels differently: one in 500 may differ by more than 8 of 255.
		const test::ImageDiff diff = test::compareWithGolden("ui/" + name, image, {8, image.pixels.size() / 4 / 500});
		INFO(diff.report);
		CHECK(diff.equal);
	}
}

TEST_CASE("GNUbase's fonts look the same on every platform", "[ui]")
{
	Gpu gpu;
	loadFonts();
	const ui::Window& window = gpu.open("fonts.rml", 720, 500);
	Rml::Element* pseudo = window.context().GetDocument(0)->GetElementById("pseudo");
	REQUIRE(pseudo != nullptr);
	pseudo->SetInnerRML(ui::pseudoLocalize("Open Project… Save As…"));
	const float monitorScale = window.dpRatio() / gpu.shell->uiScale();
	for (const int ratio : {1, 2})
	{
		// FreeType renders the glyphs at each dp ratio's pixel size, built from the same sources everywhere.
		gpu.shell->setUiScale(static_cast<float>(ratio) / monitorScale);
		const std::string name = "fonts-" + std::to_string(ratio) + "x";
		const ui::Image image = crop(gpu.screenshot(window, name), 0, 0, 360 * ratio, 250 * ratio);
		const test::ImageDiff diff = test::compareWithGolden("ui/" + name, image, {8, image.pixels.size() / 4 / 500});
		INFO(diff.report);
		CHECK(diff.equal);
	}
}

TEST_CASE("icons are sharp at 100 %, 150 % and 200 % UI scale, in the colors image-color gives them", "[ui]")
{
	Gpu gpu;
	const ui::Window& window = gpu.open("icons.rml", 760, 424);
	Rml::Element* tinted = window.context().GetDocument(0)->GetElementById("tinted");
	REQUIRE(tinted != nullptr);
	const float monitorScale = window.dpRatio() / gpu.shell->uiScale();
	for (const int percent : {100, 150, 200})
	{
		// LunaSVG rasterizes each graphic at its pixel size at this scale, the same everywhere; the GPU draws the
		// rasters pixel for pixel.
		const float ratio = static_cast<float>(percent) / 100.0F;
		gpu.shell->setUiScale(ratio / monitorScale);
		const std::string name = "icons-" + std::to_string(percent);
		const ui::Image image = crop(
			gpu.screenshot(window, name), 0, 0, static_cast<int>(380.0F * ratio), static_cast<int>(212.0F * ratio));
		const test::ImageDiff diff = test::compareWithGolden("ui/" + name, image, {8, image.pixels.size() / 4 / 500});
		INFO(diff.report);
		CHECK(diff.equal);

		// The solid middle of the stop icon is exactly its image-color.
		const Rml::Vector2f middle =
			tinted->GetAbsoluteOffset(Rml::BoxArea::Content) + (tinted->GetBox().GetSize() / 2);
		CHECK(near(image.pixel(static_cast<int>(middle.x), static_cast<int>(middle.y)), Color{0x10, 0xdf, 0xf2, 255}));
	}
}

TEST_CASE("every theme looks the same on every platform, and switches without loading documents again", "[ui]")
{
	Gpu gpu;
	loadFonts();
	const ui::Themes themes(std::filesystem::path(GNUBASE_RESOURCES_DIR));
	gpu.shell->setTheme(ui::g_defaultTheme);
	// Small enough for SDL's offscreen display (1024 x 768) and CI's macOS screen, which shrinks taller windows.
	const ui::Window& window = gpu.open("widgets.rml", 1024, 640);
	Rml::ElementDocument* document = window.context().GetDocument(0);
	REQUIRE(document != nullptr);
	// The states the mouse and the keyboard would cause. The text field shows its focus without a blinking caret.
	for (const char* id : {"hovered", "list-hovered", "menu-hovered"})
	{
		Rml::Element* element = document->GetElementById(id);
		REQUIRE(element != nullptr);
		element->SetPseudoClass("hover", true);
	}
	Rml::Element* focused = document->GetElementById("focused");
	REQUIRE(focused != nullptr);
	focused->SetPseudoClass("focus", true);

	const float monitorScale = window.dpRatio() / gpu.shell->uiScale();
	gpu.shell->setUiScale(1.0F / monitorScale);
	// The page, 560 x 360 dp, or as much of it as the window shows.
	const auto compare = [&](const std::string& name, int ratio)
	{
		const ui::Image image =
			crop(gpu.screenshot(window, name), 0, 0, std::min(560 * ratio, 1024), std::min(360 * ratio, 640));
		const test::ImageDiff diff = test::compareWithGolden("ui/" + name, image, {8, image.pixels.size() / 4 / 500});
		INFO(diff.report);
		CHECK(diff.equal);
		return image;
	};
	std::optional<ui::Image> first;
	for (const std::string& theme : test::themes(GNUBASE_RESOURCES_DIR))
	{
		INFO("theme " << theme);
		gpu.shell->setTheme(theme);
		CHECK(window.context().GetDocument(0) == document);
		const ui::Image image = compare("theme-" + theme, 1);
		if (theme == ui::g_defaultTheme)
			first = image;
	}

	// Back to the default theme: the same pixels as before.
	gpu.shell->setTheme(ui::g_defaultTheme);
	const ui::Image again = crop(gpu.screenshot(window, "theme-gnubase-again"), 0, 0, 560, 360);
	const test::ImageDiff same = test::compareImages(again, first.value_or(ui::Image{}), {0});
	INFO(same.report);
	CHECK(same.equal);

	// At dp ratio 2 the skins are rasterized at twice their size; their corners stay sharp. The window shows 512 x 320
	// dp of the page.
	gpu.shell->setUiScale(2.0F / monitorScale);
	compare("theme-gnubase-2x", 2);
}

TEST_CASE(
	"every theme draws the focus ring over the skins of focused widgets, also those filled with the accent", "[ui]")
{
	Gpu gpu;
	loadFonts();
	const ui::StringTable strings(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json");
	ui::registerWidgets(*gpu.rmlui, strings); // the knob, fader, slider, value field and list view
	const ui::Themes themes(std::filesystem::path(GNUBASE_RESOURCES_DIR));
	const ui::Window& window = gpu.open("focusable.rml", 1024, 640);
	gpu.shell->setUiScale(gpu.shell->uiScale() / window.dpRatio()); // one pixel per dp
	Rml::ElementDocument* document = window.context().GetDocument(0);
	REQUIRE(document != nullptr);
	std::vector<Rml::Element*> widgets;
	for (const char* id : {"plain", "primary", "checked", "checkbox-on", "radio-on", "mute", "solo", "record",
			 "monitor", "knob", "fader", "slider", "range", "valuefield", "listview"})
	{
		widgets.push_back(document->GetElementById(id));
		REQUIRE(widgets.back() != nullptr);
	}

	const auto distance = [](const Color& a, const Color& b)
	{
		int largest = 0;
		for (size_t i = 0; i < 3; ++i)
			largest = std::max(largest, std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
		return largest;
	};
	// How well the focus ring stands out from the widget's skin: in the outer 4 dp at the middle of its top and left
	// edges, the pixels the focus changed, compared with the skin 5 dp inside its top left corner, away from a label in
	// the middle. 0 if the focus changed nothing, or only in the skin's own color, as a ring in the accent color on a
	// skin filled with it. Knobs, faders and sliders get the ring alone, around them, and are thin or round: their ring
	// is compared with the page beside them.
	const auto standsOut = [&distance](const ui::Image& before, const ui::Image& after, Rml::Element& widget)
	{
		const std::array<std::string, 4> ringAlone = {"knob", "fader", "slider", "range"};
		const bool alone = std::find(ringAlone.begin(), ringAlone.end(), widget.GetId()) != ringAlone.end();
		const Rml::Vector2f offset = widget.GetAbsoluteOffset(Rml::BoxArea::Padding);
		const Rml::Vector2f middle = offset + (widget.GetBox().GetSize(Rml::BoxArea::Padding) / 2);
		const auto pixel = [](const ui::Image& image, float x, float y)
		{ return image.pixel(static_cast<int>(x), static_cast<int>(y)); };
		const Color skin =
			alone ? pixel(before, offset.x - 4.0F, offset.y - 4.0F) : pixel(before, offset.x + 5.0F, offset.y + 5.0F);
		int largest = 0;
		for (int edge = 0; edge < 4; ++edge)
		{
			const auto depth = static_cast<float>(edge);
			const std::array<std::array<float, 2>, 2> edges{
				{{middle.x, offset.y + depth}, {offset.x + depth, middle.y}}};
			for (const auto& [x, y] : edges)
				if (distance(pixel(before, x, y), pixel(after, x, y)) > 16)
					largest = std::max(largest, distance(pixel(after, x, y), skin));
		}
		return largest;
	};
	for (const std::string& theme : test::themes(GNUBASE_RESOURCES_DIR))
	{
		INFO("theme " << theme);
		gpu.shell->setTheme(theme);
		const ui::Image before = gpu.screenshot(window, "focus-" + theme + "-before");
		for (Rml::Element* widget : widgets)
			widget->SetPseudoClass("focus-visible", true);
		const ui::Image after = gpu.screenshot(window, "focus-" + theme);
		for (Rml::Element* widget : widgets)
		{
			INFO("widget " << widget->GetId());
			CHECK(standsOut(before, after, *widget) >= 64);
			widget->SetPseudoClass("focus-visible", false);
		}
	}
}

TEST_CASE("another thread wakes SDL's event loop while it waits", "[ui]")
{
#ifdef __linux__
	test::useTestDisplay();
#endif
	ui::SdlWindowSystem windows;
	const auto started = std::chrono::steady_clock::now();
	std::thread engine(
		[&]
		{
			std::this_thread::sleep_for(milliseconds(50));
			windows.wake();
		});
	// Events from earlier tests may come first.
	std::optional<ui::WindowEvent> event;
	do
		event = windows.nextEvent(std::chrono::seconds(10));
	while (event && event->kind != ui::WindowEventKind::Wake);
	engine.join();
	REQUIRE(event.has_value());
	CHECK(event.value_or(ui::WindowEvent{ui::WindowEventKind::Quit}).kind == ui::WindowEventKind::Wake);
	CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
}

TEST_CASE("a change of a monitor's usable area, as when the taskbar moves, reaches the shell", "[ui]")
{
#ifdef __linux__
	test::useTestDisplay();
#endif
	ui::SdlWindowSystem windows;
	SDL_Event usable{};
	usable.type = SDL_EVENT_DISPLAY_USABLE_BOUNDS_CHANGED;
	usable.display.displayID = SDL_GetPrimaryDisplay();
	push(usable);
	// Events from earlier tests may come first.
	std::optional<ui::WindowEvent> event;
	do
		event = windows.nextEvent(std::chrono::seconds(1));
	while (event && event->kind != ui::WindowEventKind::DisplaysChanged);
	REQUIRE(event.has_value());
	CHECK(event.value_or(ui::WindowEvent{ui::WindowEventKind::Quit}).kind == ui::WindowEventKind::DisplaysChanged);
}

TEST_CASE("effects at a window's edges draw as in a context of the window's size", "[ui]")
{
	// A context can be larger than the frame it draws, e.g. for a frame while its window shrinks. A box shadow wider
	// than the frame then comes out as with a context of the frame's size, and a blur outside the frame draws nothing.
	// Each drawing has its own RmlUi, which would otherwise share the shadow's texture between the two.
	const auto draw = [](bool larger)
	{
		const Gpu gpu;
		const ui::Window& window = gpu.open("edges.rml", 200, 150);
		const ui::Size pixels = window.pixelSize();
		if (larger)
			window.context().SetDimensions({pixels.width + 100, pixels.height + 100});
		return gpu.screenshot(window, larger ? "edges-larger" : "edges");
	};
	const ui::Image expected = draw(false);
	const test::ImageDiff diff = test::compareImages(draw(true), expected, {2});
	INFO(diff.report);
	CHECK(diff.equal);
}

TEST_CASE("RmlUi's effects look as RmlUi's OpenGL 3 renderer draws them", "[ui]")
{
	// The render spike's features document (#47): one tile per thing a renderer draws. Each tile is compared with what
	// RmlUi's OpenGL 3 renderer drew in it (tests/golden/ui/effects, made with
	// spikes/render-backend/reference-tiles.py).
	Gpu gpu;
	spike::registerElements();
	ui::WindowSpec spec;
	spec.title = "features";
	spec.size = {960, 640}; // SDL's offscreen video driver has a 1024x768 monitor, which the shell fits windows into
	spec.hidden = true;
	const ui::Window& window = gpu.shell->open(spec);
	Rml::ElementDocument* document = window.context().LoadDocument(GNUBASE_SPIKE_DOCUMENTS "/features.rml");
	REQUIRE(document != nullptr);
	document->Show();
	Rml::Element* grid = document->GetChild(0);
	REQUIRE(grid != nullptr);
	const std::array<const char*, 12> tiles{"shapes", "linear", "radial", "shadow", "blur", "drop", "clip", "mask",
		"transform", "meters", "waveform", "waveform-image"};
	REQUIRE(grid->GetNumChildren() == static_cast<int>(tiles.size()));
	INFO("SDL_GPU " << gpu.renderer->driver() << " with " << gpu.renderer->msaaSamples() << "x MSAA on SDL's "
					<< ui::SdlWindowSystem::driver() << " video driver");

	const float monitorScale = window.dpRatio() / gpu.shell->uiScale();
	for (const int ratio : {1, 2})
	{
		gpu.shell->setUiScale(static_cast<float>(ratio) / monitorScale);
		for (size_t i = 0; i < tiles.size(); ++i)
		{
			// One tile at a time, as far from the window's top left, modulo 64 pixels, as in the references: four
			// columns 216 dp apart, rows 146 dp apart. Blurs downscale in steps that round to even pixels, so their
			// pixels depend on where they are, modulo a power of two.
			for (size_t other = 0; other < tiles.size(); ++other)
				grid->GetChild(static_cast<int>(other))->SetProperty("display", other == i ? "block" : "none");
			const int column = static_cast<int>(i % 4);
			const int row = static_cast<int>(i / 4);
			const int shiftX = ((ratio * 216 * column) % 64) / ratio; // dp beyond the first tile's place
			const int shiftY = ((ratio * 146 * row) % 64) / ratio;
			Rml::Element* tile = grid->GetChild(static_cast<int>(i));
			tile->SetProperty("margin-left", std::to_string(8 + shiftX) + "dp");
			tile->SetProperty("margin-top", std::to_string(8 + shiftY) + "dp");

			const std::string name = std::string(tiles.at(i)) + "-" + std::to_string(ratio) + "x";
			const ui::Image image = gpu.screenshot(window, "features-" + name);
			const Rml::Vector2f offset = tile->GetAbsoluteOffset(Rml::BoxArea::Border);
			const Rml::Vector2f size = tile->GetBox().GetSize(Rml::BoxArea::Border);
			const ui::Image actual =
				crop(image, static_cast<int>(std::lround(offset.x)), static_cast<int>(std::lround(offset.y)),
					static_cast<int>(std::lround(size.x)), static_cast<int>(std::lround(size.y)));
			// Averaged over 3x3 pixels within 16 of 255, and one pixel in 500 beyond that: OpenGL draws bottom-up, so
			// its multisampling covers edges with mirrored sample positions, and GPUs round blends a little
			// differently.
			const test::ImageDiff diff =
				test::compareWithGolden("ui/effects/" + name, actual, {16, actual.pixels.size() / 4 / 500, 1});
			INFO(name << ": " << diff.report);
			CHECK(diff.equal);
			tile->RemoveProperty("margin-left");
			tile->RemoveProperty("margin-top");
		}
	}
}

TEST_CASE("canvas elements draw their data where the view puts it, clipped to their box, at any dp ratio", "[ui]")
{
	Gpu gpu;
	loadFonts();
	const ui::Window& window = gpu.open("canvas.rml", 960, 480); // 410 by 200 dp at dp ratio 2
	Rml::ElementDocument& document = *window.context().GetDocument(0);
	auto* lanes = dynamic_cast<ui::EventLanes*>(document.GetElementById("lanes"));
	auto* wave = dynamic_cast<ui::Waveform*>(document.GetElementById("wave"));
	auto* curve = dynamic_cast<ui::Curve*>(document.GetElementById("curve"));
	REQUIRE(lanes != nullptr);
	REQUIRE(wave != nullptr);
	REQUIRE(curve != nullptr);
	// Two lanes of 50 dp: an event from 100 to 200 dp; one from -50 to 50 dp and one from 380 to 450 dp, which the
	// element's box cuts off.
	lanes->setLanes({{50.0F, {{1000.0, 1000.0}}}, {50.0F, {{-500.0, 1000.0}, {3800.0, 700.0}}}});
	// Full scale for 200 dp, then silence.
	ui::PeakColumns peaks;
	for (int i = 0; i < 400; ++i)
	{
		peaks.low.push_back(static_cast<int16_t>(i < 200 ? -32767 : 0));
		peaks.high.push_back(static_cast<int16_t>(i < 200 ? 32767 : 0));
	}
	wave->setPeaks({0.0, 4000.0}, {peaks});
	// A ramp from the bottom to the top at 200 dp, which holds until 300 dp, then half way up.
	curve->setPoints({{0.0, 0.0, engine::AutomationShape::Linear, 0.0},
		{2000.0, 1.0, engine::AutomationShape::Step, 0.0}, {3000.0, 0.5, engine::AutomationShape::Linear, 0.0}});
	const auto lit = [](const Color& color) { return color[0] > 128 || color[1] > 128 || color[2] > 128; };
	constexpr Color yellow{255, 255, 0, 255};

	const float monitorScale = window.dpRatio() / gpu.shell->uiScale();
	for (const int ratio : {1, 2})
	{
		gpu.shell->setUiScale(static_cast<float>(ratio) / monitorScale);
		const auto r = static_cast<float>(ratio);
		INFO("dp ratio " << ratio);
		lanes->SetAttribute("start", "0");
		ui::Image image = gpu.screenshot(window, "canvas-" + std::to_string(ratio) + "x");

		// Ruler: labels of at least four digits' width apart, so a major tick every 500 units (50 dp) reaching to
		// the top, with a label right of it, and minor ticks every 10 dp at the bottom.
		CHECK(near(at(image, r, 50.0F, 5.0F), yellow));
		CHECK(near(at(image, r, 40.0F, 18.0F), yellow));
		CHECK(near(at(image, r, 45.0F, 18.0F), g_black));
		CHECK(near(at(image, r, 40.0F, 5.0F), g_black));
		bool label = false;
		for (int x = 51 * ratio; x < 75 * ratio; ++x) // pixels
			for (int y = 0; y < 15 * ratio; ++y)
				label = label || lit(image.pixel(x, y));
		CHECK(label);

		// Event lanes: fills inside 2 dp outlines, but no outline where the box cuts an event off.
		CHECK(near(at(image, r, 150.0F, 45.0F), g_red));
		CHECK(near(at(image, r, 101.0F, 45.0F), g_blue));
		CHECK(near(at(image, r, 99.0F, 45.0F), g_black));
		CHECK(near(at(image, r, 150.0F, 21.0F), g_blue));
		CHECK(near(at(image, r, 25.0F, 95.0F), g_red));
		CHECK(near(at(image, r, 0.0F, 95.0F), g_red));
		CHECK(near(at(image, r, 390.0F, 95.0F), g_red));
		CHECK(near(at(image, r, 399.0F, 95.0F), g_red));
		CHECK(near(at(image, r, 405.0F, 95.0F), g_black));

		// Waveform: full scale from edge to edge, silence a line in the middle.
		CHECK(near(at(image, r, 100.0F, 121.0F), g_green));
		CHECK(near(at(image, r, 100.0F, 159.0F), g_green));
		CHECK(near(at(image, r, 300.0F, 140.0F), g_green));
		CHECK(near(at(image, r, 300.0F, 135.0F), g_black));

		// Curve: half way up the ramp at 100 dp, at the top until 300 dp, then half way up.
		CHECK(lit(at(image, r, 100.0F, 180.0F)));
		CHECK(near(at(image, r, 100.0F, 170.0F), g_black));
		CHECK(lit(at(image, r, 250.0F, 161.0F)));
		CHECK(near(at(image, r, 250.0F, 180.0F), g_black));
		CHECK(lit(at(image, r, 300.0F, 170.0F)));
		CHECK(lit(at(image, r, 350.0F, 180.0F)));

		// Scrolled by 100 dp, the first event starts at the left edge.
		lanes->SetAttribute("start", "1000");
		image = gpu.screenshot(window, "canvas-scrolled-" + std::to_string(ratio) + "x");
		CHECK(near(at(image, r, 50.0F, 45.0F), g_red));
		CHECK(near(at(image, r, 150.0F, 45.0F), g_black));
	}
}

TEST_CASE("each window draws its own document, and closing one leaves the other", "[ui]")
{
	Gpu gpu;
	ui::Window& boxes = gpu.open("boxes.rml");
	const ui::Window& other = gpu.open("other.rml", 300, 200);
	const ui::WindowId otherId = other.id();
	gpu.shell->step(milliseconds(0));
	CHECK(boxes.frames() == 1);
	CHECK(other.frames() == 1);

	ui::Image image = gpu.screenshot(other, "other");
	CHECK(near(at(image, other.dpRatio(), 120.0F, 30.0F), g_blue));
	CHECK(near(at(image, other.dpRatio(), 60.0F, 45.0F), g_black));
	image = gpu.screenshot(boxes, "boxes");
	CHECK(near(at(image, boxes.dpRatio(), 60.0F, 45.0F), g_red));
	CHECK(near(at(image, boxes.dpRatio(), 120.0F, 30.0F), g_black));

	SDL_Event close{};
	close.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
	close.window.windowID = otherId;
	push(close);
	gpu.shell->step(milliseconds(0));
	CHECK(gpu.shell->find(otherId) == nullptr);
	CHECK(ui::SdlWindowSystem::sdlWindow(otherId) == nullptr);
	REQUIRE(gpu.shell->running());

	boxes.requestRender();
	gpu.shell->step(milliseconds(0));
	CHECK(boxes.frames() == 2);
	image = gpu.screenshot(boxes, "boxes-after-close");
	CHECK(near(at(image, boxes.dpRatio(), 60.0F, 45.0F), g_red));
}

TEST_CASE("mouse input reaches the document of the window it happened in", "[ui]")
{
	Gpu gpu;
	const ui::Window& window = gpu.open("boxes.rml");
	gpu.shell->step(milliseconds(0));
	CHECK(near(at(gpu.screenshot(window, "hover-before"), window.dpRatio(), 60.0F, 45.0F), g_red));

	// SDL reports the mouse in window coordinates; the window may have more pixels than that.
	const ui::Rect bounds = gpu.windows->bounds(window.id());
	const float pixelsPerUnit = static_cast<float>(window.pixelSize().width) / static_cast<float>(bounds.width);
	SDL_Event motion{};
	motion.type = SDL_EVENT_MOUSE_MOTION;
	motion.motion.windowID = window.id();
	motion.motion.x = 60.0F * window.dpRatio() / pixelsPerUnit;
	motion.motion.y = 45.0F * window.dpRatio() / pixelsPerUnit;
	push(motion);
	const uint64_t frames = window.frames();
	gpu.shell->step(milliseconds(0));
	CHECK(window.frames() == frames + 1);
	CHECK(near(at(gpu.screenshot(window, "hover-after"), window.dpRatio(), 60.0F, 45.0F), g_green));
}

TEST_CASE("the click that gives a window the focus acts once, on what is under it", "[ui]")
{
	struct Counter final : Rml::EventListener
	{
		void ProcessEvent(Rml::Event& event) override
		{
			++count;
			x = event.GetParameter("mouse_x", 0.0F);
		}
		int count = 0;
		float x = 0.0F;
	};

	Gpu gpu;
	// SDL throws that click away unless it is told not to.
	CHECK(SDL_GetHintBoolean(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, false));
	const ui::Window& window = gpu.open("boxes.rml");
	gpu.shell->step(milliseconds(0));
	Counter pressed;
	Counter clicked;
	Rml::Element* box = window.context().GetDocument(0)->GetElementById("box");
	box->AddEventListener(Rml::EventId::Mousedown, &pressed);
	box->AddEventListener(Rml::EventId::Click, &clicked);

	// The mouse was last seen outside the box, before another window had the focus. The click brings its own position.
	SDL_Event motion = windowEvent(SDL_EVENT_MOUSE_MOTION, window);
	motion.motion.x = toWindowCoordinates(window, 200.0F * window.dpRatio());
	motion.motion.y = toWindowCoordinates(window, 100.0F * window.dpRatio());
	push(motion);
	push(windowEvent(SDL_EVENT_WINDOW_FOCUS_LOST, window));
	push(windowEvent(SDL_EVENT_WINDOW_FOCUS_GAINED, window));
	for (const Uint32 type : {SDL_EVENT_MOUSE_BUTTON_DOWN, SDL_EVENT_MOUSE_BUTTON_UP})
	{
		SDL_Event button = windowEvent(type, window);
		button.button.button = SDL_BUTTON_LEFT;
		button.button.down = type == SDL_EVENT_MOUSE_BUTTON_DOWN;
		button.button.x = toWindowCoordinates(window, 60.0F * window.dpRatio());
		button.button.y = toWindowCoordinates(window, 45.0F * window.dpRatio());
		push(button);
	}
	gpu.shell->step(milliseconds(0));
	CHECK(pressed.count == 1);
	CHECK(std::abs(pressed.x - (60.0F * window.dpRatio())) <= 1.0F); // where a drag starts
	CHECK(clicked.count == 1);
	box->RemoveEventListener(Rml::EventId::Mousedown, &pressed);
	box->RemoveEventListener(Rml::EventId::Click, &clicked);
}

TEST_CASE("a wheel turned across scrolls the project window across, also with Shift as macOS turns it", "[ui]")
{
	test::UiApp app({1024, 600});
	ui::EventDisplay& display = app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().move(std::nullopt, {".event-area", 0, std::nullopt});
	const auto wheel = [&app](float x, float y)
	{
		SDL_Event event{};
		event.type = SDL_EVENT_MOUSE_WHEEL;
		event.wheel.windowID = app.main().id();
		event.wheel.x = x;
		event.wheel.y = y;
		REQUIRE(SDL_PushEvent(&event));
	};
	const double start = display.view().start;
	wheel(2.0F, 0.0F);
	REQUIRE(app.waitUntil([&] { return display.view().start > start; }));
	const double step = (display.view().start - start) / 2.0;
	wheel(-1.0F, 0.0F);
	CHECK(app.waitUntil([&] { return std::abs(display.view().start - start - step) < step / 100.0; }));
	const SDL_Keymod modifiers = SDL_GetModState();
	SDL_SetModState(SDL_KMOD_LSHIFT);
	wheel(1.0F, 0.0F);
	const bool scrolled =
		app.waitUntil([&] { return std::abs(display.view().start - start - (2.0 * step)) < step / 100.0; });
	SDL_SetModState(modifiers);
	CHECK(scrolled);
}

TEST_CASE("UI automation takes screenshots of single elements and hovers over them", "[ui]")
{
	Gpu gpu;
	const ui::Window& window = gpu.open("boxes.rml");
	gpu.shell->step(milliseconds(0));
	ui::Automation automation(*gpu.shell);
	const ui::Target box{"#box", 0, std::nullopt};

	// The box is 100 by 50 dp; its screenshot has just its pixels.
	const ui::Image red = automation.screenshot(window.id(), box);
	CHECK(red.width == static_cast<int>(std::lround(100.0F * window.dpRatio())));
	CHECK(red.height == static_cast<int>(std::lround(50.0F * window.dpRatio())));
	CHECK(near(red.pixel(red.width / 2, red.height / 2), g_red));
	CHECK(near(red.pixel(2, 2), g_red));
	CHECK(near(red.pixel(red.width - 3, red.height - 3), g_red));

	CHECK(automation.move(window.id(), box).at("element").at("id") == "box");
	gpu.shell->step(milliseconds(0));
	const ui::Image green = automation.screenshot(window.id(), box);
	CHECK(near(green.pixel(green.width / 2, green.height / 2), g_green));
}

TEST_CASE("a button that UI automation holds is let go when the user's goes up in the window, also outside it", "[ui]")
{
	Gpu gpu;
	const ui::Window& window = gpu.open("boxes.rml");
	gpu.shell->step(milliseconds(0));
	ui::Automation automation(*gpu.shell);
	const auto held = [&automation] { return automation.windows().at("windows").at(0).at("heldButtons"); };
	const auto mouse = [&window](Uint32 type, Uint8 button)
	{
		SDL_Event event{};
		event.type = type;
		event.button.windowID = window.id();
		event.button.button = button;
		event.button.x = -20.0F; // outside the window, where RmlUi sends no mouseup
		event.button.y = -20.0F;
		push(event);
	};
	for (const ui::MouseButton button : {ui::MouseButton::Left, ui::MouseButton::Right})
		automation.press(std::nullopt, {"#box", 0, std::nullopt}, button);
	CHECK(held() == engine::Json::array({"left", "right"}));

	mouse(SDL_EVENT_MOUSE_BUTTON_UP, SDL_BUTTON_RIGHT);
	gpu.shell->step(milliseconds(0));
	CHECK(held() == engine::Json::array({"left"}));
	// Held by the user too, the left button goes up when the window loses the keyboard focus (#1191).
	mouse(SDL_EVENT_MOUSE_BUTTON_DOWN, SDL_BUTTON_LEFT);
	push(windowEvent(SDL_EVENT_WINDOW_FOCUS_LOST, window));
	gpu.shell->step(milliseconds(0));
	CHECK(held() == engine::Json::array());
}

TEST_CASE("closing the main window or a quit request ends the shell", "[ui]")
{
	Gpu gpu;
	const ui::WindowId main = gpu.open("boxes.rml").id();
	gpu.open("other.rml");
	gpu.shell->step(milliseconds(0));

	SECTION("closing the main window")
	{
		SDL_Event close{};
		close.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
		close.window.windowID = main;
		push(close);
	}
	SECTION("a quit request, as on Cmd+Q or SIGTERM")
	{
		SDL_Event quit{};
		quit.type = SDL_EVENT_QUIT;
		push(quit);
	}
	CHECK(gpu.shell->run() == 0);
	CHECK_FALSE(gpu.shell->running());
	CHECK(gpu.shell->windows().empty());
	CHECK(ui::SdlWindowSystem::sdlWindow(main) == nullptr);
}

TEST_CASE("files dropped on a window reach the element under the mouse", "[ui]")
{
	DropListener listener; // outlives the documents it listens to
	Gpu gpu;
	const ui::Window& window = gpu.open("drop.rml");
	gpu.shell->step(milliseconds(0));
	window.context().GetDocument(0)->AddEventListener(ui::g_fileDropEvent, &listener);

	// SDL reports a drop as its beginning, one event per file, and its end.
	const float x = toWindowCoordinates(window, 150.0F * window.dpRatio());
	const float y = toWindowCoordinates(window, 20.0F * window.dpRatio());
	push(windowEvent(SDL_EVENT_DROP_BEGIN, window));
	for (const char* file : {"/music/kick.wav", "/music/snare.flac"})
	{
		SDL_Event drop{};
		drop.type = SDL_EVENT_DROP_FILE;
		drop.drop.windowID = window.id();
		drop.drop.x = x;
		drop.drop.y = y;
		drop.drop.data = file;
		push(drop);
	}
	SDL_Event complete{};
	complete.type = SDL_EVENT_DROP_COMPLETE;
	complete.drop.windowID = window.id();
	complete.drop.x = x;
	complete.drop.y = y;
	push(complete);
	gpu.shell->step(milliseconds(0));
	CHECK(listener.target == "right");
	CHECK(listener.files == "/music/kick.wav\n/music/snare.flac");
}

TEST_CASE("a text field turns SDL's text input and IME on for its window", "[ui]")
{
	Gpu gpu;
	const ui::Window& window = gpu.open("input.rml");
	const ui::Window& other = gpu.open("input.rml");
	gpu.shell->step(milliseconds(0));
	SDL_Window* sdl = ui::SdlWindowSystem::sdlWindow(window.id());
	CHECK_FALSE(SDL_TextInputActive(sdl));

	Rml::ElementFormControlInput& name = field(window, "name");
	name.SetValue("");
	name.Focus();
	CHECK(SDL_TextInputActive(sdl));
	CHECK_FALSE(SDL_TextInputActive(ui::SdlWindowSystem::sdlWindow(other.id())));

	SDL_Event typed{};
	typed.type = SDL_EVENT_TEXT_INPUT;
	typed.text.windowID = window.id();
	typed.text.text = "ab";
	push(typed);
	gpu.shell->step(milliseconds(0));
	CHECK(name.GetValue() == "ab");

	// An input method composes text before the user commits it.
	SDL_Event editing{};
	editing.type = SDL_EVENT_TEXT_EDITING;
	editing.edit.windowID = window.id();
	editing.edit.text = "ka";
	editing.edit.start = 2;
	editing.edit.length = 0;
	push(editing);
	gpu.shell->step(milliseconds(0));
	CHECK(name.GetValue() == "abka");
	editing.edit.text = "";
	editing.edit.start = 0;
	push(editing);
	typed.text.text = "x";
	push(typed);
	gpu.shell->step(milliseconds(0));
	CHECK(name.GetValue() == "abx");

	name.Blur();
	CHECK_FALSE(SDL_TextInputActive(sdl));

	// Automation types only while SDL's text input is on, as the user does.
	ui::Automation automation(*gpu.shell);
	CHECK_THROWS_AS(automation.text(window.id(), "y"), std::runtime_error);
	CHECK(name.GetValue() == "abx");
	name.Focus();
	automation.text(window.id(), "y");
	CHECK(name.GetValue() == "abxy");

	// A focused field that stops being one without losing the focus turns the text input off too.
	name.SetAttribute("type", "button");
	CHECK(!SDL_TextInputActive(sdl));
	CHECK_THROWS_AS(automation.text(window.id(), "z"), std::runtime_error);
}

TEST_CASE("a dialog that closes while its text field has the focus turns SDL's text input off", "[ui]")
{
	Gpu gpu;
	ui::Window& window = gpu.open("input.rml");
	gpu.shell->step(milliseconds(0));
	SDL_Window* sdl = ui::SdlWindowSystem::sdlWindow(window.id());
	Rml::ElementDocument* dialog =
		window.context().LoadDocumentFromMemory(R"(<rml><head/><body><input type="text" id="field"/></body></rml>)");
	REQUIRE(dialog != nullptr);
	dialog->Show(Rml::ModalFlag::Modal);
	REQUIRE(dialog->GetElementById("field")->Focus());
	CHECK(SDL_TextInputActive(sdl));

	// RmlUi sends the field no blur: only the end of its widget tells the window system.
	dialog->Close();
	window.requestRender();
	gpu.shell->step(milliseconds(0));
	CHECK(!SDL_TextInputActive(sdl));
	ui::Automation automation(*gpu.shell);
	CHECK_THROWS_AS(automation.text(window.id(), "y"), std::runtime_error);
}

TEST_CASE("text fields copy to and paste from SDL's clipboard", "[ui]")
{
	const Gpu gpu;
	gpu.open("input.rml");
	char* saved = SDL_GetClipboardText(); // the clipboard of whoever runs the tests
	Rml::SystemInterface* system = Rml::GetSystemInterface();
	REQUIRE(system != nullptr);

	system->SetClipboardText("copied in GNUbase");
	char* text = SDL_GetClipboardText();
	CHECK(std::string(text) == "copied in GNUbase");
	SDL_free(text);
	REQUIRE(SDL_SetClipboardText("copied elsewhere"));
	Rml::String pasted;
	system->GetClipboardText(pasted);
	CHECK(pasted == "copied elsewhere");

	SDL_SetClipboardText(saved);
	SDL_free(saved);
}

TEST_CASE("a file dialog's answer reaches its caller on the UI thread", "[ui]")
{
	Gpu gpu;
	const ui::Window& window = gpu.open("boxes.rml");
	// An unknown dialog driver makes SDL answer with an error at once, so no dialog opens during the tests.
	REQUIRE(SDL_SetHint(SDL_HINT_FILE_DIALOG_DRIVER, "none"));
	int answers = 0;
	ui::FileDialogResult answer;
	ui::FileDialog dialog;
	dialog.parent = window.id();
	dialog.filters = {{"Audio files", "wav;flac"}};
	gpu.shell->showFileDialog(dialog,
		[&](const ui::FileDialogResult& result)
		{
			++answers;
			answer = result;
		});
	CHECK(answers == 0); // only in a step
	for (int step = 0; step < 100 && answers == 0; ++step)
		gpu.shell->step(milliseconds(10));
	SDL_ResetHint(SDL_HINT_FILE_DIALOG_DRIVER);
	CHECK(answers == 1);
	CHECK(answer.files.empty());
	CHECK_FALSE(answer.error.empty());
}
