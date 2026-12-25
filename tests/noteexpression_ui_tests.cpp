// SPDX-License-Identifier: GPL-3.0-or-later
// The key editor's expression editor (#1512, docs/features/note-expression.md) while the engine's answers come late:
// edits made before the project read of the last one arrived (#1795). tests/keyeditor_ui_tests.cpp checks its
// gestures, tests/noteexpression_tests.cpp the engine's note.replaceExpression. Also MIDI > Note Expression (#1515) and
// the expressions the inspector hides, their Parameter Colors, Load and Save Input Assignment and MIDI Controller
// Setup (#2120).
#include "engine/time/tempomap.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/enginebinding.h"
#include "ui/keyeditor.h"
#include "ui/midieditor.h"
#include "ui/shell.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;
	constexpr int64_t g_bar = 4 * g_quarter;

	// Two MIDI tracks, each with a one-bar part at the project start and a note over its first half beat, pitch 60
	// and 62, both open in the editor window at CI's window size, both notes selected and the expression editor open
	// on them. The first note has a tuning point.
	struct Fixture
	{
		Fixture() : app({1024, 600})
		{
			for (size_t i = 0; i < parts.size(); ++i)
			{
				const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
				parts.at(i) =
					app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}, {"name", "Keys"}})
						.at("part")
						.at("id")
						.get<uint64_t>();
				Json note = {{"position", 0}, {"length", 2 * g_quarter}, {"pitch", 60 + (2 * static_cast<int>(i))},
					{"velocity", 0.5}};
				if (i == 0)
					note["expressions"] = Json::array({tuning});
				notes.at(i) = app.call("note.add", {{"part", parts.at(i)}, {"notes", Json::array({note})}})
								  .at("notes")
								  .at(0)
								  .at("id")
								  .get<uint64_t>();
			}
			for (const char* editor : {"window", "lower"}) // the note display then spans just the parts
				app.call("editor.set", {{"editor", editor}, {"showPartBorders", false}});
			app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({parts[0], parts[1]})}});
			REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
			window = app.appUi().editorWindowId();
			REQUIRE(app.waitUntil([&] { return elements(".key-note").size() == 2; }));
			REQUIRE(app.waitUntil([&] { return keys().scrollToPitch(61); }));
			app.call("editor.set",
				{{"editor", "window"}, {"expressionDoubleClick", true},
					{"selection",
						Json::array(
							{{{"part", parts[0]}, {"note", notes[0]}}, {{"part", parts[1]}, {"note", notes[1]}}})}});
			REQUIRE(app.waitUntil([&] { return has(".key-input[setting=expressionDoubleClick]", "checked"); }));
			REQUIRE(app.waitUntil([&] { return elements(".key-note.selected").size() == 2; }));
			app.shell().step(std::chrono::milliseconds(0));
			const std::string first = ".key-note[note=\"" + std::to_string(notes[0]) + "\"]";
			app.ui().click(window, {first, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
			REQUIRE(app.waitUntil([&] { return !has(".key-expression-editor", "off"); }));
			REQUIRE(app.waitUntil([&] { return lines() == 1; }));
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json elements(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); }

		bool has(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			if (found.empty())
				return false;
			const Json names = found.at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), name) != names.end();
		}

		ui::KeyEditor& keys() { return *app.appUi().editorWindow()->keyEditor(); }

		// The lines the expression editor shows, one per point.
		size_t lines() { return elements(".key-expression-area .key-expression-step").size(); }

		// The note's points as the engine has them, sorted by position.
		Json points(size_t note)
		{
			const Json project = app.call("project.get"); // kept: a range-for keeps no temporary it reaches into
			for (const Json& each : project.at("midiParts"))
				if (each.at("id") == parts.at(note))
					for (const Json& found : each.at("notes"))
						if (found.at("id") == notes.at(note))
							return found.value("expressions", Json::array());
			return nullptr;
		}

		// A click in the expression editor's area, x and y in parts of its width and height, straight into the
		// window's context: the UI hands on no answer of the engine, so a click after it starts from the project as
		// the editor has it now.
		void click(double x, double y)
		{
			const ui::Window* shown = window ? app.shell().find(*window) : nullptr;
			REQUIRE(shown != nullptr);
			const Json area = elements(".key-expression-area").at(0).at("box");
			Rml::Context& context = shown->context();
			context.ProcessMouseMove(
				static_cast<int>(std::lround(area.at("x").get<double>() + (x * area.at("width").get<double>()))),
				static_cast<int>(std::lround(area.at("y").get<double>() + (y * area.at("height").get<double>()))), 0);
			context.ProcessMouseButtonDown(0, 0);
			context.ProcessMouseButtonUp(0, 0);
		}

		const Json tuning = {{"type", "tuning"}, {"position", g_quarter / 2}, {"value", 12.0}};
		test::UiApp app;
		std::optional<ui::WindowId> window;
		std::array<uint64_t, 2> parts{};
		std::array<uint64_t, 2> notes{};
	};
}

