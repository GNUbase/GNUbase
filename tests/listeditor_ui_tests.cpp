// SPDX-License-Identifier: GPL-3.0-or-later
// The list editor in the app (#130, docs/features/list-editor.md), driven with ui::Automation as MCP's UI tools drive
// it: Open List Editor, the event list with every event type, editing values of several events, the MIDI SysEx Editor,
// the filters bar and the Focus menu, the draw, erase and mute tools, moving events and the value display, the window
// layout and the status line, and gestures released outside the editor or never released. tests/listeditor_tests.cpp
// checks the engine's side.
#include "engine/midi/chords.h"
#include "engine/midi/midivalues.h"
#include "engine/time/tempomap.h"
#include "testutils/commandholds.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/pseudolocale.h"
#include "ui/rmlui.h"
#include "ui/timeformat.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;
	constexpr int64_t g_bar = 4 * g_quarter;
	constexpr double g_maxController = 4294967295.0;

	ui::Target of(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	double controller(int value)
	{
		return engine::midi::controllerFromMidi1(static_cast<uint8_t>(value)) / g_maxController;
	}

	std::string row(const std::string& kind, uint64_t id)
	{
		return ".list-editor-rows .list-row[" + kind + "=\"" + std::to_string(id) + "\"]";
	}

	// A MIDI track with a one-bar part at the project start, with a note and a controller event of each type, open in
	// the list editor through Open List Editor.
	struct Fixture
	{
		// The app, in pseudo mode for the audit of the editor's text.
		explicit Fixture(bool pseudo = false) : app({1400, 800}, pseudo), display(app.appUi().showProject())
		{
			track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
			part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}, {"name", "Keys"}})
					   .at("part")
					   .at("id")
					   .get<uint64_t>();
			const Json notes = app.call("note.add",
				{{"part", part},
					{"notes",
						Json::array({{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 64},
										 {"velocity", 80.0 / 127.0}},
							{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 64.0 / 127.0}}})}});
			high = notes.at("notes").at(0).at("id").get<uint64_t>();
			low = notes.at("notes").at(1).at("id").get<uint64_t>();
			const Json controllers = app.call("controller.add",
				{{"part", part},
					{"controllers",
						Json::array({{{"position", 0}, {"number", 7}, {"value", controller(100)}},
							{{"position", 2 * g_quarter}, {"type", "program"}, {"number", 5}, {"channel", 1}},
							{{"position", 2 * g_quarter}, {"type", "pitchBend"},
								{"value", engine::midi::pitchBendFromMidi1(8192 + 4096) / g_maxController}},
							{{"position", 3 * g_quarter}, {"type", "channelPressure"}, {"value", controller(50)}},
							{{"position", 3 * g_quarter}, {"type", "polyPressure"}, {"number", 62},
								{"value", controller(40)}},
							{{"position", (3 * g_quarter) + 1}, {"type", "sysEx"},
								{"data", {0xF0, 0x41, 0x10, 0xF7}}}})}});
			for (const Json& each : controllers.at("controllers"))
				events.push_back(each.at("id").get<uint64_t>());
			REQUIRE(app.waitUntil([&] { return display.project().at("midiParts").size() == 1; }));
			display.select({part});
			app.shell().step(std::chrono::milliseconds(0));
			app.keys().run("editor.openList", Json::object(), app.main(), nullptr);
			REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
			window = app.appUi().editorWindowId();
			// The rows can show before the editor has the answers to all it asked for while opening, e.g. its view
			// again, which shows the rows once more: until then a test's count of what the editor does isn't its own.
			REQUIRE(app.waitUntil([&] { return types().size() == 8 && app.appUi().binding().waiting() == 0; }));
		}

		Json elements(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); }

		Json box(const std::string& selector) { return elements(selector).at(0).at("box"); }

		bool has(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			if (found.empty())
				return false;
			const Json names = found.at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), name) != names.end();
		}

		// The rows' event types, from the top.
		std::vector<std::string> types()
		{
			std::vector<std::string> shown;
			for (const Json& each : elements(".list-editor-rows .list-row"))
				shown.push_back(each.at("attributes").value("type", ""));
			return shown;
		}

		std::string cell(const std::string& selector, const std::string& field)
		{
			const Json found = elements(selector + " textdisplay[field=" + field + "]");
			return found.empty() ? "" : found.at(0).at("attributes").value("value", "");
		}

		Json event(const char* key, uint64_t id)
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("midiParts").at(0).at(key))
				if (each.at("id") == id)
					return each;
			return nullptr;
		}

		Json view() { return app.call("editor.get", {{"editor", "window"}}); }

		void click(const ui::Target& target, int count = 1, const std::vector<std::string>& modifiers = {})
		{
			app.ui().click(window, target, ui::MouseButton::Left, count, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void type(const std::string& selector, const std::string& text, const std::string& enter = "Enter")
		{
			click(of(selector), 2);
			app.ui().key(window, "Mod+A");
			app.ui().text(window, text);
			app.ui().key(window, enter);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// A point of a lane, the event display's or the value display's, at a fraction of its width.
		ui::Target at(const std::string& lane, double fraction)
		{
			const Json shown = box(lane);
			const double x = shown.at("x").get<double>() + (fraction * shown.at("width").get<double>());
			const double y = shown.at("y").get<double>() + (std::min(shown.at("height").get<double>(), 20.0) / 2.0);
			return {"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
		}

		// Time past a double click, so that the next click makes none with the one before it.
		static void apart()
		{
			auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
			REQUIRE(clock != nullptr);
			clock->advance(1.0);
		}

		void tool(const std::string& name)
		{
			click(of(".list-tool[list-tool=" + name + "]"));
			REQUIRE(has(".list-tool[list-tool=" + name + "]", "checked"));
		}

		// The vertical middle of the element, and the place in a lane at a fraction of its width, in the window's
		// pixels.
		int middle(const std::string& selector)
		{
			const Json shown = box(selector);
			return static_cast<int>(std::lround(shown.at("y").get<double>() + (shown.at("height").get<double>() / 2)));
		}

		int xAt(const std::string& lane, double fraction)
		{
			const Json shown = box(lane);
			return static_cast<int>(
				std::lround(shown.at("x").get<double>() + (fraction * shown.at("width").get<double>())));
		}

		static ui::Target point(int x, int y) { return {"", 0, ui::Point{x, y}}; }

		// The right end of the editor window's toolbar's empty space, where a click does nothing.
		int spare()
		{
			const Json shown = box(".midi-editor-toolbar .spacer");
			return static_cast<int>(std::lround(shown.at("x").get<double>() + shown.at("width").get<double>() - 5));
		}

		// Where a drag picks up the note's event in the event display, and the place half the event display further.
		ui::Point grip(uint64_t note)
		{
			const Json shown = box(row("note", note) + " .list-event");
			return {static_cast<int>(std::lround(shown.at("x").get<double>() + 10)),
				static_cast<int>(std::lround(shown.at("y").get<double>() + (shown.at("height").get<double>() / 2)))};
		}

		int halfway(uint64_t note)
		{
			return grip(note).x +
				static_cast<int>(
					std::lround(box(row("note", note) + " .list-event-lane").at("width").get<double>() / 2));
		}

		size_t steps() { return app.call("history.get").at("steps").size(); }

		size_t notes() { return app.call("project.get").at("midiParts").at(0).at("notes").size(); }

		// The value display's bar of the row, as a fraction of its lane.
		double bar(const std::string& selector)
		{
			return box(selector + " .list-value").at("width").get<double>() /
				box(selector + " .list-value-lane").at("width").get<double>();
		}

		// Selects a note with a click on its row and waits for the engine's view: whatever the list editor sent before
		// has arrived then.
		void settle(uint64_t note)
		{
			click(of(row("note", note) + " .list-type"));
			REQUIRE(app.waitUntil(
				[&]
				{
					const Json selection = view().at("selection");
					return selection.size() == 1 && selection.at(0).value("note", uint64_t{0}) == note;
				}));
		}

		// The editor window's context: through it a test presses a button and keeps it down, as a mouseup lost
		// outside the window leaves it, where RmlUi has no element to send the mouseup to, or moves the mouse in
		// steps of its own.
		Rml::Context& context()
		{
			const ui::Window* shown = app.shell().find(app.appUi().editorWindowId());
			if (shown == nullptr)
				throw std::logic_error("the editor window doesn't show");
			return shown->context();
		}

		void press(int x, int y)
		{
			context().ProcessMouseMove(x, y, 0);
			context().ProcessMouseButtonDown(0, 0);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void moveTo(int x, int y)
		{
			context().ProcessMouseMove(x, y, 0);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// More rows than the editor shows.
		void fillList()
		{
			Json controllers = Json::array();
			for (int i = 0; i < 60; ++i)
				controllers.push_back({{"position", i + 1}, {"number", 1}, {"value", controller(i)}});
			app.call("controller.add", {{"part", part}, {"controllers", controllers}});
			REQUIRE(app.waitUntil([&] { return types().size() == 68; }));
		}

		// Pans the list up with a finger on the type column, where a press starts no gesture, and returns how far the
		// rows went. before runs right before the touch, with no frame in between.
		double pan(const std::function<void()>& before = {})
		{
			const std::string first = row("note", low);
			const Json type = box(first + " .list-type");
			const auto x = static_cast<float>(type.at("x").get<double>() + (type.at("width").get<double>() / 2));
			const auto y = static_cast<float>(middle(first) + 200);
			const double top = box(first).at("y").get<double>();
			const auto touch = [x](float at) { return Rml::TouchList{Rml::Touch{1, Rml::Vector2f(x, at)}}; };
			Rml::Context& shown = context();
			if (before)
				before();
			shown.ProcessTouchStart(touch(y), 0);
			for (const float moved : {30.0F, 60.0F, 90.0F})
				shown.ProcessTouchMove(touch(y - moved), 0);
			shown.ProcessTouchEnd(touch(y - 90.0F), 0);
			app.shell().step(std::chrono::milliseconds(0));
			return top - box(first).at("y").get<double>();
		}

		test::UiApp app;
		ui::EventDisplay& display;
		std::optional<ui::WindowId> window;
		uint64_t track = 0;
		uint64_t part = 0;
		uint64_t low = 0;
		uint64_t high = 0;
		std::vector<uint64_t> events; // volume, program, pitch bend, aftertouch, poly pressure, SysEx
	};
}

TEST_CASE("Open List Editor lists every event of the selected parts in playback order with its values", "[ui]")
{
	Fixture f;
	CHECK(f.app.keys().keysFor("editor.openList").empty()); // Mod+G groups events (#2908)
	CHECK(
		f.app.ui().dom(std::nullopt, "#midi-menu menuitem[command=\"editor.openList\"]", 0).at("elements").size() == 1);
	CHECK(f.view().at("content") == "list");
	CHECK(f.elements(".key-editor").empty());
	CHECK(f.types() ==
		std::vector<std::string>{
			"note", "controller", "note", "program", "pitchBend", "channelPressure", "polyPressure", "sysEx"});
	const std::string note = row("note", f.low);
	CHECK(f.elements(note + " .list-type").at(0).value("text", "") == "Note");
	CHECK(f.cell(note, "start") == "0001.01.01.000");
	CHECK(f.cell(note, "end") == "0001.02.01.000");
	CHECK(f.cell(note, "length") == "0000.01.00.000");
	CHECK(f.cell(note, "subtype") == "C3");
	CHECK(f.cell(note, "value") == "64");
	CHECK(f.cell(note, "secondary") == "64");
	CHECK(f.cell(note, "channel") == "1");
	const std::string volume = row("controller", f.events[0]);
	CHECK(f.cell(volume, "subtype") == "7");
	CHECK(f.cell(volume, "value") == "100");
	CHECK(f.cell(volume, "end").empty());
	CHECK(f.cell(row("controller", f.events[1]), "subtype") == "5");
	CHECK(f.cell(row("controller", f.events[1]), "channel") == "2");
	CHECK(f.cell(row("controller", f.events[2]), "subtype") == "4096");
	CHECK(f.cell(row("controller", f.events[3]), "subtype") == "50");
	CHECK(f.cell(row("controller", f.events[4]), "subtype") == "D3");
	CHECK(f.cell(row("controller", f.events[4]), "value") == "40");
	CHECK(f.cell(row("controller", f.events[5]), "attributes") == "F0 41 10 F7");
	CHECK(f.cell(row("controller", f.events[5]), "channel").empty());

	// The event display shows each event at its time; the value display the velocity as a bar (p. 1252).
	const Json lane = f.box(note + " .list-event-lane");
	const Json second = f.box(row("note", f.high) + " .list-event");
	CHECK(std::abs(second.at("x").get<double>() -
			  (lane.at("x").get<double>() + (lane.at("width").get<double>() / 4))) <= 1.5);
	CHECK(std::abs(second.at("width").get<double>() - (lane.at("width").get<double>() / 4)) <= 1.5);
	const Json values = f.box(note + " .list-value-lane");
	CHECK(std::abs(f.box(note + " .list-value").at("width").get<double>() -
			  (values.at("width").get<double>() * 64 / 127)) <= 1.5);
	CHECK(f.elements(row("controller", f.events[5]) + " .list-value").empty());

	// Once it is closed, Open/Close Editor opens the key editor, in the window with Double-click opens Editor in a
	// Window (p. 1603).
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.app.call("settings.set", {{"key", "editing.doubleClickOpensEditorIn"}, {"value", "window"}});
	f.app.keys().run("editor.openClose", Json::object(), f.app.main(), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() != nullptr; }));
	f.window = f.app.appUi().editorWindowId();
	REQUIRE(f.app.waitUntil([&] { return !f.elements(".key-editor").empty(); }));
	CHECK(f.elements(".list-editor").empty());
}

TEST_CASE("the list editor shows, filters, draws and edits registered and assignable controller events", "[ui]")
{
	// #2331, pp. 1251-1254: they show with their type, the parameter number as Subtype and the data entry as Main
	// Value, the filters bar hides them, Insert Event Type draws them, and their values can be typed.
	Fixture f;
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				Json::array(
					{{{"position", 0}, {"type", "registered"}, {"number", 16383}, {"value", 0.5}, {"channel", 2}},
						{{"position", g_quarter}, {"type", "assignable"}, {"number", 5}, {"value", 1.0}}})}});
	const uint64_t registered = added.at("controllers").at(0).at("id").get<uint64_t>();
	const uint64_t assignable = added.at("controllers").at(1).at("id").get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 10 && f.app.appUi().binding().waiting() == 0; }));

	const std::string reg = row("controller", registered);
	const std::string ass = row("controller", assignable);
	CHECK(f.elements(reg + " .list-type").at(0).value("text", "") == "Registered");
	CHECK(f.cell(reg, "subtype") == "16383");
	CHECK(f.cell(reg, "value") == "8192"); // 0.5 of the data entry's 14 bits
	CHECK(f.cell(reg, "channel") == "3");
	CHECK(!f.elements(reg + " .list-value").empty()); // the value display's bar
	CHECK(f.elements(ass + " .list-type").at(0).value("text", "") == "Assignable");
	CHECK(f.cell(ass, "subtype") == "5");
	CHECK(f.cell(ass, "value") == "16383");

	// The filters bar hides the type (p. 1254).
	f.click(of(".list-filter[event-type=registered]"));
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 9; }));
	CHECK(f.has(".list-filter[event-type=registered]", "checked"));
	f.click(of(".list-filter[event-type=registered]"));
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 10; }));

	// The Insert Event Type menu draws one (p. 1254).
	f.tool("draw");
	f.click(of("#list-insert-type"));
	f.click(of("#list-insert-type-menu menuitem[insert-type=assignable]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#list-insert-type").at(0).value("text", "") == "Assignable"; }));
	f.click(f.at(".list-filler .list-event-lane", 0.51));
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 11; }));
	const Json drawn = f.app.call("project.get").at("midiParts").at(0).at("controllers").back();
	CHECK(drawn.at("type") == "assignable");
	CHECK(drawn.at("number") == 0);
	CHECK(std::abs(drawn.at("value").get<double>() - 0.5) < 0.001); // the middle of the data entry's 14 bits

	// A typed Subtype and Main Value edit the event, with Ctrl (Cmd) to the value (p. 1254).
	f.type(reg + " textdisplay[field=subtype]", "259", "Ctrl+Enter");
	REQUIRE(f.app.waitUntil([&] { return f.event("controllers", registered).at("number") == 259; }));
	REQUIRE(f.app.waitUntil([&] { return f.cell(reg, "subtype") == "259"; }));
	f.type(reg + " textdisplay[field=value]", "16383", "Ctrl+Enter");
	REQUIRE(f.app.waitUntil([&] { return f.event("controllers", registered).at("value").get<double>() == 1.0; }));
	REQUIRE(f.app.waitUntil([&] { return f.cell(reg, "value") == "16383"; }));
}

TEST_CASE("the list editor shows, draws, filters and edits text, lyrics and SMF events", "[ui]")
{
	// #719, pp. 1251-1254: their text or bytes are their Attributes, an SMF event's meta type its Subtype; they have
	// no channel and no value.
	Fixture f;
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				Json::array({{{"position", 0}, {"type", "text"}, {"text", "Intro"}},
					{{"position", g_quarter}, {"type", "smf"}, {"number", 0x7F}, {"data", {0x00, 0x21}}}})}});
	const uint64_t text = added.at("controllers").at(0).at("id").get<uint64_t>();
	const uint64_t smf = added.at("controllers").at(1).at("id").get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 10 && f.app.appUi().binding().waiting() == 0; }));

	const std::string textRow = row("controller", text);
	const std::string smfRow = row("controller", smf);
	CHECK(f.elements(textRow + " .list-type").at(0).value("text", "") == "Text");
	CHECK(f.cell(textRow, "attributes") == "Intro");
	CHECK(f.cell(textRow, "channel").empty());
	CHECK(f.elements(textRow + " .list-value").empty());
	CHECK(f.elements(smfRow + " .list-type").at(0).value("text", "") == "SMF");
	CHECK(f.cell(smfRow, "subtype") == "127");
	CHECK(f.cell(smfRow, "attributes") == "00 21");

	// Typed text and bytes in hexadecimal edit them (p. 1252).
	f.type(textRow + " textdisplay[field=attributes]", "Chorus");
	REQUIRE(f.app.waitUntil([&] { return f.event("controllers", text).at("text") == "Chorus"; }));
	f.type(smfRow + " textdisplay[field=attributes]", "01 7f FF");
	REQUIRE(f.app.waitUntil([&] { return f.event("controllers", smf).at("data") == Json{1, 127, 255}; }));
	REQUIRE(f.app.waitUntil([&] { return f.cell(smfRow, "attributes") == "01 7F FF"; }));
	f.type(smfRow + " textdisplay[field=subtype]", "33");
	REQUIRE(f.app.waitUntil([&] { return f.event("controllers", smf).at("number") == 33; }));

	// The Insert Event Type menu draws a lyrics event, and the filters bar hides it (p. 1254).
	f.tool("draw");
	f.click(of("#list-insert-type"));
	f.click(of("#list-insert-type-menu menuitem[insert-type=lyrics]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#list-insert-type").at(0).value("text", "") == "Lyrics"; }));
	f.click(f.at(".list-filler .list-event-lane", 0.51));
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 11; }));
	const Json drawn = f.app.call("project.get").at("midiParts").at(0).at("controllers").back();
	CHECK(drawn.at("type") == "lyrics");
	CHECK(drawn.at("text") == "");
	f.click(of(".list-filter[event-type=lyrics]"));
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 10; }));
}

