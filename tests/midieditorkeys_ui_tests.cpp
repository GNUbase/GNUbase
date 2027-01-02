// SPDX-License-Identifier: GPL-3.0-or-later
// The project window's commands in a focused MIDI editor (#2896, #2897, #2898, docs/features/key-commands.md): Edit >
// Select and the arrow keys, Duplicate, Repeat, the nudges, zoom, the tools and Snap act on the notes of the key, drum,
// in-place and list editor, in the editor window and the lower zone, and leave the project window's events, zoom and
// tool alone. And their Solo Editor button (#2901).
#include "engine/time/tempomap.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/eventdisplay.h"
#include "ui/keycommands.h"
#include "ui/keyeditor.h"
#include "ui/midieditor.h"
#include "ui/rmlui.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;
using Ids = std::vector<uint64_t>;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;
	constexpr int64_t g_bar = 4 * g_quarter;
	constexpr int64_t g_quarterSamples = 24000; // at 120 bpm and 48 kHz

	ui::Target of(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	// Where an editor shows its content: the editor window, the lower zone or a track's in-place editor.
	struct Place
	{
		const char* where;
		const char* content;
	};

	// A one-bar part with a note on each of its first three quarters, a (C3), b (E3) and c (D3), and a controller event
	// on the last one, open in an editor; and another part, selected in the project window.
	struct Fixture
	{
		explicit Fixture(Place place, ui::Size size = {1200, 900})
			: app(size), display(app.appUi().showProject()), list(place.content == std::string("list"))
		{
			INFO(place.where << " " << place.content);
			const std::string where = place.where;
			track = app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
			const uint64_t second = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
			part = addPart(track);
			other = addPart(second);
			Json notes = Json::array();
			for (const auto& [position, pitch] :
				{std::pair{int64_t{0}, 60}, std::pair{g_quarter, 64}, std::pair{2 * g_quarter, 62}})
				notes.push_back({{"position", position}, {"length", g_quarter}, {"pitch", pitch}, {"velocity", 0.5}});
			const Json added = app.call("note.add", {{"part", part}, {"notes", notes}}).at("notes");
			a = added.at(0).at("id").get<uint64_t>();
			b = added.at(1).at("id").get<uint64_t>();
			c = added.at(2).at("id").get<uint64_t>();
			app.call("controller.add",
				{{"part", part}, {"controllers", {{{"position", 3 * g_quarter}, {"number", 7}, {"value", 0.5}}}}});
			REQUIRE(app.waitUntil([&] { return display.project().value("midiParts", Json::array()).size() == 2; }));
			if (where == "inPlace")
			{
				editor = "inPlace:" + std::to_string(track);
				window = app.main().id();
				root = ".in-place-editor[track=\"" + std::to_string(track) + "\"] ";
				app.call("editor.inPlace", {{"tracks", {track}}, {"open", true}});
			}
			else
			{
				editor = where;
				app.call("editor.open", {{"editor", editor}, {"parts", {part}}});
				app.call("editor.set", {{"editor", editor}, {"content", place.content}, {"keepContents", true}});
				app.call("editor.set", {{"editor", editor}, {"showPartBorders", false}}); // the bar fills the width
				if (where == "window")
					REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
				else // room for the five rows from pitch 60 to 64, which the default height just misses
					app.appUi().docking().setSize("project", "lower", 260);
				window = where == "window" ? app.appUi().editorWindowId() : app.main().id();
				root = std::string(".midi-editor[editor=") + editor + "] ";
			}
			REQUIRE(app.waitUntil([&] { return shown(c); }));
			REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting() == 0; }));
			display.select({other});
			app.shell().step(std::chrono::milliseconds(0));
			if (ui::KeyEditor* keys = keyEditor())
				REQUIRE(app.waitUntil([&] { return keys->scrollToPitch(62); }));
			focus();
			history = steps();
		}

		uint64_t addPart(uint64_t on)
		{
			return app.call("midiPart.add", {{"track", on}, {"position", 0}, {"length", g_bar}})
				.at("part")
				.at("id")
				.get<uint64_t>();
		}

		ui::KeyEditor* keyEditor()
		{
			ui::MidiEditor* shown = editor == "window" ? app.appUi().editorWindow() : app.appUi().lowerZoneEditor();
			return editor.rfind("inPlace", 0) == 0 || shown == nullptr ? nullptr : shown->keyEditor();
		}

		Json elements(const std::string& selector) { return app.ui().dom(window, root + selector, 0).at("elements"); }

		Json box(const std::string& selector) { return elements(selector).at(0).at("box"); }

		bool has(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			if (found.empty())
				return false;
			const Json names = found.at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), name) != names.end();
		}

		std::string note(uint64_t id) const
		{
			return (list ? ".list-row[note=\"" : ".key-note[note=\"") + std::to_string(id) + "\"]";
		}

		bool shown(uint64_t id) { return !elements(note(id)).empty(); }

		// Gives the editor the keyboard focus: a press in the empty end of the bar, or on the list's first row.
		void focus()
		{
			const Json area = box(list ? note(a) + " .list-type" : ".key-editor-body");
			const double x = area.at("x").get<double>() + ((list ? 0.5 : 0.95) * area.at("width").get<double>());
			const double y = area.at("y").get<double>() + (area.at("height").get<double>() / 2.0);
			click({"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}});
			REQUIRE(zone() != nullptr);
			REQUIRE(zone()->GetAttribute<Rml::String>("focuszone", "") == (list ? "listEditor" : "keyEditor"));
		}

		// Lets RmlUi's double click time pass, so that the next press is a click of its own however fast the test runs:
		// a double click in the key editor's grid would insert a note.
		static void endClick()
		{
			auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
			REQUIRE(clock != nullptr);
			clock->advance(1.0);
		}

		void click(const ui::Target& target, const std::vector<std::string>& modifiers = {})
		{
			endClick();
			app.ui().click(window, target, ui::MouseButton::Left, 1, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void drag(const ui::Target& from, const ui::Target& to, const std::vector<std::string>& modifiers = {})
		{
			endClick();
			app.ui().drag(window, from, to, modifiers);
		}

		void key(const std::string& keys)
		{
			INFO(keys);
			app.ui().key(window, keys);
		}

		ui::Window& shownWindow()
		{
			ui::Window* found = window ? app.shell().find(*window) : nullptr;
			if (found == nullptr)
				throw std::logic_error("the editor's window doesn't show");
			return *found;
		}

		bool visible(const std::string& selector)
		{
			const Json found = app.ui().dom(window, selector, 0).at("elements");
			return !found.empty() && found.at(0).value("visible", false);
		}

		// Chooses a command in the Edit menu of the editor's window with the mouse, in that submenu if there is one.
		void chooseEdit(const std::string& submenu, const std::string& command)
		{
			INFO(command);
			// The editor window's menu bar is hidden where the title bar shows it (#2092), so the test shows it.
			if (editor == "window")
				app.appUi().docking().setVisible("editorWindow", "menuBar", true);
			const std::string button = "#menu-bar button[menu=edit-menu]";
			REQUIRE(app.waitUntil([&] { return visible(button); }));
			click(of(button));
			if (!submenu.empty())
			{
				REQUIRE(app.waitUntil([&] { return visible(submenu); }));
				app.ui().move(window, of(submenu));
			}
			const std::string item = "#edit-menu menuitem[command=\"" + command + "\"]";
			REQUIRE(app.waitUntil([&] { return visible(item); }));
			click(of(item));
		}

		// The zone of the element with the keyboard focus.
		Rml::Element* zone()
		{
			Rml::Element* found = shownWindow().context().GetFocusElement();
			while (found != nullptr && !found->HasAttribute("focuszone"))
				found = found->GetParentNode();
			return found;
		}

		// Runs a command in that zone, as a menu bar's item does.
		void run(const std::string& command) { app.keys().run(command, Json::object(), shownWindow(), zone()); }

		Json view() { return app.call("editor.get", {{"editor", editor}}); }

		Ids selection()
		{
			Ids notes;
			const Json shown = view();
			for (const Json& each : shown.at("selection"))
				notes.push_back(each.at("note").get<uint64_t>());
			std::sort(notes.begin(), notes.end());
			return notes;
		}

		size_t controllers() { return view().at("controllerSelection").size(); }

		void select(const Ids& notes)
		{
			Json selected = Json::array();
			for (const uint64_t each : notes)
				selected.push_back({{"part", part}, {"note", each}});
			app.call(
				"editor.set", {{"editor", editor}, {"selection", selected}, {"controllerSelection", Json::array()}});
			REQUIRE(app.waitUntil(
				[&]
				{
					return std::all_of(notes.begin(), notes.end(),
							   [&](uint64_t each) { return has(note(each), "selected"); }) &&
						elements(list ? ".list-row.selected" : ".key-note.selected").size() == notes.size();
				}));
		}

		// Waits until the editor shows the part as the engine has it.
		void settle()
		{
			app.shell().step(
				std::chrono::milliseconds(0)); // the events of what the test did, which ask for the project
			REQUIRE(app.waitUntil(
				[&] { return elements(list ? ".list-row[note]" : ".key-note[note]").size() == notes().size(); }));
			REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting() == 0; }));
		}

		// The part's notes as {position, pitch}, by position.
		std::vector<std::pair<int64_t, int>> notes()
		{
			std::vector<std::pair<int64_t, int>> found;
			const Json project = app.call("project.get");
			for (const Json& each : project.at("midiParts"))
				if (each.at("id") == part)
					for (const Json& item : each.at("notes"))
						found.emplace_back(item.at("position").get<int64_t>(), item.at("pitch").get<int>());
			std::sort(found.begin(), found.end());
			return found;
		}

		bool becomes(const std::vector<std::pair<int64_t, int>>& expected)
		{
			if (app.waitUntil([&] { return notes() == expected; }))
				return true;
			std::string found = editor + (list ? ", list:" : ":");
			for (const auto& [position, pitch] : notes())
				found += " " + std::to_string(pitch) + " at " +
					std::to_string(static_cast<double>(position) / static_cast<double>(g_quarter));
			UNSCOPED_INFO(found);
			return false;
		}

		size_t steps() { return app.call("history.get").at("position").get<size_t>(); }

		// The project window's events and their selection are as they were.
		void projectUntouched()
		{
			CHECK(display.selection() == Ids{other});
			const Json project = app.call("project.get");
			CHECK(project.at("midiParts").size() == 2);
			for (const Json& each : project.at("midiParts"))
			{
				CHECK(each.at("position") == 0);
				CHECK(each.at("length") == g_bar);
			}
		}

		test::UiApp app;
		ui::EventDisplay& display;
		bool list;
		std::optional<ui::WindowId> window;
		std::string editor;
		std::string root;
		uint64_t track = 0;
		uint64_t part = 0;
		uint64_t other = 0;
		uint64_t a = 0;
		uint64_t b = 0;
		uint64_t c = 0;
		size_t history = 0;
	};
}

