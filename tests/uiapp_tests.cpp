// SPDX-License-Identifier: GPL-3.0-or-later
// UI tests of GNUbase's UI as the app shows it (#59), through the harness in uiapp.h: the app's own UI setup on the
// dummy device, driven with ui::Automation as MCP's UI tools drive it, with screenshots compared with golden images.
#include "uiapp.h"

#include "app/uitools.h"
#include "engine/document/snap.h"
#include "engine/time/tempomap.h"
#include "mcp/server.h"
#include "scripting/runtime.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/eventdisplay.h"
#include "ui/markers.h"
#include "ui/rmlui.h"
#include "ui/themes.h"
#include "ui/timeformat.h"
#include "ui/tracklist.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/Property.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	// Opens the rename dialog when the button is clicked, as an app's button would.
	struct DialogOpener final : Rml::EventListener
	{
		void ProcessEvent(Rml::Event& event) override
		{
			Rml::ElementDocument* dialog = event.GetCurrentElement()->GetContext()->LoadDocument(
				std::string(GNUBASE_TEST_DATA_DIR) + "/ui/automation-dialog.rml");
			REQUIRE(dialog != nullptr);
			dialog->Show(Rml::ModalFlag::Modal);
		}
	};

	ui::Target selector(const char* text)
	{
		return {text, 0, std::nullopt};
	}

	// The one element that the selector matches, as MCP's ui_dom shows it.
	Json element(test::UiApp& app, const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 0).at("elements");
		REQUIRE(found.size() == 1);
		return found[0];
	}

	size_t count(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements").size();
	}

	bool visible(test::UiApp& app, const std::string& selector)
	{
		return element(app, selector).at("visible").get<bool>();
	}

	bool hasClass(test::UiApp& app, const std::string& selector, const std::string& name)
	{
		const Json classes = element(app, selector).value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), name) != classes.end();
	}

	void click(test::UiApp& app, const ui::Target& target)
	{
		app.ui().click(std::nullopt, target, ui::MouseButton::Left, 1, {});
	}

	// The menu's item with that text, for the UI tools to click.
	ui::Target menuItem(test::UiApp& app, const std::string& menu, const std::string& text)
	{
		const std::string items = menu + " > menuitem";
		const Json found = app.ui().dom(std::nullopt, items, 0).at("elements");
		size_t i = 0;
		while (i < found.size() && found[i].value("text", "") != text)
			++i;
		INFO("the menu " << menu << " has no item " << text);
		REQUIRE(i < found.size());
		return {items, static_cast<int>(i), std::nullopt};
	}

	// Opens a menu with its button and clicks the item with that text, which closes the menu.
	void choose(test::UiApp& app, const char* button, const std::string& menu, const std::string& text)
	{
		click(app, selector(button));
		REQUIRE(visible(app, menu));
		click(app, menuItem(app, menu, text));
		CHECK(!visible(app, menu));
	}

	// The project window in a main window of 800 by 300 dp, at a dp ratio of 1.
	struct ProjectWindow
	{
		// The toolbar has room for its sections up to Grid Type at 800 dp (#1178).
		explicit ProjectWindow(int width = 800) : app{{width, 300}}, display(app.appUi().showProject())
		{
			app.setDpRatio(1.0F);
			app.shell().step(std::chrono::milliseconds(0));
		}

		test::UiApp app;
		ui::EventDisplay& display;
	};
}

TEST_CASE("UI tests run GNUbase's UI on the dummy device, with its fonts and theme, at a fixed dp ratio", "[ui]")
{
	test::UiApp app;
	CHECK(app.call("audio.get").at("device").at("backend") == "dummy");
	CHECK(app.shell().theme() == ui::g_defaultTheme);
	REQUIRE(app.shell().windows().size() == 1);
	CHECK(app.main().main());

	// The same dp ratio gives the same pixels on every monitor. The theme styles the document's first box.
	app.show("sample.rml");
	for (const int ratio : {1, 2})
	{
		app.setDpRatio(static_cast<float>(ratio));
		CHECK(app.main().dpRatio() == static_cast<float>(ratio));
		const std::string name = "app-sample-" + std::to_string(ratio) + "x";
		test::UiApp::checkGolden(name, app.screenshot(name, {320, 240}));
	}
}

TEST_CASE("macOS release builds draw without Metal's validation layer, debug builds with it", "[ui]")
{
	// The validation layer costs CPU time for every command, and the virtual GPU of CI's macOS runners aborts large
	// frames with it, such as the inspector's tests with an in-place editor (#2063). The variable must be set before
	// the first Metal device, which the UI's renderer creates.
	const test::UiApp app;
	const char* layer = std::getenv("MTL_DEBUG_LAYER");
#ifdef __APPLE__
#ifdef NDEBUG
	CHECK(std::string(layer != nullptr ? layer : "") == "0");
#else
	CHECK(std::string(layer != nullptr ? layer : "") == "1");
#endif
#else
	CHECK(layer == nullptr); // only SDL_GPU's Metal driver sets it
#endif
}

TEST_CASE("UI tests click through GNUbase's UI and read it back, as MCP's UI tools do", "[ui]")
{
	DialogOpener opener; // before the app, whose elements let go of it
	test::UiApp app;
	app.show("automation.rml").GetElementById("open")->AddEventListener(Rml::EventId::Click, &opener);

	CHECK(
		app.ui().click(std::nullopt, selector("#open"), ui::MouseButton::Left, 1, {}).at("element").at("id") == "open");
	const auto dialog = [&app] { return app.ui().dom(std::nullopt, "#message", 0).at("elements"); };
	REQUIRE(app.waitUntil([&dialog] { return !dialog().empty(); }));
	CHECK(dialog()[0].at("text") == "Enter a new name for Audio 01.");

	app.ui().click(std::nullopt, selector("#name"), ui::MouseButton::Left, 1, {});
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "Bass");
	CHECK(app.ui().dom(std::nullopt, "#name", 0).at("elements")[0].at("value") == "Bass");
	const ui::Image field = app.ui().screenshot(std::nullopt, selector("#name"));
	CHECK(field.width == static_cast<int>(200.0F * app.main().dpRatio()));
}

TEST_CASE("MCP's UI tools draw only the windows they change: reads draw none, input only its window (#745)", "[ui]")
{
	test::UiApp app;
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.appUi().mixer(1) != nullptr; }));
	const ui::Window* mixer = app.shell().find(app.appUi().mixerWindow(1));
	REQUIRE(mixer != nullptr);
	mcp::Server server{app.engine()};
	app::addUiTools(server, app.shell());
	// Calls the tool on another thread, as the HTTP server does, while this thread steps the shell as the UI's loop.
	const auto call = [&app, &server](const std::string& tool, const Json& arguments)
	{
		const std::string request = Json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
			{"params", {{"name", tool}, {"arguments", arguments}}}}
										.dump();
		std::future<std::optional<std::string>> answer =
			std::async(std::launch::async, [&server, request] { return server.handle(std::string_view(request)); });
		while (answer.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready)
			app.shell().step(std::chrono::milliseconds(0));
		const Json response = Json::parse(answer.get().value_or("{}"));
		INFO(tool << ": " << response.dump().substr(0, 300));
		CHECK(!response.at("result").at("isError").get<bool>());
	};
	// What opening the mixer changed, and the frames it draws (#2084): the answers to what the mixer asked the engine,
	// and the window layout, which the docking system saves at its next check twice a second once a window opened or
	// moved, e.g. when the window system places the new window. Its answer and the settings.changed that comes with
	// it draw every window. Each try saves the layout now, rather than at a check during the calls below, and it has
	// settled once nothing is out and a step drew neither window.
	const ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil(
		[&]
		{
			const uint64_t mainBefore = app.main().frames();
			const uint64_t mixerBefore = mixer->frames();
			app.shell().step(std::chrono::milliseconds(0));
			app.appUi().docking().saveWindows();
			return binding.waiting() == 0 && app.main().frames() == mainBefore && mixer->frames() == mixerBefore;
		}));

	const uint64_t mainFrames = app.main().frames();
	const uint64_t mixerFrames = mixer->frames();
	const Json inMixer = {{"window", mixer->id()}};
	call("ui_windows", Json::object());
	call("ui_dom", Json::object());
	call("ui_dom", inMixer);
	call("ui_screenshot", Json::object());
	call("ui_screenshot", inMixer);
	call("ui_wait", {{"window", mixer->id()}, {"selector", "body"}});
	CHECK(app.main().frames() == mainFrames);
	CHECK(mixer->frames() == mixerFrames);

	call("ui_move", {{"window", mixer->id()}, {"x", 10}, {"y", 10}});
	CHECK(app.main().frames() == mainFrames);
	CHECK(mixer->frames() > mixerFrames);
}

TEST_CASE("waitUntil waits on while what it reads isn't there yet, and fails with its error past the deadline", "[ui]")
{
	test::UiApp app;
	// A project the UI hasn't received yet is null JSON: reading it throws until it arrives (#1499).
	engine::Json project;
	int tries = 0;
	CHECK(app.waitUntil(
		[&]
		{
			if (++tries == 3)
				project = {{"tracks", engine::Json::array({1, 2})}};
			return project.at("tracks").size() == 2;
		}));
	CHECK(tries == 3);

	const engine::Json missing;
	CHECK_THROWS_AS(app.waitUntil([&] { return missing.at("tracks").empty(); }, std::chrono::milliseconds(50)),
		engine::Json::exception);
}

TEST_CASE("UI tests run the UI from another resources folder, which a restart keeps", "[ui]")
{
	const test::TempDir folder;
	const std::filesystem::path resources = test::patchedResources(
		folder.path(), "transport.rml", R"(command="locate.nextMarker")", R"(command="locate.nextMarkr")");

	// The transport panel's controls are refused, so it closes again; the time display, whose controls are fine,
	// opens from the same copy. A restart that fell back to GNUbase's resources would open the transport panel.
	test::UiApp app({800, 600}, resources);
	for (int run = 0; run < 2; ++run)
	{
		INFO((run == 0 ? "started" : "restarted"));
		app::AppUi& appUi = app.appUi();
		appUi.toggleTransportPanel();
		app.shell().step(std::chrono::milliseconds(0));
		CHECK(appUi.transportPanel() == nullptr);
		CHECK(app.shell().windows().size() == 1);
		appUi.toggleTimeDisplay();
		app.shell().step(std::chrono::milliseconds(0));
		CHECK(appUi.timeDisplay() != nullptr);
		CHECK(app.shell().windows().size() == 2);
		appUi.toggleTimeDisplay();
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(appUi.timeDisplay() == nullptr);
		if (run == 0)
			app.restart();
	}
}

TEST_CASE("settings changed through the engine restyle GNUbase's UI", "[ui]")
{
	test::UiApp app;
	app.show("widgets.rml");
	app.setDpRatio(1.0F);
	const ui::Image before = app.screenshot("app-theme-before", {560, 360});

	app.call("settings.set", {{"key", "ui.theme"}, {"value", "dark"}});
	REQUIRE(app.waitUntil([&app] { return app.shell().theme() == "dark"; }));
	const ui::Image dark = app.screenshot("app-theme-dark", {560, 360});
	CHECK(!test::compareImages(dark, before, {8}).equal);

	// ui.scale applies on top of the monitor's scale.
	const float monitorScale = app.main().dpRatio() / app.shell().uiScale();
	app.call("settings.set", {{"key", "ui.scale"}, {"value", 2.0}});
	REQUIRE(
		app.waitUntil([&app, monitorScale] { return std::abs(app.main().dpRatio() - (2.0F * monitorScale)) < 0.01F; }));
}