TEST_CASE("the draw tool shows the pencil over the event display and the erase tool the eraser over the rows", "[ui]")
{
	Fixture f;
	const std::string note = row("note", f.low);
	const auto pointer = [&f](const ui::Target& at)
	{
		f.app.ui().move(f.window, at);
		f.app.shell().step(std::chrono::milliseconds(0));
		return f.app.ui().windows().at("cursor").get<std::string>();
	};
	CHECK(pointer(f.at(note + " .list-event-lane", 0.7)).empty());
	f.tool("draw");
	CHECK(pointer(f.at(note + " .list-event-lane", 0.7)) == "tool-draw");
	CHECK(pointer(f.at(".list-filler .list-event-lane", 0.5)) == "tool-draw"); // the empty row under the events
	CHECK(pointer(of(note + " .list-type")).empty());
	f.tool("erase");
	CHECK(pointer(of(note + " .list-type")) == "tool-erase");
	CHECK(pointer(f.at(note + " .list-value-lane", 0.5)) == "tool-erase");
	CHECK(pointer(f.at(".list-filler .list-event-lane", 0.5)).empty());
	f.tool("objectSelection");
	CHECK(pointer(of(note + " .list-type")).empty());
	// A note's Attributes cell, which a click opens the articulations' menu from (p. 1291), shows the pointing hand,
	// a controller's, which a click doesn't open, the arrow (#1857).
	CHECK(pointer(of(note + " textdisplay[field=attributes]")) == "pointer");
	CHECK(pointer(of(row("controller", f.events.at(0)) + " textdisplay[field=attributes]")).empty());
	CHECK(pointer(of(note + " textdisplay[field=start]")).empty());

	// The rows of a part that isn't editable keep the arrow under the erase tool, as a press there deletes nothing.
	const auto second = f.app.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}})
							.at("part")
							.at("id")
							.get<uint64_t>();
	const auto other =
		f.app
			.call("note.add",
				{{"part", second},
					{"notes",
						Json::array(
							{{{"position", 0}, {"length", g_quarter}, {"pitch", 67}, {"velocity", 50.0 / 127.0}}})}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {f.part, second}}});
	f.app.call("editor.set", {{"editor", "window"}, {"activePart", f.part}, {"editingMode", "activePart"}});
	REQUIRE(f.app.waitUntil([&] { return f.has(row("note", other), "inactive"); }));
	f.tool("erase");
	CHECK(pointer(of(row("note", other) + " .list-type")).empty());
	CHECK(pointer(of(note + " .list-type")) == "tool-erase");
}

TEST_CASE("values typed into the event list change the selected events, by as much or to the same value", "[ui]")
{
	Fixture f;
	const std::string low = row("note", f.low);
	const std::string high = row("note", f.high);
	f.click(of(low + " .list-type"));
	f.click(of(high + " .list-type"), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selection").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(high, "selected"); }));

	// The other selected notes keep their distance (p. 1254).
	f.type(low + " textdisplay[field=value]", "70");
	REQUIRE(f.app.waitUntil([&] { return f.cell(high, "value") == "86"; }));
	CHECK(f.cell(low, "value") == "70");
	f.type(low + " textdisplay[field=subtype]", "D3");
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.high).at("pitch") == 66; }));
	CHECK(f.event("notes", f.low).at("pitch") == 62);
	// With Ctrl (Cmd) every selected note takes the value.
	f.type(low + " textdisplay[field=value]", "100", "Ctrl+Enter");
	REQUIRE(f.app.waitUntil([&] { return f.cell(high, "value") == "100"; }));
	CHECK(f.cell(low, "value") == "100");

	// A start typed moves the event, and the list sorts it again (p. 1251); a selected controller event moves alone.
	const std::string volume = row("controller", f.events[0]);
	f.click(of(volume + " .list-type"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 1; }));
	f.type(volume + " textdisplay[field=start]", "1.3.1.0");
	REQUIRE(f.app.waitUntil([&] { return f.event("controllers", f.events[0]).at("position") == 2 * g_quarter; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.types() ==
				std::vector<std::string>{
					"note", "note", "controller", "program", "pitchBend", "channelPressure", "polyPressure", "sysEx"};
		}));
	CHECK(f.event("notes", f.low).at("position") == 0);
	f.type(row("controller", f.events[2]) + " textdisplay[field=subtype]", "-8192");
	REQUIRE(f.app.waitUntil([&] { return f.event("controllers", f.events[2]).at("value") == 0.0; }));
}

TEST_CASE("the MIDI SysEx Editor edits a SysEx message, imports and exports it", "[ui]")
{
	Fixture f;
	const std::string sysEx = row("controller", f.events[5]);
	const auto open = [&f] { return !f.elements("#sysex-editor-dialog").empty(); };
	const auto bytes = [&f]
	{
		std::vector<std::string> shown;
		for (const Json& each : f.elements("#sysex-editor-bytes .sysex-byte"))
			shown.push_back(each.value("text", ""));
		return shown;
	};
	const auto field = [&f](const std::string& name)
	{ return f.elements("#sysex-editor-" + name).at(0).at("attributes").value("value", ""); };
	const auto byte = [](int index)
	{ return "#sysex-editor-bytes .sysex-byte[index=\"" + std::to_string(index) + "\"]"; };
	const auto typeInto = [&f](const std::string& name, const std::string& text)
	{
		f.click(of("#sysex-editor-" + name));
		f.app.ui().key(f.window, "Mod+A");
		f.app.ui().text(f.window, text);
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	using Bytes = std::vector<std::string>;

	// A click on the Attributes column opens it with the message and the byte after the F0 selected, in hexadecimal,
	// ASCII, decimal and binary (reference manual p. 1258). In the list, the column takes no typing (p. 1255).
	CHECK(f.elements(sysEx + " textdisplay[field=attributes]").at(0).at("attributes").contains("disabled"));
	f.click(of(sysEx + " textdisplay[field=attributes]"));
	REQUIRE(f.app.waitUntil(open));
	CHECK(bytes() == Bytes{"F0", "41", "10", "F7"});
	CHECK(f.has(byte(2), "selected"));
	CHECK(f.elements("#sysex-editor-bytes .sysex-address").at(0).value("text", "") == "0000");
	CHECK(field("hex") == "41");
	CHECK(field("ascii") == "A");
	CHECK(field("decimal") == "65");
	CHECK(field("binary") == "1000001");

	// The display has the focus when the dialog opens, so two hexadecimal digits typed in the message itself replace
	// the selected byte (p. 1258), as the fields do; half a byte changes nothing.
	f.app.ui().key(f.window, "4");
	CHECK(bytes() == Bytes{"F0", "41", "10", "F7"});
	f.app.ui().key(f.window, "2");
	CHECK(bytes() == Bytes{"F0", "42", "10", "F7"});
	CHECK(field("hex") == "42");
	CHECK(field("ascii") == "B");

	// A value typed into a field changes the byte and the other fields; one that isn't a byte of 0-127 changes
	// nothing.
	typeInto("decimal", "66");
	CHECK(bytes() == Bytes{"F0", "42", "10", "F7"});
	CHECK(field("hex") == "42");
	CHECK(field("ascii") == "B");
	typeInto("ascii", "C");
	CHECK(field("binary") == "1000011");
	typeInto("ascii", " ");
	CHECK(field("hex") == "20");
	typeInto("binary", "1111111");
	CHECK(field("hex") == "7F");
	typeInto("hex", "G");
	CHECK(bytes() == Bytes{"F0", "7F", "10", "F7"});

	// A byte typed in the main display replaces the selected byte (p. 1258): two hexadecimal digits, the fields
	// following it; half a byte, a key that isn't hexadecimal, the F7 and a value above 127 change nothing.
	f.click(of(byte(2)));
	f.app.ui().key(f.window, "4");
	CHECK(bytes() == Bytes{"F0", "7F", "10", "F7"});
	f.app.ui().key(f.window, "2");
	CHECK(bytes() == Bytes{"F0", "42", "10", "F7"});
	CHECK(field("hex") == "42");
	CHECK(field("ascii") == "B");
	f.click(of(byte(2)));
	f.app.ui().key(f.window, "G");
	CHECK(bytes() == Bytes{"F0", "42", "10", "F7"});
	f.app.ui().key(f.window, "8");
	f.app.ui().key(f.window, "0");
	CHECK(bytes() == Bytes{"F0", "42", "10", "F7"});
	f.click(of(byte(2)));
	f.app.ui().key(f.window, "Num3");
	f.app.ui().key(f.window, "Num0");
	CHECK(bytes() == Bytes{"F0", "30", "10", "F7"});
	f.click(of(byte(2)));
	f.app.ui().key(f.window, "4");
	f.click(of(byte(3)));
	CHECK(bytes() == Bytes{"F0", "30", "10", "F7"});
	f.click(of(byte(4)));
	f.app.ui().key(f.window, "4");
	CHECK(bytes() == Bytes{"F0", "30", "10", "F7"});
	f.click(of(byte(2)));
	f.app.ui().key(f.window, "4");
	f.app.ui().key(f.window, "a");
	CHECK(bytes() == Bytes{"F0", "4A", "10", "F7"});
	f.click(of(byte(2)));
	f.app.ui().key(f.window, "7");
	f.app.ui().key(f.window, "f");
	CHECK(bytes() == Bytes{"F0", "7F", "10", "F7"});

	// A click in the display clears a half byte, including one that selects nothing: an address, the F0 and the empty
	// area below the lines.
	f.click(of(byte(2)));
	f.app.ui().key(f.window, "4");
	typeInto("decimal", "10");
	f.click(of("#sysex-editor-bytes .sysex-address"));
	f.app.ui().key(f.window, "2");
	CHECK(bytes() == Bytes{"F0", "0A", "10", "F7"});
	f.click(of(byte(2)));
	f.app.ui().key(f.window, "4");
	f.click(of(byte(1)));
	f.app.ui().key(f.window, "2");
	CHECK(bytes() == Bytes{"F0", "0A", "10", "F7"});
	const Json shown = f.box("#sysex-editor-bytes");
	const int emptyX = static_cast<int>(shown.at("x").get<double>() + (shown.at("width").get<double>() / 2));
	const int emptyY = static_cast<int>(shown.at("y").get<double>() + shown.at("height").get<double>() - 5);
	f.click(of(byte(2)));
	f.app.ui().key(f.window, "4");
	f.click(ui::Target{"", 0, ui::Point{emptyX, emptyY}});
	f.app.ui().key(f.window, "2");
	CHECK(bytes() == Bytes{"F0", "0A", "10", "F7"});
	f.click(of(byte(2)));
	f.app.ui().key(f.window, "7");
	f.app.ui().key(f.window, "F");
	CHECK(bytes() == Bytes{"F0", "7F", "10", "F7"});

	// Insert adds a byte before the selected one, also before the F7, Delete removes the selected byte; the F0 can't be
	// selected, the F7 not deleted, and a ninth byte starts the next line.
	f.click(of(byte(3)));
	CHECK(field("hex") == "10");
	f.click(of("#sysex-editor-insert"));
	CHECK(bytes() == Bytes{"F0", "7F", "00", "10", "F7"});
	f.click(of(byte(5)));
	CHECK(field("hex") == "F7");
	CHECK(field("ascii").empty());
	CHECK(field("decimal") == "247");
	CHECK(field("binary") == "11110111");
	f.click(of("#sysex-editor-insert"));
	f.click(of("#sysex-editor-insert"));
	f.click(of("#sysex-editor-insert"));
	f.click(of("#sysex-editor-insert"));
	CHECK(bytes() == Bytes{"F0", "7F", "00", "10", "00", "00", "00", "00", "F7"});
	CHECK(f.elements("#sysex-editor-bytes .sysex-address").at(1).value("text", "") == "0008");
	f.click(of(byte(9)));
	f.click(of("#sysex-editor-delete"));
	CHECK(bytes().size() == 9);
	f.click(of(byte(1)));
	CHECK(f.has(byte(9), "selected"));
	f.click(of(byte(3)));
	for (int i = 0; i < 7; ++i)
		f.click(of("#sysex-editor-delete"));
	CHECK(bytes() == Bytes{"F0", "7F", "F7"});

	// Export writes the editor's message into a .syx file, Import reads the first message of one.
	const test::TempDir folder;
	const auto answer = [&f](const std::filesystem::path& file)
	{
		REQUIRE(f.app.waitUntil([&f] { return f.app.shell().fileDialogs().size() == 1; }));
		f.app.shell().answerFileDialog(f.app.shell().fileDialogs().begin()->first, {file});
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	f.click(of("#sysex-editor-export"));
	answer(folder.path() / "dump");
	std::ifstream in(folder.path() / "dump.syx", std::ios::binary);
	CHECK(std::vector<unsigned char>{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()} ==
		std::vector<unsigned char>{0xF0, 0x7F, 0xF7});
	{
		std::ofstream out(folder.path() / "import.syx", std::ios::binary);
		out << "\xF0\x43\x10\x4C\xF7\xF0\x41\xF7";
	}
	f.click(of("#sysex-editor-import"));
	answer(folder.path() / "import.syx");
	CHECK(bytes() == Bytes{"F0", "43", "10", "4C", "F7"});
	// A file without a message keeps the bytes and says why.
	{
		std::ofstream out(folder.path() / "empty.syx", std::ios::binary);
		out << "";
	}
	f.click(of("#sysex-editor-import"));
	answer(folder.path() / "empty.syx");
	CHECK(bytes() == Bytes{"F0", "43", "10", "4C", "F7"});
	CHECK_FALSE(f.elements("#sysex-editor-message").at(0).value("text", "").empty());

	// OK sets the message, in one undo step.
	const size_t before = f.steps();
	f.click(of("#sysex-editor-ok"));
	REQUIRE(f.app.waitUntil([&] { return !open(); }));
	REQUIRE(f.app.waitUntil(
		[&] { return f.event("controllers", f.events[5]).at("data") == Json::array({0xF0, 0x43, 0x10, 0x4C, 0xF7}); }));
	CHECK(f.steps() == before + 1);
	REQUIRE(f.app.waitUntil([&] { return f.cell(sysEx, "attributes") == "F0 43 10 4C F7"; }));

	// Cancel drops the changes.
	f.click(of(sysEx + " textdisplay[field=attributes]"));
	REQUIRE(f.app.waitUntil(open));
	f.click(of("#sysex-editor-delete"));
	CHECK(bytes() == Bytes{"F0", "10", "4C", "F7"});
	f.click(of("#sysex-editor-cancel"));
	REQUIRE(f.app.waitUntil([&] { return !open(); }));
	CHECK(f.event("controllers", f.events[5]).at("data") == Json::array({0xF0, 0x43, 0x10, 0x4C, 0xF7}));
	CHECK(f.steps() == before + 1);
}

TEST_CASE("the list editor of the lower zone opens in a window of its own, beside the editor window (#719)", "[ui]")
{
	test::UiApp app({1400, 800});
	auto& display = app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
							  .at("part")
							  .at("id")
							  .get<uint64_t>();
	app.call("note.add",
		{{"part", part},
			{"notes",
				Json::array({{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 64.0 / 127.0}}})}});
	REQUIRE(app.waitUntil([&] { return display.project().at("midiParts").size() == 1; }));

	// The key editor in the editor window, and the list editor in the lower zone, whose Open in Separate Window moves
	// it to the list editor's window of its own (p. 1196): both show at once (#719).
	app.call("editor.open", {{"editor", "window"}, {"parts", {part}}});
	app.call("editor.open", {{"editor", "lower"}, {"parts", {part}}, {"content", "list"}});
	REQUIRE(app.waitUntil(
		[&]
		{
			ui::MidiEditor* lower = app.appUi().lowerZoneEditor();
			return app.appUi().editorWindow() != nullptr && lower != nullptr && lower->listEditor() != nullptr;
		}));
	REQUIRE(app.waitUntil(
		[&] { return app.ui().dom(std::nullopt, "#lower-zone #editor-move", 0).at("elements").size() == 1; }));
	app.ui().click(std::nullopt, {"#lower-zone #editor-move", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return app.appUi().listEditorWindow() != nullptr; }));
	// Its window shows the list editor, which is what the view shows (p. 1243).
	const Json listView = app.call("editor.get", {{"editor", "listWindow"}});
	CHECK(listView.at("open") == true);
	CHECK(listView.at("content") == "list");
	CHECK(app.appUi().listEditorWindow()->listEditor() != nullptr);
	// The editor window keeps the key editor, and the lower zone's editor closed with the move.
	CHECK(app.call("editor.get", {{"editor", "window"}}).at("content") == "key");
	CHECK(app.appUi().editorWindow() != nullptr);
	CHECK(app.appUi().editorWindow()->keyEditor() != nullptr);
	CHECK(app.call("editor.get", {{"editor", "lower"}}).at("open") == false);
	const ui::WindowId list = app.appUi().listEditorWindowId();
	REQUIRE(
		app.waitUntil([&] { return app.ui().dom(list, ".list-editor-rows .list-row", 0).at("elements").size() == 1; }));
	// Open in Lower Zone puts it back and closes its window (p. 1198), the editor window's key editor staying.
	app.ui().click(list, {"#editor-move", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return app.appUi().listEditorWindow() == nullptr; }));
	CHECK(app.call("editor.get", {{"editor", "lower"}}).at("content") == "list");
	CHECK(app.call("editor.get", {{"editor", "lower"}}).at("open") == true);
	CHECK(app.call("editor.get", {{"editor", "window"}}).at("content") == "key");
}

TEST_CASE("a new project closes the MIDI SysEx Editor of the old project's SysEx event", "[ui]")
{
	Fixture f;
	// In the lower zone the dialog is in the main window, which stays: OK would set the new project's event with the
	// old one's ids.
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	f.window.reset();
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
	f.app.call("editor.set", {{"editor", "lower"}, {"content", "list"}});
	const std::string attributes = row("controller", f.events[5]) + " textdisplay[field=attributes]";
	REQUIRE(f.app.waitUntil([&] { return !f.elements(attributes).empty(); }));
	f.click(of(attributes));
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#sysex-editor-dialog").empty(); }));
	f.app.call("project.new");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#sysex-editor-dialog").empty(); }));
}

