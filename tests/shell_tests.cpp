// SPDX-License-Identifier: GPL-3.0-or-later
// The UI shell (#48) on fake monitors: placing windows, their dp ratios, monitors that come and go, closing and
// drawing only when something changed. tests/window_tests.cpp runs real windows through SDL_GPU.
#include "testutils/fakeui.h"
#include "ui/displays.h"
#include "ui/keycommands.h"
#include "ui/rmlui.h"
#include "ui/shell.h"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/Input.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase;
using std::chrono::milliseconds;

namespace
{
	// A 1920x1080 primary monitor with a menu bar, and a 2560x1440 Retina monitor to its right.
	ui::Display primary()
	{
		return {1, "Primary", {0, 0, 1920, 1080}, {0, 25, 1920, 1055}, 1.0F};
	}

	ui::Display retina()
	{
		return {2, "Retina", {1920, 0, 2560, 1440}, {1920, 0, 2560, 1400}, 2.0F};
	}

	std::string document(const char* name)
	{
		return std::string(GNUBASE_TEST_DATA_DIR) + "/ui/" + name;
	}

	using Ui = test::FakeUi;

	// Loads the document from tests/data/ui into the window and shows it.
	Rml::ElementDocument& show(ui::Window& window, const char* name)
	{
		Rml::ElementDocument* loaded = window.context().LoadDocument(document(name));
		REQUIRE(loaded != nullptr);
		loaded->Show();
		window.requestRender();
		return *loaded;
	}

	ui::WindowSpec at(const ui::Rect& bounds)
	{
		ui::WindowSpec spec;
		spec.bounds = bounds;
		return spec;
	}

	// An event parameter of the type it was given, read without RmlUi's type conversion.
	template <typename T> T parameter(const Rml::Event& event, const char* name)
	{
		const Rml::Dictionary& parameters = event.GetParameters();
		const auto it = parameters.find(name);
		REQUIRE(it != parameters.end());
		return it->second.GetReference<T>();
	}

	// Remembers the last file drop and the element it was dropped on.
	struct DropListener final : Rml::EventListener
	{
		void ProcessEvent(Rml::Event& event) override
		{
			target = event.GetTargetElement()->GetId();
			files = parameter<Rml::String>(event, "files");
			count = parameter<int>(event, "count");
			position = {parameter<int>(event, "mouse_x"), parameter<int>(event, "mouse_y")};
		}

		std::string target;
		std::string files;
		int count = 0;
		ui::Point position;
	};

	Rml::ElementFormControlInput& field(Rml::ElementDocument& document, const char* id)
	{
		auto* input = dynamic_cast<Rml::ElementFormControlInput*>(document.GetElementById(id));
		REQUIRE(input != nullptr);
		return *input;
	}

	float boxWidth(ui::Window& window)
	{
		Rml::Element* box = window.context().GetDocument(0)->GetElementById("box");
		REQUIRE(box != nullptr);
		return box->GetOffsetWidth();
	}
}

TEST_CASE("a window is on the monitor it overlaps most", "[unit]")
{
	const std::vector<ui::Display> displays{primary(), retina()};
	CHECK(ui::displayOf({100, 100, 800, 600}, displays)->id == 1);
	CHECK(ui::displayOf({2000, 100, 800, 600}, displays)->id == 2);
	CHECK(ui::displayOf({1500, 100, 800, 600}, displays)->id == 1); // 420 on the left, 380 on the right
	CHECK(ui::displayOf({1700, 100, 800, 600}, displays)->id == 2); // 220 on the left, 580 on the right
	CHECK(ui::displayOf({5000, 100, 800, 600}, displays) == nullptr);
}

TEST_CASE("a window stays where it is while its title bar can be reached", "[unit]")
{
	const std::vector<ui::Display> displays{primary(), retina()};
	CHECK(ui::reachable({100, 100, 800, 600}, displays));
	CHECK(ui::reachable({1800, 100, 800, 600}, displays));       // across both monitors
	CHECK(ui::reachable({-700, 100, 800, 600}, displays));       // 100 wide on the primary
	CHECK_FALSE(ui::reachable({-760, 100, 800, 600}, displays)); // 40 wide: too little to grab
	CHECK_FALSE(ui::reachable({100, 0, 800, 600}, displays));    // its title bar is under the menu bar
	CHECK_FALSE(ui::reachable({100, -300, 800, 600}, displays)); // above the screen
	CHECK_FALSE(ui::reachable({5000, 100, 800, 600}, displays)); // on a monitor that's gone
	CHECK(ui::place({100, 100, 800, 600}, displays) == ui::Rect{100, 100, 800, 600});
}

TEST_CASE("an unreachable window is centred on the primary monitor, shrunk to fit", "[unit]")
{
	const std::vector<ui::Display> displays{primary(), retina()};
	CHECK(ui::place({5000, 100, 800, 600}, displays) == ui::Rect{560, 252, 800, 600});
	CHECK(ui::place({5000, 100, 3000, 2000}, displays) == ui::Rect{0, 25, 1920, 1055});
	CHECK(ui::place({5000, 100, 800, 600}, {}) == ui::Rect{5000, 100, 800, 600}); // no monitor: nowhere to go
}

TEST_CASE("a window fitted to a width stays on its monitor, as wide as it has room for", "[unit]")
{
	const std::vector<ui::Display> displays{primary(), retina()};
	// A new one in the middle of the primary monitor, also when it opens on the other one.
	CHECK(ui::fitWidth({2000, 100, 1100, 48}, 1200, displays, true) == ui::Rect{360, 528, 1200, 48});
	CHECK(ui::fitWidth({0, 0, 1100, 48}, 3000, displays, true) == ui::Rect{0, 528, 1920, 48});
	// An open one where it is, growing to the right.
	CHECK(ui::fitWidth({100, 200, 1100, 48}, 1200, displays, false) == ui::Rect{100, 200, 1200, 48});
	// At its monitor's right edge it moves left as far as the edge needs, not onto the next monitor.
	CHECK(ui::fitWidth({700, 200, 1100, 48}, 1300, displays, false) == ui::Rect{620, 200, 1300, 48});
	// No wider than its monitor's usable area: the primary's 1920, the second monitor's 2560, from its left edge.
	CHECK(ui::fitWidth({100, 200, 1100, 48}, 3000, displays, false) == ui::Rect{0, 200, 1920, 48});
	CHECK(ui::fitWidth({2500, 200, 1100, 48}, 1300, displays, false) == ui::Rect{2500, 200, 1300, 48});
	CHECK(ui::fitWidth({3000, 200, 1100, 48}, 1600, displays, false) == ui::Rect{2880, 200, 1600, 48});
	CHECK(ui::fitWidth({3000, 200, 1100, 48}, 3000, displays, false) == ui::Rect{1920, 200, 2560, 48});
	// A window that is on no monitor fits the primary one; without any monitor only its width changes.
	CHECK(ui::fitWidth({9000, 200, 1100, 48}, 1200, displays, false) == ui::Rect{720, 200, 1200, 48});
	CHECK(ui::fitWidth({9000, 200, 1100, 48}, 1200, {}, false) == ui::Rect{9000, 200, 1200, 48});
}