TEST_CASE("the project window shows events and the project cursor where the engine has them", "[ui]")
{
	test::UiApp app({800, 300});
	ui::EventDisplay& display = app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", false); // the image is the event display's
	app.setDpRatio(1.0F);
	app.call("project.set", {{"length", 60.0}}); // the overview line as the golden image has it
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	app.call("midiPart.add", // from 1 to 3 seconds at 120 BPM
		{{"track", track.at("id")}, {"position", 2 * time::g_ticksPerQuarter},
			{"length", 4 * time::g_ticksPerQuarter}});
	app.call("transport.locate", {{"position", 72000}}); // 1.5 seconds
	const auto element = [&app](const char* selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements").at(0); };
	REQUIRE(app.waitUntil(
		[&]
		{
			auto* lanes =
				dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
			return lanes != nullptr && !lanes->lanes().empty() && !lanes->lanes()[0].events.empty() &&
				display.cursor() == 1.5;
		}));
	app.shell().step(std::chrono::milliseconds(0));

	// As MCP's UI tools see it: the view in the canvas elements' attributes, the cursor 1.5 seconds right of the
	// lanes' left edge at 0.01 seconds per dp.
	const Json lanes = element("event-lanes.events");
	CHECK(lanes.at("attributes").at("scale") == "0.01");
	CHECK(element(".project-cursor").at("box").at("x").get<int>() - lanes.at("box").at("x").get<int>() == 150);
	test::UiApp::checkGolden("event-display", app.screenshot("event-display", {800, 300}));
	// The toolbar sections the image shows, which its tolerance could hide a button of (#1342). At 800 dp the time warp
	// button leaves no room for the grid type.
	CHECK(app.shownSections("toolbar") ==
		std::vector<std::string>{"tools", "autoScroll", "zoomPresets", "snap", "zones"});

	// Ctrl and the mouse wheel zoom in around the mouse, through the UI tools.
	const ui::Target over{
		"", 0, ui::Point{lanes.at("box").at("x").get<int>() + 150, lanes.at("box").at("y").get<int>() + 10}};
	app.ui().wheel(std::nullopt, over, 0.0F, -3.0F, {"ctrl"});
	CHECK(display.view().scale < 0.01);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(element(".project-cursor").at("box").at("x").get<int>() - lanes.at("box").at("x").get<int>() == 150);
}

TEST_CASE("the project window shows events' names and MIDI parts' notes and controllers at each track's height", "[ui]")
{
	// #1313 (reference manual pp. 1603-1604, 1607): names from Smallest Track Height to Show Name (28 dp), part
	// contents from Smallest Track Height to Show Data (20 dp), the notes over each part's pitch range.
	test::UiApp app({800, 300});
	ui::EventDisplay& display = app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", false); // the image is the event display's
	app.setDpRatio(1.0F);
	app.call("project.set", {{"length", 60.0}});
	const test::TempDir dir;
	test::Audio take;
	take.channels = 1;
	take.sampleRate = 48000;
	take.samples.resize(96000);
	for (size_t i = 0; i < take.samples.size(); ++i)
		take.samples[i] =
			static_cast<float>(0.5 * std::sin(2.0 * 3.14159265358979 * 220.0 * static_cast<double>(i) / 48000.0));
	const std::filesystem::path file = dir.path() / "Vocals.wav";
	test::writeWav(file, take);
	const Json audio = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip");
	app.call(
		"audioEvent.add", {{"track", audio.at("id")}, {"clip", clip.at("id")}, {"position", 24000}, {"length", 96000}});
	// The same part on three MIDI tracks, 20, 40 and 80 dp high: a rising line of notes and a pitch bend under it.
	std::vector<uint64_t> tracks;
	for (const char* name : {"Low", "Keys", "Tall"})
	{
		const auto track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
		tracks.push_back(track);
		const Json part =
			app.call("midiPart.add",
				   {{"track", track}, {"position", 0}, {"length", 8 * time::g_ticksPerQuarter}, {"name", name}})
				.at("part")
				.at("id");
		Json notes = Json::array();
		for (int i = 0; i < 8; ++i)
			notes.push_back({{"position", i * time::g_ticksPerQuarter}, {"length", time::g_ticksPerQuarter / 2},
				{"pitch", 60 + (i * 2)}, {"velocity", 0.8}});
		app.call("note.add", {{"part", part}, {"notes", notes}});
		Json bends = Json::array();
		for (int i = 0; i < 16; ++i)
			bends.push_back({{"position", i * time::g_ticksPerQuarter / 2}, {"type", "pitchBend"},
				{"value", static_cast<double>(i) / 15.0}});
		app.call("controller.add", {{"part", part}, {"controllers", bends}});
	}
	display.setTrackHeights({tracks[0]}, 20.0);
	display.setTrackHeights({tracks[2]}, 80.0);
	Rml::ElementDocument& document = *app.main().context().GetDocument(0);
	REQUIRE(app.waitUntil(
		[&]
		{
			auto* names = dynamic_cast<ui::EventNames*>(document.QuerySelector(".event-area event-names"));
			auto* contents = dynamic_cast<ui::PartContents*>(document.QuerySelector(".event-area part-contents"));
			auto* wave = dynamic_cast<ui::Waveform*>(document.QuerySelector(".waveforms waveform"));
			return names != nullptr && contents != nullptr && names->lanes().size() == 4 &&
				contents->lanes().size() == 4 && names->lanes()[0].names.size() == 1 &&
				names->lanes()[1].names.empty() && names->lanes()[3].names.size() == 1 &&
				contents->lanes()[1].parts.size() == 1 && contents->lanes()[3].parts.size() == 1 &&
				contents->lanes()[3].parts[0].controllers.size() == 16 && wave != nullptr && !wave->channels().empty();
		}));
	app.shell().step(std::chrono::milliseconds(0));
	test::UiApp::checkGolden("event-names-contents", app.screenshot("event-names-contents", {800, 300}));
}

TEST_CASE("the project window shows MIDI parts' notes as notation with Part Data Mode Scores", "[ui]")
{
	// #1313 (reference manual p. 1607): in Scores mode the notes of parts show as noteheads with stems on a staff,
	// in a 20 dp and an 80 dp track.
	test::UiApp app({800, 300});
	ui::EventDisplay& display = app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", false); // the image is the event display's
	app.setDpRatio(1.0F);
	app.call("project.set", {{"length", 60.0}});
	std::vector<uint64_t> tracks;
	for (const char* name : {"Low", "Scores"})
	{
		const auto track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
		tracks.push_back(track);
		const Json part =
			app.call("midiPart.add",
				   {{"track", track}, {"position", 0}, {"length", 8 * time::g_ticksPerQuarter}, {"name", name}})
				.at("part")
				.at("id");
		Json notes = Json::array();
		for (int i = 0; i < 8; ++i)
			notes.push_back({{"position", i * time::g_ticksPerQuarter}, {"length", time::g_ticksPerQuarter / 2},
				{"pitch", 60 + (i * 2)}, {"velocity", 0.8}});
		app.call("note.add", {{"part", part}, {"notes", notes}});
	}
	display.setTrackHeights({tracks[0]}, 20.0);
	display.setTrackHeights({tracks[1]}, 80.0);
	app.call("settings.set", {{"key", "ui.partDataMode"}, {"value", "scores"}});
	Rml::ElementDocument& document = *app.main().context().GetDocument(0);
	REQUIRE(app.waitUntil(
		[&]
		{
			auto* contents = dynamic_cast<ui::PartContents*>(document.QuerySelector(".event-area part-contents"));
			return contents != nullptr && contents->lanes().size() == 2 && contents->lanes()[0].parts.size() == 1 &&
				contents->lanes()[0].parts[0].scores && contents->lanes()[1].parts.size() == 1 &&
				contents->lanes()[1].parts[0].scores && contents->lanes()[1].parts[0].notes.size() == 8;
		}));
	app.shell().step(std::chrono::milliseconds(0));
	test::UiApp::checkGolden("event-scores", app.screenshot("event-scores", {800, 300}));
}

TEST_CASE("the project window shows a drum map's notes as percussion notation with Part Data Mode Scores", "[ui]")
{
	// #1838 (reference manual p. 1237): the GM Map's score settings on a drum beat with a fill.
	test::UiApp app({800, 300});
	ui::EventDisplay& display = app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", false); // the image is the event display's
	app.setDpRatio(1.0F);
	app.call("project.set", {{"length", 30.0}});
	const auto track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	app.call("track.set", {{"track", track}, {"drumMap", app.call("project.get").at("drumMaps").at(0).at("id")}});
	const Json part =
		app.call("midiPart.add",
			   {{"track", track}, {"position", 0}, {"length", 8 * time::g_ticksPerQuarter}, {"name", "Beat"}})
			.at("part")
			.at("id");
	Json notes = Json::array();
	const auto hit = [&notes](int eighth, int pitch, int length)
	{
		notes.push_back({{"position", eighth * time::g_ticksPerQuarter / 2},
			{"length", length * time::g_ticksPerQuarter / 2}, {"pitch", pitch}, {"velocity", 0.8}});
	};
	for (int eighth = 0; eighth < 8; ++eighth)
		hit(eighth, eighth == 7 ? 46 : 42, 1); // closed hi-hats and an open one
	for (const int beat : {0, 2})
	{
		hit(beat * 2, 36, 2);
		hit((beat * 2) + 2, 38, 2);
	}
	for (const auto& [eighth, pitch] : {std::pair<int, int>{8, 50}, {9, 48}, {10, 45}, {11, 41}, {12, 37}, {13, 56}})
		hit(eighth, pitch, 1); // toms, a side stick and a cowbell
	hit(14, 49, 4);            // a long crash
	app.call("note.add", {{"part", part}, {"notes", notes}});
	display.setTrackHeights({track}, 160.0);
	app.call("settings.set", {{"values", {{"ui.partDataMode", "scores"}, {"editing.useDrumEditor", false}}}});
	Rml::ElementDocument& document = *app.main().context().GetDocument(0);
	REQUIRE(app.waitUntil(
		[&]
		{
			auto* contents = dynamic_cast<ui::PartContents*>(document.QuerySelector(".event-area part-contents"));
			return contents != nullptr && contents->lanes().size() == 1 && contents->lanes()[0].parts.size() == 1 &&
				contents->lanes()[0].parts[0].scores && contents->lanes()[0].parts[0].percussion != nullptr &&
				contents->lanes()[0].parts[0].notes.size() == 19;
		}));
	app.shell().step(std::chrono::milliseconds(0));
	test::UiApp::checkGolden("event-drum-scores", app.screenshot("event-drum-scores", {800, 300}));
}

TEST_CASE("the project window shows the notes of parts on tracks with a drum map as drum symbols", "[ui]")
{
	// #1313 (reference manual pp. 1603, 1607): with Use Drum Editor when Drum Map is assigned on, the default, parts
	// on tracks with the project's GM map show diamonds at their notes' starts, in a 20 dp and an 80 dp track, in
	// rows in the map's order as the drum editor has them: the kick at the top, the hi-hat at the bottom.
	test::UiApp app({800, 300});
	ui::EventDisplay& display = app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", false); // the image is the event display's
	app.setDpRatio(1.0F);
	app.call("project.set", {{"length", 60.0}});
	const Json map = app.call("project.get").at("drumMaps").at(0).at("id");
	std::vector<uint64_t> tracks;
	for (const char* name : {"Low", "Drums"})
	{
		const auto track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
		tracks.push_back(track);
		app.call("track.set", {{"track", track}, {"drumMap", map}});
		const Json part =
			app.call("midiPart.add",
				   {{"track", track}, {"position", 0}, {"length", 8 * time::g_ticksPerQuarter}, {"name", name}})
				.at("part")
				.at("id");
		// A kick on one and three, a snare on two and four, closed hi-hats on every eighth.
		Json notes = Json::array();
		for (int i = 0; i < 16; ++i)
		{
			const int64_t at = i * time::g_ticksPerQuarter / 2;
			notes.push_back(
				{{"position", at}, {"length", time::g_ticksPerQuarter / 4}, {"pitch", 42}, {"velocity", 0.6}});
			if (i % 2 == 0)
				notes.push_back({{"position", at}, {"length", time::g_ticksPerQuarter / 4},
					{"pitch", i % 4 == 0 ? 36 : 38}, {"velocity", 0.8}});
		}
		app.call("note.add", {{"part", part}, {"notes", notes}});
	}
	display.setTrackHeights({tracks[0]}, 20.0);
	display.setTrackHeights({tracks[1]}, 80.0);
	Rml::ElementDocument& document = *app.main().context().GetDocument(0);
	REQUIRE(app.waitUntil(
		[&]
		{
			auto* contents = dynamic_cast<ui::PartContents*>(document.QuerySelector(".event-area part-contents"));
			return contents != nullptr && contents->lanes().size() == 2 && contents->lanes()[0].parts.size() == 1 &&
				contents->lanes()[0].parts[0].drums && contents->lanes()[1].parts.size() == 1 &&
				contents->lanes()[1].parts[0].drums && contents->lanes()[1].parts[0].notes.size() == 24;
		}));
	app.shell().step(std::chrono::milliseconds(0));
	test::UiApp::checkGolden("event-drum-symbols", app.screenshot("event-drum-symbols", {800, 300}));
}

TEST_CASE("the project window draws a musical and a linear grid behind the events, and a snap point line", "[ui]")
{
	// #412 (reference manual pp. 105, 109): an audio event from 1 to 3 seconds with its snap point at 2 seconds.
	test::UiApp app({800, 300});
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", false); // the image is the event display's
	app.setDpRatio(1.0F);
	app.call("project.set", {{"length", 60.0}});
	const test::TempDir dir;
	test::Audio take;
	take.sampleRate = 48000;
	take.samples.assign(96000, 0.0F);
	const std::filesystem::path file = dir.path() / "Silence.wav";
	test::writeWav(file, take);
	const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const Json event =
		app.call("audioEvent.add",
			   {{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 48000}, {"length", 96000}})
			.at("event")
			.at("id");
	app.call("event.setSnapPoint", {{"events", {event}}, {"position", 96000}});
	app.call("snap.set", {{"grid", "beat"}});
	Rml::ElementDocument& document = *app.main().context().GetDocument(0);
	const auto lines = [&document](const char* kind)
	{
		auto* lanes = dynamic_cast<ui::EventLanes*>(document.QuerySelector(std::string("event-lanes.") + kind));
		return lanes == nullptr || lanes->lanes().empty() ? std::vector<ui::TimeSpan>() : lanes->lanes()[0].events;
	};
	const auto has = [&lines](double seconds)
	{
		const std::vector<ui::TimeSpan> grid = lines("grid-lines");
		return std::any_of(grid.begin(), grid.end(),
			[seconds](const ui::TimeSpan& line) { return std::abs(line.start - seconds) < 1e-6; });
	};
	REQUIRE(app.waitUntil([&] { return lines("snap-points").size() == 1 && has(0.5); }));
	app.shell().step(std::chrono::milliseconds(0));
	test::UiApp::checkGolden("event-grid-beats", app.screenshot("event-grid-beats", {800, 300}));
	app.call("snap.set", {{"format", "seconds"}, {"grid", "100ms"}});
	REQUIRE(app.waitUntil([&] { return has(0.1); }));
	app.shell().step(std::chrono::milliseconds(0));
	test::UiApp::checkGolden("event-grid-seconds", app.screenshot("event-grid-seconds", {800, 300}));
}

TEST_CASE(
	"the project window shows events in their colors, and colored ones selected and muted, as the theme says", "[ui]")
{
	// #1332: the default theme fills colored events at own-fill-opacity, tints their outline and their waveform, and
	// keeps the selected and muted looks for colored events too.
	test::UiApp app({800, 300});
	ui::EventDisplay& display = app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", false); // the image is the event display's
	app.setDpRatio(1.0F);
	app.call("project.set", {{"length", 60.0}});
	const test::TempDir dir;
	test::Audio take; // a 220 Hz tone fading out over two seconds
	take.channels = 1;
	take.sampleRate = 48000;
	take.samples.resize(96000);
	for (size_t i = 0; i < take.samples.size(); ++i)
	{
		const double t = static_cast<double>(i) / 48000.0;
		take.samples[i] = static_cast<float>(0.9 * (1.0 - (t / 2.0)) * std::sin(2.0 * 3.14159265358979 * 220.0 * t));
	}
	const std::filesystem::path file = dir.path() / "tone.wav";
	test::writeWav(file, take);
	const Json audio =
		app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"color", "#e0505a"}}).at("track");
	const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip");
	app.call(
		"audioEvent.add", {{"track", audio.at("id")}, {"clip", clip.at("id")}, {"position", 24000}, {"length", 96000}});
	const Json midi = app.call("track.add", {{"type", "midi"}, {"color", "#50c878"}}).at("track");
	const auto part = [&app, &midi](int64_t quarter)
	{
		return app
			.call("midiPart.add",
				{{"track", midi.at("id")}, {"position", quarter * time::g_ticksPerQuarter},
					{"length", 2 * time::g_ticksPerQuarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	};
	part(0); // all three in view
	const uint64_t selected = part(3);
	const uint64_t muted = part(6);
	app.call("event.set", {{"events", {muted}}, {"mute", true}});
	const Json themed = app.call("track.add", {{"type", "midi"}}).at("track"); // no color: the theme's look
	app.call("midiPart.add",
		{{"track", themed.at("id")}, {"position", 3 * time::g_ticksPerQuarter},
			{"length", 4 * time::g_ticksPerQuarter}});
	Rml::ElementDocument& document = *app.main().context().GetDocument(0);
	REQUIRE(app.waitUntil(
		[&]
		{
			display.select({selected});
			auto* lanes = dynamic_cast<ui::EventLanes*>(document.QuerySelector("event-lanes.events"));
			auto* mutes = dynamic_cast<ui::EventLanes*>(document.QuerySelector("event-lanes.muted-events"));
			auto* wave = dynamic_cast<ui::Waveform*>(document.QuerySelector(".waveforms waveform"));
			const auto shown = [](const ui::EventLanes* canvas)
			{
				return canvas != nullptr &&
					std::any_of(canvas->lanes().begin(), canvas->lanes().end(),
						[](const ui::EventLanes::Lane& lane) { return !lane.events.empty(); });
			};
			return shown(lanes) && lanes->lanes().size() == 3 && shown(mutes) && wave != nullptr &&
				!wave->channels().empty() && display.selection() == std::vector<uint64_t>{selected};
		}));
	app.shell().step(std::chrono::milliseconds(0));
	test::UiApp::checkGolden("event-colors", app.screenshot("event-colors", {800, 300}));
	CHECK(app.shownSections("toolbar") ==
		std::vector<std::string>{"tools", "autoScroll", "zoomPresets", "snap", "zones"});
}

TEST_CASE(
	"the project window in the default theme shows its transport bar, inspector sections and zones as panels", "[ui]")
{
	// #1342: the default theme's flat bars, the transport bar's buttons and plain displays, the inspector's section
	// headers, and the left zone beside the main zone as rounded panels with the window's background between them.
	// Without the locators, the locator range and the punch points, the transport bar's other sections fit the image,
	// the plain tempo and the signature too (#1711).
	test::UiApp app({1000, 680}); // CI's screens are 1024 pixels wide, and macOS opens windows at most 684 tall
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.call("project.set", {{"length", 60.0}});
	app.appUi().docking().setVisible("project", "transportBar", true);
	for (const char* section : {"locators", "locatorRange", "punchPoints"})
		app.appUi().docking().setSectionHidden("project", "transport", section, true);
	app.ui().key(std::nullopt, "Mod+Alt+L");
	const uint64_t guitar = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}, {"color", "#e12ad8"}})
								.at("track")
								.at("id")
								.get<uint64_t>();
	app.call("track.add", {{"type", "midi"}, {"name", "Keys"}});
	ui::TrackList& list = *app.appUi().trackList();
	REQUIRE(app.waitUntil(
		[&]
		{
			list.select({guitar}); // until the list has the track
			return visible(app, "#left-zone") && visible(app, "#transport-bar") &&
				count(app, ".track-list listitem") == 2 && list.selection() == std::vector<uint64_t>{guitar} &&
				visible(app, ".inspector-section[section=basics] button.section-header");
		}));
	app.shell().step(std::chrono::milliseconds(0));
	test::UiApp::checkGolden("default-theme-window", app.screenshot("default-theme-window", {1000, 680}));
	CHECK(app.shownSections("toolbar") ==
		std::vector<std::string>{"tools", "autoScroll", "zoomPresets", "snap", "gridType", "zones"});
	CHECK(app.shownSections("transport-bar") ==
		std::vector<std::string>{"transportControls", "timeDisplays", "tempoSignature", "click"});
	const Json bar = element(app, "#transport-bar").at("box");
	const Json click = element(app, "#transport-bar [section=click]").at("box");
	CHECK(
		click.at("x").get<int>() + click.at("width").get<int>() <= bar.at("x").get<int>() + bar.at("width").get<int>());
}