TEST_CASE("the filters bar hides event types and the Focus menu shows the selected event's kind", "[ui]")
{
	Fixture f;
	// A filter hides its type; Ctrl (Cmd) shows that type alone, and again all of them (p. 1254).
	// Rendering the rows again without a new project keeps the time context that show built.
	const uint64_t builds = ui::projectTimeBuilds();
	f.click(of(".list-filter[event-type=note]"));
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 6; }));
	CHECK(f.has(".list-filter[event-type=note]", "checked"));
	f.click(of(".list-filter[event-type=note]"));
	// Also once what the clicks asked the engine for is answered, if anything, so that a show it brings counts.
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 8 && f.app.appUi().binding().waiting() == 0; }));
	CHECK(ui::projectTimeBuilds() == builds);
	f.click(of(".list-filter[event-type=sysEx]"), 1, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return f.types() == std::vector<std::string>{"sysEx"}; }));
	f.click(of(".list-filter[event-type=sysEx]"), 1, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 8; }));

	// Focus on Event Types and Subtype: notes of the selected note's pitch (p. 1250).
	f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				Json::array(
					{{{"position", 3 * g_quarter}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 9; }));
	f.click(of(row("note", f.low) + " .list-type"));
	f.click(of("#list-focus"));
	f.click(of("#list-focus-menu menuitem[focus=subtype]"));
	REQUIRE(f.app.waitUntil([&] { return f.types() == std::vector<std::string>{"note", "note"}; }));
	f.click(of("#list-focus"));
	f.click(of("#list-focus-menu menuitem[focus=channel]"));
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 7; })); // not the program change on channel 2 or SysEx
	f.click(of("#list-focus"));
	f.click(of("#list-focus-menu menuitem[focus=none]"));
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 9; }));

	// SysEx has no channel: Focus on Event Channels with it selected hides nothing, the SysEx event neither.
	f.click(of(row("controller", f.events[5]) + " .list-type"));
	f.click(of("#list-focus"));
	f.click(of("#list-focus-menu menuitem[focus=channel]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#list-focus").at(0).value("text", "") == "Event Channels"; }));
	CHECK(f.types().size() == 9);
	CHECK(f.has(row("controller", f.events[5]), "selected"));
}

TEST_CASE("the Focus menu's User Presets apply a rule preset's filter and its Setup opens the rule editor", "[ui]")
{
	Fixture f;
	// A user preset of the rule editor (midiRules.savePreset, kept in the settings folder): the events whose subtype
	// is above 63, so the notes of pitch 64 and 70 and none of the controllers (p. 1250).
	const Json highNotes = {{"name", "High notes"},
		{"rules",
			{{"filters", Json::array({{{"target", "subtype"}, {"condition", "bigger"}, {"parameter1", 63}}})},
				{"function", "select"}, {"actions", Json::array()}}}};
	const auto saveHighNotes = [&] { f.app.call("midiRules.savePreset", highNotes); };
	// Applies the preset in the Focus menu's User Presets submenu.
	const auto applyHighNotes = [&]
	{
		f.click(of("#list-focus"));
		f.app.ui().move(f.window, {"#list-focus-menu menuitem[submenu=presets]", 0, std::nullopt});
		f.app.shell().step(std::chrono::milliseconds(0));
		// The submenu shows while the mouse is over its item (menuitem:hover > menu).
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const Json item = f.elements("#list-focus-presets-menu menuitem[focus-preset='High notes']");
				return !item.empty() && item.at(0).at("visible").get<bool>();
			}));
		f.click(of("#list-focus-presets-menu menuitem[focus-preset='High notes']"));
	};
	saveHighNotes();
	// The Focus menu's User Presets submenu lists the user's presets (midiRules.presets).
	REQUIRE(f.app.waitUntil([&] { return f.elements("#list-focus-presets-menu menuitem[focus-preset]").size() == 1; }));
	applyHighNotes();
	// Only the events the preset's filters find show (midi.findByRules): the note of pitch 64, not the one of 60.
	REQUIRE(f.app.waitUntil([&] { return f.types() == std::vector<std::string>{"note"}; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#list-focus").at(0).value("text", "") == "High notes"; }));
	CHECK(f.has("#list-focus-presets-menu menuitem[focus-preset='High notes']", "checked"));
	// A new event the preset finds shows once the project changes, one it doesn't find doesn't.
	f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				Json::array({{{"position", 2 * g_quarter}, {"length", g_quarter}, {"pitch", 70}, {"velocity", 0.5}},
					{{"position", (2 * g_quarter) + 1}, {"length", g_quarter}, {"pitch", 40}, {"velocity", 0.5}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.types() == std::vector<std::string>{"note", "note"}; }));
	// A preset that goes, e.g. removed in the rule editor that Setup opens, can't stay applied: every event shows
	// again and the Focus button reads No Focus.
	f.app.call("midiRules.removePreset", {{"name", "High notes"}});
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 10; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#list-focus").at(0).value("text", "") == "No Focus"; }));
	// Saved and applied again, it filters again.
	saveHighNotes();
	REQUIRE(f.app.waitUntil([&] { return f.elements("#list-focus-presets-menu menuitem[focus-preset]").size() == 1; }));
	applyHighNotes();
	REQUIRE(f.app.waitUntil([&] { return f.types() == std::vector<std::string>{"note", "note"}; }));
	// No Focus shows every event again.
	f.click(of("#list-focus"));
	f.click(of("#list-focus-menu menuitem[focus=none]"));
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 10; }));
	// Setup opens the rule editor for the editor's parts (p. 1251), as MIDI > Rule Editor does.
	f.click(of("#list-focus"));
	f.click(of("#list-focus-menu menuitem[focus-setup]"));
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#rule-editor").empty(); }));
	// Its preset list offers the user preset, and Apply with it (select) finds the editor's part's two high notes,
	// so the dialog got the editor's parts.
	const Json options = test::selectOptions(f.app, "#rule-editor-preset", f.window);
	int high = 0;
	for (size_t i = 0; i < options.size(); ++i)
		if (options[i].at("value") == "High notes")
			high = static_cast<int>(i);
	REQUIRE(high > 0);
	f.click(of("#rule-editor-preset"));
	for (int i = 0; i < high; ++i)
		f.app.ui().key(f.window, "Down");
	f.click(of("#rule-editor-preset"));
	f.click(of("#rule-editor-apply"));
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements("#rule-editor-message").at(0).value("text", std::string()) == "2 events found"; }));
}

TEST_CASE("Set up Window Layout and Show/Hide Value Display hide the filters bar and the value display", "[ui]")
{
	Fixture f;
	const auto visible = [&](const std::string& selector)
	{
		const Json found = f.elements(selector);
		return !found.empty() && found.at(0).at("visible").get<bool>();
	};
	const std::string rowLane = row("note", f.low) + " .list-event-lane";
	const double wide = f.box(rowLane).at("width").get<double>();
	CHECK(visible(".list-editor-filters"));
	CHECK(visible(row("note", f.low) + " .list-value-lane"));
	CHECK(f.has("#list-value-display", "checked"));
	// The ruler lies over the rows' event display: the header's columns are as wide as the rows'.
	const auto underRuler = [&]
	{
		const Json header = f.box(".list-editor-header .list-event-lane");
		const Json lane = f.box(rowLane);
		return header.at("x") == lane.at("x") && header.at("width") == lane.at("width");
	};
	CHECK(underRuler());

	// Set up Window Layout's Value Display hides it (reference manual pp. 1249, 1252): the event display takes its
	// room, and the ruler stays over it.
	f.click(of("#list-layout"));
	CHECK(f.elements("#list-layout-menu menuitem[layout=showValueDisplay]").at(0).at("attributes").contains("checked"));
	f.click(of("#list-layout-menu menuitem[layout=showValueDisplay]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("showValueDisplay") == false; }));
	REQUIRE(f.app.waitUntil([&] { return !visible(row("note", f.low) + " .list-value-lane"); }));
	CHECK(!visible(".list-editor-header .list-value-lane"));
	CHECK(!f.has("#list-value-display", "checked"));
	CHECK(f.box(rowLane).at("width").get<double>() > wide);
	CHECK(underRuler());

	// Show/Hide Value Display on the toolbar shows it again (p. 1249).
	f.click(of("#list-value-display"));
	REQUIRE(f.app.waitUntil([&] { return visible(row("note", f.low) + " .list-value-lane"); }));
	CHECK(f.view().at("showValueDisplay") == true);
	CHECK(f.has("#list-value-display", "checked"));
	CHECK(f.box(rowLane).at("width").get<double>() == wide);

	// Filters hides the filters bar (p. 1250); the rows stay as they were.
	f.click(of("#list-layout"));
	f.click(of("#list-layout-menu menuitem[layout=showFilters]"));
	REQUIRE(f.app.waitUntil([&] { return !visible(".list-editor-filters"); }));
	CHECK(f.view().at("showFilters") == false);
	CHECK(f.types().size() == 8);
	CHECK(!f.elements("#list-layout-menu menuitem[layout=showFilters]").at(0).at("attributes").contains("checked"));

	// What the engine API sets shows too.
	f.app.call("editor.set", {{"editor", "window"}, {"showFilters", true}, {"showValueDisplay", false}});
	REQUIRE(f.app.waitUntil([&] { return visible(".list-editor-filters"); }));
	REQUIRE(f.app.waitUntil([&] { return !visible(row("note", f.low) + " .list-value-lane"); }));
}

TEST_CASE("the status line shows the mouse's time position and the chord at the project cursor", "[ui]")
{
	Fixture f;
	const auto status = [&](const std::string& field)
	{
		const Json found = f.elements(".list-editor-status .status-field[status=" + field + "]");
		return found.empty() ? std::string() : found.at(0).value("text", "");
	};
	// Hidden at first; Set up Window Layout's Status Line shows it (reference manual p. 1250).
	CHECK(!f.elements(".list-editor-status").at(0).at("visible").get<bool>());
	f.click(of("#list-layout"));
	f.click(of("#list-layout-menu menuitem[layout=showStatusLine]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".list-editor-status").at(0).at("visible").get<bool>(); }));
	CHECK(f.view().at("showStatusLine") == true);

	// Mouse Time Position: where the mouse is in the event display, unsnapped, in the ruler's format.
	f.app.ui().move(f.window, f.at(".list-filler .list-event-lane", 0.0));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(status("mouse") == f.cell(row("note", f.low), "start"));

	// Current Chord Display: the chord of the notes at the cursor, at the part's start C3 and with these E3 and G3.
	f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				Json::array({{{"position", 0}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}},
					{{"position", 0}, {"length", g_quarter}, {"pitch", 67}, {"velocity", 0.5}}})}});
	const std::optional<engine::midi::Chord> chord = engine::midi::recognizeChord({60, 64, 67});
	REQUIRE(chord);
	REQUIRE(f.app.waitUntil([&] { return status("chord") == chord->name(); }));
	// Past the notes there is none.
	f.app.call("transport.locate", {{"position", 10 * 48000}});
	REQUIRE(f.app.waitUntil([&] { return status("chord").empty(); }));
}

TEST_CASE("the ruler time format menu sets the times the ruler, the columns and the status line show and take", "[ui]")
{
	Fixture f;
	const auto ruler = [&] { return f.elements(".list-editor-header ruler.list-ruler").at(0).at("attributes"); };
	const auto status = [&](const std::string& field)
	{
		const Json found = f.elements(".list-editor-status .status-field[status=" + field + "]");
		return found.empty() ? std::string() : found.at(0).value("text", "");
	};
	// At first the ruler follows the project's primary time format (pp. 69, 1132): bars and beats.
	CHECK(ruler().value("format", "") == "barsBeats");
	CHECK(ruler().value("contextmenu", "") == "list-ruler-format-menu");
	// The header's event lane holds no text, and the arrow button's tooltip is its title.
	CHECK(f.elements(".list-editor-header .list-event-lane").at(0).value("text", "") == "");
	CHECK(f.elements(".list-editor-header .list-ruler-format").at(0).at("attributes").value("title", "") ==
		"Ruler Time Format");
	CHECK(f.cell(row("note", f.low), "start") == "0001.01.01.000");
	CHECK(f.elements("#list-ruler-format-menu menuitem[list-format=barsBeats]")
			.at(0)
			.at("attributes")
			.contains("checked"));

	// The arrow button at the ruler's right end opens the menu, and so does a right click in the ruler (p. 69).
	f.click(of(".list-ruler-format"));
	CHECK(f.has("#list-ruler-format-menu", "open"));
	f.app.ui().click(f.window, of(".list-editor-header .list-ruler"), ui::MouseButton::Right, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.has("#list-ruler-format-menu", "open"));
	// Seconds gives the editor its own format (p. 1132).
	f.click(of("#list-ruler-format-menu menuitem[list-format=seconds]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("timeFormat") == "seconds"; }));
	REQUIRE(f.app.waitUntil([&] { return ruler().value("format", "") == "seconds"; }));
	CHECK(
		f.elements("#list-ruler-format-menu menuitem[list-format=seconds]").at(0).at("attributes").contains("checked"));
	// The columns show the ruler's format (p. 1251): a quarter at 120 BPM is half a second.
	CHECK(f.cell(row("note", f.low), "start") == "0:00:00.000");
	CHECK(f.cell(row("note", f.high), "start") == "0:00:00.500");
	CHECK(f.cell(row("note", f.high), "end") == "0:00:01.000");
	CHECK(f.cell(row("note", f.high), "length") == "0:00:00.500");

	// The status line's Mouse Time Position follows too (p. 1250): half the bar shown, two quarters.
	f.click(of("#list-layout"));
	f.click(of("#list-layout-menu menuitem[layout=showStatusLine]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".list-editor-status").at(0).at("visible").get<bool>(); }));
	f.app.ui().move(f.window, f.at(".list-filler .list-event-lane", 0.5));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(status("mouse") == "0:00:01.000");

	// A start typed in the format moves the event (p. 1251).
	f.type(row("note", f.high) + " textdisplay[field=start]", "0:00:01.500");
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.high).at("position") == 3 * g_quarter; }));
	REQUIRE(f.app.waitUntil([&] { return f.cell(row("note", f.high), "start") == "0:00:01.500"; }));

	// The engine API sets the format too; "project" follows the project's primary time format again (p. 69).
	f.app.call("editor.set", {{"editor", "window"}, {"timeFormat", "project"}});
	REQUIRE(f.app.waitUntil([&] { return ruler().value("format", "") == "barsBeats"; }));
	REQUIRE(f.app.waitUntil([&] { return f.cell(row("note", f.high), "start") == "0001.04.01.000"; }));
	f.app.call("project.setTimeFormat", {{"timeFormat", "samples"}});
	REQUIRE(f.app.waitUntil([&] { return ruler().value("format", "") == "samples"; }));
	REQUIRE(f.app.waitUntil([&] { return f.cell(row("note", f.high), "start") == "72000"; })); // 1.5 s at 48000 Hz

	// With Ctrl (Cmd) the menu sets the project's primary time format too, for all windows (p. 69).
	f.click(of(".list-ruler-format"));
	f.click(of("#list-ruler-format-menu menuitem[list-format=timecode]"), 1, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("timeFormat") == "timecode"; }));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("timeFormat") == "timecode"; }));
	REQUIRE(f.app.waitUntil([&] { return ruler().value("format", "") == "timecode"; }));
}

TEST_CASE("the list editor shows user frames at the user frame rate setting", "[ui]")
{
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"timeFormat", "userFrames"}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.elements(".list-editor-header ruler.list-ruler");
			return !found.empty() && found.at(0).at("attributes").value("format", "") == "userFrames";
		}));
	REQUIRE(f.app.waitUntil([&] { return f.cell(row("note", f.high), "start") == "00:00:00:15"; }));
	CHECK(f.cell(row("note", f.high), "length") == "00:00:00:15");

	f.app.call("settings.set", {{"key", "transport.userFramesPerSecond"}, {"value", 24}});
	REQUIRE(f.app.waitUntil([&] { return f.cell(row("note", f.high), "start") == "00:00:00:12"; }));
	CHECK(f.cell(row("note", f.high), "length") == "00:00:00:12");
}

TEST_CASE("the list editor draws, erases and moves events and edits values in the value display", "[ui]")
{
	Fixture f;
	// The draw tool draws the Insert Event Type where the event display is clicked, snapped (p. 1254).
	f.tool("draw");
	f.click(of("#list-insert-type"));
	f.click(of("#list-insert-type-menu menuitem[insert-type=controller]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#list-insert-type").at(0).value("text", "") == "Controller"; }));
	f.click(f.at(".list-filler .list-event-lane", 0.26));
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 9; }));
	const Json drawn = f.app.call("project.get").at("midiParts").at(0).at("controllers").back();
	CHECK(drawn.at("position") == g_quarter);
	CHECK(drawn.at("number") == 1);
	f.click(of("#list-insert-type"));
	f.click(of("#list-insert-type-menu menuitem[insert-type=note]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#list-insert-type").at(0).value("text", "") == "Note"; }));
	f.click(f.at(".list-filler .list-event-lane", 0.76));
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 10; }));
	const Json note = f.app.call("project.get").at("midiParts").at(0).at("notes").back();
	CHECK(note.at("position") == 3 * g_quarter);
	CHECK(note.at("length") == g_quarter / 4);

	// The erase tool deletes the event clicked.
	f.tool("erase");
	f.click(of(row("controller", f.events[5]) + " .list-type"));
	REQUIRE(f.app.waitUntil([&] { return f.event("controllers", f.events[5]).is_null(); }));

	// Dragging an event moves it, snapped (p. 1255).
	f.tool("objectSelection");
	const std::string low = row("note", f.low);
	const Json lane = f.box(low + " .list-event-lane");
	const double width = lane.at("width").get<double>();
	const Json box = f.box(low + " .list-event");
	const int y = static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() / 2)));
	const int x = static_cast<int>(std::lround(box.at("x").get<double>() + 10));
	f.app.ui().drag(
		f.window, {"", 0, ui::Point{x, y}}, {"", 0, ui::Point{x + static_cast<int>(std::lround(width / 2)), y}});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.low).at("position") == 2 * g_quarter; }));

	// A drag in the value display sets the values it crosses (p. 1255).
	const std::string volume = row("controller", f.events[0]);
	REQUIRE(f.app.waitUntil([&] { return !f.elements(volume).empty(); }));
	f.app.ui().drag(f.window, f.at(volume + " .list-value-lane", 0.5), f.at(volume + " .list-value-lane", 0.25));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(f.event("controllers", f.events[0]).at("value").get<double>() - 0.25) < 0.02; }));
}

TEST_CASE("dragging an unselected event with a Focus filter on selects it, filters the list and moves it", "[ui]")
{
	Fixture f;
	// With nothing selected, Focus on Event Types still shows every event; the press selects the note, the focus then
	// hides the other types and rebuilds the rows while the drag goes on (p. 1250, p. 1255).
	f.click(of("#list-focus"));
	f.click(of("#list-focus-menu menuitem[focus=type]"));
	REQUIRE(f.types().size() == 8);
	const std::string low = row("note", f.low);
	const double width = f.box(low + " .list-event-lane").at("width").get<double>();
	const Json box = f.box(low + " .list-event");
	const int y = static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() / 2)));
	const int x = static_cast<int>(std::lround(box.at("x").get<double>() + 10));
	f.app.ui().drag(
		f.window, {"", 0, ui::Point{x, y}}, {"", 0, ui::Point{x + static_cast<int>(std::lround(width / 2)), y}});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.low).at("position") == 2 * g_quarter; }));
	// waitUntil steps the UI only while its condition is false: the list may not have heard of the selection yet.
	CHECK(f.app.waitUntil([&] { return f.types() == std::vector<std::string>{"note", "note"}; }));
	CHECK(f.app.waitUntil([&] { return f.has(low, "selected"); }));
	CHECK(f.event("notes", f.high).at("position") == g_quarter);
}