TEST_CASE("a window's dp ratio is its monitor's scale times the user's UI scale", "[unit]")
{
	Ui ui({retina(), primary()});
	ui::Window& window = ui.shell.open(at({2000, 100, 800, 600}));
	CHECK(window.dpRatio() == 2.0F);
	CHECK(window.pixelSize() == ui::Size{1600, 1200});
	CHECK(window.context().GetDensityIndependentPixelRatio() == 2.0F);
	CHECK(window.context().GetDimensions() == Rml::Vector2i(1600, 1200));
	show(window, "boxes.rml");
	ui.shell.step(milliseconds(0));
	CHECK(boxWidth(window) == 200.0F); // 100 dp

	ui.shell.setUiScale(1.5F);
	CHECK(window.dpRatio() == 3.0F);
	CHECK(window.context().GetDensityIndependentPixelRatio() == 3.0F);
	CHECK(window.renderRequested());
	ui.shell.step(milliseconds(0));
	CHECK(boxWidth(window) == 300.0F);
}

TEST_CASE("windows on monitors with different scales lay out at their own scale", "[unit]")
{
	Ui ui({primary(), retina()});
	ui::Window& main = ui.shell.open(at({100, 100, 800, 600}));
	ui::Window& mixer = ui.shell.open(at({2000, 100, 800, 600}));
	show(main, "boxes.rml");
	show(mixer, "boxes.rml");
	ui.shell.step(milliseconds(0));
	CHECK(main.dpRatio() == 1.0F);
	CHECK(mixer.dpRatio() == 2.0F);
	CHECK(boxWidth(main) == 100.0F);
	CHECK(boxWidth(mixer) == 200.0F);

	SECTION("a window moved to the other monitor lays out again at that monitor's scale")
	{
		const int framesBefore = ui.renderer.presents(mixer.id());
		ui.windows.drag(mixer.id(), {300, 200, 800, 600});
		ui.shell.step(milliseconds(0));
		CHECK(mixer.dpRatio() == 1.0F);
		CHECK(mixer.pixelSize() == ui::Size{800, 600});
		CHECK(mixer.context().GetDimensions() == Rml::Vector2i(800, 600));
		CHECK(boxWidth(mixer) == 100.0F);
		CHECK(ui.renderer.presents(mixer.id()) == framesBefore + 1);
		CHECK(main.dpRatio() == 1.0F);
	}

	SECTION("a window moved within its monitor isn't drawn again")
	{
		const int framesBefore = ui.renderer.presents(mixer.id());
		ui.windows.drag(mixer.id(), {2400, 300, 800, 600});
		ui.shell.step(milliseconds(0));
		CHECK(mixer.dpRatio() == 2.0F);
		CHECK(ui.renderer.presents(mixer.id()) == framesBefore);
	}

	SECTION("a monitor that changes its scale re-lays out its windows")
	{
		ui::Display scaled = primary();
		scaled.scale = 1.25F;
		ui.windows.setDisplays({scaled, retina()});
		ui.shell.step(milliseconds(0));
		CHECK(main.dpRatio() == 1.25F);
		CHECK(boxWidth(main) == 125.0F);
		CHECK(mixer.dpRatio() == 2.0F);
	}
}

TEST_CASE("windows on a monitor that is disconnected move onto a connected one", "[unit]")
{
	Ui ui({primary(), retina()});
	const ui::Window& main = ui.shell.open(at({100, 100, 800, 600}));
	const ui::Window& mixer = ui.shell.open(at({2000, 100, 800, 600}));
	ui.shell.step(milliseconds(0));

	ui.windows.setDisplays({primary()});
	ui.shell.step(milliseconds(0));
	CHECK(ui.windows.bounds(mixer.id()) == ui::Rect{560, 252, 800, 600});
	CHECK(mixer.dpRatio() == 1.0F);
	CHECK(mixer.pixelSize() == ui::Size{800, 600});
	CHECK(ui.windows.bounds(main.id()) == ui::Rect{100, 100, 800, 600});

	// Connecting a monitor moves nothing.
	ui.windows.setDisplays({primary(), retina()});
	ui.shell.step(milliseconds(0));
	CHECK(ui.windows.bounds(mixer.id()) == ui::Rect{560, 252, 800, 600});
}

TEST_CASE("windows open on a connected monitor", "[unit]")
{
	Ui ui({primary()});

	SECTION("a window saved on a monitor that's gone opens on the primary one")
	{
		const ui::Window& window = ui.shell.open(at({3000, 200, 800, 600}));
		CHECK(ui.windows.spec(window.id()).bounds == ui::Rect{560, 252, 800, 600});
	}

	SECTION("a window without a place opens centred on the primary monitor")
	{
		ui::WindowSpec spec;
		spec.size = {1000, 500};
		const ui::Window& window = ui.shell.open(spec);
		CHECK(ui.windows.spec(window.id()).bounds == ui::Rect{460, 302, 1000, 500});
	}

	SECTION("a window without a size takes 80 % of the primary monitor")
	{
		ui::WindowSpec spec;
		spec.size = {};
		const ui::Window& window = ui.shell.open(spec);
		CHECK(ui.windows.spec(window.id()).bounds == ui::Rect{192, 130, 1536, 844});
	}
}