TEST_CASE("Select All, None, Invert, In Loop and the arrow keys select the focused MIDI editor's events", "[ui]")
{
	// Reference manual pp. 1137-1138 (#2896).
	Fixture f(GENERATE(Place{"window", "key"}, Place{"lower", "key"}, Place{"inPlace", "key"}, Place{"window", "drum"},
		Place{"window", "list"}, Place{"lower", "list"}));
	const auto selects = [&f](const Ids& expected)
	{
		return f.app.waitUntil([&] { return f.selection() == expected; }) &&
			f.app.waitUntil(
				[&]
				{
					return f.elements(f.list ? ".list-row.selected[note]" : ".key-note.selected").size() ==
						expected.size();
				});
	};
	f.key("Mod+A");
	CHECK(selects({f.a, f.b, f.c}));
	CHECK(f.controllers() == (f.list ? 1 : 0)); // the list has every kind of event
	f.key("Mod+Shift+A");
	CHECK(selects({}));
	CHECK(f.controllers() == 0);
	f.select({f.b});
	f.key("Mod+Alt+I");
	CHECK(selects({f.a, f.c}));

	// Left and Right go through the notes in time, with Shift they extend the selection; at the ends nothing changes.
	f.select({f.a});
	f.key("Right");
	CHECK(selects({f.b}));
	f.key("Shift+Right");
	CHECK(selects({f.b, f.c}));
	f.key("Left");
	CHECK(selects({f.a}));
	f.key("Left");
	CHECK(selects({f.a}));
	f.select({f.b});
	f.key("Shift+Left");
	CHECK(selects({f.a, f.b}));

	// In Loop takes what lies partly between the locators, From Start to Cursor what begins before the project cursor,
	// From Cursor to End what ends after it.
	f.app.call("transport.set", {{"left", g_quarterSamples + 1000}, {"right", (2 * g_quarterSamples) - 1000}});
	f.app.call("transport.locate", {{"position", g_quarterSamples * 3 / 2}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.display.cursor() - 0.75) < 0.001; }));
	f.run("edit.selectInLoop");
	CHECK(selects({f.b}));
	f.run("edit.selectFromStartToCursor");
	CHECK(selects({f.a, f.b}));
	f.run("edit.selectFromCursorToEnd");
	CHECK(selects({f.b, f.c}));
	CHECK(f.controllers() == (f.list ? 1 : 0));
	f.projectUntouched();
	CHECK(f.steps() == f.history);
}

TEST_CASE("the Edit menus of both windows select, duplicate and delete the focused key editor's notes", "[ui]")
{
	Fixture f(GENERATE(Place{"window", "key"}, Place{"lower", "key"}));
	f.chooseEdit("#select-submenu", "edit.selectAll");
	CHECK(f.app.waitUntil([&] { return f.selection() == Ids{f.a, f.b, f.c}; }));
	f.select({f.b});
	f.chooseEdit("#select-submenu", "edit.invertSelection");
	CHECK(f.app.waitUntil([&] { return f.selection() == Ids{f.a, f.c}; }));
	f.select({f.c});
	f.chooseEdit(f.editor == "window" ? "" : "#functions-submenu", "edit.duplicate");
	CHECK(f.becomes({{0, 60}, {g_quarter, 64}, {2 * g_quarter, 62}, {3 * g_quarter, 62}}));
	f.settle();
	f.select({f.c});
	f.chooseEdit("", "edit.delete");
	CHECK(f.becomes({{0, 60}, {g_quarter, 64}, {3 * g_quarter, 62}}));
	f.projectUntouched();
}