TEST_CASE("a move, draw or value display drag released outside the list editor ends there", "[ui]")
{
	Fixture f;
	// The editor window's toolbar, above the list editor, and the list editor's header: neither is the editor's body.
	const int outside = f.middle(".midi-editor-toolbar");
	const int header = f.middle(".list-editor-header");

	// A move released over the window's toolbar, where it was pressed: nothing moves, and a later click on the
	// header doesn't move the events by the distance from the pressed point to it.
	const ui::Point grip = f.grip(f.low);
	const int half = f.halfway(f.low);
	const size_t before = f.steps();
	f.app.ui().drag(f.window, Fixture::point(grip.x, grip.y), Fixture::point(grip.x, outside));
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click(Fixture::point(half, header));
	f.settle(f.high);
	CHECK(f.event("notes", f.low).at("position") == 0);
	CHECK(f.steps() == before);
	// Released outside further on, it moves the events there, in one undo step.
	f.app.ui().drag(f.window, Fixture::point(grip.x, grip.y), Fixture::point(half, outside));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.low).at("position") == 2 * g_quarter; }));
	CHECK(f.event("notes", f.high).at("position") == g_quarter);
	CHECK(f.steps() == before + 1);

	// A drawn note released outside is drawn where it was pressed; a click on the toolbar then draws nothing.
	f.tool("draw");
	const std::string filler = ".list-filler .list-event-lane";
	const int drawAt = f.xAt(filler, 0.26);
	f.app.ui().drag(f.window, Fixture::point(drawAt, f.middle(filler)), Fixture::point(drawAt, outside));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.notes() == 3; }));
	const Json project = f.app.call("project.get");
	for (const Json& each : project.at("midiParts").at(0).at("notes"))
		if (each.at("id") != f.low && each.at("id") != f.high)
			CHECK(each.at("position") == g_quarter);
	f.tool("objectSelection");
	f.settle(f.high);
	CHECK(f.notes() == 3);

	// A drag in the value display released outside sets the values it crossed. Moving over the value display then
	// changes no bar, and a click on the header sets nothing.
	const std::string volume = row("controller", f.events[0]);
	const std::string values = volume + " .list-value-lane";
	const int valueAt = f.xAt(values, 0.5);
	f.app.ui().drag(f.window, Fixture::point(valueAt, f.middle(values)), Fixture::point(valueAt, outside));
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto value = [&] { return f.event("controllers", f.events[0]).at("value").get<double>(); };
	REQUIRE(f.app.waitUntil([&] { return std::abs(value() - 0.5) < 0.02; }));
	// The bar shows the engine's value a step or more after the engine has it (#892).
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.bar(volume) - 0.5) < 0.05; }));
	f.app.ui().move(f.window, Fixture::point(f.xAt(values, 0.9), f.middle(values)));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(std::abs(f.bar(volume) - 0.5) < 0.05);
	f.click(Fixture::point(f.xAt(values, 0.9), header));
	f.settle(f.low);
	CHECK(std::abs(value() - 0.5) < 0.02);
}

// The mouse goes up past the window's edge, where RmlUi has no element to send the mouseup to: the gestures end with
// their effect all the same, as the markers window's header drags do.
TEST_CASE("a move, draw or value display drag released outside the window ends there", "[ui]")
{
	Fixture f;
	const Rml::Vector2i size = f.context().GetDimensions();
	const int below = size.y + 40;
	const int header = f.middle(".list-editor-header");
	const size_t before = f.steps();

	// A move released below the window moves the events by as far as the mouse went, in one undo step.
	const ui::Point grip = f.grip(f.low);
	const int half = f.halfway(f.low);
	f.app.ui().drag(f.window, Fixture::point(grip.x, grip.y), Fixture::point(half, below));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.low).at("position") == 2 * g_quarter; }));
	CHECK(f.event("notes", f.high).at("position") == g_quarter);
	CHECK(f.steps() == before + 1);

	// A draw released below the window draws the note where it was pressed.
	f.tool("draw");
	const std::string filler = ".list-filler .list-event-lane";
	const int drawAt = f.xAt(filler, 0.26);
	f.app.ui().drag(f.window, Fixture::point(drawAt, f.middle(filler)), Fixture::point(drawAt, below));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.notes() == 3; }));
	const Json project = f.app.call("project.get");
	for (const Json& each : project.at("midiParts").at(0).at("notes"))
		if (each.at("id") != f.low && each.at("id") != f.high)
			CHECK(each.at("position") == g_quarter);
	f.tool("objectSelection");
	f.settle(f.high);
	CHECK(f.notes() == 3);

	// A value display drag pulled past the window's right edge sets the value it last set there: through the context,
	// so that it leaves the lane at a value the test knows. The bar then no longer follows the mouse over the value
	// display, and a click on the header sets nothing.
	const std::string volume = row("controller", f.events[0]);
	const std::string values = volume + " .list-value-lane";
	const int y = f.middle(values);
	f.press(f.xAt(values, 0.5), y);
	f.moveTo(f.xAt(values, 0.25), y);
	f.moveTo(size.x + 40, y);
	f.context().ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto value = [&] { return f.event("controllers", f.events[0]).at("value").get<double>(); };
	REQUIRE(f.app.waitUntil([&] { return std::abs(value() - 0.25) < 0.02; }));
	f.app.ui().move(f.window, Fixture::point(f.xAt(values, 0.9), y));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(std::abs(f.bar(volume) - 0.25) < 0.05);
	f.click(Fixture::point(f.xAt(values, 0.9), header));
	f.settle(f.low);
	CHECK(std::abs(value() - 0.25) < 0.02);
}

// RmlUi doesn't scroll on a touch move while there is a drag element: only a press that starts a gesture makes one.
TEST_CASE("a touch pan over the type column scrolls the list", "[ui]")
{
	Fixture f;
	f.fillList();
	CHECK(f.pan() > 50.0);
}

// RmlUi picks the drag element right after a press's mousedown, from the computed values: they must be up to date
// when the class that makes the body a drag element goes, even with no frame before that press.
TEST_CASE("a touch pan whose start ends a gesture whose mouseup never came scrolls the list", "[ui]")
{
	Fixture f;
	f.fillList();
	const ui::Point grip = f.grip(f.low);
	f.press(grip.x, grip.y);
	REQUIRE(f.has(".list-editor-body", "in-gesture"));
	CHECK(f.pan() > 50.0);
	CHECK(!f.has(".list-editor-body", "in-gesture"));
}

TEST_CASE("a touch pan in the same frame as the mouseup that ended a gesture scrolls the list", "[ui]")
{
	Fixture f;
	f.fillList();
	const ui::Point grip = f.grip(f.low);
	f.press(grip.x, grip.y);
	REQUIRE(f.has(".list-editor-body", "in-gesture"));
	CHECK(f.pan([&] { f.context().ProcessMouseButtonUp(0, 0); }) > 50.0);
	CHECK(!f.has(".list-editor-body", "in-gesture"));
}

TEST_CASE("a draw dragged in the event display is a multiple of the length quantize's length", "[ui]")
{
	Fixture f;
	f.tool("draw");
	const std::string filler = ".list-filler .list-event-lane";
	const int y = f.middle(filler);
	f.app.ui().drag(f.window, Fixture::point(f.xAt(filler, 0.26), y), Fixture::point(f.xAt(filler, 0.74), y));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.notes() == 3; }));
	const Json project = f.app.call("project.get");
	for (const Json& each : project.at("midiParts").at(0).at("notes"))
		if (each.at("id") != f.low && each.at("id") != f.high)
		{
			CHECK(each.at("position") == g_quarter);
			CHECK(each.at("length") == 2 * g_quarter);
		}
}

TEST_CASE("the event list takes a typed end, length, channel and release velocity, with spaces and pitch names in "
		  "either case",
	"[ui]")
{
	Fixture f;
	const std::string low = row("note", f.low);
	const auto note = [&](const char* key) { return f.event("notes", f.low).at(key).get<double>(); };
	f.type(low + " textdisplay[field=end]", "1.3.1.0");
	REQUIRE(f.app.waitUntil([&] { return note("length") == 2 * g_quarter; }));
	f.type(low + " textdisplay[field=length]", "0.3.0.0");
	REQUIRE(f.app.waitUntil([&] { return note("length") == 3 * g_quarter; }));
	f.type(low + " textdisplay[field=channel]", "3");
	REQUIRE(f.app.waitUntil([&] { return note("channel") == 2; }));
	f.type(low + " textdisplay[field=secondary]", "90");
	REQUIRE(f.app.waitUntil([&] { return std::abs(note("releaseVelocity") - (90.0 / 127.0)) < 1e-4; }));
	f.type(low + " textdisplay[field=value]", " 70 ");
	REQUIRE(f.app.waitUntil([&] { return std::abs(note("velocity") - (70.0 / 127.0)) < 1e-4; }));
	f.type(low + " textdisplay[field=subtype]", "d3");
	REQUIRE(f.app.waitUntil([&] { return note("pitch") == 62; }));
	// A typed velocity of 0 is 1, the least the value display sets too: 0 would be a note off.
	f.type(low + " textdisplay[field=value]", "0");
	REQUIRE(f.app.waitUntil([&] { return std::abs(note("velocity") - (1.0 / 127.0)) < 1e-4; }));
	CHECK(f.app.waitUntil([&] { return f.cell(low, "value") == "1"; }));
}

TEST_CASE("the Insert Velocity and Length Quantize controls give a drawn note its velocity and length", "[ui]")
{
	Fixture f;
	f.type("#list-insert-velocity", "90");
	REQUIRE(
		f.app.waitUntil([&] { return std::abs(f.view().at("insertVelocity").get<double>() - (90.0 / 127.0)) < 1e-4; }));
	f.click(of("#list-length-quantize"));
	f.click(of(R"(#list-length-menu menuitem[length="1/4"])"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("lengthQuantize") == "1/4"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#list-length-quantize").at(0).value("text", "") == "1/4"; }));
	f.tool("draw");
	f.click(f.at(".list-filler .list-event-lane", 0.51));
	REQUIRE(f.app.waitUntil([&] { return f.notes() == 3; }));
	const Json drawn = f.app.call("project.get").at("midiParts").at(0).at("notes").back();
	CHECK(drawn.at("position") == 2 * g_quarter);
	CHECK(drawn.at("length") == g_quarter);
	CHECK(std::abs(drawn.at("velocity").get<double>() - (90.0 / 127.0)) < 1e-4);
}

TEST_CASE("a value typed for selected events of two parts changes them in one undo step", "[ui]")
{
	Fixture f;
	const auto second = f.app.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}})
							.at("part")
							.at("id")
							.get<uint64_t>();
	const auto other =
		f.app
			.call("note.add",
				{{"part", second},
					{"notes",
						Json::array(
							{{{"position", 0}, {"length", g_quarter}, {"pitch", 67}, {"velocity", 50.0 / 127.0}}})}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {f.part, second}}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements(row("note", other)).empty(); }));
	f.click(of(row("note", f.low) + " .list-type"));
	f.click(of(row("note", other) + " .list-type"), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selection").size() == 2; }));
	const size_t before = f.steps();
	f.type(row("note", f.low) + " textdisplay[field=value]", "74");
	const auto velocity = [&]
	{
		const Json project = f.app.call("project.get");
		for (const Json& part : project.at("midiParts"))
			for (const Json& each : part.at("notes"))
				if (each.at("id") == other)
					return each.at("velocity").get<double>();
		return 0.0;
	};
	REQUIRE(f.app.waitUntil([&] { return std::abs(velocity() - (60.0 / 127.0)) < 1e-4; }));
	CHECK(std::abs(f.event("notes", f.low).at("velocity").get<double>() - (74.0 / 127.0)) < 1e-4);
	CHECK(f.steps() == before + 1);
}

TEST_CASE("a value display drag across rows sets each one's value in one undo step, moving only the bars", "[ui]")
{
	Fixture f;
	const size_t before = f.steps();
	const std::string low = row("note", f.low) + " .list-value-lane";
	const std::string volume = row("controller", f.events[0]) + " .list-value-lane";
	const int lowY = f.middle(low);
	const int volumeY = f.middle(volume);
	const int threeQuarters = f.xAt(low, 0.75);
	const int half = f.xAt(volume, 0.5);
	const int quarter = f.xAt(volume, 0.25);
	f.press(threeQuarters, lowY);
	// The moves change the bars alone: they neither render the rows again nor build a time context of their own.
	const uint64_t builds = ui::projectTimeBuilds();
	f.moveTo(half, volumeY);
	f.moveTo(quarter, volumeY);
	CHECK(ui::projectTimeBuilds() == builds);
	CHECK(std::abs(f.bar(row("note", f.low)) - 0.75) < 0.05);
	CHECK(std::abs(f.bar(row("controller", f.events[0])) - 0.25) < 0.05);
	f.context().ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(f.event("controllers", f.events[0]).at("value").get<double>() - 0.25) < 0.02; }));
	CHECK(std::abs(f.event("notes", f.low).at("velocity").get<double>() - 0.75) < 0.02);
	CHECK(f.steps() == before + 1);
}

// A Shift-click right after a click: the click's editor.changed, with its note alone, can come while the Shift-click's
// editor.set is still out. The list keeps both notes selected, so that a move right then takes both.
TEST_CASE("a Shift-click's selection stays while the view of the click before it comes in", "[ui]")
{
	test::CommandHolds holds; // declared before the fixture: its engine's command thread waits in hold()
	Fixture f;
	const test::ReleaseHolds releaseHolds{holds};
	f.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(f.app.engine(), "holder");
	const ui::EngineBinding& binding = f.app.appUi().binding();

	// The click's editor.set queues behind the first hold, the Shift-click's behind the second.
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	f.click(of(row("note", f.low) + " .list-type"));
	const size_t clicked = binding.waiting("editor.set");
	holder.send("test.hold");
	f.click(of(row("note", f.high) + " .list-type"), 1, {"shift"});
	const size_t shiftClicked = binding.waiting("editor.set") - clicked;
	REQUIRE(shiftClicked > 0);
	CHECK(f.has(row("note", f.low), "selected"));
	CHECK(f.has(row("note", f.high), "selected"));

	// The click's view comes in: both notes stay selected.
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	REQUIRE(f.app.waitUntil([&] { return binding.waiting("editor.set") == shiftClicked; }));
	CHECK(f.has(row("note", f.low), "selected"));
	CHECK(f.has(row("note", f.high), "selected"));

	holds.release(2);
	REQUIRE(f.app.waitUntil([&] { return binding.waiting("editor.set") == 0; }));
	CHECK(f.view().at("selection").size() == 2);
	CHECK(f.has(row("note", f.low), "selected"));
	CHECK(f.has(row("note", f.high), "selected"));
}

TEST_CASE("a press whose selection the engine refuses shows the view's selection again in the list", "[ui]")
{
	// The list shows a note the engine no longer has, as when another client has just deleted it: the press's
	// editor.set is refused, and once it is answered the list shows the view's selection again, not the press's, as the
	// key editor does (#1897).
	Fixture f;
	ui::EngineBinding& binding = f.app.appUi().binding();
	// No read is out that would show the engine's project or view again before the press is answered.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return binding.waiting("project.get") == 0 && binding.waiting("editor.get") == 0 &&
				binding.waiting("editor.set") == 0;
		}));
	Json project = f.app.call("project.get");
	const Json view = f.view();
	uint64_t gone = 0;
	for (Json& part : project.at("midiParts"))
		if (part.at("id") == f.part)
		{
			Json note = part.at("notes").at(0);
			gone = note.at("id").get<uint64_t>() + 1000;
			note["id"] = gone;
			note["pitch"] = 62;
			part.at("notes").push_back(note);
		}
	REQUIRE(gone != 0);
	f.app.appUi().editorWindow()->listEditor()->show(project, view);
	REQUIRE(!f.elements(row("note", gone)).empty());
	REQUIRE(!f.has(row("note", gone), "selected"));
	// A press on it in the event display released over the window's toolbar, where it was pressed: no edit and no
	// click, which would activate the part with an editor.set of its own, whose editor.changed would show the view
	// again anyway.
	const ui::Point grip = f.grip(gone);
	const int outside = f.middle(".midi-editor-toolbar");
	const size_t before = f.steps();
	f.app.ui().press(f.window, Fixture::point(grip.x, grip.y), ui::MouseButton::Left);
	CHECK(f.has(row("note", gone), "selected")); // at once: no step has handed on the engine's answer yet
	f.app.ui().release(f.window, Fixture::point(grip.x, outside), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return binding.waiting("editor.set") == 0; }));
	CHECK(!f.has(row("note", gone), "selected"));
	CHECK(f.view().at("selection") == view.at("selection"));
	CHECK(f.steps() == before);
}

TEST_CASE("a move takes every selected event, none before its part's start, and the erase tool erases in the event "
		  "display",
	"[ui]")
{
	Fixture f;
	f.click(of(row("note", f.low) + " .list-type"));
	f.click(of(row("note", f.high) + " .list-type"), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selection").size() == 2; }));
	const size_t before = f.steps();
	// A quarter earlier the low note, at the part's start, would leave the part: nothing moves.
	const ui::Point grip = f.grip(f.high);
	const auto quarter =
		static_cast<int>(std::lround(f.box(row("note", f.high) + " .list-event-lane").at("width").get<double>() / 4));
	f.app.ui().drag(f.window, Fixture::point(grip.x, grip.y), Fixture::point(grip.x - quarter, grip.y));
	f.app.shell().step(std::chrono::milliseconds(0));
	// Half a bar later both move, in one undo step: the first move sent nothing before this one.
	f.app.ui().drag(f.window, Fixture::point(grip.x, grip.y), Fixture::point(f.halfway(f.high), grip.y));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.high).at("position") == 3 * g_quarter; }));
	CHECK(f.event("notes", f.low).at("position") == 2 * g_quarter);
	CHECK(f.steps() == before + 1);

	f.tool("erase");
	f.click(of(row("note", f.high) + " .list-event"));
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.high).is_null(); }));
}

// The press selects the event, and the Focus filter then rebuilds the rows: RmlUi starts no drag if that happens under
// the press itself.
TEST_CASE("a move of an unselected event with a Focus filter on released outside the window ends there", "[ui]")
{
	Fixture f;
	f.click(of("#list-focus"));
	f.click(of("#list-focus-menu menuitem[focus=type]"));
	REQUIRE(f.types().size() == 8);
	const ui::Point grip = f.grip(f.low);
	const int half = f.halfway(f.low);
	const int below = f.context().GetDimensions().y + 40;
	f.app.ui().drag(f.window, Fixture::point(grip.x, grip.y), Fixture::point(half, below));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.low).at("position") == 2 * g_quarter; }));
	REQUIRE(f.app.waitUntil([&] { return f.types() == std::vector<std::string>{"note", "note"}; }));
	CHECK(f.has(row("note", f.low), "selected"));
}

