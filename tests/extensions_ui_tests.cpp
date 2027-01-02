// SPDX-License-Identifier: GPL-3.0-or-later
// Audio > Extensions (#185, docs/features/extensions.md) in the app's UI, driven with ui::Automation as MCP's UI tools
// drive it, with the ARA test plugin. tests/extensions_tests.cpp checks the commands themselves.
#include "engine/plugins/hostmanager.h"
#include "engine/time/tempomap.h"
#include "testutils/heldjob.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

// CMake passes the full paths; the fallbacks only serve tools that compile this file on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif
#ifndef GNUBASE_TEST_PLUGINS_DIR
#define GNUBASE_TEST_PLUGINS_DIR "plugins"
#endif

using namespace gnubase;
using engine::Json;

namespace
{
	// The project window with a clip that two events on an audio track play, and the ARA test plugin.
	struct Window
	{
		Window()
		{
			app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
			app.engine().pluginHosts().setLaunchTimeout(std::chrono::seconds(60));
			test::Audio audio;
			audio.samples.assign(48000, 0.5F);
			test::writeWav(dir.path() / "take.wav", audio);
			track = addTrack();
			const Json media = app.call("media.add", {{"path", (dir.path() / "take.wav").u8string()}}).at("media");
			clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<uint64_t>();
			for (const int64_t position : {int64_t{0}, 4 * time::g_ticksPerQuarter}) // in bars 1 and 2, both in view
				events.push_back(addEvent(track, position));
			REQUIRE(app.waitUntil([&] { return display.audioEventSpans().size() == 2; }));
		}

		uint64_t addTrack() { return app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>(); }

		uint64_t addEvent(uint64_t onto, int64_t position)
		{
			return app
				.call("audioEvent.add",
					{{"track", onto}, {"clip", clip}, {"position", position}, {"offset", 0}, {"length", 48000}})
				.at("event")
				.at("id")
				.get<uint64_t>();
		}

		void scan()
		{
			const std::filesystem::path plugins = std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "clap";
			app.call("plugins.scan",
				{{"paths",
					 Json::array({(plugins / "gnubase-test-ara.clap").u8string(),
						 (plugins / "gnubase-test-gain.clap").u8string()})},
					{"timeout", 60000}});
			// The menu and the event's context menu ask the engine for the plugins on their own.
			REQUIRE(app.waitUntil(
				[&]
				{
					return elements("#extensions-menu menuitem[extension]").size() == 1 &&
						elements("#event-extensions-menu menuitem[extension]").size() == 1;
				}));
			const Json item = elements("#extensions-menu menuitem[extension]").at(0);
			plugin = item.at("attributes").at("extension").get<std::string>();
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }

		bool visible(const std::string& selector)
		{
			const Json found = elements(selector);
			return !found.empty() && found.at(0).at("visible") == true;
		}

		bool enabled(const std::string& selector)
		{
			const Json found = elements(selector);
			return !found.empty() && !found.at(0).at("attributes").contains("disabled");
		}

		// The info line without the fields that would leave the Extension field no room in this window.
		void showInfoLine()
		{
			ui::Docking& docking = app.appUi().docking();
			docking.setVisible("project", "infoLine", true);
			for (const char* field : {"start", "end", "length", "volume", "invertPhase", "mute", "lock"})
				docking.setSectionHidden("project", "infoLine", field, true);
		}