namespace
{
	// Not on the project window's selected part (#3048).
	void deleteAfterMenuCommand(const char* content)
	{
		const Place place = GENERATE_COPY(Place{"window", content}, Place{"lower", content});
		const ui::Size size = GENERATE(ui::Size{1200, 900}, ui::Size{1024, 600});
		INFO(place.where << " " << place.content << " at " << size.width << "x" << size.height);
		Fixture f(place, size);
		const std::string zone = f.list ? "listEditor" : "keyEditor";
		const auto zoneName = [&f]
		{
			const Rml::Element* found = f.zone();
			return found != nullptr ? found->GetAttribute<Rml::String>("focuszone", "") : Rml::String();
		};
		f.chooseEdit("#select-submenu", "edit.selectAll");
		REQUIRE(f.app.waitUntil([&] { return f.selection() == Ids{f.a, f.b, f.c}; }));
		CHECK(zoneName() == zone);
		f.select({f.a});

		// The same after a mode of the toolbar's Solo Editor Mode menu, chosen or left with Escape.
		const std::string button = f.root + (f.list ? "#list-solo-mode" : ".key-solo-mode");
		const std::string item =
			std::string(f.list ? "#list-solo-menu" : "#key-solo-menu") + " menuitem[solo-mode=editingMode]";
		f.click(of(button));
		REQUIRE(f.app.waitUntil([&] { return f.visible(item); }));
		f.click(of(item));
		REQUIRE(f.app.waitUntil([&] { return f.view().at("soloEditorMode") == "editingMode"; }));
		CHECK(zoneName() == zone);
		f.key("Delete");
		CHECK(f.becomes({{g_quarter, 64}, {2 * g_quarter, 62}}));
		f.settle();
		f.select({f.b});
		f.click(of(button));
		REQUIRE(f.app.waitUntil([&] { return f.visible(item); }));
		f.key("Escape");
		CHECK(!f.visible(item));
		f.key("Delete");
		CHECK(f.becomes({{2 * g_quarter, 62}}));
		f.settle();

		f.chooseEdit("#select-submenu", "edit.selectAll");
		REQUIRE(f.app.waitUntil([&] { return f.selection() == Ids{f.c}; }));
		f.key("Delete");
		CHECK(f.becomes({}));
		f.settle();
		f.projectUntouched();
	}
}

// A test for each editor, as each starts the app four times: together they took a sanitizer build four minutes.
TEST_CASE("after a menu command chosen with the mouse, Delete acts on the focused key editor", "[ui]")
{
	deleteAfterMenuCommand("key");
}

TEST_CASE("after a menu command chosen with the mouse, Delete acts on the focused list editor", "[ui]")
{
	deleteAfterMenuCommand("list");
}

namespace
{
	// #3048: the dialog's count has the focus, or the button clicked.
	void repeatThenDelete(const char* where, const char* closing)
	{
		Fixture f(Place{where, "key"});
		const std::string closedBy = closing;
		INFO(f.editor << ", closed by " << closedBy);
		f.select({f.c});
		f.chooseEdit(f.editor == "window" ? "" : "#functions-submenu", "edit.repeat");
		REQUIRE(f.app.waitUntil([&] { return f.visible("#repeat-events-dialog"); }));
		if (closedBy.front() == '#')
			f.click(of(closedBy));
		else
			f.key(closedBy);
		REQUIRE(f.app.waitUntil([&] { return !f.visible("#repeat-events-dialog"); }));
		const bool repeated = closedBy == "#repeat-events-dialog [result=ok]" || closedBy == "Enter";
		if (repeated)
			CHECK(f.becomes({{0, 60}, {g_quarter, 64}, {2 * g_quarter, 62}, {3 * g_quarter, 62}}));
		f.settle();
		REQUIRE(f.zone() != nullptr);
		CHECK(f.zone()->GetAttribute<Rml::String>("focuszone", "") == "keyEditor");
		f.select({f.a});
		f.key("Delete");
		std::vector<std::pair<int64_t, int>> left{{g_quarter, 64}, {2 * g_quarter, 62}};
		if (repeated)
			left.emplace_back(3 * g_quarter, 62);
		CHECK(f.becomes(left));
		f.projectUntouched();
	}
}

// A test for each way of closing the Edit menu's Repeat dialog, as each starts the app: together they took a sanitizer
// build 2m32s.
TEST_CASE("in the lower zone, the Repeat dialog closed by OK, Delete acts on the focused key editor", "[ui]")
{
	repeatThenDelete("lower", "#repeat-events-dialog [result=ok]");
}

TEST_CASE("in the lower zone, the Repeat dialog closed by Enter, Delete acts on the focused key editor", "[ui]")
{
	repeatThenDelete("lower", "Enter");
}

TEST_CASE("in the lower zone, the Repeat dialog closed by Cancel, Delete acts on the focused key editor", "[ui]")
{
	repeatThenDelete("lower", "#repeat-events-dialog [result=cancel]");
}

TEST_CASE("in the lower zone, the Repeat dialog closed by Escape, Delete acts on the focused key editor", "[ui]")
{
	repeatThenDelete("lower", "Escape");
}

TEST_CASE("in the editor window, the Repeat dialog closed by Enter, Delete acts on the focused key editor", "[ui]")
{
	repeatThenDelete("window", "Enter");
}

TEST_CASE("a menu command that hides the lower zone or its tab takes the focus out of the editor in it", "[ui]")
{
	// #3048: Delete doesn't delete the notes that no longer show.
	Fixture f(Place{"lower", "key"});
	const auto choose = [&f](const std::string& menu, const std::string& command)
	{
		f.click(of("#menu-bar button[menu=" + menu + "]"));
		const std::string item = "#" + menu + " menuitem[command=\"" + command + "\"]";
		REQUIRE(f.app.waitUntil([&] { return f.visible(item); }));
		f.click(of(item));
	};
	Rml::Element* lower = f.shownWindow().context().GetFocusElement()->GetOwnerDocument()->GetElementById("lower-zone");
	REQUIRE(lower != nullptr);
	f.select({f.a, f.b, f.c});

	// The mixer's tab comes in front of the editor's: the focus stays in the lower zone, outside the editor.
	choose("studio-menu", "window.lowerZoneMixer");
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().docking().showing("mixer"); }));
	Rml::Element* focus = f.shownWindow().context().GetFocusElement();
	REQUIRE(focus != nullptr);
	CHECK(focus->IsVisible(true));
	CHECK(lower->Contains(focus));
	CHECK(f.zone() == lower);
	f.key("Delete");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.notes().size() == 3);

	// The zone hides: the focus goes to the main zone, as when a key command hides it (docs/features/docking.md).
	lower->Focus();
	choose("studio-menu", "window.lowerZoneMixer");
	REQUIRE(f.app.waitUntil([&] { return !f.app.appUi().docking().visible("project", "lower"); }));
	REQUIRE(f.zone() != nullptr);
	CHECK(f.zone()->GetId() == "main-zone");
	CHECK(f.zone()->IsClassSet("focused"));
	CHECK(f.notes().size() == 3);
}