TEST_CASE("the project cursor and the cross-hair cursor are drawn only inside the event display's time area", "[ui]")
{
	// CI's window size, with the left zone and the track list left of the event display and the right zone right of it
	// (#731, #788).
	test::UiApp app({1024, 600});
	ui::EventDisplay& display = app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.ui().key(std::nullopt, "Mod+Alt+L");
	app.ui().key(std::nullopt, "Mod+Alt+R");
	app.call("track.add", {{"type", "midi"}});
	app.call("transport.locate", {{"position", 72000}}); // 1.5 seconds: 150 dp into the view at 0.01 seconds per dp
	REQUIRE(app.waitUntil(
		[&app, &display]
		{
			return visible(app, "#left-zone") && visible(app, "#right-zone") &&
				count(app, ".track-list listitem") == 1 && display.cursor() == 1.5;
		}));
	app.shell().step(std::chrono::milliseconds(0));
	const auto x = [&app](const char* selector) { return element(app, selector).at("box").at("x").get<int>(); };
	const int timelineLeft = x(".event-display .timeline");
	const int timelineRight = timelineLeft + element(app, ".event-display .timeline").at("box").at("width").get<int>();
	CHECK(x(".event-display .project-cursor") - timelineLeft == 150);
	// 400 dp left of the timeline is past the track list and its splitter, inside the left zone.
	const int leftZoneLeft = x("#left-zone");
	const int leftZoneRight = leftZoneLeft + element(app, "#left-zone").at("box").at("width").get<int>();
	CHECK(leftZoneLeft < timelineLeft - 400);
	CHECK(timelineLeft - 400 < leftZoneRight);

	// The zones beside the event display as they look with the cursor inside the view; it must never change them.
	const ui::Image leftZone = app.ui().screenshot(std::nullopt, selector("#left-zone"));
	const ui::Image trackList = app.ui().screenshot(std::nullopt, selector("#track-list"));
	const ui::Image rightZone = app.ui().screenshot(std::nullopt, selector("#right-zone"));
	const auto unchanged = [&app, &leftZone, &trackList, &rightZone]
	{
		app.shell().step(std::chrono::milliseconds(0));
		for (const auto& [zone, before] : {std::pair{"#left-zone", &leftZone}, std::pair{"#track-list", &trackList},
				 std::pair{"#right-zone", &rightZone}})
		{
			const test::ImageDiff diff =
				test::compareImages(app.ui().screenshot(std::nullopt, selector(zone)), *before, {});
			INFO(zone << ": " << diff.report);
			CHECK(diff.equal);
		}
	};

	// The view scrolled right past the cursor: 100 dp left of the view's start, it would be over the track list.
	display.scrollTo(2.5);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(x(".event-display .project-cursor") == timelineLeft - 100);
	unchanged();

	// 400 dp left of the view's start, it would be over the left zone.
	display.scrollTo(5.5);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(x(".event-display .project-cursor") == timelineLeft - 400);
	unchanged();

	// The cursor 100 dp right of the view's end, where it would be over the right zone.
	display.scrollTo(0.0);
	const int64_t end = std::llround((display.visibleLength() + 1.0) * 48000.0);
	app.call("transport.locate", {{"position", end}});
	REQUIRE(app.waitUntil([&display, end] { return display.cursor() == static_cast<double>(end) / 48000.0; }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(x(".event-display .project-cursor") == timelineRight + 100);
	unchanged();

	// The vertical cross-hair cursor shows over the event lanes. Nothing moves it outside them, but if anything did,
	// it would be clipped as the project cursor is: left of the lanes over the track list and the left zone, right of
	// them over the right zone.
	const Json lanes = element(app, "event-lanes.events").at("box");
	app.ui().move(std::nullopt, {"", 0, ui::Point{lanes.at("x").get<int>() + 50, lanes.at("y").get<int>() + 10}});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(visible(app, ".cross-hair-vertical"));
	CHECK(x(".cross-hair-vertical") == timelineLeft + 50);
	Rml::Element* vertical = app.main().context().GetDocument(0)->QuerySelector(".cross-hair-vertical");
	REQUIRE(vertical != nullptr);
	for (const int left : {-100, -400, timelineRight - timelineLeft + 100})
	{
		INFO(left);
		vertical->SetProperty(Rml::PropertyId::Left, Rml::Property(static_cast<float>(left), Rml::Unit::DP));
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(visible(app, ".cross-hair-vertical"));
		unchanged();
	}
}

TEST_CASE("the ruler's time format menu opens from its arrow button and with a right click in the ruler", "[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	CHECK(!visible(app, "#ruler-format-menu"));

	// The arrow at the ruler's right end opens it; the ruler's format is checked.
	click(app, selector(".ruler-format"));
	REQUIRE(visible(app, "#ruler-format-menu"));
	CHECK(hasClass(app, "#ruler-format-menu > [format=barsBeats]", "checked"));
	click(app, menuItem(app, "#ruler-format-menu", "Seconds"));
	CHECK(window.display.rulerFormat() == ui::TimeFormat::Seconds);
	CHECK(element(app, ".timeline-ruler").at("attributes").at("format") == "seconds");
	CHECK(hasClass(app, "#ruler-format-menu > [format=seconds]", "checked"));
	CHECK(!hasClass(app, "#ruler-format-menu > [format=barsBeats]", "checked"));

	// A right click anywhere in the ruler opens it at the mouse.
	const Json ruler = element(app, ".timeline-ruler").at("box");
	const ui::Point at{ruler.at("x").get<int>() + 100, ruler.at("y").get<int>() + 4};
	app.ui().click(std::nullopt, {"", 0, at}, ui::MouseButton::Right, 1, {});
	REQUIRE(visible(app, "#ruler-format-menu"));
	CHECK(element(app, "#ruler-format-menu").at("box").at("x") == at.x);
	const std::vector<std::pair<std::string, ui::TimeFormat>> formats = {{"Timecode", ui::TimeFormat::Timecode},
		{"Samples", ui::TimeFormat::Samples}, {"fps (User)", ui::TimeFormat::UserFrames},
		{"Bars+Beats", ui::TimeFormat::BarsBeats}};
	for (const auto& [text, format] : formats)
	{
		if (!visible(app, "#ruler-format-menu"))
			click(app, selector(".ruler-format"));
		click(app, menuItem(app, "#ruler-format-menu", text));
		CHECK(window.display.rulerFormat() == format);
	}
	CHECK(app.call("project.get").at("timeFormat") == "barsBeats");

	// With Ctrl (Cmd), a format is the primary time format too, for all windows (reference manual p. 69).
	app.call("track.add", {{"type", "marker"}});
	app.call("marker.add", {{"position", 2 * time::g_ticksPerQuarter}}); // one second
	app.call("transport.locate", {{"position", 48000}});
	app.ui().key(std::nullopt, "Mod+M");
	REQUIRE(app.waitUntil(
		[&app] { return app.appUi().markers() != nullptr && app.appUi().markers()->markers().size() == 1; }));
	ui::Window* markersWindow = app.shell().find(app.appUi().markersWindow());
	REQUIRE(markersWindow != nullptr);
	Rml::ElementDocument* markersDocument = markersWindow->context().GetDocument(0);
	REQUIRE(markersDocument != nullptr);
	auto* markerPosition =
		dynamic_cast<Rml::ElementFormControl*>(markersDocument->QuerySelector("#marker-rows .position input"));
	REQUIRE(markerPosition != nullptr);
	CHECK(markerPosition->GetValue() == "0001.03.01.000");
	Rml::Element* primaryTime = app.main().context().GetDocument(0)->QuerySelector("#primary-time");
	REQUIRE(primaryTime != nullptr);
	const size_t undoSteps = app.call("history.get").at("steps").size();
	click(app, selector(".ruler-format"));
	app.ui().click(std::nullopt, menuItem(app, "#ruler-format-menu", "Timecode"), ui::MouseButton::Left, 1, {"ctrl"});
	CHECK(window.display.rulerFormat() == ui::TimeFormat::Timecode);
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("timeFormat") == "timecode"; }));
	REQUIRE(
		app.waitUntil([primaryTime] { return primaryTime->GetAttribute<Rml::String>("value", "") == "00:00:01:00"; }));
	REQUIRE(app.waitUntil(
		[markersDocument]
		{
			auto* input =
				dynamic_cast<Rml::ElementFormControl*>(markersDocument->QuerySelector("#marker-rows .position input"));
			return input != nullptr && input->GetValue() == "00:00:01:00";
		}));
	CHECK(app.call("history.get").at("steps").size() == undoSteps);
	click(app, selector(".ruler-format"));
	click(app, menuItem(app, "#ruler-format-menu", "Samples"));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.display.rulerFormat() == ui::TimeFormat::Samples);
	CHECK(app.call("project.get").at("timeFormat") == "timecode");
}

TEST_CASE("the ruler's context menu turns grid line emphasis from the metronome click pattern on and off", "[ui]")
{
	// Reference manual p. 320: Use Metronome Click Pattern Level for Grid Line Emphasis, the snap setting
	// clickPatternEmphasis, which makes no undo step.
	ProjectWindow window;
	test::UiApp& app = window.app;
	const std::string item = "Use Metronome Click Pattern Level for Grid Line Emphasis";
	const char* const checked = "#ruler-format-menu > [click-emphasis]";
	const size_t undoSteps = app.call("history.get").at("steps").size();
	click(app, selector(".ruler-format"));
	REQUIRE(visible(app, "#ruler-format-menu"));
	CHECK(!hasClass(app, checked, "checked"));
	click(app, menuItem(app, "#ruler-format-menu", item));
	REQUIRE(app.waitUntil([&app] { return app.call("snap.get").at("clickPatternEmphasis") == true; }));
	// The item shows the engine's setting.
	REQUIRE(app.waitUntil([&app, checked] { return hasClass(app, checked, "checked"); }));
	click(app, selector(".ruler-format"));
	REQUIRE(visible(app, "#ruler-format-menu"));
	CHECK(window.display.rulerFormat() == ui::TimeFormat::BarsBeats); // the format stays
	click(app, menuItem(app, "#ruler-format-menu", item));
	REQUIRE(app.waitUntil([&app] { return app.call("snap.get").at("clickPatternEmphasis") == false; }));

	// Another client's change shows in the menu.
	REQUIRE(app.waitUntil([&app, checked] { return !hasClass(app, checked, "checked"); }));
	app.call("snap.set", {{"clickPatternEmphasis", true}});
	REQUIRE(app.waitUntil([&app, checked] { return hasClass(app, checked, "checked"); }));
	CHECK(app.call("history.get").at("steps").size() == undoSteps);
}

TEST_CASE("the zoom presets menu adds, applies and organizes presets, and zooms full and to cycle markers", "[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	ui::EventDisplay& display = window.display;
	const auto presets = [&app] { return app.call("settings.get", {{"key", "ui.zoomPresets"}}).at("value"); };

	// Add: the zoom as it is, under a name typed into a dialog. Escape cancels it.
	display.zoomTo(0.0, 4.0);
	choose(app, "#zoom-presets", "#zoom-presets-menu", "Add...");
	REQUIRE(app.waitUntil([&app] { return count(app, "#zoom-preset-name") == 1; }));
	CHECK(element(app, "#zoom-preset-name").at("attributes").value("title", "") == "Name");
	app.ui().text(std::nullopt, "Detail");
	app.ui().key(std::nullopt, "Escape");
	REQUIRE(app.waitUntil([&app] { return count(app, "#zoom-preset-name") == 0; }));
	choose(app, "#zoom-presets", "#zoom-presets-menu", "Add...");
	REQUIRE(app.waitUntil([&app] { return count(app, "#zoom-preset-name") == 1; }));
	app.ui().text(std::nullopt, "Detail");
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil([&display] { return display.zoomPresets().size() == 1; }));
	CHECK(presets() == Json::array({{{"name", "Detail"}, {"seconds", 4.0}}}));

	// The presets come first in the menu; one applies, keeping the left edge.
	display.zoomFull();
	display.scrollTo(7.0);
	choose(app, "#zoom-presets", "#zoom-presets-menu", "Detail");
	CHECK(display.visibleLength() == Catch::Approx(4.0));
	CHECK(display.view().start == Catch::Approx(7.0));
	choose(app, "#zoom-presets", "#zoom-presets-menu", "Zoom Full");
	CHECK(display.view().start == 0.0);
	CHECK(display.visibleLength() == Catch::Approx(ui::g_defaultProjectLength));

	// The project's cycle markers follow Zoom Full; one zooms to its range.
	app.call("marker.add",
		{{"type", "cycle"}, {"name", "Chorus"}, {"position", 8 * time::g_ticksPerQuarter},
			{"end", 16 * time::g_ticksPerQuarter}}); // from 4 to 8 seconds at 120 BPM
	REQUIRE(app.waitUntil([&app] { return count(app, "#zoom-presets-menu > menuitem[cycle-marker]") == 1; }));
	choose(app, "#zoom-presets", "#zoom-presets-menu", "Chorus");
	CHECK(display.view().start == Catch::Approx(4.0));
	CHECK(display.visibleLength() == Catch::Approx(4.0));

	// Organize: a dialog lists the presets to rename and delete; OK applies the changes, Cancel drops them.
	app.call("settings.set",
		{{"key", "ui.zoomPresets"},
			{"value",
				Json::array({{{"name", "Detail"}, {"seconds", 4.0}}, {{"name", "Overview"}, {"seconds", 120.0}}})}});
	REQUIRE(app.waitUntil([&app] { return count(app, "#zoom-presets-menu > menuitem[preset]") == 2; }));
	const auto organize = [&app]
	{
		choose(app, "#zoom-presets", "#zoom-presets-menu", "Organize...");
		REQUIRE(app.waitUntil([&app] { return count(app, "#zoom-presets-dialog") == 1; }));
		REQUIRE(count(app, "#zoom-presets-dialog .preset") == 2);
	};
	organize();
	click(app, {"#zoom-presets-dialog .preset button", 1, std::nullopt});
	CHECK(!visible(app, "#zoom-presets-dialog .preset.deleted"));
	click(app, selector("#zoom-presets-dialog [result=cancel]"));
	REQUIRE(app.waitUntil([&app] { return count(app, "#zoom-presets-dialog") == 0; }));
	CHECK(display.zoomPresets().size() == 2);

	organize();
	click(app, {"#zoom-presets-dialog .preset input", 0, std::nullopt});
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "Close-up");
	click(app, {"#zoom-presets-dialog .preset button", 1, std::nullopt}); // deletes Overview
	click(app, selector("#zoom-presets-dialog button.primary"));
	REQUIRE(app.waitUntil([&app] { return count(app, "#zoom-presets-dialog") == 0; }));
	CHECK(display.zoomPresets() == Json::array({{{"name", "Close-up"}, {"seconds", 4.0}}}));
	REQUIRE(app.waitUntil([&] { return presets() == display.zoomPresets(); }));
	REQUIRE(app.waitUntil([&app] { return count(app, "#zoom-presets-menu > menuitem[preset]") == 1; }));
	click(app, selector("#zoom-presets"));
	CHECK(element(app, "#zoom-presets-menu > menuitem[preset]").at("text") == "Close-up");
}