		void click(const std::string& selector)
		{
			INFO(selector);
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Clicks an item of the submenu Audio > Extensions.
		void choose(const std::string& item)
		{
			const std::string selector = "#extensions-menu menuitem" + item;
			REQUIRE(app.waitUntil([&] { return enabled(selector); }));
			click("#menu-bar button[menu=audio-menu]");
			app.ui().move(std::nullopt, {"#extensions-submenu", 0, std::nullopt});
			REQUIRE(app.waitUntil([&] { return visible(selector); }));
			click(selector);
		}

		// Chooses an option of a drop-down list.
		void pick(const std::string& list, const std::string& value)
		{
			const auto optionAt = [&]
			{
				const Json options = test::selectOptions(app, list);
				for (size_t i = 0; i < options.size(); ++i)
					if (options.at(i).at("value") == value)
						return static_cast<int>(i);
				return -1;
			};
			REQUIRE(app.waitUntil([&] { return visible(list) && optionAt() >= 0; }));
			const int index = optionAt();
			click(list);
			Rml::Element* option = nullptr;
			Rml::Context& context = app.main().context();
			for (int i = 0; i < context.GetNumDocuments(); ++i)
				if (auto* select =
						dynamic_cast<Rml::ElementFormControlSelect*>(context.GetDocument(i)->QuerySelector(list)))
					option = select->GetOption(index);
			REQUIRE(option != nullptr);
			// RmlUi lays the opened list out as its window renders, which a hidden window without a swapchain, as on
			// Linux without a display, doesn't do in a step: a screenshot does, so that the click lands on the option.
			app.ui().screenshot(std::nullopt, {});
			const Rml::Vector2f at = option->GetAbsoluteOffset(Rml::BoxArea::Border) +
				(option->GetBox().GetSize(Rml::BoxArea::Border) / 2.0F);
			app.ui().click(std::nullopt,
				{"", 0, ui::Point{static_cast<int>(std::lround(at.x)), static_cast<int>(std::lround(at.y))}},
				ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json item(const char* kind, uint64_t id)
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at(kind))
				if (each.at("id") == id)
					return each;
			FAIL("no item " << id << " in " << kind);
		}

		Json processesOf(uint64_t event)
		{
			return item("clips", item("audioEvents", event).at("clip").get<uint64_t>()).at("processes");
		}

		// What an element says, empty without any.
		std::string text(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.empty() ? std::string() : found.at(0).value("text", std::string());
		}

		bool marked(uint64_t event)
		{
			return !elements(".part-mark.extension[part='" + std::to_string(event) + "']").empty();
		}

		static std::string row(uint64_t track) { return "#track-list listitem[value='" + std::to_string(track) + "']"; }

		// Drags the event, with the others selected, from one track down or up to another.
		void drag(uint64_t event, uint64_t from, uint64_t to)
		{
			// Left of the mark in the event's upper right corner.
			const Json mark = elements(".part-mark.extension[part='" + std::to_string(event) + "']").at(0).at("box");
			const auto middle = [&](uint64_t onto)
			{
				const Json box = elements(row(onto)).at(0).at("box");
				return box.at("y").get<int>() + (box.at("height").get<int>() / 2);
			};
			const int x = mark.at("x").get<int>() - 30;
			app.ui().drag(std::nullopt, {"", 0, ui::Point{x, middle(from)}}, {"", 0, ui::Point{x, middle(to)}}, {});
		}

		size_t steps() { return app.call("history.get").at("steps").size(); }

		test::TempDir dir;
		test::UiApp app{{1000, 680}};
		ui::EventDisplay& display = app.appUi().showProject();
		uint64_t track = 0;
		uint64_t clip = 0;
		std::vector<uint64_t> events;
		std::string plugin;
	};
}

TEST_CASE("Audio > Extensions gives the selected events an extension of their own and opens its editor", "[ui]")
{
	Window window;
	test::UiApp& app = window.app;
	const std::vector<uint64_t>& events = window.events;
	const auto enabled = [&](const std::string& selector) { return window.enabled(selector); };
	const auto marked = [&](uint64_t event) { return window.marked(event); };
	const auto steps = [&] { return window.steps(); };
	const auto processesOf = [&](uint64_t event) { return window.processesOf(event).size(); };
	const auto choose = [&](const std::string& item) { window.choose(item); };

	// The menu and the event's context menu list the plugins with ARA once a scan found them.
	CHECK(window.elements("#extensions-menu menuitem[extension]").empty());
	window.scan();

	const size_t before = steps();
	window.display.select({events[0]});
	REQUIRE(app.waitUntil([&] { return !enabled("#extensions-menu menuitem[command='audio.removeExtension']"); }));
	choose("[extension]");
	// Its editor opens, in which the test plugin makes an edit at once: a second undo step.
	REQUIRE(app.waitUntil([&] { return steps() == before + 2; }));
	REQUIRE(app.waitUntil([&] { return marked(events[0]); }));
	CHECK(processesOf(events[0]) == 1);
	CHECK(processesOf(events[1]) == 0); // it keeps the clip as it was
	CHECK(!marked(events[1]));

	choose("[command='audio.removeExtension']");
	REQUIRE(app.waitUntil([&] { return !marked(events[0]); }));
	CHECK(processesOf(events[0]) == 0);

	// Both events, one after the other.
	const size_t removed = steps();
	window.display.select(events);
	choose("[extension]");
	REQUIRE(app.waitUntil([&] { return steps() == removed + 3; })); // and the edit in the first one's editor
	REQUIRE(app.waitUntil([&] { return marked(events[0]) && marked(events[1]); }));
	choose("[command='audio.makeExtensionPermanent']");
	REQUIRE(app.waitUntil([&] { return !marked(events[0]) && !marked(events[1]); }));
	// The step the UI names for it comes from the string table, so that a translation reaches the History panel.
	CHECK(app.call("history.get").at("steps").back().at("action").get<std::string>() ==
		app.appUi().strings().text("undo.makeExtensionPermanent"));
}

TEST_CASE("the Extension panel opens the editor of the clip of the event it shows", "[ui]")
{
	Window window;
	test::UiApp& app = window.app;
	window.scan();
	const auto job = [&](const std::string& command, const Json& parameters)
	{
		const uint64_t id = app.call(command, parameters).at("job").at("id").get<uint64_t>();
		REQUIRE(app.waitUntil([&] { return app.call("job.get", {{"job", id}}).at("job").at("state") == "done"; }));
	};
	// The first event gets an extension of its own; the second keeps the clip without one.
	job("extension.set", {{"event", window.events[0]}, {"plugin", window.plugin}, {"sharedCopies", "newVersion"}});
	REQUIRE(app.waitUntil([&] { return window.marked(window.events[0]) && !window.marked(window.events[1]); }));
	const uint64_t first = window.item("audioEvents", window.events[0]).at("clip").get<uint64_t>();
	const uint64_t second = window.item("audioEvents", window.events[1]).at("clip").get<uint64_t>();
	REQUIRE(first != second);

	window.display.select(window.events);
	app.shell().step(std::chrono::milliseconds(0));
	window.choose("[extension]");
	const auto editorJob = [&]() -> Json
	{
		const Json jobs = app.call("job.list").at("jobs");
		Json found;
		for (const Json& job : jobs)
			if (job.at("kind") == "extension.openEditor" && job.at("state") == "done")
				found = job;
		return found;
	};
	REQUIRE(app.waitUntil([&] { return !editorJob().is_null(); }));
	const uint64_t shown = window.item("audioEvents", window.events[1]).at("clip").get<uint64_t>();
	CHECK(shown != window.item("audioEvents", window.events[0]).at("clip").get<uint64_t>());
	CHECK(editorJob().at("result").at("clip") == shown);
}

TEST_CASE("the Extension panel opens no editor until every selected event has its extension", "[ui]")
{
	Window window;
	test::UiApp& app = window.app;
	window.scan();
	app.appUi().docking().open("extension");
	const size_t before = window.steps();
	window.display.select(window.events);
	engine::Client client(app.engine());
	{
		test::HeldJob first(app.engine(), "clip.process");
		window.choose("[extension]");
		REQUIRE(app.waitUntil([&] { return first.held(); }));
		CHECK(first.release());
		// Without a step of the UI, which starts the second event's job after this one.
		REQUIRE(test::waitForJob(client, first.job()).at("state") == "done");
	}
	test::HeldJob second(app.engine(), "clip.process");
	REQUIRE(app.waitUntil([&] { return second.held(); }));
	REQUIRE(app.waitUntil([&] { return window.marked(window.events[0]); }));
	// The test plugin's editor makes an edit as it opens, which would make the held job fail.
	const auto opened = [&]
	{
		const Json jobs = app.call("job.list").at("jobs");
		return std::any_of(
			jobs.begin(), jobs.end(), [](const Json& job) { return job.at("kind") == "extension.openEditor"; });
	};
	CHECK(!app.waitUntil(opened, std::chrono::milliseconds(500)));
	CHECK(second.release());
	REQUIRE(app.waitUntil([&] { return window.marked(window.events[0]) && window.marked(window.events[1]); }));
	REQUIRE(app.waitUntil([&] { return window.steps() == before + 3; })); // and the edit in the first one's editor
	CHECK(opened());
}

TEST_CASE(
	"the Extension panel's Add Event gives the extension to an event clicked while another one's job runs", "[ui]")
{
	Window window;
	test::UiApp& app = window.app;
	window.scan();
	// The panel opens with an extension on the first event, which is then removed so that both are without one.
	const size_t before = window.steps();
	window.display.select({window.events[0]});
	window.choose("[extension]");
	REQUIRE(app.waitUntil([&] { return window.steps() == before + 2; })); // and the edit in its editor
	REQUIRE(app.waitUntil([&] { return window.marked(window.events[0]); }));
	window.choose("[command='audio.removeExtension']");
	REQUIRE(app.waitUntil([&] { return !window.marked(window.events[0]); }));
	window.click(".extension-toolbar button[control=addEvent]");
	{
		test::HeldJob held(app.engine(), "clip.process");
		window.display.select({window.events[1]});
		REQUIRE(app.waitUntil([&] { return held.held(); }));
		window.display.select({window.events[0]});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(held.release());
	}
	REQUIRE(app.waitUntil([&] { return window.marked(window.events[0]) && window.marked(window.events[1]); }));
}

TEST_CASE("the Extension panel shows the selected event's editor, in the lower zone or a window", "[ui]")
{
	Window window;
	test::UiApp& app = window.app;
	window.scan();
	CHECK(!app.appUi().docking().showing("extension"));

	// The info line's Extension field gives the event the extension.
	window.showInfoLine();
	window.display.select({window.events[0]});
	const std::string field = "#info-line select[field=extension]";
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, field) == "No Extension"; }));
	const size_t before = window.steps();
	window.pick(field, window.plugin);
	REQUIRE(app.waitUntil([&] { return window.steps() == before + 2; })); // and the test plugin's edit as it shows
	CHECK(app.appUi().docking().showing("extension"));
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, field) == "GNUbase Test ARA"; }));
	CHECK(window.text(".extension-name") == "GNUbase Test ARA");
	CHECK(window.text(".extension-toolbar button[control=addEvent]") == "Add Event");
	const std::string separate = ".extension-toolbar button[control=separateWindow]";
