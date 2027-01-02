// SPDX-License-Identifier: GPL-3.0-or-later
// The articulation map setup and the inspector's Articulation Map section in the app (#175,
// docs/features/articulation-maps.md), and the Articulations lane, the info line's Articulations field and the list
// editor's directions and attributes (#1112), driven with ui::Automation as MCP's UI tools drive them.
// tests/articulationmaps_tests.cpp checks the maps in the engine.
#include "engine/time/tempomap.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	// The project window with the inspector, showing an instrument track.
	struct Fixture
	{
		explicit Fixture(std::vector<std::unique_ptr<midi::Backend>> midiBackends = midi::makeBackends())
			: app({1024, 768}, std::move(midiBackends)), display(app.appUi().showProject())
		{
			app.setDpRatio(1.0F);
			app.appUi().docking().open("inspector");
			track = app.call("track.add", {{"type", "instrument"}, {"name", "Strings"}})
						.at("track")
						.at("id")
						.get<uint64_t>();
			REQUIRE(app.waitUntil([this] { return display.project().value("tracks", Json::array()).size() == 1; }));
			app.appUi().trackList()->select({track});
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }

		bool shown(const std::string& selector)
		{
			const Json found = elements(selector);
			return !found.empty() && found[0].at("visible").get<bool>();
		}

		// Whether the element has the keyboard focus, which RmlUi marks as the pseudo class focus.
		bool focused(const std::string& selector)
		{
			const Json found = elements(selector);
			if (found.empty())
				return false;
			const Json classes = found.at(0).value("pseudoClasses", Json::array());
			return std::find(classes.begin(), classes.end(), "focus") != classes.end();
		}

		void click(const std::string& selector)
		{
			INFO(selector);
			REQUIRE(app.waitUntil([&] { return shown(selector); }));
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Clicks an element with Ctrl held, which the maps list takes as adding it to the selection (#3381).
		void ctrlClick(const std::string& selector)
		{
			INFO(selector);
			REQUIRE(app.waitUntil([&] { return shown(selector); }));
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Clicks an element with Shift held, which the maps list takes as selecting the maps to it (#3381).
		void shiftClick(const std::string& selector)
		{
			INFO(selector);
			REQUIRE(app.waitUntil([&] { return shown(selector); }));
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {"shift"});
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Types into a text field and presses Enter.
		void write(const std::string& selector, const std::string& value)
		{
			click(selector);
			app.ui().key(std::nullopt, "Mod+A");
			app.ui().text(std::nullopt, value);
			app.ui().key(std::nullopt, "Enter");
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Types into a text field of a dialog without pressing Enter, which clicks the dialog's OK button.
		void type(const std::string& selector, const std::string& value)
		{
			click(selector);
			app.ui().key(std::nullopt, "Mod+A");
			app.ui().text(std::nullopt, value);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// The mouse moves over an element, which shows the submenu of a menu item (p. 1272).
		void move(const std::string& selector)
		{
			REQUIRE(app.waitUntil([&] { return shown(selector); }));
			app.ui().move(std::nullopt, {selector, 0, std::nullopt});
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Clicks an item of the Sound Slot Actions menu (p. 1272), of the Remote Trigger submenu too.
		void action(const std::string& item, const std::string& submenu = {})
		{
			click("#articulation-slot-actions");
			if (!submenu.empty())
				move(submenu);
			click(item);
		}

		Json maps() { return app.call("project.get").at("articulationMaps"); }

		// The names the setup's list shows.
		std::vector<std::string> listed()
		{
			std::vector<std::string> names;
			for (const Json& item : elements("#articulation-maps listitem .map-name"))
				names.push_back(item.value("text", std::string()));
			return names;
		}

		// Answers the OS's file dialog that is open with a file.
		void answer(const std::filesystem::path& file)
		{
			REQUIRE(app.waitUntil([this] { return app.shell().fileDialogs().size() == 1; }));
			app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file});
		}

		std::string message()
		{
			const Json found = elements("#articulation-maps-message");
			return found.empty() ? std::string() : found[0].value("text", std::string());
		}

		uint64_t trackMap()
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("tracks"))
				if (each.at("id") == track)
					return each.value("articulationMap", uint64_t{0});
			return 0;
		}

		test::UiApp app{{1024, 768}}; // the setup, with a map in it, is taller: it scrolls (#1933)
		ui::EventDisplay& display;
		uint64_t track = 0;
	};
}

TEST_CASE("the articulation map setup adds and edits maps, and the inspector assigns them", "[ui]")
{
	Fixture f;
	// The inspector's section opens the setup for the track; the sections above it closed, so that it is in view.
	for (const char* section : {"basics", "routing", "modifiers"})
		f.click(".inspector [section=" + std::string(section) + "] .section-header");
	f.click(".inspector .inspector-articulation-setup");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0)); // its Lua fills it when it shows

	// Add Map asks for the map's name in its dialog (p. 1267), which adds it.
	f.click("#articulation-map-add");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-add-map-dialog"); }));
	f.type("#articulation-add-map-name", "Strings");
	f.click("#articulation-add-map-ok");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().size() == 1; }));
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("name") == "Strings"; }));

	// An articulation and a sound slot with it, triggered by key 37 and switching with the key switch 24.
	f.click("#articulation-add");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("articulations").size() == 1; }));
	f.write("#articulation-map input[kind=articulation][key=name]", "Pizzicato");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("articulations").at(0).at("name") == "Pizzicato"; }));
	f.action("menuitem#articulation-slot-add-menu");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("slots").size() == 1; }));
	f.write("#articulation-map input[kind=slot][key=articulations]", "Pizzicato");
	f.write("#articulation-map input[kind=slot][key=trigger]", "37");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json slot = f.maps().at(0).at("slots").at(0);
			return slot.at("articulations") == Json{"Pizzicato"} && slot.at("trigger") == 37;
		}));
	f.click("#articulation-output-add");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("slots").at(0).at("outputs").size() == 1; }));
	f.write("#articulation-map input[kind=output][key=data1]", "24");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("slots").at(0).at("outputs").at(0).at("data1") == 24; }));
	f.write("#articulation-map input[kind=modifier][key=transpose]", "12");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("slots").at(0).at("transpose") == 12; }));

	// What the engine refuses shows its message: the articulation isn't the map's.
	f.write("#articulation-map input[kind=slot][key=articulations]", "Legato");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json message = f.elements("#articulation-maps-message");
			return !message.empty() && message[0].value("text", std::string()).find("Legato") != std::string::npos;
		}));
	CHECK(f.maps().at(0).at("slots").at(0).at("articulations") == Json{"Pizzicato"});

	// Assign to Track, then the inspector's selector takes it off again.
	f.click("#articulation-map-assign");
	const auto id = f.maps().at(0).at("id").get<uint64_t>();
	REQUIRE(f.app.waitUntil([&f, id] { return f.trackMap() == id; }));
	f.click("#articulation-maps-close");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-maps-dialog").empty(); }));
	f.click(".inspector select[control=articulationMap]");
	f.app.ui().key(std::nullopt, "Up");
	f.click(".inspector select[control=articulationMap]");
	REQUIRE(f.app.waitUntil([&f] { return f.trackMap() == 0; }));

	// The MIDI menu opens the setup too; Remove Map removes the map.
	f.click("#menu-bar button[menu=midi-menu]");
	f.click("menuitem[command=\"midi.articulationMapSetup\"]");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click("#articulation-map-remove");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().empty(); }));
}

TEST_CASE("the articulation map setup shows changes from elsewhere, and imports and exports maps", "[ui]")
{
	Fixture f;
	f.click("#menu-bar button[menu=midi-menu]");
	f.click("menuitem[command=\"midi.articulationMapSetup\"]");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));

	// A map added and renamed through the engine API shows; an edit after that keeps the new name.
	const auto id = f.app.call("articulationMap.add", {{"name", "Brass"}}).at("map").at("id").get<uint64_t>();
	REQUIRE(f.app.waitUntil([&f] { return f.listed() == std::vector<std::string>{"Brass"}; }));
	f.app.call("articulationMap.set", {{"map", id}, {"name", "Horns"}});
	REQUIRE(f.app.waitUntil([&f] { return f.listed() == std::vector<std::string>{"Horns"}; }));
	f.click("#articulation-add");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("articulations").size() == 1; }));
	CHECK(f.maps().at(0).at("name") == "Horns");

	// Export Map writes the file the user chose; Import Map adds it as a new map, which the setup selects.
	const test::TempDir dir;
	f.click("#articulation-map-export");
	f.answer(dir.path() / "Horns");
	const std::filesystem::path file = dir.path() / "Horns.articulationmap";
	REQUIRE(f.app.waitUntil([&file] { return std::filesystem::exists(file); }));
	f.app.call("articulationMap.set", {{"map", id}, {"name", "Strings"}});
	f.click("#articulation-map-import");
	f.answer(file);
	REQUIRE(f.app.waitUntil([&f] { return f.listed() == std::vector<std::string>{"Strings", "Horns"}; }));
	CHECK(f.maps().at(1).at("articulations").size() == 1);
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json selected = f.elements("#articulation-maps listitem.selected .map-name");
			return selected.size() == 1 && selected[0].value("text", std::string()) == "Horns";
		}));

	// An undo shows too; an import that fails shows why.
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&f] { return f.listed() == std::vector<std::string>{"Strings"}; }));
	std::ofstream(dir.path() / "Broken.articulationmap") << "not a map";
	f.click("#articulation-map-import");
	f.answer(dir.path() / "Broken.articulationmap");
	REQUIRE(f.app.waitUntil([&f] { return !f.message().empty(); }));
	CHECK(f.listed() == std::vector<std::string>{"Strings"});

	// Export Map offers the map's name as the file name, without what file names can't have, and shows why an
	// export failed.
	f.app.call("articulationMap.set", {{"map", id}, {"name", "Strings/Pizz"}});
	REQUIRE(f.app.waitUntil([&f] { return f.listed() == std::vector<std::string>{"Strings/Pizz"}; }));
	f.click("#articulation-map-export");
	REQUIRE(f.app.waitUntil([&f] { return f.app.shell().fileDialogs().size() == 1; }));
	CHECK(f.app.shell().fileDialogs().begin()->second.location.u8string() == "Strings_Pizz.articulationmap");
	f.answer(dir.path() / "missing" / "Strings");
	REQUIRE(f.app.waitUntil([&f] { return f.message().find("can't write") != std::string::npos; }));
}

TEST_CASE("opening the setup, the profile manager or the workspaces organizer again keeps one set of handlers", "[ui]")
{
	Fixture f;
	// How many gnubase.on handlers the UI's Lua has for an event: the count comes back as the message of a run that
	// fails on purpose, between two #.
	const auto handlers = [&f](const std::string& event)
	{
		const std::string error =
			f.app.lua()
				.run("error('#' .. #(debug.getregistry()['gnubase.handlers']['" + event + "'] or {}) .. '#', 0)",
					"count")
				.value_or("");
		const size_t from = error.find('#') + 1;
		REQUIRE(from > 0);
		return std::stoi(error.substr(from, error.find('#', from) - from));
	};
	// Each dialog: its UI command, its document, its close button, and an event its Lua follows.
	const std::vector<std::vector<std::string>> dialogs = {
		{"midi.articulationMapSetup", "#articulation-maps-dialog", "#articulation-maps-close", "articulationMap.added"},
		{"window.profiles", "#profiles-dialog", "#profile-close", "profile.changed"},
		{"window.workspaces", "#workspaces-dialog", "#workspaces-close", "workspace.changed"}};
	for (const std::vector<std::string>& dialog : dialogs)
	{
		INFO(dialog[0]);
		const int before = handlers(dialog[3]);
		for (int open = 0; open < 2; ++open)
		{
			f.app.keys().run(dialog[0], Json::object(), f.app.main(), nullptr);
			REQUIRE(f.app.waitUntil([&] { return f.shown(dialog[1]); }));
			f.app.shell().step(std::chrono::milliseconds(0));
			CHECK(f.elements(dialog[1]).size() == 1);
			CHECK(handlers(dialog[3]) == before + 1);
		}
		f.click(dialog[2]);
		REQUIRE(f.app.waitUntil([&] { return f.elements(dialog[1]).empty(); }));
		CHECK(handlers(dialog[3]) == before);
	}
}

TEST_CASE("the articulation map setup opened again for another track assigns to that track", "[ui]")
{
	Fixture f;
	// Track A, the fixture's, has the second of two maps; track B none.
	f.app.call("articulationMap.add", {{"name", "Brass"}});
	const auto second = f.app.call("articulationMap.add", {{"name", "Strings"}}).at("map").at("id").get<uint64_t>();
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", second}});
	const auto other =
		f.app.call("track.add", {{"type", "instrument"}, {"name", "Winds"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(f.app.waitUntil([&f] { return f.display.project().value("tracks", Json::array()).size() == 2; }));
	// The setup for B, then for A, which selects A's map, then for B again, which keeps it: Assign to Track
	// assigns it to B.
	for (const uint64_t track : {other, f.track, other})
	{
		f.app.appUi().trackList()->select({track});
		f.app.shell().step(std::chrono::milliseconds(0));
		f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
		REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
		f.app.shell().step(std::chrono::milliseconds(0));
	}
	CHECK(f.elements("#articulation-maps-dialog").size() == 1);
	f.click("#articulation-map-assign");
	REQUIRE(f.app.waitUntil(
		[&f, other, second]
		{
			const Json project = f.app.call("project.get");
			for (const Json& each : project.at("tracks"))
				if (each.at("id") == other)
					return each.value("articulationMap", uint64_t{0}) == second;
			return false;
		}));
	CHECK(f.trackMap() == second);
}

TEST_CASE("the articulation map setup opened again without a track can't assign, and for its track keeps the map shown",
	"[ui]")
{
	Fixture f;
	// The fixture's track has the second of two maps.
	f.app.call("articulationMap.add", {{"name", "Brass"}});
	const auto second = f.app.call("articulationMap.add", {{"name", "Strings"}}).at("map").at("id").get<uint64_t>();
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", second}});
	const auto open = [&f]
	{
		f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
		REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto selected = [&f]
	{
		const Json item = f.elements("#articulation-maps listitem.selected .map-name");
		return item.size() == 1 ? item[0].value("text", std::string()) : std::string();
	};
	open();
	REQUIRE(f.app.waitUntil([&] { return selected() == "Strings"; }));
	// Browsed to the first map, then opened again for the same track: it stays.
	f.app.ui().click(std::nullopt, {"#articulation-maps listitem", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return selected() == "Brass"; }));
	open();
	CHECK(selected() == "Brass");
	CHECK(f.shown("#articulation-map-assign"));
	// Without a MIDI or instrument track selected there is no track to assign to, as when it opens fresh.
	f.app.appUi().trackList()->select({});
	f.app.shell().step(std::chrono::milliseconds(0));
	open();
	CHECK_FALSE(f.shown("#articulation-map-assign"));
	// The track again: its map, and Assign to Track.
	f.app.appUi().trackList()->select({f.track});
	f.app.shell().step(std::chrono::milliseconds(0));
	open();
	CHECK(selected() == "Strings");
	CHECK(f.shown("#articulation-map-assign"));
	CHECK(f.elements("#articulation-maps-dialog").size() == 1);
}

TEST_CASE("the articulation map setup opened without a track can't assign, and a new project drops its track", "[ui]")
{
	Fixture f;
	const auto open = [&f]
	{
		f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
		REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	// Opened fresh without a MIDI or instrument track selected: the map shows, but there is no track to assign it to.
	f.app.call("articulationMap.add", {{"name", "Brass"}});
	f.app.appUi().trackList()->select({});
	f.app.shell().step(std::chrono::milliseconds(0));
	open();
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-map"); }));
	CHECK_FALSE(f.shown("#articulation-map-assign"));
	CHECK_FALSE(f.shown("#articulation-key-switches")); // nor one to import key switches from
	f.click("#articulation-maps-close");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-maps-dialog").empty(); }));

	// Opened for the track, then a new project: object ids are per project, so the setup has no track any more.
	f.app.appUi().trackList()->select({f.track});
	f.app.shell().step(std::chrono::milliseconds(0));
	open();
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-map-assign"); }));
	CHECK(f.elements("body[track]").size() == 1);
	f.app.call("project.new");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("body[track]").empty(); }));
	CHECK(f.elements("#articulation-map-assign.unavailable").size() == 1);

	// Opened again for a track of the new project: that track's setup, which assigns to it.
	const auto map = f.app.call("articulationMap.add", {{"name", "Piano"}}).at("map").at("id").get<uint64_t>();
	const auto track =
		f.app.call("track.add", {{"type", "midi"}, {"name", "Piano"}}).at("track").at("id").get<uint64_t>();
	// The old project has one track too, so wait for the new one by name, not by count.
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json tracks = f.display.project().value("tracks", Json::array());
			return tracks.size() == 1 && tracks.at(0).value("name", std::string()) == "Piano";
		}));
	f.app.appUi().trackList()->select({track});
	f.app.shell().step(std::chrono::milliseconds(0));
	open();
	f.click("#articulation-map-assign");
	f.track = track;
	REQUIRE(f.app.waitUntil([&f, map] { return f.trackMap() == map; }));
}

TEST_CASE("Add Map with Import Key Switches makes the track's instrument's key switches the map's sound slots", "[ui]")
{
	// The test synth reports the key switches Sustain and Staccato (p. 1284).
	Fixture f;
	const Json project = f.app.call("project.get");
	f.app.call("channel.set", {{"channel", project.at("tracks").at(0).at("channel")}, {"instrument", "testSynth"}});
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));

	f.click("#articulation-map-import-key-switches");
	f.click("#articulation-map-add");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-add-map-dialog"); }));
	f.click("#articulation-add-map-ok");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().size() == 1; }));
	const Json map = f.maps().at(0);
	REQUIRE(map.at("slots").size() == 2);
	CHECK(map.at("slots").at(0).at("name") == "Sustain");
	CHECK(map.at("slots").at(1).at("name") == "Staccato");
	CHECK(map.at("slots").at(1).at("trigger") == 1);
	// The name the dialog showed came with it.
	CHECK(map.at("name") == "New Map");

	// Unchecked, Add Map adds an empty map.
	f.click("#articulation-map-import-key-switches");
	f.click("#articulation-map-add");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-add-map-dialog"); }));
	f.click("#articulation-add-map-ok");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().size() == 2; }));
	CHECK(f.maps().at(1).at("slots").empty());
}

TEST_CASE("the sound slot actions rename a slot and reset its color", "[ui]")
{
	// #3381, reference manual p. 1273: Rename asks for the picked slot's new name, and Reset Color gives it the
	// default color again, which is none of its own.
	Fixture f;
	f.app.call("articulationMap.add",
		{{"name", "Strings"},
			{"slots",
				{{{"name", "Arco"}, {"color", "#2040a0"}, {"trigger", 36}},
					{{"name", "Pizzicato"}, {"color", "#c04020"}}}}});
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto slot = [&f](size_t index) { return f.maps().at(0).at("slots").at(index); };
	const auto field = [&f](const std::string& selector)
	{
		const Json found = f.elements(selector);
		return found.empty() ? std::string() : found.at(0).at("attributes").value("value", std::string());
	};

	f.click("input[name=articulation-pick-slot][index=\"1\"]");
	f.action("menuitem#articulation-slot-reset-color");
	// No color of its own is the empty one, which the engine gives a slot that has none.
	REQUIRE(f.app.waitUntil([&slot] { return slot(0).value("color", std::string()).empty(); }));
	CHECK(slot(1).at("color") == "#c04020");

	// Rename shows the picked slot's name; OK renames it, and its row shows the new name.
	f.action("menuitem#articulation-slot-rename");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-slot-name-dialog"); }));
	REQUIRE(f.app.waitUntil([&field] { return field("#articulation-slot-name") == "Arco"; }));
	f.type("#articulation-slot-name", "Arco Long");
	f.click("#articulation-slot-name-ok");
	REQUIRE(f.app.waitUntil([&slot] { return slot(0).at("name") == "Arco Long"; }));
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json row = f.elements("#articulation-slots input[kind=slot][index=\"1\"][key=name]");
			return !row.empty() && row.at(0).at("attributes").value("value", std::string()) == "Arco Long";
		}));

	// A name that is empty or only spaces isn't taken: the dialog says what is missing and keeps the name.
	f.action("menuitem#articulation-slot-rename");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-slot-name-dialog"); }));
	f.type("#articulation-slot-name", "  ");
	f.click("#articulation-slot-name-ok");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json message = f.elements("#articulation-slot-name-message");
			return !message.empty() && !message.at(0).value("text", std::string()).empty();
		}));
	CHECK(f.shown("#articulation-slot-name-dialog"));
	CHECK(slot(0).at("name") == "Arco Long");
	f.click("#articulation-slot-name-cancel");
	REQUIRE(f.app.waitUntil([&f] { return !f.shown("#articulation-slot-name-dialog"); }));
}

