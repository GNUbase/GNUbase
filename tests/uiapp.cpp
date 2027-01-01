// SPDX-License-Identifier: GPL-3.0-or-later
#include "uiapp.h"

#include "app/headless.h"
#include "ui/rmlui.h"
#include "ui/sdlwindowsystem.h"
#include "ui/shell.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>

#if defined(__linux__) && defined(GNUBASE_SANITIZED)
#include <dlfcn.h>
#include <link.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace gnubase::test
{
	void useTestDisplay()
	{
#ifdef __linux__
		SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "offscreen", SDL_HINT_DEFAULT); // SDL_VIDEO_DRIVER wins
#endif
	}

	void gpuUnavailable(const ui::GpuUnavailable& error)
	{
		const char* require = std::getenv("GNUBASE_REQUIRE_GPU");
		if (require != nullptr && std::string(require) == "1")
			FAIL(error.what());
		SKIP(error.what());
	}

	void keepVulkanDriversLoaded()
	{
#if defined(__linux__) && defined(GNUBASE_SANITIZED)
		dl_iterate_phdr(
			[](dl_phdr_info* info, size_t /*size*/, void* /*data*/)
			{
				if (std::string(info->dlpi_name).find("libvulkan_") != std::string::npos) [[maybe_unused]]
					void* kept = dlopen(info->dlpi_name, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE);
				return 0;
			},
			nullptr);
#endif
	}

	std::filesystem::path patchedResources(const std::filesystem::path& folder, const std::string& document,
		const std::string& from, const std::string& to)
	{
		const std::filesystem::path resources = folder / "resources";
		std::filesystem::copy(GNUBASE_RESOURCES_DIR, resources, std::filesystem::copy_options::recursive);
		const std::filesystem::path file = resources / "ui" / document;
		std::string text = readText(file);
		const size_t at = text.find(from);
		INFO(file.u8string());
		REQUIRE(at != std::string::npos);
		text.replace(at, from.size(), to);
		std::ofstream(file, std::ios::binary) << text;
		return resources;
	}

	UiApp::UiApp(ui::Size size, std::vector<std::unique_ptr<midi::Backend>> midiBackends,
		std::vector<std::unique_ptr<audio::Backend>> audioBackends)
		: m_size(size)
	{
		start(std::move(midiBackends), std::move(audioBackends));
	}

	UiApp::UiApp(ui::Size size, std::filesystem::path resources) : m_size(size), m_resources(std::move(resources))
	{
		start(midi::makeBackends(), audio::makeBackends());
	}

	void UiApp::restart()
	{
		m_automation.reset();
		m_ui.reset();
		m_engine.reset();
		start(midi::makeBackends(), audio::makeBackends());
	}

	UiApp::UiApp(ui::Size size, bool pseudoLocalized) : m_size(size), m_pseudoLocalized(pseudoLocalized)
	{
		start(midi::makeBackends(), audio::makeBackends());
	}

	UiApp::UiApp(ui::Size size, std::vector<std::unique_ptr<midi::Backend>> midiBackends, bool pseudoLocalized)
		: m_size(size), m_pseudoLocalized(pseudoLocalized)
	{
		start(std::move(midiBackends), audio::makeBackends());
	}

	void UiApp::start(std::vector<std::unique_ptr<midi::Backend>> midiBackends,
		std::vector<std::unique_ptr<audio::Backend>> audioBackends)
	{
		m_engine =
			std::make_unique<engine::Engine>(std::move(audioBackends), m_settings.path(), std::move(midiBackends));
		std::ostringstream problems;
		// The dummy device, stopped: tests render offline and start it when they need real time.
		const bool ready = app::setUpEngine(*m_engine, app::Options{}, problems);
		INFO(problems.str());
		REQUIRE(ready);

		useTestDisplay();
		ui::WindowSpec main;
		main.size = m_size;
		main.hidden = true; // tests don't flash windows on the desktop
		try
		{
			m_ui = std::make_unique<app::AppUi>(*m_engine, m_resources, main, std::cout, 4, m_pseudoLocalized);
		}
		catch (const ui::GpuUnavailable& error)
		{
			gpuUnavailable(error);
		}
		keepVulkanDriversLoaded();
		m_ui->shell().showOsFileDialogs(false); // tests answer them (Shell::answerFileDialog)
		m_automation = std::make_unique<ui::Automation>(m_ui->shell());
		shell().step(std::chrono::milliseconds(0));
		// macOS fits a window to its monitor (#1078): the test lays out differently there than elsewhere.
		const ui::Rect opened = shell().bounds(m_ui->mainWindow().id());
		if (opened.width < m_size.width || opened.height < m_size.height)
			WARN("The main window opened at " << opened.width << "x" << opened.height << ", not at the " << m_size.width
											  << "x" << m_size.height << " asked for: the monitor is smaller.");
	}

	engine::Json UiApp::call(const std::string& command, const engine::Json& parameters)
	{
		std::cerr << "DEBUG call " << command << std::endl;
		const engine::Result result = engine::Client(*m_engine).call(command, parameters, g_waitTimeout);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	Rml::ElementDocument& UiApp::show(const std::string& name)
	{
		Rml::ElementDocument* document =
			main().context().LoadDocument(std::string(GNUBASE_TEST_DATA_DIR) + "/ui/" + name);
		REQUIRE(document != nullptr);
		document->Show();
		main().requestRender();
		shell().step(std::chrono::milliseconds(0));
		return *document;
	}

	bool UiApp::waitUntil(const std::function<bool()>& done, std::chrono::milliseconds timeout)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (true)
		{
			const bool late = std::chrono::steady_clock::now() >= deadline;
			try
			{
				if (done())
					return true;
			}
			catch (const engine::Json::exception&)
			{
				// The UI hasn't received the data done() reads yet, such as a display's project before its first
				// answer (#1499): not done yet. Past the deadline the error is the failure's message.
				if (late)
					throw;
			}
			if (late)
				return false;
			shell().step(std::chrono::milliseconds(10));
		}
	}

	void UiApp::setDpRatio(float ratio)
	{
		const float monitorScale = main().dpRatio() / shell().uiScale();
		shell().setUiScale(ratio / monitorScale);
		shell().step(std::chrono::milliseconds(0));
	}

	void UiApp::dragAcross(ui::WindowId source, const ui::Target& from, ui::WindowId target, ui::Point to)
	{
		auto* windows = dynamic_cast<ui::SdlWindowSystem*>(&shell().windowSystem());
		REQUIRE(windows != nullptr);
		std::string payload;
		windows->setWindowPositionsKnown(false);
		windows->setDragStarter(
			[&payload, source](ui::WindowId window, const std::string& dragged)
			{
				CHECK(window == source);
				payload = dragged;
				return true;
			});
		const auto send = [this](SDL_Event event)
		{
			REQUIRE(SDL_PushEvent(&event));
			shell().step(std::chrono::milliseconds(0));
		};
		// A pixel of the window in SDL's coordinates, its middle so that it is the same one again in pixels.
		const auto density = [](ui::WindowId window)
		{ return SDL_GetWindowPixelDensity(ui::SdlWindowSystem::sdlWindow(window)); };
		const auto drop = [&](SDL_EventType type)
		{
			SDL_Event event{};
			event.type = type;
			event.drop.windowID = target;
			event.drop.x = (static_cast<float>(to.x) + 0.5F) / density(target);
			event.drop.y = (static_cast<float>(to.y) + 0.5F) / density(target);
			if (type == SDL_EVENT_DROP_TEXT)
			{
				event.drop.source = ui::SdlWindowSystem::g_dragType;
				event.drop.data = payload.c_str();
			}
			send(event);
		};

		// The mouse leaves the window with the button held, which starts the drag; then SDL lets the button go.
		const ui::Point out{-20, 30};
		ui().press(source, from, ui::MouseButton::Left, {});
		auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
		REQUIRE(clock != nullptr);
		clock->advance(1.0); // past the drag delay, as Automation::drag does
		ui().move(source, {"", 0, out});
		SDL_Event motion{};
		motion.type = SDL_EVENT_MOUSE_MOTION;
		motion.motion.windowID = source;
		motion.motion.state = SDL_BUTTON_LMASK;
		motion.motion.x = static_cast<float>(out.x) / density(source);
		motion.motion.y = static_cast<float>(out.y) / density(source);
		send(motion);
		REQUIRE_FALSE(payload.empty());
		SDL_Event up{};
		up.type = SDL_EVENT_MOUSE_BUTTON_UP;
		up.button.windowID = source;
		up.button.button = SDL_BUTTON_LEFT;
		send(up);
		if (target != 0)
			for (const SDL_EventType type :
				{SDL_EVENT_DROP_BEGIN, SDL_EVENT_DROP_POSITION, SDL_EVENT_DROP_TEXT, SDL_EVENT_DROP_COMPLETE})
				drop(type);
		SDL_Event finished{};
		finished.type = SDL_EVENT_DRAG_FINISHED;
		finished.drop.windowID = source;
		send(finished);
		windows->setDragStarter({});
		windows->setWindowPositionsKnown(true);
	}

	ui::Image UiApp::screenshot(const std::string& name, ui::Size dp)
	{
		const std::optional<ui::Image> captured = shell().screenshot(main().id());
		REQUIRE(captured.has_value());
		const ui::Image& image = captured.value_or(ui::Image{});
		const auto width = static_cast<int>(static_cast<float>(dp.width) * main().dpRatio());
		const auto height = static_cast<int>(static_cast<float>(dp.height) * main().dpRatio());
		REQUIRE(image.width >= width);
		REQUIRE(image.height >= height);
		ui::Image cropped{width, height, {}};
		for (int row = 0; row < height; ++row)
		{
			const auto begin = image.pixels.begin() + (static_cast<ptrdiff_t>(row) * image.width * 4);
			cropped.pixels.insert(cropped.pixels.end(), begin, begin + (static_cast<ptrdiff_t>(width) * 4));
		}
		const std::filesystem::path folder = outputDirectory() / "ui";
		std::filesystem::create_directories(folder);
		CHECK(ui::writePng(cropped, folder / (name + ".png")));
		return cropped;
	}

	void UiApp::checkGolden(const std::string& name, const ui::Image& image, size_t oneIn)
	{
		const ImageDiff diff = compareWithGolden("ui/" + name, image, {8, image.pixels.size() / 4 / oneIn});
		INFO(diff.report);
		CHECK(diff.equal);
	}

	std::vector<std::string> UiApp::shownSections(const std::string& container)
	{
		std::vector<std::string> shown;
		Rml::Context& context = main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (const Rml::Element* sections = context.GetDocument(i)->GetElementById(container))
				for (int child = 0; child < sections->GetNumChildren(); ++child)
				{
					const Rml::Element* section = sections->GetChild(child);
					if (section->HasAttribute("section") && !section->IsClassSet("hidden") &&
						!section->IsClassSet("no-room"))
						shown.push_back(section->GetAttribute<Rml::String>("section", ""));
				}
		return shown;
	}

	namespace
	{
		Rml::Context& contextOf(UiApp& app, std::optional<ui::WindowId> window)
		{
			const ui::Window* found = window ? app.shell().find(*window) : &app.main();
			if (found == nullptr)
				throw std::invalid_argument("no such window");
			return found->context();
		}
	}

	namespace
	{
		// Messages as hex bytes, e.g. "[90 3c 64] [80 3c 00]".
		std::string describe(const std::vector<std::vector<int>>& messages)
		{
			std::ostringstream text;
			text << std::hex << std::setfill('0');
			for (std::size_t index = 0; index < messages.size(); ++index)
			{
				text << (index == 0 ? "[" : " [");
				for (std::size_t byte = 0; byte < messages[index].size(); ++byte)
					text << (byte == 0 ? "" : " ") << std::setw(2) << messages[index][byte];
				text << "]";
			}
			return messages.empty() ? "nothing" : text.str();
		}
	}

	NoteProbe::NoteProbe(UiApp& app, uint64_t track) : m_app(app)
	{
		app.call("audio.setDevice", {{"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 1}});
		const engine::Json tracks = app.call("project.get").at("tracks");
		const auto found = std::find_if(tracks.begin(), tracks.end(),
			[track](const engine::Json& each) { return each.at("id").get<uint64_t>() == track; });
		REQUIRE(found != tracks.end());
		app.call("channel.set", {{"channel", found->at("channel")}, {"instrument", "noteProbe"}});
		app.call("audio.render", {{"frames", 128}}); // the new graph
		app.call("midi.capture", {{"start", true}});
	}

	bool NoteProbe::plays(const std::vector<std::vector<int>>& expected)
	{
		const bool heard = m_app.waitUntil(
			[&]
			{
				m_app.call("audio.render", {{"frames", 128}});
				const engine::Json captured = m_app.call("midi.capture");
				for (const engine::Json& message : captured.at("captured"))
				{
					const auto bytes = message.at("bytes").get<std::vector<int>>();
					if ((bytes.at(0) & 0xE0) == 0x80)
						m_played.push_back(bytes);
				}
				return m_played == expected;
			});
		if (!heard)
			UNSCOPED_INFO("heard " << describe(m_played) << ", expected " << describe(expected));
		return heard;
	}

	double controlValue(UiApp& app, std::optional<ui::WindowId> window, const std::string& selector)
	{
		const engine::Json found = app.ui().dom(window, selector, 0).at("elements");
		REQUIRE(found.size() == 1);
		return std::stod(found.at(0).at("attributes").at("value").get<std::string>());
	}

	engine::Json selectOptions(UiApp& app, const std::string& selector, std::optional<ui::WindowId> window)
	{
		return app.ui().dom(window, selector, 0).at("elements").at(0).at("options");
	}

	std::string selectedOption(UiApp& app, const std::string& selector)
	{
		for (const engine::Json& option : selectOptions(app, selector))
			if (option.at("selected").get<bool>())
				return option.at("text").get<std::string>();
		return {};
	}

	double lateSteps(UiApp& app, std::optional<ui::WindowId> window, const std::string& selector, int steps,
		int direction, const std::function<void()>& step)
	{
		double value = controlValue(app, window, selector);
		for (int taken = 0; taken < steps; ++taken)
		{
			step();
			const double stepped = controlValue(app, window, selector);
			app.call("engine.version"); // after the commands that the step sent
			app.shell().step(std::chrono::milliseconds(0));
			const double now = controlValue(app, window, selector);
			INFO("step " << taken << ": from " << value << " to " << stepped << ", then " << now);
			CHECK((stepped - value) * direction < 0.0);
			CHECK(now == stepped);
			value = now;
		}
		return value;
	}

	LateDrag::LateDrag(UiApp& app, std::optional<ui::WindowId> window, std::string selector)
		: m_app(app), m_window(window), m_selector(std::move(selector)), m_context(contextOf(app, window))
	{
		const engine::Json found = app.ui().dom(window, m_selector, 0).at("elements");
		REQUIRE(found.size() == 1);
		const engine::Json& box = found.at(0).at("box");
		m_at = {box.at("x").get<int>() + (box.at("width").get<int>() / 2),
			box.at("y").get<int>() + (box.at("height").get<int>() / 2)};
		m_context.ProcessMouseMove(m_at.x, m_at.y, 0);
		m_context.ProcessMouseButtonDown(0, 0);
	}

	double LateDrag::move(int steps, int direction, int perAnswer)
	{
		return lateSteps(m_app, m_window, m_selector, steps, direction,
			[this, direction, perAnswer]
			{
				for (int step = 0; step < perAnswer; ++step)
					nudge(direction);
			});
	}

	void LateDrag::nudge(int direction)
	{
		m_moved += 2 * direction;
		m_context.ProcessMouseMove(m_at.x, m_at.y + m_moved, 0);
	}

	void LateDrag::release(bool stays)
	{
		const double dragged = value();
		m_context.ProcessMouseButtonUp(0, 0);
		for (int answer = 0; stays && answer < 3; ++answer)
		{
			m_app.call("engine.version");
			m_app.shell().step(std::chrono::milliseconds(0));
			CHECK(value() == dragged);
		}
	}
}