TEST_CASE("MIDI expressions can be selected, drawn and erased in the expression editor", "[ui]")
{
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"showExpression", true}});
	const std::vector<std::pair<std::string, std::string>> types = {{"pitchBend", "Pitchbend"},
		{"aftertouch", "Aftertouch"}, {"polyPressure", "Poly Pressure"}, {"cc0", "CC 0"}, {"cc74", "CC 74"},
		{"cc127", "CC 127"}};
	for (const auto& each : types)
	{
		const std::string& type = each.first;
		const std::string& label = each.second;
		INFO(type);
		const std::string selector = "menuitem[expression-type=" + type + "]";
		REQUIRE(f.elements(selector).size() == 1);
		f.app.ui().click(f.window, {".key-expression-type", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		f.app.ui().click(f.window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		REQUIRE(f.app.waitUntil([&] { return f.elements(".key-expression-type").at(0).at("text") == label; }));
		CHECK(f.app.call("editor.get", {{"editor", "window"}}).at("expressionType") == type);
		REQUIRE(f.app.waitUntil([&] { return f.lines() == 0; }));
		f.keys().setTool(ui::KeyTool::Draw);
		f.click(0.5, 0.25);
		REQUIRE(f.app.waitUntil([&] { return f.lines() == 2; }));
		for (size_t note = 0; note < 2; ++note)
		{
			const Json points = f.points(note);
			const auto found =
				std::find_if(points.begin(), points.end(), [&](const Json& point) { return point.at("type") == type; });
			REQUIRE(found != points.end());
			CHECK(std::abs(found->at("value").get<double>() - 0.75) < 0.05);
		}
		REQUIRE(f.app.waitUntil([&] { return f.elements(".key-editor-notes .key-expression-step").size() == 3; }));
		f.keys().setTool(ui::KeyTool::Erase);
		f.click(0.5, 0.5);
		REQUIRE(f.app.waitUntil([&] { return f.lines() == 0; }));
		REQUIRE(f.app.waitUntil([&] { return f.elements(".key-editor-notes .key-expression-step").size() == 1; }));
	}
}

TEST_CASE("expression edits made before the project read of the last one arrived all stay", "[ui]")
{
	// #1795: the editor reads the whole project after every change, so an edit made before the read of the one before
	// it arrived starts from the project as it was before that one. Each edit must keep what the one before did.
	Fixture f;
	const size_t steps = f.app.call("history.get").at("steps").size();
	// The erase tool deletes the first note's point; the draw tool draws two more on both notes, then the erase tool
	// deletes the last one drawn, which this copy of the project doesn't have yet. All before any answer is handed on.
	f.keys().setTool(ui::KeyTool::Erase);
	f.click(0.25, 0.5);
	f.keys().setTool(ui::KeyTool::Draw);
	f.click(0.6, 0.25);
	f.click(0.85, 0.75);
	f.keys().setTool(ui::KeyTool::Erase);
	f.click(0.85, 0.5);

	// The engine has done what the UI sent before this call. Only the first point drawn stays, on both notes.
	f.app.call("engine.version");
	for (size_t note = 0; note < 2; ++note)
	{
		const Json points = f.points(note);
		INFO("note " << note << ": " << points.dump());
		REQUIRE(points.size() == 1);
		CHECK(points.at(0).at("type") == "tuning");
		CHECK(std::abs(points.at(0).at("position").get<double>() - (0.6 * 2 * g_quarter)) <= g_quarter / 16.0);
		CHECK(std::abs(points.at(0).at("value").get<double>() - 24.0) <= 2.0);
	}
	// The editor shows them once the answers arrive. Each edit is an undo step of its own, with the same name whether
	// it changed one part, as the first erase did, or both (#1831).
	REQUIRE(f.app.waitUntil([&] { return f.lines() == 2; }));
	const Json history = f.app.call("history.get").at("steps");
	REQUIRE(history.size() == steps + 4);
	for (size_t i = steps; i < history.size(); ++i)
		CHECK(history.at(i).at("action") == "Change note expression");

	// Now that the editor has the project with its last edit, an erase where neither note has a point sends nothing:
	// the project doesn't count as modified, also with notes of two parts, which would go as one history.transaction.
	const Json revision = f.app.call("project.revision");
	f.click(0.1, 0.5);
	f.app.call("engine.version");
	CHECK(f.app.call("project.revision") == revision);
	CHECK(f.app.call("history.get").at("steps").size() == steps + 4);

	// Undoing the four edits brings the first note's point back and leaves the other one without points.
	for (int i = 0; i < 4; ++i)
		f.app.call("history.undo");
	CHECK(f.points(0) == Json::array({f.tuning}));
	CHECK(f.points(1) == Json::array());
}

TEST_CASE(
	"an expression edit made after the last one was answered, but before the read after it is shown, keeps it", "[ui]")
{
	// #1795, review of #1821: the engine's answer to an edit and its history.changed come in one step, the project read
	// and the view that show it in the steps after. An edit in between starts from the project before the last one.
	Fixture f;
	const Json old = f.app.call("project.get");
	const Json view = f.app.call("editor.get", {{"editor", "window"}});
	// A point drawn on both notes, answered and shown.
	f.keys().setTool(ui::KeyTool::Draw);
	f.click(0.6, 0.25);
	f.app.call("engine.version");
	REQUIRE(f.points(1).size() == 1);
	REQUIRE(f.app.waitUntil([&] { return f.lines() == 3; }));
	// The editor shows the project as it was before the draw, read before the draw was answered, as it does until the
	// read after the answer arrives. An erase where the point is must delete it, also where this copy has no point.
	f.keys().show(old, view, 0);
	REQUIRE(f.lines() == 1);
	f.keys().setTool(ui::KeyTool::Erase);
	f.click(0.6, 0.5);
	f.app.call("engine.version");
	CHECK(f.points(0) == Json::array({f.tuning}));
	CHECK(f.points(1) == Json::array());
}

TEST_CASE("an expression edit that changed nothing leaves the editor as it was", "[ui]")
{
	// #1831: an edit that changes nothing brings no history.changed, so no read of the project after it. Answered
	// after the read shown, it must not count as missing from it: else every gesture would send each note it reached,
	// and one over notes of two parts that changes nothing would go as a history.transaction, which counts as a change.
	Fixture f;
	ui::EngineBinding& binding = f.app.appUi().binding();
	// A point drawn on both notes, answered and shown.
	f.keys().setTool(ui::KeyTool::Draw);
	f.click(0.6, 0.25);
	REQUIRE(f.app.waitUntil([&] { return f.lines() == 3; }));
	const Json project = f.app.call("project.get");
	const Json view = f.app.call("editor.get", {{"editor", "window"}});
	const uint64_t read = binding.handed(); // a read after the draw was answered
	// While the editor shows a read from before the draw, an erase where neither note has a point goes to both
	// notes, as the draw might have drawn there, and changes nothing. (As a history.transaction it counts as a change
	// of the project, #1258.)
	f.keys().show(project, view, 0);
	f.keys().setTool(ui::KeyTool::Erase);
	f.click(0.1, 0.5);
	REQUIRE(binding.waiting("history.transaction") == 1);
	REQUIRE(f.app.waitUntil([&] { return binding.waiting("history.transaction") == 0; }));
	const Json revision = f.app.call("project.revision");
	// The read after the draw shows now, as it would have before the erase was answered. With no edit missing from
	// it, another erase where there is nothing sends nothing.
	f.keys().show(project, view, read);
	f.click(0.2, 0.5);
	CHECK(binding.waiting("history.transaction") == 0);
	CHECK(binding.waiting("note.replaceExpression") == 0);
	f.app.call("engine.version");
	CHECK(f.app.call("project.revision") == revision);
}

TEST_CASE("an expression edit of one note that changed nothing leaves the editor as it was", "[ui]")
{
	// #1831: the same with only the first note selected, where an edit goes as a lone note.replaceExpression, whose
	// answer lists no notes when it changed nothing.
	Fixture f;
	ui::EngineBinding& binding = f.app.appUi().binding();
	f.app.call("editor.set",
		{{"editor", "window"}, {"selection", Json::array({{{"part", f.parts[0]}, {"note", f.notes[0]}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.selected").size() == 1; }));
	REQUIRE(!f.has(".key-expression-editor", "off"));
	// A point drawn on the first note, answered and shown.
	f.keys().setTool(ui::KeyTool::Draw);
	f.click(0.6, 0.25);
	REQUIRE(f.app.waitUntil([&] { return f.lines() == 2; }));
	CHECK(f.points(1) == Json::array());
	const Json project = f.app.call("project.get");
	const Json view = f.app.call("editor.get", {{"editor", "window"}});
	const uint64_t read = binding.handed(); // a read after the draw was answered
	// While the editor shows a read from before the draw, an erase where the note has no point goes out, as the draw
	// might have drawn there, and changes nothing.
	f.keys().show(project, view, 0);
	f.keys().setTool(ui::KeyTool::Erase);
	f.click(0.1, 0.5);
	REQUIRE(binding.waiting("note.replaceExpression") == 1);
	REQUIRE(f.app.waitUntil([&] { return binding.waiting("note.replaceExpression") == 0; }));
	const Json revision = f.app.call("project.revision");
	// With the read after the draw shown, another erase where there is nothing sends nothing.
	f.keys().show(project, view, read);
	f.click(0.2, 0.5);
	CHECK(binding.waiting("note.replaceExpression") == 0);
	CHECK(binding.waiting("history.transaction") == 0);
	f.app.call("engine.version");
	CHECK(f.app.call("project.revision") == revision);
}

TEST_CASE("MIDI > Note Expression > Convert to Note Expression converts the editor's parts in one undo step", "[ui]")
{
	// #1515, reference manual p. 1316: each part's controllers that its track's setup assigns go into its notes.
	const std::string type = GENERATE("brightness", "cc74", "pitchBend", "aftertouch", "polyPressure");
	INFO(type);
	Fixture f;
	f.app.appUi().showProject();
	for (const char* item :
		{"#midi-menu #midi-note-expression-submenu", "menuitem[command=midi.convertToNoteExpression]"})
		CHECK(f.app.ui().dom(std::nullopt, item, 0).at("elements").size() == 1);
	const Json project = f.app.call("project.get");
	for (const Json& part : project.at("midiParts"))
	{
		f.app.call("noteExpression.set",
			{{"track", part.at("track")},
				{"inputs", {{{"type", type}, {"input", "cc1"}, {"min", 0.0}, {"max", 1.0}}}}});
		f.app.call("controller.add",
			{{"part", part.at("id")},
				{"controllers", {{{"position", g_quarter}, {"number", 1}, {"value", 1.0}, {"channel", 0}}}}});
	}
	const size_t steps = f.app.call("history.get").at("steps").size();
	ui::Window* window = f.window ? f.app.shell().find(*f.window) : nullptr;
	REQUIRE(window != nullptr);
	Rml::Element* zone = window->context().GetDocument(0)->GetElementById("main-zone");
	REQUIRE(zone != nullptr);
	f.app.keys().run("midi.convertToNoteExpression", Json::object(), *window, zone);
	f.app.call("engine.version");
	const Json expression = {{"type", type}, {"position", g_quarter}, {"value", 1.0}};
	CHECK(f.points(0) == Json::array({f.tuning, expression}));
	CHECK(f.points(1) == Json::array({expression}));
	const Json after = f.app.call("project.get");
	for (const Json& part : after.at("midiParts"))
		CHECK(part.at("controllers").empty());
	const Json history = f.app.call("history.get").at("steps");
	REQUIRE(history.size() == steps + 1);
	CHECK(history.back().at("action") == "Convert to note expression");
}

TEST_CASE("the key editor shows the expressions the tracks' setups hide only where the notes use them", "[ui]")
{
	// #2120, reference manual pp. 1301, 1309: Parameter Selection lists the expressions the selected notes have points
	// of and the visible ones; over the notes, hidden expressions draw no lines.
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"showExpression", true}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-editor-notes .key-expression-step").size() == 1; }));
	CHECK(f.elements("menuitem[expression-type]").size() == 138);
	const Json all = {"volume", "pan", "tuning", "vibrato", "expression", "brightness", "pressure"};
	const Json project = f.app.call("project.get");
	for (const Json& part : project.at("midiParts"))
		f.app.call("noteExpression.set", {{"track", part.at("track")}, {"hidden", all}});
	// Of the common kinds, only tuning, which the first note uses; the MIDI kinds remain visible.
	REQUIRE(f.app.waitUntil([&] { return f.elements("menuitem[expression-type]").size() == 132; }));
	CHECK(f.elements("menuitem[expression-type]").at(0).at("attributes").at("expression-type") == "tuning");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-editor-notes .key-expression-step").empty(); }));
	// The expression the editor edits stays listed, and checked, though hidden and without points.
	f.app.call("editor.set", {{"editor", "window"}, {"expressionType", "pan"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("menuitem[expression-type]").size() == 133; }));
	REQUIRE(f.elements("menuitem[expression-type=pan]").size() == 1);
	CHECK(f.elements("menuitem[expression-type=pan]").at(0).at("attributes").contains("checked"));
	// The second track shows pan.
	f.app.call("noteExpression.set",
		{{"track", project.at("midiParts").at(1).at("track")}, {"hidden", Json::array({"volume", "tuning"})}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("menuitem[expression-type]").size() == 137; }));
	CHECK(f.elements("menuitem[expression-type=volume]").empty());
	CHECK(f.elements("menuitem[expression-type=tuning]").size() == 1);
}

TEST_CASE("the key editor draws an expression's lines in its Parameter Color", "[ui]")
{
	// #2120, reference manual p. 1301: over the notes and in the expression editor, which shows tuning.
	const std::string type = GENERATE("tuning", "cc0", "cc74", "cc127", "pitchBend", "aftertouch", "polyPressure");
	Fixture f;
	const Json expression = {{"type", type}, {"position", 0}, {"value", 0.25}};
	const Json note = {{"id", f.notes[0]}, {"expressions", Json::array({expression})}};
	f.app.call("note.set", {{"part", f.parts[0]}, {"notes", Json::array({note})}});
	f.app.call("editor.set", {{"editor", "window"}, {"showExpression", true}, {"expressionType", type}});
	const auto style = [&](const std::string& selector)
	{
		const Json found = f.elements(selector);
		return found.size() == 1 ? found.at(0).at("attributes").value("style", std::string()) : std::string("none");
	};
	const std::string over = ".key-editor-notes .key-expression-step";
	const std::string inEditor = ".key-expression-area .key-expression-step";
	REQUIRE(f.app.waitUntil([&] { return f.elements(over).size() == 1; }));
	CHECK(style(over).find("background-color") == std::string::npos);
	const Json project = f.app.call("project.get");
	f.app.call("noteExpression.set",
		{{"track", project.at("midiParts").at(0).at("track")}, {"colors", {{{"type", type}, {"color", "#20c040"}}}}});
	REQUIRE(f.app.waitUntil([&] { return style(over).find("background-color: #20c040") != std::string::npos; }));
	REQUIRE(f.app.waitUntil([&] { return style(inEditor).find("background-color: #20c040") != std::string::npos; }));
	f.app.call("noteExpression.set", {{"track", project.at("midiParts").at(0).at("track")}, {"hidden", {type}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(over).empty(); }));
}

TEST_CASE("the inspector lists MIDI expressions with visibility, color and input, filtered by Controller Setup", "[ui]")
{
	test::UiApp app({1200, 800});
	app.appUi().showProject();
	app.appUi().docking().open("inspector");
	const auto track =
		app.call("track.add", {{"type", "midi"}, {"name", "Expressions"}}).at("track").at("id").get<uint64_t>();
	app.appUi().trackList()->select({track});
	const std::string section = ".inspector [section=noteExpression] ";
	const auto elements = [&](const std::string& selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements"); };
	const auto click = [&](const std::string& selector)
	{ app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {}); };
	const auto has = [&](const std::string& selector, const std::string& name)
	{
		const Json found = elements(selector);
		const Json classes = found.empty() ? Json::array() : found.at(0).value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), name) != classes.end();
	};
	const auto setup = [&]
	{
		const Json project = app.call("project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.contains("noteExpression"))
				return channel.at("noteExpression");
		return Json();
	};
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json name = elements(".inspector textdisplay.inspector-name");
			return !name.empty() && name.at(0).at("attributes").value("value", "") == "Expressions";
		}));
	REQUIRE(app.waitUntil([&] { return elements(section + "[expression]").size() == 138; }));
	for (int i = 0; i < 128; ++i)
		CHECK(elements(section + "[expression=\"" + std::to_string(i + 10) + "\"] .expression-name").at(0).at("text") ==
			"CC " + std::to_string(i));
	for (const char* other : {"basics", "routing", "modifiers", "midiInserts", "midiSends"})
		click(".inspector [section=" + std::string(other) + "] .section-header");
	app.call("settings.set", {{"key", "ui.hiddenControllers"}, {"value", {0, 127}}});
	REQUIRE(app.waitUntil([&] { return has(section + "[expression=\"10\"]", "unavailable"); }));
	CHECK(has(section + "[expression=\"137\"]", "unavailable"));
	CHECK(!has(section + "[expression=\"7\"]", "unavailable"));
	CHECK(!has(section + "[expression=\"8\"]", "unavailable"));
	CHECK(!has(section + "[expression=\"9\"]", "unavailable"));
	// The actual dialog adds CC 0 back to the expression list.
	click(section + ".inspector-expression-functions");
	click("#inspector-expression-menu .expression-controller-setup");
	REQUIRE(app.waitUntil([&] { return elements("#hidden-controllers > listitem.cc").size() == 2; }));
	click("#hidden-controllers > [value=\"0\"]");
	click("#controllers-add");
	click("#controllers-ok");
	REQUIRE(app.waitUntil([&] { return !has(section + "[expression=\"10\"]", "unavailable"); }));
	CHECK(has(section + "[expression=\"137\"]", "unavailable"));
	app.call("settings.set", {{"key", "ui.hiddenControllers"}, {"value", Json::array()}});
	REQUIRE(app.waitUntil([&] { return !has(section + "[expression=\"137\"]", "unavailable"); }));
	const std::vector<std::pair<std::string, size_t>> types = {
		{"pitchBend", 7}, {"aftertouch", 8}, {"polyPressure", 9}, {"cc0", 10}, {"cc74", 84}, {"cc127", 137}};
	const Json first = app.call("project.get").at("colors").at(0);
	for (const auto& each : types)
	{
		const std::string& type = each.first;
		INFO(type);
		const std::string row = section + "[expression=\"" + std::to_string(each.second) + "\"]";
		click(row + " .expression-name");
		REQUIRE(app.waitUntil([&] { return has(row, "selected"); }));
		click(row + " [control=noteExpression-visible]");
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json hidden = setup().at("hidden");
				return std::find(hidden.begin(), hidden.end(), type) != hidden.end();
			}));
		REQUIRE(app.waitUntil([&] { return !has(row + " [control=noteExpression-visible]", "checked"); }));
		click(section + "select[control=noteExpression-color]");
		app.ui().key(std::nullopt, "Home");
		app.ui().key(std::nullopt, "Down");
		click(section + "select[control=noteExpression-color]");
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json colors = setup().at("colors");
				return std::find(colors.begin(), colors.end(), Json{{"type", type}, {"color", first.at("color")}}) !=
					colors.end();
			}));
		// Choose poly pressure as an input; the In column shows PP and the MIDI range remains 0-1.
		click(section + "select[control=noteExpression-input]");
		app.ui().key(std::nullopt, "Home");
		for (int step = 0; step < 3; ++step)
			app.ui().key(std::nullopt, "Down");
		click(section + "select[control=noteExpression-input]");
		REQUIRE(app.waitUntil([&] { return elements(row + " .expression-in").at(0).at("text") == "PP"; }));
		CHECK(elements(section + "[control=noteExpression-min]").at(0).at("attributes").at("min") == "0");
		CHECK(elements(section + "[control=noteExpression-max]").at(0).at("attributes").at("max") == "1");
	}
	const auto part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}}).at("part").at("id");
	app.call("note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5},
					{"expressions", {{{"type", "cc74"}, {"position", 0}, {"value", 0.5}}}}}}}});
	const std::string used = section + "[expression=\"84\"]";
	REQUIRE(app.waitUntil([&] { return elements(used + " .expression-name").at(0).at("text") == "*CC 74"; }));
	click(section + ".inspector-expression-functions");
	click("#inspector-expression-menu .expression-used");
	REQUIRE(app.waitUntil([&] { return has(section + "[expression=\"7\"]", "unavailable"); }));
	CHECK(!has(used, "unavailable"));
	// Controller Setup still hides a used expression; it keeps its points, visibility and color.
	const Json before = setup();
	app.call("settings.set", {{"key", "ui.hiddenControllers"}, {"value", {74}}});
	REQUIRE(app.waitUntil([&] { return has(used, "unavailable"); }));
	CHECK(setup() == before);
	app.call("settings.set", {{"key", "ui.hiddenControllers"}, {"value", Json::array()}});
	REQUIRE(app.waitUntil([&] { return !has(used, "unavailable"); }));
	click(section + ".inspector-expression-functions");
	click("#inspector-expression-menu .expression-used");
	// The global visibility actions include every MIDI kind, also those not in the current viewport.
	click(section + ".inspector-expression-functions");
	click("#inspector-expression-menu .expression-only-edited");
	REQUIRE(app.waitUntil([&] { return setup().at("hidden").size() == 137; }));
	const Json hidden = setup().at("hidden");
	CHECK(std::find(hidden.begin(), hidden.end(), "cc127") == hidden.end());
	click(section + ".inspector-expression-functions");
	click("#inspector-expression-menu .expression-all-visible");
	REQUIRE(app.waitUntil([&] { return setup().at("hidden").empty(); }));
}