// The next tests lose a mouseup, as when the mouse goes up outside the window: they press through the editor window's
// context and never release the button.
TEST_CASE("a press anywhere in the window ends a gesture whose mouseup never came, without its effect", "[ui]")
{
	Fixture f;
	f.app.setDpRatio(0.8F); // a wide event display in CI's 1024 pixels
	f.app.shell().step(std::chrono::milliseconds(0));
	const int outside = f.middle(".midi-editor-toolbar");
	const ui::Point grip = f.grip(f.low);
	const int spare = f.spare();
	// A move ending there would move the note on by an eighth or more, two steps of the quantize grid.
	const double ticks = (spare - grip.x) / f.box(row("note", f.low) + " .list-event-lane").at("width").get<double>() *
		static_cast<double>(g_bar);
	INFO("the toolbar's empty space ends at " << spare << ", the note is pressed at " << grip.x << ", " << ticks
											  << " ticks before it");
	REQUIRE(ticks >= static_cast<double>(g_quarter) / 2);
	const size_t before = f.steps();

	// A move: a click on the editor window's toolbar, away from the pressed point, moves nothing.
	f.press(grip.x, grip.y);
	f.click(Fixture::point(spare, outside));
	f.settle(f.high);
	CHECK(f.event("notes", f.low).at("position") == 0);
	CHECK(f.steps() == before);

	// A draw: the click draws no note.
	f.tool("draw");
	const std::string filler = ".list-filler .list-event-lane";
	const int drawAt = f.xAt(filler, 0.26);
	f.press(drawAt, f.middle(filler));
	f.click(Fixture::point(spare, outside));
	f.tool("objectSelection");
	f.settle(f.low);
	CHECK(f.notes() == 2);
	CHECK(f.steps() == before);

	// A value display drag: the click sets no value, and the bar shows the event's value again.
	const std::string volume = row("controller", f.events[0]);
	const std::string values = volume + " .list-value-lane";
	const int from = f.xAt(values, 0.5);
	const int to = f.xAt(values, 0.25);
	const int y = f.middle(values);
	f.press(from, y);
	f.moveTo(to, y);
	REQUIRE(std::abs(f.bar(volume) - 0.25) < 0.05);
	f.click(Fixture::point(spare, outside));
	CHECK(std::abs(f.bar(volume) - controller(100)) < 0.05); // at once, not only once a click selects a note
	f.settle(f.high);
	CHECK(std::abs(f.event("controllers", f.events[0]).at("value").get<double>() - controller(100)) < 1e-9);
	CHECK(std::abs(f.bar(volume) - controller(100)) < 0.05);
	CHECK(f.steps() == before);
}

TEST_CASE("a press in the list editor ends a gesture whose mouseup never came, without its effect", "[ui]")
{
	Fixture f;
	const int header = f.middle(".list-editor-header");
	const ui::Point grip = f.grip(f.low);
	const int half = f.halfway(f.low);
	const size_t before = f.steps();

	// A move: a click on the list editor's header moves nothing.
	f.press(grip.x, grip.y);
	f.click(Fixture::point(half, header));
	f.settle(f.high);
	CHECK(f.event("notes", f.low).at("position") == 0);
	CHECK(f.steps() == before);

	// A value display drag: the click on the header sets no value, and the bar shows the event's value again.
	const std::string volume = row("controller", f.events[0]);
	const std::string values = volume + " .list-value-lane";
	const int from = f.xAt(values, 0.5);
	const int to = f.xAt(values, 0.25);
	const int y = f.middle(values);
	f.press(from, y);
	f.moveTo(to, y);
	REQUIRE(std::abs(f.bar(volume) - 0.25) < 0.05);
	f.click(Fixture::point(to, header));
	CHECK(std::abs(f.bar(volume) - controller(100)) < 0.05); // at once, not only once a click selects a note
	f.settle(f.low);
	CHECK(std::abs(f.event("controllers", f.events[0]).at("value").get<double>() - controller(100)) < 1e-9);
	CHECK(std::abs(f.bar(volume) - controller(100)) < 0.05);
	CHECK(f.steps() == before);
}

TEST_CASE("a gesture on the list editor released or pressed over another document of the window ends there", "[ui]")
{
	// #864: a floating panel is a document of its own in the window's context. The list editor hears the mouseup and
	// the press that ends a gesture in every document of the window, not only in its own.
	Fixture f;
	const std::string volume = row("controller", f.events[0]);
	const std::string values = volume + " .list-value-lane";
	const int y = f.middle(values);
	const int from = f.xAt(values, 0.5);
	const int to = f.xAt(values, 0.75);
	const int spare = f.spare();
	const int toolbar = f.middle(".midi-editor-toolbar");
	ui::Window* window = f.window ? f.app.shell().find(*f.window) : nullptr;
	REQUIRE(window != nullptr);
	Rml::ElementDocument* panel = window->context().LoadDocumentFromMemory(
		"<rml><head><style>body { position: absolute; left: " + std::to_string(spare - 20) +
		"px; top: " + std::to_string(toolbar - 8) +
		"px; width: 40px; height: 16px; z-index: 100; }</style></head>"
		"<body id=\"floating-panel\"/></rml>");
	REQUIRE(panel != nullptr);
	panel->Show();
	f.app.shell().step(std::chrono::milliseconds(0));
	const ui::Target over{"", 0, ui::Point{spare, toolbar}};
	REQUIRE(f.app.ui().move(f.window, over).at("element").at("id") == "floating-panel");
	const size_t before = f.steps();
	const auto value = [&] { return f.event("controllers", f.events[0]).at("value").get<double>(); };

	// A value drag released over the panel commits the value it set in the editor.
	f.press(from, y);
	f.moveTo(f.xAt(values, 0.25), y);
	REQUIRE(std::abs(f.bar(volume) - 0.25) < 0.05);
	f.app.ui().release(f.window, over, ui::MouseButton::Left);
	REQUIRE(f.app.waitUntil([&] { return std::abs(value() - 0.25) < 0.02; }));
	CHECK(f.steps() == before + 1);

	// A value drag whose mouseup never came ends without its effect at a press over the panel; the release in the
	// editor then sets nothing.
	f.press(from, y);
	f.moveTo(to, y);
	REQUIRE(std::abs(f.bar(volume) - 0.75) < 0.05);
	f.app.ui().press(f.window, over, ui::MouseButton::Left);
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.bar(volume) - 0.25) < 0.05; }));
	f.app.ui().release(f.window, Fixture::point(to, y), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(std::abs(value() - 0.25) < 0.02);
	CHECK(f.steps() == before + 1);
	window->context().UnloadDocument(panel);
}

TEST_CASE("a value display drag whose release was lost ends without its effect as the mouse leaves the window", "[ui]")
{
	// The mouse leaves the window before it moves, as when the window loses the focus: no drag starts, so no dragend
	// comes. The drag ends at the leave, without its effect (#1756): the mouse back over the value display with the
	// button up sets nothing.
	Fixture f;
	const size_t before = f.steps();
	const std::string volume = row("controller", f.events[0]);
	const std::string values = volume + " .list-value-lane";
	const int y = f.middle(values);
	f.press(f.xAt(values, 0.25), y);
	REQUIRE(std::abs(f.bar(volume) - 0.25) < 0.05);
	f.context().ProcessMouseLeave();
	f.context().ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(std::abs(f.bar(volume) - controller(100)) < 0.05);
	f.moveTo(f.xAt(values, 0.75), y);
	CHECK(std::abs(f.bar(volume) - controller(100)) < 0.05);
	f.settle(f.low);
	CHECK(std::abs(f.event("controllers", f.events[0]).at("value").get<double>() - controller(100)) < 1e-9);
	CHECK(f.steps() == before);
}

TEST_CASE("another button pressed and released during a move doesn't end it", "[ui]")
{
	Fixture f;
	const ui::Point grip = f.grip(f.low);
	const int half = f.halfway(f.low);
	const size_t before = f.steps();
	// The right button's mouseup doesn't end the move there: the click that then selects a note cancels it.
	f.press(grip.x, grip.y);
	f.moveTo(half, grip.y);
	f.context().ProcessMouseButtonDown(1, 0);
	f.context().ProcessMouseButtonUp(1, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.settle(f.high);
	CHECK(f.event("notes", f.low).at("position") == 0);
	CHECK(f.steps() == before);
	// Nor does its mousedown: the left button's mouseup ends the move, in one undo step.
	f.press(grip.x, grip.y);
	f.moveTo(half, grip.y);
	f.context().ProcessMouseButtonDown(1, 0);
	f.context().ProcessMouseButtonUp(1, 0);
	f.context().ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.low).at("position") == 2 * g_quarter; }));
	CHECK(f.event("notes", f.high).at("position") == g_quarter);
	CHECK(f.steps() == before + 1);
}

TEST_CASE("Delete and Backspace delete the selected events, but not while a value is typed", "[ui]")
{
	Fixture f;
	// Delete removes the selected note and controller event in one undo step (pp. 1255, 1258).
	f.click(of(row("note", f.low) + " .list-type"));
	f.click(of(row("controller", f.events[0]) + " .list-type"), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 1; }));
	REQUIRE(f.view().at("selection").size() == 1);
	const size_t before = f.steps();
	f.app.ui().key(f.window, "Delete");
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 6; }));
	CHECK(f.event("notes", f.low).is_null());
	CHECK(f.event("controllers", f.events[0]).is_null());
	CHECK(f.event("notes", f.high) != nullptr);
	CHECK(f.steps() == before + 1);

	// Backspace while a value is typed edits the text; once the SysEx message is selected, it deletes the message.
	const std::string sysEx = row("controller", f.events[5]);
	f.click(of(sysEx + " textdisplay[field=start]"), 2);
	f.app.ui().key(f.window, "Backspace");
	f.app.ui().key(f.window, "Escape");
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click(of(sysEx + " .list-type"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 1; }));
	CHECK(f.event("controllers", f.events[5]) != nullptr);
	f.app.ui().key(f.window, "Backspace");
	REQUIRE(f.app.waitUntil([&] { return f.event("controllers", f.events[5]).is_null(); }));
	CHECK(f.app.waitUntil([&] { return f.types().size() == 5; }));
}

TEST_CASE("the editor window's Edit > Delete deletes the list editor's selected events", "[ui]")
{
	// #3004: not the part, which is selected in the project window.
	Fixture f;
	f.app.appUi().docking().setVisible("editorWindow", "menuBar", true);
	const std::string item = "#edit-menu menuitem[command=\"edit.delete\"]";
	const auto disabled = [&] { return f.elements(item).at(0).at("attributes").contains("disabled"); };
	f.click(of(row("note", f.low) + " .list-type"));
	f.click(of(row("controller", f.events[0]) + " .list-type"), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return !disabled(); }));
	const size_t before = f.steps();
	const size_t parts = f.app.call("project.get").at("midiParts").size();
	f.click(of("#menu-bar button[menu=edit-menu]"));
	f.click(of(item));
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 6; }));
	CHECK(f.steps() == before + 1);
	CHECK(f.app.call("project.get").at("midiParts").size() == parts);
	CHECK(f.app.waitUntil([&] { return disabled(); }));
}

TEST_CASE("Alt and a drag in the event display copy the selected events", "[ui]")
{
	Fixture f;
	// The low note and the volume event, half a bar later, with all their values, in one undo step (p. 1255).
	f.click(of(row("note", f.low) + " .list-type"));
	f.click(of(row("controller", f.events[0]) + " .list-type"), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 1; }));
	const size_t before = f.steps();
	const ui::Point grip = f.grip(f.low);
	f.app.ui().drag(f.window, Fixture::point(grip.x, grip.y), Fixture::point(f.halfway(f.low), grip.y), {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 10; }));
	CHECK(f.event("notes", f.low).at("position") == 0);
	CHECK(f.event("controllers", f.events[0]).at("position") == 0);
	const Json part = f.app.call("project.get").at("midiParts").at(0);
	const Json note = part.at("notes").back();
	CHECK(note.at("position") == 2 * g_quarter);
	CHECK(note.at("pitch") == 60);
	CHECK(std::abs(note.at("velocity").get<double>() - (64.0 / 127.0)) < 1e-4);
	const Json volume = part.at("controllers").back();
	CHECK(volume.at("position") == 2 * g_quarter);
	CHECK(volume.at("number") == 7);
	CHECK(std::abs(volume.at("value").get<double>() - controller(100)) < 1e-9);
	CHECK(f.steps() == before + 1);
}

TEST_CASE("a drag at a note's end in the event display resizes the selected notes", "[ui]")
{
	Fixture f;
	// Both notes a quarter longer, snapped, in one undo step; the controller event selected too stays (p. 1255).
	f.click(of(row("note", f.low) + " .list-type"));
	f.click(of(row("note", f.high) + " .list-type"), 1, {"shift"});
	f.click(of(row("controller", f.events[0]) + " .list-type"), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 1; }));
	const size_t before = f.steps();
	const Json shown = f.box(row("note", f.low) + " .list-event");
	const int x = static_cast<int>(std::lround(shown.at("x").get<double>() + shown.at("width").get<double>() - 2));
	const int y = f.middle(row("note", f.low) + " .list-event");
	const auto quarter =
		static_cast<int>(std::lround(f.box(row("note", f.low) + " .list-event-lane").at("width").get<double>() / 4));
	f.app.ui().drag(f.window, Fixture::point(x, y), Fixture::point(x + quarter, y));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.high).at("length") == 2 * g_quarter; }));
	CHECK(f.event("notes", f.low).at("length") == 2 * g_quarter);
	CHECK(f.event("notes", f.low).at("position") == 0);
	CHECK(f.event("notes", f.high).at("position") == g_quarter);
	CHECK(f.event("controllers", f.events[0]).at("position") == 0);
	CHECK(f.steps() == before + 1);
}

TEST_CASE("a click in the event display without a drag changes no event, off the quantize grid too", "[ui]")
{
	Fixture f;
	// The low note ends a tenth of a quarter after the first one, off the grid; the SysEx message is a tick after
	// three.
	const std::string low = row("note", f.low);
	const double width = f.box(low + " .list-event").at("width").get<double>();
	f.app.call("note.set",
		{{"part", f.part}, {"notes", Json::array({{{"id", f.low}, {"length", g_quarter + (g_quarter / 10)}}})}});
	REQUIRE(f.event("notes", f.low).at("length") == g_quarter + (g_quarter / 10));
	REQUIRE(f.app.waitUntil([&] { return f.box(low + " .list-event").at("width").get<double>() > width; }));
	const size_t before = f.steps();

	// A press and release at the note's end selects it, and its length stays.
	const Json shown = f.box(low + " .list-event");
	f.click(
		Fixture::point(static_cast<int>(std::lround(shown.at("x").get<double>() + shown.at("width").get<double>() - 2)),
			f.middle(low + " .list-event")));
	f.settle(f.high);
	CHECK(f.event("notes", f.low).at("length") == g_quarter + (g_quarter / 10));

	// An Alt-click on the SysEx message copies nothing, a click moves it nowhere.
	const Json sysEx = f.box(row("controller", f.events[5]) + " .list-event");
	const ui::Target middle = Fixture::point(
		static_cast<int>(std::lround(sysEx.at("x").get<double>() + (sysEx.at("width").get<double>() / 2))),
		static_cast<int>(std::lround(sysEx.at("y").get<double>() + (sysEx.at("height").get<double>() / 2))));
	f.click(middle, 1, {"alt"});
	f.click(middle);
	f.settle(f.high);
	CHECK(f.event("controllers", f.events[5]).at("position") == (3 * g_quarter) + 1);
	CHECK(f.types().size() == 8);
	CHECK(f.steps() == before);
}

TEST_CASE("the selection rectangle in the event display selects the events it encloses", "[ui]")
{
	Fixture f;
	// The rows in playback order: the low note and the volume event at the start, the high note a quarter in, the
	// program change and the pitch bend at half a bar, then the aftertouch, the poly pressure and the SysEx (p. 1255).
	const std::string low = row("note", f.low);
	const std::string high = row("note", f.high);
	const std::string volume = row("controller", f.events[0]);
	const std::string program = row("controller", f.events[1]);
	const std::string bend = row("controller", f.events[2]);
	const std::string lane = low + " .list-event-lane"; // the rows' lanes share their left edge and width
	const size_t before = f.steps();

	// A drag off the events draws the rectangle (.tool-rectangle.shown while it goes on) and selects the events it
	// encloses: the two notes, whose bars its time range touches, not the volume event before it.
	const int fromX = f.xAt(lane, 0.6);
	const int toX = f.xAt(lane, 0.05);
	f.press(fromX, f.middle(high + " .list-event-lane"));
	f.moveTo(toX, f.middle(low + " .list-event-lane"));
	CHECK(f.has(".list-editor-rows .tool-rectangle", "shown"));
	f.context().ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(!f.has(".list-editor-rows .tool-rectangle", "shown"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json view = f.view();
			return view.at("selection").size() == 2 && view.at("controllerSelection").empty();
		}));
	CHECK(f.has(low, "selected"));
	CHECK(f.has(high, "selected"));
	CHECK(!f.has(volume, "selected"));

	// Another rectangle replaces the selection: the program change and the pitch bend at half a bar.
	f.app.ui().drag(f.window, f.at(program + " .list-event-lane", 0.95), f.at(bend + " .list-event-lane", 0.45));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json view = f.view();
			return view.at("selection").empty() && view.at("controllerSelection").size() == 2;
		}));
	CHECK(f.has(program, "selected"));
	CHECK(f.has(bend, "selected"));
	CHECK(!f.has(low, "selected"));

	// Shift with the rectangle adds what it encloses: the low note and the volume event at the start.
	f.app.ui().drag(f.window, f.at(volume + " .list-event-lane", 0.3), f.at(low + " .list-event-lane", 0.0), {"shift"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json view = f.view();
			return view.at("selection").size() == 1 && view.at("controllerSelection").size() == 3;
		}));
	CHECK(f.has(low, "selected"));
	CHECK(f.has(volume, "selected"));

	// Ctrl (Cmd) with it toggles what it encloses within the selection: the program change and the pitch bend leave.
	f.app.ui().drag(
		f.window, f.at(program + " .list-event-lane", 0.95), f.at(bend + " .list-event-lane", 0.45), {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json view = f.view();
			return view.at("selection").size() == 1 && view.at("controllerSelection").size() == 1;
		}));
	CHECK(!f.has(program, "selected"));
	CHECK(!f.has(bend, "selected"));
	CHECK(f.has(volume, "selected"));

	// A rectangle released past the window's edge selects there all the same.
	const Rml::Vector2i size = f.context().GetDimensions();
	f.press(fromX, f.middle(high + " .list-event-lane"));
	f.moveTo(toX, f.middle(low + " .list-event-lane"));
	f.moveTo(toX, size.y + 40);
	f.context().ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	// The rectangle spans from the pressed row down past the window: the high note, the program change and the
	// pitch bend, not the rows above the press.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json view = f.view();
			return view.at("selection").size() == 1 && view.at("controllerSelection").size() == 2;
		}));
	CHECK(f.has(high, "selected"));
	CHECK(!f.has(low, "selected"));
	CHECK(f.has(program, "selected"));
	CHECK(f.has(bend, "selected"));

	// A click without a rectangle in the empty rest of the event display deselects, one on a row's empty lane
	// selects its event.
	f.click(f.at(".list-filler .list-event-lane", 0.5));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json view = f.view();
			return view.at("selection").empty() && view.at("controllerSelection").empty();
		}));
	f.click(f.at(low + " .list-event-lane", 0.9));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selection").size() == 1; }));
	CHECK(f.view().at("selection").at(0).at("note") == f.low);

	// Selecting is no edit: no undo step came of it.
	CHECK(f.steps() == before);
}