TEST_CASE("Left and Right Arrow play the note they select with Acoustic Feedback until the key goes up", "[ui]")
{
	Fixture f(GENERATE(Place{"window", "key"}, Place{"window", "list"}));
	test::NoteProbe probe(f.app, f.track);
	f.select({f.a});
	f.app.ui().key(f.window, "Right", ui::KeyAction::Down);
	f.app.ui().key(f.window, "Right", ui::KeyAction::Up);
	REQUIRE(f.app.waitUntil([&] { return f.selection() == Ids{f.b}; }));
	f.app.call("editor.set", {{"editor", f.editor}, {"acousticFeedback", true}});
	f.settle();
	f.app.ui().key(f.window, "Right", ui::KeyAction::Down);
	CHECK(probe.plays({{0x90, 62, 100}}));
	f.app.ui().key(f.window, "Right", ui::KeyAction::Up);
	CHECK(probe.plays({{0x90, 62, 100}, {0x80, 62, 0}}));
	CHECK(f.selection() == Ids{f.c});
	probe.clear();
	f.app.ui().key(f.window, "Shift+Left", ui::KeyAction::Down);
	CHECK(probe.plays({{0x90, 64, 100}}));
	f.app.ui().key(f.window, "Shift+Left", ui::KeyAction::Up);
	CHECK(probe.plays({{0x90, 64, 100}, {0x80, 64, 0}}));
}

TEST_CASE("Duplicate, Repeat and the nudge keys edit the focused MIDI editor's notes", "[ui]")
{
	// Reference manual p. 1141 (#2897).
	Fixture f(GENERATE(Place{"window", "key"}, Place{"lower", "key"}, Place{"inPlace", "key"}, Place{"window", "drum"},
		Place{"window", "list"}, Place{"lower", "list"}));
	const std::vector<std::pair<int64_t, int>> before = f.notes();
	// Duplicate: behind the selected notes, as one unit, in one undo step, and the copies are selected.
	f.select({f.a, f.b});
	f.key("Mod+D");
	CHECK(f.becomes({{0, 60}, {g_quarter, 64}, {2 * g_quarter, 60}, {2 * g_quarter, 62}, {3 * g_quarter, 64}}));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Ids copies = f.selection();
			return copies.size() == 2 &&
				std::none_of(
					copies.begin(), copies.end(), [&f](uint64_t id) { return id == f.a || id == f.b || id == f.c; });
		}));
	CHECK(f.steps() == f.history + 1);
	f.app.call("history.undo");
	CHECK(f.becomes(before));
	f.settle();

	// Repeat asks for the count, without Shared Copies, which parts have and notes don't.
	f.select({f.b});
	f.key("Mod+K");
	const auto dialog = [&f](const std::string& selector)
	{ return f.app.ui().dom(f.window, selector, 0).at("elements"); };
	REQUIRE(f.app.waitUntil([&] { return !dialog("#repeat-count.editing").empty(); }));
	CHECK(!dialog("#repeat-shared-row").at(0).at("visible").get<bool>());
	f.app.ui().text(f.window, "3");
	f.key("Enter");
	CHECK(f.becomes({{0, 60}, {g_quarter, 64}, {2 * g_quarter, 62}, {2 * g_quarter, 64}, {3 * g_quarter, 64},
		{4 * g_quarter, 64}}));
	REQUIRE(f.app.waitUntil([&] { return dialog("#repeat-events-dialog").empty(); }));
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 3; }));
	CHECK(f.steps() == f.history + 1);
	f.app.call("history.undo");
	CHECK(f.becomes(before));
	f.settle();
	f.focus();

	// Move Left and Right: a step of the nudge grid, not before the part's start.
	f.app.call("nudge.set",
		{{"linkToGrid", false}, {"linkToPrimaryTimeFormat", false}, {"format", "barsBeats"},
			{"grids", {{"barsBeats", "beat"}}}});
	f.select({f.b});
	f.key("Mod+Right");
	CHECK(f.becomes({{0, 60}, {2 * g_quarter, 62}, {2 * g_quarter, 64}}));
	CHECK(f.steps() == f.history + 1);
	f.settle();
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", f.b}, {"position", g_quarter / 2}}}}});
	f.settle();
	f.key("Mod+Left");
	CHECK(f.becomes({{0, 60}, {0, 64}, {2 * g_quarter, 62}}));
	f.projectUntouched();
}

TEST_CASE("a drag with Alt copies the selected notes in the key and drum editor", "[ui]")
{
	// Reference manual p. 1141 (#2897).
	Fixture f(GENERATE(Place{"window", "key"}, Place{"lower", "key"}, Place{"window", "drum"}));
	const std::vector<std::pair<int64_t, int>> before = f.notes();
	const Json grid = f.box(".key-editor-grid");
	const double quarter = grid.at("width").get<double>() / 4.0;
	const double row = grid.at("height").get<double>() / 128.0;
	// The note's middle, or a diamond's, which lies at its start; and as many quarters and rows from there.
	const Json shown = f.box(f.note(f.b));
	const auto at = [&](double quarters, double rows)
	{
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(std::lround(shown.at("x").get<double>() +
						  (shown.at("width").get<double>() / 2.0) + (quarters * quarter))),
				static_cast<int>(std::lround(
					shown.at("y").get<double>() + (shown.at("height").get<double>() / 2.0) + (rows * row)))}};
	};
	const int up = f.has(f.note(f.b), "drum-note") ? -1 : 1; // the drum sound list has the lowest pitch at the top
	f.select({f.b, f.c});
	// A click copies nothing. On the other note, so that the press below makes no double click with it.
	f.click(of(f.root + f.note(f.c)), {"alt"});
	f.app.call("engine.version"); // the engine has what the UI sent before
	CHECK(f.notes() == before);

	// While it is dragged, the copies show at the mouse and the notes stay.
	f.app.ui().press(f.window, at(0, 0), ui::MouseButton::Left, {"alt"});
	f.app.ui().move(f.window, at(0.5, -1));
	f.app.ui().move(f.window, at(1, -1));
	CHECK(f.elements(".key-note.drawing").size() == 2);
	CHECK(f.box(f.note(f.b)).at("x") == shown.at("x"));
	f.app.ui().release(f.window, at(1, -1), ui::MouseButton::Left, {"alt"});
	CHECK(f.elements(".key-note.drawing").empty());
	std::vector<std::pair<int64_t, int>> expected = before;
	expected.emplace_back(2 * g_quarter, 64 + up);
	expected.emplace_back(3 * g_quarter, 62 + up);
	std::sort(expected.begin(), expected.end());
	CHECK(f.becomes(expected));
	REQUIRE(f.app.waitUntil([&] { return f.selection().size() == 2 && f.selection() != Ids{f.b, f.c}; }));
	CHECK(f.steps() == f.history + 1);
	f.app.call("history.undo");
	CHECK(f.becomes(before));
	f.projectUntouched();
}