TEST_CASE(
	"the sound slots have their six actions beside their list, and all of them in the Sound Slot Actions menu", "[ui]")
{
	// #3381, reference manual pp. 1269-1270: beside the list are Add Sound Slot, Add Sound Slot (Add-on), Duplicate,
	// Move Up, Move Down and Remove Sound Slot, and the Sound Slot Actions button of the menu, which has them too.
	Fixture f;
	f.app.call("articulationMap.add",
		{{"name", "Strings"},
			{"slots", {{{"name", "Arco"}, {"trigger", 36}}, {{"name", "Pizzicato"}, {"trigger", 37}}}}});
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	using Names = std::vector<std::string>;
	const auto names = [&f]
	{
		Names found;
		const Json maps = f.maps();
		if (!maps.is_array() || maps.empty())
			return found;
		for (const Json& slot : maps.at(0).value("slots", Json::array()))
			found.push_back(slot.is_object() ? slot.value("name", std::string()) : slot.dump());
		return found;
	};

	// Add Sound Slot and Add Sound Slot (Add-on), named after the articulations checked, or after their number.
	f.click("#articulation-slot-add");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("slots").size() == 3; }));
	f.click("#articulation-slot-add-on");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("slots").size() == 4; }));
	CHECK(f.maps().at(0).at("slots").at(3).at("addOn") == true);
	f.write("#articulation-slots input[kind=slot][index=\"3\"][key=name]", "Sustain");
	f.write("#articulation-slots input[kind=slot][index=\"4\"][key=name]", "Harmonic");
	REQUIRE(f.app.waitUntil([&names] { return names() == Names{"Arco", "Pizzicato", "Sustain", "Harmonic"}; }));

	// Duplicate leaves the copy's trigger out and picks the copy; Move Up and Move Down move the picked slot.
	f.click("input[name=articulation-pick-slot][index=\"3\"]");
	f.click("#articulation-slot-duplicate");
	REQUIRE(
		f.app.waitUntil([&names] { return names() == Names{"Arco", "Pizzicato", "Sustain", "Sustain", "Harmonic"}; }));
	CHECK(f.maps().at(0).at("slots").at(3).at("trigger").is_null());
	f.click("#articulation-slot-down");
	REQUIRE(
		f.app.waitUntil([&names] { return names() == Names{"Arco", "Pizzicato", "Sustain", "Harmonic", "Sustain"}; }));
	f.click("#articulation-slot-up");
	REQUIRE(
		f.app.waitUntil([&names] { return names() == Names{"Arco", "Pizzicato", "Sustain", "Sustain", "Harmonic"}; }));

	// Remove Sound Slot removes the slot picked with its radio button.
	f.click("input[name=articulation-pick-slot][index=\"4\"]");
	f.click("#articulation-slot-remove");
	REQUIRE(f.app.waitUntil([&names] { return names() == Names{"Arco", "Pizzicato", "Sustain", "Harmonic"}; }));

	// Sound Slot Actions beside them opens the menu, which has the six and the actions that are only there.
	f.click("#articulation-slot-actions");
	for (const char* item :
		{"menuitem#articulation-slot-add-menu", "menuitem#articulation-slot-add-on-menu",
			"menuitem#articulation-slot-duplicate-menu", "menuitem#articulation-slot-default",
			"menuitem#articulation-slot-rename", "menuitem#articulation-slot-remote-trigger",
			"menuitem#articulation-slot-reset-color", "menuitem#articulation-slot-up-menu",
			"menuitem#articulation-slot-down-menu", "menuitem#articulation-slot-cut", "menuitem#articulation-slot-copy",
			"menuitem#articulation-slot-paste", "menuitem#articulation-slot-remove-menu"})
	{
		INFO(item);
		CHECK(f.shown(item));
	}
	f.click("menuitem#articulation-slot-add-menu");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("slots").size() == 5; }));
}

TEST_CASE("a sound slot dialog changes the map it was opened for, and says why when that map is gone", "[ui]")
{
	// #3381: the setup selects a map that comes at once, so a dialog opened for one map must not change the map that
	// another client adds while it is open; a map that is gone by then is a reason in the dialog, not "nil".
	Fixture f;
	const uint64_t strings =
		f.app
			.call("articulationMap.add",
				{{"name", "Strings"},
					{"slots", {{{"name", "Arco"}, {"trigger", 36}}, {{"name", "Pizzicato"}, {"trigger", 37}}}}})
			.at("map")
			.at("id")
			.get<uint64_t>();
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto map = [&f](uint64_t id)
	{
		for (const Json& each : f.maps())
			if (each.at("id") == id)
				return each;
		return Json();
	};
	const auto slot = [&map](uint64_t id, size_t index)
	{
		const Json found = map(id);
		return found.is_null() ? Json() : found.at("slots").at(index);
	};
	const auto name = [&slot](uint64_t id, size_t index)
	{
		const Json found = slot(id, index);
		return found.is_null() ? std::string() : found.value("name", std::string());
	};
	const auto trigger = [&slot](uint64_t id, size_t index)
	{
		const Json found = slot(id, index);
		return found.is_null() || found.at("trigger").is_null() ? -1 : found.at("trigger").get<int>();
	};
	const auto shows = [&f](const std::string& wanted)
	{
		const Json field = f.elements("#articulation-map-settings input[kind=map][key=name]");
		return !field.empty() && field.at(0).at("attributes").value("value", std::string()) == wanted;
	};
	// A map another client adds, which the setup selects at once.
	const auto added = [&f, &shows](const std::string& wanted)
	{
		const uint64_t id =
			f.app.call("articulationMap.add", {{"name", wanted}, {"slots", {{{"name", "Horn"}, {"trigger", 40}}}}})
				.at("map")
				.at("id")
				.get<uint64_t>();
		REQUIRE(f.app.waitUntil([&shows, &wanted] { return shows(wanted); }));
		return id;
	};
	// Selects a map in the list, so that the setup shows it again.
	const auto select = [&f, &shows](const std::string& wanted)
	{
		REQUIRE(f.app.waitUntil([&f] { return !f.elements("#articulation-maps listitem").empty(); }));
		for (const Json& item : f.elements("#articulation-maps listitem"))
		{
			const std::string value = item.at("attributes").value("value", std::string());
			const Json listed = f.elements("#articulation-maps listitem[value=\"" + value + "\"] .map-name");
			if (listed.empty() || listed.at(0).value("text", std::string()) != wanted)
				continue;
			f.click("#articulation-maps listitem[value=\"" + value + "\"]");
			REQUIRE(f.app.waitUntil([&shows, &wanted] { return shows(wanted); }));
			return;
		}
		FAIL("no map " << wanted << " in the list");
	};

	// Rename opened for Strings; Brass comes meanwhile, which the setup selects: Strings is renamed.
	f.click("input[name=articulation-pick-slot][index=\"1\"]");
	f.action("menuitem#articulation-slot-rename");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-slot-name-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const uint64_t brass = added("Brass");
	f.type("#articulation-slot-name", "Arco Long");
	f.click("#articulation-slot-name-ok");
	REQUIRE(f.app.waitUntil([&name, strings] { return name(strings, 0) == "Arco Long"; }));
	CHECK(name(brass, 0) == "Horn");
	REQUIRE(f.app.waitUntil([&f] { return !f.shown("#articulation-slot-name-dialog"); }));

	// Transpose All opened for Strings: its triggers move, Brass keeps its own.
	select("Strings");
	f.click("input[name=articulation-pick-slot][index=\"1\"]");
	f.action("menuitem#articulation-triggers-transpose", "menuitem#articulation-slot-remote-trigger");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-transpose-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const uint64_t brass2 = added("Brass 2");
	f.type("#articulation-transpose-by", "12");
	f.click("#articulation-transpose-ok");
	REQUIRE(f.app.waitUntil([&trigger, strings] { return trigger(strings, 0) == 48; }));
	CHECK(trigger(strings, 1) == 49);
	CHECK(trigger(brass2, 0) == 40);

	// Reassign All opened for Strings: its slots get the keys from 60, Brass keeps its own.
	select("Strings");
	f.action("menuitem#articulation-triggers-reassign", "menuitem#articulation-slot-remote-trigger");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-reassign-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const uint64_t brass3 = added("Brass 3");
	f.type("#articulation-reassign-start", "60");
	f.click("#articulation-reassign-ok");
	REQUIRE(f.app.waitUntil([&trigger, strings] { return trigger(strings, 0) == 60; }));
	CHECK(trigger(strings, 1) == 61);
	CHECK(trigger(brass3, 0) == 40);

	// The map gone while its dialog is open: the dialog says why, and stays open.
	select("Strings");
	f.click("input[name=articulation-pick-slot][index=\"1\"]");
	f.action("menuitem#articulation-slot-rename");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-slot-name-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.call("articulationMap.remove", {{"map", strings}});
	REQUIRE(f.app.waitUntil([&map, strings] { return map(strings).is_null(); }));
	f.type("#articulation-slot-name", "Arco Again");
	f.click("#articulation-slot-name-ok");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json message = f.elements("#articulation-slot-name-message");
			return !message.empty() && !message.at(0).value("text", std::string()).empty();
		}));
	CHECK(f.elements("#articulation-slot-name-message").at(0).value("text", std::string()) != "nil");
	CHECK(f.shown("#articulation-slot-name-dialog"));
	f.click("#articulation-slot-name-cancel");
	REQUIRE(f.app.waitUntil([&f] { return !f.shown("#articulation-slot-name-dialog"); }));
}

namespace
{
	constexpr int64_t g_sixteenth = time::g_ticksPerQuarter / 4;
	constexpr int64_t g_bar = 16 * g_sixteenth;

	// Elements of the Articulations lane.
	std::string inLane(const std::string& selector)
	{
		return ".controller-lane[lane-kind=articulations]" + selector;
	}

	ui::Target of(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	// An instrument track with the map Strings: Arco and Pizzicato directions of the group Technique, Staccato an
	// attribute of the group Length; the slots Arco (the default, blue), Pizzicato (red) and Staccato. Its one-bar part
	// has notes two sixteenths long at the first, fifth and ninth sixteenth and is open in the editor window, the key
	// editor with an Articulations lane, or the list editor.
	struct Editor
	{
		explicit Editor(const std::string& content = "key")
		{
			app.setDpRatio(1.0F);
			track = app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
			const Json map = app.call("articulationMap.add",
				{{"name", "Strings"}, {"groups", {"Technique", "Length"}},
					{"articulations",
						{{{"name", "Arco"}, {"type", "direction"}, {"group", 0}},
							{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}},
							{{"name", "Staccato"}, {"type", "attribute"}, {"group", 1}}}},
					{"slots",
						{{{"name", "Arco"}, {"color", "#2040a0"}},
							{{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}, {"color", "#c04020"}},
							{{"name", "Staccato"}, {"articulations", {"Staccato"}}}}}});
			app.call("track.set", {{"track", track}, {"articulationMap", map.at("map").at("id")}});
			part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
					   .at("part")
					   .at("id")
					   .get<uint64_t>();
			Json items = Json::array();
			for (const int at : {0, 4, 8})
				items.push_back(
					{{"position", at * g_sixteenth}, {"length", 2 * g_sixteenth}, {"pitch", 60}, {"velocity", 0.5}});
			const Json added = app.call("note.add", {{"part", part}, {"notes", items}});
			for (const Json& note : added.at("notes"))
				notes.push_back(note.at("id").get<uint64_t>());
			for (const char* editor : {"window", "lower"}) // the note display then spans just the parts
				app.call("editor.set", {{"editor", editor}, {"showPartBorders", false}});
			app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}, {"content", content}});
			REQUIRE(app.waitUntil([this] { return app.appUi().editorWindow() != nullptr; }));
			window = app.appUi().editorWindowId();
			if (content == "key")
			{
				app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "articulations"}}}}});
				REQUIRE(app.waitUntil([this] { return elements(inLane(" .articulation-row")).size() == 4; }));
			}
		}

		Json elements(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); }

		Json box(const std::string& selector) { return elements(selector).at(0).at("box"); }

		bool shown(const std::string& selector)
		{
			const Json found = elements(selector);
			return !found.empty() && found.at(0).at("visible").get<bool>();
		}

		// Whether the first element's border box lies inside the editor's window.
		bool inside(const std::string& selector)
		{
			const Json shown = box(selector);
			const Json windows = app.ui().windows();
			for (const Json& each : windows.at("windows"))
				if (each.at("id") == window)
					return shown.at("x").get<double>() >= 0.0 && shown.at("y").get<double>() >= 0.0 &&
						shown.at("x").get<double>() + shown.at("width").get<double>() <=
						each.at("width").get<double>() &&
						shown.at("y").get<double>() + shown.at("height").get<double>() <=
						each.at("height").get<double>();
			return false;
		}

		std::string value(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.empty() ? std::string() : found.at(0).at("attributes").value("value", std::string());
		}

		// A point of a row of the lane, the sound slots lane 0 and the articulations from 1, at sixteenths from the
		// part's start.
		ui::Target at(size_t row, double sixteenths)
		{
			const Json area = box(inLane(" .controller-lane-area"));
			const Json shown = elements(inLane(" .articulation-row")).at(row).at("box");
			const double x = area.at("x").get<double>() + (sixteenths / 16.0 * area.at("width").get<double>());
			const double y = shown.at("y").get<double>() + (shown.at("height").get<double>() / 2.0);
			return {"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
		}

		void click(const ui::Target& target, int count = 1)
		{
			app.ui().click(window, target, ui::MouseButton::Left, count, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void tool(const std::string& name) { click(of(".key-tool[key-tool=" + name + "]")); }

		// Types into a text display and presses Enter.
		void type(const std::string& selector, const std::string& text)
		{
			click(of(selector), 2);
			app.ui().key(window, "Mod+A");
			if (text.empty())
				app.ui().key(window, "Backspace");
			else
				app.ui().text(window, text);
			app.ui().key(window, "Enter");
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json midiPart() { return app.call("project.get").at("midiParts").at(0); }

		Json note(uint64_t id)
		{
			const Json part = midiPart();
			for (const Json& each : part.at("notes"))
				if (each.at("id") == id)
					return each;
			return nullptr;
		}

		Json articulations(uint64_t id) { return note(id).value("articulations", Json::array()); }

		// The slot the sound slots lane shows for a note.
		std::string slot(uint64_t id)
		{
			const Json found = elements(inLane(" .sound-slot[note=\"" + std::to_string(id) + "\"]"));
			return found.empty() ? std::string() : found.at(0).at("attributes").value("title", std::string());
		}

		test::UiApp app{{1200, 800}};
		ui::WindowId window{};
		uint64_t track = 0;
		uint64_t part = 0;
		std::vector<uint64_t> notes;
	};
}

TEST_CASE(
	"the Articulations lane shows the sound slots, directions and attributes, which its tools enter and remove", "[ui]")
{
	// Reference manual pp. 1287-1289.
	Editor f;
	// The articulations' names beside their rows.
	const Json names = f.elements(inLane(" .articulation-name"));
	REQUIRE(names.size() == 3);
	CHECK(names.at(1).value("text", std::string()) == "Pizzicato");
	// Each note plays the default slot.
	REQUIRE(f.app.waitUntil([&f] { return f.slot(f.notes[2]) == "Arco"; }));
	CHECK(f.slot(f.notes[0]) == "Arco");

	// The draw tool adds a direction in the Pizzicato row where it clicks, on the quantize grid: it lasts to the
	// part's end, and the notes from there play its slot, in the slot's color.
	f.tool("draw");
	f.click(f.at(2, 4.2));
	REQUIRE(f.app.waitUntil([&f] { return f.midiPart().at("controllers").size() == 1; }));
	const Json direction = f.midiPart().at("controllers").at(0);
	CHECK(direction.at("type") == "articulation");
	CHECK(direction.at("articulation") == "Pizzicato");
	CHECK(direction.at("position") == 4 * g_sixteenth);
	REQUIRE(f.app.waitUntil([&f] { return f.slot(f.notes[1]) == "Pizzicato"; }));
	CHECK(f.slot(f.notes[0]) == "Arco");
	CHECK(f.slot(f.notes[2]) == "Pizzicato");
	const Json area = f.box(inLane(" .controller-lane-area"));
	const Json bar = f.box(inLane(" .articulation-item.direction"));
	CHECK(std::abs(bar.at("width").get<double>() - (area.at("width").get<double>() * 12.0 / 16.0)) <= 2.0);
	const ui::Image shown =
		f.app.ui().screenshot(f.window, of(inLane(" .sound-slot[note=\"" + std::to_string(f.notes[1]) + "\"]")));
	REQUIRE(shown.width > 4);
	const std::array<uint8_t, 4> pixel = shown.pixel(shown.width - 3, shown.height / 2);
	CHECK((pixel[0] == 0xc0 && pixel[1] == 0x40 && pixel[2] == 0x20));

	// An attribute goes on the note under the click; a click on a direction with the draw tool removes it.
	f.click(f.at(3, 9.0));
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[2]) == Json{"Staccato"}; }));
	CHECK(f.articulations(f.notes[1]).empty());
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.attribute")).size() == 1; }));
	f.click(f.at(2, 12.0));
	REQUIRE(f.app.waitUntil([&f] { return f.midiPart().at("controllers").empty(); }));
	REQUIRE(f.app.waitUntil([&f] { return f.slot(f.notes[1]) == "Arco"; }));
	CHECK(f.slot(f.notes[2]) == "Staccato");

	// The erase tool removes the attribute.
	f.tool("erase");
	f.click(f.at(3, 9.0));
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[2]).empty(); }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item")).empty(); }));
}

TEST_CASE("a reset shows on the Articulations lane with a width of its own, and the drum editor has the lane", "[ui]")
{
	// Reference manual pp. 1288, 1290.
	Editor f;
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}},
					{{"position", 8 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Pizzicato"},
						{"reset", true}}}}});
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.reset")).size() == 1; }));
	const Json area = f.box(inLane(" .controller-lane-area"));
	const Json directions = f.elements(inLane(" .articulation-item.direction"));
	REQUIRE(directions.size() == 2);
	// The direction lasts until the reset, which doesn't fill the rest of the part.
	CHECK(
		std::abs(directions.at(0).at("box").at("width").get<double>() - (area.at("width").get<double>() / 2.0)) <= 2.0);
	CHECK(directions.at(1).at("box").at("width").get<double>() < area.at("width").get<double>() / 16.0);
	CHECK(f.slot(f.notes[1]) == "Pizzicato");
	CHECK(f.slot(f.notes[2]) == "Arco");

	f.app.call("editor.set", {{"editor", "window"}, {"content", "drum"}});
	REQUIRE(f.app.waitUntil(
		[&f] { return f.elements(".drum-editor .controller-lane[lane-kind=articulations]").size() == 1; }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.reset")).size() == 1; }));
}

TEST_CASE("the key editor's info line shows and sets the selected notes' attributes", "[ui]")
{
	// Reference manual p. 1290.
	Editor f;
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", f.notes[0]}, {"articulations", {"Staccato"}}}}}});
	const auto select = [&f](size_t first, size_t second)
	{
		f.app.call("editor.set",
			{{"editor", "window"},
				{"selection",
					{{{"part", f.part}, {"note", f.notes.at(first)}},
						{{"part", f.part}, {"note", f.notes.at(second)}}}}});
	};
	const std::string field = ".key-editor-info textdisplay[field=articulations]";
	select(0, 1);
	REQUIRE(f.app.waitUntil([&] { return f.value(field) == "Staccato"; }));
	// Typed, the attributes go to every selected note; emptied, they go.
	select(1, 2);
	REQUIRE(f.app.waitUntil([&] { return f.value(field).empty(); }));
	f.type(field, "Staccato");
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[2]) == Json{"Staccato"}; }));
	CHECK(f.articulations(f.notes[1]) == Json{"Staccato"});
	REQUIRE(f.app.waitUntil([&] { return f.value(field) == "Staccato"; }));
	f.type(field, "");
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[2]).empty(); }));
	CHECK(f.articulations(f.notes[0]) == Json{"Staccato"});
	CHECK(f.articulations(f.notes[1]).empty());
}