#if defined(_WIN32) || defined(__APPLE__)
	const bool docks = true;
#else
	const bool docks = app.shell().x11Window(app.main().id()) != 0; // without an X server no editor can be in the panel
#endif
	if (docks)
	{
		// The editor covers the panel's area, and moves into a window of its own and back.
		REQUIRE(app.waitUntil([&] { return window.enabled(separate); }));
		REQUIRE(app.waitUntil([&] { return window.text(".extension-message").empty(); }));
		window.click(separate);
		REQUIRE(app.waitUntil([&] { return window.text(separate) == "Open in Lower Zone"; }));
		CHECK(window.text(".extension-message") == "The editor is open in a window of its own.");
		window.click(separate);
		REQUIRE(app.waitUntil([&] { return window.text(separate) == "Open in Separate Window"; }));
	}
	else
	{
		REQUIRE(app.waitUntil(
			[&] { return window.text(".extension-message") == "The editor is open in a window of its own."; }));
		CHECK(!window.enabled(separate));
	}
#if defined(_WIN32) || defined(__APPLE__)
	// It goes away while another window lies over the panel, or the project window is minimized.
	const auto covered = [&] { return !window.elements(".extension-area.covered").empty(); };
	REQUIRE(app.waitUntil([&] { return !covered(); }));
	ui::Shell& shell = app.shell();