TEST_CASE("the mute tool mutes and unmutes events in the event display, one or a rectangle's", "[ui]")
{
	Fixture f;
	// A direction a quarter in, after the high note (#719, p. 1255).
	const auto direction =
		f.app
			.call("controller.add",
				{{"part", f.part},
					{"controllers",
						Json::array(
							{{{"position", g_quarter}, {"type", "articulation"}, {"articulation", "Staccato"}}})}})
			.at("controllers")
			.at(0)
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 9; }));
	const std::string low = row("note", f.low);
	const std::string high = row("note", f.high);
	const std::string staccato = row("controller", direction);
	const std::string volume = row("controller", f.events[0]);
	const auto noteMuted = [&](uint64_t id) { return f.event("notes", id).value("mute", false); };
	const auto directionMuted = [&] { return f.event("controllers", direction).value("muted", false); };
	const auto volumeMuted = [&] { return f.event("controllers", f.events[0]).value("muted", false); };
	// The Event Colors color of a row's event, empty in the style sheets' look.
	const auto color = [&](const std::string& selector)
	{ return f.elements(selector + " .list-event").at(0).value("attributes", Json::object()).value("color", ""); };
	REQUIRE(f.app.waitUntil([&] { return !color(low).empty(); })); // Velocity colors at first
	const std::string velocityColor = color(low);
	f.tool("mute");
	f.app.ui().move(f.window, f.at(low + " .list-event-lane", 0.7));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.ui().windows().at("cursor").get<std::string>() == "tool-mute");
	const size_t before = f.steps();

	// A click on an event mutes it, and the list shows it muted, without its velocity color; another click unmutes it
	// and the color comes back. It selects nothing.
	f.click(of(low + " .list-event"));
	REQUIRE(f.app.waitUntil([&] { return noteMuted(f.low) && f.has(low, "muted"); }));
	CHECK(color(low).empty());
	CHECK(f.steps() == before + 1);
	f.click(of(low + " .list-event"));
	REQUIRE(f.app.waitUntil([&] { return !noteMuted(f.low) && !f.has(low, "muted"); }));
	CHECK(color(low) == velocityColor);
	f.click(of(staccato + " .list-event"));
	REQUIRE(f.app.waitUntil([&] { return directionMuted() && f.has(staccato, "muted"); }));
	// Controller events of other types have a mute too.
	f.click(of(volume + " .list-event"));
	REQUIRE(f.app.waitUntil([&] { return volumeMuted() && f.has(volume, "muted"); }));
	CHECK(f.steps() == before + 4);
	CHECK(f.view().at("selection").empty());
	CHECK(f.view().at("controllerSelection").empty());

	// A rectangle from off the events toggles the mute of each event it encloses, in one undo step: the notes are
	// muted, the muted direction is unmuted, and the volume event at the start, outside its time range, stays muted.
	f.press(f.xAt(staccato + " .list-event-lane", 0.6), f.middle(staccato + " .list-event-lane"));
	f.moveTo(f.xAt(low + " .list-event-lane", 0.05), f.middle(low + " .list-event-lane"));
	CHECK(f.has(".list-editor-rows .tool-rectangle", "shown"));
	f.context().ProcessMouseButtonUp(0, 0);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(low, "muted") && f.has(high, "muted") && !f.has(staccato, "muted"); }));
	CHECK(noteMuted(f.low));
	CHECK(noteMuted(f.high));
	CHECK(!directionMuted());
	CHECK(volumeMuted());
	CHECK(f.steps() == before + 5);
	CHECK(f.view().at("selection").empty());

	// A click without a rectangle on a row's empty lane toggles its event, in the empty rest of the display nothing.
	f.click(f.at(high + " .list-event-lane", 0.9));
	REQUIRE(f.app.waitUntil([&] { return !noteMuted(f.high) && !f.has(high, "muted"); }));
	f.click(f.at(".list-filler .list-event-lane", 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().binding().waiting() == 0; }));
	CHECK(f.steps() == before + 6);
	CHECK(noteMuted(f.low));
}

TEST_CASE("the trim tool trims the notes' bars in the event display, one or along a drag's line", "[ui]")
{
	Fixture f;
	// The event display shows the part's whole bar at first (docs/features/list-editor.md), so that a place in a
	// row's lane is that fraction of the bar. The expected cuts are computed from the lane's actual box and the
	// pixel places used, so that the test doesn't depend on the window's size.
	const std::string low = row("note", f.low);
	const std::string high = row("note", f.high);
	const std::string volume = row("controller", f.events[0]);
	const std::string lowLane = low + " .list-event-lane";
	const std::string highLane = high + " .list-event-lane";
	const auto note = [&](uint64_t id) { return f.event("notes", id); };
	const auto near = [](int64_t value, int64_t expected) { return std::abs(value - expected) <= g_quarter / 8; };
	// The ticks the event display maps a pixel place in a lane to: the parts' whole bar is what it shows.
	const auto ticksAt = [&](const std::string& lane, double x)
	{
		const Json shown = f.box(lane);
		return static_cast<int64_t>(
			std::llround((x - shown.at("x").get<double>()) / shown.at("width").get<double>() * g_bar));
	};
	// Whether the event display shows a note's bar at a position with a length: the lanes span the whole bar, so
	// the bar's box follows from the lane's one. The trim gestures cut using the rows' data, so a gesture after a
	// change waits for the bars to show it, not just for the engine to have it.
	const auto barShown = [&](const std::string& rowSel, const std::string& lane, int64_t position, int64_t length)
	{
		const Json laneBox = f.box(lane);
		const Json bar = f.box(rowSel + " .list-event");
		const double x =
			laneBox.at("x").get<double>() + (laneBox.at("width").get<double>() * static_cast<double>(position) / g_bar);
		const double width = laneBox.at("width").get<double>() * static_cast<double>(length) / g_bar;
		return std::abs(bar.at("x").get<double>() - x) <= 1.5 && std::abs(bar.at("width").get<double>() - width) <= 1.5;
	};
	f.tool("trim");
	f.app.ui().move(f.window, f.at(lowLane, 0.7));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.ui().windows().at("cursor").get<std::string>() == "tool-split");
	const size_t before = f.steps();

	// A click on a note's bar cuts off its end from the mouse on (pp. 1215, 1245). It selects nothing.
	const int cutX = f.xAt(lowLane, 0.125);
	f.click(Fixture::point(cutX, f.middle(lowLane)));
	const int64_t cutAt = ticksAt(lowLane, cutX);
	REQUIRE(f.app.waitUntil([&] { return near(note(f.low).at("length").get<int64_t>(), cutAt); }));
	REQUIRE(f.app.waitUntil([&] { return barShown(low, lowLane, 0, cutAt); }));
	CHECK(f.steps() == before + 1);
	CHECK(f.view().at("selection").empty());

	// With Alt (Opt) it cuts off the start up to the mouse, which moves the note in the list (p. 1255).
	const int startX = f.xAt(highLane, 0.375);
	f.click(Fixture::point(startX, f.middle(highLane)), 1, {"alt"});
	const int64_t startAt = ticksAt(highLane, startX);
	REQUIRE(f.app.waitUntil([&] { return near(note(f.high).at("position").get<int64_t>(), startAt); }));
	CHECK(near(note(f.high).at("length").get<int64_t>(), (2 * g_quarter) - startAt));
	REQUIRE(f.app.waitUntil([&] { return barShown(high, highLane, startAt, (2 * g_quarter) - startAt); }));
	CHECK(f.steps() == before + 2);

	// A click on a controller event, which has no length to trim, and one without a drag off the events in the empty
	// rest of the display change nothing.
	f.click(of(volume + " .list-event"));
	f.click(f.at(".list-filler .list-event-lane", 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().binding().waiting() == 0; }));
	CHECK(f.steps() == before + 2);
	CHECK(near(note(f.low).at("length").get<int64_t>(), cutAt));

	// A drag across rows shows a line from the press to the mouse and, at the release, cuts each note whose row the
	// line spans where it passes the row's middle, within one row at the release (p. 1215): the low note where the
	// line ends, the high one where it was pressed. Both in one undo step.
	const int pressX = f.xAt(highLane, 0.45);
	const int releaseX = f.xAt(lowLane, 0.1);
	const ui::Target pressed = Fixture::point(pressX, f.middle(highLane));
	const ui::Target released = Fixture::point(releaseX, f.middle(lowLane));
	f.app.ui().press(f.window, pressed, ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().move(f.window, released);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.has(".list-editor-rows .list-editor-trim-line", "shown"));
	f.app.ui().release(f.window, released, ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(!f.has(".list-editor-rows .list-editor-trim-line", "shown"));
	const int64_t highStart = note(f.high).at("position").get<int64_t>();
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return near(note(f.low).at("length").get<int64_t>(), ticksAt(lowLane, releaseX)) &&
				near(note(f.high).at("length").get<int64_t>(), ticksAt(highLane, pressX) - highStart);
		}));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return barShown(low, lowLane, 0, ticksAt(lowLane, releaseX)) &&
				barShown(high, highLane, highStart, ticksAt(highLane, pressX) - highStart);
		}));
	CHECK(f.steps() == before + 3);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return near(note(f.low).at("length").get<int64_t>(), cutAt) &&
				near(note(f.high).at("length").get<int64_t>(), (2 * g_quarter) - highStart);
		}));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return barShown(low, lowLane, 0, cutAt) && barShown(high, highLane, highStart, (2 * g_quarter) - highStart);
		}));

	// With Ctrl (Cmd) held at the press, the moves and the release, the line is vertical at the press, cutting every
	// note it crosses at the same time: the high note there; the low one's bar doesn't reach that far.
	const int ctrlPressX = f.xAt(highLane, 0.45);
	const ui::Target ctrlPressed = Fixture::point(ctrlPressX, f.middle(highLane));
	const ui::Target ctrlReleased = Fixture::point(f.xAt(lowLane, 0.45), f.middle(lowLane));
	f.app.ui().press(f.window, ctrlPressed, ui::MouseButton::Left, {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.ui().move(f.window, ctrlReleased, {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.has(".list-editor-rows .list-editor-trim-line", "shown"));
	f.app.ui().release(f.window, ctrlReleased, ui::MouseButton::Left, {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil(
		[&] { return near(note(f.high).at("length").get<int64_t>(), ticksAt(highLane, ctrlPressX) - highStart); }));
	CHECK(near(note(f.low).at("length").get<int64_t>(), cutAt));
	CHECK(f.steps() == before + 3); // the undo took the drag's step back
}

TEST_CASE("the auditioning column points at the event at the cursor, locates to an event and starts playback", "[ui]")
{
	Fixture f;
	const ui::TimeContext time = ui::projectTime(f.app.call("project.get"));
	const auto samples = [&time](int64_t ticks) { return time.tempo.toSamples(ticks, time.sampleRate); };
	const auto pointed = [&f]
	{
		std::vector<std::string> rows;
		for (const Json& each : f.elements(".list-editor-rows .list-row.at-cursor"))
			rows.push_back(each.at("attributes").value("note", each.at("attributes").value("controller", "")));
		return rows;
	};
	const std::string high = std::to_string(f.high);

	// The arrow is at the event that starts closest before the cursor (p. 1251), also between two events.
	f.app.call("transport.locate", {{"position", samples(g_quarter + (g_quarter / 2))}});
	REQUIRE(f.app.waitUntil([&] { return pointed() == std::vector<std::string>{high}; }));
	f.app.call("transport.locate", {{"position", samples(g_quarter)}});
	f.settle(f.high);
	CHECK(pointed() == std::vector<std::string>{high});
	// An event that moves without changing the list's order takes the arrow along: the program change moves from 2
	// quarters to 1.25, still after the high note, past the cursor at 1.5 quarters.
	f.app.call("transport.locate", {{"position", samples(g_quarter + (g_quarter / 2))}});
	f.app.call("controller.set",
		{{"part", f.part},
			{"controllers", Json::array({{{"id", f.events[1]}, {"position", g_quarter + (g_quarter / 4)}}})}});
	REQUIRE(f.app.waitUntil([&] { return pointed() == std::vector<std::string>{std::to_string(f.events[1])}; }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return pointed() == std::vector<std::string>{high}; }));

	// A click in the column moves the cursor to the event's start; a double click starts playback there, and another
	// one stops it.
	f.click(of(row("controller", f.events[3]) + " .list-audition"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("transport.get").at("position") == samples(3 * g_quarter); }));
	REQUIRE(f.app.waitUntil([&] { return pointed().size() == 1 && pointed() != std::vector<std::string>{high}; }));
	CHECK(f.app.call("transport.get").at("playing") == false);
	f.app.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
	f.app.call("audio.start");
	f.click(of(row("note", f.low) + " .list-audition"), 2);
	REQUIRE(f.app.waitUntil([&] { return f.app.call("transport.get").at("playing") == true; }));
	// The double click's first click locates to the note, its dblclick starts playback, and the click that ends it
	// doesn't locate again, which would play the first notes twice.
	std::vector<std::string> sent;
	const Json log = f.app.call("engine.commandLog");
	for (const Json& each : log.at("commands"))
		if (each.at("command") == "transport.locate" || each.at("command") == "transport.toggle")
			sent.push_back(each.at("command").get<std::string>());
	REQUIRE(sent.size() >= 2);
	CHECK(sent[sent.size() - 2] == "transport.locate");
	CHECK(sent.back() == "transport.toggle");
	// The arrow follows the playback position, past the events at the start.
	const std::vector<std::string> atStart = {std::to_string(f.low), std::to_string(f.events[0])};
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const std::vector<std::string> rows = pointed();
			return rows.size() == 1 && std::find(atStart.begin(), atStart.end(), rows[0]) == atStart.end();
		}));
	f.click(of(row("note", f.low) + " .list-audition"), 2);
	REQUIRE(f.app.waitUntil([&] { return f.app.call("transport.get").at("playing") == false; }));
}

TEST_CASE("the event display shows the project cursor on the ruler's axis, also zoomed and while playing", "[ui]")
{
	// #2833, reference manual p. 1245.
	Fixture f;
	const ui::TimeContext time = ui::projectTime(f.app.call("project.get"));
	const auto locate = [&](int64_t ticks)
	{ f.app.call("transport.locate", {{"position", time.tempo.toSamples(ticks, time.sampleRate)}}); };
	const std::string line = ".list-cursor-row .project-cursor";
	const std::string lane = ".list-filler .list-event-lane";
	// Where the line lies, as a share of the event display's width, whose box is the ruler's time axis.
	const auto share = [&]
	{
		const Json shown = f.box(lane);
		return (f.box(line).at("x").get<double>() - shown.at("x").get<double>()) / shown.at("width").get<double>();
	};
	const auto at = [&](double expected)
	{ return f.elements(line).at(0).at("visible") == true && std::abs(share() - expected) < 0.005; };

	const Json ruler = f.box(".list-editor-header ruler.list-ruler");
	CHECK(ruler.at("x").get<double>() == f.box(lane).at("x").get<double>());
	CHECK(ruler.at("width").get<double>() == f.box(lane).at("width").get<double>());
	REQUIRE(f.app.waitUntil([&] { return at(0.0); }));
	locate(g_quarter);
	REQUIRE(f.app.waitUntil([&] { return at(0.25); }));

	// Zoomed in by 2 around three quarters of the width, the display shows 1.5 to 3.5 quarters: the cursor at a quarter
	// is off it, the one at 2.5 quarters in the middle.
	f.tool("zoom");
	f.click(f.at(lane, 0.75));
	REQUIRE(f.app.waitUntil([&] { return f.elements(line).at(0).at("visible") == false; }));
	locate((2 * g_quarter) + (g_quarter / 2));
	REQUIRE(f.app.waitUntil([&] { return at(0.5); }));
	// Scrolling takes it along: a tenth of the stretch per line.
	f.app.ui().wheel(f.window, f.at(lane, 0.5), 0.0F, -1.0F, {"shift"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return at(0.6); }));

	// It follows playback, over the whole range again.
	f.click(f.at(lane, 0.5), 1, {"alt"});
	locate(0);
	REQUIRE(f.app.waitUntil([&] { return at(0.0); }));
	f.app.call("audio.setDevice", {{"blockSize", 256}}); // the dummy device
	f.app.call("audio.start");
	f.app.call("transport.play");
	REQUIRE(f.app.waitUntil([&] { return share() > 0.05; }));
	f.app.call("transport.stop");
}

namespace
{
	// #2138: a gesture's undo step has one name, whether it reaches one part, one command on its own, or two, a
	// history.transaction, and one of its own for notes and controller events together. Each gesture has a test
	// case of its own, since every section starts the app: all 32 sections in one test case took 190 s under tsan,
	// too close to ctest's limit of 300 s on a slower runner (#2202).
	void checkGestureUndoName(const std::string& gesture, const std::string& kind)
	{
		const bool both = GENERATE(false, true);
		CAPTURE(both, gesture, kind);
		Fixture f;
		const std::string first =
			row(kind == "controllers" ? "controller" : "note", kind == "controllers" ? f.events[0] : f.low);
		std::string second =
			kind == "notes" ? row("note", f.high) : row("controller", f.events[kind == "events" ? 0 : 1]);
		if (both)
		{
			const auto other = f.app.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}})
								   .at("part")
								   .at("id")
								   .get<uint64_t>();
			const bool note = kind == "notes";
			const Json added = note
				? f.app.call("note.add",
					  {{"part", other},
						  {"notes",
							  {{{"position", 0}, {"length", g_quarter}, {"pitch", 67}, {"velocity", 50.0 / 127.0}}}}})
				: f.app.call("controller.add",
					  {{"part", other},
						  {"controllers", {{{"position", 0}, {"number", 7}, {"value", controller(30)}}}}});
			second = row(
				note ? "note" : "controller", added.at(note ? "notes" : "controllers").at(0).at("id").get<uint64_t>());
			f.app.call("editor.open", {{"editor", "window"}, {"parts", {f.part, other}}});
			REQUIRE(f.app.waitUntil([&] { return !f.elements(second).empty(); }));
		}
		f.click(of(first + " .list-type"));
		f.click(of(second + " .list-type"), 1, {"shift"});
		REQUIRE(f.app.waitUntil(
			[&]
			{
				const Json view = f.view();
				return view.at("selection").size() + view.at("controllerSelection").size() == 2;
			}));
		const size_t before = f.steps();
		if (gesture == "type")
		{
			f.type(first + " textdisplay[field=channel]", "2");
		}
		else if (gesture == "delete")
		{
			f.app.ui().key(f.window, "Delete");
		}
		else if (gesture == "values")
		{
			const std::string from = first + " .list-value-lane";
			const std::string to = second + " .list-value-lane";
			f.press(f.xAt(from, 0.75), f.middle(from));
			f.moveTo(f.xAt(to, 0.25), f.middle(to));
			f.context().ProcessMouseButtonUp(0, 0);
		}
		else
		{
			// A quarter of the event display later, from the first event, or from its end to resize it.
			const Json shown = f.box(first + " .list-event");
			const double x = shown.at("x").get<double>();
			const double width = shown.at("width").get<double>();
			const int from =
				static_cast<int>(std::lround(gesture == "resize" ? x + width - 2 : x + std::min(width / 2, 10.0)));
			const int y = f.middle(first + " .list-event");
			const auto quarter =
				static_cast<int>(std::lround(f.box(first + " .list-event-lane").at("width").get<double>() / 4));
			f.app.ui().drag(f.window, Fixture::point(from, y), Fixture::point(from + quarter, y),
				gesture == "copy" ? std::vector<std::string>{"alt"} : std::vector<std::string>{});
		}
		f.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(f.app.waitUntil([&] { return f.app.call("history.get").at("position") == before + 1; }));
		const Json history = f.app.call("history.get");
		REQUIRE(history.at("steps").size() == before + 1);
		std::string verb = "Change ";
		if (gesture == "copy")
			verb = "Add ";
		else if (gesture == "delete")
			verb = "Remove ";
		CHECK(history.at("steps").at(before).at("action") == verb + kind);
	}
}