TEST_CASE("the list editor lists directions as Articulation events and edits the notes' attributes", "[ui]")
{
	// Reference manual p. 1291.
	Editor f("list");
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 4 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	const auto direction = added.at("controllers").at(0).at("id").get<uint64_t>();
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", f.notes[2]}, {"articulations", {"Staccato"}}}}}});
	const std::string row = ".list-editor-rows .list-row[controller=\"" + std::to_string(direction) + "\"]";
	const auto noteRow = [](uint64_t id)
	{ return ".list-editor-rows .list-row[note=\"" + std::to_string(id) + "\"] textdisplay[field=attributes]"; };
	REQUIRE(f.app.waitUntil([&] { return f.value(row + " textdisplay[field=attributes]") == "Pizzicato"; }));
	CHECK(f.elements(row + " .list-type").at(0).value("text", std::string()) == "Articulation");
	// A direction has no channel.
	CHECK(f.value(row + " textdisplay[field=channel]").empty());
	CHECK(f.elements(row + " textdisplay[field=channel]").at(0).at("attributes").contains("disabled"));
	REQUIRE(f.app.waitUntil([&] { return f.value(noteRow(f.notes[2])) == "Staccato"; }));

	// The direction's name and a note's attributes typed in the Attributes column.
	f.type(row + " textdisplay[field=attributes]", "Arco");
	REQUIRE(f.app.waitUntil([&f] { return f.midiPart().at("controllers").at(0).at("articulation") == "Arco"; }));
	f.type(noteRow(f.notes[0]), "Staccato");
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[0]) == Json{"Staccato"}; }));
	f.type(noteRow(f.notes[2]), "");
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[2]).empty(); }));
}

TEST_CASE("the Articulations lane drops a cleared slot color and width, and its rows line up with their names", "[ui]")
{
	// #1498: the lane keeps its elements while their RML is the same, so a width code set on a kept element must go
	// again. A slot that loses its color loses its class .light or .dark, so its elements are new and have no color.
	Editor f;
	const std::string first = inLane(" .sound-slot[note=\"" + std::to_string(f.notes[0]) + "\"]");
	const auto has = [&f](const std::string& selector, const std::string& name)
	{
		const Json found = f.elements(selector);
		const Json names = found.empty() ? Json::array() : found.at(0).value("classes", Json::array());
		return std::find(names.begin(), names.end(), name) != names.end();
	};
	// The themes write slot names in a dark color on a light slot color and in a light one on a dark slot color.
	REQUIRE(f.app.waitUntil([&] { return has(first, "dark"); }));
	CHECK_FALSE(has(first, "light"));
	const auto arco = [&f](const std::string& color)
	{
		Json map = f.app.call("project.get").at("articulationMaps").at(0);
		map["slots"][0]["color"] = color;
		f.app.call("articulationMap.set", {{"map", map.at("id")}, {"slots", map.at("slots")}});
	};
	arco("#f0e0a0");
	REQUIRE(f.app.waitUntil([&] { return has(first, "light"); }));
	CHECK_FALSE(has(first, "dark"));
	// Cleared, the slot has the theme's look again, not the color it had.
	arco("");
	REQUIRE(f.app.waitUntil([&] { return !has(first, "light") && !has(first, "dark"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const ui::Image shown = f.app.ui().screenshot(f.window, of(first));
	REQUIRE(shown.width > 4);
	const std::array<uint8_t, 4> pixel = shown.pixel(shown.width - 3, shown.height / 2);
	CHECK_FALSE((pixel[0] == 0xf0 && pixel[1] == 0xe0 && pixel[2] == 0xa0));

	// A direction that another one of its group now starts with has no width of its own left. Both are after the last
	// note's start, so the notes' slots and the lane's RML stay the same and the Pizzicato element is kept.
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 10 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Pizzicato"}},
					{{"position", 12 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Arco"}}}}});
	const std::string pizzicato = inLane(" .articulation-row[articulation-row=\"1\"] .articulation-item");
	const double area = f.box(inLane(" .controller-lane-area")).at("width").get<double>();
	REQUIRE(
		f.app.waitUntil([&] { return std::abs(f.box(pizzicato).at("width").get<double>() - (area / 8.0)) <= 2.0; }));
	f.app.call("controller.set",
		{{"part", f.part},
			{"controllers", {{{"id", added.at("controllers").at(1).at("id")}, {"position", 10 * g_sixteenth}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.box(pizzicato).at("width").get<double>() < area / 16.0; }));

	// The line under the sound slots lane is inside its height: each articulation's name is beside its row.
	const Json names = f.elements(inLane(" .articulation-name"));
	const Json rows = f.elements(inLane(" .articulation-row"));
	REQUIRE(rows.size() == names.size() + 1);
	for (size_t i = 0; i < names.size(); ++i)
		CHECK(std::abs(names.at(i).at("box").at("y").get<double>() - rows.at(i + 1).at("box").at("y").get<double>()) <
			0.5);
}

TEST_CASE("the Articulations lane adds no second direction where one starts, and selects its directions", "[ui]")
{
	// #1498.
	Editor f;
	f.tool("draw");
	f.click(f.at(2, 4.2));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.direction")).size() == 1; }));
	// Left of the bar, the click snaps to where it starts: nothing is added there. A click in the Arco row is.
	f.click(f.at(2, 3.8));
	f.click(f.at(1, 8.0));
	const std::string arco = inLane(" .articulation-row[articulation-row=\"0\"] .articulation-item.direction");
	REQUIRE(f.app.waitUntil([&] { return f.elements(arco).size() == 1; }));
	CHECK(f.midiPart().at("controllers").size() == 2);

	// Select All Events on Lane selects the lane's directions.
	f.click(of(inLane(" .controller-lane-type")));
	const std::string item = "#controller-lane-menu menuitem[lane-action=selectAll]";
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.elements(item);
			return !found.empty() && found.at(0).at("visible") == true;
		}));
	f.click(of(item));
	REQUIRE(f.app.waitUntil(
		[&f] { return f.app.call("editor.get", {{"editor", "window"}}).at("controllerSelection").size() == 2; }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.selected")).size() == 2; }));
}

TEST_CASE("the Articulations lane shows and edits only the parts whose track has its map", "[ui]")
{
	// #1498: a second track without a map, its part over the first one's, with notes at the same places.
	Editor f;
	const uint64_t other = f.app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
	const uint64_t part = f.app.call("midiPart.add", {{"track", other}, {"position", 0}, {"length", g_bar}})
							  .at("part")
							  .at("id")
							  .get<uint64_t>();
	Json items = Json::array();
	for (const int at : {0, 4, 8})
		items.push_back(
			{{"position", at * g_sixteenth}, {"length", 2 * g_sixteenth}, {"pitch", 64}, {"velocity", 0.5}});
	f.app.call("note.add", {{"part", part}, {"notes", items}});
	f.app.call("controller.add",
		{{"part", part},
			{"controllers", {{{"position", 0}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	// The other part is the active one: the lane shows the first track's map, and only its part.
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part, part})}});
	f.app.call("editor.set", {{"editor", "window"}, {"activePart", part}, {"lanes", {{{"type", "articulations"}}}}});
	REQUIRE(f.app.waitUntil([&f] { return f.app.call("editor.get", {{"editor", "window"}}).at("parts").size() == 2; }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .sound-slot")).size() == 3; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements(inLane(" .articulation-item")).empty());
	const auto partOf = [](const Json& shown)
	{ return std::stoull(shown.at("attributes").at("part").get<std::string>()); };
	for (const Json& shown : f.elements(inLane(" .sound-slot")))
		CHECK(partOf(shown) == f.part);

	// The draw tool adds a direction and an attribute to the part of the map's track only.
	f.tool("draw");
	f.click(f.at(2, 4.0));
	REQUIRE(f.app.waitUntil([&f] { return f.midiPart().at("controllers").size() == 1; }));
	f.click(f.at(3, 9.0));
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[2]) == Json{"Staccato"}; }));
	const Json project = f.app.call("project.get");
	for (const Json& each : project.at("midiParts"))
		if (each.at("id") == part)
		{
			CHECK(each.at("controllers").size() == 1);
			for (const Json& note : each.at("notes"))
				CHECK(note.value("articulations", Json::array()).empty());
		}
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item")).size() == 2; }));
	for (const Json& shown : f.elements(inLane(" .articulation-item")))
		CHECK(partOf(shown) == f.part);
}

TEST_CASE("the in-place editor has the Articulations lane", "[ui]")
{
	// Reference manual p. 1288: the key, drum and in-place editors have it.
	test::UiApp app{{1200, 800}};
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const Json map = app.call("articulationMap.add",
		{{"name", "Strings"}, {"groups", {"Technique"}},
			{"articulations",
				{{{"name", "Arco"}, {"type", "direction"}, {"group", 0}},
					{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}}}},
			{"slots", {{{"name", "Arco"}}, {{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}}}}});
	app.call("track.set", {{"track", track}, {"articulationMap", map.at("map").at("id")}});
	const uint64_t part = app.call("midiPart.add", {{"track", track}, {"position", g_bar}, {"length", g_bar}})
							  .at("part")
							  .at("id")
							  .get<uint64_t>();
	const Json added = app.call("note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", 4 * g_sixteenth}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", 8 * g_sixteenth}, {"length", 4 * g_sixteenth}, {"pitch", 60}, {"velocity", 0.5}}}}});
	const uint64_t second = added.at("notes").at(1).at("id").get<uint64_t>();
	app.call("editor.inPlace", {{"tracks", {track}}, {"open", true}});
	app.call("editor.set", {{"editor", "inPlace:" + std::to_string(track)}, {"lanes", {{{"type", "articulations"}}}}});
	const std::string editor = ".in-place-editor[track=\"" + std::to_string(track) + "\"]";
	const std::string lane = editor + " .controller-lane[lane-kind=articulations]";
	const std::string slot = lane + " .sound-slot[note=\"" + std::to_string(second) + "\"]";
	const auto elements = [&app](const std::string& selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements"); };
	const auto visible = [&](const std::string& selector)
	{
		const Json found = elements(selector);
		return !found.empty() && found.at(0).at("visible") == true;
	};
	const auto click = [&app](const ui::Target& target)
	{
		app.ui().click(std::nullopt, target, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	REQUIRE(app.waitUntil([&] { return elements(lane + " .sound-slot").size() == 2; }));
	CHECK(elements(slot).at(0).at("attributes").at("title") == "Arco");

	// The draw tool adds a direction in its row, where the second note starts: the project window's Snap is the
	// in-place editor's (p. 1261).
	app.call("snap.set", {{"on", true}});
	const std::string triangle =
		".track-list listitem[value=\"" + std::to_string(track) + "\"] .in-place-toolbar-toggle";
	REQUIRE(app.waitUntil([&] { return visible(triangle); }));
	click(of(triangle));
	const std::string draw = editor + " .key-tool[key-tool=draw]";
	REQUIRE(app.waitUntil([&] { return visible(draw); }));
	click(of(draw));
	REQUIRE(app.waitUntil([&] { return visible(slot); }));
	const Json box = elements(slot).at(0).at("box");
	const Json row = elements(lane + " .articulation-row").at(2).at("box");
	click({"", 0,
		ui::Point{static_cast<int>(std::lround(box.at("x").get<double>() + 1.0)),
			static_cast<int>(std::lround(row.at("y").get<double>() + (row.at("height").get<double>() / 2.0)))}});
	REQUIRE(app.waitUntil([&] { return elements(slot).at(0).at("attributes").at("title") == "Pizzicato"; }));
	const Json direction = app.call("project.get").at("midiParts").at(0).at("controllers").at(0);
	CHECK(direction.at("articulation") == "Pizzicato");
	CHECK(direction.at("position") == 8 * g_sixteenth);
}

TEST_CASE("the articulation map setup opened right after a new project has no track", "[ui]")
{
	Fixture f;
	// project.new through MCP or Lua, then the setup before the UI's next step: the track list still has the old
	// project's track selected, so the setup opens for it, and the project.reset reaches the setup's Lua while it reads
	// the project (#1464).
	f.app.call("project.new");
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.elements("body[track]").empty());
	CHECK(f.elements("#articulation-map-assign.unavailable").size() == 1);
}

TEST_CASE("the articulation map setup filters its maps, combines articulations and has the sound slot actions", "[ui]")
{
	Fixture f;
	const Json strings =
		f.app
			.call("articulationMap.add",
				{{"name", "Strings"}, {"groups", {"Technique", "Legato"}},
					{"articulations",
						{{{"name", "Arco"}, {"type", "direction"}, {"group", 0}},
							{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}},
							{{"name", "Legato"}, {"type", "attribute"}, {"group", 1}}}},
					{"slots",
						{{{"name", "Arco"}, {"trigger", 36}},
							{{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}, {"trigger", 37}}}}})
			.at("map");
	f.app.call("articulationMap.add", {{"name", "Brass"}});
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", strings.at("id")}});
	f.click("#menu-bar button[menu=midi-menu]");
	f.click("menuitem[command=\"midi.articulationMapSetup\"]");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto slots = [&f] { return f.maps().at(0).at("slots"); };
	const auto names = [&slots]
	{
		std::vector<std::string> found;
		for (const Json& slot : slots())
			found.push_back(slot.at("name").get<std::string>());
		return found;
	};
	const auto triggers = [&slots]
	{
		std::vector<int> found;
		for (const Json& slot : slots())
			found.push_back(slot.at("trigger").is_null() ? -1 : slot.at("trigger").get<int>());
		return found;
	};
	using Names = std::vector<std::string>;

	// The maps list (p. 1267): the used map marked P, Show only Maps used in this Project and the search.
	REQUIRE(f.app.waitUntil([&f] { return f.listed() == Names{"Strings", "Brass"}; }));
	CHECK(f.elements("#articulation-maps .used-mark").size() == 1);
	f.click("#articulation-maps-used");
	REQUIRE(f.app.waitUntil([&f] { return f.listed() == Names{"Strings"}; }));
	f.click("#articulation-maps-used");
	f.write("#articulation-maps-search", "bra");
	REQUIRE(f.app.waitUntil([&f] { return f.listed() == Names{"Brass"}; }));
	f.click("#articulation-maps-search");
	f.app.ui().key(std::nullopt, "Mod+A");
	f.app.ui().key(std::nullopt, "Backspace");
	REQUIRE(f.app.waitUntil([&f] { return f.listed() == Names{"Strings", "Brass"}; }));
	// The search selected Brass, the only map it listed (#1667): Strings again.
	f.click("#articulation-maps listitem");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-maps listitem.selected .map-name").size() == 1; }));
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			return f.elements("#articulation-maps listitem.selected .map-name").at(0).value("text", std::string()) ==
				"Strings";
		}));

	// The articulation combinations (pp. 1275-1276): Legato checked makes an add-on slot of it; the search shows
	// the articulations with one of its terms. A group whose articulations have no category has no heading for
	// them, which would say nothing.
	CHECK(f.elements("#articulation-combinations .combination-category").empty());
	f.click("#articulation-combinations input[articulation=Legato]");
	f.action("menuitem#articulation-slot-add-on-menu");
	REQUIRE(f.app.waitUntil([&slots] { return slots().size() == 3; }));
	CHECK(slots().at(2).at("name") == "Legato");
	CHECK(slots().at(2).at("articulations") == Json{"Legato"});
	CHECK(slots().at(2).at("addOn") == true);
	f.write("#articulation-combination-search", "pizz OR leg");
	REQUIRE(f.app.waitUntil([&f] { return !f.shown(".combination[name=Arco]"); }));
	CHECK(f.shown(".combination[name=Pizzicato]"));
	CHECK(f.shown(".combination[name=Legato]"));

	// The new MIDI modifiers of the picked slot, which an add-on slot doesn't have (#1667).
	CHECK(f.elements("#articulation-modifiers .add-on-modifiers").size() == 1);
	CHECK(f.elements("#articulation-map input[kind=modifier]").empty());
	f.click("input[name=articulation-pick-slot][index=\"2\"]");
	f.write("#articulation-map input[kind=modifier][key=attack]", "15");
	REQUIRE(f.app.waitUntil([&slots] { return slots().at(1).at("attack") == 15; }));
	f.write("#articulation-map input[kind=modifier][key=maxVelocity]", "100");
	REQUIRE(f.app.waitUntil([&slots] { return slots().at(1).at("maxVelocity") == 100; }));

	// The sound slot actions (p. 1273): Move Up and Down, Copy, Paste and Cut.
	f.click("input[name=articulation-pick-slot][index=\"2\"]");
	f.action("menuitem#articulation-slot-up-menu");
	REQUIRE(f.app.waitUntil([&names] { return names() == Names{"Pizzicato", "Arco", "Legato"}; }));
	f.action("menuitem#articulation-slot-down-menu");
	REQUIRE(f.app.waitUntil([&names] { return names() == Names{"Arco", "Pizzicato", "Legato"}; }));
	f.action("menuitem#articulation-slot-copy");
	f.action("menuitem#articulation-slot-paste");
	REQUIRE(f.app.waitUntil([&names] { return names() == Names{"Arco", "Pizzicato", "Pizzicato", "Legato"}; }));
	f.action("menuitem#articulation-slot-cut");
	REQUIRE(f.app.waitUntil([&names] { return names() == Names{"Arco", "Pizzicato", "Legato"}; }));

	// The remote triggers: Transpose Up of the picked slot, Reassign All in its dialog, Transpose All in its dialog,
	// of all maps, and Remove All (#3381, p. 1274).
	f.click("input[name=articulation-pick-slot][index=\"1\"]");
	f.action("menuitem#articulation-trigger-up", "menuitem#articulation-slot-remote-trigger");
	REQUIRE(f.app.waitUntil([&triggers] { return triggers() == std::vector<int>{37, 37, -1}; }));
	f.action("menuitem#articulation-triggers-reassign", "menuitem#articulation-slot-remote-trigger");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-reassign-dialog"); }));
	f.type("#articulation-reassign-start", "60");
	f.click("#articulation-reassign-ok");
	REQUIRE(f.app.waitUntil([&triggers] { return triggers() == std::vector<int>{60, 61, 62}; }));
	f.action("menuitem#articulation-triggers-transpose", "menuitem#articulation-slot-remote-trigger");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-transpose-dialog"); }));
	f.click("#articulation-transpose-ok"); // by 12 semitones
	REQUIRE(f.app.waitUntil([&triggers] { return triggers() == std::vector<int>{72, 73, 74}; }));
	f.action("menuitem#articulation-triggers-remove", "menuitem#articulation-slot-remote-trigger");
	REQUIRE(f.app.waitUntil([&triggers] { return triggers() == std::vector<int>{-1, -1, -1}; }));
}

TEST_CASE("the combinations' checks belong to the map and the slot they were made in", "[ui]")
{
	// #3381, p. 1281: what the user checks stays checked while the map changes, for the map the list shows and its
	// picked slot alone: another map has its own slot's articulations checked, and Apply to Slot gives it those.
	Fixture f;
	const Json strings = f.app
							 .call("articulationMap.add",
								 {{"name", "Strings"}, {"groups", {"Technique"}},
									 {"articulations",
										 {{{"name", "Arco"}, {"type", "direction"}, {"group", 0}},
											 {{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}}}},
									 {"slots", {{{"name", "Arco"}, {"trigger", 36}}}}})
							 .at("map");
	f.app.call("articulationMap.add",
		{{"name", "Brass"}, {"groups", {"Technique", "Dynamics"}},
			{"articulations",
				{{{"name", "Open"}, {"type", "direction"}, {"group", 0}},
					{{"name", "Muted"}, {"type", "direction"}, {"group", 1}}}},
			{"slots", {{{"name", "Muted"}, {"articulations", {"Muted"}}, {"trigger", 40}}}}});
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", strings.at("id")}});
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	using Names = std::vector<std::string>;
	const auto checked = [&f](const std::string& name)
	{ return f.elements("#articulation-combinations input[articulation=" + name + "][checked]").size() == 1; };
	const auto mapName = [&f]
	{
		const Json found = f.elements("#articulation-map input[kind=map][key=name]");
		return found.empty() ? std::string() : found.at(0).at("attributes").value("value", std::string());
	};
	const auto showMap = [&f, &mapName](int index, const std::string& name)
	{
		f.click("#articulation-maps listitem[value=\"" + std::to_string(index) + "\"] .map-name");
		REQUIRE(f.app.waitUntil([&mapName, &name] { return mapName() == name; }));
	};
	const auto slotNames = [&f](size_t map, size_t slot)
	{
		Names found;
		for (const Json& name : f.maps().at(map).at("slots").at(slot).value("articulations", Json::array()))
			found.push_back(name.get<std::string>());
		return found;
	};

	// Pizzicato checked for the Strings map's slot: neither of them has articulations of its own yet.
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-combinations input[articulation=Pizzicato]"); }));
	f.click("#articulation-combinations input[articulation=Pizzicato]");
	REQUIRE(f.app.waitUntil([&checked] { return checked("Pizzicato"); }));

	// The Brass map has its own checked: the slot's articulations, not the Strings map's.
	showMap(2, "Brass");
	REQUIRE(f.app.waitUntil([&checked] { return checked("Muted") && !checked("Pizzicato"); }));
	CHECK_FALSE(checked("Open"));

	// Apply to Slot gives the Brass map's slot the articulations it shows there.
	f.click("#articulation-combinations input[articulation=Open]");
	REQUIRE(f.app.waitUntil([&checked] { return checked("Open"); }));
	f.click("#articulation-combination-apply");
	REQUIRE(f.app.waitUntil(
		[&f] { return f.maps().at(1).at("slots").at(0).at("articulations") == Json{"Open", "Muted"}; }));

	// The Strings map keeps the check it had for its own slot, which Apply to Slot gives it.
	CHECK(slotNames(0, 0).empty());
	showMap(1, "Strings");
	REQUIRE(f.app.waitUntil([&checked] { return checked("Pizzicato") && !checked("Open"); }));
	f.click("#articulation-combination-apply");
	REQUIRE(f.app.waitUntil([&slotNames] { return slotNames(0, 0) == Names{"Pizzicato"}; }));
}

TEST_CASE("a slot that comes to a place takes none of the checks the slot before it had there", "[ui]")
{
	// #3381: the checks belong to a slot's place in the map, and places change. A slot that moves, one that comes
	// between the slots, one that is copied and one that leaves drop the map's checks, so that the slot which comes
	// to a place shows its own articulations and not those the slot before it had checked there.
	Fixture f;
	f.app.call("articulationMap.add",
		{{"name", "Strings"}, {"groups", {"Technique"}},
			{"articulations",
				{{{"name", "Arco"}, {"type", "direction"}, {"group", 0}},
					{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}}}},
			{"slots",
				{{{"name", "Plain"}}, {{"name", "Arco"}, {"articulations", {"Arco"}}},
					{{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}}}}});
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	using Names = std::vector<std::string>;
	const auto checked = [&f](const std::string& name)
	{ return f.elements("#articulation-combinations input[articulation=" + name + "][checked]").size() == 1; };
	const auto slotNames = [&f]
	{
		Names found;
		const Json maps = f.maps(); // the temporary must outlive the loop over its slots
		for (const Json& slot : maps.at(0).at("slots"))
			found.push_back(slot.at("name").get<std::string>());
		return found;
	};
	const auto pickSlot = [&f](int index)
	{ f.click("input[name=articulation-pick-slot][index=\"" + std::to_string(index) + "\"]"); };

	// Pizzicato checked for the first slot, whose own articulations are none.
	REQUIRE(f.app.waitUntil([&checked] { return !checked("Arco") && !checked("Pizzicato"); }));
	f.click("#articulation-combinations input[articulation=Pizzicato]");
	REQUIRE(f.app.waitUntil([&checked] { return checked("Pizzicato"); }));
	CHECK(!checked("Arco"));

	// Remove Sound Slot: the slot after it becomes the first one and shows its own articulations.
	f.click("#articulation-slot-remove");
	REQUIRE(f.app.waitUntil([&slotNames] { return slotNames() == Names{"Arco", "Pizzicato"}; }));
	REQUIRE(f.app.waitUntil([&checked] { return checked("Arco") && !checked("Pizzicato"); }));

	// Move Down: the slot that comes to the second place shows its own articulations, not those checked there.
	f.click("#articulation-combinations input[articulation=Pizzicato]");
	REQUIRE(f.app.waitUntil([&checked] { return checked("Arco") && checked("Pizzicato"); }));
	f.click("#articulation-slot-down");
	REQUIRE(f.app.waitUntil([&slotNames] { return slotNames() == Names{"Pizzicato", "Arco"}; }));
	REQUIRE(f.app.waitUntil([&checked] { return checked("Arco") && !checked("Pizzicato"); }));

	// Duplicate: the copy after the picked slot has the picked slot's own articulations, not those checked for it.
	f.click("#articulation-combinations input[articulation=Pizzicato]");
	REQUIRE(f.app.waitUntil([&checked] { return checked("Arco") && checked("Pizzicato"); }));
	f.action("menuitem#articulation-slot-duplicate-menu");
	REQUIRE(f.app.waitUntil([&slotNames] { return slotNames() == Names{"Pizzicato", "Arco", "Arco"}; }));
	REQUIRE(f.app.waitUntil([&checked] { return checked("Arco") && !checked("Pizzicato"); }));

	// Paste: the copy that comes between the slots shows its own articulations, not those checked for the place it
	// takes.
	pickSlot(2);
	REQUIRE(f.app.waitUntil([&checked] { return checked("Arco") && !checked("Pizzicato"); }));
	f.click("#articulation-combinations input[articulation=Pizzicato]");
	REQUIRE(f.app.waitUntil([&checked] { return checked("Arco") && checked("Pizzicato"); }));
	pickSlot(1);
	f.action("menuitem#articulation-slot-copy");
	f.action("menuitem#articulation-slot-paste");
	REQUIRE(f.app.waitUntil([&slotNames] { return slotNames() == Names{"Pizzicato", "Pizzicato", "Arco", "Arco"}; }));
	pickSlot(2);
	REQUIRE(f.app.waitUntil([&checked] { return checked("Pizzicato") && !checked("Arco"); }));
}

TEST_CASE("the setup gives the picked sound slot the color picked in its pane", "[ui]")
{
	// #3381, p. 1269: Color opens the pane that picks the picked sound slot's color, which the MIDI editors color the
	// events that play the slot in. OK gives the slot the color picked, in one undo step; Cancel keeps the slot's own,
	// and the slot actions' Reset Color takes it away again.
	Fixture f;
	const Json strings =
		f.app.call("articulationMap.add", {{"name", "Strings"}, {"slots", {{{"name", "Arco"}, {"color", "#2040e0"}}}}})
			.at("map");
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", strings.at("id")}});
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto color = [&f] { return f.maps().at(0).at("slots").at(0).value("color", std::string()); };
	const auto picked = [&f]
	{ return f.elements("#articulation-slot-color-picker").at(0).at("attributes").value("value", std::string()); };
	REQUIRE(f.app.waitUntil([&color] { return color() == "#2040e0"; }));

	// The pane opens on the slot's own color, and Cancel keeps it.
	f.click("#articulation-slot-color");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-slot-color-dialog"); }));
	CHECK(picked() == "#2040e0");
	f.click("#articulation-slot-color-cancel");
	REQUIRE(f.app.waitUntil([&f] { return !f.shown("#articulation-slot-color-dialog"); }));
	CHECK(color() == "#2040e0");

	// A color picked in the field and OK give the slot that color.
	f.click("#articulation-slot-color");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-slot-color-dialog"); }));
	f.click("#articulation-slot-color-picker .color-field");
	REQUIRE(f.app.waitUntil([&picked] { return picked() != "#2040e0"; }));
	const std::string chosen = picked();
	REQUIRE(chosen.rfind('#', 0) == 0);
	f.click("#articulation-slot-color-ok");
	REQUIRE(f.app.waitUntil([&color, &chosen] { return color() == chosen; }));
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Change articulation map");

	// Reset Color of the slot actions takes the slot's own color away, whose pane then opens at none of its own.
	f.action("menuitem#articulation-slot-reset-color");
	REQUIRE(f.app.waitUntil([&color] { return color().empty(); }));
	f.click("#articulation-slot-color");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-slot-color-dialog"); }));
	f.click("#articulation-slot-color-cancel");
	REQUIRE(f.app.waitUntil([&f] { return !f.shown("#articulation-slot-color-dialog"); }));
	CHECK(color().empty());
}

TEST_CASE("each sound slot's row shows its color, and a click on it picks the slot whose pane opens", "[ui]")
{
	// #3381, p. 1269: the sound slots list has a color column that shows each slot's color and opens the pane that
	// changes it. A click on a swatch picks that slot, so that the pane it opens and the slot actions are that
	// slot's; after Reset Color the slot has no color and its row shows none.
	Fixture f;
	const Json strings =
		f.app
			.call("articulationMap.add",
				{{"name", "Strings"},
					{"slots",
						{{{"name", "Arco"}, {"color", "#2040e0"}}, {{"name", "Pizzicato"}, {"color", "#e02040"}}}}})
			.at("map");
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", strings.at("id")}});
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto colors = [&f]
	{
		std::vector<std::string> found;
		const Json maps = f.maps(); // the temporary must outlive the loop over its slots
		for (const Json& slot : maps.at(0).at("slots"))
			found.push_back(slot.value("color", std::string()));
		return found;
	};
	// The colors each row's swatch shows, by slot: a slot without a color of its own has no swatch.
	const auto swatches = [&f]
	{
		std::vector<std::string> found;
		for (const Json& swatch : f.elements("#articulation-slots .color-swatch"))
			found.push_back(swatch.at("attributes").value("color", std::string()));
		return found;
	};
	const auto picked = [&f]
	{ return f.elements("#articulation-slot-color-picker").at(0).at("attributes").value("value", std::string()); };
	REQUIRE(f.app.waitUntil([&colors] { return colors() == std::vector<std::string>{"#2040e0", "#e02040"}; }));
	REQUIRE(f.app.waitUntil([&swatches] { return swatches() == std::vector<std::string>{"#2040e0", "#e02040"}; }));

	// A click on the second slot's swatch opens the pane on that slot's color, and OK gives that slot the color
	// picked: the first slot keeps its own.
	f.click("#slot-2-color-swatch");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-slot-color-dialog"); }));
	CHECK(picked() == "#e02040");
	f.click("#articulation-slot-color-picker .color-field");
	REQUIRE(f.app.waitUntil([&picked] { return picked() != "#e02040"; }));
	const std::string chosen = picked();
	REQUIRE(chosen.rfind('#', 0) == 0);
	f.click("#articulation-slot-color-ok");
	REQUIRE(f.app.waitUntil([&colors, &chosen] { return colors() == std::vector<std::string>{"#2040e0", chosen}; }));
	REQUIRE(
		f.app.waitUntil([&swatches, &chosen] { return swatches() == std::vector<std::string>{"#2040e0", chosen}; }));

	// Reset Color takes the picked slot's color away, and its row shows none then.
	f.action("menuitem#articulation-slot-reset-color");
	REQUIRE(f.app.waitUntil([&colors] { return colors() == std::vector<std::string>{"#2040e0", ""}; }));
	REQUIRE(f.app.waitUntil([&swatches] { return swatches() == std::vector<std::string>{"#2040e0"}; }));

	// OK in the pane without a color picked only closes it: the slot keeps the none it has, with no undo step.
	const size_t steps = f.app.call("history.get").at("steps").size();
	f.click("#articulation-slot-color");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-slot-color-dialog"); }));
	CHECK(picked() == "#808080"); // the gray a new color starts from
	f.click("#articulation-slot-color-ok");
	REQUIRE(f.app.waitUntil([&f] { return !f.shown("#articulation-slot-color-dialog"); }));
	CHECK(colors() == std::vector<std::string>{"#2040e0", ""});
	CHECK(f.app.call("history.get").at("steps").size() == steps);
}

TEST_CASE("a key switch or program change from the MIDI keyboard becomes the picked slot's remote trigger", "[ui]")
{
	// #3381, reference manual pp. 1269, 1271: a click into the Trigger column of a sound slot has the next key switch
	// that the MIDI inputs send become its trigger, a program change for a map that triggers by those.
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Keys");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	Fixture f(std::move(backends));
	f.app.call("articulationMap.add",
		{{"name", "Strings"}, {"slots", {{{"name", "Arco"}, {"trigger", 36}}, {{"name", "Pizzicato"}}}}});
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto triggers = [&f]
	{
		std::vector<int> found;
		const Json maps = f.maps(); // the temporary must outlive the loop over its slots
		for (const Json& slot : maps.at(0).at("slots"))
			found.push_back(slot.at("trigger").is_null() ? -1 : slot.at("trigger").get<int>());
		return found;
	};
	// Sends a message to the input and has its run of midi.activity carry it, the engine's own or the test's.
	const std::unique_ptr<midi::Output> keys = dummy.openOutput("Keys");
	const auto send = [&](const std::vector<uint8_t>& bytes)
	{
		audio::MidiMessage message;
		message.size = static_cast<uint8_t>(bytes.size());
		std::copy(bytes.begin(), bytes.end(), message.bytes.begin());
		keys->send(message, hostTime() - 1000000000);
		return f.app.waitUntil(
			[&]
			{
				if (f.app.call("audio.get").at("running").get<bool>())
					return true; // the engine runs midi.activity itself
				f.app.call("audio.render", {{"frames", 128}});
				return !f.app.call("midi.activity").at("received").empty();
			});
	};

	// The picked slot's trigger field listens, and the key that comes sets its trigger.
	f.click("input[name=articulation-pick-slot][index=\"2\"]");
	const std::string listening = "#articulation-slots input[kind=slot][index=\"2\"][key=trigger]";
	f.click(listening);
	// A change that comes while the field listens keeps listening, and keeps the field and its focus: the setup writes
	// its rows again only once the field has left them (#3381).
	f.app.call("articulationMap.set", {{"map", f.maps().at(0).at("id")}, {"name", "Strings 2"}});
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("name") == "Strings 2"; }));
	REQUIRE(f.app.waitUntil([&f, &listening] { return f.focused(listening); }));
	REQUIRE(send({0x90, 60, 100}));
	REQUIRE(f.app.waitUntil([&triggers] { return triggers() == std::vector<int>{36, 60}; }));
	CHECK(f.focused(listening));
	// Leaving the field writes the rows that waited, and the change that came while it listened isn't lost: the map
	// the setup shows carries the name it was given (#3381).
	f.click("#articulation-maps-search");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json found = f.elements("#articulation-map input[kind=map][key=name]");
			return !found.empty() && found.at(0).at("attributes").value("value", std::string()) == "Strings 2";
		}));
	// A note-off is no key switch: the field that listens next around the first sets nothing.
	f.click("#articulation-slots input[kind=slot][index=\"1\"][key=trigger]");
	REQUIRE(send({0x80, 60, 0}));
	for (int i = 0; i < 3; ++i)
		f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(triggers() == std::vector<int>{36, 60});

	// A map that triggers by program changes takes theirs, and a key sets nothing then.
	f.click("input[name=articulation-pick-slot][index=\"2\"]");
	f.app.call("articulationMap.set", {{"map", f.maps().at(0).at("id")}, {"remoteTrigger", "programChange"}});
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("remoteTrigger") == "programChange"; }));
	f.click("#articulation-slots input[kind=slot][index=\"1\"][key=trigger]");
	REQUIRE(send({0xC0, 5}));
	REQUIRE(f.app.waitUntil([&triggers] { return triggers() == std::vector<int>{5, 60}; }));
	f.click("#articulation-slots input[kind=slot][index=\"2\"][key=trigger]");
	REQUIRE(send({0x90, 62, 100}));
	for (int i = 0; i < 3; ++i)
		f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(triggers() == std::vector<int>{5, 60});
}