TEST_CASE(
	"the inspector's Note Expression section sets the expressions' visibility and colors, shows only the used "
	"ones, loads and saves input assignments, and opens the MIDI Controller Setup, whose hidden controllers Input "
	"leaves out",
	"[ui]")
{
	// #2120, reference manual pp. 1301-1302, 1304: the visibility column, Parameter Color and Show Additional
	// Functions.
	test::UiApp app({1200, 600});
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	app.shell().step(std::chrono::milliseconds(0));
	const auto track =
		app.call("track.add", {{"type", "instrument"}, {"name", "Keys"}}).at("track").at("id").get<uint64_t>();
	const auto part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	app.call("note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5},
					{"expressions", {{{"type", "pan"}, {"position", 0}, {"value", 0.25}}}}}}}});
	app.appUi().trackList()->select({track});
	const std::string section = ".inspector [section=noteExpression] ";
	const auto elements = [&](const std::string& selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements"); };
	const auto click = [&](const std::string& selector)
	{ app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {}); };
	const auto has = [&](const std::string& selector, const std::string& name)
	{
		const Json found = elements(selector);
		const Json names = found.empty() ? Json::array() : found.at(0).value("classes", Json::array());
		return std::find(names.begin(), names.end(), name) != names.end();
	};
	const auto setup = [&]
	{
		const Json project = app.call("project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.contains("noteExpression"))
				return channel.at("noteExpression");
		return Json();
	};
	const auto hidden = [&] { return setup().at("hidden"); };
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json name = elements(".inspector textdisplay.inspector-name");
			return !name.empty() && name.at(0).value("attributes", Json::object()).value("value", "") == "Keys";
		}));
	CHECK_FALSE(has(".inspector [section=noteExpression]", "unavailable"));
	for (const char* other : {"basics", "routing", "modifiers", "midiInserts", "midiSends"})
		click(".inspector [section=" + std::string(other) + "] .section-header");
	app.shell().step(std::chrono::milliseconds(0));
	// Pan's points make it used: marked with an asterisk. Its visibility hides it.
	const std::string pan = section + "[expression=\"1\"] ";
	REQUIRE(app.waitUntil([&] { return elements(pan + ".expression-name").at(0).value("text", "") == "*Pan"; }));
	CHECK(elements(section + "[expression=\"0\"] .expression-name").at(0).value("text", "") == "Volume");
	CHECK(has(pan + "[control=noteExpression-visible]", "checked"));
	click(pan + "[control=noteExpression-visible]");
	REQUIRE(app.waitUntil([&] { return hidden() == Json::array({"pan"}); }));
	REQUIRE(app.waitUntil([&] { return !has(pan + "[control=noteExpression-visible]", "checked"); }));

	// Show only used Expressions leaves pan's row only; Make only edited Expression visible, pan having been clicked,
	// hides the others, and Make all Expressions visible none.
	click(section + ".inspector-expression-functions");
	click("#inspector-expression-menu .expression-used");
	REQUIRE(app.waitUntil([&] { return has(section + "[expression=\"0\"]", "unavailable"); }));
	CHECK_FALSE(has(section + "[expression=\"1\"]", "unavailable"));
	click(section + ".inspector-expression-functions");
	click("#inspector-expression-menu .expression-only-edited");
	REQUIRE(app.waitUntil([&] { return hidden().size() == 137; }));
	const Json others = hidden();
	CHECK(std::find(others.begin(), others.end(), "pan") == others.end());
	click(section + ".inspector-expression-functions");
	click("#inspector-expression-menu .expression-all-visible");
	REQUIRE(app.waitUntil([&] { return hidden() == Json::array(); }));
	click(section + ".inspector-expression-functions");
	click("#inspector-expression-menu .expression-used");
	REQUIRE(app.waitUntil([&] { return !has(section + "[expression=\"0\"]", "unavailable"); }));

	// Parameter Color gives pan, the selected expression, the first color of the project's color set, which the
	// swatch shows.
	const Json first = app.call("project.get").at("colors").at(0);
	click(section + "select[control=noteExpression-color]");
	app.ui().key(std::nullopt, "Down");
	click(section + "select[control=noteExpression-color]");
	REQUIRE(
		app.waitUntil([&] { return setup().at("colors") == Json{{{"type", "pan"}, {"color", first.at("color")}}}; }));
	const auto swatch = [&]
	{
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (Rml::Element* found = context.GetDocument(i)->QuerySelector(section + ".color-swatch"))
				return found->GetLocalProperty("background-color") != nullptr;
		return false;
	};
	REQUIRE(app.waitUntil(swatch));

	// Save Input Assignment saves pan's input as a file, which Load Input Assignment brings back.
	const gnubase::test::TempDir dir;
	const auto answer = [&](const std::filesystem::path& file)
	{
		REQUIRE(app.waitUntil([&] { return app.shell().fileDialogs().size() == 1; }));
		app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {file});
	};
	app.call("noteExpression.set", {{"track", track}, {"inputs", {{{"type", "pan"}, {"input", "cc10"}}}}});
	click(section + ".inspector-expression-functions");
	click("#inspector-expression-menu .expression-save-inputs");
	answer(dir.path() / "keyboard");
	const std::filesystem::path saved = dir.path() / "keyboard.neinput";
	REQUIRE(app.waitUntil([&] { return std::filesystem::exists(saved); }));
	app.call("noteExpression.set", {{"track", track}, {"inputs", {{{"type", "pan"}, {"input", "none"}}}}});
	REQUIRE(setup().at("inputs").empty());
	click(section + ".inspector-expression-functions");
	click("#inspector-expression-menu .expression-load-inputs");
	answer(saved);
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json inputs = setup().at("inputs");
			return inputs.size() == 1 && inputs.at(0).at("input") == "cc10";
		}));

	// Input doesn't offer the controllers the MIDI Controller Setup hides (p. 1302), but the input set, pan's CC 10;
	// Show Additional Functions' MIDI Controller Setup opens its dialog.
	const auto offers = [&](const std::string& value)
	{
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(
					context.GetDocument(i)->QuerySelector(section + "select[control=noteExpression-input]")))
				for (int option = 0; option < select->GetNumOptions(); ++option)
					if (select->GetOption(option)->GetAttribute<Rml::String>("value", "") == value)
						return true;
		return false;
	};
	REQUIRE(app.waitUntil([&] { return offers("cc5"); }));
	app.call("settings.set", {{"key", "ui.hiddenControllers"}, {"value", {5, 10}}});
	REQUIRE(app.waitUntil([&] { return !offers("cc5"); }));
	CHECK(offers("cc10"));
	CHECK(offers("cc11"));
	click(section + ".inspector-expression-functions");
	click("#inspector-expression-menu .expression-controller-setup");
	REQUIRE(app.waitUntil([&] { return elements("#hidden-controllers > listitem.cc").size() == 2; }));
}