TEST_CASE("a window without bounds opens at its size in dp, whatever the scale and the coordinates (#2959)", "[unit]")
{
	// The same monitor of 3840x2160 pixels at 200 %, as Windows and X11 have it and as macOS and Wayland have it.
	const bool pixels = GENERATE(true, false);
	CAPTURE(pixels);
	const ui::Display display = pixels ? ui::Display{1, "4K", {0, 0, 3840, 2160}, {0, 0, 3840, 2080}, 2.0F}
									   : ui::Display{1, "4K", {0, 0, 1920, 1080}, {0, 0, 1920, 1040}, 2.0F};
	Ui ui({display}, pixels ? test::Coordinates::Pixels : test::Coordinates::Points);
	const int perPoint = pixels ? 2 : 1;
	ui::WindowSpec spec;
	spec.size = {1000, 560};

	SECTION("at the monitor's scale")
	{
		const ui::Window& window = ui.shell.open(spec);
		CHECK(window.dpRatio() == 2.0F);
		CHECK(window.pixelSize() == ui::Size{2000, 1120});
		CHECK(ui.windows.bounds(window.id()) ==
			ui::Rect{460 * perPoint, 240 * perPoint, 1000 * perPoint, 560 * perPoint});
	}

	SECTION("times the UI scale")
	{
		ui.shell.setUiScale(1.5F);
		const ui::Window& window = ui.shell.open(spec);
		CHECK(window.dpRatio() == 3.0F);
		CHECK(window.pixelSize() == ui::Size{3000, 1680});
	}

	SECTION("shrunk to the monitor's usable area")
	{
		ui.shell.setUiScale(2.5F);
		const ui::Window& window = ui.shell.open(spec);
		CHECK(ui.windows.bounds(window.id()) == display.usable);
	}

	SECTION("saved bounds stay as they are")
	{
		ui.shell.setUiScale(1.5F);
		spec.bounds = ui::Rect{100, 100, 500, 280};
		const ui::Window& window = ui.shell.open(spec);
		CHECK(ui.windows.bounds(window.id()) == ui::Rect{100, 100, 500, 280});
	}
}

TEST_CASE("each window has its own RmlUi context, which gets the window's input", "[unit]")
{
	Ui ui({primary()});
	const ui::Window& main = ui.shell.open(at({100, 100, 800, 600}));
	const ui::Window& other = ui.shell.open(at({200, 200, 400, 300}));
	CHECK(main.main());
	CHECK_FALSE(other.main());
	CHECK(&main.context() != &other.context());
	CHECK(ui.windows.inputTarget(main.id()) == &main.context());
	CHECK(ui.windows.inputTarget(other.id()) == &other.context());
	CHECK(ui.renderer.attached(main.id()));
	CHECK(ui.renderer.attached(other.id()));
	CHECK(Rml::GetNumContexts() == 2);
}

TEST_CASE("closing the main window quits; closing another only closes it", "[unit]")
{
	Ui ui({primary()});
	const ui::WindowId main = ui.shell.open(at({100, 100, 800, 600})).id();
	const ui::WindowId other = ui.shell.open(at({200, 200, 400, 300})).id();

	ui.windows.push({ui::WindowEventKind::CloseRequested, other});
	ui.shell.step(milliseconds(0));
	CHECK(ui.shell.running());
	CHECK(ui.shell.find(other) == nullptr);
	CHECK_FALSE(ui.windows.exists(other));
	CHECK_FALSE(ui.renderer.attached(other));
	CHECK(Rml::GetNumContexts() == 1);

	ui.windows.push({ui::WindowEventKind::CloseRequested, main});
	ui.shell.step(milliseconds(0));
	CHECK_FALSE(ui.shell.running());
	CHECK(ui.windows.windowCount() == 0);
	CHECK(Rml::GetNumContexts() == 0);
	CHECK(ui.shell.run() == 0); // returns at once
}

TEST_CASE("closing the focused window gives the focus to the frontmost window that isn't minimized", "[unit]")
{
	Ui ui({primary()});
	const ui::WindowId main = ui.shell.open(at({100, 100, 800, 600})).id();
	const ui::WindowId other = ui.shell.open(at({200, 200, 400, 300})).id();
	const ui::WindowId front = ui.shell.open(at({300, 300, 400, 300})).id();
	CHECK(ui.windows.focused() == front);

	// Closing a window behind the one with the focus leaves the focus there.
	ui.windows.push({ui::WindowEventKind::CloseRequested, other});
	ui.shell.step(milliseconds(0));
	CHECK(ui.windows.focused() == front);

	// A minimized window in front of another doesn't get it.
	const ui::WindowId back = ui.shell.open(at({400, 400, 400, 300})).id();
	CHECK(ui.windows.focused() == back);
	ui.windows.minimize(front);
	CHECK(ui.windows.focused() == back); // minimizing another window leaves the focus
	ui.windows.push({ui::WindowEventKind::CloseRequested, back});
	ui.shell.step(milliseconds(0));
	CHECK(ui.windows.focused() == main);

	// No focus when every window left is minimized.
	ui.windows.minimize(main);
	const ui::WindowId another = ui.shell.open(at({500, 500, 400, 300})).id();
	CHECK(ui.windows.focused() == another);
	ui.windows.push({ui::WindowEventKind::CloseRequested, another});
	ui.shell.step(milliseconds(0));
	CHECK(ui.windows.focused() == 0);
}

TEST_CASE("closing the active window closes nothing while another program's window has the focus", "[unit]")
{
	// A plug-in's own editor is a window of the host process's, so the window system reports none of the app's as
	// focused while it is in front (Remote Control Devices p. 51): the window that had the focus last is the one the
	// user opened the editor from, and closing it would ask about unsaved changes or quit.
	Ui ui({primary()});
	ui.shell.open(at({100, 100, 800, 600}));
	const ui::WindowId other = ui.shell.open(at({200, 200, 400, 300})).id();
	REQUIRE(ui.shell.focusedWindow() != nullptr);
	CHECK(ui.shell.closableWindow(false)->id() == other);

	ui.windows.loseFocus();
	CHECK(ui.shell.focusedWindow() == nullptr);
	CHECK(ui.shell.closableWindow(false) == nullptr);
	// The commands that act where the focus is keep the fallback, and a hidden run, whose windows never have the
	// focus, closes the window that had it last.
	CHECK(ui.shell.activeWindow() != nullptr);
	CHECK(ui.shell.activeWindow()->id() == other);
	CHECK(ui.shell.closableWindow(true)->id() == other);
}

TEST_CASE("a quit request closes every window", "[unit]")
{
	Ui ui({primary()});
	ui.shell.open(at({100, 100, 800, 600}));
	ui.shell.open(at({200, 200, 400, 300}));
	ui.windows.push({ui::WindowEventKind::Quit, 0});
	CHECK(ui.shell.run() == 0);
	CHECK_FALSE(ui.shell.running());
	CHECK(ui.windows.windowCount() == 0);
}

