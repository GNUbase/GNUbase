// SPDX-License-Identifier: GPL-3.0-or-later
// The presets browser of the rule editors (#3375, docs/features/midi-rules.md and project-rules.md, reference manual
// pp. 1394-1395, 1406-1408 and 1425): the rule presets as a tree of categories, the search, Expand All and Collapse
// All, Show User Presets Location, and the Apply Preset menus that run a preset without opening the rule editor. Driven
// with ui::Automation as MCP's UI tools drive them.
#include "engine/time/tempomap.h"
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/markers.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;

	// A MIDI track with a one-bar part of the notes C3, E3 and G3, in the project window.
	struct Fixture
	{
		explicit Fixture(bool pseudoLocalized = false)
			: app{{1024, 700}, pseudoLocalized}, display(app.appUi().showProject())
		{
			track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
			part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * g_quarter}})
					   .at("part")
					   .at("id")
					   .get<uint64_t>();
			Json items = Json::array();
			for (const int pitch : {60, 64, 67})
				items.push_back({{"position", (pitch - 60) * g_quarter / 4}, {"length", g_quarter / 2},
					{"pitch", pitch}, {"velocity", 0.5}});
			app.call("note.add", {{"part", part}, {"notes", items}});
			REQUIRE(app.waitUntil([this] { return !display.project().value("midiParts", Json::array()).empty(); }));
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }

		bool shown(const std::string& selector)
		{
			const Json found = elements(selector);
			return !found.empty() && found[0].at("visible").get<bool>();
		}

		std::string text(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.empty() ? std::string() : found[0].value("text", std::string());
		}

		void click(const std::string& selector)
		{
			INFO(selector);
			REQUIRE(app.waitUntil([&] { return shown(selector); }));
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void doubleClick(const std::string& selector)
		{
			INFO(selector);
			REQUIRE(app.waitUntil([&] { return shown(selector); }));
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		// A double click at a point in the main window's pixels, as on a list's scroll bar or its empty space.
		void doubleClick(const ui::Point at)
		{
			app.ui().click(std::nullopt, {"", 0, at}, ui::MouseButton::Left, 2, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void write(const std::string& selector, const std::string& value)
		{
			click(selector);
			app.ui().key(std::nullopt, "Ctrl+A");
			app.ui().text(std::nullopt, value);
			app.ui().key(std::nullopt, "Return");
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Opens a command of the menu bar.
		void open(const std::string& menu, const std::string& command, const char* document)
		{
			click("#menu-bar button[menu=" + menu + "]");
			click("menuitem[command=\"" + command + "\"]");
			REQUIRE(app.waitUntil([this, document] { return shown(document); }));
			app.shell().step(std::chrono::milliseconds(0)); // its Lua fills it when it shows
		}

		// The presets browser's rows, in the order they show, as their values: a list item's value is its value
		// attribute, not a form control's value. The tree holds every row and the list hides those under a collapsed
		// folder itself, so only the visible ones count.
		std::vector<std::string> rows()
		{
			std::vector<std::string> values;
			for (const Json& row : elements("#preset-browser-tree listitem"))
				if (row.at("visible").get<bool>())
					values.push_back(row.value("attributes", Json::object()).value("value", std::string()));
			return values;
		}

		bool offers(const std::string& value)
		{
			const std::vector<std::string> all = rows();
			return std::find(all.begin(), all.end(), value) != all.end();
		}

		// The row of a folder or a root, by its value, and the arrow that opens and closes it.
		static std::string rowOf(const std::string& value) { return "listitem[value=\"" + value + "\"]"; }
		static std::string toggleOf(const std::string& value) { return rowOf(value) + " .tree-toggle"; }

		std::string attribute(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			return found.empty() ? std::string()
								 : found[0].value("attributes", Json::object()).value(name, std::string());
		}

		bool hasAttribute(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			return !found.empty() && found[0].value("attributes", Json::object()).contains(name);
		}

		bool focused(const std::string& selector)
		{
			const Json found = elements(selector);
			return !found.empty() && found[0].dump().find("\"focus\"") != std::string::npos;
		}

		// The keys' focus on a control that a click would also press, as Cancel: Tab or Shift+Tab reach it.
		void focusByTab(const std::string& selector)
		{
			for (const char* key : {"Tab", "Shift+Tab"})
				for (int press = 0; press < 16 && !focused(selector); ++press)
				{
					app.ui().key(std::nullopt, key);
					app.shell().step(std::chrono::milliseconds(0));
				}
			REQUIRE(focused(selector));
		}

		// The keys' focus on a control, as the user reaches it: a click, which a text field takes, and otherwise Tab
		// or Shift+Tab from the control that has it.
		void focusOn(const std::string& selector)
		{
			const auto step = [this] { app.shell().step(std::chrono::milliseconds(0)); };
			for (int click = 0; click < 2 && !focused(selector); ++click)
			{
				app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
				step();
			}
			for (const char* key : {"Tab", "Shift+Tab"})
				for (int press = 0; press < 16 && !focused(selector); ++press)
				{
					app.ui().key(std::nullopt, key);
					step();
				}
			REQUIRE(focused(selector));
		}

		// Expand All, once the tree shows its roots: the browser's Lua fills the tree when it shows, so a click
		// before that finds no rows to expand.
		void expand()
		{
			REQUIRE(app.waitUntil([this] { return !rows().empty(); }));
			click("#preset-browser-expand");
		}

		std::vector<int> pitches()
		{
			std::vector<int> found;
			const Json project = app.call("project.get");
			for (const Json& each : project.at("midiParts"))
				for (const Json& note : each.at("notes"))
					found.push_back(note.at("pitch").get<int>());
			std::sort(found.begin(), found.end());
			return found;
		}

		test::UiApp app;
		ui::EventDisplay& display;
		uint64_t track = 0;
		uint64_t part = 0;
	};
}

TEST_CASE("the presets browser shows the presets in folders, narrows them by a search and hands one to the rule editor",
	"[ui]")
{
	Fixture f;
	f.display.select({f.part});

	// The MIDI rule editor's Preset field opens the browser, which starts with the two roots collapsed.
	f.open("midi-menu", "midi.ruleEditor", "#rule-editor");
	f.click("#rule-editor-preset");
	REQUIRE(f.app.waitUntil([&] { return f.shown("#preset-browser"); }));
	f.app.shell().step(std::chrono::milliseconds(0)); // its Lua fills it when it shows
	CHECK(f.offers("root:factory"));
	CHECK(!f.offers("preset:Transform/Octave up"));

	// Expand All shows every folder and preset: a preset's category is its folder, and the row shows its own name.
	f.expand();
	CHECK(f.app.waitUntil([&] { return f.offers("preset:Transform/Octave up"); }));
	CHECK(f.offers("folder:factory:Transform"));
	CHECK(f.offers("preset:Delete/Short notes"));

	// Collapse All hides them again.
	f.click("#preset-browser-collapse");
	CHECK(f.app.waitUntil([&] { return !f.offers("preset:Transform/Octave up"); }));
	CHECK(f.offers("root:factory"));

	// The search narrows the tree to the presets whose name or category holds the text.
	f.write("#preset-browser-search", "octave");
	CHECK(f.app.waitUntil([&] { return f.offers("preset:Transform/Octave up"); }));
	CHECK(!f.offers("preset:Delete/Short notes"));
	CHECK(!f.offers("folder:factory:Delete"));
	// A category finds what is in it.
	f.write("#preset-browser-search", "Delete");
	CHECK(f.app.waitUntil([&] { return f.offers("preset:Delete/Short notes"); }));
	f.write("#preset-browser-search", "nothing is called that");
	CHECK(f.app.waitUntil([&] { return !f.offers("root:factory") && f.rows().empty(); }));
	f.write("#preset-browser-search", "");

	// The preset chosen comes into the rule editor's field with its rules, and Apply changes the notes.
	REQUIRE(f.app.waitUntil([&] { return f.offers("root:factory"); }));
	f.expand();
	REQUIRE(f.app.waitUntil([&] { return f.offers("preset:Transform/Octave up"); }));
	f.click("listitem[value=\"preset:Transform/Octave up\"]");
	f.click("#preset-browser-ok");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#preset-browser").empty(); }));
	CHECK(f.text("#rule-editor-preset") == "Transform/Octave up");
	CHECK(f.text("#rule-editor-modified").empty());
	CHECK(f.shown("#rule-editor-filter-1-target"));
	f.click("#rule-editor-apply");
	CHECK(f.app.waitUntil([&] { return f.elements("#rule-editor").empty(); }));
	CHECK(f.app.waitUntil([&] { return f.pitches() == std::vector<int>{72, 76, 79}; }));
}

TEST_CASE("the presets browser shows the user's presets in their folders and opens the folder they are kept in", "[ui]")
{
	Fixture f;
	f.display.select({f.part});
	f.app.call("midiRules.savePreset",
		{{"name", "Mine/Slow"},
			{"rules",
				{{"filters", Json::array({{{"target", "mainValue"}, {"condition", "less"}, {"parameter1", 60}}})},
					{"function", "delete"}}}});

	f.open("midi-menu", "midi.ruleEditor", "#rule-editor");
	f.click("#rule-editor-preset");
	REQUIRE(f.app.waitUntil([&] { return f.shown("#preset-browser"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.expand();
	// The name's folder comes before the preset, under the user's presets.
	REQUIRE(f.app.waitUntil([&] { return f.offers("preset:Mine/Slow"); }));
	CHECK(f.offers("root:user"));
	CHECK(f.offers("folder:user:Mine"));
	const std::vector<std::string> rows = f.rows();
	CHECK(std::find(rows.begin(), rows.end(), "preset:Mine/Slow") != rows.end());

	// Show User Presets Location opens the settings folder that holds the user's presets.
	std::vector<std::filesystem::path> opened;
	f.app.appUi().openExternallyWith([&opened](const std::filesystem::path& path, bool) { opened.push_back(path); });
	const std::string file = f.app.call("midiRules.presets").at("file").get<std::string>();
	REQUIRE(!file.empty());
	f.click("#preset-browser-location");
	CHECK(f.app.waitUntil([&] { return !opened.empty(); }));
	CHECK(opened.front() == std::filesystem::u8path(file).parent_path());
	f.click("#preset-browser-cancel");
	CHECK(f.app.waitUntil([&] { return f.elements("#preset-browser").empty(); }));
	f.click("#rule-editor-cancel");
}

TEST_CASE("a click on a folder's arrow opens and closes it, the tree holding every row", "[ui]")
{
	Fixture f;
	f.display.select({f.part});

	f.open("midi-menu", "midi.ruleEditor", "#rule-editor");
	f.click("#rule-editor-preset");
	REQUIRE(f.app.waitUntil([&] { return f.shown("#preset-browser"); }));
	f.app.shell().step(std::chrono::milliseconds(0));

	// Both roots start closed, with an arrow that opens them, although their folders and presets are in the tree.
	CHECK(f.offers("root:factory"));
	CHECK(f.shown(Fixture::toggleOf("root:factory")));
	CHECK(!f.offers("folder:factory:Transform"));
	f.click(Fixture::toggleOf("root:factory"));
	REQUIRE(f.app.waitUntil([&] { return f.offers("folder:factory:Delete"); }));
	CHECK(!f.offers("preset:Delete/Short notes"));
	// A folder opens by its arrow too, and the presets in it show.
	f.click(Fixture::toggleOf("folder:factory:Delete"));
	REQUIRE(f.app.waitUntil([&] { return f.offers("preset:Delete/Short notes"); }));
	// The root closes again, the presets under it going with it, and its arrow stays for opening it anew.
	f.click(Fixture::toggleOf("root:factory"));
	REQUIRE(
		f.app.waitUntil([&] { return !f.offers("preset:Delete/Short notes") && !f.offers("folder:factory:Delete"); }));
	CHECK(f.shown(Fixture::toggleOf("root:factory")));
	f.click("#preset-browser-cancel");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#preset-browser").empty(); }));
	f.click("#rule-editor-cancel");
}

TEST_CASE("the presets browser runs a preset only for OK, and only while the tree shows it", "[ui]")
{
	Fixture f;
	f.display.select({f.part});

	f.open("midi-menu", "midi.applyRulePreset", "#preset-browser");
	f.expand();
	REQUIRE(f.app.waitUntil([&] { return f.offers("preset:Delete/Short notes"); }));
	f.click(Fixture::rowOf("preset:Delete/Short notes"));

	// A space goes where the focus is, not to a handler of the dialog's: it stays in the tree and the notes stay as
	// they are, where a space used to run the preset and close the browser.
	f.app.ui().key(std::nullopt, "Space");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.shown("#preset-browser"));
	CHECK(f.pitches() == std::vector<int>{60, 64, 67});

	// Typed into the search field, a space searches: the field's own text, and nothing runs.
	f.focusOn("#preset-browser-search");
	f.app.ui().text(std::nullopt, " ");
	REQUIRE(f.app.waitUntil([&] { return f.attribute("#preset-browser-search", "value") == " "; }));
	CHECK(f.shown("#preset-browser"));
	CHECK(f.pitches() == std::vector<int>{60, 64, 67});

	// The search that hides the preset chosen drops it: no row is selected, OK can't run what the tree doesn't offer,
	// and nothing runs.
	f.app.ui().key(std::nullopt, "Ctrl+A");
	f.app.ui().text(std::nullopt, "octave");
	REQUIRE(f.app.waitUntil([&] { return !f.offers("preset:Delete/Short notes"); }));
	CHECK(f.attribute("#preset-browser-tree", "value").empty());
	CHECK(f.hasAttribute("#preset-browser-ok", "disabled"));
	f.click("#preset-browser-ok");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.shown("#preset-browser"));
	CHECK(f.pitches() == std::vector<int>{60, 64, 67});

	// Return on the focused Cancel cancels, the preset chosen staying unrun.
	f.focusOn("#preset-browser-search");
	f.app.ui().key(std::nullopt, "Ctrl+A");
	f.app.ui().text(std::nullopt, "Short");
	REQUIRE(f.app.waitUntil([&] { return f.offers("preset:Delete/Short notes"); }));
	f.click(Fixture::rowOf("preset:Delete/Short notes"));
	f.focusByTab("#preset-browser-cancel");
	f.app.ui().key(std::nullopt, "Return");
	CHECK(f.app.waitUntil([&] { return f.elements("#preset-browser").empty(); }));
	CHECK(f.pitches() == std::vector<int>{60, 64, 67});
}

TEST_CASE("a double click on a preset takes it as OK, and one on a folder does nothing", "[ui]")
{
	Fixture f;
	f.display.select({f.part});

	// A double click on a folder leaves the browser as it is: only a preset can be taken.
	f.open("midi-menu", "midi.ruleEditor", "#rule-editor");
	f.click("#rule-editor-preset");
	REQUIRE(f.app.waitUntil([&] { return f.shown("#preset-browser"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.expand();
	REQUIRE(f.app.waitUntil([&] { return f.offers("folder:factory:Delete"); }));
	f.doubleClick(Fixture::rowOf("folder:factory:Delete"));
	CHECK(f.shown("#preset-browser"));
	CHECK(f.hasAttribute("#preset-browser-ok", "disabled"));

	// On a preset it is OK: the rule editor's field takes it and the browser closes.
	REQUIRE(f.app.waitUntil([&] { return f.offers("preset:Transform/Octave up"); }));
	f.doubleClick(Fixture::rowOf("preset:Transform/Octave up"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#preset-browser").empty(); }));
	CHECK(f.text("#rule-editor-preset") == "Transform/Octave up");
	f.click("#rule-editor-cancel");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#rule-editor").empty(); }));

	// In the mode that applies, the double click runs the preset on what the command was opened for.
	f.open("midi-menu", "midi.applyRulePreset", "#preset-browser");
	f.expand();
	REQUIRE(f.app.waitUntil([&] { return f.offers("preset:Transform/Octave up"); }));
	f.doubleClick(Fixture::rowOf("preset:Transform/Octave up"));
	CHECK(f.app.waitUntil([&] { return f.elements("#preset-browser").empty(); }));
	CHECK(f.app.waitUntil([&] { return f.pitches() == std::vector<int>{72, 76, 79}; }));
}

// The list view scrolls itself, so a double click on its scroll bar or in the space below its rows reaches its
// ondblclick too: it takes no preset, and the browser stays as it is with the preset chosen before.
TEST_CASE("a double click in the tree's empty space takes no preset", "[ui]")
{
	Fixture f;
	f.display.select({f.part});

	f.open("midi-menu", "midi.ruleEditor", "#rule-editor");
	f.click("#rule-editor-preset");
	REQUIRE(f.app.waitUntil([&] { return f.shown("#preset-browser"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.expand();
	REQUIRE(f.app.waitUntil([&] { return f.offers("preset:Transform/Octave up"); }));
	f.click(Fixture::rowOf("preset:Transform/Octave up"));
	REQUIRE(f.app.waitUntil([&] { return !f.hasAttribute("#preset-browser-ok", "disabled"); }));

	// Collapse All leaves the root alone, so that the space below it is empty.
	f.click("#preset-browser-collapse");
	REQUIRE(f.app.waitUntil([&] { return !f.offers("preset:Transform/Octave up"); }));
	const Json root = f.elements(Fixture::rowOf("root:factory")).at(0).at("box");
	const Json tree = f.elements("#preset-browser-tree").at(0).at("box");
	const double below = root.at("y").get<double>() + root.at("height").get<double>() + 8;
	REQUIRE(below + 8 < tree.at("y").get<double>() + tree.at("height").get<double>());
	f.doubleClick(ui::Point{
		static_cast<int>(root.at("x").get<double>() + (root.at("width").get<double>() / 2)), static_cast<int>(below)});
	CHECK(f.shown("#preset-browser"));
	CHECK(f.text("#rule-editor-preset") == "No Preset");
	CHECK(f.pitches() == std::vector<int>{60, 64, 67});

	// OK still takes the preset that was chosen before.
	f.click("#preset-browser-ok");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#preset-browser").empty(); }));
	CHECK(f.text("#rule-editor-preset") == "Transform/Octave up");
}

TEST_CASE("MIDI > Apply Rule Preset and Project > Apply Project Rule Preset run the preset picked", "[ui]")
{
	Fixture f;
	f.display.select({f.part});

	// A preset whose function selects finds and changes nothing: the browser shows how many events it found and stays
	// open, as the rule editor's Apply does (p. 1408). The notes C3, E3 and G3 are above C3, all but the first.
	f.open("midi-menu", "midi.applyRulePreset", "#preset-browser");
	CHECK(f.text("#preset-browser-ok") == "Apply");
	f.expand();
	REQUIRE(f.app.waitUntil([&] { return f.offers("preset:Select/Notes above C3"); }));
	f.click(Fixture::rowOf("preset:Select/Notes above C3"));
	f.click("#preset-browser-ok");
	CHECK(f.app.waitUntil([&] { return f.text("#preset-browser-message") == "2 events found"; }));
	CHECK(f.shown("#preset-browser"));
	CHECK(f.pitches() == std::vector<int>{60, 64, 67});
	f.click("#preset-browser-cancel");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#preset-browser").empty(); }));

	// MIDI: the preset applies to the selected part, as the rule editor's Apply would.
	f.open("midi-menu", "midi.applyRulePreset", "#preset-browser");
	f.expand();
	REQUIRE(f.app.waitUntil([&] { return f.offers("preset:Transform/Octave up"); }));
	f.click("listitem[value=\"preset:Transform/Octave up\"]");
	f.click("#preset-browser-ok");
	CHECK(f.app.waitUntil([&] { return f.elements("#preset-browser").empty(); }));
	CHECK(f.app.waitUntil([&] { return f.pitches() == std::vector<int>{72, 76, 79}; }));

	// Project: a preset whose function selects selects what it finds in the project window.
	f.open("project-menu", "project.applyRulePreset", "#preset-browser");
	f.expand();
	REQUIRE(f.app.waitUntil([&] { return f.offers("preset:Select/Muted parts and events"); }));
	f.click("listitem[value=\"preset:Select/Muted parts and events\"]");
	f.click("#preset-browser-ok");
	CHECK(f.app.waitUntil([&] { return f.elements("#preset-browser").empty(); }));
	CHECK(f.app.waitUntil([&] { return f.display.selection().empty(); })); // no part is muted
}

TEST_CASE("the presets browser finds the events in the cycle marker the project window selects", "[ui]")
{
	Fixture f;
	f.display.select({f.part});
	// A cycle marker from the start of the bar to 640 ticks, which holds the notes at 0 and 480, not the one at 840.
	const uint64_t markers = f.app.call("track.add", {{"type", "marker"}}).at("track").at("id").get<uint64_t>();
	const uint64_t marker = f.app
								.call("marker.add",
									{{"type", "cycle"}, {"track", markers}, {"position", 0},
										{"end", 640 * (g_quarter / 480)}, {"name", "Verse"}})
								.at("marker")
								.at("id")
								.get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().markerLines()->markers().markers.size() == 1; }));
	// The project window selects events or markers, and the MIDI Apply Preset command needs the part: the marker comes
	// beside it (pick would clear the events), since what the browser has to pass on is the marker.
	f.app.appUi().markerLines()->setSelection({marker});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().markerLines()->selection() == std::vector<uint64_t>{marker}; }));
	f.app.call("midiRules.savePreset",
		{{"name", "Zone/In the marker"},
			{"rules",
				{{"filters", Json::array({{{"target", "position"}, {"condition", "insideSelectedMarker"}}})},
					{"function", "select"}}}});

	// The browser passes the marker as the rule editor does, so the preset finds its zone's events there too.
	f.open("midi-menu", "midi.applyRulePreset", "#preset-browser");
	f.expand();
	REQUIRE(f.app.waitUntil([&] { return f.offers("preset:Zone/In the marker"); }));
	f.click(Fixture::rowOf("preset:Zone/In the marker"));
	f.click("#preset-browser-ok");
	CHECK(f.app.waitUntil([&] { return f.text("#preset-browser-message") == "2 events found"; }));
	CHECK(f.shown("#preset-browser"));
	f.click("#preset-browser-cancel");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#preset-browser").empty(); }));
}

TEST_CASE(
	"the presets browser has no untranslated text in pseudo mode, and the input transformer keeps its presets", "[ui]")
{
	Fixture f{true};
	f.display.select({f.part});

	f.open("midi-menu", "midi.ruleEditor", "#rule-editor");
	f.click("#rule-editor-preset");
	REQUIRE(f.app.waitUntil([&] { return f.shown("#preset-browser"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.expand();
	REQUIRE(f.app.waitUntil([&] { return f.offers("preset:Transform/Octave up"); }));
	const Json found = f.app.ui().dom(std::nullopt, "#preset-browser", 32).at("elements");
	REQUIRE(found.size() == 1);
	INFO(found.dump());
	CHECK(test::translatedTree(found[0]));
	f.click("#preset-browser-cancel");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#preset-browser").empty(); }));
	f.click("#rule-editor-cancel");

	// An input transformer's browser leaves out the presets it can't apply (#969), a property line among them: live
	// events are in no part, so they have no property.
	f.app.call("midiRules.savePreset",
		{{"name", "Mine/Muted"},
			{"rules",
				{{"filters",
					 Json::array({{{"target", "property"}, {"condition", "propertyIsSet"}, {"parameter1", "isMuted"},
						 {"parameter2", 0}}})},
					{"function", "delete"}}}});
	f.open("project-menu", "project.inputTransformer", "#rule-editor");
	f.click("#rule-editor-preset");
	REQUIRE(f.app.waitUntil([&] { return f.shown("#preset-browser"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.expand();
	REQUIRE(f.app.waitUntil([&] { return f.offers("preset:Transform/Octave up"); }));
	CHECK(f.offers("preset:Input/Sustain pedal to bass drum"));
	CHECK(!f.offers("preset:Select/Notes above C3"));
	CHECK(!f.offers("preset:Delete/Short notes"));
	CHECK(!f.offers("preset:Mine/Muted"));
	f.click("#preset-browser-cancel");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#preset-browser").empty(); }));
	f.click("#rule-editor-cancel");
}