TEST_CASE("list editor typing keeps its undo name over one part and two", "[ui]")
{
	checkGestureUndoName("type", GENERATE(as<std::string>(), "notes", "controllers", "events"));
}

TEST_CASE("list editor value drags keep their undo name over one part and two", "[ui]")
{
	checkGestureUndoName("values", GENERATE(as<std::string>(), "notes", "controllers", "events"));
}

TEST_CASE("list editor moves keep their undo name over one part and two", "[ui]")
{
	checkGestureUndoName("move", GENERATE(as<std::string>(), "notes", "controllers", "events"));
}

TEST_CASE("list editor resizes keep their undo name over one part and two", "[ui]")
{
	checkGestureUndoName("resize", "notes");
}

TEST_CASE("list editor copies keep their undo name over one part and two", "[ui]")
{
	checkGestureUndoName("copy", GENERATE(as<std::string>(), "notes", "controllers", "events"));
}

TEST_CASE("list editor deletes keep their undo name over one part and two", "[ui]")
{
	checkGestureUndoName("delete", GENERATE(as<std::string>(), "notes", "controllers", "events"));
}

// #719: the list editor edits a program change's bank select, which has no column of its own in the reference manual's
// list (p. 1253, where a program change's Main Value is unused).
TEST_CASE("a program change's Main Value is its bank, typed for the selected ones and taken away when empty", "[ui]")
{
	Fixture f;
	const std::string program = row("controller", f.events[1]);
	const std::string value = program + " textdisplay[field=value]";
	const auto bank = [&](uint64_t id) { return f.event("controllers", id).value("bank", Json()); };
	// Without a bank the cell is empty, but it takes one.
	CHECK(f.cell(program, "value").empty());
	CHECK_FALSE(f.elements(value).at(0).at("attributes").contains("disabled"));
	f.type(value, "3");
	REQUIRE(f.app.waitUntil([&] { return bank(f.events[1]) == 3 && f.cell(program, "value") == "3"; }));
	// With another one selected that has bank 10 they keep their distance, and the bank goes no higher than 16383.
	const auto other =
		f.app
			.call("controller.add",
				{{"part", f.part},
					{"controllers", {{{"position", g_quarter}, {"type", "program"}, {"number", 7}, {"bank", 10}}}}})
			.at("controllers")
			.at(0)
			.at("id")
			.get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.cell(row("controller", other), "value") == "10"; }));
	f.click(of(program + " .list-type"));
	f.click(of(row("controller", other) + " .list-type"), 1, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 2; }));
	f.type(value, "5");
	REQUIRE(f.app.waitUntil([&] { return bank(other) == 12; }));
	CHECK(bank(f.events[1]) == 5);
	f.type(value, "16380");
	REQUIRE(f.app.waitUntil([&] { return bank(other) == 16383; }));
	CHECK(bank(f.events[1]) == 16380);
	// With Ctrl (Cmd) both take exactly the typed bank.
	f.type(value, "7", "Ctrl+Enter");
	REQUIRE(f.app.waitUntil([&] { return bank(other) == 7; }));
	CHECK(bank(f.events[1]) == 7);
	// Nothing typed takes both banks away, in one undo step.
	const size_t before = f.steps();
	f.click(of(value), 2);
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().key(f.window, "Backspace");
	f.app.ui().key(f.window, "Enter");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return bank(other).is_null() && bank(f.events[1]).is_null(); }));
	CHECK(f.steps() == before + 1);
	CHECK(f.app.waitUntil([&] { return f.cell(program, "value").empty(); }));
}

TEST_CASE(
	"the ruler shows the event display's stretch, which the zoom tool, the wheel and the ruler zoom and scroll", "[ui]")
{
	Fixture f;
	const std::string filler = ".list-filler .list-event-lane";
	// What the ruler shows, in quarter notes: the event display's stretch.
	const auto shows = [&](double start, double end)
	{
		const Json ruler = f.elements(".list-editor-header ruler.list-ruler").at(0).at("attributes");
		return std::abs(std::stod(ruler.value("start", "nan")) - start) < 0.02 &&
			std::abs(std::stod(ruler.value("end", "nan")) - end) < 0.02;
	};
	// The ruler lies over the event display: as wide as the rows' event lanes, which the body's scrollbar narrows.
	CHECK(shows(0.0, 4.0));
	CHECK(f.box(".list-editor-header .list-ruler").at("width") == f.box(filler).at("width"));
	CHECK(f.box(".list-editor-header .list-ruler").at("x") == f.box(filler).at("x"));
	const auto eventWidth = [&](uint64_t note)
	{
		return f.box(row("note", note) + " .list-event").at("width").get<double>() /
			f.box(row("note", note) + " .list-event-lane").at("width").get<double>();
	};
	CHECK(std::abs(eventWidth(f.high) - 0.25) < 0.01);

	// The zoom tool zooms in by 2 around the click, with Alt out again (p. 101). The click is on a whole pixel: where
	// it is in the width.
	const double three = static_cast<double>(std::lround(0.75 * f.box(filler).at("width").get<double>())) /
		f.box(filler).at("width").get<double>();
	f.tool("zoom");
	f.click(f.at(filler, 0.75));
	f.apart();
	REQUIRE(f.app.waitUntil([&] { return shows(2.0 * three, (2.0 * three) + 2.0); }));
	CHECK(std::abs(eventWidth(f.high) - 0.5) < 0.01);
	f.click(f.at(filler, 0.75), 1, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 4.0); }));
	// It zooms out no further than the parts' range.
	f.click(f.at(filler, 0.75), 1, {"alt"});
	CHECK(shows(0.0, 4.0));

	// Ctrl (Cmd) and the wheel zoom around the mouse, 1.25 per line; Shift and the wheel scroll a tenth of what shows
	// per line, as far as the parts' end; the plain wheel leaves the stretch.
	f.app.ui().wheel(f.window, f.at(filler, 0.5), 0.0F, -3.0F, {"ctrl"});
	const double length = 4.0 * std::pow(1.25, -3.0);
	REQUIRE(f.app.waitUntil([&] { return shows(2.0 - (length / 2), 2.0 + (length / 2)); }));
	f.app.ui().wheel(f.window, f.at(filler, 0.5), 0.0F, 1.0F, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return shows(2.0 - (length * 0.4), 2.0 + (length * 0.6)); }));
	f.app.ui().wheel(f.window, f.at(filler, 0.5), 0.0F, 1.0F);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(shows(2.0 - (length * 0.4), 2.0 + (length * 0.6)));
	f.app.ui().wheel(f.window, f.at(filler, 0.5), 0.0F, 20.0F, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return shows(4.0 - length, 4.0); }));
	f.app.ui().wheel(f.window, f.at(".list-editor-header .list-ruler", 0.5), 0.0F, 10.0F, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 4.0); }));

	// A drag down in the ruler's lower half zooms in by 2 per 40 dp around where it started, which follows the mouse
	// across; up zooms out. One in its upper half, which is for the locators, doesn't zoom (p. 101).
	const std::string ruler = ".list-editor-header .list-ruler";
	const Json rulerBox = f.box(ruler);
	const auto upper =
		static_cast<int>(std::lround(rulerBox.at("y").get<double>() + (rulerBox.at("height").get<double>() / 4)));
	const auto top =
		static_cast<int>(std::lround(rulerBox.at("y").get<double>() + (rulerBox.at("height").get<double>() * 3 / 4)));
	const auto dp40 = static_cast<int>(std::lround(40.0F * f.context().GetDensityIndependentPixelRatio()));
	f.app.ui().drag(
		f.window, Fixture::point(f.xAt(ruler, 0.5), upper), Fixture::point(f.xAt(ruler, 0.25), upper + dp40));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(shows(0.0, 4.0));
	f.app.ui().drag(f.window, Fixture::point(f.xAt(ruler, 0.5), top), Fixture::point(f.xAt(ruler, 0.25), top + dp40));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return shows(1.5, 3.5); }));

	// The tools work in the stretch shown: the draw tool draws where the event display is clicked.
	f.tool("draw");
	f.click(f.at(filler, 0.55));
	REQUIRE(f.app.waitUntil([&] { return f.notes() == 3; }));
	CHECK(f.app.call("project.get").at("midiParts").at(0).at("notes").back().at("position") == 5 * g_quarter / 2);

	f.app.ui().drag(
		f.window, Fixture::point(f.xAt(ruler, 0.5), top), Fixture::point(f.xAt(ruler, 0.5), top - (2 * dp40)));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 4.0); }));
}

TEST_CASE("the event display's stretch stays in place at the least zoom and within the parts as they change", "[ui]")
{
	Fixture f;
	const std::string filler = ".list-filler .list-event-lane";
	// What the ruler shows, in quarter notes: the event display's stretch.
	const auto shown = [&]
	{
		const Json ruler = f.elements(".list-editor-header ruler.list-ruler").at(0).at("attributes");
		return std::pair{std::stod(ruler.value("start", "nan")), std::stod(ruler.value("end", "nan"))};
	};
	const auto shows = [&](double start, double end)
	{
		const auto [from, to] = shown();
		return std::abs(from - start) < 0.01 && std::abs(to - end) < 0.01;
	};

	// The zoom tool zooms in by 2 around the click, which stays at three quarters of the width, as far as a sixteenth
	// note; a further click there leaves the stretch where it is. The click is on a whole pixel: where it is in the
	// width, of the part's 4 quarter notes shown at first.
	const double width = f.box(filler).at("width").get<double>();
	const double three = static_cast<double>(std::lround(0.75 * width)) / width;
	f.tool("zoom");
	for (int i = 0; i < 4; ++i)
	{
		f.click(f.at(filler, 0.75));
		f.apart();
	}
	const double start = 3.75 * three; // the click stays at 4 * three, three of the sixteenth's width after the start
	REQUIRE(f.app.waitUntil([&] { return shows(start, start + 0.25); }));
	f.click(f.at(filler, 0.75));
	f.apart();
	CHECK(shows(start, start + 0.25));

	// Zoomed in near the part's end, the stretch keeps its length inside the part as it shortens.
	f.app.ui().wheel(f.window, f.at(filler, 0.5), 0.0F, 20.0F, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 4.0); }));
	f.click(f.at(filler, 0.75));
	f.apart();
	REQUIRE(f.app.waitUntil([&] { return shows(2.0 * three, (2.0 * three) + 2.0); }));
	f.app.call("midiPart.set", {{"part", f.part}, {"length", 3 * g_quarter}});
	REQUIRE(f.app.waitUntil([&] { return shows(1.0, 3.0); }));

	// Showing the whole range, it follows the part to its new end as it grows.
	f.click(f.at(filler, 0.5), 1, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 3.0); }));
	f.app.call("midiPart.set", {{"part", f.part}, {"length", 2 * g_bar}});
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 8.0); }));
}

TEST_CASE("the list editor's toolbar nudges the selected events by a step of the nudge grid", "[ui]")
{
	Fixture f;
	// The Nudge Settings menu (p. 1246): the links, the nudge grid's own time format, and the step of the format it
	// follows, which the engine's nudge.set changes show too.
	REQUIRE(f.elements("#list-nudge-settings").size() == 1);
	f.click(of("#list-nudge-settings"));
	f.click(of("#list-nudge-settings-menu menuitem[nudge-link=primaryTimeFormat]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("nudge.get").at("linkToPrimaryTimeFormat") == true; }));
	REQUIRE(f.app.waitUntil(
		[&] { return f.has("#list-nudge-settings-menu menuitem[nudge-link=primaryTimeFormat]", "checked"); }));
	CHECK(!f.has("#list-nudge-settings-menu menuitem[nudge-link=grid]", "checked"));
	f.click(of("#list-nudge-settings"));
	f.click(of("#list-nudge-settings-menu menuitem[nudge-format=samples]"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json nudge = f.app.call("nudge.get");
			return nudge.at("format") == "samples" && nudge.at("linkToGrid") == false &&
				nudge.at("linkToPrimaryTimeFormat") == false;
		}));
	f.click(of("#list-nudge-settings"));
	f.click(of("#list-nudge-settings-menu menuitem[nudge-grid=100samples]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("nudge.get").at("grids").at("samples") == "100samples"; }));
	REQUIRE(
		f.app.waitUntil([&] { return f.has("#list-nudge-settings-menu menuitem[nudge-grid=100samples]", "checked"); }));
	// A view that comes later, with the project as it was read before these changes, doesn't take them back.
	f.app.call("editor.set", {{"editor", "window"}, {"keepContents", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has("#editor-keep-contents", "checked"); }));
	CHECK(f.has("#list-nudge-settings-menu menuitem[nudge-grid=100samples]", "checked"));
	CHECK(!f.has("#list-nudge-settings-menu menuitem[nudge-link=grid]", "checked"));
	// A change from the engine shows in the menu again.
	f.app.call("nudge.set", {{"linkToGrid", true}});
	REQUIRE(f.app.waitUntil([&] { return f.has("#list-nudge-settings-menu menuitem[nudge-link=grid]", "checked"); }));

	// The points beside the Nudge Settings show the six buttons (p. 1246), which nudge the selected events.
	f.click(of("#list-nudge-show"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#list-nudge-commands button[list-nudge]").size() == 6; }));
	REQUIRE(f.app.waitUntil([&] { return f.has("#list-nudge-show", "checked"); }));
	// Linked to the grid again, with the snap grid on beats, a nudge moves by a beat. The waits read the list editor's
	// own rows, which the next nudge starts from: the project window's event display reads the project on its own and
	// can show a change before the editor window does.
	const std::string low = row("note", f.low);
	const std::string controller = row("controller", f.events[0]);
	f.app.call("snap.set", {{"grid", "beat"}});
	f.app.call("nudge.set", {{"linkToGrid", true}});
	f.settle(f.low); // the note at the start, a quarter long
	// Nudges in a row each go a step on, also before the rows show the one before.
	f.click(of("#list-nudge-commands button[list-nudge=right]"));
	f.click(of("#list-nudge-commands button[list-nudge=right]"));
	REQUIRE(f.app.waitUntil([&] { return f.cell(low, "start") == "0001.03.01.000"; }));
	f.click(of("#list-nudge-commands button[list-nudge=left]"));
	REQUIRE(f.app.waitUntil([&] { return f.cell(low, "start") == "0001.02.01.000"; }));
	f.click(of("#list-nudge-commands button[list-nudge=startLeft]"));
	REQUIRE(f.app.waitUntil(
		[&] { return f.cell(low, "start") == "0001.01.01.000" && f.cell(low, "length") == "0000.02.00.000"; }));
	f.click(of("#list-nudge-commands button[list-nudge=endRight]"));
	REQUIRE(f.app.waitUntil([&] { return f.cell(low, "length") == "0000.03.00.000"; }));
	// Nudge Start at the part's start keeps the start at 0 and the end where it is (p. 1246): only the start moves.
	f.click(of("#list-nudge-commands button[list-nudge=startLeft]"));
	REQUIRE(f.app.waitUntil(
		[&] { return f.cell(low, "start") == "0001.01.01.000" && f.cell(low, "length") == "0000.03.00.000"; }));
	CHECK(f.event("notes", f.low).at("length") == 3 * g_quarter);
	// A controller event moves too, and Nudge Start and Nudge End leave it alone, as it has no length.
	f.click(of(controller + " .list-type"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json selection = f.view().at("controllerSelection");
			return selection.size() == 1 && selection.at(0).value("controller", uint64_t{0}) == f.events[0];
		}));
	f.click(of("#list-nudge-commands button[list-nudge=right]"));
	REQUIRE(f.app.waitUntil([&] { return f.cell(controller, "start") == "0001.02.01.000"; }));
	f.click(of("#list-nudge-commands button[list-nudge=endRight]"));
	CHECK(f.event("controllers", f.events[0]).at("position") == g_quarter);
}

TEST_CASE("the list editor shows the nudge settings changed while the window showed another editor", "[ui]")
{
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"content", "key"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-editor").size() == 1; }));
	// nudge.set makes no project update, and the list editor comes after it with the project the window read before:
	// the window reads it again for the list editor to show the new settings.
	f.app.call("nudge.set", {{"linkToGrid", false}, {"format", "samples"}, {"grid", "100samples"}});
	f.app.call("editor.set", {{"editor", "window"}, {"content", "list"}});
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 8 && f.app.appUi().binding().waiting() == 0; }));
	CHECK(f.has("#list-nudge-settings-menu menuitem[nudge-grid=100samples]", "checked"));
	CHECK(!f.has("#list-nudge-settings-menu menuitem[nudge-link=grid]", "checked"));
}

TEST_CASE("the list editor's toolbar's Snap On/Off and Snap Type set the project's snap settings", "[ui]")
{
	Fixture f;
	REQUIRE(f.app.call("snap.get").at("on") == false);
	CHECK(!f.has("#list-snap", "checked"));
	// Snap On/Off (p. 1247) changes the project's snap setting, which the project window's toolbar shows too.
	f.click(of("#list-snap"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("snap.get").at("on") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has("#list-snap", "checked"); }));
	// The Snap Type menu chooses the type, and its button shows the choice.
	f.click(of("#list-snap-type"));
	f.click(of("#list-snap-type-menu menuitem[snap-type=events]"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("snap.get").at("type") == "events"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#list-snap-type").at(0).value("text", "") == "Events"; }));
	CHECK(f.has("#list-snap-type-menu menuitem[snap-type=events]", "checked"));
	// A change from the engine shows in the menu and the button again.
	f.app.call("snap.set", {{"type", "gridCursor"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#list-snap-type").at(0).value("text", "") == "Grid + Cursor"; }));
	CHECK(f.has("#list-snap-type-menu menuitem[snap-type=gridCursor]", "checked"));
	// Off again.
	f.click(of("#list-snap"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("snap.get").at("on") == false; }));
	REQUIRE(f.app.waitUntil([&] { return !f.has("#list-snap", "checked"); }));
}

TEST_CASE("the list editor's toolbar quantizes the selected notes and chooses the quantize presets", "[ui]")
{
	Fixture f;
	// A note off the 1/16 grid.
	const Json added = f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				Json::array({{{"position", (g_quarter / 2) + 30}, {"length", g_quarter / 4}, {"pitch", 70},
					{"velocity", 0.5}}})}});
	const uint64_t off = added.at("notes").at(0).at("id").get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.types().size() == 9; }));
	f.settle(off);
	// Apply Quantize (p. 1247) moves the selected note's start to the nearest grid position.
	f.click(of("#list-quantize-apply"));
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", off).at("position") == g_quarter / 2; }));

	// The Quantize Presets menu lists the presets, and choosing one sets the project's quantize settings.
	f.click(of("#list-quantize-presets"));
	REQUIRE(
		f.app.waitUntil([&] { return !f.elements("#list-quantize-presets-menu menuitem[toolbar-preset]").empty(); }));
	f.click(of("#list-quantize-presets-menu menuitem[toolbar-preset='1/8']"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("quantize.get").at("preset") == "1/8"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#list-quantize-presets").at(0).value("text", "") == "1/8"; }));
	// Soft Quantize On/Off (p. 1247) changes the project's setting.
	f.click(of("#list-quantize-soft"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("quantize.get").at("settings").at("soft") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has("#list-quantize-soft", "checked"); }));
}