TEST_CASE("a quit request handler decides when closing the main window or a quit request ends the shell", "[unit]")
{
	std::vector<ui::WindowId> asked; // before the shell, which would outlive them otherwise
	bool agree = false;
	Ui ui({primary()});
	const ui::WindowId main = ui.shell.open(at({100, 100, 800, 600})).id();
	ui.shell.open(at({200, 200, 400, 300}));
	ui.shell.onQuitRequest(
		[&](ui::Window& window)
		{
			asked.push_back(window.id());
			if (agree)
				ui.shell.quit();
		});

	ui.windows.push({ui::WindowEventKind::CloseRequested, main});
	ui.windows.push({ui::WindowEventKind::Quit, 0});
	ui.shell.step(milliseconds(0));
	CHECK(asked == std::vector<ui::WindowId>{main, main}); // both with the main window
	REQUIRE(ui.shell.running());
	CHECK(ui.windows.windowCount() == 2);

	agree = true;
	ui.windows.push({ui::WindowEventKind::CloseRequested, main});
	CHECK(ui.shell.run() == 0);
	CHECK(ui.windows.windowCount() == 0);
}

TEST_CASE("requestClose and requestQuit do what the window system's close and quit requests do", "[unit]")
{
	std::vector<ui::WindowId> closing;
	std::vector<ui::WindowId> quitting;
	Ui ui({primary()});
	const ui::WindowId main = ui.shell.open(at({100, 100, 800, 600})).id();
	const ui::WindowId other = ui.shell.open(at({200, 200, 400, 300})).id();
	ui.shell.onCloseRequest([&closing](ui::Window& window) { closing.push_back(window.id()); });
	ui.shell.onQuitRequest([&quitting](ui::Window& window) { quitting.push_back(window.id()); });

	ui.shell.requestClose(other + main + 1); // not open
	ui.shell.requestClose(other);
	CHECK(closing == std::vector<ui::WindowId>{other});
	CHECK(ui.shell.find(other) == nullptr);
	ui.shell.requestClose(other); // closed already
	CHECK(closing.size() == 1);

	ui.shell.requestClose(main);
	ui.shell.requestQuit();
	CHECK(quitting == std::vector<ui::WindowId>{main, main});
	CHECK(closing.size() == 1);
	CHECK(ui.shell.running());
	CHECK(ui.shell.find(main) != nullptr);
}

TEST_CASE("without its display server the shell quits as on a signal, and draws no more", "[unit]")
{
	std::vector<ui::WindowId> saving;
	Ui ui({primary()});
	const ui::WindowId main = ui.shell.open(at({100, 100, 800, 600})).id();
	ui.shell.step(milliseconds(0));
	const int drawn = ui.renderer.presents(main);

	SECTION("with a handler, once it has saved")
	{
		ui.shell.onSignalQuit([&saving](ui::Window& window) { saving.push_back(window.id()); });
		ui.windows.push({ui::WindowEventKind::DisplayLost});
		ui.shell.requestRender();
		ui.shell.step(milliseconds(0));
		CHECK(saving == std::vector<ui::WindowId>{main});
		CHECK(ui.shell.running());
		CHECK(ui.renderer.presents(main) == drawn);
		CHECK_FALSE(ui.shell.idleTimeout().has_value()); // it doesn't keep trying
	}
	SECTION("without one at once")
	{
		ui.windows.push({ui::WindowEventKind::DisplayLost});
		CHECK(ui.shell.run() == 0);
		CHECK_FALSE(ui.shell.running());
	}
}

TEST_CASE("windows are drawn only when something changed", "[unit]")
{
	Ui ui({primary()});
	ui::Window& window = ui.shell.open(at({100, 100, 800, 600}));
	show(window, "boxes.rml");
	CHECK(ui.shell.idleTimeout() == milliseconds(0));
	ui.shell.step(milliseconds(0));
	CHECK(window.frames() == 1);
	CHECK(ui.renderer.presents(window.id()) == 1);

	// Nothing changed: the shell sleeps until the next event.
	CHECK_FALSE(ui.shell.idleTimeout().has_value());
	ui.shell.step(milliseconds(0));
	CHECK(window.frames() == 1);

	window.requestRender();
	ui.shell.step(milliseconds(0));
	CHECK(window.frames() == 2);

	ui.windows.push({ui::WindowEventKind::Input, window.id()});
	ui.shell.step(milliseconds(0));
	CHECK(window.frames() == 3);

	ui.windows.push({ui::WindowEventKind::Exposed, window.id()});
	ui.shell.step(milliseconds(0));
	CHECK(window.frames() == 4);
}

TEST_CASE(
	"a task fits a window's layout after its update for drawing, and a fit that changed it updates again", "[unit]")
{
	Ui ui({primary()});
	ui::Window& window = ui.shell.open(at({100, 100, 800, 600}));
	show(window, "boxes.rml");
	int runs = 0;
	ui.shell.afterUpdate(
		[&](ui::Window& updated)
		{
			CHECK(&updated == &window);
			++runs;
			// What the update laid out decides the box's width, as the toolbar's room decides its sections (#1234).
			Rml::Element* box = updated.context().GetDocument(0)->GetElementById("box");
			if (box->GetOffsetWidth() >= 200.0F)
				return false;
			box->SetProperty("width", "200dp");
			return true;
		});
	ui.shell.step(milliseconds(0));
	CHECK(runs == 1);
	CHECK(window.frames() == 1);
	CHECK(boxWidth(window) == 200.0F); // drawn as the fit left it

	// A step that draws nothing fits nothing, so it lays nothing out.
	ui.shell.step(milliseconds(0));
	CHECK(runs == 1);
	window.requestRender();
	ui.shell.step(milliseconds(0));
	CHECK(runs == 2);
	CHECK(window.frames() == 2);
}

TEST_CASE("a window keeps drawing while its document animates", "[unit]")
{
	Ui ui({primary()});
	ui::Window& window = ui.shell.open(at({100, 100, 800, 600}));
	Rml::ElementDocument& pulse = show(window, "pulse.rml");
	ui.shell.step(milliseconds(0));
	const std::optional<milliseconds> timeout = ui.shell.idleTimeout();
	CHECK(timeout.value_or(milliseconds::max()) <= milliseconds(20)); // empty would wait for the next event

	pulse.Close();
	window.requestRender();
	ui.shell.step(milliseconds(0));
	ui.shell.step(milliseconds(0));
	CHECK_FALSE(ui.shell.idleTimeout().has_value());
}