TEST_CASE("the articulation map setup changes the remote trigger mode and latch of several maps at once", "[ui]")
{
	// #3381, reference manual p. 1268: selecting several maps in the setup's list and changing the Remote Trigger
	// Mode or the Latch Mode changes all of them, in one undo step.
	Fixture f;
	f.app.call("articulationMap.add", {{"name", "Strings"}, {"slots", {{{"name", "Arco"}, {"trigger", 36}}}}});
	f.app.call("articulationMap.add", {{"name", "Brass"}, {"slots", {{{"name", "Open"}, {"trigger", 40}}}}});
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto mode = [&f](size_t index) { return f.maps().at(index).at("remoteTrigger").get<std::string>(); };
	const auto latch = [&f](size_t index) { return f.maps().at(index).at("latch").get<bool>(); };
	REQUIRE(f.listed() == std::vector<std::string>{"Strings", "Brass"});
	REQUIRE(f.elements("#articulation-maps listitem.selected").size() == 1);

	// Ctrl-click adds the second map to the selection, and the map it shows is the one clicked.
	f.ctrlClick("#articulation-maps listitem[value=\"2\"] .map-name");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-maps listitem.selected").size() == 2; }));
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json selected = f.elements("#articulation-maps listitem.selected .map-name");
			return selected.size() == 2 && selected.at(1).value("text", std::string()) == "Brass";
		}));

	// The Remote Trigger Mode of the Sound Slots section changes both, in one undo step.
	const std::string triggerMode = "#articulation-map-settings select[key=remoteTrigger]";
	f.click(triggerMode);
	f.app.ui().key(std::nullopt, "Down");
	f.click(triggerMode);
	REQUIRE(f.app.waitUntil([&mode] { return mode(0) == "programChange" && mode(1) == "programChange"; }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&mode] { return mode(0) == "keySwitch" && mode(1) == "keySwitch"; }));

	// So does the Latch Mode, a click beside the drop-down first closing the one that was open.
	const std::string latchMode = "#articulation-map-settings select[key=latch]";
	f.click("#articulation-maps-search");
	f.click(latchMode);
	f.app.ui().key(std::nullopt, "Down");
	f.click(latchMode);
	REQUIRE(f.app.waitUntil([&latch] { return !latch(0) && !latch(1); }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&latch] { return latch(0) && latch(1); }));
	CHECK(mode(0) == "keySwitch");
	CHECK(mode(1) == "keySwitch");

	// A plain click selects one map only, which the setting then changes alone.
	f.click("#articulation-maps listitem[value=\"2\"] .map-name");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-maps listitem.selected").size() == 1; }));
	f.click(triggerMode);
	f.app.ui().key(std::nullopt, "Down");
	f.click(triggerMode);
	REQUIRE(f.app.waitUntil([&mode] { return mode(1) == "programChange"; }));
	CHECK(mode(0) == "keySwitch");
}

TEST_CASE("an articulation's symbol and category show in the setup, and the combinations show the symbols", "[ui]")
{
	// #3381, pp. 1269, 1275-1276: Articulations can be displayed as text or as symbols, and are sorted into
	// categories, which the combinations list shows them by; the setup's list has a field for each.
	Fixture f;
	const Json map =
		f.app
			.call("articulationMap.add",
				{{"name", "Strings"}, {"groups", {"Technique", "Length"}},
					{"articulations",
						{{{"name", "Arco"}, {"type", "direction"}, {"group", 0}},
							{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}, {"symbol", "."},
								{"category", "B"}},
							{{"name", "Staccato"}, {"type", "attribute"}, {"group", 1}, {"category", "A"}}}}})
			.at("map");
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", map.at("id")}});
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));

	// The list's fields show what each articulation has, the symbol of the one that has one.
	const auto fieldOf = [&f](int index, const char* key)
	{
		const Json found = f.elements(
			"#articulation-list input[kind=articulation][index=\"" + std::to_string(index) + "\"][key=" + key + "]");
		return found.empty() ? std::string() : found.at(0).at("attributes").value("value", std::string());
	};
	REQUIRE(f.app.waitUntil([&fieldOf] { return fieldOf(2, "symbol") == "." && fieldOf(3, "category") == "A"; }));
	CHECK(fieldOf(1, "symbol").empty());
	CHECK(fieldOf(2, "category") == "B");

	// Typed, they go to the map, as one of its undo steps.
	f.write("#articulation-list input[kind=articulation][index=\"1\"][key=symbol]", "+");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json articulations = f.maps().at(0).at("articulations");
			return articulations.at(0).value("symbol", std::string()) == "+";
		}));
	f.write("#articulation-list input[kind=articulation][index=\"1\"][key=category]", "A");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			const Json articulations = f.maps().at(0).at("articulations");
			return articulations.at(0).value("category", std::string()) == "A";
		}));

	// The combinations show each articulation as its symbol, where it has one, and the categories sort them: the
	// group Technique's Arco then Pizzicato, and the group Length's Staccato, whose name stands for it. Pizzicato keeps
	// its name as the tooltip.
	const auto combinations = [&f]
	{
		std::vector<std::string> shown;
		for (const Json& each : f.elements("#articulation-combinations .combination"))
			shown.push_back(each.value("text", std::string()));
		return shown;
	};
	REQUIRE(f.app.waitUntil([&combinations] { return combinations().size() == 3; }));
	CHECK(combinations() == std::vector<std::string>{"+", ".", "Staccato"});
	const Json pizzicato = f.elements("#articulation-combinations .combination[name=Pizzicato]");
	REQUIRE(pizzicato.size() == 1);
	CHECK(pizzicato.at(0).at("attributes").value("title", std::string()) == "Pizzicato");
}