#ifdef _WIN32 // on macOS hidden windows have no order: tests/macwindows_tests.mm
	const ui::Rect whole = shell.bounds(app.main().id());
	ui::WindowSpec over;
	over.hidden = true;
	over.bounds = whole;
	const ui::WindowId second = shell.open(over).id();
	REQUIRE(app.waitUntil(covered));
	shell.setBounds(second, {whole.x, whole.y, whole.width, whole.height / 4}); // above the lower zone
	REQUIRE(app.waitUntil([&] { return !covered(); }));
	shell.setBounds(second, whole);
	REQUIRE(app.waitUntil(covered));
	shell.close(second);
	REQUIRE(app.waitUntil([&] { return !covered(); }));
#endif
	shell.minimize(app.main().id());
	REQUIRE(app.waitUntil(covered));
	shell.restore(app.main().id());
	REQUIRE(app.waitUntil([&] { return !covered(); }));
#endif
	CHECK(window.steps() == before + 2); // showing it elsewhere doesn't show it anew

	// The Functions menu of a plug-in's editor header, as far as this editor has its functions.
	const std::string menu = "#extension-functions-menu";
	const auto open = [&]
	{
		window.click(".extension-toolbar button[control=functions]");
		REQUIRE(app.waitUntil([&] { return !window.elements(menu + ".open").empty(); }));
	};
	const auto checked = [&](const std::string& item) { return !window.elements(item + ".checked").empty(); };
	const std::string larger = menu + " .extension-scale[percent=\"150\"]";
	open();
	CHECK(checked(menu + " .extension-scale[percent=\"100\"]"));
	app.ui().move(std::nullopt, {menu + " .extension-scaling", 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return window.visible(larger); }));
	window.click(larger);
	REQUIRE(app.waitUntil([&] { return checked(larger); }));
	CHECK(app.call("settings.get", {{"key", "plugins.editorScale"}}).at("value") == Json{{window.plugin, 1.5}});
	open();
	const std::string resize = menu + " .extension-allow-resize";
	CHECK(!checked(resize));
	window.click(resize);
	REQUIRE(app.waitUntil([&] { return checked(resize); }));
	CHECK(app.call("settings.get", {{"key", "plugins.allowWindowResize"}}).at("value") == Json{{window.plugin, true}});