TEST_CASE("following values takes a step a frame period after the last, whatever a frame's work takes", "[unit]")
{
	Ui ui({primary()});
	ui.shell.open(at({100, 100, 800, 600}));
	ui.shell.eachStep(
		[]
		{
			std::this_thread::sleep_for(milliseconds(5));
			return true;
		});
	ui.shell.step(milliseconds(0));
	CHECK(ui.shell.idleTimeout().value_or(milliseconds::max()) <= ui::g_framePeriod - milliseconds(4));
}

TEST_CASE("the shell records how long the frames it drew took", "[unit]")
{
	Ui ui({primary()});
	ui.shell.open(at({100, 100, 800, 600}));
	ui.shell.step(milliseconds(0));
	CHECK(ui.shell.frameTimes().count() == 1);
	ui.shell.step(milliseconds(0)); // draws nothing
	CHECK(ui.shell.frameTimes().count() == 1);
	ui.shell.requestRender();
	ui.shell.step(milliseconds(0));
	REQUIRE(ui.shell.frameTimes().count() == 2);
	// A frame's own work comes after its period, which is no shorter than the work of the frame before.
	const ui::FrameTimes::Frame& before = ui.shell.frameTimes().frames().front();
	CHECK(before.update >= 0.0);
	CHECK(ui.shell.frameTimes().frames().back().period >=
		Catch::Approx(before.input + before.tasks + before.update + before.draw));
	ui.shell.frameTimes().clear();
	CHECK(ui.shell.frameTimes().count() == 0);
}

TEST_CASE("step tasks run in every step, and once a frame while they have values to follow", "[unit]")
{
	Ui ui({primary()});
	const ui::Window& window = ui.shell.open(at({100, 100, 800, 600}));
	ui.shell.step(milliseconds(0));
	int runs = 0;
	bool following = false;
	ui.shell.eachStep(
		[&]
		{
			++runs;
			return following;
		});
	ui.shell.step(milliseconds(0));
	ui.shell.step(milliseconds(0));
	CHECK(runs == 2);
	CHECK_FALSE(ui.shell.idleTimeout().has_value()); // nothing to follow: sleep until the next event
	CHECK(window.frames() == 1);                     // and nothing to draw

	following = true;
	ui.shell.step(milliseconds(0));
	const std::optional<milliseconds> timeout = ui.shell.idleTimeout();
	REQUIRE(timeout.has_value());
	CHECK(timeout.value_or(milliseconds::max()) <= ui::g_framePeriod);
	CHECK(window.frames() == 1); // following values draws nothing by itself

	following = false;
	ui.shell.step(milliseconds(0));
	CHECK_FALSE(ui.shell.idleTimeout().has_value());
}

TEST_CASE("files dropped on a window go to the element under the mouse", "[unit]")
{
	DropListener listener; // outlives the documents it listens to
	Ui ui({retina()});
	ui::Window& window = ui.shell.open(at({2000, 100, 800, 600}));
	Rml::ElementDocument& document = show(window, "drop.rml");
	ui.shell.step(milliseconds(0));
	document.AddEventListener(ui::g_fileDropEvent, &listener);

	ui::WindowEvent drop{ui::WindowEventKind::FilesDropped, window.id()};
	drop.position = {300, 40}; // pixels: 150 by 20 dp at dp ratio 2, on "right"
	drop.files = {"/music/kick.wav", "/music/snare.flac"};
	ui.windows.push(drop);
	ui.shell.step(milliseconds(0));
	CHECK(listener.target == "right");
	CHECK(listener.files == "/music/kick.wav\n/music/snare.flac");
	CHECK(listener.count == 2);
	CHECK(listener.position == ui::Point{300, 40});
	CHECK(window.frames() == 2); // drawn again, since the drop may have changed it

	drop.position = {20, 20};
	drop.files = {"/music/bass.wav"};
	ui.windows.push(drop);
	ui.shell.step(milliseconds(0));
	CHECK(listener.target == "left");
	CHECK(listener.files == "/music/bass.wav");
	CHECK(listener.count == 1);
}

TEST_CASE("points map between windows only when the window system knows their desktop positions", "[unit]")
{
	Ui ui({primary(), retina()});
	const ui::Window& from = ui.shell.open(at({100, 200, 400, 300}));
	const ui::Window& to = ui.shell.open(at({2000, 100, 800, 600}));
	ui.shell.step(milliseconds(0));
	REQUIRE(ui.windows.windowPositionsKnown());
	const std::optional<Rml::Vector2f> mapped = ui.shell.windowPoint(from.id(), to.id(), 200.0F, 150.0F);
	REQUIRE(mapped.has_value());
	const Rml::Vector2f point = mapped.value_or(Rml::Vector2f{});
	CHECK(point.x == Catch::Approx(-3400.0F));
	CHECK(point.y == Catch::Approx(500.0F));
	ui.windows.setWindowPositionsKnown(false);
	CHECK_FALSE(ui.shell.windowPoint(from.id(), to.id(), 200.0F, 150.0F).has_value());
	CHECK_FALSE(ui.shell.windowPoint(from.id(), to.id(), 0.0F, 0.0F).has_value());
}