TEST_CASE("the Articulations lane and the editors' menus draw what an articulation shows in place of its name", "[ui]")
{
	// #3381, pp. 1269, 1276-1277: what an articulation shows in place of its name, a text of its own or one of the
	// symbols the artwork draws, which its display says, the editors' lanes and menus draw beside the name, which
	// stays the tooltip: one place draws it, ui::shownArticulation.
	Editor f;
	const uint64_t map = f.app.call("project.get").at("articulationMaps").at(0).at("id").get<uint64_t>();
	f.app.call("articulationMap.set",
		{{"map", map},
			{"articulations",
				{{{"name", "Arco"}, {"type", "direction"}, {"group", 0}},
					{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}, {"symbol", "."}},
					{{"name", "Staccato"}, {"type", "attribute"}, {"group", 1}, {"display", "symbol"},
						{"symbol", "staccato"}}}}});
	// The lane's labels: the name where the articulation shows nothing else, the text it shows, or the symbol's
	// artwork, with its name as the tooltip.
	const auto labels = [&f]
	{
		std::vector<std::string> texts;
		std::vector<std::string> titles;
		for (const Json& each : f.elements(inLane(" .articulation-name")))
		{
			texts.push_back(each.value("text", std::string()));
			titles.push_back(each.at("attributes").value("title", std::string()));
		}
		return std::make_pair(texts, titles);
	};
	REQUIRE(f.app.waitUntil(
		[&labels]
		{
			const auto& [texts, titles] = labels();
			return texts == std::vector<std::string>{"Arco", ".", ""} &&
				titles == std::vector<std::string>{"", "Pizzicato", "Staccato"};
		}));
	const Json drawn = f.elements(inLane(" .articulation-name svg"));
	REQUIRE(drawn.size() == 1);
	CHECK(drawn.at(0).at("attributes").value("src", std::string()).find("articulation-staccato.svg") !=
		std::string::npos);
	// The key editor's Articulations field offers Staccato as its symbol, with its name as the tooltip.
	f.app.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", f.notes[0]}}}}});
	REQUIRE(
		f.app.waitUntil([&f] { return f.app.call("editor.get", {{"editor", "window"}}).at("selection").size() == 1; }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(".key-editor-info.empty").empty(); }));
	f.click(of(".key-editor-info button.articulation-menu"));
	const std::string staccato = "#key-articulations-menu menuitem[articulation=Staccato]";
	REQUIRE(f.app.waitUntil(
		[&f, &staccato]
		{
			const Json found = f.elements(staccato);
			return !found.empty() && found.at(0).at("visible") == true;
		}));
	const Json item = f.elements(staccato).at(0);
	CHECK(item.value("text", std::string()).empty());
	CHECK(item.at("attributes").value("title", std::string()) == "Staccato");
	const Json symbol = f.elements(staccato + " svg");
	REQUIRE(symbol.size() == 1);
	CHECK(symbol.at(0).at("attributes").value("src", std::string()).find("articulation-staccato.svg") !=
		std::string::npos);
}

TEST_CASE("the articulation map setup keeps the maps its list selects when the list changes", "[ui]")
{
	// #3381, pp. 1267-1268: the list's selection is kept by the maps' ids, as the map shown is, so that a map that
	// goes elsewhere leaves the same maps selected; a Shift-click shows the map clicked.
	Fixture f;
	for (const char* name : {"A", "B", "C", "D"})
		f.app.call("articulationMap.add", {{"name", name}, {"slots", {{{"name", name}, {"trigger", 36}}}}});
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	// The map the setup shows, and the maps its list selects, by name.
	const auto shownMap = [&f]
	{
		const Json field = f.elements("#articulation-map-settings input[kind=map][key=name]");
		return field.empty() ? std::string() : field.at(0).at("attributes").value("value", std::string());
	};
	const auto selected = [&f]
	{
		std::vector<std::string> names;
		for (const Json& item : f.elements("#articulation-maps listitem.selected .map-name"))
			names.push_back(item.value("text", std::string()));
		return names;
	};
	const auto latch = [&f](const std::string& name)
	{
		for (const Json& map : f.maps())
			if (map.at("name") == name)
				return map.at("latch").get<bool>();
		return false;
	};
	REQUIRE(f.listed() == std::vector<std::string>{"A", "B", "C", "D"});

	// With A shown, a Shift-click on D selects the maps from A to D and shows D, the map clicked.
	f.click("#articulation-maps listitem[value=\"1\"] .map-name");
	REQUIRE(f.app.waitUntil([&shownMap] { return shownMap() == "A"; }));
	f.shiftClick("#articulation-maps listitem[value=\"4\"] .map-name");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-maps listitem.selected").size() == 4; }));
	REQUIRE(f.app.waitUntil([&shownMap] { return shownMap() == "D"; }));
	// A second Shift-click that makes the range smaller shows the map it is on, B, not the one shown before.
	f.shiftClick("#articulation-maps listitem[value=\"2\"] .map-name");
	REQUIRE(f.app.waitUntil([&selected] { return selected() == std::vector<std::string>{"A", "B"}; }));
	REQUIRE(f.app.waitUntil([&shownMap] { return shownMap() == "B"; }));
	// A click that changes nothing, on the map selected already, leaves no map for the keys: Shift+Down then shows
	// the map that came, C, and not the one clicked (#3381).
	f.click("#articulation-maps listitem[value=\"2\"] .map-name");
	REQUIRE(f.app.waitUntil([&selected] { return selected() == std::vector<std::string>{"B"}; }));
	f.click("#articulation-maps listitem[value=\"2\"] .map-name");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(selected() == std::vector<std::string>{"B"});
	f.app.ui().key(std::nullopt, "Shift+Down");
	REQUIRE(f.app.waitUntil([&selected] { return selected() == std::vector<std::string>{"B", "C"}; }));
	REQUIRE(f.app.waitUntil([&shownMap] { return shownMap() == "C"; }));

	// A and C selected and A shown, of the four (p. 1268).
	f.click("#articulation-maps listitem[value=\"3\"] .map-name");
	REQUIRE(f.app.waitUntil([&selected] { return selected() == std::vector<std::string>{"C"}; }));
	f.ctrlClick("#articulation-maps listitem[value=\"1\"] .map-name");
	REQUIRE(f.app.waitUntil([&selected] { return selected() == std::vector<std::string>{"A", "C"}; }));
	REQUIRE(f.app.waitUntil([&shownMap] { return shownMap() == "A"; }));

	// B goes: its place means another map now, and the same two stay selected and shown.
	uint64_t second = 0;
	for (const Json& map : f.maps())
		if (map.at("name") == "B")
			second = map.at("id").get<uint64_t>();
	REQUIRE(second != 0);
	f.app.call("articulationMap.remove", {{"map", second}});
	REQUIRE(f.app.waitUntil([&f] { return f.listed() == std::vector<std::string>{"A", "C", "D"}; }));
	REQUIRE(f.app.waitUntil([&selected] { return selected() == std::vector<std::string>{"A", "C"}; }));
	CHECK(shownMap() == "A");

	// So the Remote Trigger Mode of the shown map hides the keyboard preview, as the maps trigger by program changes
	// now, and an undo shows it again.
	f.action("menuitem#articulation-slot-keyboard");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-keyboard-row"); }));
	const std::string triggerMode = "#articulation-map-settings select[key=remoteTrigger]";
	f.click(triggerMode);
	f.app.ui().key(std::nullopt, "Down");
	f.click(triggerMode);
	REQUIRE(f.app.waitUntil([&f] { return !f.shown("#articulation-keyboard-row"); }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-keyboard-row"); }));

	// A click on the Latch Mode changes the two maps selected, A and C, and not D.
	const std::string latchMode = "#articulation-map-settings select[key=latch]";
	f.click("#articulation-maps-search");
	f.click(latchMode);
	f.app.ui().key(std::nullopt, "Down");
	f.click(latchMode);
	REQUIRE(f.app.waitUntil([&latch] { return !latch("A") && !latch("C"); }));
	CHECK(latch("D"));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&latch] { return latch("A") && latch("C"); }));
}

TEST_CASE("the articulation map setup removes and exports the maps its list selects", "[ui]")
{
	// #3381, p. 1267: Remove Map removes the maps the list selects, in one undo step, and Export Map saves a file for
	// each of them, as the one map's export does.
	Fixture f;
	for (const char* name : {"A", "B", "C"})
		f.app.call("articulationMap.add", {{"name", name}});
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click("#articulation-maps listitem[value=\"1\"] .map-name");
	f.ctrlClick("#articulation-maps listitem[value=\"3\"] .map-name");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-maps listitem.selected").size() == 2; }));

	// Export Map: a file for each map, its name offered as the file name, one file dialog after the other.
	const test::TempDir dir;
	f.click("#articulation-map-export");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			return f.app.shell().fileDialogs().size() == 1 &&
				f.app.shell().fileDialogs().begin()->second.location.u8string() == "A.articulationmap";
		}));
	f.answer(dir.path() / "A");
	f.answer(dir.path() / "C");
	REQUIRE(f.app.waitUntil(
		[&dir]
		{
			return std::filesystem::exists(dir.path() / "A.articulationmap") &&
				std::filesystem::exists(dir.path() / "C.articulationmap");
		}));

	// Remove Map removes both, which one undo step brings back.
	f.click("#articulation-map-remove");
	REQUIRE(f.app.waitUntil([&f] { return f.listed() == std::vector<std::string>{"B"}; }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&f] { return f.listed() == std::vector<std::string>{"A", "B", "C"}; }));
}

TEST_CASE("the articulation map setup's keyboard preview shows the slots' remote triggers", "[ui]")
{
	// #3381, reference manual pp. 1270, 1273: Show Keyboard Preview in the Sound Slot Actions menu shows a keyboard
	// of the keys the sound slots' remote triggers are, which is highlighted while it takes a key from the MIDI
	// keyboard.
	Fixture f;
	f.app.call("articulationMap.add",
		{{"name", "Strings"},
			{"slots",
				{{{"name", "Arco"}, {"trigger", 36}}, {{"name", "Pizzicato"}, {"trigger", 38}},
					{{"name", "Staccato"}, {"trigger", 50}}}}});
	f.app.keys().run("midi.articulationMapSetup", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	// The keys a slot triggers, as the pitch they are.
	const auto triggers = [&f]
	{
		std::vector<int> found;
		for (const Json& key : f.elements("#articulation-keyboard .chord-pads-key.remote"))
			found.push_back(std::stoi(key.at("attributes").at("key").get<std::string>()));
		return found;
	};

	// No preview before Show Keyboard Preview is on (p. 1273).
	REQUIRE(f.elements("#articulation-keyboard .chord-pads-key").empty());
	REQUIRE(!f.shown("#articulation-keyboard"));
	f.action("menuitem#articulation-slot-keyboard");
	// From the octave of the lowest trigger to that of the highest: C1 to B2, two octaves, the used keys marked and
	// naming their slots.
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-keyboard .chord-pads-key").size() == 24; }));
	REQUIRE(f.app.waitUntil([&triggers] { return triggers() == std::vector<int>{36, 38, 50}; }));
	CHECK(f.elements("#articulation-keyboard .chord-pads-key.black").size() == 10);
	const Json used = f.elements("#articulation-keyboard .chord-pads-key.remote");
	CHECK(used.at(0).at("attributes").at("title") == "Arco");
	CHECK(used.at(2).at("attributes").at("title") == "Staccato");

	// A slot's trigger typed changes the keys.
	f.write("#articulation-slots input[kind=slot][index=\"3\"][key=trigger]", "55");
	REQUIRE(f.app.waitUntil([&triggers] { return triggers() == std::vector<int>{36, 38, 55}; }));

	// While the setup waits for a key from the MIDI keyboard, the preview is highlighted; a click elsewhere ends it.
	f.click("#articulation-slots input[kind=slot][index=\"1\"][key=trigger]");
	REQUIRE(f.app.waitUntil(
		[&f]
		{
			return f.elements("#articulation-keyboard .chord-pads-key.hover").size() ==
				f.elements("#articulation-keyboard .chord-pads-key").size();
		}));
	f.click("#articulation-maps-search");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-keyboard .chord-pads-key.hover").empty(); }));

	// Show Keyboard Preview off hides it again, and a map whose slots program changes trigger has none (p. 1270).
	f.action("menuitem#articulation-slot-keyboard");
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-keyboard .chord-pads-key").empty(); }));
	f.action("menuitem#articulation-slot-keyboard");
	REQUIRE(f.app.waitUntil([&f] { return !f.elements("#articulation-keyboard .chord-pads-key").empty(); }));
	f.app.call("articulationMap.set", {{"map", f.maps().at(0).at("id")}, {"remoteTrigger", "programChange"}});
	REQUIRE(f.app.waitUntil([&f] { return !f.shown("#articulation-keyboard-row"); }));
	f.app.call("articulationMap.set", {{"map", f.maps().at(0).at("id")}, {"remoteTrigger", "keySwitch"}});
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-keyboard-row"); }));
}

TEST_CASE("the articulation map setup edits attribute outputs with their type and data", "[ui]")
{
	Fixture f;
	const Json orchestral =
		f.app
			.call("articulationMap.add",
				{{"name", "Orchestral"}, {"groups", {"Articulation"}},
					{"articulations", {{{"name", "Pizzicato"}, {"type", "attribute"}, {"group", 0}}}},
					{"slots", {{{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}}}}})
			.at("map");
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", orchestral.at("id")}});
	f.click("#menu-bar button[menu=midi-menu]");
	f.click("menuitem[command=\"midi.articulationMapSetup\"]");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto outputs = [&f] { return f.maps().at(0).at("slots").at(0).at("outputs"); };
	REQUIRE(outputs().empty());
	f.click("#articulation-output-add");
	REQUIRE(f.app.waitUntil([&outputs] { return outputs().size() == 1; }));

	// Status Attribute: Data 1 is its type 16-31 and Data 2 its 16-bit data, with only on events.
	const std::string status = "#articulation-map select[kind=output][key=status]";
	f.click(status);
	for (int i = 0; i < 3; ++i)
		f.app.ui().key(std::nullopt, "Down");
	f.click(status);
	REQUIRE(f.app.waitUntil([&outputs] { return outputs().at(0).at("status") == "attribute"; }));
	CHECK(outputs().at(0).at("data1") == 16);
	CHECK(outputs().at(0).at("data2") == 100);
	CHECK(outputs().at(0).at("off") == false);
	CHECK(!f.shown("#articulation-outputs select[kind=output][key=off]"));
	f.write("#articulation-map input[kind=output][key=data1]", "17");
	REQUIRE(f.app.waitUntil([&outputs] { return outputs().at(0).at("data1") == 17; }));
	f.write("#articulation-map input[kind=output][key=data2]", "40960");
	REQUIRE(f.app.waitUntil([&outputs] { return outputs().at(0).at("data2") == 40960; }));

	// A type the engine refuses shows its message and leaves the field as it was.
	f.write("#articulation-map input[kind=output][key=data1]", "15");
	REQUIRE(f.app.waitUntil([&f] { return f.message().find("data1") != std::string::npos; }));
	CHECK(outputs().at(0).at("data1") == 17);

	// Back to Note, Event Mode is shown again and Data 1 and Data 2 are MIDI 1.0 values.
	f.click(status);
	for (int i = 0; i < 3; ++i)
		f.app.ui().key(std::nullopt, "Up");
	f.click(status);
	REQUIRE(f.app.waitUntil([&outputs] { return outputs().at(0).at("status") == "note"; }));
	CHECK(outputs().at(0).at("data1") == 17);
	CHECK(outputs().at(0).at("data2") == 100);
	CHECK(f.shown("#articulation-outputs select[kind=output][key=off]"));
}

TEST_CASE("the articulation map setup's slot actions send what they say, and its rows follow the changes", "[ui]")
{
	Fixture f;
	const Json strings =
		f.app
			.call("articulationMap.add",
				{{"name", "Strings"}, {"groups", {"Technique", "Legato"}},
					{"articulations",
						{{{"name", "Arco"}, {"type", "direction"}, {"group", 0}},
							{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}},
							{{"name", "Legato"}, {"type", "attribute"}, {"group", 1}}}},
					{"slots",
						{{{"name", "Arco"}, {"trigger", 36}},
							{{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}, {"trigger", 37},
								{"outputs", {{{"status", "note"}, {"data1", 25}, {"data2", 100}}}}},
							{{"name", "Legato"}, {"articulations", {"Legato"}}, {"trigger", 38}, {"addOn", true}}}}})
			.at("map");
	const Json brass =
		f.app.call("articulationMap.add", {{"name", "Brass"}, {"slots", {{{"name", "Open"}, {"trigger", 40}}}}})
			.at("map");
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", strings.at("id")}});
	f.click("#menu-bar button[menu=midi-menu]");
	f.click("menuitem[command=\"midi.articulationMapSetup\"]");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	using Names = std::vector<std::string>;
	using Triggers = std::vector<int>;
	const auto slots = [&f](size_t map = 0) { return f.maps().at(map).at("slots"); };
	const auto names = [&slots]
	{
		Names found;
		for (const Json& slot : slots())
			found.push_back(slot.at("name").get<std::string>());
		return found;
	};
	const auto triggers = [&slots](size_t map = 0)
	{
		Triggers found;
		for (const Json& slot : slots(map))
			found.push_back(slot.at("trigger").is_null() ? -1 : slot.at("trigger").get<int>());
		return found;
	};
	const auto marks = [&f] { return f.elements("#articulation-maps .used-mark").size(); };
	const auto pickSlot = [&f](int index)
	{ f.click("input[name=articulation-pick-slot][index=\"" + std::to_string(index) + "\"]"); };
	const auto picked = [&f](int index)
	{
		return f.elements("input[name=articulation-pick-slot][index=\"" + std::to_string(index) + "\"][checked]")
				   .size() == 1;
	};
	const auto mapName = [&f]
	{
		const Json found = f.elements("#articulation-map input[kind=map][key=name]");
		return found.empty() ? std::string() : found.at(0).at("attributes").value("value", std::string());
	};
	// Chooses the next option of a drop-down.
	const auto nextOption = [&f](const std::string& selector)
	{
		f.click(selector);
		f.app.ui().key(std::nullopt, "Down");
		f.click(selector);
	};

	// The P marks follow the tracks' maps, changed elsewhere (track.changed) or with Assign to Track (#1667).
	REQUIRE(f.app.waitUntil([&f] { return f.listed() == Names{"Strings", "Brass"}; }));
	CHECK(marks() == 1);
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", 0}});
	REQUIRE(f.app.waitUntil([&marks] { return marks() == 0; }));
	f.click("#articulation-map-assign");
	REQUIRE(f.app.waitUntil([&marks] { return marks() == 1; }));

	// A search that leaves the selected map out selects the first one it lists, and one that lists none shows no
	// map (#1667).
	REQUIRE(mapName() == "Strings");
	f.write("#articulation-maps-search", "bra");
	REQUIRE(f.app.waitUntil([&f] { return f.listed() == Names{"Brass"}; }));
	REQUIRE(f.app.waitUntil([&mapName] { return mapName() == "Brass"; }));
	f.write("#articulation-maps-search", "none");
	REQUIRE(f.app.waitUntil([&f] { return f.listed().empty(); }));
	CHECK(f.elements("#articulation-map.unavailable").size() == 1);
	f.write("#articulation-maps-search", "str");
	REQUIRE(f.app.waitUntil([&mapName] { return mapName() == "Strings"; }));
	CHECK(f.elements("#articulation-map.unavailable").empty());

	// The combinations follow a renamed articulation and the articulations typed for the picked slot (#1667).
	f.write("#articulation-list input[kind=articulation][index=\"2\"][key=name]", "Pizz");
	REQUIRE(f.app.waitUntil([&f] { return f.shown(".combination[name=Pizz]"); }));
	CHECK(f.elements(".combination[name=Pizzicato]").empty());
	f.write("#articulation-slots input[kind=slot][index=\"1\"][key=articulations]", "Arco");
	REQUIRE(f.app.waitUntil(
		[&f] { return f.elements("#articulation-combinations input[articulation=Arco][checked]").size() == 1; }));

	// Apply to Slot: the picked slot gets the checked articulations.
	f.click("#articulation-combinations input[articulation=Arco]");
	f.click("#articulation-combinations input[articulation=Legato]");
	f.click("#articulation-combination-apply");
	REQUIRE(f.app.waitUntil([&slots] { return slots().at(0).at("articulations") == Json{"Legato"}; }));

	// As Default refused for an add-on slot keeps it picked; Duplicate leaves the trigger out and picks the copy;
	// As Default moves the picked slot to the top.
	pickSlot(3);
	f.action("menuitem#articulation-slot-default");
	REQUIRE(f.app.waitUntil([&f] { return f.message().find("default") != std::string::npos; }));
	CHECK(names() == Names{"Arco", "Pizzicato", "Legato"});
	CHECK(picked(3));
	pickSlot(2);
	f.action("menuitem#articulation-slot-duplicate-menu");
	REQUIRE(f.app.waitUntil([&names] { return names() == Names{"Arco", "Pizzicato", "Pizzicato", "Legato"}; }));
	CHECK(triggers() == Triggers{36, 37, -1, 38});
	CHECK(picked(3));
	f.action("menuitem#articulation-slot-default");
	REQUIRE(f.app.waitUntil([&triggers] { return triggers() == Triggers{-1, 36, 37, 38}; }));
	CHECK(picked(1));

	// The clipboard keeps the slot as it was copied: an output mapping added after Copy doesn't paste (#1667).
	pickSlot(3);
	f.action("menuitem#articulation-slot-copy");
	f.click("#articulation-output-add");
	REQUIRE(f.app.waitUntil([&slots] { return slots().at(2).at("outputs").size() == 2; }));
	f.action("menuitem#articulation-slot-paste");
	REQUIRE(f.app.waitUntil([&slots] { return slots().size() == 5; }));
	CHECK(slots().at(3).at("outputs").size() == 1);
	CHECK(triggers() == Triggers{-1, 36, 37, 37, 38});

	// Transpose Down of the picked slot.
	pickSlot(2);
	f.action("menuitem#articulation-trigger-down", "menuitem#articulation-slot-remote-trigger");
	REQUIRE(f.app.waitUntil([&triggers] { return triggers() == Triggers{-1, 35, 37, 37, 38}; }));

	// Reassign All in its dialog (p. 1274) on the white keys from 59 with Skip First Slot: the first slot keeps
	// none.
	f.action("menuitem#articulation-triggers-reassign", "menuitem#articulation-slot-remote-trigger");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-reassign-dialog"); }));
	f.type("#articulation-reassign-start", "59");
	nextOption("#articulation-reassign-keys");
	f.click("#articulation-reassign-skip");
	f.click("#articulation-reassign-ok");
	REQUIRE(f.app.waitUntil([&triggers] { return triggers() == Triggers{-1, 59, 60, 62, 64}; }));

	// Transpose All by an octave in its dialog (p. 1274), of all maps.
	f.action("menuitem#articulation-triggers-transpose", "menuitem#articulation-slot-remote-trigger");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-transpose-dialog"); }));
	f.type("#articulation-transpose-by", "1");
	nextOption("#articulation-transpose-unit");
	f.click("#articulation-transpose-all");
	f.click("#articulation-transpose-ok");
	REQUIRE(f.app.waitUntil([&triggers] { return triggers() == Triggers{-1, 71, 72, 74, 76}; }));
	CHECK(triggers(1) == Triggers{52});
	CHECK(f.maps().at(1).at("id") == brass.at("id"));
}