TEST_CASE("the list editor's event display snaps to the project's snap settings while snap is on", "[ui]")
{
	Fixture f;
	f.app.setDpRatio(0.8F); // a wide event display in CI's 1024 pixels
	f.app.shell().step(std::chrono::milliseconds(0));
	// A two-bar part, so that the event display shows two bars and a drag of half its width is a bar.
	f.app.call("midiPart.set", {{"part", f.part}, {"length", 2 * g_bar}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json ruler = f.elements(".list-editor-header ruler.list-ruler").at(0).at("attributes");
			return std::stod(ruler.value("end", "nan")) == 8.0; // two bars, in quarter notes
		}));
	// Snap on, the grid on bars (p. 1247): a move drag in the event display lands on a bar.
	f.app.call("snap.set", {{"on", true}, {"format", "barsBeats"}, {"grid", "bar"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.call("snap.get").at("on") == true; }));
	f.settle(f.low); // the note at the start, a quarter long
	const std::string low = row("note", f.low);
	const double laneWidth = f.box(low + " .list-event-lane").at("width").get<double>();
	const int y = f.middle(low + " .list-event");
	const int x = static_cast<int>(std::lround(f.box(low + " .list-event").at("x").get<double>() + 10));
	const int half = static_cast<int>(std::lround(laneWidth / 2));
	f.app.ui().drag(f.window, Fixture::point(x, y), Fixture::point(x + half, y));
	f.app.shell().step(std::chrono::milliseconds(0));
	// The drag went a bar right, from the start to the second bar's start, which is on the grid.
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.low).at("position") == g_bar; }));

	// A resize drag's end lands on a bar too: the high note made a bar long first, so that its event is wide enough
	// to grab at its end, then dragged a bar right; its end at five quarters snaps forward to the second bar's
	// start, and its length becomes seven quarters.
	const std::string high = row("note", f.high);
	f.app.call("note.set", {{"part", f.part}, {"notes", Json::array({{{"id", f.high}, {"length", g_bar}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.high).at("length") == g_bar; }));
	// The event display shows the longer note, a bar of the two the lane shows: half the lane's width.
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(f.box(high + " .list-event").at("width").get<double>() - (laneWidth / 2)) < 2; }));
	f.settle(f.high); // the note at a quarter, now a bar long
	const int quarter = static_cast<int>(std::lround(laneWidth / 8));
	const Json end = f.box(high + " .list-event");
	const int ex = static_cast<int>(std::lround(end.at("x").get<double>() + end.at("width").get<double>() - 2));
	f.app.ui().drag(f.window, Fixture::point(ex, f.middle(high + " .list-event")),
		Fixture::point(ex + half, f.middle(high + " .list-event")));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.high).at("length") == 7 * g_quarter; }));
	CHECK(f.event("notes", f.high).at("position") == g_quarter);

	// With Snap Type Events, a drag near another event's start lands on it (p. 1247): the low note, now at the
	// second bar's start, dragged back three quarters lands on the high note's start.
	f.app.call("snap.set", {{"type", "events"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.call("snap.get").at("type") == "events"; }));
	f.settle(f.low);
	// The event display shows the low note at the second bar's start: half the lane's width from its left edge. The
	// rows are in playback order, so the note's row may have moved since the drag above: the drag's y comes from
	// the row as it shows now.
	const double laneX = f.box(low + " .list-event-lane").at("x").get<double>();
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(f.box(low + " .list-event").at("x").get<double>() - (laneX + (laneWidth / 2))) < 2; }));
	const int lowY = f.middle(low + " .list-event");
	const int lowX = static_cast<int>(std::lround(f.box(low + " .list-event").at("x").get<double>() + 10));
	f.app.ui().drag(f.window, Fixture::point(lowX, lowY), Fixture::point(lowX - (3 * quarter), lowY));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.event("notes", f.low).at("position") == g_quarter; }));
}

TEST_CASE("Independent Track Loop from the list editor's toolbar and ruler, and Repeat Loop", "[ui]")
{
	// #719, reference manual pp. 1123, 1142, 1246, 1250.
	Fixture f;
	const auto status = [&](const std::string& field)
	{ return f.elements(".list-editor-status .status-field[status=" + field + "]").at(0).value("text", ""); };
	const auto value = [&](const std::string& field)
	{ return f.elements("[loop-field=" + field + "]").at(0).at("attributes").value("value", ""); };
	const auto loop = [&]
	{
		const Json view = f.view();
		return std::make_pair(view.at("trackLoopStart").get<int64_t>(), view.at("trackLoopEnd").get<int64_t>());
	};
	using Range = std::pair<int64_t, int64_t>;
	const auto disabled = [&]
	{
		return f.elements("#midi-menu menuitem[command=\"editor.repeatLoop\"]")
			.at(0)
			.at("attributes")
			.contains("disabled");
	};
	f.app.call("editor.set", {{"editor", "window"}, {"showStatusLine", true}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".list-editor-status").at(0).at("visible").get<bool>(); }));
	CHECK(status("loopStart").empty());
	CHECK(f.elements(".ruler-track-loop.shown").empty());

	// The button turns the loop on, on the active part's range at first; the status line and the ruler show it.
	f.click(of("[setting=trackLoop]"));
	REQUIRE(f.app.waitUntil([&] { return f.has("[setting=trackLoop]", "checked"); }));
	CHECK(loop() == Range{0, g_bar});
	CHECK(value("trackLoopStart") == f.cell(row("note", f.low), "start"));
	CHECK(status("loopStart") == value("trackLoopStart"));
	CHECK(status("loopEnd") == value("trackLoopEnd"));
	CHECK(f.elements(".ruler-track-loop.shown").size() == 1);

	// Ctrl and a click in the ruler set the start, Alt and a click the end.
	const Json view = f.box(".list-editor-header .list-ruler");
	const double quarters = f.elements(".list-editor-header .list-ruler").at(0).at("attributes").at("end").is_string()
		? std::stod(f.elements(".list-editor-header .list-ruler").at(0).at("attributes").at("end").get<std::string>())
		: 4.0;
	f.click(f.at(".list-editor-header .list-ruler", 1.0 / quarters), 1, {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return loop() == Range{g_quarter, g_bar}; }));
	f.click(f.at(".list-editor-header .list-ruler", 2.0 / quarters), 1, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return loop() == Range{g_quarter, 2 * g_quarter}; }));
	REQUIRE(f.app.waitUntil([&] { return status("loopStart") == f.cell(row("note", f.high), "start"); }));
	// The status line had the start before the end came: only the bar's width shows that the editor has both.
	const double quarterWidth = view.at("width").get<double>() / quarters;
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(f.box(".ruler-track-loop").at("width").get<double>() - quarterWidth) < 2.0; }));

	// The fields take times, in the ruler's format.
	f.app.call("editor.set", {{"editor", "window"}, {"timeFormat", "samples"}});
	REQUIRE(f.app.waitUntil([&] { return value("trackLoopEnd") == "48000"; }));
	f.type("[loop-field=trackLoopEnd]", "36000");
	REQUIRE(f.app.waitUntil([&] { return loop() == Range{g_quarter, 3 * g_quarter / 2}; }));

	// MIDI > Repeat Loop fills the part up: the second quarter's note, cut at the loop's end, comes six times.
	REQUIRE(f.app.waitUntil([&] { return !disabled() && status("loopEnd") == "36000"; })); // the editor has it too
	f.app.keys().run("editor.repeatLoop", Json::object(), *f.app.shell().find(f.app.appUi().editorWindowId()), nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.notes() == 7; }));
	CHECK(f.event("notes", f.high).at("length") == g_quarter / 2);
	f.app.call("history.undo");
	CHECK(f.notes() == 2);

	// The key editor has the button and the fields too, in a section the user adds (p. 1142), and turning the loop off
	// empties the status line.
	f.app.call("editor.set", {{"editor", "window"}, {"content", "key"}});
	const std::string button = ".key-editor-toolbar [setting=trackLoop]";
	f.app.appUi().docking().setSectionHidden("editorWindow", "keyEditorToolbar", "trackLoop", false);
	REQUIRE(f.app.waitUntil([&] { return f.has(button, "checked"); }));
	CHECK(f.elements(".key-editor-toolbar [loop-field=trackLoopStart]").size() == 1);
	f.click(of(button));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("trackLoop") == false; }));
	REQUIRE(f.app.waitUntil([&] { return disabled(); }));
	f.app.call("editor.set", {{"editor", "window"}, {"content", "list"}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements(".list-editor-status").empty() && status("loopStart").empty(); }));
}

TEST_CASE("H, G and Shift+F zoom the list editor, and its zoom history takes every zoom back and forward", "[ui]")
{
	// #719, reference manual pp. 101-104, 1133: the MIDI editors zoom with the Zoom submenu of the Edit menu and the
	// keys that the Zoom category has, and go back and forward through the zooms they made.
	Fixture f;
	const std::string filler = ".list-filler .list-event-lane";
	// What the ruler shows, in quarter notes: the event display's stretch.
	const auto shown = [&]
	{
		const Json ruler = f.elements(".list-editor-header ruler.list-ruler").at(0).at("attributes");
		return std::pair{std::stod(ruler.value("start", "nan")), std::stod(ruler.value("end", "nan"))};
	};
	const auto shows = [&](double start, double end)
	{
		const auto [from, to] = shown();
		return std::abs(from - start) < 0.02 && std::abs(to - end) < 0.02;
	};
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->QuerySelector("[focuszone=listEditor]");
	REQUIRE(zone != nullptr);
	const auto key = [&](const char* name) { f.app.ui().key(f.window, name); };
	const auto can = [&](const char* command) { return f.app.keys().canRun(command, *window, zone); };
	const auto run = [&](const char* command)
	{
		REQUIRE(can(command));
		f.app.keys().run(command, Json::object(), *window, zone);
		f.app.shell().step(std::chrono::milliseconds(0));
	};

	CHECK(shows(0.0, 4.0));
	// Nothing to undo or redo yet.
	CHECK(!can("zoom.undo"));
	CHECK(!can("zoom.redo"));
	// A click in the list gives its editor the keyboard focus, whose zone the keys act on.
	f.settle(f.low);
	// The project cursor is at the project's start: H keeps it there and halves the stretch, G goes back.
	key("H");
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	key("H");
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 1.0); }));
	key("G");
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	// Shift+F shows the whole range of the parts.
	key("Shift+F");
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 4.0); }));

	// Every zoom is a step of the history, which Undo Zoom and Redo Zoom go through.
	REQUIRE(can("zoom.undo"));
	run("zoom.undo");
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	REQUIRE(can("zoom.redo"));
	run("zoom.redo");
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 4.0); }));
	// A new zoom drops what could be redone.
	key("H");
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	CHECK(!can("zoom.redo"));
	// Scrolling is no step: the undo goes back to the stretch before the last zoom.
	f.app.ui().wheel(f.window, f.at(filler, 0.5), 0.0F, 2.0F, {"shift"});
	REQUIRE(f.app.waitUntil([&] { return shows(0.4, 2.4); }));
	run("zoom.undo");
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 4.0); }));

	// The editor window's Edit > Zoom menu reaches them too (p. 1133).
	key("H");
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 2.0); }));
	f.app.appUi().docking().setVisible("editorWindow", "menuBar", true);
	const auto visible = [&](const std::string& selector)
	{
		const Json found = f.elements(selector);
		return !found.empty() && found.at(0).value("visible", false);
	};
	REQUIRE(f.app.waitUntil([&] { return visible("#menu-bar button[menu=edit-menu]"); }));
	f.click(of("#menu-bar button[menu=edit-menu]"));
	REQUIRE(f.app.waitUntil([&] { return visible("#edit-zoom-submenu"); }));
	f.app.ui().move(f.window, of("#edit-zoom-submenu"));
	REQUIRE(f.app.waitUntil([&] { return visible("#edit-menu menuitem[command=\"zoom.undo\"]"); }));
	f.click(of("#edit-menu menuitem[command=\"zoom.undo\"]"));
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 4.0); }));
}

TEST_CASE(
	"the zoom tool's rectangle in the list editor zooms its stretch, and a double click goes back and forward", "[ui]")
{
	// #719, reference manual pp. 101, 104.
	Fixture f;
	const std::string filler = ".list-filler .list-event-lane";
	const auto shown = [&]
	{
		const Json ruler = f.elements(".list-editor-header ruler.list-ruler").at(0).at("attributes");
		return std::pair{std::stod(ruler.value("start", "nan")), std::stod(ruler.value("end", "nan"))};
	};
	const auto shows = [&](double start, double end)
	{
		const auto [from, to] = shown();
		return std::abs(from - start) < 0.02 && std::abs(to - end) < 0.02;
	};
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->QuerySelector("[focuszone=listEditor]");
	REQUIRE(zone != nullptr);
	const auto can = [&](const char* command) { return f.app.keys().canRun(command, *window, zone); };

	// The rectangle from a quarter to three quarters of the event display shows that stretch of the part, in one step
	// of the zoom history.
	f.tool("zoom");
	f.app.ui().drag(f.window, f.at(filler, 0.25), f.at(filler, 0.75));
	REQUIRE(f.app.waitUntil([&] { return shows(1.0, 3.0); }));
	REQUIRE(can("zoom.undo"));
	f.app.keys().run("zoom.undo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 4.0); }));
	f.app.keys().run("zoom.redo", Json::object(), *window, zone);
	REQUIRE(f.app.waitUntil([&] { return shows(1.0, 3.0); }));

	// A click zooms in by 2 around it, with Alt (Opt) out again.
	f.click(f.at(filler, 0.5));
	REQUIRE(f.app.waitUntil([&] { return shows(1.5, 2.5); }));
	f.click(f.at(filler, 0.5), 1, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return shows(1.0, 3.0); }));

	// A double click undoes the last zoom before it, and its own clicks leave no step of their own: the two clicks
	// before it zoomed in twice, and it is the rectangle's stretch that is left to redo.
	f.click(f.at(filler, 0.5), 2);
	REQUIRE(f.app.waitUntil([&] { return shows(0.0, 4.0); }));
	CHECK(!can("zoom.undo"));
	REQUIRE(can("zoom.redo"));
	// Alt and a double click redoes it (p. 104).
	f.click(f.at(filler, 0.5), 2, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return shows(1.0, 3.0); }));
}

TEST_CASE("the list editor's toolbar, columns and menus have no untranslated text in pseudo mode", "[ui]")
{
	Fixture f(true);
	// Hidden elements still have their text and tooltips audited: the filters bar and the status line are hidden until
	// the window layout shows them, and a menu's items show one at a time.
	const auto reveal = [](Json& node, auto&& self) -> void
	{
		if (!node.is_object())
			return;
		if (node.contains("visible"))
			node["visible"] = true;
		if (const auto children = node.find("children"); children != node.end())
			for (Json& child : *children)
				self(child, self);
	};
	const auto audit = [&f, &reveal](const std::string& selector)
	{
		const Json found = f.app.ui().dom(f.window, selector, 16).at("elements");
		REQUIRE(found.size() == 1);
		Json shown = found.at(0);
		reveal(shown, reveal);
		INFO(selector << ": " << shown.dump());
		CHECK(test::translatedTree(shown));
	};
	audit(".list-editor-toolbar");
	audit(".list-editor-filters");
	audit(".list-editor-status");
	audit(".list-editor-header");
	for (const char* menu : {"#list-insert-type-menu", "#list-length-menu", "#list-focus-menu",
			 "#list-event-colors-menu", "#list-layout-menu", "#list-ruler-format-menu", "#list-nudge-settings-menu",
			 "#list-snap-type-menu", "#list-solo-menu"})
	{
		INFO(menu);
		audit(menu);
	}
	// The toolbar buttons show what their menus chose, from the table.
	const auto text = [&f](const std::string& selector)
	{ return f.elements(selector).empty() ? std::string() : f.elements(selector).at(0).value("text", std::string()); };
	CHECK(text("#list-insert-type") == ui::pseudoLocalize("Note"));
	CHECK(text("#list-length-quantize") == ui::pseudoLocalize("Quantize Link"));
	CHECK(text("#list-snap-type") == ui::pseudoLocalize("Grid"));
	CHECK(text("#list-event-colors") == ui::pseudoLocalize("Velocity"));
	CHECK(text("#list-nudge-settings") == ui::pseudoLocalize("Nudge Settings"));
}

TEST_CASE("a filter's tooltip names its event type as plain text, so that its ampersand stays one", "[ui]")
{
	// A type's name from the table in the filters bar's tooltip: the pseudo audit can't show an ampersand, which a
	// translation has, so the catalog takes a name that has one.
	const test::TempDir folder;
	const std::filesystem::path resources = folder.path() / "resources";
	std::filesystem::copy(GNUBASE_RESOURCES_DIR, resources, std::filesystem::copy_options::recursive);
	const std::filesystem::path catalog = resources / "strings" / "en.json";
	std::string table = test::readText(catalog);
	const std::string note = R"("listEditor.type.note": "Note")";
	REQUIRE(table.find(note) != std::string::npos);
	table.replace(table.find(note), note.size(), R"("listEditor.type.note": "Note & Rest")");
	std::ofstream(catalog, std::ios::binary) << table;

	test::UiApp app({1400, 800}, resources);
	auto& display = app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}, {"name", "Keys"}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return display.project().at("midiParts").size() == 1; }));
	display.select({part});
	app.shell().step(std::chrono::milliseconds(0));
	app.keys().run("editor.openList", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId window = app.appUi().editorWindowId();
	const auto filter = [&app, window]
	{
		const Json found = app.ui().dom(window, ".list-filter[event-type=note]", 0).at("elements");
		return found.empty() ? Json() : found.at(0);
	};
	REQUIRE(app.waitUntil([&] { return filter().is_object(); }));
	CHECK(filter().at("attributes").value("title", "") == "Hide Note & Rest");
	CHECK(filter().value("text", "") == "Note & Rest");
}