TEST_CASE("the window system carries a drag between windows whose positions it doesn't know", "[unit]")
{
	// Where the source window's context sees the drag end, and where that is in the target window.
	struct DragListener final : Rml::EventListener
	{
		void ProcessEvent(Rml::Event& event) override
		{
			const Rml::Vector2f at{
				event.GetParameter<float>("mouse_x", 0.0F), event.GetParameter<float>("mouse_y", 0.0F)};
			if (event.GetId() == Rml::EventId::Drag)
			{
				moved = at;
				return;
			}
			++ends;
			ended = at;
			shift = event.GetParameter<int>("shift_key", 0) != 0;
			dropped = shell->windowPoint(source, target, at.x, at.y);
			elsewhere = shell->windowPoint(source, other, at.x, at.y);
		}

		ui::Shell* shell = nullptr;
		ui::WindowId source = 0;
		ui::WindowId target = 0;
		ui::WindowId other = 0;
		int ends = 0;
		bool shift = false;
		Rml::Vector2f moved;
		Rml::Vector2f ended;
		std::optional<Rml::Vector2f> dropped;
		std::optional<Rml::Vector2f> elsewhere;
	} listener; // outlives the document it listens to
	Ui ui({primary()});
	ui::Window& source = ui.shell.open(at({100, 100, 400, 300}));
	const ui::WindowId target = ui.shell.open(at({600, 100, 400, 300})).id();
	const ui::WindowId other = ui.shell.open(at({600, 500, 400, 300})).id();
	Rml::Element* left = show(source, "drop.rml").GetElementById("left");
	left->SetProperty("drag", "drag");
	left->AddEventListener(Rml::EventId::Drag, &listener);
	left->AddEventListener(Rml::EventId::Dragend, &listener);
	ui.shell.step(milliseconds(0));
	listener.shell = &ui.shell;
	listener.source = source.id();
	listener.target = target;
	listener.other = other;
	bool wanted = true;
	ui.shell.onDragOut([&](ui::Window& window) { return wanted && window.id() == source.id(); });
	ui.windows.setWindowPositionsKnown(false);
	ui.windows.setDrags(true);

	const auto send = [&](ui::WindowEventKind kind, ui::WindowId window, ui::Point position, int modifiers = 0)
	{
		ui::WindowEvent event{kind, window};
		event.position = position;
		event.modifiers = modifiers;
		if (kind == ui::WindowEventKind::DragDropped)
			event.payload = ui.windows.begunDrags().back().second;
		ui.windows.push(event);
		ui.shell.step(milliseconds(0));
	};
	const auto leave = [&]
	{
		source.context().ProcessMouseMove(20, 20, 0);
		source.context().ProcessMouseButtonDown(0, 0);
		source.context().ProcessMouseMove(-30, 40, 0);
		ui::WindowEvent out{ui::WindowEventKind::Input, source.id()};
		out.draggedOut = ui::Point{-30, 40};
		ui.windows.push(out);
		ui.shell.step(milliseconds(0));
	};

	SECTION("dropped on another window, with the modifiers held there")
	{
		leave();
		REQUIRE(ui.windows.begunDrags().size() == 1);
		CHECK(ui.windows.begunDrags().front().first == source.id());
		send(ui::WindowEventKind::DragMoved, target, {5, 6});
		CHECK(listener.moved == Rml::Vector2f(-30.0F, 40.0F)); // over the other window, not the source
		CHECK_FALSE(ui.shell.windowPoint(source.id(), target, -30.0F, 40.0F).has_value()); // not dropped yet
		send(ui::WindowEventKind::DragDropped, target, {70, 80}, Rml::Input::KM_SHIFT);
		CHECK(listener.ends == 1);
		CHECK(listener.ended == Rml::Vector2f(-30.0F, 40.0F)); // outside the source window
		CHECK(listener.shift);
		CHECK(listener.dropped == Rml::Vector2f(70.0F, 80.0F));
		CHECK_FALSE(listener.elsewhere.has_value());
		send(ui::WindowEventKind::DragEnded, source.id(), {});
		CHECK(listener.ends == 1);
		CHECK_FALSE(ui.shell.windowPoint(source.id(), target, -30.0F, 40.0F).has_value());
	}
	SECTION("back over its window and dropped there")
	{
		leave();
		send(ui::WindowEventKind::DragMoved, source.id(), {50, 60});
		CHECK(listener.moved == Rml::Vector2f(50.0F, 60.0F));
		send(ui::WindowEventKind::DragDropped, source.id(), {52, 61});
		CHECK(listener.ends == 1);
		CHECK(listener.ended == Rml::Vector2f(52.0F, 61.0F));
		CHECK_FALSE(listener.dropped.has_value());
	}
	SECTION("dropped nowhere, after it was over its window again")
	{
		leave();
		send(ui::WindowEventKind::DragMoved, source.id(), {50, 60});
		send(ui::WindowEventKind::DragEnded, source.id(), {});
		CHECK(listener.ends == 1);
		CHECK(listener.ended == Rml::Vector2f(-30.0F, 40.0F));
		CHECK_FALSE(listener.dropped.has_value());
		leave(); // the next one starts anew
		CHECK(ui.windows.begunDrags().size() == 2);
	}
	SECTION("another drag's payload")
	{
		leave();
		ui::WindowEvent foreign{ui::WindowEventKind::DragDropped, target};
		foreign.payload = "something else";
		ui.windows.push(foreign);
		ui.shell.step(milliseconds(0));
		CHECK(listener.ends == 0);
	}
	SECTION("its window closes")
	{
		leave();
		left->RemoveEventListener(Rml::EventId::Drag, &listener);
		left->RemoveEventListener(Rml::EventId::Dragend, &listener);
		const ui::WindowId closed = source.id();
		ui.shell.close(closed);
		send(ui::WindowEventKind::DragDropped, target, {70, 80});
		CHECK(listener.ends == 0);
		CHECK_FALSE(ui.shell.windowPoint(closed, target, -30.0F, 40.0F).has_value());
	}
	SECTION("a drag that stays in its window")
	{
		wanted = false;
		leave();
		CHECK(ui.windows.begunDrags().empty());
	}
	SECTION("window positions are known")
	{
		ui.windows.setWindowPositionsKnown(true);
		leave();
		CHECK(ui.windows.begunDrags().empty());
	}
	SECTION("the window system has no drags")
	{
		ui.windows.setDrags(false);
		leave();
		send(ui::WindowEventKind::DragMoved, source.id(), {50, 60});
		CHECK(listener.moved == Rml::Vector2f(-30.0F, 40.0F));
	}
}

TEST_CASE("a text field turns its window's text input on while it has the focus", "[unit]")
{
	Ui ui({primary()});
	ui::Window& main = ui.shell.open(at({100, 100, 800, 600}));
	ui::Window& other = ui.shell.open(at({200, 200, 400, 300}));
	Rml::ElementDocument& document = show(main, "input.rml");
	show(other, "input.rml");
	ui.shell.step(milliseconds(0));
	CHECK_FALSE(ui.windows.textInputActive(main.id()));

	field(document, "name").Focus();
	CHECK(ui.windows.textInputActive(main.id()));
	CHECK_FALSE(ui.windows.textInputActive(other.id()));

	field(document, "other").Focus();
	CHECK(ui.windows.textInputActive(main.id()));

	field(document, "other").Blur();
	CHECK_FALSE(ui.windows.textInputActive(main.id()));
}