TEST_CASE("the Articulations lane collapses and expands its groups and hides its sound slots lane", "[ui]")
{
	// #1580, reference manual pp. 1287-1288.
	Editor f;
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 4 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", f.notes[2]}, {"articulations", {"Staccato"}}}}}});
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item")).size() == 2; }));
	const auto view = [&f] { return f.app.call("editor.get", {{"editor", "window"}}); };
	// The lane's controls (#1658, pp. 1287-1288), under the articulations' names.
	const auto control = [&f](const std::string& action)
	{
		const std::string button = inLane(" .articulation-control[lane-action=" + action + "]");
		const Json names = f.elements(inLane(" .articulation-name"));
		const Json last = names.at(names.size() - 1).at("box");
		CHECK(
			f.box(button).at("y").get<double>() >= last.at("y").get<double>() + last.at("height").get<double>() - 0.5);
		const Json header = f.box(inLane(" .controller-lane-header"));
		CHECK(f.box(button).at("x").get<double>() + f.box(button).at("width").get<double>() <=
			header.at("x").get<double>() + header.at("width").get<double>() + 0.5);
		f.click(of(button));
	};

	// Collapse All Groups: a row per group with the group's name beside it, and its articulations in it.
	control("collapseGroups");
	REQUIRE(f.app.waitUntil([&] { return view().at("collapsedGroups") == Json::array({0, 1}); }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-row")).size() == 3; }));
	const Json names = f.elements(inLane(" .articulation-name"));
	REQUIRE(names.size() == 2);
	CHECK(names.at(0).value("text", std::string()) == "Technique");
	CHECK(names.at(1).value("text", std::string()) == "Length");
	CHECK(f.elements(inLane(" .articulation-row.collapsed .articulation-item")).size() == 2);
	CHECK(f.elements(inLane(" .articulation-row.collapsed .articulation-item.direction"))
			  .at(0)
			  .value("text", std::string()) == "Pizzicato");
	// The erase tool removes an articulation in a collapsed row too.
	f.tool("erase");
	f.click(f.at(2, 9.0));
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[2]).empty(); }));

	// A click on a group's name expands it, a click on an articulation's name collapses its group.
	f.click(of(inLane(" .articulation-name[articulation-group=\"0\"]")));
	REQUIRE(f.app.waitUntil([&] { return view().at("collapsedGroups") == Json::array({1}); }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-row")).size() == 4; }));
	f.click(of(inLane(" .articulation-name[articulation-group=\"0\"]")));
	REQUIRE(f.app.waitUntil([&] { return view().at("collapsedGroups") == Json::array({0, 1}); }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-row")).size() == 3; }));
	control("expandGroups");
	REQUIRE(f.app.waitUntil([&] { return view().at("collapsedGroups").empty(); }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-row")).size() == 4; }));

	// Show/Hide Sound Slots Lane: its row beside the lane's name stays, without the slots.
	REQUIRE(f.elements(inLane(" .sound-slot")).size() == 3);
	control("soundSlots");
	REQUIRE(f.app.waitUntil([&] { return view().at("soundSlotsLane") == false; }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .sound-slot")).empty(); }));
	control("soundSlots");
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .sound-slot")).size() == 3; }));

	// They are the lane's, not items of the lanes' context menu; the other lanes don't have them.
	CHECK(f.elements("#controller-lane-context-menu menuitem[lane-action=collapseGroups]").empty());
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "velocity"}}}}});
	REQUIRE(f.app.waitUntil([&f] { return f.elements(".controller-lane[lane-kind=velocity]").size() == 1; }));
	CHECK(f.elements(".articulation-control").empty());
}

TEST_CASE(
	"the Articulations lane selects with the object selection tool, deletes with the keys and makes resets", "[ui]")
{
	// #1580, reference manual pp. 1289-1290.
	Editor f;
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 4 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	const auto direction = added.at("controllers").at(0).at("id").get<uint64_t>();
	f.app.call("note.set",
		{{"part", f.part},
			{"notes",
				{{{"id", f.notes[1]}, {"articulations", {"Staccato", "Other"}}},
					{{"id", f.notes[2]}, {"articulations", {"Staccato"}}}}}});
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item")).size() == 3; }));
	const auto view = [&f] { return f.app.call("editor.get", {{"editor", "window"}}); };

	// A click selects a direction, or an attribute's note; Shift adds to the selection.
	f.click(f.at(2, 6.0));
	REQUIRE(f.app.waitUntil([&]
		{ return view().at("controllerSelection") == Json::array({{{"part", f.part}, {"controller", direction}}}); }));
	f.click(f.at(3, 5.0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return view().at("selection") ==
				Json::array({{{"part", f.part}, {"note", f.notes[1]}, {"articulations", {"Staccato"}}}});
		}));
	CHECK(view().at("controllerSelection").empty());
	// The lane has the selection too before Shift adds to it.
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.attribute.selected")).size() == 1; }));
	f.app.ui().click(f.window, f.at(2, 6.0), ui::MouseButton::Left, 1, {"shift"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return view().at("controllerSelection").size() == 1; }));
	CHECK(view().at("selection").size() == 1);
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.selected")).size() == 2; }));

	// Delete removes the selected direction and the map's attributes of the selected note, not the note.
	f.app.ui().key(f.window, "Delete");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&f] { return f.midiPart().at("controllers").empty(); }));
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[1]) == Json{"Other"}; }));
	CHECK(f.midiPart().at("notes").size() == 3);
	CHECK(f.articulations(f.notes[2]) == Json{"Staccato"});
	// Backspace too, once the lane shows what Delete left.
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item")).size() == 1; }));
	f.click(f.at(3, 9.0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return view().at("selection") ==
				Json::array({{{"part", f.part}, {"note", f.notes[2]}, {"articulations", {"Staccato"}}}});
		}));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.attribute.selected")).size() == 1; }));
	f.app.ui().key(f.window, "Backspace");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[2]).empty(); }));
	CHECK(f.midiPart().at("notes").size() == 3);

	// The event pop-up menu's Reset makes a direction a reset (p. 1290), and again a direction.
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 4 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.direction")).size() == 1; }));
	// Reset is checked on a reset (#1658).
	const auto reset = [&f](const ui::Target& target, ui::MouseButton button, bool checked)
	{
		f.app.ui().click(f.window, target, button, 1, {});
		f.app.shell().step(std::chrono::milliseconds(0));
		const std::string item = "#controller-articulation-menu menuitem[lane-action=reset]";
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const Json found = f.elements(item);
				return !found.empty() && found.at(0).at("visible") == true;
			}));
		CHECK(f.elements(item).at(0).at("attributes").contains("checked") == checked);
		f.click(of(item));
	};
	// The object selection tool's arrow in the upper left corner of a selected direction, or of the direction the
	// mouse is over, opens the menu (#1658, p. 1290); a right click does too.
	CHECK(f.elements(inLane(" .articulation-item.direction .articulation-menu-arrow")).size() == 1);
	f.click(f.at(2, 6.0));
	const std::string arrow = inLane(" .articulation-item.direction.selected .articulation-menu-arrow");
	REQUIRE(f.app.waitUntil([&] { return f.elements(arrow).size() == 1 && f.elements(arrow).at(0).at("visible"); }));
	reset(of(arrow), ui::MouseButton::Left, false);
	REQUIRE(f.app.waitUntil([&f] { return f.midiPart().at("controllers").at(0).value("reset", false); }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.reset")).size() == 1; }));
	reset(of(inLane(" .articulation-item.reset")), ui::MouseButton::Right, true);
	REQUIRE(f.app.waitUntil([&f] { return !f.midiPart().at("controllers").at(0).value("reset", false); }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.reset")).empty(); }));
	// The other tools have no arrows.
	f.tool("draw");
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-menu-arrow")).empty(); }));
}

TEST_CASE("the Articulations lane deletes the attributes selected, and shows when it has the keyboard focus", "[ui]")
{
	// #1658, reference manual pp. 100, 1289.
	Editor f;
	Json map = f.app.call("project.get").at("articulationMaps").at(0);
	map["groups"].push_back("Dynamics");
	map["articulations"].push_back({{"name", "Accent"}, {"type", "attribute"}, {"group", 2}});
	f.app.call("articulationMap.set",
		{{"map", map.at("id")}, {"groups", map.at("groups")}, {"articulations", map.at("articulations")}});
	const auto both = [&f]
	{
		f.app.call("note.set",
			{{"part", f.part}, {"notes", {{{"id", f.notes[1]}, {"articulations", {"Staccato", "Accent"}}}}}});
		REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.attribute")).size() == 2; }));
	};
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-row")).size() == 5; }));
	both();
	const auto selected = [&f](const char* row)
	{
		return f
			.elements(inLane(" .articulation-item.attribute.selected[articulation-row=\"" + std::string(row) + "\"]"))
			.size();
	};
	const std::string focused = ".controller-lane[lane-kind=articulations].focused";
	CHECK(f.elements(focused).empty());

	// A click selects the attribute pressed, with its note, and gives the lane the keyboard focus, which it shows.
	f.click(f.at(3, 5.0));
	REQUIRE(f.app.waitUntil([&] { return selected("2") == 1; }));
	CHECK(selected("3") == 0);
	CHECK(f.elements(focused).size() == 1);
	// Delete removes that attribute, not the note's other one.
	f.app.ui().key(f.window, "Delete");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[1]) == Json{"Accent"}; }));

	// Shift adds an attribute of a selected note and removes it again; the note stays selected while one is.
	both();
	f.click(f.at(3, 5.0));
	REQUIRE(f.app.waitUntil([&] { return selected("2") == 1; }));
	f.app.ui().click(f.window, f.at(4, 5.0), ui::MouseButton::Left, 1, {"shift"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return selected("2") == 1 && selected("3") == 1; }));
	f.app.ui().click(f.window, f.at(3, 5.0), ui::MouseButton::Left, 1, {"shift"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return selected("2") == 0 && selected("3") == 1; }));
	CHECK(f.app.call("editor.get", {{"editor", "window"}}).at("selection") ==
		Json::array({{{"part", f.part}, {"note", f.notes[1]}, {"articulations", {"Accent"}}}}));
	f.app.ui().key(f.window, "Backspace");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[1]) == Json{"Staccato"}; }));

	// A note selected elsewhere has all its attributes selected.
	both();
	f.app.call("editor.set", {{"editor", "window"}, {"selection", Json::array()}});
	REQUIRE(f.app.waitUntil([&] { return selected("2") == 0 && selected("3") == 0; }));
	f.app.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", f.notes[1]}}}}});
	REQUIRE(f.app.waitUntil([&] { return selected("2") == 1 && selected("3") == 1; }));

	// A click outside the lanes takes the keyboard focus, and the lane no longer shows it.
	REQUIRE(f.app.waitUntil([&] { return !f.elements(focused).empty(); }));
	f.tool("draw");
	REQUIRE(f.app.waitUntil([&] { return f.elements(focused).empty(); }));
}

TEST_CASE("the Articulations lane's frame takes no room, so that its area lines up with the other lanes'", "[ui]")
{
	// #1688, reference manual p. 100: directions and attributes are placed in percent of the area, so it has the same
	// x and width as another lane's area, with the keyboard focus and without.
	Editor f;
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "velocity"}}, {{"type", "articulations"}}}}});
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-row")).size() == 4; }));
	const auto linedUp = [&f]
	{
		f.app.shell().step(std::chrono::milliseconds(0));
		const Json velocity = f.box(".controller-lane[lane-kind=velocity] .controller-lane-area");
		const Json articulations = f.box(inLane(" .controller-lane-area"));
		return std::abs(velocity.at("x").get<double>() - articulations.at("x").get<double>()) < 0.5 &&
			std::abs(velocity.at("width").get<double>() - articulations.at("width").get<double>()) < 0.5;
	};
	CHECK(!f.shown(inLane(" .controller-lane-frame")));
	CHECK(linedUp());
	f.click(f.at(1, 1.0));
	REQUIRE(f.app.waitUntil([&f] { return f.shown(inLane(".focused .controller-lane-frame")); }));
	CHECK(linedUp());
	// The frame lies over the whole lane.
	const Json lane = f.box(inLane(""));
	const Json frame = f.box(inLane(" .controller-lane-frame"));
	for (const char* key : {"x", "y", "width", "height"})
		CHECK(std::abs(frame.at(key).get<double>() - lane.at(key).get<double>()) < 0.5);
}

TEST_CASE("the info line's pop-up menu changes only the selected notes of tracks with the first one's map", "[ui]")
{
	// #1658, reference manual p. 1290.
	Editor f;
	f.app.setDpRatio(0.8F); // the info line's last field fits CI's 1024 pixels
	const auto other = f.app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
	const auto part = f.app.call("midiPart.add", {{"track", other}, {"position", 0}, {"length", g_bar}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	const auto note = f.app
						  .call("note.add",
							  {{"part", part},
								  {"notes",
									  Json::array({{{"position", 2 * g_sixteenth}, {"length", g_sixteenth},
										  {"pitch", 64}, {"velocity", 0.5}}})}})
						  .at("notes")
						  .at(0)
						  .at("id")
						  .get<uint64_t>();
	// A track with another map, which has an attribute of the same name (#1688).
	const auto brass = f.app
						   .call("articulationMap.add",
							   {{"name", "Brass"}, {"groups", {"Length"}},
								   {"articulations", {{{"name", "Staccato"}, {"type", "attribute"}, {"group", 0}}}}})
						   .at("map")
						   .at("id");
	const auto third = f.app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
	f.app.call("track.set", {{"track", third}, {"articulationMap", brass}});
	const auto thirdPart = f.app.call("midiPart.add", {{"track", third}, {"position", 0}, {"length", g_bar}})
							   .at("part")
							   .at("id")
							   .get<uint64_t>();
	const auto thirdNote = f.app
							   .call("note.add",
								   {{"part", thirdPart},
									   {"notes",
										   Json::array({{{"position", 2 * g_sixteenth}, {"length", g_sixteenth},
											   {"pitch", 65}, {"velocity", 0.5}}})}})
							   .at("notes")
							   .at(0)
							   .at("id")
							   .get<uint64_t>();
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part, part, thirdPart})}});
	f.app.call("editor.set",
		{{"editor", "window"},
			{"selection",
				{{{"part", f.part}, {"note", f.notes[0]}}, {{"part", part}, {"note", note}},
					{{"part", thirdPart}, {"note", thirdNote}}}}});
	REQUIRE(
		f.app.waitUntil([&f] { return f.app.call("editor.get", {{"editor", "window"}}).at("selection").size() == 3; }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(".key-editor-info.empty").empty(); }));
	f.click(of(".key-editor-info button.articulation-menu"));
	const std::string staccato = "#key-articulations-menu menuitem[articulation=Staccato]";
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.elements(staccato);
			return !found.empty() && found.at(0).at("visible") == true;
		}));
	f.click(of(staccato));
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[0]) == Json{"Staccato"}; }));
	// The other track has no map, the third another one: their notes get none.
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json project = f.app.call("project.get");
	for (const Json& each : project.at("midiParts"))
		if (each.at("id") == part || each.at("id") == thirdPart)
			CHECK(each.at("notes").at(0).value("articulations", Json::array()).empty());
}

TEST_CASE("the info line and the list editor show a warning sign for articulations the map doesn't have", "[ui]")
{
	// #1580, reference manual p. 1291.
	Editor f;
	f.app.call("note.set",
		{{"part", f.part},
			{"notes",
				{{{"id", f.notes[0]}, {"articulations", {"Staccato"}}},
					{{"id", f.notes[1]}, {"articulations", {"Staccato", "Legato"}}}}}});
	const std::string field = ".key-editor-info .info-field[info-field=articulations]";
	const auto warns = [&f](const std::string& selector)
	{
		const Json found = f.elements(selector + " .articulation-warning");
		return !found.empty() && found.at(0).at("visible") == true;
	};
	const auto select = [&f](uint64_t note)
	{ f.app.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", note}}}}}); };
	select(f.notes[0]);
	REQUIRE(
		f.app.waitUntil([&f] { return f.value(".key-editor-info textdisplay[field=articulations]") == "Staccato"; }));
	CHECK_FALSE(warns(field));
	select(f.notes[1]);
	REQUIRE(f.app.waitUntil([&] { return warns(field); }));

	// The list editor: a note's attributes and a direction the map doesn't have.
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers", {{{"position", 0}, {"type", "articulation"}, {"articulation", "Tremolo"}}}}});
	f.app.call("editor.set", {{"editor", "window"}, {"content", "list"}});
	const auto row = [](const char* kind, uint64_t id)
	{ return std::string(".list-editor-rows .list-row[") + kind + "=\"" + std::to_string(id) + "\"]"; };
	REQUIRE(f.app.waitUntil([&] { return warns(row("note", f.notes[1])); }));
	CHECK_FALSE(warns(row("note", f.notes[0])));
	const auto direction = f.midiPart().at("controllers").at(0).at("id").get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return warns(row("controller", direction)); }));
	f.app.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", direction}, {"articulation", "Arco"}}}}});
	REQUIRE(f.app.waitUntil([&] { return !warns(row("controller", direction)); }));
}