#if defined(_WIN32) || defined(__APPLE__)
	REQUIRE(app.waitUntil([&] { return window.elements(".extension-area.covered").empty(); })); // the menu has gone
#endif

	// Add Event gives the extension to the events clicked, Remove Event takes it away.
	const std::string add = ".extension-toolbar button[control=addEvent]";
	const std::string remove = ".extension-toolbar button[control=removeEvent]";
	window.click(add);
	window.display.select({window.events[1]});
	REQUIRE(app.waitUntil([&] { return window.marked(window.events[1]); }));
	window.click(remove);
	CHECK(!window.elements(add).at(0).at("attributes").contains("checked"));
	// Its editor's edit first, which a job makes.
	REQUIRE(app.waitUntil([&] { return window.steps() == before + 4; }));
	// But not while the panel is hidden.
	app.appUi().docking().setVisible("project", "lower", false);
	window.display.select({});
	app.shell().step(std::chrono::milliseconds(0));
	window.display.select({window.events[1]});
	CHECK(!app.waitUntil([&] { return !window.marked(window.events[1]); }, std::chrono::milliseconds(500)));
	app.appUi().docking().setVisible("project", "lower", true);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.steps() == before + 4);
	std::atomic<int> opened{0};
	const engine::Listener listener(app.engine(),
		[&opened](const engine::Event& event)
		{
			if (event.name == "job.finished" && event.data.at("job").at("kind") == "extension.openEditor")
				++opened;
		});
	window.display.select({window.events[0]});
	REQUIRE(app.waitUntil([&] { return !window.marked(window.events[0]); }));
	CHECK(window.marked(window.events[1]));
	window.click(remove);
	// The editor of the extension it removed didn't open, and does once the event has one again.
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, field) == "No Extension"; }));
	CHECK(opened == 0);
	const size_t removed = window.steps();
	window.pick(field, window.plugin);
	REQUIRE(app.waitUntil([&] { return window.steps() == removed + 2; })); // with the edit in its editor
	REQUIRE(app.waitUntil([&] { return opened == 1; }));

	// Make Extension Permanent in the info line.
	window.display.select({window.events[1]});
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, field) == "GNUbase Test ARA"; }));
	window.pick(field, "permanent");
	REQUIRE(app.waitUntil([&] { return !window.marked(window.events[1]); }));
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, field) == "No Extension"; }));
}