TEST_CASE("text fields copy to and paste from the system clipboard", "[unit]")
{
	Ui ui({primary()});
	ui::Window& window = ui.shell.open(at({100, 100, 800, 600}));
	Rml::ElementDocument& document = show(window, "input.rml");
	ui.shell.step(milliseconds(0));
	Rml::ElementFormControlInput& name = field(document, "name");
	name.Focus();
	Rml::Context& context = window.context();
	// With the platform's shortcut key: Cmd on macOS, Ctrl elsewhere (#953).
	const int mod = ui::parseModifier("Mod");

	context.ProcessKeyDown(Rml::Input::KI_A, mod);
	context.ProcessKeyDown(Rml::Input::KI_C, mod);
	CHECK(ui.windows.clipboardText() == "hello");

	ui.windows.setClipboardText("world");
	context.ProcessKeyDown(Rml::Input::KI_A, mod);
	context.ProcessKeyDown(Rml::Input::KI_V, mod);
	CHECK(name.GetValue() == "world");

	ui.windows.setClipboardText("");
	context.ProcessKeyDown(Rml::Input::KI_A, mod);
	context.ProcessKeyDown(Rml::Input::KI_X, mod);
	CHECK(ui.windows.clipboardText() == "world");
	CHECK(name.GetValue().empty());
}

TEST_CASE("file dialogs answer on the UI thread with what the user chose", "[unit]")
{
	Ui ui({primary()});
	const ui::Window& window = ui.shell.open(at({100, 100, 800, 600}));
	std::vector<std::pair<std::string, ui::FileDialogResult>> results;
	const auto record = [&results](const char* name)
	{ return [&results, name](const ui::FileDialogResult& result) { results.emplace_back(name, result); }; };

	ui::FileDialog import;
	import.title = "Import audio";
	import.filters = {{"Audio files", "wav;aif;flac"}, {"All files", "*"}};
	import.many = true;
	import.parent = window.id();
	ui.shell.showFileDialog(import, record("import"));
	ui::FileDialog save;
	save.kind = ui::FileDialogKind::Save;
	save.location = "/projects/song.dawproject";
	ui.shell.showFileDialog(save, record("save"));
	ui::FileDialog folder;
	folder.kind = ui::FileDialogKind::Folder;
	ui.shell.showFileDialog(folder, record("folder"));

	// The window system shows them as asked; nothing returns until the user answers.
	REQUIRE(ui.windows.fileDialogs().size() == 3);
	auto shown = ui.windows.fileDialogs().begin();
	const uint64_t importId = shown->first;
	CHECK(shown->second.kind == ui::FileDialogKind::Open);
	CHECK(shown->second.title == "Import audio");
	CHECK(shown->second.filters.size() == 2);
	CHECK(shown->second.filters.at(0).extensions == "wav;aif;flac");
	CHECK(shown->second.many);
	CHECK(shown->second.parent == window.id());
	const uint64_t saveId = (++shown)->first;
	CHECK(shown->second.kind == ui::FileDialogKind::Save);
	CHECK(shown->second.location == std::filesystem::path("/projects/song.dawproject"));
	const uint64_t folderId = (++shown)->first;
	CHECK(shown->second.kind == ui::FileDialogKind::Folder);
	ui.shell.step(milliseconds(0));
	CHECK(results.empty());
	const uint64_t frames = window.frames();

	ui.windows.answerFileDialog(saveId, {});
	ui.windows.answerFileDialog(importId, {"/audio/kick.wav", "/audio/snare.flac"});
	ui.windows.answerFileDialog(folderId, {}, "no file dialog on this system");
	ui.shell.step(milliseconds(0));
	REQUIRE(results.size() == 3);
	CHECK(window.frames() == frames + 1); // what the answers changed shows in that step
	CHECK(results[0].first == "save");
	CHECK(results[0].second.cancelled());
	CHECK(results[1].first == "import");
	CHECK(results[1].second.files == std::vector<std::filesystem::path>{"/audio/kick.wav", "/audio/snare.flac"});
	CHECK_FALSE(results[1].second.cancelled());
	CHECK(results[2].first == "folder");
	CHECK(results[2].second.error == "no file dialog on this system");
	CHECK_FALSE(results[2].second.cancelled());

	// An answer through automation (the MCP UI tools) shows in the next step too.
	ui.shell.showFileDialog(folder, record("automated"));
	REQUIRE(ui.shell.fileDialogs().size() == 1);
	const uint64_t automatedId = ui.shell.fileDialogs().begin()->first;
	ui.shell.step(milliseconds(0));
	const uint64_t before = window.frames();
	REQUIRE(ui.shell.answerFileDialog(automatedId, {"/projects"}));
	REQUIRE(results.size() == 4);
	ui.shell.step(milliseconds(0));
	CHECK(window.frames() == before + 1);
}

TEST_CASE("work posted from any thread runs on the UI thread in the shell's next step, which it wakes", "[unit]")
{
	Ui ui{{primary()}};
	const ui::Window& window = ui.shell.open(at({100, 100, 800, 600}));
	ui.shell.step(milliseconds(0));
	const uint64_t frames = window.frames();
	const std::thread::id uiThread = std::this_thread::get_id();
	std::thread::id ranOn;
	int runs = 0;
	std::thread engine(
		[&]
		{
			ui.shell.post(
				[&]
				{
					ranOn = std::this_thread::get_id();
					++runs;
				});
		});
	engine.join();
	CHECK(runs == 0); // not before the shell steps
	CHECK(ui.windows.wakes() == 1);

	ui.shell.step(milliseconds(0));
	CHECK(runs == 1);
	CHECK(ranOn == uiThread);
	CHECK(window.frames() == frames + 1); // what the work changed shows in that step, in whichever window
	ui.shell.step(milliseconds(0));
	CHECK(runs == 1); // once
	CHECK(window.frames() == frames + 1);
}

TEST_CASE("work posted quietly draws only the windows it asks for, as automation's does (#745)", "[unit]")
{
	Ui ui{{primary()}};
	ui::Window& first = ui.shell.open(at({100, 100, 800, 600}));
	const ui::Window& second = ui.shell.open(at({200, 200, 400, 300}));
	ui.shell.step(milliseconds(0));
	const uint64_t firstFrames = first.frames();
	const uint64_t secondFrames = second.frames();

	int runs = 0;
	ui.shell.postQuietly([&runs] { ++runs; }); // reads, as ui_dom does
	ui.shell.step(milliseconds(0));
	CHECK(runs == 1);
	CHECK(first.frames() == firstFrames);
	CHECK(second.frames() == secondFrames);

	ui.shell.postQuietly([&first] { first.requestRender(); }); // input into the first window
	ui.shell.step(milliseconds(0));
	CHECK(first.frames() == firstFrames + 1);
	CHECK(second.frames() == secondFrames);

	// A window due for an update still draws when a quiet read updates its context first, as ui_dom does.
	second.context().RequestNextUpdate(0);
	ui.shell.postQuietly([&second] { second.context().Update(); });
	ui.shell.step(milliseconds(0));
	CHECK(second.frames() == secondFrames + 1);
	CHECK(first.frames() == firstFrames + 1);
}