TEST_CASE("the info line's and the list editor's pop-up menus choose the map's articulations", "[ui]")
{
	// #1580, reference manual pp. 1290-1291.
	Editor f;
	f.app.setDpRatio(0.8F); // the info line's last field fits CI's 1024 pixels
	const auto choose = [&f](const ui::Target& opener, ui::MouseButton button, const std::string& item)
	{
		f.app.ui().click(f.window, opener, button, 1, {});
		f.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const Json found = f.elements(item);
				return !found.empty() && found.at(0).at("visible") == true;
			}));
		f.click(of(item));
	};
	f.app.call("editor.set",
		{{"editor", "window"},
			{"selection", {{{"part", f.part}, {"note", f.notes[1]}}, {{"part", f.part}, {"note", f.notes[2]}}}}});
	const std::string field = ".key-editor-info textdisplay[field=articulations]";
	REQUIRE(f.app.waitUntil([&f] { return f.elements(".key-editor-info.empty").empty(); }));
	// The map's attributes; one chosen goes to every selected note, chosen again it goes.
	const std::string staccato = "#key-articulations-menu menuitem[articulation=Staccato]";
	choose(of(".key-editor-info button.articulation-menu"), ui::MouseButton::Left, staccato);
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[2]) == Json{"Staccato"}; }));
	CHECK(f.articulations(f.notes[1]) == Json{"Staccato"});
	CHECK(f.articulations(f.notes[0]).empty());
	REQUIRE(f.app.waitUntil([&] { return f.value(field) == "Staccato"; }));
	CHECK(f.elements("#key-articulations-menu menuitem[articulation]").size() == 1);
	// Opened again, the notes' attribute is checked (#1658); chosen, it goes and is no longer checked.
	const std::string checkedStaccato = staccato + "[checked]";
	choose(of(".key-editor-info button.articulation-menu"), ui::MouseButton::Left, checkedStaccato);
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[1]).empty(); }));
	CHECK(f.articulations(f.notes[2]).empty());
	REQUIRE(f.app.waitUntil([&] { return f.value(field).empty(); }));
	f.app.ui().click(f.window, of(".key-editor-info button.articulation-menu"), ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.elements(staccato);
			return !found.empty() && found.at(0).at("visible") == true;
		}));
	CHECK(f.elements(checkedStaccato).empty());
	f.app.ui().key(f.window, "Escape");
	f.app.shell().step(std::chrono::milliseconds(0));

	// The list editor's Attributes column: a click on a note's (#1658), a right click on a direction's.
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 4 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	const auto direction = added.at("controllers").at(0).at("id").get<uint64_t>();
	f.app.call("editor.set", {{"editor", "window"}, {"content", "list"}});
	const auto cell = [](const char* kind, uint64_t id)
	{
		return std::string(".list-editor-rows .list-row[") + kind + "=\"" + std::to_string(id) +
			"\"] textdisplay[field=attributes]";
	};
	REQUIRE(f.app.waitUntil([&] { return !f.elements(cell("note", f.notes[0])).empty(); }));
	choose(of(cell("note", f.notes[0])), ui::MouseButton::Left,
		"#list-articulations-menu menuitem[articulation=Staccato]");
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[0]) == Json{"Staccato"}; }));
	// Opened again, the note's attribute is checked, and stays checked while the list editor renders (#1658).
	REQUIRE(f.app.waitUntil([&] { return f.value(cell("note", f.notes[0])) == "Staccato"; }));
	f.click(of(cell("note", f.notes[0])));
	const std::string checked = "#list-articulations-menu menuitem[articulation=Staccato][checked]";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(checked).empty(); }));
	f.app.call("editor.set", {{"editor", "window"}, {"insertVelocity", 0.25}});
	REQUIRE(f.app.waitUntil(
		[&f] { return f.app.call("editor.get", {{"editor", "window"}}).at("insertVelocity") == 0.25; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(f.elements(checked).empty());
	f.app.ui().key(f.window, "Escape");
	f.app.shell().step(std::chrono::milliseconds(0));
	choose(of(cell("controller", direction)), ui::MouseButton::Right,
		"#list-articulations-menu menuitem[articulation=Arco]");
	REQUIRE(f.app.waitUntil([&f] { return f.midiPart().at("controllers").at(0).at("articulation") == "Arco"; }));
	CHECK(f.elements("#list-articulations-menu menuitem[articulation]").size() == 2);
}

TEST_CASE("the list editor's pop-up menu of a row at the window's bottom lies inside the window", "[ui]")
{
	// #1580: the menu gets its items after it opened, and moves inside the window for them. With more attributes
	// than fit under the lowest row, the menu can't lie inside the window without the move (#1665).
	Editor f("list");
	Json map = f.app.call("project.get").at("articulationMaps").at(0);
	Json articulations = map.at("articulations");
	for (int extra = 1; extra <= 8; ++extra)
		articulations.push_back({{"name", "Accent " + std::to_string(extra)}, {"type", "attribute"}, {"group", 1}});
	f.app.call("articulationMap.set", {{"map", map.at("id")}, {"articulations", articulations}});
	Json items = Json::array();
	for (int at = 0; at < 64; ++at)
		items.push_back(
			{{"position", at * g_sixteenth / 4}, {"length", g_sixteenth / 4}, {"pitch", 62}, {"velocity", 0.5}});
	f.app.call("note.add", {{"part", f.part}, {"notes", items}});
	const std::string rows = ".list-editor-rows .list-row[note]";
	REQUIRE(f.app.waitUntil([&] { return f.elements(rows).size() == 67; }));
	// The lowest row that the scrolled area shows whole.
	const Json area = f.box(".list-editor-body");
	const double bottom = area.at("y").get<double>() + area.at("height").get<double>();
	std::string lowest;
	double lowestY = -1.0;
	for (const Json& row : f.elements(rows))
	{
		const Json shown = row.at("box");
		const double y = shown.at("y").get<double>();
		if (y > lowestY && y + shown.at("height").get<double>() <= bottom)
		{
			lowestY = y;
			lowest = row.at("attributes").at("note").get<std::string>();
		}
	}
	REQUIRE_FALSE(lowest.empty());
	const std::string cell = ".list-editor-rows .list-row[note=\"" + lowest + "\"] textdisplay[field=attributes]";
	const Json pressed = f.box(cell);
	f.app.ui().click(f.window, of(cell), ui::MouseButton::Right, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	const std::string menu = "#list-articulations-menu";
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.elements(menu + " menuitem[articulation]");
			return found.size() == 9 && found.at(0).at("visible") == true;
		}));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.inside(menu));
	// It didn't fit under the press: it moved up.
	CHECK(
		f.box(menu).at("y").get<double>() < pressed.at("y").get<double>() + (pressed.at("height").get<double>() / 2.0));
}

TEST_CASE("the Articulations lane has no event pop-up menu on a direction of a part that isn't editable", "[ui]")
{
	// #1580, reference manual p. 1290: with Edit Active Part Only, Reset doesn't change the other parts.
	Editor f;
	const uint64_t second = f.app.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}})
								.at("part")
								.at("id")
								.get<uint64_t>();
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 4 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part, second})}});
	f.app.call("editor.set",
		{{"editor", "window"}, {"activePart", second}, {"editingMode", "activePart"},
			{"lanes", {{{"type", "articulations"}}}}});
	const std::string direction = inLane(" .articulation-item.direction.inactive");
	REQUIRE(f.app.waitUntil([&] { return f.elements(direction).size() == 1; }));
	f.app.ui().click(f.window, of(direction), ui::MouseButton::Right, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json reset = f.elements("#controller-articulation-menu menuitem[lane-action=reset]");
	CHECK((reset.empty() || reset.at(0).at("visible") == false));
	CHECK_FALSE(f.midiPart().at("controllers").at(0).value("reset", false));
}

TEST_CASE("the mute tool mutes and unmutes the Articulations lane's directions and attributes, shown in gray", "[ui]")
{
	// #1684, reference manual p. 1289.
	Editor f;
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 4 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", f.notes[2]}, {"articulations", {"Staccato"}}}}}});
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item")).size() == 2; }));
	REQUIRE(f.app.waitUntil([&f] { return f.slot(f.notes[1]) == "Pizzicato"; }));
	const std::string muted = inLane(" .articulation-item.muted");
	CHECK(f.elements(muted).empty());

	// A muted direction is gray and selects no slot: the notes after it play the default slot.
	f.tool("mute");
	f.click(f.at(2, 6.0));
	REQUIRE(f.app.waitUntil([&f] { return f.midiPart().at("controllers").at(0).value("muted", false); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(inLane(" .articulation-item.direction.muted")).size() == 1; }));
	REQUIRE(f.app.waitUntil([&f] { return f.slot(f.notes[1]) == "Arco"; }));
	// A muted attribute too: the note no longer plays Staccato.
	CHECK(f.slot(f.notes[2]) == "Staccato");
	f.click(f.at(3, 9.0));
	REQUIRE(f.app.waitUntil(
		[&f] { return f.note(f.notes[2]).value("mutedArticulations", Json::array()) == Json{"Staccato"}; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(inLane(" .articulation-item.attribute.muted")).size() == 1; }));
	REQUIRE(f.app.waitUntil([&f] { return f.slot(f.notes[2]) == "Arco"; }));
	CHECK(f.articulations(f.notes[2]) == Json{"Staccato"});

	// Clicked again, they play again; one undo step each.
	f.click(f.at(3, 9.0));
	REQUIRE(f.app.waitUntil([&f] { return !f.note(f.notes[2]).contains("mutedArticulations"); }));
	f.click(f.at(2, 6.0));
	REQUIRE(f.app.waitUntil([&f] { return !f.midiPart().at("controllers").at(0).contains("muted"); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(muted).empty(); }));
	REQUIRE(f.app.waitUntil([&f] { return f.slot(f.notes[1]) == "Pizzicato"; }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.elements(muted).size() == 1; }));
}

TEST_CASE("a direction on the Articulations lane lasts on through a muted one, as it plays", "[ui]")
{
	// #1762, #1799, reference manual p. 1289.
	Editor f;
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 4 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Pizzicato"}},
					{{"position", 8 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Arco"},
						{"muted", true}}}}});
	const std::string pizzicato = inLane(" .articulation-item.direction:not(.muted)");
	const std::string arco = inLane(" .articulation-item.direction.muted");
	REQUIRE(f.app.waitUntil([&] { return f.elements(pizzicato).size() == 1 && f.elements(arco).size() == 1; }));
	const Json area = f.box(inLane(" .controller-lane-area"));
	const double end = area.at("x").get<double>() + area.at("width").get<double>();
	const auto right = [&f](const std::string& selector)
	{ return f.box(selector).at("x").get<double>() + f.box(selector).at("width").get<double>(); };
	// Pizzicato goes on to the part's end, and the muted Arco keeps its own span there, in gray.
	CHECK(std::abs(right(pizzicato) - end) <= 1.0);
	CHECK(std::abs(right(arco) - end) <= 1.0);
	CHECK(std::abs(f.box(arco).at("x").get<double>() -
			  (area.at("x").get<double>() + (area.at("width").get<double>() / 2.0))) <= 1.0);
	REQUIRE(f.app.waitUntil([&f] { return f.slot(f.notes[2]) == "Pizzicato"; }));
}

TEST_CASE("the Articulations lane's attribute selection is the editor view's, and Shift removes one of all", "[ui]")
{
	// #1688, reference manual p. 1289.
	Editor f;
	Json map = f.app.call("project.get").at("articulationMaps").at(0);
	map["groups"].push_back("Dynamics");
	map["articulations"].push_back({{"name", "Accent"}, {"type", "attribute"}, {"group", 2}});
	f.app.call("articulationMap.set",
		{{"map", map.at("id")}, {"groups", map.at("groups")}, {"articulations", map.at("articulations")}});
	f.app.call(
		"note.set", {{"part", f.part}, {"notes", {{{"id", f.notes[1]}, {"articulations", {"Staccato", "Accent"}}}}}});
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.attribute")).size() == 2; }));
	const auto selected = [&f](const char* row)
	{
		return f
			.elements(inLane(" .articulation-item.attribute.selected[articulation-row=\"" + std::string(row) + "\"]"))
			.size();
	};
	const auto selection = [&f] { return f.app.call("editor.get", {{"editor", "window"}}).at("selection"); };

	// A click selects the attribute pressed with its note: the view names it.
	f.click(f.at(3, 5.0));
	REQUIRE(f.app.waitUntil([&] { return selected("2") == 1 && selected("3") == 0; }));
	CHECK(selection() == Json::array({{{"part", f.part}, {"note", f.notes[1]}, {"articulations", {"Staccato"}}}}));
	// The note selected again elsewhere, as the note display selects it, has all its attributes selected.
	f.app.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", f.notes[1]}}}}});
	REQUIRE(f.app.waitUntil([&] { return selected("2") == 1 && selected("3") == 1; }));
	// Shift removes the one pressed of them; the note stays selected with the other one.
	f.app.ui().click(f.window, f.at(3, 5.0), ui::MouseButton::Left, 1, {"shift"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return selected("2") == 0 && selected("3") == 1; }));
	CHECK(selection() == Json::array({{{"part", f.part}, {"note", f.notes[1]}, {"articulations", {"Accent"}}}}));
	// Lua and MCP select one attribute the same way. The lane has the keyboard focus from the press, which its state
	// class .focused shows, a frame around the whole lane in the themes, as around the zones (p. 100): Delete removes
	// that attribute.
	f.app.call("editor.set",
		{{"editor", "window"},
			{"selection", {{{"part", f.part}, {"note", f.notes[1]}, {"articulations", {"Staccato"}}}}}});
	REQUIRE(f.app.waitUntil([&] { return selected("2") == 1 && selected("3") == 0; }));
	REQUIRE(f.app.waitUntil([&] { return f.shown(inLane(".focused")); }));
	f.app.ui().key(f.window, "Delete");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[1]) == Json{"Accent"}; }));
}

TEST_CASE("a selection change in the note display keeps the lane's attributes selected of the notes that stay", "[ui]")
{
	// #1762, reference manual p. 1289.
	Editor f;
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", f.notes[1]}, {"articulations", {"Staccato"}}}}}});
	f.app.call("editor.set",
		{{"editor", "window"},
			{"selection", {{{"part", f.part}, {"note", f.notes[1]}, {"articulations", {"Staccato"}}}}}});
	const std::string note = ".key-note[note=\"" + std::to_string(f.notes[0]) + "\"]";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(note).empty(); }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.attribute.selected")).size() == 1; }));
	// Shift and a click on another note adds it; the one selected on the lane keeps its entry.
	f.app.ui().click(f.window, of(note), ui::MouseButton::Left, 1, {"shift"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.app.call("editor.get", {{"editor", "window"}}).at("selection") ==
				Json::array({{{"part", f.part}, {"note", f.notes[1]}, {"articulations", {"Staccato"}}},
					{{"part", f.part}, {"note", f.notes[0]}}});
		}));
}

TEST_CASE("a reset's arrow lies beside it, so that a press on the reset selects it", "[ui]")
{
	// #1688, reference manual p. 1290.
	Editor f;
	const auto reset = f.app
						   .call("controller.add",
							   {{"part", f.part},
								   {"controllers",
									   {{{"position", 8 * g_sixteenth}, {"type", "articulation"},
										   {"articulation", "Pizzicato"}, {"reset", true}}}}})
						   .at("controllers")
						   .at(0)
						   .at("id")
						   .get<uint64_t>();
	REQUIRE(f.app.waitUntil([&f] { return f.elements(inLane(" .articulation-item.reset")).size() == 1; }));
	const Json box = f.box(inLane(" .articulation-item.reset"));
	const Json arrow = f.box(inLane(" .articulation-item.reset .articulation-menu-arrow"));
	CHECK(arrow.at("x").get<double>() >= box.at("x").get<double>() + box.at("width").get<double>() - 0.5);
	// A press in the reset's upper part, where the arrow was, selects it.
	const ui::Point upper{
		static_cast<int>(std::lround(box.at("x").get<double>() + (box.at("width").get<double>() / 2.0))),
		static_cast<int>(std::lround(box.at("y").get<double>() + 2.0))};
	f.click({"", 0, upper});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.app.call("editor.get", {{"editor", "window"}}).at("controllerSelection") ==
				Json::array({{{"part", f.part}, {"controller", reset}}});
		}));
	CHECK_FALSE(f.shown("#controller-articulation-menu"));
	// Its arrow, beside it, opens the menu.
	const std::string shownArrow = inLane(" .articulation-item.reset.selected .articulation-menu-arrow");
	REQUIRE(f.app.waitUntil([&] { return f.shown(shownArrow); }));
	f.click(of(shownArrow));
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#controller-articulation-menu"); }));
}

TEST_CASE("the list editor's Attributes cells open the menu for the row clicked, and not while edited", "[ui]")
{
	// #1688, reference manual p. 1291.
	Editor f("list");
	const auto cell = [](uint64_t note)
	{ return ".list-editor-rows .list-row[note=\"" + std::to_string(note) + "\"] textdisplay[field=attributes]"; };
	const std::string menu = "#list-articulations-menu";
	const std::string staccato = menu + " menuitem[articulation=Staccato]";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(cell(f.notes[1])).empty(); }));
	f.click(of(cell(f.notes[2])));
	REQUIRE(f.app.waitUntil([&] { return f.shown(staccato); }));
	// A click on another row's cell, above the menu, opens it for that row, under it.
	f.click(of(cell(f.notes[0])));
	REQUIRE(f.app.waitUntil([&] { return f.shown(staccato); }));
	CHECK(std::abs(f.box(menu).at("y").get<double>() -
			  (f.box(cell(f.notes[0])).at("y").get<double>() + f.box(cell(f.notes[0])).at("height").get<double>())) <=
		1.0);
	f.click(of(staccato));
	REQUIRE(f.app.waitUntil([&f] { return f.articulations(f.notes[0]) == Json{"Staccato"}; }));
	CHECK(f.articulations(f.notes[2]).empty());

	// A second click on the same cell closes the menu, also after the rows rendered anew while it was open (#1799).
	f.click(of(cell(f.notes[2])));
	REQUIRE(f.app.waitUntil([&] { return f.shown(staccato); }));
	f.app.call("note.add",
		{{"part", f.part},
			{"notes", {{{"position", 12 * g_sixteenth}, {"length", g_sixteenth}, {"pitch", 62}, {"velocity", 0.5}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".list-editor-rows .list-row[note]").size() == 4; }));
	CHECK(f.shown(staccato));
	f.click(of(cell(f.notes[2])));
	REQUIRE(f.app.waitUntil([&] { return !f.shown(menu); }));

	// While its text is edited, clicks into it don't open the menu.
	REQUIRE(f.app.waitUntil([&] { return !f.shown(menu); }));
	f.click(of(cell(f.notes[2])), 2);
	REQUIRE(f.app.waitUntil([&] { return !f.elements(cell(f.notes[2]) + ".editing").empty(); }));
	CHECK_FALSE(f.shown(menu));
	f.click(of(cell(f.notes[2]) + ".editing"));
	f.click(of(cell(f.notes[2]) + ".editing"));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(f.shown(menu));
}

TEST_CASE("the event colors menu's Sound Slot colors the notes by the slot they play", "[ui]")
{
	// Reference manual pp. 1134, 1269: each note in the color of the sound slot it plays, the theme's for a slot
	// without one.
	Editor f;
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 8 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", f.notes[0]}, {"articulations", {"Staccato"}}}}}});
	const auto color = [&f](uint64_t note)
	{
		const Json found = f.elements(".key-note[note=\"" + std::to_string(note) + "\"]");
		return found.empty() ? std::string("none") : found.at(0).at("attributes").value("color", std::string());
	};
	REQUIRE(f.app.waitUntil([&f] { return f.slot(f.notes[0]) == "Staccato" && f.slot(f.notes[2]) == "Pizzicato"; }));
	CHECK(color(f.notes[1]) != "#2040a0"); // at first in its velocity's color
	f.click(of("#key-event-colors"));
	f.click(of("#key-event-colors-menu menuitem[event-colors=soundSlot]"));
	REQUIRE(f.app.waitUntil([&] { return color(f.notes[1]) == "#2040a0"; }));
	CHECK(color(f.notes[2]) == "#c04020");
	CHECK(color(f.notes[0]).empty());
	// The slot follows the note's articulations.
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", f.notes[0]}, {"articulations", Json::array()}}}}});
	REQUIRE(f.app.waitUntil([&] { return color(f.notes[0]) == "#2040a0"; }));
}