TEST_CASE(
	"the inspector's Select Extension is for all events of an audio track, and a drag away asks to bounce", "[ui]")
{
	Window window;
	test::UiApp& app = window.app;
	window.scan();
	app.appUi().docking().setVisible("project", "left", true);
	const uint64_t other = window.addTrack();
	const auto row = [](uint64_t track) { return Window::row(track); };
	REQUIRE(app.waitUntil([&] { return !window.elements(row(other)).empty(); }));
	window.click(row(window.track) + " .track-name");
	const std::string list = ".inspector select[control=extension]";
	window.pick(list, window.plugin);
	REQUIRE(app.waitUntil([&] { return window.marked(window.events[0]) && window.marked(window.events[1]); }));
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, list) == "GNUbase Test ARA"; }));
	CHECK(window.visible(row(window.track) + " .track-extension"));
	CHECK(!window.visible(row(other) + " .track-extension"));
	// The track is selected, so the panel opens the editor of its first event.
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json processes = window.processesOf(window.events[0]);
			return processes.size() == 1 &&
				!processes.at(0).at("settings").at("state").get_ref<const std::string&>().empty();
		}));

	// Not for one of its events.
	window.showInfoLine();
	window.display.select({window.events[0]});
	REQUIRE(app.waitUntil(
		[&] { return test::selectedOption(app, "#info-line select[field=extension]") == "GNUbase Test ARA"; }));
	CHECK(!window.enabled("#info-line select[field=extension]"));

	// Dragged to the track without it, the events keep the edits or lose them, as the user says.
	const auto dragAway = [&](uint64_t event)
	{
		window.drag(event, window.track, other);
		REQUIRE(app.waitUntil([&] { return window.visible("#bounce-extension-dialog"); }));
		CHECK(window.item("audioEvents", event).at("track") == other);
		CHECK(window.visible("#bounce-extension-dialog .message"));
	};
	dragAway(window.events[0]);
	window.click("#bounce-extension-dialog button[result=yes]");
	REQUIRE(app.waitUntil([&] { return !window.marked(window.events[0]); }));
	CHECK(window.processesOf(window.events[0]).empty());
	CHECK(window.processesOf(window.events[1]).size() == 1);
	dragAway(window.events[1]);
	window.click("#bounce-extension-dialog button[result=no]");
	REQUIRE(app.waitUntil([&] { return !window.marked(window.events[1]); }));

	window.click(row(window.track) + " .track-name");
	window.pick(list, "");
	REQUIRE(app.waitUntil([&] { return window.item("tracks", window.track).at("extension").is_null(); }));
	REQUIRE(app.waitUntil([&] { return !window.visible(row(window.track) + " .track-extension"); }));
}

TEST_CASE("Make Extension Permanent is for every event that plays the clip, a new extension for one", "[ui]")
{
	Window window;
	test::UiApp& app = window.app;
	window.scan();
	window.showInfoLine();
	const std::string field = "#info-line select[field=extension]";
	const auto job = [&](const std::string& command, const Json& parameters)
	{
		const uint64_t id = app.call(command, parameters).at("job").at("id").get<uint64_t>();
		REQUIRE(app.waitUntil([&] { return app.call("job.get", {{"job", id}}).at("job").at("state") == "done"; }));
	};
	const auto clipOf = [&](uint64_t event) { return window.item("audioEvents", event).at("clip").get<uint64_t>(); };

	// Two events play one clip with an extension (reference manual p. 705).
	job("extension.set", {{"clip", window.clip}, {"plugin", window.plugin}});
	const Json rendered = window.item("clips", window.clip).at("media");
	window.display.select({window.events[0]});
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, field) == "GNUbase Test ARA"; }));
	window.pick(field, "permanent");
	REQUIRE(app.waitUntil([&] { return !window.marked(window.events[0]) && !window.marked(window.events[1]); }));
	for (const uint64_t event : window.events)
	{
		CHECK(clipOf(event) == window.clip);
		CHECK(window.processesOf(event).empty());
	}
	CHECK(window.item("clips", window.clip).at("media") == rendered);

	// An event whose clip only an inactive version plays too gets a new version of it, without a question.
	const auto lone = window.addTrack();
	const Json media = window.item("clips", window.clip).at("media");
	const uint64_t clip = app.call("clip.add", {{"media", media}}).at("clip").at("id").get<uint64_t>();
	const uint64_t event =
		app.call("audioEvent.add", {{"track", lone}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 48000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	app.call("trackVersion.duplicate", {{"tracks", {lone}}});
	uint64_t active = 0;
	const Json project = app.call("project.get");
	for (const Json& each : project.at("audioEvents"))
		if (each.at("track") == lone)
			active = each.at("id").get<uint64_t>();
	REQUIRE(active != 0);
	CHECK(active != event);
	REQUIRE(app.waitUntil([&] { return window.display.audioEventSpans().size() == 3; }));
	window.display.select({active});
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, field) == "No Extension"; }));
	window.pick(field, window.plugin);
	REQUIRE(app.waitUntil([&] { return window.marked(active); }));
	CHECK(clipOf(active) != clip);
	CHECK(window.item("clips", clip).at("processes").empty());
}