TEST_CASE("copies of a quantized controller event and of a step keep the event as it plays", "[ui]")
{
	// Duplicate and a drag with Alt (p. 1141), while new controller events are ramps (#2897, #2812).
	Fixture f(GENERATE(Place{"window", "key"}, Place{"window", "list"}));
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", f.c}, {"position", (2 * g_quarter) + 100}}}}});
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", (5 * g_quarter / 2) + 100}, {"number", 1}, {"value", 0.25}, {"curve", "step"}}}}});
	const uint64_t event = added.at("controllers").at(0).at("id").get<uint64_t>();
	f.app.call("quantize.apply", {{"part", f.part}, {"settings", {{"grid", "1/4"}, {"moveControllers", true}}}});
	f.app.call("settings.set", {{"key", "midi.newControllerEvents"}, {"value", "ramp"}});
	// The part's modulation events by position.
	const auto modulation = [&f]
	{
		std::vector<Json> found;
		const Json project = f.app.call("project.get");
		for (const Json& part : project.at("midiParts"))
			for (const Json& each : part.at("controllers"))
				if (each.value("number", 0) == 1)
					found.push_back(each);
		std::sort(found.begin(), found.end(),
			[](const Json& a, const Json& b) { return a.at("position") < b.at("position"); });
		return found;
	};
	REQUIRE(modulation().size() == 1);
	REQUIRE(modulation().at(0).at("position") == 5 * g_quarter / 2);
	REQUIRE(modulation().at(0).contains("quantizeOrigin"));
	const std::vector<std::pair<int64_t, int>> before = f.notes();
	const auto select = [&]
	{
		f.settle();
		f.select({f.c});
		f.app.call(
			"editor.set", {{"editor", f.editor}, {"controllerSelection", {{{"part", f.part}, {"controller", event}}}}});
		f.settle();
	};
	const auto copied = [&]
	{
		CHECK(f.becomes({{0, 60}, {g_quarter, 64}, {2 * g_quarter, 62}, {3 * g_quarter, 62}}));
		const std::vector<Json> events = modulation();
		REQUIRE(events.size() == 2);
		CHECK(events[0].contains("quantizeOrigin"));
		CHECK(events[1].at("position") == 7 * g_quarter / 2);
		CHECK(events[1].at("value") == events[0].at("value"));
		CHECK(!events[1].contains("quantizeOrigin"));
		CHECK(!events[1].contains("curve")); // a step
	};
	select();
	f.key("Mod+D");
	copied();
	f.app.call("history.undo");
	CHECK(f.becomes(before));
	select();
	const Json shown = f.box(f.note(f.c) + (f.list ? " .list-event" : ""));
	const double quarter =
		f.box(f.list ? f.note(f.c) + " .list-event-lane" : ".key-editor-grid").at("width").get<double>() / 4.0;
	const auto at = [&shown](double right)
	{
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(
						  std::lround(shown.at("x").get<double>() + (shown.at("width").get<double>() / 2.0) + right)),
				static_cast<int>(std::lround(shown.at("y").get<double>() + (shown.at("height").get<double>() / 2.0)))}};
	};
	f.drag(at(0.0), at(quarter), {"alt"});
	copied();
}

TEST_CASE("Delete and Backspace after a click on the list editor's toolbar delete its events", "[ui]")
{
	// Not the project window's selected part (#2896).
	Fixture f(GENERATE(Place{"window", "list"}, Place{"lower", "list"}));
	f.select({f.a});
	f.click(of(f.root + "#list-solo"));
	REQUIRE(f.app.waitUntil([&] { return f.has("#list-solo", "checked"); }));
	f.key("Delete");
	CHECK(f.becomes({{g_quarter, 64}, {2 * g_quarter, 62}}));
	f.settle();
	f.select({f.b});
	f.click(of(f.root + "#list-solo"));
	f.key("Backspace");
	CHECK(f.becomes({{2 * g_quarter, 62}}));
	f.settle();
	// A menu opened with the mouse while the toolbar's velocity is typed takes the number, and leaves the keys to the
	// editor (#3048).
	f.app.ui().click(f.window, of(f.root + "#list-insert-velocity"), ui::MouseButton::Left, 2, {});
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#list-insert-velocity.editing").empty(); }));
	f.key("Mod+A");
	f.app.ui().text(f.window, "42");
	f.click(of(f.root + "#list-solo-mode"));
	CHECK(f.elements("#list-insert-velocity.editing").empty());
	CHECK(f.elements("#list-insert-velocity").at(0).at("attributes").at("value") == "42");
	f.key("Escape");
	REQUIRE(f.zone() != nullptr);
	CHECK(f.zone()->GetAttribute<Rml::String>("focuszone", "") == "listEditor");
	// While it is typed, they edit its text.
	f.select({f.c});
	f.app.ui().click(f.window, of(f.root + "#list-insert-velocity"), ui::MouseButton::Left, 2, {});
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#list-insert-velocity.editing").empty(); }));
	f.key("Backspace");
	f.key("Delete");
	f.key("Escape");
	f.app.call("engine.version"); // the engine has what the UI sent before
	CHECK(f.notes().size() == 1);
	f.projectUntouched();
}

TEST_CASE("the zoom and tool keys act on the focused key or drum editor", "[ui]")
{
	// Reference manual pp. 1133, 1192-1193 (#2898).
	Fixture f(GENERATE(Place{"window", "key"}, Place{"lower", "key"}, Place{"window", "drum"}));
	const auto span = [&f]
	{
		const Json attributes = f.elements(".key-editor-hscroll").at(0).at("attributes");
		const auto ticks = [&attributes](const char* name)
		{ return static_cast<int64_t>(std::stoll(attributes.at(name).get<std::string>())); };
		return std::make_pair(ticks("start"), ticks("end"));
	};
	const auto spans = [&](int64_t from, int64_t to)
	{ return f.app.waitUntil([&] { return span() == std::make_pair(from, to); }); };
	const double scale = f.display.view().scale;
	const ui::Tool tool = f.display.tool();
	REQUIRE(spans(0, g_bar));
	// In and out around the project cursor, which stays where it is, and around the middle while it isn't in view.
	f.app.call("transport.locate", {{"position", g_quarterSamples}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.display.cursor() - 0.5) < 0.001; }));
	f.key("H");
	CHECK(spans(g_quarter / 2, g_quarter * 5 / 2));
	f.key("G");
	CHECK(spans(0, g_bar));
	f.app.call("transport.locate", {{"position", 8 * g_quarterSamples}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.display.cursor() - 4.0) < 0.001; }));
	f.key("H");
	CHECK(spans(g_quarter, 3 * g_quarter));
	f.key("Shift+F");
	CHECK(spans(0, g_bar));
	f.run("zoom.undo");
	CHECK(spans(g_quarter, 3 * g_quarter));
	f.run("zoom.redo");
	CHECK(spans(0, g_bar));
	// Ctrl (Cmd) and the wheel around the mouse.
	const Json body = f.box(".key-editor-body");
	const Json grid = f.box(".key-editor-grid");
	const int x = static_cast<int>(std::lround(grid.at("x").get<double>() + (grid.at("width").get<double>() / 4.0)));
	const int y = static_cast<int>(std::lround(body.at("y").get<double>() + (body.at("height").get<double>() / 2.0)));
	f.app.ui().wheel(f.window, {"", 0, ui::Point{x, y}}, 0.0F, -3.0F, {"ctrl"});
	const auto [from, to] = span();
	CHECK(std::abs(static_cast<double>(to - from) - (g_bar / std::pow(1.25, 3.0))) <= 2.0);
	CHECK(std::abs(static_cast<double>(from) + (static_cast<double>(to - from) / 4.0) - g_quarter) < g_quarter / 50.0);

	// The number keys choose the editor's tool, F10 and F9 the next and previous; the drum editor has no split tool,
	// and neither has the play tool.
	const auto chosen = [&f] { return f.elements(".key-tool.checked").at(0).at("attributes").at("key-tool"); };
	f.key("8");
	CHECK(chosen() == "draw");
	f.key("9");
	CHECK(chosen() == "draw");
	f.key("3");
	CHECK(chosen() == (f.elements(".key-tool[key-tool=split]").empty() ? "draw" : "split"));
	f.key("1");
	CHECK(chosen() == "objectSelection");
	f.key("F10");
	CHECK(chosen() == "rangeSelection");
	f.key("F9");
	f.key("F9");
	CHECK(chosen() == "timeWarp");
	CHECK(f.display.view().scale == scale);
	CHECK(f.display.tool() == tool);
	CHECK(f.steps() == f.history);
}