TEST_CASE("the shell doesn't step inside one of its steps, e.g. for a script that waits in an event handler", "[unit]")
{
	Ui ui{{primary()}};
	ui.shell.open(at({100, 100, 800, 600}));
	bool refused = false;
	ui.shell.post(
		[&]
		{
			try
			{
				ui.shell.step(milliseconds(0));
			}
			catch (const std::logic_error&)
			{
				refused = true;
			}
		});
	ui.shell.step(milliseconds(0));
	CHECK(refused);
	ui.shell.step(milliseconds(0)); // steps as before once the step ended
}

TEST_CASE("the shell works and draws while the window system waits in an event loop of the OS's own (#3099)", "[unit]")
{
	// As while a menu of the macOS menu bar is open, or the user moves or resizes a window on Windows.
	Ui ui{{primary()}};
	const ui::Window& window = ui.shell.open(at({100, 100, 800, 600}));
	const ui::Window& other = ui.shell.open(at({200, 200, 400, 300}));
	ui.shell.step(milliseconds(0));
	const uint64_t frames = window.frames();
	const uint64_t otherFrames = other.frames();
	int posted = 0;
	int stepTasks = 0;
	int periodic = 0;
	bool refused = false;
	ui.shell.eachStep(
		[&]
		{
			++stepTasks;
			return false;
		});
	ui.shell.every(milliseconds(0), [&] { ++periodic; });
	bool looped = false;
	ui.windows.loopInside(
		[&](const std::function<void()>& frame)
		{
			REQUIRE(frame);
			frame();
			CHECK(stepTasks == 1);
			CHECK(periodic == 1);
			CHECK(window.frames() == frames); // nothing changed

			ui.shell.post([&] { ++posted; });
			CHECK(posted == 0);
			frame();
			CHECK(posted == 1);
			CHECK(stepTasks == 2);
			CHECK(window.frames() == frames + 1);
			CHECK(other.frames() == otherFrames + 1);

			// The window's new size shows before its Resized event, which waits for the loop's end.
			ui.windows.drag(window.id(), {100, 100, 1000, 700});
			frame();
			CHECK(window.pixelSize() == ui::Size{1000, 700});
			CHECK(window.context().GetDimensions() == Rml::Vector2i(1000, 700));
			CHECK(window.frames() == frames + 2);
			CHECK(other.frames() == otherFrames + 1);

			// Work still can't step: the shell is inside its step.
			ui.shell.post(
				[&]
				{
					try
					{
						ui.shell.step(milliseconds(0));
					}
					catch (const std::logic_error&)
					{
						refused = true;
					}
				});
			frame();
			CHECK(refused);
			looped = true;
		});
	ui.shell.step(milliseconds(0));
	CHECK(looped);
	CHECK(posted == 1); // once
	ui.shell.step(milliseconds(0));
}

TEST_CASE(
	"work that fails in an event loop of the OS's own fails the shell's step, not the OS's loop (#3099)", "[unit]")
{
	Ui ui{{primary()}};
	ui.shell.open(at({100, 100, 800, 600}));
	int stepTasks = 0;
	ui.shell.eachStep(
		[&]
		{
			++stepTasks;
			return false;
		});
	ui.shell.post([] { throw std::runtime_error("failed"); });
	ui.windows.loopInside(
		[&](const std::function<void()>& frame)
		{
			CHECK_NOTHROW(frame());
			CHECK_NOTHROW(frame()); // which does nothing any more
		});
	CHECK_THROWS_AS(ui.shell.step(milliseconds(0)), std::runtime_error);
	CHECK(stepTasks == 0);
	ui.shell.step(milliseconds(0)); // steps as before
	CHECK(stepTasks == 1);
}

TEST_CASE("work can quit the shell in an event loop of the OS's own (#3099)", "[unit]")
{
	Ui ui{{primary()}};
	ui.shell.open(at({100, 100, 800, 600}));
	ui.shell.post([&] { ui.shell.quit(); });
	ui.windows.loopInside(
		[&](const std::function<void()>& frame)
		{
			frame();
			CHECK(ui.windows.windowCount() == 0);
			frame();
		});
	CHECK(ui.shell.run() == 0);
	CHECK(!ui.shell.running());
}

TEST_CASE("the theme applies in every window, also in windows opened later, without loading documents again", "[unit]")
{
	Ui ui{{primary()}};
	const char* rml = R"(<rml><head><style>
		body { color: #000000; }
		@media (theme: day) { body { color: #ff0000; } }
		@media (theme: night) { body { color: #0000ff; } }
	</style></head><body/></rml>)";
	const auto load = [&](ui::Window& window)
	{
		Rml::ElementDocument* document = window.context().LoadDocumentFromMemory(rml);
		REQUIRE(document != nullptr);
		document->Show();
		return document;
	};
	ui::Window& first = ui.shell.open(at({100, 100, 800, 600}));
	Rml::ElementDocument* document = load(first);
	ui.shell.step(milliseconds(0));
	CHECK(ui.shell.theme().empty());
	CHECK(document->GetComputedValues().color() == Rml::Colourb(0, 0, 0));

	ui.shell.setTheme("day");
	CHECK(ui.shell.theme() == "day");
	CHECK(first.renderRequested());
	ui.shell.step(milliseconds(0));
	CHECK(document->GetComputedValues().color() == Rml::Colourb(255, 0, 0));
	ui.shell.setTheme("night");
	ui.shell.step(milliseconds(0));
	CHECK(first.context().GetDocument(0) == document); // the same document
	CHECK(document->GetComputedValues().color() == Rml::Colourb(0, 0, 255));

	ui::Window& second = ui.shell.open(at({200, 200, 800, 600}));
	const Rml::ElementDocument* other = load(second);
	ui.shell.step(milliseconds(0));
	CHECK(other->GetComputedValues().color() == Rml::Colourb(0, 0, 255));
}