TEST_CASE("the zoom presets organize dialog applies changes together and shows a refusal", "[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	ui::EventDisplay& display = window.display;
	const auto presets = [&app] { return app.call("settings.get", {{"key", "ui.zoomPresets"}}).at("value"); };
	const auto menuNames = [&app]
	{
		std::vector<std::string> names;
		const Json items = app.ui().dom(std::nullopt, "#zoom-presets-menu > menuitem[preset]", 0).at("elements");
		for (const Json& item : items)
			names.push_back(item.value("text", std::string()));
		return names;
	};
	const auto openOrganize = [&app]
	{
		choose(app, "#zoom-presets", "#zoom-presets-menu", "Organize...");
		REQUIRE(app.waitUntil([&app] { return count(app, "#zoom-presets-dialog") == 1; }));
		REQUIRE(count(app, "#zoom-presets-dialog .preset") == 2);
	};
	const auto renameRow = [&app](int row, const char* name)
	{
		click(app, {"#zoom-presets-dialog .preset input", row, std::nullopt});
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, name);
	};
	const auto closeOrganize = [&app]
	{
		click(app, selector("#zoom-presets-dialog button.primary"));
		REQUIRE(app.waitUntil([&app] { return count(app, "#zoom-presets-dialog") == 0; }));
	};
	const Json a = {{"name", "A"}, {"seconds", 1.0}};
	const Json b = {{"name", "B"}, {"seconds", 2.0}};
	app.call("settings.set", {{"key", "ui.zoomPresets"}, {"value", Json::array({a, b})}});
	REQUIRE(app.waitUntil([&app] { return count(app, "#zoom-presets-menu > menuitem[preset]") == 2; }));

	// Swapping the names goes to the engine as one command and succeeds.
	openOrganize();
	renameRow(0, "B");
	renameRow(1, "A");
	closeOrganize();
	const Json swapped = Json::array({{{"name", "B"}, {"seconds", 1.0}}, {{"name", "A"}, {"seconds", 2.0}}});
	REQUIRE(app.waitUntil([&] { return presets() == swapped; }));
	REQUIRE(app.waitUntil([&display, &swapped] { return display.zoomPresets() == swapped; }));
	REQUIRE(app.waitUntil([&] { return menuNames() == std::vector<std::string>{"B", "A"}; }));

	// A rename onto a preset that stays is refused: the error shows, and the presets stay as the engine has them.
	openOrganize();
	renameRow(0, "A");
	closeOrganize();
	REQUIRE(app.waitUntil([&app] { return visible(app, "#edit-refused"); }));
	CHECK(
		element(app, "#edit-refused").value("text", std::string()).find("a zoom preset A exists") != std::string::npos);
	REQUIRE(app.waitUntil([&] { return presets() == swapped; }));
	REQUIRE(app.waitUntil([&display, &swapped] { return display.zoomPresets() == swapped; }));
	REQUIRE(app.waitUntil([&] { return menuNames() == std::vector<std::string>{"B", "A"}; }));
}

TEST_CASE("the auto-scroll button switches auto-scroll, its menu sets the mode, and it shows suspension", "[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	ui::EventDisplay& display = window.display;

	click(app, selector("#auto-scroll"));
	CHECK(display.autoScroll());
	CHECK(hasClass(app, "#auto-scroll", "checked"));

	// The settings menu sets the mode and whether editing suspends auto-scroll, each checked while it's on.
	click(app, selector("#auto-scroll-settings"));
	CHECK(hasClass(app, "#page-scroll", "checked"));
	CHECK(!hasClass(app, "#stationary-cursor", "checked"));
	click(app, selector("#stationary-cursor"));
	CHECK(display.autoScrollMode() == ui::AutoScrollMode::Stationary);
	choose(app, "#auto-scroll-settings", "#auto-scroll-menu", "Suspend Auto-Scroll when Editing");
	CHECK(display.suspendAutoScrollWhenEditing());
	click(app, selector("#auto-scroll-settings"));
	CHECK(hasClass(app, "#stationary-cursor", "checked"));
	CHECK(!hasClass(app, "#page-scroll", "checked"));
	CHECK(hasClass(app, "#suspend-auto-scroll", "checked"));
	app.ui().key(std::nullopt, "Escape");

	// While playing, a click in the event lanes suspends auto-scroll, which the button shows; a click on the button
	// resumes it.
	app.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
	app.call("audio.start");
	app.call("transport.play");
	app.call("transport.locate", {{"position", 48000 * 30}});
	REQUIRE(app.waitUntil([&display] { return display.view().start > 20.0; })); // the cursor in the middle
	const Json lanes = element(app, "event-lanes.events").at("box");
	click(app, {"", 0, ui::Point{lanes.at("x").get<int>() + 100, lanes.at("y").get<int>() + 10}});
	CHECK(display.autoScrollSuspended());
	CHECK(hasClass(app, "#auto-scroll", "suspended"));
	click(app, selector("#auto-scroll"));
	CHECK(display.autoScroll());
	CHECK(!display.autoScrollSuspended());
	CHECK(hasClass(app, "#auto-scroll", "checked"));
	CHECK(!hasClass(app, "#auto-scroll", "suspended"));

	// Another click switches it off.
	click(app, selector("#auto-scroll"));
	CHECK(!display.autoScroll());
	CHECK(!hasClass(app, "#auto-scroll", "checked"));
	app.call("transport.stop");
	app.call("audio.stop");
}

TEST_CASE("the snap buttons, the snap and grid type menus and J change the project's snap settings", "[ui]")
{
	// Wide enough for the grid type's section next to the snap type's longest name.
	ProjectWindow window(1024);
	test::UiApp& app = window.app;
	ui::EventDisplay& display = window.display;
	const auto snap = [&app] { return app.call("snap.get"); };

	// The toggle button and J switch snap; the button shows it.
	click(app, selector("#snap"));
	REQUIRE(app.waitUntil([&snap] { return snap().at("on") == true; }));
	REQUIRE(app.waitUntil([&app] { return hasClass(app, "#snap", "checked"); }));
	REQUIRE(app.waitUntil([&display] { return display.snap().on; }));
	app.ui().key(std::nullopt, "J");
	REQUIRE(app.waitUntil([&snap] { return snap().at("on") == false; }));
	REQUIRE(app.waitUntil([&app] { return !hasClass(app, "#snap", "checked"); }));
	click(app, selector("#snap-zero-crossing"));
	REQUIRE(app.waitUntil([&snap] { return snap().at("zeroCrossing") == true; }));

	// The snap type menu checks the type; its button shows it.
	choose(app, "#snap-type", "#snap-type-menu", "Events + Grid + Cursor");
	REQUIRE(app.waitUntil([&snap] { return snap().at("type") == "eventsGridCursor"; }));
	REQUIRE(app.waitUntil([&app] { return element(app, "#snap-type").value("text", "") == "Events + Grid + Cursor"; }));
	click(app, selector("#snap-type"));
	CHECK(hasClass(app, "#snap-type-menu > menuitem[snap-type=eventsGridCursor]", "checked"));
	CHECK(!hasClass(app, "#snap-type-menu > menuitem[snap-type=grid]", "checked"));
	app.ui().key(std::nullopt, "Escape");

	// The grid type menu has the ruler format's grid types (reference manual pp. 107-108).
	choose(app, "#grid-type", "#grid-type-menu", "Use Quantize");
	REQUIRE(app.waitUntil([&snap] { return snap().at("grid") == "quantize"; }));
	REQUIRE(app.waitUntil([&app] { return element(app, "#grid-type").value("text", "") == "Use Quantize"; }));
	CHECK(count(app, "#grid-type-menu > menuitem") == 4);
	display.setRulerFormat(ui::TimeFormat::Seconds);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(count(app, "#grid-type-menu > menuitem") == 4);
	choose(app, "#grid-type", "#grid-type-menu", "10ms");
	REQUIRE(app.waitUntil([&snap] { return snap().at("grid") == "10ms"; }));
	display.setRulerFormat(ui::TimeFormat::Timecode);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(count(app, "#grid-type-menu > menuitem") == 6);
	choose(app, "#grid-type", "#grid-type-menu", "1/4 Frame");
	REQUIRE(app.waitUntil([&snap] { return snap().at("grid") == "quarterFrame"; }));
	display.setRulerFormat(ui::TimeFormat::Samples);
	app.shell().step(std::chrono::milliseconds(0));
	choose(app, "#grid-type", "#grid-type-menu", "44100 Samples");
	REQUIRE(app.waitUntil([&app] { return element(app, "#grid-type").value("text", "") == "44100 Samples"; }));
	click(app, selector("#grid-type"));
	CHECK(hasClass(app, "#grid-type-menu > menuitem[grid-type=44100samples]", "checked"));
	app.ui().key(std::nullopt, "Escape");

	// Each format keeps its grid type (#413): back in seconds and in bars and beats, the button shows the one chosen
	// there, the menu checks it, and it is the project's grid.
	display.setRulerFormat(ui::TimeFormat::Seconds);
	REQUIRE(app.waitUntil([&app] { return element(app, "#grid-type").value("text", "") == "10ms"; }));
	REQUIRE(app.waitUntil([&snap] { return snap().at("format") == "seconds" && snap().at("grid") == "10ms"; }));
	click(app, selector("#grid-type"));
	CHECK(hasClass(app, "#grid-type-menu > menuitem[grid-type=10ms]", "checked"));
	app.ui().key(std::nullopt, "Escape");
	display.setRulerFormat(ui::TimeFormat::BarsBeats);
	REQUIRE(app.waitUntil([&app] { return element(app, "#grid-type").value("text", "") == "Use Quantize"; }));
	REQUIRE(app.waitUntil([&snap] { return snap().at("grid") == "quantize"; }));
	click(app, selector("#grid-type"));
	CHECK(hasClass(app, "#grid-type-menu > menuitem[grid-type=quantize]", "checked"));
	app.ui().key(std::nullopt, "Escape");
}

// #565: the grid type menu has the engine's grid types of the ruler's format, and a pick sends that format with it.
TEST_CASE("the grid type menu has the format's grid types and picks them in the format shown", "[ui]")
{
	ProjectWindow window(900);
	test::UiApp& app = window.app;
	ui::EventDisplay& display = window.display;
	const auto snap = [&app] { return app.call("snap.get"); };

	for (size_t i = 0; i < engine::g_gridFormatCount; ++i)
	{
		const auto format = static_cast<engine::GridFormat>(i);
		const ui::TimeFormat ruler =
			ui::timeFormatFromName(engine::gridFormatName(format)).value_or(ui::TimeFormat::BarsBeats);
		CHECK(ui::timeFormatName(ruler) == engine::gridFormatName(format));
		display.setRulerFormat(ruler);
		app.shell().step(std::chrono::milliseconds(0));
		std::vector<std::string> items;
		const Json menu = app.ui().dom(std::nullopt, "#grid-type-menu > menuitem", 0);
		for (const Json& item : menu.at("elements"))
			items.push_back(item.at("attributes").at("grid-type").get<std::string>());
		std::vector<std::string> expected;
		for (const engine::GridType grid : engine::gridTypes(format))
			expected.emplace_back(engine::gridTypeName(grid));
		INFO(engine::gridFormatName(format));
		CHECK(items == expected);
	}

	// The ruler shows fps (User) when the engine switches to timecode from elsewhere: a grid type picked from the
	// menu that is still shown is the user frames', and the ruler stays there.
	REQUIRE(app.waitUntil([&snap] { return snap().at("format") == "userFrames"; }));
	click(app, selector("#grid-type"));
	REQUIRE(visible(app, "#grid-type-menu"));
	app.call("snap.set", {{"format", "timecode"}});
	click(app, menuItem(app, "#grid-type-menu", "1/2 Frame"));
	for (int i = 0; i < 20; ++i)
	{
		app.shell().step(std::chrono::milliseconds(5));
		CHECK(display.rulerFormat() == ui::TimeFormat::UserFrames);
	}
	REQUIRE(app.waitUntil([&snap] { return snap().at("grids").at("userFrames") == "halfFrame"; }));
	CHECK(snap().at("format") == "userFrames");
	CHECK(snap().at("grids").at("timecode") == "frame");
	CHECK(display.rulerFormat() == ui::TimeFormat::UserFrames);
}

