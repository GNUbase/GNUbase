// SPDX-License-Identifier: GPL-3.0-or-later
// The rule editor and the project input transformer in the app (#178, docs/features/midi-rules.md), driven with
// ui::Automation as MCP's UI tools drive it. tests/logical_tests.cpp checks the rules themselves.
#include "engine/time/tempomap.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/keycommands.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;

	// A MIDI track with a one-bar part and the notes C3, E3 and G3, each an 1/8 long, in the project window.
	struct Fixture
	{
		Fixture() : display(app.appUi().showProject())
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

		// Whether a drop-down list offers an option.
		bool offers(const std::string& selector, const std::string& value) { return optionIndex(selector, value) >= 0; }
		// The index of a drop-down list's option, -1 if it has none with that value.
		int optionIndex(const std::string& selector, const std::string& value)
		{
			const Json options = test::selectOptions(app, selector);
			for (size_t i = 0; i < options.size(); ++i)
				if (options[i].at("value") == value)
					return static_cast<int>(i);
			return -1;
		}
		std::string value(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.empty() ? std::string() : found[0].value("value", std::string());
		}

		void click(const std::string& selector)
		{
			INFO(selector);
			REQUIRE(app.waitUntil([&] { return shown(selector); }));
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void write(const std::string& selector, const std::string& value)
		{
			click(selector);
			app.ui().key(std::nullopt, "Ctrl+A");
			app.ui().text(std::nullopt, value);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Opens a drop-down list, moves the selection that many options down (up if negative) with the arrow keys, and
		// closes it.
		void choose(const std::string& select, int down)
		{
			click(select);
			for (int i = 0; i < std::abs(down); ++i)
				app.ui().key(std::nullopt, down > 0 ? "Down" : "Up");
			click(select);
		}

		// Opens the dialog from a menu of the menu bar.
		void open(const std::string& menu, const std::string& command, const std::string& title)
		{
			click("#menu-bar button[menu=" + menu + "]");
			click("menuitem[command=\"" + command + "\"]");
			REQUIRE(app.waitUntil([this] { return shown("#rule-editor"); }));
			app.shell().step(std::chrono::milliseconds(0)); // its Lua fills it when it shows
			CHECK(text("#rule-editor-title") == title);
		}

		void apply()
		{
			click("#rule-editor-apply");
			CHECK(app.waitUntil([this] { return elements("#rule-editor").empty(); }));
		}

		// Chooses a preset in the presets browser, which the Preset field opens (#3375): the search narrows its tree
		// to the preset, whose row the browser then shows.
		void preset(const std::string& name)
		{
			click("#rule-editor-preset");
			REQUIRE(app.waitUntil([this] { return shown("#preset-browser"); }));
			app.shell().step(std::chrono::milliseconds(0)); // its Lua fills it when it shows
			write("#preset-browser-search", name);
			app.ui().key(std::nullopt, "Return");
			app.shell().step(std::chrono::milliseconds(0));
			click("listitem[value=\"preset:" + name + "\"]");
			click("#preset-browser-ok");
			REQUIRE(app.waitUntil([this] { return elements("#preset-browser").empty(); }));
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

		bool are(const std::vector<int>& expected)
		{
			return app.waitUntil([&] { return pitches() == expected; });
		}

		// The presets that the browser the dialog's Preset field opens lists, after Expand All: the names of its preset
		// rows.
		std::vector<std::string> listed()
		{
			click("#rule-editor-preset");
			REQUIRE(app.waitUntil([this] { return shown("#preset-browser"); }));
			// Its Lua fills the tree when the browser shows, so Expand All waits for the roots.
			REQUIRE(app.waitUntil([this] { return !elements("#preset-browser-tree listitem").empty(); }));
			click("#preset-browser-expand");
			std::vector<std::string> names;
			for (const Json& row : elements("#preset-browser-tree listitem"))
			{
				// A list item's value is its value attribute, not a form control's value.
				const std::string value = row.value("attributes", Json::object()).value("value", std::string());
				if (value.rfind("preset:", 0) == 0)
					names.push_back(value.substr(7));
			}
			click("#preset-browser-cancel");
			REQUIRE(app.waitUntil([this] { return elements("#preset-browser").empty(); }));
			return names;
		}

		// The preset's place in the engine's library, numbered from one, so that zero means it isn't there.
		int presetIndex(const std::string& name)
		{
			const Json presets = app.call("midiRules.presets").at("presets");
			for (size_t i = 0; i < presets.size(); ++i)
				if (presets[i].at("name") == name)
					return static_cast<int>(i) + 1;
			return 0;
		}

		// The input transformer of the fixture's track, as project.get has it.
		Json trackTransformer()
		{
			const Json project = app.call("project.get");
			uint64_t channel = 0;
			for (const Json& each : project.at("tracks"))
				if (each.at("id") == track)
					channel = each.at("channel").get<uint64_t>();
			for (const Json& each : project.at("channels"))
				if (each.at("id") == channel)
					return each.at("inputTransformer");
			return {};
		}

		test::UiApp app{{1024, 720}};
		ui::EventDisplay& display;
		uint64_t track = 0;
		uint64_t part = 0;
	};
}

TEST_CASE("MIDI > Rule Editor applies presets and lines to the selected parts", "[ui]")
{
	Fixture f;
	CHECK(!f.app.keys().canRun("midi.ruleEditor", f.app.main(), nullptr));
	f.display.select({f.part});

	// A factory preset.
	f.open("midi-menu", "midi.ruleEditor", "Rule Editor");
	f.preset("Transform/Octave up");
	CHECK(f.shown("#rule-editor-filter-1-target"));
	f.apply();
	CHECK(f.are({72, 76, 79}));

	// Lines put together in the dialog: notes above C4 (72) a semitone down.
	f.open("midi-menu", "midi.ruleEditor", "Rule Editor");
	f.click("#rule-editor-insert-filter");
	f.click("#rule-editor-insert-filter");
	CHECK(f.offers("#rule-editor-filter-2-target", "position"));
	f.choose("#rule-editor-filter-2-target", -3);   // subtype
	f.choose("#rule-editor-filter-2-condition", 2); // bigger
	f.write("#rule-editor-filter-2-p1", "72");
	f.click("#rule-editor-insert-action");
	f.click("#rule-editor-insert-action");
	f.click("#rule-editor-remove-action"); // the last line, as none is picked
	CHECK(f.elements("#rule-editor-action-2-target").empty());
	f.write("#rule-editor-action-1-p1", "-1");
	f.apply();
	CHECK(f.are({72, 75, 78}));

	// Select finds without changing; a value that isn't a number keeps the dialog open with a message.
	f.open("midi-menu", "midi.ruleEditor", "Rule Editor");
	f.preset("Select/Notes above C3");
	f.click("#rule-editor-apply");
	CHECK(f.app.waitUntil([&] { return f.text("#rule-editor-message") == "3 events found"; }));
	f.click("#rule-editor-insert-action");
	f.write("#rule-editor-action-1-p1", "lots");
	f.click("#rule-editor-apply");
	CHECK(
		f.app.waitUntil([&] { return f.text("#rule-editor-message").find("must be a number") != std::string::npos; }));

	// Save Preset keeps what the dialog shows as one of the user's presets. An asterisk after the preset says that the
	// lines differ from it (#966).
	f.preset("Delete/Soft notes");
	CHECK(f.text("#rule-editor-modified").empty());
	const std::string value = f.elements("#rule-editor-filter-2-p1").at(0).at("value").get<std::string>();
	f.write("#rule-editor-filter-2-p1", "30");
	CHECK(f.app.waitUntil([&] { return f.text("#rule-editor-modified") == "*"; }));
	f.write("#rule-editor-filter-2-p1", value);
	CHECK(f.app.waitUntil([&] { return f.text("#rule-editor-modified").empty(); }));
	f.click("#rule-editor-insert-action");
	CHECK(f.text("#rule-editor-modified") == "*");
	f.click("#rule-editor-remove-action");
	f.write("#rule-editor-name", "Soft ones");
	f.click("#rule-editor-save");
	CHECK(f.app.waitUntil([&] { return f.presetIndex("Soft ones") > 0; }));
	f.click("#rule-editor-cancel");
	CHECK(f.app.waitUntil([&] { return f.elements("#rule-editor").empty(); }));
	CHECK(f.pitches() == std::vector<int>{72, 75, 78});
}

TEST_CASE("Project > Project Input Transformer sets the project's modules", "[ui]")
{
	Fixture f;
	f.open("project-menu", "project.inputTransformer", "Project Input Transformer");
	// The Edit button shows and hides the filters and actions (reference manual p. 1395).
	CHECK(f.shown("#rule-editor-edit"));
	CHECK(!f.shown("#rule-editor-filters-heading"));
	CHECK(!f.shown("#rule-editor-actions-heading"));
	f.click("#rule-editor-edit");
	CHECK(f.shown("#rule-editor-filters-heading"));
	CHECK(f.shown("#rule-editor-actions-heading"));
	f.click("#rule-editor-edit");
	CHECK(!f.shown("#rule-editor-filters-heading"));
	f.click("#rule-editor-edit");
	// Only the presets that input transformers take (#969).
	const std::vector<std::string> listed = f.listed();
	const auto lists = [&listed](const char* name)
	{ return std::find(listed.begin(), listed.end(), name) != listed.end(); };
	CHECK(lists("Transform/Octave up"));
	CHECK(lists("Input/Sustain pedal to bass drum"));
	CHECK(!lists("Select/Notes above C3"));
	CHECK(!lists("Delete/Short notes"));
	CHECK(!lists("Transform/Quantize starts to 1/16"));
	// Module 1 keeps its edits while module 2 shows (#966).
	f.click("#rule-editor-insert-filter");
	f.choose("#rule-editor-module", 1); // module 2
	CHECK(f.elements("#rule-editor-filter-1-target").empty());
	f.choose("#rule-editor-module", -1);
	CHECK(f.shown("#rule-editor-filter-1-target"));
	f.click("#rule-editor-remove-filter");
	f.choose("#rule-editor-module", 1);
	f.click("#rule-editor-on");
	f.click("#rule-editor-insert-action");
	// Live events have no position or length.
	CHECK(f.offers("#rule-editor-action-1-target", "subtype"));
	CHECK(!f.offers("#rule-editor-action-1-target", "position"));
	CHECK(!f.offers("#rule-editor-action-1-target", "length"));
	f.click("#rule-editor-insert-filter");
	CHECK(!f.offers("#rule-editor-filter-1-target", "position"));
	CHECK(!f.offers("#rule-editor-filter-1-target", "property"));
	f.click("#rule-editor-remove-filter");
	f.write("#rule-editor-action-1-p1", "12");
	f.apply();
	const Json modules = f.app.call("project.get").at("inputTransformer");
	CHECK(modules[0].at("on") == false);
	CHECK(modules[1].at("on") == true);
	CHECK(modules[1].at("rules").at("actions")[0].at("parameter1") == 12);

	// It shows the module again.
	f.open("project-menu", "project.inputTransformer", "Project Input Transformer");
	f.click("#rule-editor-edit");
	f.choose("#rule-editor-module", 1);
	CHECK(f.elements("#rule-editor-on").at(0).at("attributes").contains("checked"));
	CHECK(f.shown("#rule-editor-action-1-p1"));
	f.click("#rule-editor-cancel");
}

TEST_CASE("the input transformer's OK sets every module edited and shows the module the engine refuses", "[ui]")
{
	Fixture f;
	f.open("project-menu", "project.inputTransformer", "Project Input Transformer");
	f.click("#rule-editor-edit");
	// Module 1: a preset, whose name the name field takes, and on.
	f.preset("Transform/Octave up");
	f.click("#rule-editor-on");
	CHECK(f.value("#rule-editor-name") == "Transform/Octave up");
	// Module 2: a bracket that isn't closed, which only the engine refuses. The name field follows the module's
	// preset (#1143).
	f.choose("#rule-editor-module", 1);
	CHECK(f.value("#rule-editor-name").empty());
	f.click("#rule-editor-insert-filter");
	f.choose("#rule-editor-filter-1-open", 1);
	f.choose("#rule-editor-module", 1); // module 3
	f.choose("#rule-editor-module", -2);
	CHECK(f.value("#rule-editor-name") == "Transform/Octave up");
	f.choose("#rule-editor-module", 2);
	f.click("#rule-editor-apply");
	// OK shows module 2 with the engine's message.
	CHECK(f.app.waitUntil([&] { return f.text("#rule-editor-message").find("not closed") != std::string::npos; }));
	CHECK(f.text("#rule-editor-message").find("modules[") == std::string::npos);
	CHECK(f.value("#rule-editor-module") == "2");
	CHECK(f.value("#rule-editor-filter-1-open") == "1");
	f.choose("#rule-editor-filter-1-open", -1);
	f.choose("#rule-editor-module", 1); // module 3
	f.apply();
	// Module 1's edits came while module 3 showed.
	const Json modules = f.app.call("project.get").at("inputTransformer");
	CHECK(modules[0].at("on") == true);
	CHECK(modules[0].at("rules").at("actions")[0].at("parameter1") == 12);
	CHECK(modules[1].at("rules").at("filters")[0].at("open") == 0);
}

TEST_CASE("the inspector's Input Transformer sets a track's mode and opens its panel", "[ui]")
{
	Fixture f;
	f.app.setDpRatio(1.0F);
	f.app.appUi().docking().open("inspector");
	f.app.appUi().trackList()->select({f.track});
	f.app.shell().step(std::chrono::milliseconds(0));
	const std::string select = ".inspector select[control=inputTransformer]";
	REQUIRE(f.app.waitUntil([&] { return f.shown(select); }));
	CHECK(f.offers(select, "project"));
	CHECK(!f.offers(select, "open")); // while it is off

	f.choose(select, 2); // Track
	REQUIRE(f.app.waitUntil([&] { return f.trackTransformer().at("mode") == "track"; }));
	REQUIRE(f.app.waitUntil([&] { return f.offers(select, "open"); }));
	f.choose(select, 1); // Open Panel...
	REQUIRE(f.app.waitUntil([&] { return f.shown("#rule-editor"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.text("#rule-editor-title") == "Track Input Transformer");
	// The Edit button shows the filters and actions (reference manual p. 1098).
	CHECK(f.shown("#rule-editor-edit"));
	CHECK(!f.shown("#rule-editor-actions-heading"));
	f.click("#rule-editor-edit");
	CHECK(f.shown("#rule-editor-actions-heading"));
	f.click("#rule-editor-on");
	f.click("#rule-editor-insert-action");
	// A value that isn't a number keeps the dialog open with the message.
	f.write("#rule-editor-action-1-p1", "x");
	f.click("#rule-editor-apply");
	CHECK(
		f.app.waitUntil([&] { return f.text("#rule-editor-message").find("must be a number") != std::string::npos; }));
	CHECK(f.shown("#rule-editor"));
	f.write("#rule-editor-action-1-p1", "12");
	// Module 2: a bracket that isn't closed, which only the engine refuses. As for the project's input transformer,
	// OK shows that module with the engine's message (#1203).
	f.choose("#rule-editor-module", 1);
	f.click("#rule-editor-insert-filter");
	f.choose("#rule-editor-filter-1-open", 1);
	f.choose("#rule-editor-module", -1);
	f.click("#rule-editor-apply");
	CHECK(f.app.waitUntil([&] { return f.text("#rule-editor-message").find("not closed") != std::string::npos; }));
	CHECK(f.text("#rule-editor-message").find("modules[") == std::string::npos);
	CHECK(f.value("#rule-editor-module") == "2");
	CHECK(f.value("#rule-editor-filter-1-open") == "1");
	CHECK(!f.trackTransformer().at("modules")[0].at("on").get<bool>()); // nothing set
	f.choose("#rule-editor-filter-1-open", -1);
	f.click("#rule-editor-apply");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#rule-editor").empty(); }));
	const Json modules = f.trackTransformer().at("modules");
	CHECK(modules[0].at("on") == true);
	CHECK(modules[0].at("rules").at("actions")[0].at("parameter1") == 12);
	CHECK(modules[1].at("rules").at("filters")[0].at("open") == 0);
	CHECK(f.trackTransformer().at("mode") == "track"); // Open Panel... left the mode as it was

	f.choose(select, -2); // Off
	CHECK(f.app.waitUntil([&] { return f.trackTransformer().at("mode") == "off"; }));
}