TEST_CASE("H and G in an in-place editor zoom the project window, whose time axis it has", "[ui]")
{
	Fixture f(Place{"inPlace", "key"});
	const double scale = f.display.view().scale;
	f.key("H");
	CHECK(f.app.waitUntil([&] { return f.display.view().scale < scale; }));
	const ui::Tool tool = f.display.tool();
	f.key("8");
	CHECK(f.elements(".key-tool.checked").at(0).at("attributes").at("key-tool") == "draw");
	CHECK(f.display.tool() == tool);
}

TEST_CASE("with Snap off, by J or the editor's button, notes are drawn, moved and resized freely", "[ui]")
{
	// Reference manual p. 1141 (#2898).
	Fixture f(GENERATE(Place{"window", "key"}, Place{"lower", "key"}));
	const std::string snap = ".key-input[setting=snap]";
	REQUIRE(f.has(snap, "checked"));
	f.key("J");
	REQUIRE(f.app.waitUntil([&] { return !f.has(snap, "checked"); }));
	CHECK(f.view().at("snap") == false);
	f.click(of(f.root + snap));
	REQUIRE(f.app.waitUntil([&] { return f.has(snap, "checked"); }));
	const Json grid = f.box(".key-editor-grid");
	const auto at = [&](double quarters, int pitch)
	{
		return ui::Target{"", 0,
			ui::Point{static_cast<int>(
						  std::lround(grid.at("x").get<double>() + (quarters / 4.0 * grid.at("width").get<double>()))),
				static_cast<int>(std::lround(
					grid.at("y").get<double>() + ((127.5 - pitch) / 128.0 * grid.at("height").get<double>())))}};
	};
	const auto drag = [&](const ui::Target& from, const ui::Target& to, const std::vector<std::string>& modifiers = {})
	{
		f.drag(from, to, modifiers);
		f.settle();
	};
	const auto positionOf = [&f](uint64_t id)
	{
		const Json project = f.app.call("project.get");
		for (const Json& part : project.at("midiParts"))
			for (const Json& note : part.at("notes"))
				if (note.at("id") == id)
					return std::make_pair(note.at("position").get<int64_t>(), note.at("length").get<int64_t>());
		return std::make_pair(int64_t{-1}, int64_t{-1});
	};
	// About a pixel's ticks: where a gesture goes is the mouse's pixel.
	const double pixel = 2.0 * g_bar / grid.at("width").get<double>();
	const auto near = [pixel](int64_t value, double quarters)
	{ return std::abs(static_cast<double>(value) - (quarters * g_quarter)) <= pixel; };

	// On, a move snaps to the sixteenth grid; Ctrl (Cmd) turns it off for the drag, and with Snap off on.
	drag(at(1.5, 64), at(1.6, 64));
	CHECK(positionOf(f.b).first == g_quarter);
	f.key("J");
	REQUIRE(f.app.waitUntil([&] { return !f.has(snap, "checked"); }));
	drag(at(1.5, 64), at(1.6, 64));
	CHECK(near(positionOf(f.b).first, 1.1));
	const auto length = positionOf(f.a).second;
	REQUIRE(length == g_quarter);
	const Json first = f.box(f.note(f.a));
	const double end =
		(first.at("x").get<double>() + first.at("width").get<double>() - 2.0 - grid.at("x").get<double>()) /
		grid.at("width").get<double>() * 4.0;
	drag(at(end, 60), at(end + 0.1, 60));
	CHECK(near(positionOf(f.a).second, 1.1));
	f.key("8");
	drag(at(3.1, 61), at(3.6, 61)); // a row the lower zone shows too
	const Json project = f.app.call("project.get");
	CHECK(f.app.call("snap.get").at("on") == false); // the project window's own, off all along
	bool drawn = false;
	for (const Json& part : project.at("midiParts"))
		for (const Json& note : part.at("notes"))
			if (note.at("pitch") == 61)
			{
				drawn = true;
				CHECK(near(note.at("position").get<int64_t>(), 3.1));
				CHECK(near(note.at("length").get<int64_t>(), 0.75)); // the length quantize's, and the drag's half
			}
	CHECK(drawn);
}

TEST_CASE("an in-place editor's notes snap to the quantize grid while the project window's Snap is on", "[ui]")
{
	// Reference manual p. 1261 (#2898); J there switches it.
	Fixture f(Place{"inPlace", "key"});
	REQUIRE(f.app.call("snap.get").at("on") == false);
	const double pixel = f.display.view().scale * 2.0 * g_quarter; // its ticks, at 120 bpm
	// Drags the note at the second quarter by 0.4 quarters.
	const auto drag = [&f]
	{
		const Json shown = f.box(f.note(f.b));
		const double width = shown.at("width").get<double>(); // a quarter's
		const double x = shown.at("x").get<double>() + (width / 2.0);
		const int y =
			static_cast<int>(std::lround(shown.at("y").get<double>() + (shown.at("height").get<double>() / 2.0)));
		f.drag({"", 0, ui::Point{static_cast<int>(std::lround(x)), y}},
			{"", 0, ui::Point{static_cast<int>(std::lround(x + (0.4 * width))), y}});
		f.settle();
	};
	const auto position = [&f]
	{
		for (const auto& [at, pitch] : f.notes())
			if (pitch == 64)
				return at;
		return int64_t{-1};
	};
	drag();
	CHECK(std::abs(static_cast<double>(position()) - (1.4 * g_quarter)) <= 2.0 * pixel);
	f.app.call("history.undo");
	f.settle();
	f.key("J");
	REQUIRE(f.app.waitUntil([&] { return f.app.call("snap.get").at("on") == true; }));
	f.settle();
	drag();
	CHECK(position() == 3 * g_quarter / 2);
	f.projectUntouched();
}

TEST_CASE("the key, drum and list editor's Solo Editor button and mode menu solo the editor's parts", "[ui]")
{
	// Reference manual p. 1191 (#2901).
	const Place place =
		GENERATE(Place{"window", "key"}, Place{"window", "drum"}, Place{"window", "list"}, Place{"lower", "key"});
	Fixture f(place);
	const std::string button = f.list ? "#list-solo" : ".key-input[setting=soloEditor]";
	const std::string menu = f.list ? "#list-solo-mode" : ".key-solo-mode";
	const auto item = [&](const std::string& mode)
	{ return (f.list ? "#list-solo-menu" : "#key-solo-menu") + (" menuitem[solo-mode=" + mode + "]"); };
	const auto checked = [&](const std::string& mode)
	{
		const Json found = f.app.ui().dom(f.window, item(mode), 0).at("elements");
		return !found.empty() && found.at(0).at("attributes").contains("checked");
	};
	CHECK(!f.has(button, "checked"));
	CHECK(checked("allParts"));
	f.click(of(f.root + button));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("soloEditor") == true && f.has(button, "checked"); }));
	f.click(of(f.root + menu));
	f.click(of(item("editingMode")));
	REQUIRE(f.app.waitUntil([&] { return checked("editingMode") && !checked("allParts"); }));
	CHECK(f.view().at("soloEditorMode") == "editingMode");
	f.click(of(f.root + button));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("soloEditor") == false && !f.has(button, "checked"); }));
	CHECK(f.steps() == f.history);
}