TEST_CASE("the toolbar's tool buttons and the keys choose the tools, a second click opens a tool's modes", "[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	const ui::EventDisplay& display = window.display;

	// A tool button chooses its tool and shows it checked.
	click(app, selector("button[tool=split]"));
	CHECK(display.tool() == ui::Tool::Split);
	CHECK(hasClass(app, "button[tool=split]", "checked"));
	CHECK(!hasClass(app, "button[tool=objectSelection]", "checked"));
	CHECK(element(app, "#event-display").at("attributes").at("tool") == "split");

	// The reference's keys (manual p. 1569): 1 to 9 and F9 and F10 go through the tools.
	const std::vector<std::pair<const char*, ui::Tool>> keys = {{"1", ui::Tool::ObjectSelection},
		{"2", ui::Tool::RangeSelection}, {"3", ui::Tool::Split}, {"4", ui::Tool::Glue}, {"5", ui::Tool::Erase},
		{"6", ui::Tool::Zoom}, {"7", ui::Tool::Mute}, {"8", ui::Tool::Draw}, {"9", ui::Tool::Play},
		{"F9", ui::Tool::Line}, {"F10", ui::Tool::Play}};
	for (const auto& [key, tool] : keys)
	{
		INFO(key);
		app.ui().key(std::nullopt, key);
		CHECK(display.tool() == tool);
	}
	app.ui().key(std::nullopt, "Alt+Shift+1");
	CHECK(display.combineSelectionTools());
	REQUIRE(app.waitUntil([&app] { return hasClass(app, "#combine-selection-tools", "checked"); }));
	click(app, selector("#combine-selection-tools"));
	CHECK(!display.combineSelectionTools());
	// It has an icon of its own, not the object selection tool's.
	CHECK(element(app, "#combine-selection-tools svg").at("attributes").at("src") !=
		element(app, "button[tool=objectSelection] svg").at("attributes").at("src"));

	// A second click on the object selection tool opens its modes: sizing moves contents.
	app.ui().key(std::nullopt, "1");
	choose(app, "button[tool=objectSelection]", "#object-selection-menu", "Sizing Moves Contents");
	CHECK(display.sizing() == ui::SizingMode::MoveContents);
	click(app, selector("button[tool=objectSelection]"));
	CHECK(hasClass(app, "#object-selection-menu > menuitem[sizing=moveContents]", "checked"));
	CHECK(!hasClass(app, "#object-selection-menu > menuitem[sizing=normal]", "checked"));
	app.ui().key(std::nullopt, "Escape");
	choose(app, "button[tool=objectSelection]", "#object-selection-menu", "Sizing Applies Time Stretch");
	CHECK(display.sizing() == ui::SizingMode::TimeStretch);
	// The line tool's: the first click chooses it, the second opens its modes.
	click(app, selector("button[tool=line]"));
	CHECK(display.tool() == ui::Tool::Line);
	CHECK(!visible(app, "#line-menu"));
	choose(app, "button[tool=line]", "#line-menu", "Parabola");
	CHECK(display.lineMode() == ui::LineMode::Parabola);
	// The play tool's: play and scrub (reference manual pp. 252-253).
	click(app, selector("button[tool=play]"));
	CHECK(!visible(app, "#play-menu"));
	choose(app, "button[tool=play]", "#play-menu", "Scrub");
	CHECK(display.playMode() == ui::PlayMode::Scrub);
	CHECK(element(app, "#event-display").at("attributes").at("play-mode") == "scrub");
	click(app, selector("button[tool=play]"));
	CHECK(hasClass(app, "#play-menu > menuitem[play-mode=scrub]", "checked"));
	CHECK(!hasClass(app, "#play-menu > menuitem[play-mode=play]", "checked"));
	app.ui().key(std::nullopt, "Escape");
}

TEST_CASE(
	"a right click in the event display opens the toolbox or the context menu, by the setting and modifiers", "[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	const ui::EventDisplay& display = window.display;
	const Json lanes = element(app, "event-lanes.events").at("box");
	const ui::Point at{lanes.at("x").get<int>() + 100, lanes.at("y").get<int>() + 20};
	const auto rightClick = [&app, &at](const std::vector<std::string>& modifiers)
	{
		app.ui().click(std::nullopt, {"", 0, at}, ui::MouseButton::Right, 1, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	};

	// Off, as by default: the context menu, and with any modifier key the toolbox (reference manual p. 65).
	rightClick({});
	REQUIRE(visible(app, "#event-display-menu"));
	CHECK(!visible(app, "#toolbox"));
	CHECK(element(app, "#event-display-menu").at("box").at("x") == at.x);
	app.ui().key(std::nullopt, "Escape");
	rightClick({"shift"});
	CHECK(visible(app, "#toolbox"));
	CHECK(!visible(app, "#event-display-menu"));
	app.ui().key(std::nullopt, "Escape");

	// On (p. 1602): the toolbox at the mouse, with the tool chosen checked; a click on a tool chooses it and closes
	// it. With a modifier key, the context menu, whose Tools submenu chooses tools too.
	app.call("settings.set", {{"key", "ui.toolboxOnRightClick"}, {"value", true}});
	REQUIRE(
		app.waitUntil([&app] { return element(app, ".event-area").at("attributes").at("contextmenu") == "toolbox"; }));
	rightClick({});
	REQUIRE(visible(app, "#toolbox"));
	CHECK(!visible(app, "#event-display-menu"));
	CHECK(element(app, "#toolbox").at("box").at("x") == at.x);
	CHECK(hasClass(app, "#toolbox > menuitem[tool=objectSelection]", "checked"));
	click(app, selector("#toolbox > menuitem[tool=draw]"));
	CHECK(display.tool() == ui::Tool::Draw);
	CHECK(!visible(app, "#toolbox"));
	CHECK(hasClass(app, "button[tool=draw]", "checked"));
	// The mouse rests over the lanes where the toolbox was: the pointer is the tool's at once.
	CHECK(app.waitUntil([&app] { return app.ui().windows().at("cursor") == "tool-draw"; }));
	for (const char* modifier : {"ctrl", "alt", "shift"})
	{
		INFO(modifier);
		rightClick({modifier});
		CHECK(visible(app, "#event-display-menu"));
		CHECK(!visible(app, "#toolbox"));
		app.ui().key(std::nullopt, "Escape");
	}
	rightClick({"ctrl"});
	app.ui().move(std::nullopt, selector("#tools-submenu"));
	click(app, menuItem(app, "#tools-submenu > menu", "Split"));
	CHECK(display.tool() == ui::Tool::Split);
	CHECK(!visible(app, "#event-display-menu"));
	// Its edit commands act on the selection, as the Edit menu's do.
	CHECK(count(app, "#event-display-menu > menuitem[command=edit.delete]") == 1);

	// The setting survives in the settings, for the next start; off again, the context menu.
	CHECK(app.call("settings.get", {{"key", "ui.toolboxOnRightClick"}}).at("value") == true);
	app.call("settings.set", {{"key", "ui.toolboxOnRightClick"}, {"value", false}});
	REQUIRE(app.waitUntil(
		[&app] { return element(app, ".event-area").at("attributes").at("contextmenu") == "event-display-menu"; }));
}

TEST_CASE("a modifier held while a toolbox tool is chosen stays on the pointer over the lanes", "[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	const ui::EventDisplay& display = window.display;
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	app.call("midiPart.add", {{"track", track.at("id")}, {"position", 0}, {"length", 20 * time::g_ticksPerQuarter}});
	REQUIRE(app.waitUntil(
		[&app]
		{
			auto* lanes =
				dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
			return lanes != nullptr && !lanes->lanes().empty() && !lanes->lanes()[0].events.empty();
		}));
	// Alt is Split Event alone (Copy is moved away), and a right click opens the toolbox.
	app.call("settings.set", {{"key", "ui.toolModifiers"}, {"value", {{"dragDrop.copy", ""}}}});
	app.call("settings.set", {{"key", "ui.toolboxOnRightClick"}, {"value", true}});
	REQUIRE(
		app.waitUntil([&app] { return element(app, ".event-area").at("attributes").at("contextmenu") == "toolbox"; }));
	app.ui().key(std::nullopt, "8"); // Draw
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(display.tool() == ui::Tool::Draw);
	const Json lanes = element(app, "event-lanes.events").at("box");
	const ui::Point at{lanes.at("x").get<int>() + 200, lanes.at("y").get<int>() + 20};
	app.ui().click(std::nullopt, {"", 0, at}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(visible(app, "#toolbox"));
	// Alt held while the toolbox closes: the pointer over the event keeps being Split Event's, the modifier not
	// dropped by the mouseover that RmlUi sends without key state.
	app.ui().key(std::nullopt, "Alt", ui::KeyAction::Down);
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().click(std::nullopt, selector("#toolbox > menuitem[tool=objectSelection]"), ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(display.tool() == ui::Tool::ObjectSelection);
	CHECK(element(app, ".event-area").at("attributes").at("pointer") == "split");
	CHECK(app.waitUntil([&app] { return app.ui().windows().at("cursor") == "tool-split"; }));
	app.ui().key(std::nullopt, "Alt", ui::KeyAction::Up);
}

TEST_CASE("a right click on an event selects it for the context menu, unless it's selected already", "[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	const ui::EventDisplay& display = window.display;
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	for (const int quarter : {2, 6}) // from 1 to 2 and from 3 to 4 seconds at 120 BPM, 100 to 200 and 300 to 400 dp
		app.call("midiPart.add",
			{{"track", track.at("id")}, {"position", quarter * time::g_ticksPerQuarter},
				{"length", 2 * time::g_ticksPerQuarter}});
	const auto parts = [&app]
	{
		auto* lanes =
			dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
		return lanes == nullptr || lanes->lanes().empty() ? size_t{0} : lanes->lanes()[0].events.size();
	};
	REQUIRE(app.waitUntil([&parts] { return parts() == 2; }));
	const Json lanes = element(app, "event-lanes.events").at("box");
	const auto at = [&lanes](int x) { return ui::Point{lanes.at("x").get<int>() + x, lanes.at("y").get<int>() + 20}; };
	const auto press = [&app](ui::Point point, ui::MouseButton button, const std::vector<std::string>& modifiers)
	{
		app.ui().click(std::nullopt, {"", 0, point}, button, 1, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	};
	press(at(150), ui::MouseButton::Left, {});
	REQUIRE(display.selection().size() == 1);
	const uint64_t first = display.selection()[0];

	// Another event: the context menu acts on it, not on the one selected before.
	press(at(350), ui::MouseButton::Right, {});
	REQUIRE(visible(app, "#event-display-menu"));
	REQUIRE(display.selection().size() == 1);
	const uint64_t second = display.selection()[0];
	CHECK(second != first);
	click(app, selector("#event-display-menu > menuitem[command=edit.delete]"));
	REQUIRE(app.waitUntil([&parts] { return parts() == 1; }));
	CHECK(app.call("event.get", {{"events", Json::array({first})}}).at("events").size() == 1);

	// A selected event keeps the selection, the others in it too; so does a right click on nothing, and one that
	// opens the toolbox.
	app.call("midiPart.add",
		{{"track", track.at("id")}, {"position", 6 * time::g_ticksPerQuarter},
			{"length", 2 * time::g_ticksPerQuarter}});
	REQUIRE(app.waitUntil([&parts] { return parts() == 2; }));
	press(at(150), ui::MouseButton::Left, {});
	press(at(350), ui::MouseButton::Left, {"ctrl"});
	REQUIRE(display.selection().size() == 2);
	const std::vector<uint64_t> both = display.selection();
	press(at(150), ui::MouseButton::Right, {});
	CHECK(display.selection() == both);
	app.ui().key(std::nullopt, "Escape");
	press(at(480), ui::MouseButton::Right, {});
	CHECK(display.selection() == both);
	app.ui().key(std::nullopt, "Escape");
	press(at(480), ui::MouseButton::Left, {}); // selects nothing
	press(at(150), ui::MouseButton::Left, {});
	press(at(350), ui::MouseButton::Right, {"shift"});
	CHECK(visible(app, "#toolbox"));
	CHECK(display.selection() == std::vector<uint64_t>{first});
}

TEST_CASE("the context menu's Set to Region lists the regions of the event's clip, and a take shows its handle (#3371)",
	"[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	ui::EventDisplay& display = window.display;
	const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json media =
		app.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const auto clip = [&]
	{ return app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<uint64_t>(); };
	// From 1 to 3 seconds, 100 to 300 dp, on a clip with a region per take, and from 4 to 6 on one without regions.
	const uint64_t takes = clip();
	for (const char* name : {"Take 1", "Take 2"})
		app.call("clip.addRegion",
			{{"clip", takes}, {"name", name}, {"start", name[5] == '1' ? 0 : 96000},
				{"end", name[5] == '1' ? 96000 : 192000}});
	const auto add = [&](uint64_t of, int64_t position)
	{
		return app
			.call(
				"audioEvent.add", {{"track", track.at("id")}, {"clip", of}, {"position", position}, {"length", 96000}})
			.at("event")
			.at("id");
	};
	const Json event = add(takes, 48000);
	add(clip(), 192000);
	REQUIRE(app.waitUntil([&display] { return display.project().value("audioEvents", Json::array()).size() == 2; }));
	app.shell().step(std::chrono::milliseconds(0));
	const Json lanes = element(app, "event-lanes.events").at("box");
	const auto at = [&lanes](int x, int y)
	{ return ui::Target{"", 0, ui::Point{lanes.at("x").get<int>() + x, lanes.at("y").get<int>() + y}}; };
	const auto menu = [&](int x)
	{
		app.ui().click(std::nullopt, at(x, 20), ui::MouseButton::Right, 1, {});
		REQUIRE(app.waitUntil([&] { return visible(app, "#event-display-menu"); }));
	};
	menu(450);
	CHECK(!visible(app, "#to-region-submenu"));
	app.ui().key(std::nullopt, "Escape");
	menu(150);
	REQUIRE(visible(app, "#to-region-submenu"));
	const Json items = app.ui().dom(std::nullopt, "#to-region-submenu > menu > menuitem", 0).at("elements");
	REQUIRE(items.size() == 2);
	CHECK(items[0].at("text") == "Take 1");
	CHECK(items[0].at("attributes").contains("checked")); // what it plays
	CHECK(!items[1].at("attributes").contains("checked"));
	app.ui().move(std::nullopt, selector("#to-region-submenu"));
	click(app, menuItem(app, "#to-region-submenu > menu", "Take 2"));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("audioEvents"))
				if (each.at("id") == event)
					return each.at("offset") == 96000;
			return false;
		}));

	// On its lane the take under the mouse shows its handle in the middle of its lower border.
	app.ui().move(std::nullopt, at(150, 20));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!visible(app, ".take-handle"));
	display.showLanes(track.at("id").get<uint64_t>(), true);
	REQUIRE(app.waitUntil([&] { return display.laneTakes() == std::vector<int>{-1, 0}; }));
	const int bottom = static_cast<int>(display.laneTops().at(2));
	app.ui().move(std::nullopt, at(150, bottom - 20));
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(visible(app, ".take-handle"));
	const Json box = element(app, ".take-handle svg").at("box");
	CHECK(box.at("x").get<int>() + (box.at("width").get<int>() / 2) == lanes.at("x").get<int>() + 200);
	CHECK(box.at("y").get<int>() + box.at("height").get<int>() == lanes.at("y").get<int>() + bottom);
	app.ui().move(std::nullopt, at(350, bottom - 20));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!visible(app, ".take-handle"));
}