TEST_CASE("the inspector's Global section switches how a track records note expression", "[ui]")
{
	// #1515, reference manual pp. 1302, 1307-1308.
	test::UiApp app({1200, 1000});
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	const auto track = app.call("track.add", {{"type", "midi"}, {"name", "Keys"}}).at("track").at("id").get<uint64_t>();
	app.appUi().trackList()->select({track});
	app.shell().step(std::chrono::milliseconds(0));
	const std::string section = ".inspector [section=noteExpression] ";
	const auto count = [&app](const std::string& selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements").size(); };
	const auto click = [&app](const std::string& selector)
	{ app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {}); };
	const auto setup = [&app]
	{
		const Json project = app.call("project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.contains("noteExpression"))
				return channel.at("noteExpression");
		return Json();
	};
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json name = app.ui().dom(std::nullopt, ".inspector textdisplay.inspector-name", 0).at("elements");
			return !name.empty() && name.at(0).value("attributes", Json::object()).value("value", "") == "Keys";
		}));
	for (const char* other : {"basics", "routing", "modifiers", "midiInserts", "midiSends"})
		click(".inspector [section=" + std::string(other) + "] .section-header");
	app.shell().step(std::chrono::milliseconds(0));
	for (const std::string name : {"recordMidi", "overdub", "latchBuffer"})
	{
		INFO(name);
		std::string button = section;
		button += "[control=noteExpression-";
		button += name;
		button += "]";
		CHECK(count(button + ".checked") == 0);
		click(button);
		REQUIRE(app.waitUntil([&] { return setup().at(name) == true; }));
		REQUIRE(app.waitUntil([&] { return count(button + ".checked") == 1; }));
	}
	click(section + ".inspector-latch-reset");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json commands = app.call("engine.commandLog").at("commands");
			return std::any_of(commands.begin(), commands.end(),
				[](const Json& each) { return each.at("command") == "noteExpression.resetLatchBuffer"; });
		}));
	// Undo shows the switches as they were, and a click switches one off.
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return count(section + "[control=noteExpression-latchBuffer].checked") == 0; }));
	click(section + "[control=noteExpression-overdub]");
	REQUIRE(app.waitUntil([&] { return setup().at("overdub") == false; }));
	CHECK(setup().at("recordMidi") == true);
}