TEST_CASE("the key, drum and list editor's Record in Editor button sets the view's recordInEditor", "[ui]")
{
	// Reference manual pp. 1191, 1244 (#3373).
	const Place place =
		GENERATE(Place{"window", "key"}, Place{"window", "drum"}, Place{"window", "list"}, Place{"lower", "key"});
	Fixture f(place);
	const std::string button = f.list ? "#list-record" : ".key-input[setting=recordInEditor]";
	CHECK(!f.has(button, "checked"));
	f.click(of(f.root + button));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("recordInEditor") == true && f.has(button, "checked"); }));
	f.click(of(f.root + button));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("recordInEditor") == false && !f.has(button, "checked"); }));
	CHECK(f.steps() == f.history);
}

TEST_CASE("the key, drum and list editor's toolbar inserts a retrospective recording into the edited part", "[ui]")
{
	// Insert MIDI Retrospective Recording in Editor (reference manual pp. 355, 1191, 1245, #3373).
	const Place place =
		GENERATE(Place{"window", "key"}, Place{"window", "drum"}, Place{"window", "list"}, Place{"lower", "key"});
	Fixture f(place);
	f.app.call("audio.setDevice", {{"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json project = f.app.call("project.get");
	Json channel;
	for (const Json& track : project.at("tracks"))
		if (track.at("id") == f.track)
			channel = track.at("channel");
	const auto now = f.app.call("audio.get").at("position").get<int64_t>();
	f.app.call("midi.inject",
		{{"channel", channel},
			{"messages",
				{{{"position", now + 100}, {"bytes", {0x90, 65, 100}}},
					{{"position", now + 1000}, {"bytes", {0x80, 65, 0}}}}}});
	f.app.call("audio.render", {{"frames", 2000}});
	const std::string button = f.list ? "#list-retrospective" : ".key-retrospective";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(button).empty(); }));
	f.click(of(f.root + button));
	// At the project cursor, which is at the part's start.
	CHECK(f.becomes({{0, 60}, {0, 65}, {g_quarter, 64}, {2 * g_quarter, 62}}));
	CHECK(f.app.call("project.get").at("midiParts").size() == 2);
}

TEST_CASE("with Follow Focus the MIDI editors' solo and recording pause while the project window has the focus", "[ui]")
{
	// 'Edit Solo'/'Record in MIDI Editors' Follow Focus (reference manual p. 1595, #3373).
	const Place place = GENERATE(Place{"lower", "key"}, Place{"lower", "list"}, Place{"inPlace", "key"});
	Fixture f(place);
	// What the UI told the engine last, or nothing.
	const auto suspended = [&]
	{
		Json last;
		const Json log = f.app.call("engine.commandLog");
		for (const Json& entry : log.at("commands"))
			if (entry.at("command") == "editor.suspend")
				last = entry.at("parameters").at("suspended");
		return last;
	};
	// The track list takes the focus, as a press in it gives it.
	const auto project = [&]
	{
		Rml::Context& context = f.shownWindow().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (Rml::Element* list = context.GetDocument(i)->QuerySelector(".track-list listview"); list != nullptr)
				REQUIRE(list->Focus());
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	project();
	CHECK(suspended().is_null()); // off, as by default
	f.app.call("settings.set", {{"key", "editing.soloRecordFollowFocus"}, {"value", true}});
	REQUIRE(f.app.waitUntil([&] { return suspended() == true; }));
	f.focus();
	REQUIRE(f.app.waitUntil([&] { return suspended() == false; }));
	// A menu that has the focus changes nothing: its Record records into the editor's part.
	f.click(of("#menu-bar button[menu=edit-menu]"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#edit-menu"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(suspended() == false);
	f.key("Escape");
	REQUIRE(f.app.waitUntil([&] { return !f.visible("#edit-menu"); }));
	project();
	REQUIRE(f.app.waitUntil([&] { return suspended() == true; }));
	f.app.call("settings.set", {{"key", "editing.soloRecordFollowFocus"}, {"value", false}});
	REQUIRE(f.app.waitUntil([&] { return suspended() == false; }));
}

TEST_CASE("Shift+Delete in a MIDI editor leaves the project's selected tracks and the notes alone, unless the user "
		  "bound it",
	"[ui]")
{
	// #2934: it is Remove Selected Tracks' default key in the project window and the mixer.
	Fixture f(
		GENERATE(Place{"window", "key"}, Place{"lower", "key"}, Place{"inPlace", "key"}, Place{"window", "drum"}));
	const uint64_t empty = f.app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const auto tracks = [&f] { return f.app.call("project.get").at("tracks").size(); };
	const size_t before = tracks();
	REQUIRE(f.app.waitUntil([&f] { return f.app.appUi().trackList() != nullptr; }));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click(of(f.root + f.note(f.a)));
	f.app.appUi().trackList()->select({empty});
	const uint64_t history = f.steps();
	f.key("Shift+Delete");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(tracks() == before); // answered after any command the key sent
	CHECK(f.steps() == history);

	f.app.call("settings.set",
		{{"key", "ui.keyCommands"},
			{"value", Json::array({{{"command", "track.removeSelected"}, {"keys", {"Shift+Delete"}}}})}});
	f.app.shell().step(std::chrono::milliseconds(0));
	f.key("Shift+Delete"); // an empty track goes without a question
	REQUIRE(f.app.waitUntil([&] { return tracks() == before - 1; }));
}

TEST_CASE("Link Project and Lower Zone Editor Cursors links the project window and the lower key editor", "[ui]")
{
	// Reference manual p. 89.
	const Place place = GENERATE(Place{"lower", "key"}, Place{"lower", "drum"});
	Fixture f(place);
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-link-cursors").size() == 1; }));
	CHECK_FALSE(f.has(".key-link-cursors", "checked"));
	const auto quarters = [&]()
	{
		const Json attributes = f.elements(".key-editor-ruler ruler").at(0).at("attributes");
		return std::pair<double, double>{
			std::stod(attributes.at("start").get<std::string>()), std::stod(attributes.at("end").get<std::string>())};
	};
	// The project window shows 0.5 to 1.5 seconds: at 120 BPM quarters 1 to 3. Turning the link on takes that stretch
	// to the lower editor.
	f.display.zoomTo(0.5, 1.5);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click(of(f.root + ".key-link-cursors"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-link-cursors", "checked"); }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const auto [from, to] = quarters();
			return std::abs(from - 1.0) < 1e-3 && std::abs(to - 3.0) < 1e-3;
		}));

	// Zooming the lower editor moves the project window to the same stretch.
	f.run("zoom.in");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const auto [from, to] = quarters();
			const time::TempoMap& tempo = f.display.time().tempo;
			const double start = tempo.toSeconds(std::llround(from * time::g_ticksPerQuarter));
			const double end = tempo.toSeconds(std::llround(to * time::g_ticksPerQuarter));
			return std::abs(f.display.view().start - start) < 1e-3 &&
				std::abs(f.display.view().start + f.display.visibleLength() - end) < 1e-3;
		}));

	// Scrolling the project window moves the lower editor the same way.
	f.display.scrollTo(0.4);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const auto [from, to] = quarters();
			const time::TempoMap& tempo = f.display.time().tempo;
			const auto start = static_cast<double>(tempo.toTicks(0.4));
			const auto end = static_cast<double>(tempo.toTicks(0.4 + f.display.visibleLength()));
			return std::abs(from - (start / time::g_ticksPerQuarter)) < 1e-3 &&
				std::abs(to - (end / time::g_ticksPerQuarter)) < 1e-3;
		}));

	// The Edit command switches it off and on again; with it off the two views are independent.
	f.run("edit.linkProjectCursors");
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-link-cursors", "checked"); }));
	const std::pair<double, double> stopped = quarters();
	f.display.zoomTo(0.1, 0.3);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(quarters() == stopped);
	f.run("edit.linkProjectCursors");
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-link-cursors", "checked"); }));

	// Independent Track Loop turns it off and blocks it (p. 89).
	f.app.call(
		"editor.set", {{"editor", f.editor}, {"trackLoop", true}, {"trackLoopStart", 0}, {"trackLoopEnd", g_bar}});
	const auto linkDisabled = [&]
	{
		const Json found = f.elements(".key-link-cursors");
		return found.size() == 1 && found.at(0).at("attributes").contains("disabled");
	};
	REQUIRE(f.app.waitUntil([&] { return !f.has(".key-link-cursors", "checked") && linkDisabled(); }));
	CHECK(!f.app.keys().canRun("edit.linkProjectCursors", f.shownWindow(), f.zone()));
	f.app.call("editor.set", {{"editor", f.editor}, {"trackLoop", false}});
	REQUIRE(f.app.waitUntil([&] { return !linkDisabled(); }));
	f.click(of(f.root + ".key-link-cursors"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-link-cursors", "checked"); }));
	CHECK(f.steps() == f.history);
}

TEST_CASE("a linked lower key editor leaves the project window's view alone when it shows or changes a part", "[ui]")
{
	// Reference manual p. 89: the project window is where the user works, so selecting another part in it, or moving
	// or lengthening the part the editor shows, leaves the project window's view where it is. The editor takes the
	// project window's stretch as far as its part allows.
	Fixture f(Place{"lower", "key"});
	f.app.call("editor.set", {{"editor", "lower"}, {"keepContents", false}});
	const uint64_t second = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t another = f.app.call("midiPart.add", {{"track", second}, {"position", 2 * g_bar}, {"length", g_bar}})
								 .at("part")
								 .at("id")
								 .get<uint64_t>();
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json parts = f.display.project().value("midiParts", Json::array());
			return std::any_of(parts.begin(), parts.end(), [&](const Json& part) { return part.at("id") == another; });
		}));
	// The project window shows 12 seconds: much more than any part's 2.
	f.display.zoomTo(0.0, 12.0);
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto projectView = [&]()
	{ return std::pair<double, double>{f.display.view().start, f.display.visibleLength()}; };
	const auto quarters = [&]()
	{
		const Json attributes = f.elements(".key-editor-ruler ruler").at(0).at("attributes");
		return std::pair<double, double>{
			std::stod(attributes.at("start").get<std::string>()), std::stod(attributes.at("end").get<std::string>())};
	};
	const auto editorShows = [&](double from, double to)
	{
		return f.app.waitUntil(
			[&]
			{
				const auto [start, end] = quarters();
				return std::abs(start - from) < 1e-3 && std::abs(end - to) < 1e-3;
			});
	};
	const auto projectStays = [&](const std::pair<double, double>& project)
	{
		const auto [start, length] = projectView();
		return std::abs(start - project.first) < 1e-3 && std::abs(length - project.second) < 1e-3;
	};
	REQUIRE(editorShows(0.0, 4.0));
	f.click(of(f.root + ".key-link-cursors"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".key-link-cursors", "checked"); }));
	REQUIRE(editorShows(0.0, 4.0));
	const std::pair<double, double> project = projectView();
	REQUIRE(std::abs(project.first) < 1e-3);
	REQUIRE(std::abs(project.second - 12.0) < 1e-3);
	REQUIRE(projectStays(project));

	// Selecting another part shows it, without the project window zooming in to it.
	f.display.select({another});
	REQUIRE(editorShows(8.0, 12.0));
	REQUIRE(projectStays(project));

	// Moving the part in the project window leaves the project window where it is.
	f.app.call("event.move", {{"events", {another}}, {"ticks", -2 * g_bar}});
	REQUIRE(editorShows(0.0, 4.0));
	REQUIRE(projectStays(project));

	// Lengthening it past the project window's stretch still shows the project window's stretch.
	f.app.call("event.resize", {{"events", {another}}, {"edge", "end"}, {"ticks", 40 * g_quarter}});
	REQUIRE(editorShows(0.0, 24.0));
	REQUIRE(projectStays(project));
}