TEST_CASE("the context menu's To Front lists the overlapping events there, and U brings the selected one to the front "
		  "(#2906)",
	"[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	const ui::EventDisplay& display = window.display;
	const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json media =
		app.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip");
	// From 1 to 3 and from 2 to 4 seconds, 100 to 300 and 200 to 400 dp: the second is in front.
	const auto add = [&](int64_t position, const char* name)
	{
		const auto id =
			app.call("audioEvent.add",
				   {{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", position}, {"length", 96000}})
				.at("event")
				.at("id")
				.get<uint64_t>();
		app.call("event.set", {{"events", {id}}, {"name", name}});
		return id;
	};
	const uint64_t verse = add(48000, "Verse");
	const uint64_t chorus = add(96000, "Chorus");
	REQUIRE(app.waitUntil(
		[&display]
		{
			const Json& events = display.project().value("audioEvents", Json::array());
			return events.size() == 2 && events[1].at("name") == "Chorus";
		}));
	const Json lanes = element(app, "event-lanes.events").at("box");
	const auto press = [&](int x, ui::MouseButton button)
	{
		app.ui().click(std::nullopt, {"", 0, ui::Point{lanes.at("x").get<int>() + x, lanes.at("y").get<int>() + 20}},
			button, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	// Whether the event is in front of the other one: by its place in the stack, then its rank there.
	const auto front = [&app](uint64_t event)
	{
		const Json project = app.call("project.get");
		std::pair<std::pair<uint64_t, int64_t>, uint64_t> highest;
		for (const Json& each : project.at("audioEvents"))
		{
			const auto id = each.at("id").get<uint64_t>();
			const auto place = each.at("front") != 0 ? each.at("front").get<uint64_t>() : id;
			highest = std::max(highest, {{place, each.at("rank").get<int64_t>()}, id});
		}
		return highest.second == event;
	};

	// Only one event there: no submenu.
	press(150, ui::MouseButton::Right);
	REQUIRE(visible(app, "#event-display-menu"));
	CHECK(!visible(app, "#to-front-submenu"));
	app.ui().key(std::nullopt, "Escape");

	press(250, ui::MouseButton::Right);
	CHECK(display.selection() == std::vector<uint64_t>{chorus});
	REQUIRE(visible(app, "#to-front-submenu"));
	const Json items = app.ui().dom(std::nullopt, "#to-front-submenu menuitem", 0).at("elements");
	REQUIRE(items.size() == 2);
	CHECK(items[0].at("text") == "Chorus"); // the one in front first
	app.ui().move(std::nullopt, selector("#to-front-submenu"));
	click(app, menuItem(app, "#to-front-submenu > menu", "Verse"));
	REQUIRE(app.waitUntil([&] { return front(verse); }));
	CHECK(app.waitUntil([&] { return display.selection() == std::vector<uint64_t>{verse}; }));

	// The handle in the middle of the lower border of the event in front opens the list as a menu (#3371).
	REQUIRE(app.waitUntil([&] { return display.project().at("audioEvents").at(0).at("front") != 0; }));
	app.ui().click(std::nullopt,
		{"", 0,
			ui::Point{lanes.at("x").get<int>() + 204,
				lanes.at("y").get<int>() + static_cast<int>(display.laneTops().at(1)) - 3}},
		ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return visible(app, "#to-front-menu"); }));
	click(app, menuItem(app, "#to-front-menu", "Chorus"));
	REQUIRE(app.waitUntil([&] { return front(chorus); }));
	CHECK(app.waitUntil([&] { return display.selection() == std::vector<uint64_t>{chorus}; }));
	app.call("event.toFront", {{"events", {verse}}});
	REQUIRE(front(verse));

	// Events to Back in the menu, and U for Events to Front.
	press(150, ui::MouseButton::Right);
	click(app, selector("#event-display-menu > menuitem[command=edit.toBack]"));
	REQUIRE(app.waitUntil([&] { return front(chorus); }));
	app.ui().key(std::nullopt, "U");
	CHECK(app.waitUntil([&] { return front(verse); }));
	CHECK(count(app, "#move-submenu menuitem[command=edit.toFront]") == 1);
	CHECK(count(app, "#move-submenu menuitem[command=edit.toBack]") == 1);
}

TEST_CASE("the context menu's To Front takes a grouped event and the takes of an edit group, and lists audio parts as "
		  "they are stacked (#2906, #2908)",
	"[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	ui::EventDisplay& display = window.display;
	const Json media =
		app.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip");
	// On each of two tracks, a take "Verse" from 1 to 3 seconds and in front of it "Chorus" from 2 to 4 seconds, 200 to
	// 400 dp, on lanes of their own.
	std::vector<uint64_t> tracks;
	std::vector<uint64_t> verses;
	std::vector<uint64_t> choruses;
	const auto add = [&](uint64_t track, int64_t position, int lane, const char* name)
	{
		const auto id = app.call("audioEvent.add",
							   {{"track", track}, {"clip", clip.at("id")}, {"position", position}, {"length", 96000},
								   {"lane", lane}})
							.at("event")
							.at("id")
							.get<uint64_t>();
		app.call("event.set", {{"events", {id}}, {"name", name}});
		return id;
	};
	for (int i = 0; i < 2; ++i)
	{
		tracks.push_back(
			app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>());
		verses.push_back(add(tracks.back(), 48000, 0, "Verse"));
		choruses.push_back(add(tracks.back(), 96000, 1, "Chorus"));
	}
	const auto shows = [&display](const std::function<bool(const Json&)>& project)
	{ return [&display, project] { return project(display.project()); }; };
	// The event in front on a track.
	const auto front = [&app](uint64_t track)
	{
		const Json project = app.call("project.get");
		std::tuple<uint64_t, int64_t, uint64_t> highest;
		for (const Json& each : project.at("audioEvents"))
		{
			const auto id = each.at("id").get<uint64_t>();
			const auto place = each.at("front") != 0 ? each.at("front").get<uint64_t>() : id;
			if (each.at("track") == track)
				highest = std::max(highest, {place, each.at("rank").get<int64_t>(), id});
		}
		return std::get<2>(highest);
	};
	const Json lanes = element(app, "event-lanes.events").at("box");
	// Opens the context menu y dp down where the events overlap; the submenu's names.
	const auto openAt = [&](int y)
	{
		app.ui().click(std::nullopt, {"", 0, ui::Point{lanes.at("x").get<int>() + 250, lanes.at("y").get<int>() + y}},
			ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(visible(app, "#to-front-submenu"));
		std::vector<std::string> names;
		const Json items = app.ui().dom(std::nullopt, "#to-front-submenu menuitem", 0).at("elements");
		for (const Json& item : items)
			names.push_back(item.at("text").get<std::string>());
		return names;
	};
	const auto chooseVerse = [&app]
	{
		app.ui().move(std::nullopt, selector("#to-front-submenu"));
		click(app, menuItem(app, "#to-front-submenu > menu", "Verse"));
	};
	using Names = std::vector<std::string>;

	SECTION("a grouped event comes with its group")
	{
		app.call("event.group", {{"events", verses}});
		REQUIRE(app.waitUntil(shows(
			[](const Json& project) { return project.at("audioEvents").at(0).value("group", uint64_t{0}) != 0; })));
		CHECK(openAt(20) == Names{"Chorus", "Verse"});
		chooseVerse();
		REQUIRE(app.waitUntil([&] { return front(tracks[0]) == verses[0]; }));
		CHECK(front(tracks[1]) == verses[1]);
		CHECK(app.waitUntil([&] { return display.selection() == verses; }));
	}
	SECTION("a take comes with those of its edit group while the tracks' lanes show")
	{
		const Json folder = app.call("track.add", {{"type", "folder"}, {"tracks", tracks}}).at("track").at("id");
		app.call("track.set", {{"track", folder}, {"groupEditing", true}});
		REQUIRE(app.waitUntil(
			shows([](const Json& project) { return project.at("tracks").at(0).value("groupEditing", false); })));
		for (const uint64_t track : tracks)
			display.showLanes(track, true);
		app.shell().step(std::chrono::milliseconds(0));
		CHECK(openAt(60) == Names{"Chorus", "Verse"}); // the first track, under its folder
		chooseVerse();
		REQUIRE(app.waitUntil([&] { return front(tracks[0]) == verses[0]; }));
		CHECK(front(tracks[1]) == verses[1]);
	}
	SECTION("audio parts, the one in front first")
	{
		for (const uint64_t event : {verses[0], choruses[0]})
			app.call("event.toPart", {{"events", {event}}});
		const Json made = app.call("project.get").at("audioParts");
		REQUIRE(made.size() == 2);
		for (const Json& part : made)
			app.call("event.set",
				{{"events", {part.at("id")}}, {"name", part.at("position") == 48000 ? "Verse" : "Chorus"}});
		const auto named = [](const Json& project)
		{
			const Json& parts = project.at("audioParts");
			return parts.size() == 2 && parts[0].at("name") == "Verse" && parts[1].at("name") == "Chorus";
		};
		REQUIRE(app.waitUntil(shows(named)));
		CHECK(openAt(20) == Names{"Chorus", "Verse"});
		chooseVerse();
		REQUIRE(app.waitUntil([&] { return front(tracks[0]) == verses[0]; }));
		const auto read = [&app, &display]
		{ return app.waitUntil([&] { return display.project() == app.call("project.get"); }); };
		REQUIRE(read());
		CHECK(openAt(20) == Names{"Verse", "Chorus"});
		click(app, selector("#event-display-menu > menuitem[command=edit.toBack]")); // the part under the mouse
		REQUIRE(app.waitUntil([&] { return front(tracks[0]) == choruses[0]; }));
		REQUIRE(read());
		CHECK(openAt(20) == Names{"Chorus", "Verse"});
		app.ui().key(std::nullopt, "Escape");
		app.call("history.undo");
		REQUIRE(read());
		CHECK(openAt(20) == Names{"Verse", "Chorus"});
	}
}

TEST_CASE("the context menu's range commands wait for a selection range, which a right click leaves alone", "[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	const ui::EventDisplay& display = window.display;
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	app.call("midiPart.add", // from 1 to 3 seconds at 120 BPM, 100 to 300 dp
		{{"track", track.at("id")}, {"position", 2 * time::g_ticksPerQuarter},
			{"length", 4 * time::g_ticksPerQuarter}});
	const auto parts = [&app] { return app.call("project.get").at("midiParts").size(); };
	REQUIRE(app.waitUntil(
		[&app]
		{
			auto* lanes =
				dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
			return lanes != nullptr && !lanes->lanes().empty() && !lanes->lanes()[0].events.empty();
		}));
	const Json lanes = element(app, "event-lanes.events").at("box");
	const auto at = [&lanes](int x) { return ui::Point{lanes.at("x").get<int>() + x, lanes.at("y").get<int>() + 20}; };
	const auto rightClick = [&app](ui::Point point)
	{
		app.ui().click(std::nullopt, {"", 0, point}, ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(visible(app, "#event-display-menu"));
	};
	const auto disabled = [&app](const char* command)
	{
		return element(app, std::string("#event-display-menu > menuitem[command=") + command + "]")
			.at("attributes")
			.contains("disabled");
	};
	const std::vector<const char*> rangeCommands = {"edit.splitRange", "edit.cropRange"};

	// The object selection tool selects the part for the menu, whose range commands have no range to act on; cut and
	// copy take the selected part (#1910).
	rightClick(at(200));
	CHECK(display.selection().size() == 1);
	for (const char* command : rangeCommands)
	{
		INFO(command);
		CHECK(disabled(command));
	}
	CHECK(!disabled("edit.delete"));
	CHECK(!disabled("edit.cut"));
	CHECK(!disabled("edit.copy"));
	CHECK(disabled("edit.paste")); // nothing copied yet
	// A disabled item does nothing.
	click(app, selector("#event-display-menu > menuitem[command=edit.cropRange]"));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(parts() == 1);
	CHECK(display.selection().size() == 1);
	app.ui().key(std::nullopt, "Escape");

	// With the focus in another zone, Cut and Copy still take the clicked part: the menu takes the focus when it opens,
	// and it lies in the project window's focus zone.
	Rml::Element* lowerZone = app.main().context().GetDocument(0)->GetElementById("lower-zone");
	REQUIRE(lowerZone != nullptr);
	REQUIRE(lowerZone->Focus());
	rightClick(at(200));
	CHECK(app.main().context().GetFocusElement()->GetId() == "event-display-menu");
	CHECK(!disabled("edit.cut"));
	CHECK(!disabled("edit.copy"));
	click(app, selector("#event-display-menu > menuitem[command=edit.cut]"));
	REQUIRE(app.waitUntil([&parts] { return parts() == 0; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&parts] { return parts() == 1; }));

	// The range selection tool: a range from 1.5 to 2.5 seconds. A right click on the part leaves it unselected, and
	// the range commands act on the range.
	app.ui().key(std::nullopt, "2");
	app.ui().drag(std::nullopt, {"", 0, at(150)}, {"", 0, at(250)});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(display.range().has_value());
	rightClick(at(200));
	CHECK(display.selection().empty());
	REQUIRE(display.range().has_value());
	REQUIRE(app.waitUntil([&] { return !disabled("edit.cut"); }));
	for (const char* command : rangeCommands)
	{
		INFO(command);
		CHECK(!disabled(command));
	}
	// Cut takes the middle of the part out: two parts are left, and paste has something to paste.
	click(app, selector("#event-display-menu > menuitem[command=edit.cut]"));
	REQUIRE(app.waitUntil([&parts] { return parts() == 2; }));
	rightClick(at(120));
	REQUIRE(app.waitUntil([&] { return !disabled("edit.paste"); }));
	app.ui().key(std::nullopt, "Escape");
}

TEST_CASE("the Edit menu's Cut Time, Delete Time and Insert Silence wait for a range with a length", "[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	ui::EventDisplay& display = window.display;
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	const uint64_t trackId = track.at("id").get<uint64_t>();
	const int64_t q = time::g_ticksPerQuarter;
	app.call("midiPart.add", {{"track", trackId}, {"position", 2 * q}, {"length", 4 * q}});
	const auto parts = [&app]
	{
		const Json list = app.call("project.get").at("midiParts");
		std::vector<std::pair<int64_t, int64_t>> spans;
		for (const Json& part : list)
			spans.emplace_back(part.at("position").get<int64_t>(), part.at("length").get<int64_t>());
		std::sort(spans.begin(), spans.end());
		return spans;
	};
	REQUIRE(app.waitUntil(
		[&app]
		{
			auto* lanes =
				dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
			return lanes != nullptr && !lanes->lanes().empty() && !lanes->lanes()[0].events.empty();
		}));
	const auto selectorOf = [](const char* id)
	{ return std::string("#edit-menu menuitem[command=\"edit.") + id + "\"]"; };
	const auto disabled = [&app, &selectorOf](const char* id)
	{ return element(app, selectorOf(id)).at("attributes").contains("disabled"); };
	const auto run = [&app](const char* id, const char* submenu = "#range-submenu")
	{
		click(app, selector("#menu-bar button[menu=edit-menu]"));
		REQUIRE(visible(app, "#edit-menu"));
		app.ui().move(std::nullopt, {submenu, 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
		click(app, {std::string("#edit-menu menuitem[command=\"edit.") + id + "\"]", 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
	};
	// Without a range the three commands are disabled, as Split Range is.
	for (const char* id : {"cutTime", "deleteTime", "insertSilence", "splitRange"})
	{
		INFO(id);
		CHECK(disabled(id));
	}
	// A range of no length enables Split Range only.
	display.setRange(ui::RangeSelection{96000, 96000, {trackId}});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!disabled("splitRange"));
	for (const char* id : {"cutTime", "deleteTime", "insertSilence"})
	{
		INFO(id);
		CHECK(disabled(id));
	}
	// A range with a length enables them all.
	display.setRange(ui::RangeSelection{72000, 108000, {trackId}});
	app.shell().step(std::chrono::milliseconds(0));
	for (const char* id : {"cutTime", "deleteTime", "insertSilence"})
	{
		INFO(id);
		CHECK(!disabled(id));
	}
	const std::vector<std::pair<int64_t, int64_t>> cut{{2 * q, q}, {3 * q, (3 * q) / 2}};
	const std::vector<std::pair<int64_t, int64_t>> restored{{2 * q, 4 * q}};
	// Cut Time removes the range and closes the gap.
	run("cutTime");
	REQUIRE(app.waitUntil([&parts, &cut] { return parts() == cut; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&parts, &restored] { return parts() == restored; }));
	// Delete Time does the same without copying.
	run("deleteTime");
	REQUIRE(app.waitUntil([&parts, &cut] { return parts() == cut; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&parts, &restored] { return parts() == restored; }));
	// Insert Silence makes room at the range's start, moving what follows later.
	run("insertSilence");
	const std::vector<std::pair<int64_t, int64_t>> inserted{{2 * q, q}, {(9 * q) / 2, 3 * q}};
	REQUIRE(app.waitUntil([&parts, &inserted] { return parts() == inserted; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&parts, &restored] { return parts() == restored; }));

	// Fill Range from Clipboard puts what Cut Time copied into the range, Cut Head and Cut Tail take what is left and
	// right of it (#2909).
	using Parts = std::vector<std::pair<int64_t, int64_t>>;
	REQUIRE(app.waitUntil([&disabled] { return !disabled("fillRange"); }));
	run("fillRange");
	const Parts filled{{2 * q, 4 * q}, {3 * q, (3 * q) / 2}};
	REQUIRE(app.waitUntil([&parts, &filled] { return parts() == filled; }));
	app.call("history.undo");
	run("cutHead");
	const Parts headless{{3 * q, 3 * q}};
	REQUIRE(app.waitUntil([&parts, &headless] { return parts() == headless; }));
	run("cutTail");
	const Parts middle{{3 * q, (3 * q) / 2}};
	REQUIRE(app.waitUntil([&parts, &middle] { return parts() == middle; }));
	// The Select submenu's entries: the range's sides go to the cursor, which is at the project start, and All on
	// Selected Tracks takes the selected track's part.
	run("leftSelectionSideToCursor", "#select-submenu");
	const auto range = [&display] { return display.range().value_or(ui::RangeSelection{-1, -1, {}}); };
	CHECK(range().start == 0);
	CHECK(range().end == 108000);
	run("rightSelectionSideToCursor", "#select-submenu");
	CHECK(range().end == 0);
	CHECK(disabled("fillRange"));
	click(app, selector("#track-list listitem .track-name"));
	run("selectOnSelectedTracks", "#select-submenu");
	CHECK(display.selection().size() == 1);
}

TEST_CASE("a tool chosen with a key command shows its name for a moment, unless the setting is off", "[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	// RmlUi's time stands still but for advance(), so that the notification's 1.5 seconds take none.
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true);
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
	const auto after = [&app, clock](double seconds)
	{
		clock->advance(seconds);
		app.shell().step(std::chrono::milliseconds(0));
		return visible(app, "#tool-notification");
	};
	CHECK(!visible(app, "#tool-notification"));
	// 8 chooses the draw tool: its name shows over the event display (reference manual p. 1602), then goes.
	app.ui().key(std::nullopt, "8");
	REQUIRE(visible(app, "#tool-notification"));
	CHECK(element(app, "#tool-notification").at("text") == "Draw");
	CHECK(after(1.4));
	CHECK(!after(0.2));
	app.ui().key(std::nullopt, "Alt+Shift+1");
	CHECK(element(app, "#tool-notification").at("text") == "Combine Selection Tools On");
	CHECK(after(1.4));
	CHECK(!after(0.2));

	// A tool button shows none: the notification is for keys.
	click(app, selector("button[tool=split]"));
	CHECK(!visible(app, "#tool-notification"));
	// Nor a key with the setting off.
	app.call("settings.set", {{"key", "ui.toolSwitchNotification"}, {"value", false}});
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().key(std::nullopt, "3");
	CHECK(window.display.tool() == ui::Tool::Split);
	CHECK(!visible(app, "#tool-notification"));
}

TEST_CASE("the mouse pointer over the event display shows the tool, and the resize pointer at an event's lower corner",
	"[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	app.call("midiPart.add", // from 1 to 3 seconds at 120 BPM
		{{"track", track.at("id")}, {"position", 2 * time::g_ticksPerQuarter},
			{"length", 4 * time::g_ticksPerQuarter}});
	REQUIRE(app.waitUntil(
		[&app]
		{
			auto* lanes =
				dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
			return lanes != nullptr && !lanes->lanes().empty() && !lanes->lanes()[0].events.empty();
		}));
	const Json lanes = element(app, "event-lanes.events").at("box");
	const auto cursorAt = [&app, &lanes](int x, int y)
	{
		app.ui().move(std::nullopt, {"", 0, ui::Point{lanes.at("x").get<int>() + x, lanes.at("y").get<int>() + y}});
		app.shell().step(std::chrono::milliseconds(0));
		return app.ui().windows().at("cursor").get<std::string>();
	};

	// As MCP's ui_windows reports it: the OS's arrow for the object selection tool, the resize pointer at the
	// part's lower corner, the tool's own pointer for the others.
	CHECK(cursorAt(480, 20).empty());
	CHECK(cursorAt(101, 10).empty());
	CHECK(cursorAt(101, 35) == "resize");
	app.ui().key(std::nullopt, "8");
	CHECK(cursorAt(480, 20) == "tool-draw");
	app.ui().key(std::nullopt, "3");
	CHECK(cursorAt(200, 20) == "tool-split");
	app.ui().key(std::nullopt, "2");
	CHECK(cursorAt(200, 20) == "tool-range");
	// Not over the toolbar.
	app.ui().move(std::nullopt, selector("button[tool=draw]"));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.ui().windows().at("cursor").get<std::string>().empty());
}

TEST_CASE("the scrub tool scrubs an audio track and moves the project cursor in the project window", "[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	app.call("audio.setDevice", {{"captureSeconds", 1}}); // the dummy device, which keeps what it plays
	const test::TempDir dir;
	test::Audio take;
	take.channels = 1;
	take.sampleRate = 48000;
	take.samples.assign(480000, 0.5f);
	const std::filesystem::path file = dir.path() / "take.wav";
	test::writeWav(file, take);
	const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip");
	app.call(
		"audioEvent.add", {{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 0}, {"length", 240000}});
	REQUIRE(app.waitUntil(
		[&app]
		{
			auto* lanes =
				dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
			return lanes != nullptr && !lanes->lanes().empty() && !lanes->lanes()[0].events.empty();
		}));
	const Json lanes = element(app, "event-lanes.events");
	const auto at = [&lanes](int x, int y)
	{
		return ui::Target{
			"", 0, ui::Point{lanes.at("box").at("x").get<int>() + x, lanes.at("box").at("y").get<int>() + y}};
	};

	// 9, then Scrub from the play tool's modes, and a drag from 1 to 1.5 seconds: while the button is held, the
	// device plays the take, a constant 0.5.
	app.ui().key(std::nullopt, "9");
	choose(app, "button[tool=play]", "#play-menu", "Scrub");
	app.ui().press(std::nullopt, at(100, 20), ui::MouseButton::Left);
	app.ui().move(std::nullopt, at(150, 20));
	REQUIRE(app.waitUntil([&app] { return app.call("transport.get").at("position") == 72000; }));
	app.call("audio.render", {{"frames", 4800}}); // the longest a scrub plays: 0.1 seconds
	const auto played = app.call("audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 4800}})
							.at("samples")
							.get<std::vector<float>>();
	CHECK(std::count(played.begin(), played.end(), 0.5f) >= 480); // at least 0.01 seconds
	app.ui().release(std::nullopt, at(150, 20), ui::MouseButton::Left);
	CHECK(app.call("transport.get").at("playing") == false);
}

TEST_CASE("the split and range selection tools edit and select in the project window", "[ui]")
{
	ProjectWindow window;
	test::UiApp& app = window.app;
	const ui::EventDisplay& display = window.display;
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	app.call("midiPart.add", // from 1 to 3 seconds at 120 BPM
		{{"track", track.at("id")}, {"position", 2 * time::g_ticksPerQuarter},
			{"length", 4 * time::g_ticksPerQuarter}});
	const auto parts = [&app] { return app.call("project.get").at("midiParts"); };
	REQUIRE(app.waitUntil(
		[&app]
		{
			auto* lanes =
				dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
			return lanes != nullptr && !lanes->lanes().empty() && !lanes->lanes()[0].events.empty();
		}));
	const Json lanes = element(app, "event-lanes.events");
	const auto at = [&lanes](int x, int y)
	{
		return ui::Target{
			"", 0, ui::Point{lanes.at("box").at("x").get<int>() + x, lanes.at("box").at("y").get<int>() + y}};
	};

	// 3 and a click at 2 seconds splits the part there.
	app.ui().key(std::nullopt, "3");
	click(app, at(200, 20));
	REQUIRE(app.waitUntil([&parts] { return parts().size() == 2; }));
	CHECK(parts()[1].at("position") == 4 * time::g_ticksPerQuarter);

	// The range selection tool's button, and a drag from 1.5 to 2.5 seconds.
	click(app, selector("button[tool=rangeSelection]"));
	app.ui().drag(std::nullopt, at(150, 20), at(250, 20), {});
	REQUIRE(display.range().has_value());
	CHECK(element(app, "#event-display").at("attributes").at("range") == "72000 120000");
	CHECK(hasClass(app, ".range-selection", "shown"));
}

// UI tests in Lua (#208): ctest runs each tests/lua/ui/*.lua through this test case, which GNUBASE_LUA_UI_TEST tells
// which file, in the source folder. The file runs in the app's UI Lua on the UI thread, and prints its report.
TEST_CASE("a UI test written in Lua passes", "[.][ui][lua-ui]")
{
	const char* variable = std::getenv("GNUBASE_LUA_UI_TEST");
	const std::string file = variable != nullptr ? variable : "";
	REQUIRE(!file.empty());
	test::UiApp app;
	const std::optional<std::string> error = app.lua().runFile(std::filesystem::u8path(file));
	INFO(error.value_or(""));
	// Not CHECK_FALSE: Catch2's ContinueOnFailure | FalseTest trips clang-analyzer's EnumCastOutOfRange check
	CHECK(!error.has_value());
}

TEST_CASE("keys zoom the project window", "[ui]")
{
	test::UiApp app({800, 300});
	const ui::EventDisplay& display = app.appUi().showProject();
	const double scale = display.view().scale;

	// The reference's keys in the project zone, which the project window has when it opens.
	app.ui().key(std::nullopt, "H");
	CHECK(display.view().scale == scale / 2);
	app.ui().key(std::nullopt, "Shift+H");
	CHECK(display.view().trackZoom > 1.0);
	app.ui().key(std::nullopt, "Shift+G");
	CHECK(display.view().trackZoom == 1.0);

	// And after a click into the event display.
	app.ui().click(std::nullopt, {".event-area", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.ui().key(std::nullopt, "G");
	CHECK(display.view().scale == scale);

	// Zoom undo through its command, as a menu item runs it.
	app.keys().run("zoom.undo", Json::object(), app.main(), nullptr);
	CHECK(display.view().scale == scale / 2);
	CHECK(app.keys().keysFor("zoom.in") == std::vector<std::string>{"H"});

	app.ui().key(std::nullopt, "Shift+F");
	CHECK(display.view().start == 0.0);
	CHECK(std::abs(display.visibleLength() - display.projectLength()) < 1e-9);
	app.ui().key(std::nullopt, "F");
	CHECK(display.autoScroll());
}

TEST_CASE("keys edit the selected events in the project window", "[ui]")
{
	test::UiApp app({800, 300});
	ui::EventDisplay& display = app.appUi().showProject();
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	const auto part = app.call("midiPart.add", {{"track", track.at("id")}, {"position", 0}, {"length", 4 * 1720320}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	const auto parts = [&app] { return app.call("project.get").at("midiParts"); };

	// The reference's keys (manual p. 1564): select all, duplicate, mute, nudge, delete with Backspace.
	// Until the display shows the part.
	REQUIRE(app.waitUntil(
		[&app, &display, part]
		{
			app.ui().key(std::nullopt, "Mod+A");
			return display.selection() == std::vector<uint64_t>{part};
		}));
	app.ui().key(std::nullopt, "Mod+D");
	REQUIRE(app.waitUntil([&parts] { return parts().size() == 2; }));
	REQUIRE(
		app.waitUntil([&display, part] { return display.selection().size() == 1 && display.selection()[0] != part; }));
	app.ui().key(std::nullopt, "Shift+M");
	REQUIRE(app.waitUntil([&parts] { return parts()[1].at("mute") == true; }));
	app.ui().key(std::nullopt, "Mod+Right");
	REQUIRE(app.waitUntil([&parts] { return parts()[1].at("position") == 8 * 1720320; })); // a bar, the grid's step
	app.ui().key(std::nullopt, "Backspace");
	REQUIRE(app.waitUntil([&parts] { return parts().size() == 1; }));
	CHECK(app.keys().keysFor("edit.delete") == std::vector<std::string>{"Delete", "Backspace"});
	CHECK(app.keys().keysFor("sampleEditor.delete") == std::vector<std::string>{"Delete", "Backspace"});
	// An editor-specific command invoked from the project window leaves the project selection alone.
	display.select({parts()[0].at("id").get<uint64_t>()});
	app.keys().run("sampleEditor.delete", Json::object(), app.main(), nullptr);
	CHECK(parts().size() == 1);
}

TEST_CASE("the arrow keys select events along a track, and Up and Down step the tracks and their first events", "[ui]")
{
	test::UiApp app({800, 300});
	ui::EventDisplay& display = app.appUi().showProject();
	const auto addTrack = [&app] { return app.call("track.add", {{"type", "midi"}}).at("track").at("id"); };
	const Json upper = addTrack();
	const Json empty = addTrack();
	const Json lower = addTrack();
	const auto addPart = [&app](const Json& track, int64_t position)
	{
		return app.call("midiPart.add", {{"track", track}, {"position", position}, {"length", 1720320}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t first = addPart(upper, 0);
	const uint64_t second = addPart(upper, int64_t{4} * 1720320);
	const uint64_t lowerLater =
		addPart(lower, int64_t{4} * 1720320); // under the second part's start, not the first on its track
	const uint64_t lowerFirst = addPart(lower, 0);
	REQUIRE(app.waitUntil(
		[&app, &display]
		{
			app.ui().key(std::nullopt, "Mod+A");
			return display.selection().size() == 4;
		}));
	using Ids = std::vector<uint64_t>;
	const auto press = [&app](const char* key)
	{
		app.ui().key(std::nullopt, key);
		app.shell().step(std::chrono::milliseconds(0));
	};
	ui::TrackList& tracks = *app.appUi().trackList();
	const auto track = [](const Json& id) { return Ids{id.get<uint64_t>()}; };

	// Left and Right: the part before or after on its track.
	display.select({first});
	press("Right");
	CHECK(display.selection() == Ids{second});
	press("Left");
	CHECK(display.selection() == Ids{first});

	// With a part selected, Up and Down still step through the tracks, and select the first part on the new one
	// (reference manual p. 218). On a track without parts the selected part stays selected.
	display.select({second});
	tracks.select(track(upper));
	press("Down");
	CHECK(tracks.selection() == track(empty));
	CHECK(display.selection() == Ids{second});
	press("Down");
	CHECK(tracks.selection() == track(lower));
	CHECK(display.selection() == Ids{lowerFirst});
	press("Up");
	CHECK(tracks.selection() == track(empty));
	CHECK(display.selection() == Ids{lowerFirst});
	press("Up");
	CHECK(tracks.selection() == track(upper));
	CHECK(display.selection() == Ids{first});

	// At the first or last track, Up and Down change nothing: the track and the selected part stay.
	display.select({second});
	tracks.select(track(upper));
	press("Up");
	CHECK(tracks.selection() == track(upper));
	CHECK(display.selection() == Ids{second});
	display.select({lowerLater});
	tracks.select(track(lower));
	press("Down");
	CHECK(tracks.selection() == track(lower));
	CHECK(display.selection() == Ids{lowerLater});
	display.select({});
	press("Down");
	CHECK(tracks.selection() == track(lower));
	CHECK(display.selection().empty());

	// With no part selected, they select only the track.
	display.select({});
	tracks.select(track(upper));
	press("Down");
	CHECK(tracks.selection() == track(empty));
	CHECK(display.selection().empty());
}

TEST_CASE("Mod+K opens the Repeat Events dialog, which repeats the selected events", "[ui]")
{
	test::UiApp app({800, 300});
	ui::EventDisplay& display = app.appUi().showProject();
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	const auto part = app.call("midiPart.add", {{"track", track.at("id")}, {"position", 0}, {"length", 4 * 1720320}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	const auto parts = [&app] { return app.call("project.get").at("midiParts"); };
	REQUIRE(app.waitUntil(
		[&app, &display, part]
		{
			app.ui().key(std::nullopt, "Mod+A");
			return display.selection() == std::vector<uint64_t>{part};
		}));

	// Escape cancels it.
	app.ui().key(std::nullopt, "Mod+K");
	REQUIRE(app.waitUntil([&app] { return count(app, "#repeat-events-dialog") == 1; }));
	app.ui().key(std::nullopt, "Escape");
	REQUIRE(app.waitUntil([&app] { return count(app, "#repeat-events-dialog") == 0; }));
	CHECK(parts().size() == 1);
	click(app, selector(".timeline-ruler")); // the project window has the focus again, for its keys

	// Shared Copies, then a count of 3 typed into the field after a double click, and Enter, which clicks OK: three
	// shared copies, one after the other.
	app.ui().key(std::nullopt, "Mod+K");
	REQUIRE(app.waitUntil([&app] { return count(app, "#repeat-events-dialog") == 1; }));
	click(app, selector("#repeat-shared"));
	app.ui().click(std::nullopt, selector("#repeat-count"), ui::MouseButton::Left, 2, {});
	app.ui().text(std::nullopt, "3");
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil([&app] { return count(app, "#repeat-events-dialog") == 0; }));
	REQUIRE(app.waitUntil([&parts] { return parts().size() == 4; }));
	const Json all = parts();
	CHECK(all[0].at("shared") != 0);
	for (size_t i = 1; i < 4; ++i)
	{
		CHECK(all[i].at("position") == static_cast<int64_t>(i) * 4 * 1720320);
		CHECK(all[i].at("shared") == all[0].at("shared"));
	}
	REQUIRE(app.waitUntil([&display] { return display.selection().size() == 3; }));
	CHECK(app.keys().keysFor("edit.repeat").size() == 1); // Ctrl+K, Cmd+K on macOS
}

TEST_CASE("Mod+K, a count and Enter repeat the selected events", "[ui]")
{
	test::UiApp app({800, 300});
	ui::EventDisplay& display = app.appUi().showProject();
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	const auto part = app.call("midiPart.add", {{"track", track.at("id")}, {"position", 0}, {"length", 4 * 1720320}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	const auto parts = [&app] { return app.call("project.get").at("midiParts"); };
	REQUIRE(app.waitUntil(
		[&app, &display, part]
		{
			app.ui().key(std::nullopt, "Mod+A");
			return display.selection() == std::vector<uint64_t>{part};
		}));

	// The dialog opens with its count being edited, all of it selected: the number typed replaces it.
	app.ui().key(std::nullopt, "Mod+K");
	REQUIRE(app.waitUntil([&app] { return count(app, "#repeat-events-dialog") == 1; }));
	REQUIRE(app.waitUntil([&app] { return hasClass(app, "#repeat-count", "editing"); }));
	app.ui().text(std::nullopt, "2");
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil([&app] { return count(app, "#repeat-events-dialog") == 0; }));
	REQUIRE(app.waitUntil([&parts] { return parts().size() == 3; }));
	const Json all = parts();
	for (size_t i = 1; i < 3; ++i)
	{
		CHECK(all[i].at("position") == static_cast<int64_t>(i) * 4 * 1720320);
		CHECK(all[i].at("shared") == 0);
	}
}

TEST_CASE("the Repeat Events count is edited as its dialog shows, and again when Tab or Shift+Tab moves to it", "[ui]")
{
	test::UiApp app({800, 300});
	ui::EventDisplay& display = app.appUi().showProject();
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	const auto part = app.call("midiPart.add", {{"track", track.at("id")}, {"position", 0}, {"length", 4 * 1720320}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	REQUIRE(app.waitUntil(
		[&app, &display, part]
		{
			app.ui().key(std::nullopt, "Mod+A");
			return display.selection() == std::vector<uint64_t>{part};
		}));

	// Editing starts as the dialog shows, before the next update, so that the count's text field has the focus and
	// SDL's text input is on for the keys after Mod+K: a real keyboard's keys only come with their text while it is.
	app.keys().run("edit.repeat", Json::object(), app.main(), nullptr);
	const Rml::Element* focus = app.main().context().GetFocusElement();
	REQUIRE(focus != nullptr);
	CHECK(focus->GetTagName() == "input");
	REQUIRE(focus->GetParentNode() != nullptr);
	CHECK(focus->GetParentNode()->GetId() == "repeat-count");
	CHECK(focus->GetParentNode()->IsClassSet("editing"));

	// Tab leaves it; Shift+Tab back to it, and Tab to it from the control before it, edit it again.
	app.ui().key(std::nullopt, "Tab");
	CHECK(!hasClass(app, "#repeat-count", "editing"));
	app.ui().key(std::nullopt, "Shift+Tab");
	REQUIRE(app.waitUntil([&app] { return hasClass(app, "#repeat-count", "editing"); }));
	app.ui().key(std::nullopt, "Shift+Tab");
	CHECK(!hasClass(app, "#repeat-count", "editing"));
	app.ui().key(std::nullopt, "Tab");
	REQUIRE(app.waitUntil([&app] { return hasClass(app, "#repeat-count", "editing"); }));
	app.ui().text(std::nullopt, "2");
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil([&app] { return count(app, "#repeat-events-dialog") == 0; }));
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("midiParts").size() == 3; }));
}

namespace
{
	void checkDragPastStart(bool copy, bool multiple, bool snap, bool linear)
	{
		const bool otherTrack = copy != multiple;
		INFO("copy " << copy << ", multiple " << multiple << ", snap " << snap << ", linear " << linear);
		test::UiApp app({1024, 600});
		ui::EventDisplay& display = app.appUi().showProject();
		app.setDpRatio(1.0F);
		const Json track =
			app.call("track.add", {{"type", "audio"}, {"timeBase", linear ? "linear" : "musical"}}).at("track");
		const Json destination =
			app.call("track.add", {{"type", "audio"}, {"timeBase", linear ? "linear" : "musical"}}).at("track");
		const Json media =
			app.call("media.add", {{"path", "drag.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
				.at("media");
		const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip");
		const int64_t bar = linear ? 96000 : 4 * time::g_ticksPerQuarter;
		std::vector<uint64_t> originals;
		originals.reserve(multiple ? 2 : 1);
		for (int i = 0; i < (multiple ? 2 : 1); ++i)
			originals.push_back(
				app.call("audioEvent.add",
					   {{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", (1 + (2 * i)) * bar},
						   {"length", 96000}})
					.at("event")
					.at("id")
					.get<uint64_t>());
		app.call("snap.set", {{"on", snap}, {"type", "grid"}, {"grid", "bar"}});
		auto* events =
			dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
		auto* selected = dynamic_cast<ui::EventLanes*>(
			app.main().context().GetDocument(0)->QuerySelector("event-lanes.selected-events"));
		REQUIRE(events != nullptr);
		REQUIRE(selected != nullptr);
		REQUIRE(app.waitUntil(
			[&] { return events->lanes().size() == 2 && events->lanes()[0].events.size() == originals.size(); }));
		display.zoomTo(0.0, 24.0);
		display.select(originals);
		app.shell().step(std::chrono::milliseconds(0));
		const size_t before = app.call("history.get").at("steps").size();
		const double laneHeight = events->lanes()[0].height;
		const double pressed = multiple ? 7.0 : 3.0; // press the later event of a selection
		const double delta = multiple ? 8.0 : 6.0;
		const auto at = [&](double seconds, bool down)
		{
			return ui::Target{"", 0,
				ui::Point{static_cast<int>(std::lround(events->GetAbsoluteLeft() + (seconds / display.view().scale))),
					static_cast<int>(std::lround(events->GetAbsoluteTop() + (laneHeight * (down ? 1.7 : 0.7))))}};
		};
		auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
		REQUIRE(clock != nullptr);
		clock->freeze(true);
		const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
		const std::vector<std::string> modifiers = copy ? std::vector<std::string>{"alt"} : std::vector<std::string>{};
		app.ui().press(std::nullopt, at(pressed, false), ui::MouseButton::Left, modifiers);
		clock->advance(1.0);
		app.ui().move(std::nullopt, at(pressed - delta, otherTrack), modifiers);
		app.shell().step(std::chrono::milliseconds(0));
		const size_t lane = otherTrack ? 1 : 0;
		REQUIRE(selected->lanes()[lane].events.size() == originals.size());
		CHECK(selected->lanes()[lane].events[0].start == Catch::Approx(0.0));
		if (multiple)
			CHECK(selected->lanes()[lane].events[1].start == Catch::Approx(4.0));
		app.ui().release(std::nullopt, at(pressed - delta, otherTrack), ui::MouseButton::Left, modifiers);
		REQUIRE(app.waitUntil([&] { return app.call("history.get").at("steps").size() == before + 1; }));
		const Json after = app.call("project.get").at("audioEvents");
		REQUIRE(after.size() == originals.size() * (copy ? 2 : 1));
		REQUIRE(app.waitUntil([&] { return display.selection().size() == originals.size(); }));
		for (size_t i = 0; i < after.size(); ++i)
		{
			const Json& event = after[i];
			const bool original =
				std::find(originals.begin(), originals.end(), event.at("id").get<uint64_t>()) != originals.end();
			if (copy && original)
			{
				CHECK(event.at("position") == static_cast<int64_t>(1 + (2 * i)) * bar);
			}
			else
			{
				CHECK(event.at("position") == static_cast<int64_t>(2 * (i % originals.size())) * bar);
				CHECK(event.at("track") == (otherTrack ? destination.at("id") : track.at("id")));
			}
		}
		REQUIRE(app.waitUntil(
			[&]
			{
				return selected->lanes()[lane].events.size() == originals.size() &&
					selected->lanes()[lane].events[0].start == 0.0;
			}));
		app.call("history.undo");
		const Json undone = app.call("project.get").at("audioEvents");
		REQUIRE(undone.size() == originals.size());
		for (size_t i = 0; i < undone.size(); ++i)
		{
			CHECK(undone[i].at("position") == static_cast<int64_t>(1 + (2 * i)) * bar);
			CHECK(undone[i].at("track") == track.at("id"));
		}
	}
}

TEST_CASE(
	"event drags past the project start clamp the preview and the edit together: a move of one event", "[ui][slow]")
{
	const bool snap = GENERATE(false, true);
	const bool linear = GENERATE(false, true);
	checkDragPastStart(false, false, snap, linear);
}

TEST_CASE("event drags past the project start clamp the preview and the edit together: a move of several events",
	"[ui][slow]")
{
	const bool snap = GENERATE(false, true);
	const bool linear = GENERATE(false, true);
	checkDragPastStart(false, true, snap, linear);
}

TEST_CASE(
	"event drags past the project start clamp the preview and the edit together: a copy of one event", "[ui][slow]")
{
	const bool snap = GENERATE(false, true);
	const bool linear = GENERATE(false, true);
	checkDragPastStart(true, false, snap, linear);
}

TEST_CASE("event drags past the project start clamp the preview and the edit together: a copy of several events",
	"[ui][slow]")
{
	const bool snap = GENERATE(false, true);
	const bool linear = GENERATE(false, true);
	checkDragPastStart(true, true, snap, linear);
}

TEST_CASE("MIDI parts show at their time and length in the project the app starts with (#1855)", "[ui]")
{
	// As the app starts without a project given: the project window, then the start screen over it. Musical positions
	// are in ticks, time::g_ticksPerQuarter to the quarter note: the 3840 ticks of #1855 are about a millisecond.
	test::UiApp app({800, 600});
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return count(app, "#start-screen") == 1 && visible(app, "#start-screen"); }));
	const auto lanes = [&app]() -> const std::vector<ui::EventLanes::Lane>&
	{
		auto* found =
			dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
		REQUIRE(found != nullptr);
		return found->lanes();
	};
	// A part from 1 to 3 seconds at 120 BPM on a new track, as the last lane shows it.
	const auto addPart = [&](const char* type)
	{
		const Json track = app.call("track.add", {{"type", type}}).at("track");
		app.call("midiPart.add",
			{{"track", track.at("id")}, {"position", 2 * time::g_ticksPerQuarter},
				{"length", 4 * time::g_ticksPerQuarter}});
		const size_t lane = app.call("project.get").at("tracks").size() - 1;
		REQUIRE(app.waitUntil([&] { return lanes().size() > lane && !lanes()[lane].events.empty(); }));
		INFO(type);
		CHECK(lanes()[lane].events[0].start == Catch::Approx(1.0));
		CHECK(lanes()[lane].events[0].length == Catch::Approx(2.0));
	};
	addPart("midi");
	addPart("instrument");
	// And once the start screen was closed without a project chosen.
	click(app, selector("#start-screen button[result=cancel]"));
	REQUIRE(app.waitUntil([&app] { return count(app, "#start-screen") == 0 || !visible(app, "#start-screen"); }));
	addPart("midi");
}