TEST_CASE("the list editor's Sound Slot colors the notes by the slot they play, not the controller events", "[ui]")
{
	// Reference manual pp. 1134, 1249: each note in the color of the sound slot it plays, the theme's for a slot
	// without one; controller events keep the style sheets' look.
	Editor f("list");
	const uint64_t pizzicato =
		f.app
			.call("controller.add",
				{{"part", f.part},
					{"controllers",
						{{{"position", 8 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}})
			.at("controllers")
			.at(0)
			.at("id")
			.get<uint64_t>();
	const uint64_t volume =
		f.app
			.call("controller.add",
				{{"part", f.part}, {"controllers", {{{"position", 2 * g_sixteenth}, {"number", 7}, {"value", 0.5}}}}})
			.at("controllers")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", f.notes[0]}, {"articulations", {"Staccato"}}}}}});
	const auto color = [&f](const char* kind, uint64_t id)
	{
		const Json found = f.elements(
			std::string(".list-editor-rows .list-row[") + kind + "=\"" + std::to_string(id) + "\"] .list-event");
		return found.empty() ? std::string("none")
							 : found.at(0).value("attributes", Json::object()).value("color", std::string());
	};
	REQUIRE(f.app.waitUntil([&] { return color("controller", volume) != "none"; }));
	f.click(of("#list-event-colors"));
	f.click(of("#list-event-colors-menu menuitem[event-colors=soundSlot]"));
	REQUIRE(f.app.waitUntil([&] { return color("note", f.notes[1]) == "#2040a0"; }));
	CHECK(f.app.call("editor.get", {{"editor", "window"}}).at("eventColors") == "soundSlot");
	CHECK(color("note", f.notes[2]) == "#c04020");
	CHECK(color("note", f.notes[0]).empty());
	CHECK(color("controller", volume).empty());
	CHECK(color("controller", pizzicato).empty());
}

TEST_CASE("the articulation map setup has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 768}, true);
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t track =
		app.call("track.add", {{"type", "instrument"}, {"name", "Strings"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return display.project().value("tracks", Json::array()).size() == 1; }));
	const uint64_t map = app.call("articulationMap.add", {{"name", "Strings"}}).at("map").at("id").get<uint64_t>();
	app.call("articulationMap.set",
		{{"map", map}, {"groups", Json::array({"Bowing", "Extra"})},
			{"articulations",
				Json::array({{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}},
					{{"name", "Legato"}, {"type", "attribute"}, {"group", 1}}})},
			{"slots",
				Json::array({{{"name", "Pizz"}, {"articulations", Json::array({"Pizzicato"})}, {"trigger", 37},
								 {"outputs", Json::array({{{"status", "note"}, {"data1", 24}, {"data2", 100}}})}},
					{{"name", "Addon"}, {"articulations", Json::array({"Legato"})}, {"trigger", 38},
						{"addOn", true}}})},
			{"remoteTrigger", "keySwitch"}, {"latch", true}});
	app.call("track.set", {{"track", track}, {"articulationMap", map}});
	const std::vector<uint64_t> tracks = {track};
	REQUIRE(app.waitUntil(
		[&app, &tracks]
		{
			app.appUi().trackList()->select(tracks);
			return app.appUi().trackList()->selection() == tracks;
		}));
	app.keys().run("midi.articulationMapSetup", Json::object(), app.main(), nullptr);
	// The setup, its menu and its dialogs, by the file each document comes from.
	const auto shownDocument = [&app](const std::string& file) -> std::pair<ui::WindowId, std::string>
	{
		const Json windows = app.ui().windows().at("windows");
		for (const Json& window : windows)
			for (const Json& document : window.at("documents"))
				if (document.at("visible").get<bool>() &&
					std::filesystem::u8path(document.at("source").get<std::string>()).filename().u8string() == file)
					return {window.at("id").get<ui::WindowId>(), document.at("title").get<std::string>()};
		return {0, {}};
	};
	REQUIRE(app.waitUntil([&] { return shownDocument("articulation-maps.rml").first != 0; }));
	app.shell().step(std::chrono::milliseconds(0));
	const std::pair<ui::WindowId, std::string> document = shownDocument("articulation-maps.rml");
	const ui::WindowId window = document.first;
	CHECK(test::translated(document.second));
	const auto audit = [&app, window](const std::string& selector)
	{
		const Json elements = app.ui().dom(window, selector, 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(selector << ": " << elements.dump());
		CHECK(test::translatedTree(elements[0]));
	};
	const auto click = [&app, window](const std::string& selector)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	audit("#articulation-maps-dialog");
	app.ui().click(
		window, {"#articulation-slots input[kind=slot][index=2]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	audit("#articulation-maps-dialog");

	// The dialogs of the actions that have one: Add Map, Rename, Transpose All and Reassign All (pp. 1267, 1273-1274),
	// each a document of its own over the setup.
	const auto dialog = [&](const char* file, const char* dialogSelector, const char* cancel)
	{
		REQUIRE(app.waitUntil([&] { return shownDocument(file).first != 0; }));
		app.shell().step(std::chrono::milliseconds(0));
		CHECK(test::translated(shownDocument(file).second));
		audit(dialogSelector);
		click(cancel);
		REQUIRE(app.waitUntil([&] { return shownDocument(file).first == 0; }));
	};
	const auto submenu = [&]
	{
		app.ui().move(window, {"menuitem#articulation-slot-remote-trigger", 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
	};
	click("#articulation-map-add");
	dialog("articulation-add-map.rml", "#articulation-add-map-dialog", "#articulation-add-map-cancel");

	// The Sound Slot Actions menu beside the list, and the Remote Trigger submenu it holds (pp. 1272-1273).
	const auto open = [&app, window](const std::string& selector)
	{
		const Json found = app.ui().dom(window, selector, 0).at("elements");
		return !found.empty() && found[0].at("visible").get<bool>();
	};
	click("#articulation-slot-actions");
	REQUIRE(app.waitUntil([&] { return open("#articulation-slot-actions-menu"); }));
	app.shell().step(std::chrono::milliseconds(0));
	audit("#articulation-slot-actions-menu");
	submenu();
	audit("#articulation-slot-actions-menu"); // the submenu too
	click("menuitem#articulation-slot-rename");
	dialog("articulation-slot-name.rml", "#articulation-slot-name-dialog", "#articulation-slot-name-cancel");
	click("#articulation-slot-actions");
	submenu();
	click("menuitem#articulation-triggers-transpose");
	dialog("articulation-transpose-all.rml", "#articulation-transpose-dialog", "#articulation-transpose-cancel");
	click("#articulation-slot-actions");
	submenu();
	click("menuitem#articulation-triggers-reassign");
	dialog("articulation-reassign-all.rml", "#articulation-reassign-dialog", "#articulation-reassign-cancel");
	click("#articulation-slot-color");
	dialog("articulation-slot-color.rml", "#articulation-slot-color-dialog", "#articulation-slot-color-cancel");

	click("#articulation-maps-close");
	REQUIRE(app.waitUntil([&] { return shownDocument("articulation-maps.rml").first == 0; }));
}

TEST_CASE("the articulation map setup shows an articulation as text or as a symbol, sorted into categories", "[ui]")
{
	// #3381, pp. 1269, 1276-1277: an articulation shows a text of its own or one of the symbols the artwork draws,
	// which its Display says, in the articulations list, in the sound slots' articulations and in the combinations;
	// the combinations are sorted by category under a heading for each, which collapses, with Expand All and
	// Collapse All, and the search leaves out the categories without articulations of its terms.
	Fixture f;
	const Json map =
		f.app
			.call("articulationMap.add",
				{{"name", "Strings"}, {"groups", {"Technique", "Length"}},
					{"articulations",
						{{{"name", "Arco"}, {"type", "direction"}, {"group", 0}, {"category", "Bowing"}},
							{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}, {"category", "Articulation"}},
							{{"name", "Staccato"}, {"type", "attribute"}, {"group", 1}, {"display", "symbol"},
								{"symbol", "staccato"}, {"category", "Articulation"}},
							{{"name", "Tenuto"}, {"type", "attribute"}, {"group", 1}, {"category", "Length"}}}},
					{"slots", {{{"name", "Staccato"}, {"articulations", {"Staccato"}}}}}})
			.at("map");
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", map.at("id")}});
	f.click("#menu-bar button[menu=midi-menu]");
	f.click("menuitem[command=\"midi.articulationMapSetup\"]");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));

	// The Display of each articulation says whether it shows text or a symbol (p. 1277): the text to type is beside
	// the one that shows text, the list of symbols beside the one that shows a symbol, and the symbol is drawn beside
	// its name.
	REQUIRE(f.app.waitUntil(
		[&f] { return f.elements("#articulation-list select[kind=articulation][key=display]").size() == 4; }));
	CHECK(f.shown("#articulation-1-symbol-text"));
	CHECK(!f.shown("#articulation-1-symbol-choice"));
	CHECK(!f.shown("#articulation-3-symbol-text"));
	CHECK(f.shown("#articulation-3-symbol-choice"));
	const auto source = [&f](const std::string& selector)
	{
		const Json found = f.elements(selector);
		return found.empty() ? std::string() : found[0].at("attributes").value("src", std::string());
	};
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-list .articulation-symbol svg").size() == 1; }));
	CHECK(source("#articulation-list .articulation-symbol svg").find("articulation-staccato.svg") != std::string::npos);
	// The sound slots show what their articulations show (p. 1269).
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-slots .articulation-symbol svg").size() == 1; }));
	CHECK(
		source("#articulation-slots .articulation-symbol svg").find("articulation-staccato.svg") != std::string::npos);

	// Display Symbol makes the text field a list of the symbols, and the one chosen comes to the map and is drawn in
	// the list.
	const std::string display = "#articulation-list select[kind=articulation][key=display]";
	const auto first = [&f] { return f.maps().at(0).at("articulations").at(0); };
	f.click(display);
	f.app.ui().key(std::nullopt, "Down");
	f.click(display);
	REQUIRE(f.app.waitUntil([&first] { return first().value("display", std::string()) == "symbol"; }));
	REQUIRE(f.app.waitUntil(
		[&f] { return f.shown("#articulation-1-symbol-choice") && !f.shown("#articulation-1-symbol-text"); }));
	f.click("#articulation-1-symbol-choice");
	f.app.ui().key(std::nullopt, "Down");
	f.click("#articulation-1-symbol-choice");
	REQUIRE(f.app.waitUntil([&first] { return first().value("symbol", std::string()) == "staccato"; }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-list .articulation-symbol svg").size() == 2; }));

	// Display Text and Symbol again: the symbol the map had is gone, so the list of symbols shows None, not the one it
	// showed before, which choosing that again would have left as it was (p. 1277).
	f.click(display);
	f.app.ui().key(std::nullopt, "Up");
	f.click(display);
	REQUIRE(f.app.waitUntil(
		[&first]
		{
			return first().value("display", std::string()) != "symbol" &&
				first().value("symbol", std::string()).empty();
		}));
	f.click(display);
	f.app.ui().key(std::nullopt, "Down");
	f.click(display);
	REQUIRE(f.app.waitUntil([&first] { return first().value("display", std::string()) == "symbol"; }));
	const auto chosenSymbol = [&f]
	{
		const Json found = f.elements("#articulation-1-symbol-choice");
		if (found.empty())
			return std::string("no list of symbols");
		for (const Json& option : found.at(0).at("options"))
			if (option.at("selected").get<bool>())
				return option.at("value").get<std::string>();
		return std::string("nothing chosen");
	};
	CHECK(chosenSymbol().empty());
	f.click("#articulation-1-symbol-choice");
	f.app.ui().key(std::nullopt, "Down");
	f.click("#articulation-1-symbol-choice");
	REQUIRE(f.app.waitUntil([&first] { return first().value("symbol", std::string()) == "staccato"; }));

	// An articulation without a text or a symbol shows its name once, beside its fields, not a second time (p. 1277).
	CHECK(f.elements("#articulation-2-shown").at(0).value("text", std::string()).empty());

	// Other articulations typed into a slot's field take the symbols of the ones it had with them (p. 1269): Tenuto
	// shows nothing, so the symbol of the articulation the slot had goes.
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#slot-1-symbols svg").size() == 1; }));
	f.write("#articulation-slots input[kind=slot][index=\"1\"][key=articulations]", "Tenuto");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("slots").at(0).at("articulations") == Json{"Tenuto"}; }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#slot-1-symbols svg").empty(); }));

	// The combinations are sorted by category, a heading for each (p. 1276): Articulation and Bowing in the first
	// group, Articulation and Length in the second.
	const auto headings = [&f]
	{
		std::vector<std::string> names;
		for (const Json& heading : f.elements("#articulation-combinations .combination-category"))
			names.push_back(heading.value("text", std::string()));
		return names;
	};
	REQUIRE(f.app.waitUntil([&headings] { return headings().size() == 4; }));
	CHECK(headings() == std::vector<std::string>{"Articulation", "Bowing", "Articulation", "Length"});
	// The articulations of text show it, and those of a symbol draw it, which a search still finds by their names.
	const auto listed = [&f]
	{
		std::vector<std::string> names;
		for (const Json& item : f.elements("#articulation-combinations .combination"))
			names.push_back(item.value("text", std::string()));
		return names;
	};
	CHECK(listed().size() == 4);
	CHECK(listed().at(0) == "Pizzicato");
	CHECK(listed().at(3) == "Tenuto");
	CHECK(f.elements("#articulation-combinations .combination svg").size() == 2);

	// Collapse All hides the articulations under every heading, Expand All shows them again.
	f.click("#articulation-combination-collapse");
	REQUIRE(f.app.waitUntil([&f] { return !f.shown("#articulation-combinations .combination"); }));
	f.click("#articulation-combination-expand");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-combinations .combination"); }));

	// A click on a heading collapses its own category alone.
	f.click("#articulation-combinations .combination-category");
	const auto visible = [&f]
	{
		std::vector<std::string> names;
		for (const Json& item : f.elements("#articulation-combinations .combination"))
			if (item.at("visible").get<bool>())
				names.push_back(item.value("text", std::string()));
		return names;
	};
	REQUIRE(f.app.waitUntil([&visible] { return visible().size() == 3; }));
	CHECK(visible().at(2) == "Tenuto");

	// The search leaves out the categories without articulations of its terms: the heading of Tenuto's alone stays.
	f.write("#articulation-combination-search", "tenuto");
	const auto shownHeadings = [&f]
	{
		std::vector<std::string> names;
		for (const Json& heading : f.elements("#articulation-combinations .combination-category"))
			if (heading.at("visible").get<bool>())
				names.push_back(heading.value("text", std::string()));
		return names;
	};
	REQUIRE(f.app.waitUntil([&shownHeadings] { return shownHeadings().size() == 1; }));
	CHECK(shownHeadings() == std::vector<std::string>{"Length"});
}

TEST_CASE("the articulation map setup adds custom articulations with their display, type and category", "[ui]")
{
	// #3381, pp. 1276-1278: Add Custom Articulation opens a pane for an articulation of the user's own, with its name,
	// its display and what it shows, its type and its category, which adds it to the map and to the combinations.
	Fixture f;
	const Json map = f.app.call("articulationMap.add", {{"name", "Strings"}, {"groups", {"Technique"}}}).at("map");
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", map.at("id")}});
	f.click("#menu-bar button[menu=midi-menu]");
	f.click("menuitem[command=\"midi.articulationMapSetup\"]");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-combinations .combination").empty(); }));

	// The pane is hidden until its button shows it.
	CHECK(!f.shown("#custom-articulation"));
	f.click("#articulation-custom-toggle");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#custom-articulation"); }));

	// An articulation needs a name, which the pane says.
	f.click("#custom-articulation-add");
	REQUIRE(f.app.waitUntil([&f] { return f.message() == "An articulation needs a name."; }));
	CHECK(f.maps().at(0).at("articulations").empty());

	// A name, the type Attribute, the category and the symbol it shows.
	f.type("#custom-articulation-name", "Sul tasto");
	f.click("#custom-articulation-type");
	f.app.ui().key(std::nullopt, "Down");
	f.click("#custom-articulation-type");
	f.type("#custom-articulation-category", "Technique");
	f.click("#custom-articulation-display");
	f.app.ui().key(std::nullopt, "Down");
	f.click("#custom-articulation-display");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#custom-articulation-shown select"); }));
	f.click("#custom-articulation-shown select");
	f.app.ui().key(std::nullopt, "Down");
	f.click("#custom-articulation-shown select");
	f.click("#custom-articulation-add");
	const auto articulation = [&f] { return f.maps().at(0).at("articulations").at(0); };
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("articulations").size() == 1; }));
	CHECK(articulation().at("name") == "Sul tasto");
	CHECK(articulation().at("type") == "attribute");
	CHECK(articulation().at("group") == 0);
	CHECK(articulation().at("display") == "symbol");
	CHECK(articulation().at("symbol") == "staccato");
	CHECK(articulation().at("category") == "Technique");

	// The pane is hidden again, and the new articulation is in the combinations under its category and in the
	// articulations list.
	REQUIRE(f.app.waitUntil([&f] { return !f.shown("#custom-articulation"); }));
	REQUIRE(f.app.waitUntil([&f] { return !f.elements("#articulation-combinations .combinations").empty(); }));
	CHECK(f.elements("#articulation-combinations .combination-category").at(0).value("text", std::string()) ==
		"Technique");
	REQUIRE(f.app.waitUntil([&f] { return !f.elements("#articulation-list .articulation-symbol svg").empty(); }));

	// Two articulations checked for a sound slot stay checked when Add Articulation of the custom pane adds one: the
	// combinations show what the picked slot has, and a change of the map shows them again (p. 1281).
	f.app.call("articulationMap.set",
		{{"map", map.at("id")},
			{"articulations",
				{{{"name", "Sul tasto"}, {"type", "attribute"}, {"group", 0}, {"category", "Technique"}},
					{{"name", "Flautando"}, {"type", "attribute"}, {"group", 0}, {"category", "Technique"}}}}});
	const auto combination = [&f](const std::string& name)
	{
		const Json found = f.elements("#articulation-combinations .combination input[articulation=\"" + name + "\"]");
		return !found.empty() && found.at(0).at("attributes").contains("checked");
	};
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-combinations .combination").size() == 2; }));
	f.click("#articulation-combinations .combination input[articulation=\"Sul tasto\"]");
	f.click("#articulation-combinations .combination input[articulation=\"Flautando\"]");
	REQUIRE(combination("Sul tasto"));
	REQUIRE(combination("Flautando"));
	f.click("#articulation-custom-toggle");
	f.type("#custom-articulation-name", "Col legno");
	f.click("#custom-articulation-add");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("articulations").size() == 3; }));
	REQUIRE(f.app.waitUntil([&f] { return f.elements("#articulation-combinations .combination").size() == 3; }));
	CHECK(combination("Sul tasto"));
	CHECK(combination("Flautando"));
	CHECK(!combination("Col legno"));
}

TEST_CASE("the custom articulation pane names its playback technique, its alias and its fallback", "[ui]")
{
	// #3381, pp. 1277-1278: the Advanced section of the custom articulation pane says what the articulation means
	// musically (its playback technique), another articulation of the map whose sound mapping applies to it as well
	// (its alias) and the technique that plays it where the map has nothing for its own (its fallback). The
	// techniques to choose from are the common ones the engine ships and those the project has, each with its
	// readable name; the articulations of the map are the aliases to choose among.
	Fixture f;
	const Json map =
		f.app
			.call("articulationMap.add",
				{{"name", "Strings"}, {"groups", {"Technique"}},
					{"articulations", {{{"name", "Arco"}, {"playbackTechnique", "arco"}}, {{"name", "Pizzicato"}}}}})
			.at("map");
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", map.at("id")}});
	f.click("#menu-bar button[menu=midi-menu]");
	f.click("menuitem[command=\"midi.articulationMapSetup\"]");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#articulation-maps-dialog"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click("#articulation-custom-toggle");
	REQUIRE(f.app.waitUntil([&f] { return f.shown("#custom-articulation"); }));

	// A drop-down list's options aren't DOM children of it; the automation API lists them as its options.
	const auto options = [&f](const std::string& list)
	{
		std::vector<std::string> names;
		const Json found = f.elements("#" + list);
		for (const Json& option : found.empty() ? Json::array() : found.at(0).value("options", Json::array()))
			names.push_back(option.value("value", std::string()));
		return names;
	};
	// The techniques the engine ships, in the order their readable names have, then none (p. 1277). The project's
	// own technique, "Pizzicato", which its articulation's name stands for since it has none, is one of them.
	const std::vector<std::string> techniques = {"", "accent", "arco", "colLegno", "downBow", "fermata",
		"flutterTongue", "glissando", "harmonic", "legato", "lipTrill", "marcato", "mordent", "mute", "open",
		"pizzicato", "portamento", "slap", "spiccato", "staccatissimo", "staccato", "stopped", "sulPonticello",
		"sulTasto", "tenuto", "tremolo", "trill", "turn", "upBow", "vibrato"};
	REQUIRE(f.app.waitUntil([&f] { return !f.elements("#custom-articulation-technique-choose").empty(); }));
	REQUIRE(options("custom-articulation-technique-choose") == techniques);
	REQUIRE(options("custom-articulation-fallback-choose") == techniques);
	REQUIRE(options("custom-articulation-alias-choose") == std::vector<std::string>{"", "Arco", "Pizzicato"});
	// Each shows the name it is read as, not its id.
	const Json listed = f.elements("#custom-articulation-technique-choose").at(0).value("options", Json::array());
	CHECK(listed.at(1).value("text", std::string()) == "Accent");
	CHECK(listed.at(15).value("text", std::string()) == "Pizzicato");

	// A technique chosen there is the pane's, an articulation of the map its alias, and a technique its fallback.
	const auto value = [&f](const std::string& selector)
	{
		const Json found = f.elements(selector);
		return found.empty() ? std::string() : found.at(0).at("attributes").value("value", std::string());
	};
	const auto choose = [&f](const std::string& list)
	{
		f.click("#" + list);
		f.app.ui().key(std::nullopt, "Down");
		f.click("#" + list);
	};
	choose("custom-articulation-technique-choose");
	REQUIRE(f.app.waitUntil([&value] { return value("#custom-articulation-technique") == "accent"; }));
	choose("custom-articulation-technique-choose");
	REQUIRE(f.app.waitUntil([&value] { return value("#custom-articulation-technique") == "arco"; }));
	choose("custom-articulation-alias-choose");
	choose("custom-articulation-fallback-choose");
	f.type("#custom-articulation-name", "Sul tasto");
	f.click("#custom-articulation-add");
	REQUIRE(f.app.waitUntil([&f] { return f.maps().at(0).at("articulations").size() == 3; }));
	const Json added = f.maps().at(0).at("articulations").at(2);
	CHECK(added.at("name") == "Sul tasto");
	CHECK(added.at("playbackTechnique") == "arco");
	CHECK(added.at("alias") == "Arco");
	CHECK(added.at("fallback") == "accent");

	// The pane has nothing of the articulation it added again.
	REQUIRE(f.app.waitUntil([&value] { return value("#custom-articulation-technique").empty(); }));
}