TEST_CASE("the editor window's key editor has no link cursor button", "[ui]")
{
	Fixture f(Place{"window", "key"});
	CHECK(f.elements(".key-link-cursors").empty());
}

TEST_CASE("the Mackie Control's navigation and zoom buttons act where the focus is", "[ui]")
{
	// Remote Control Devices pp. 51-52: the buttons do what the arrow keys do in the active window, and zoom its
	// view in zoom mode.
	Fixture f(GENERATE(Place{"lower", "key"}, Place{"window", "key"}), ui::Size{1024, 700});
	f.app.call("mackieControl.add");
	const auto press = [&f](const std::vector<int>& notes)
	{
		Json events = Json::array();
		for (const int note : notes)
			events.push_back({{"status", 0x90}, {"channel", 0}, {"data1", note}, {"data2", 127}});
		for (const int note : notes)
			events.push_back({{"status", 0x80}, {"channel", 0}, {"data1", note}, {"data2", 0}});
		f.app.call("mackieControl.remoteInput", {{"events", events}});
	};

	// Right and Left step through the focused editor's notes, as the arrow keys do, not through the project window's
	// events.
	f.select({f.a});
	press({99});
	CHECK(f.app.waitUntil([&] { return f.selection() == Ids{f.b}; }));
	press({98});
	CHECK(f.app.waitUntil([&] { return f.selection() == Ids{f.a}; }));
	f.projectUntouched();

	// Up and Down transpose the editor's selected notes, which is what the keyboard's Up and Down do there, and leave
	// the project window's track selection alone: the buttons press the keys, they don't run track.selectPrevious.
	REQUIRE(f.app.appUi().trackList() != nullptr);
	const Ids tracks = f.app.appUi().trackList()->selection();
	f.select({f.a});
	press({96});
	CHECK(f.becomes({{0, 61}, {g_quarter, 64}, {2 * g_quarter, 62}}));
	press({97});
	CHECK(f.becomes({{0, 60}, {g_quarter, 64}, {2 * g_quarter, 62}}));
	CHECK(f.app.appUi().trackList()->selection() == tracks);
	f.projectUntouched();

	// ZOOM lights its LED, and then Right and Left zoom the editor in and out (p. 52), as its zoom keys do.
	const auto width = [&f] { return f.box(f.note(f.a)).at("width").get<double>(); };
	const double atStart = width();
	press({100});
	press({99});
	CHECK(f.app.waitUntil([&] { return width() > atStart; }));
	const double zoomedIn = width();
	press({98});
	CHECK(f.app.waitUntil([&] { return width() < zoomedIn; }));
	f.projectUntouched();
}