TEST_CASE("the question after a drag is only for the events that left a track with an extension", "[ui]")
{
	Window window;
	test::UiApp& app = window.app;
	window.scan();
	const uint64_t second = window.addTrack();
	const uint64_t third = window.addTrack();
	const uint64_t own = window.addEvent(second, 0);
	const auto job = [&](const std::string& command, const Json& parameters)
	{
		const uint64_t id = app.call(command, parameters).at("job").at("id").get<uint64_t>();
		REQUIRE(app.waitUntil([&] { return app.call("job.get", {{"job", id}}).at("job").at("state") == "done"; }));
	};
	job("extension.set", {{"event", own}, {"plugin", window.plugin}, {"sharedCopies", "newVersion"}});
	job("extension.setTrack", {{"track", window.track}, {"plugin", window.plugin}});
	REQUIRE(app.waitUntil([&] { return window.marked(own) && window.marked(window.events[0]); }));
	REQUIRE(app.waitUntil([&] { return !window.elements(Window::row(third)).empty(); }));

	window.display.select({window.events[0], own});
	app.shell().step(std::chrono::milliseconds(0));
	window.drag(window.events[0], window.track, second);
	REQUIRE(app.waitUntil([&] { return window.visible("#bounce-extension-dialog"); }));
	CHECK(window.item("audioEvents", window.events[0]).at("track") == second);
	CHECK(window.item("audioEvents", own).at("track") == third);
	window.click("#bounce-extension-dialog button[result=no]");
	REQUIRE(app.waitUntil([&] { return !window.marked(window.events[0]); }));
	CHECK(window.processesOf(window.events[0]).empty());
	CHECK(!app.waitUntil([&] { return !window.marked(own); }, std::chrono::milliseconds(300)));
	CHECK(window.processesOf(own).size() == 1);
}

TEST_CASE("the Extension panel opens one editor for the selected events", "[ui]")
{
	Window window;
	test::UiApp& app = window.app;
	window.scan();
	// The events get a clip each with the extension, and one editor, in which the test plugin edits both.
	window.display.select(window.events);
	window.choose("[extension]");
	REQUIRE(app.waitUntil([&] { return window.marked(window.events[0]) && window.marked(window.events[1]); }));
	std::vector<uint64_t> clips;
	clips.reserve(window.events.size());
	for (const uint64_t event : window.events)
		clips.push_back(window.item("audioEvents", event).at("clip").get<uint64_t>());
	const auto jobs = [&](const std::string& kind)
	{
		std::vector<Json> done;
		const Json all = app.call("job.list").at("jobs");
		for (const Json& job : all)
			if (job.at("kind") == kind && job.at("state") == "done")
				done.push_back(job.at("result"));
		return done;
	};
	REQUIRE(app.waitUntil([&] { return jobs("extension.openEditor").size() == 1; }));
	CHECK(jobs("extension.openEditor").front().at("clips") == Json(clips));
	REQUIRE(app.waitUntil([&] { return !jobs("extension.edit").empty(); }));
	CHECK(jobs("extension.edit").front().at("clips").size() == 2);

	// One of them alone has an editor of its own again.
	window.display.select({window.events[1]});
	REQUIRE(app.waitUntil([&] { return jobs("extension.openEditor").size() == 2; }));
	CHECK(jobs("extension.openEditor").back().at("clips") == Json::array({clips[1]}));
}
