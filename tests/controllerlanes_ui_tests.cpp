// SPDX-License-Identifier: GPL-3.0-or-later
// The controller lanes in the app (#128, docs/features/controller-lanes.md), driven with ui::Automation as MCP's UI
// tools drive them: the velocity lane's bars, controller lanes made from the menus, the tools on the lanes, the line
// tool's modes, the lane menus' functions, Auto Select Controllers, lane presets, and playback of what was drawn.
// tests/controllerlanes_tests.cpp checks the engine's side.
#include "engine/midi/chords.h"
#include "engine/midi/midivalues.h"
#include "engine/time/tempomap.h"
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "ui/keycommands.h"
#include "ui/pseudolocale.h"
#include "ui/shell.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using Catch::Approx;
using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;
	constexpr int64_t g_sixteenth = g_quarter / 4;
	constexpr int64_t g_bar = 4 * g_quarter;

	ui::Target of(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	// Shows a subtree of the automation's DOM as a user sees it: menus are in the document while they are closed too,
	// and the keys that key commands show beside a menu item stay as they are.
	void reveal(Json& node)
	{
		if (!node.is_object())
			return;
		if (node.contains("visible"))
			node["visible"] = true;
		const Json classes = node.value("classes", Json::array());
		if (std::find(classes.begin(), classes.end(), "menu-keys") != classes.end())
			node["attributes"]["data-i18n-user"] = "";
		if (const auto children = node.find("children"); children != node.end())
			for (Json& child : *children)
				reveal(child);
	}

	// An instrument track with a one-bar part at the project start, open in the editor window.
	struct Fixture
	{
		explicit Fixture(bool pseudoLocalized = false) : app({1200, 800}, pseudoLocalized)
		{
			track = app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
			part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}, {"name", "Keys"}})
					   .at("part")
					   .at("id")
					   .get<uint64_t>();
			for (const char* editor : {"window", "lower"}) // the note display then spans just the parts
				app.call("editor.set", {{"editor", editor}, {"showPartBorders", false}});
			app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}});
			REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
			window = app.appUi().editorWindowId();
			REQUIRE(app.waitUntil([&] { return elements(".controller-lane-area").size() == 1; }));
		}

		Json elements(const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); }

		std::string text(const std::string& selector) { return elements(selector).at(0).value("text", ""); }

		Json box(const std::string& selector) { return elements(selector).at(0).at("box"); }

		// Makes the editor window, 600 high at first, 680 high, which fits CI's macOS runner (test::UiApp), and waits
		// until the editor fills the height that the window really got.
		void growWindow()
		{
			const ui::WindowId id = app.appUi().editorWindowId();
			const ui::Window* shown = app.shell().find(id);
			REQUIRE(shown != nullptr);
			const int before = shown->context().GetDimensions().y;
			ui::Rect bounds = app.shell().bounds(id);
			bounds.y = 0; // room below for the height
			bounds.height = 680;
			app.shell().setBounds(id, bounds);
			REQUIRE(app.waitUntil(
				[&]
				{
					const int height = shown->context().GetDimensions().y;
					const Json editor = box(".key-editor");
					const double bottom = editor.at("y").get<double>() + editor.at("height").get<double>();
					return height > before && std::abs(bottom - height) <= 8; // the zone's margin in the window
				}));
		}

		static std::string area(int lane) { return R"(.controller-lane-area[lane=")" + std::to_string(lane) + R"("])"; }

		// Adds notes a sixteenth long at the sixteenths, velocity 0.5; returns their ids.
		std::vector<uint64_t> add(const std::vector<int>& sixteenths)
		{
			Json items = Json::array();
			for (const int at : sixteenths)
				items.push_back(
					{{"position", at * g_sixteenth}, {"length", g_sixteenth}, {"pitch", 60}, {"velocity", 0.5}});
			const Json added = app.call("note.add", {{"part", part}, {"notes", items}});
			std::vector<uint64_t> ids;
			for (const Json& note : added.at("notes"))
				ids.push_back(note.at("id").get<uint64_t>());
			const size_t count = midiPart().at("notes").size();
			REQUIRE(app.waitUntil([&] { return elements(area(0) + " .controller-bar").size() == count; }));
			return ids;
		}

		Json midiPart()
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("midiParts"))
				if (each.at("id") == part)
					return each;
			return nullptr;
		}

		Json note(uint64_t id)
		{
			const Json found = midiPart();
			for (const Json& each : found.at("notes"))
				if (each.at("id") == id)
					return each;
			return nullptr;
		}

		// The part's controller events by position.
		std::vector<Json> controllers()
		{
			const Json found = midiPart().at("controllers");
			std::vector<Json> sorted(found.begin(), found.end());
			std::sort(sorted.begin(), sorted.end(),
				[](const Json& a, const Json& b) { return a.at("position") < b.at("position"); });
			return sorted;
		}

		Json view() { return app.call("editor.get", {{"editor", "window"}}); }

		// A point of a lane: at sixteenths from the project start, at a value from 0 (the lane's bottom) to 1.
		ui::Target at(int lane, double sixteenths, double value)
		{
			const Json shown = box(area(lane));
			const double x = shown.at("x").get<double>() + (sixteenths / 16.0 * shown.at("width").get<double>());
			const double y = shown.at("y").get<double>() + ((1.0 - value) * (shown.at("height").get<double>() - 1.0));
			return {"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
		}

		// Whether the lane shows the part's controller events as the engine has them. A paint replaces the events the
		// lane shows, by id: a test that paints over events the engine changed waits for this first, since the
		// project reaches the lanes after the command's result reaches the test.
		bool shows(int lane)
		{
			std::vector<std::string> shown;
			for (const Json& step : elements(area(lane) + " .controller-step"))
				shown.push_back(step.at("attributes").at("controller").get<std::string>());
			std::vector<std::string> events;
			for (const Json& event : controllers())
				events.push_back(std::to_string(event.at("id").get<uint64_t>()));
			std::sort(shown.begin(), shown.end());
			std::sort(events.begin(), events.end());
			return shown == events;
		}

		void click(const ui::Target& target, const std::vector<std::string>& modifiers = {})
		{
			app.ui().click(window, target, ui::MouseButton::Left, 1, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void drag(const ui::Target& from, const ui::Target& to)
		{
			app.ui().drag(window, from, to);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Until the lanes have the project of the commands a gesture sent: what they draw can show its outcome before.
		void settle()
		{
			app.shell().step(std::chrono::milliseconds(0));
			REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting() == 0; }));
		}

		void tool(const std::string& name)
		{
			click(of(".key-tool[key-tool=" + name + "]"));
			REQUIRE(app.waitUntil([&] { return view().is_object(); }));
		}

		// Whether the element shows: menus are in the document also while they're closed.
		bool visible(const std::string& selector)
		{
			const Json found = elements(selector);
			return !found.empty() && found.at(0).at("visible") == true;
		}

		// Opens a menu with its button and clicks the item.
		void choose(const std::string& button, const std::string& item)
		{
			click(of(button));
			REQUIRE(app.waitUntil([&] { return visible(item); }));
			click(of(item));
		}

		// The Edit menu's item in the window, whose menu bar shows.
		bool disabled(const std::string& command)
		{
			return elements("#edit-menu menuitem[command=\"" + command + "\"]")
				.at(0)
				.at("attributes")
				.contains("disabled");
		}

		void editMenu(const std::string& command)
		{
			INFO(command);
			REQUIRE(app.waitUntil([&] { return !disabled(command); }));
			REQUIRE(app.waitUntil([&] { return visible("#menu-bar button[menu=edit-menu]"); }));
			choose("#menu-bar button[menu=edit-menu]", "#edit-menu menuitem[command=\"" + command + "\"]");
		}

		size_t steps() { return app.call("history.get").at("steps").size(); }

		// Overlapping notes let the same lane gesture reach one part or two without changing its coordinates.
		Json openNotes(bool both)
		{
			Json parts = {part};
			if (both)
				parts.push_back(app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
						.at("part")
						.at("id"));
			Json selection = Json::array();
			for (const Json& each : parts)
			{
				const Json note =
					app.call("note.add",
						   {{"part", each},
							   {"notes",
								   {{{"position", 4 * g_sixteenth}, {"length", 4 * g_sixteenth}, {"pitch", 60},
									   {"velocity", 0.5}, {"releaseVelocity", 0.5}, {"probability", 0.5}}}}})
						.at("notes")
						.at(0)
						.at("id");
				selection.push_back({{"part", each}, {"note", note}});
			}
			for (const char* editor : {"window", "lower"}) // the note display then spans just the parts
				app.call("editor.set", {{"editor", editor}, {"showPartBorders", false}});
			app.call("editor.open", {{"editor", "window"}, {"parts", parts}});
			app.call("editor.set", {{"editor", "window"}, {"selection", selection}});
			const bool shown =
				app.waitUntil([&] { return elements(".controller-bar.selected").size() == selection.size(); });
			// This timed out once on Windows CI without a local repro: say which side was behind, the engine's view,
			// its notes or the bars.
			INFO("view selection: " << view().value("selection", Json::array()).dump());
			INFO("notes: " << app.call("project.get").at("midiParts").dump());
			INFO("bars: " << elements(".controller-bar").dump());
			REQUIRE(shown);
			return selection;
		}

		void expectStep(size_t before, const std::string& name)
		{
			REQUIRE(app.waitUntil([&] { return app.call("history.get").at("position") == before + 1; }));
			const Json history = app.call("history.get");
			REQUIRE(history.at("steps").size() == before + 1);
			CHECK(history.at("steps").at(before).at("action") == name);
		}

		// The right end of the editor window's toolbar's empty space, where a click does nothing.
		ui::Target spare()
		{
			const Json shown = box(".midi-editor-toolbar .spacer");
			return {"", 0,
				ui::Point{
					static_cast<int>(std::lround(shown.at("x").get<double>() + shown.at("width").get<double>() - 5)),
					static_cast<int>(
						std::lround(shown.at("y").get<double>() + (shown.at("height").get<double>() / 2)))}};
		}

		std::vector<Json> lanes() { return view().at("lanes").get<std::vector<Json>>(); }

		// The element and everything below it come from the string table (#52): no plain English words and no unknown
		// ids, in visible text, tooltips and drop-down options, except what is marked data-i18n-user. The keys that key
		// commands show beside a menu item stay as they are.
		void audit(const std::string& selector)
		{
			const Json found = app.ui().dom(window, selector, 32).at("elements");
			REQUIRE(found.size() == 1);
			Json shown = found.at(0);
			reveal(shown);
			INFO(selector << ": " << shown.dump());
			CHECK(test::translatedTree(shown));
		}

		test::UiApp app;
		std::optional<ui::WindowId> window;
		uint64_t track = 0;
		uint64_t part = 0;
	};
}

TEST_CASE("note lane value drags and painting keep their undo name over one part and two", "[ui]")
{
	const bool both = GENERATE(false, true);
	const std::string lane = GENERATE("velocity", "offVelocity", "probability", "velocityVariance");
	const std::string tool = GENERATE("objectSelection", "draw");
	CAPTURE(both, lane, tool);
	Fixture f;
	const Json selection = f.openNotes(both);
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", lane}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane[lane-kind=" + lane + "]").size() == 1; }));
	f.tool(tool);
	const Json before = f.app.call("project.get").at("midiParts");
	const size_t steps = f.steps();
	f.drag(f.at(0, 4.1, 0.25), f.at(0, 4.1, 0.75));
	f.expectStep(steps, "Change notes");
	const Json after = f.app.call("project.get").at("midiParts");
	REQUIRE(after.size() == selection.size());
	for (size_t i = 0; i < after.size(); ++i)
		CHECK(after.at(i).at("notes") != before.at(i).at("notes"));
	f.app.call("history.undo");
	CHECK(f.app.call("project.get").at("midiParts") == before);
}

TEST_CASE("controller painting and lines keep their undo name with and without events to replace", "[ui]")
{
	const bool both = GENERATE(false, true);
	const bool replace = GENERATE(false, true);
	const std::string tool = GENERATE("draw", "line");
	CAPTURE(both, replace, tool);
	Fixture f;
	f.openNotes(both);
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	// Two channels make the line tool remove events before controller.line, just as painting does before add.
	if (replace)
		f.app.call("controller.add",
			{{"part", f.part},
				{"controllers",
					{{{"position", 4 * g_sixteenth}, {"number", 1}, {"channel", 2}, {"value", 0.2}},
						{{"position", 5 * g_sixteenth}, {"number", 1}, {"channel", 3}, {"value", 0.3}}}}});
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements(".controller-lane[lane-kind=controller]").size() == 1 && f.shows(0); }));
	f.tool(tool);
	const Json before = f.app.call("project.get").at("midiParts");
	const size_t steps = f.steps();
	f.drag(f.at(0, 4.1, 0.25), f.at(0, 7.1, 0.75));
	f.expectStep(steps, tool == "draw" ? "Add controllers" : "Draw controller line");
	CHECK(f.controllers().size() == 4);
	f.app.call("history.undo");
	CHECK(f.app.call("project.get").at("midiParts") == before);
}

TEST_CASE("controller value drags keep their undo name over one part and two", "[ui]")
{
	const bool both = GENERATE(false, true);
	CAPTURE(both);
	Fixture f;
	const Json notes = f.openNotes(both);
	Json selection = Json::array();
	for (const Json& note : notes)
	{
		const Json id = f.app
							.call("controller.add",
								{{"part", note.at("part")},
									{"controllers", {{{"position", 4 * g_sixteenth}, {"number", 1}, {"value", 0.5}}}}})
							.at("controllers")
							.at(0)
							.at("id");
		selection.push_back({{"part", note.at("part")}, {"controller", id}});
	}
	f.app.call("editor.set",
		{{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}},
			{"controllerSelection", selection}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.selected").size() == selection.size(); }));
	const Json before = f.app.call("project.get").at("midiParts");
	const size_t steps = f.steps();
	f.drag(f.at(0, 4.1, 0.25), f.at(0, 4.1, 0.75));
	f.expectStep(steps, "Change controllers");
	const Json after = f.app.call("project.get").at("midiParts");
	for (size_t i = 0; i < after.size(); ++i)
		CHECK(after.at(i).at("controllers") != before.at(i).at("controllers"));
	f.app.call("history.undo");
	CHECK(f.app.call("project.get").at("midiParts") == before);
}

TEST_CASE("Articulations lane attributes keep their undo name over one part and two", "[ui]")
{
	const bool both = GENERATE(false, true);
	const std::string deleted = GENERATE("attributes", "directions", "both");
	CAPTURE(both, deleted);
	Fixture f;
	f.app.appUi().docking().setVisible("editorWindow", "menuBar", true);
	const Json selection = f.openNotes(both);
	const Json map = f.app
						 .call("articulationMap.add",
							 {{"name", "Strings"}, {"groups", {"Length"}},
								 {"articulations",
									 {{{"name", "Staccato"}, {"type", "attribute"}, {"group", 0}},
										 {{"name", "Arco"}, {"type", "direction"}, {"group", 0}}}}})
						 .at("map")
						 .at("id");
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", map}});
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "articulations"}}}}});
	const std::string row = ".controller-lane-area .articulation-row[articulation-row=\"0\"]";
	REQUIRE(f.app.waitUntil([&] { return f.elements(row).size() == 1; }));
	const auto at = [&]
	{
		const Json box = f.box(row);
		return ui::Target{"", 0,
			ui::Point{f.at(0, 5, 0.5).point.value_or(ui::Point{}).x,
				static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() / 2)))}};
	};
	f.tool("draw");
	const size_t steps = f.steps();
	f.click(at());
	f.expectStep(steps, "Change notes");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".articulation-item.attribute").size() == selection.size(); }));
	Json directions = Json::array();
	if (deleted != "attributes")
		for (const Json& note : selection)
		{
			const Json id =
				f.app
					.call("controller.add",
						{{"part", note.at("part")},
							{"controllers",
								{{{"position", 4 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Arco"}}}}})
					.at("controllers")
					.at(0)
					.at("id");
			directions.push_back({{"part", note.at("part")}, {"controller", id}});
		}
	// Select the attributes through the lane to give it the keyboard focus, then select both parts' notes.
	f.tool("objectSelection");
	f.click(at());
	const Json notes = deleted == "directions" ? Json::array() : selection;
	f.app.call("editor.set", {{"editor", "window"}, {"selection", notes}, {"controllerSelection", directions}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.elements(".articulation-item.attribute.selected").size() == notes.size() &&
				f.elements(".articulation-item.direction.selected").size() == directions.size();
		}));
	const Json before = f.app.call("project.get").at("midiParts");
	const size_t beforeDelete = f.steps();
	if (both) // from the Edit menu as with the key (#3004)
		f.editMenu("edit.delete");
	else
		f.app.ui().key(f.window, "Delete");
	f.expectStep(beforeDelete, deleted == "directions" ? "Remove controllers" : "Change notes");
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements(".articulation-item").size() == (deleted == "directions" ? selection.size() : 0); }));
	CHECK(f.midiPart().at("notes").size() == 1);
	f.app.call("history.undo");
	CHECK(f.app.call("project.get").at("midiParts") == before);
}

TEST_CASE("the velocity lane shows the notes' velocities as bars that the tools change", "[ui]")
{
	Fixture f;
	CHECK(f.elements(".controller-lane-type").at(0).at("text") == "Velocity");
	const std::vector<uint64_t> ids = f.add({0, 4, 8, 12});
	// Each bar at its note's time, as high as its velocity.
	const Json lane = f.box(Fixture::area(0));
	const Json second = f.box(".controller-bar[note=\"" + std::to_string(ids[1]) + "\"]");
	CHECK(std::abs(second.at("x").get<double>() - lane.at("x").get<double>() - (lane.at("width").get<double>() / 4)) <=
		1);
	CHECK(std::abs(second.at("height").get<double>() - (lane.at("height").get<double>() / 2)) <= 1);

	// A drag on a bar with the object selection tool changes its velocity by as much as the mouse went.
	f.drag(f.at(0, 4.1, 0.5), f.at(0, 4.1, 0.75));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).at("velocity").get<double>() > 0.7; }));
	CHECK(f.note(ids[1]).at("velocity").get<double>() == Approx(0.75).margin(0.03));
	CHECK(f.note(ids[0]).at("velocity").get<double>() == Approx(0.5).margin(1e-4));

	// The draw tool paints the velocities of the notes it goes over.
	f.tool("draw");
	f.drag(f.at(0, 7, 1.0), f.at(0, 13, 1.0));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[3]).at("velocity").get<double>() > 0.95; }));
	CHECK(f.note(ids[2]).at("velocity").get<double>() > 0.95);
	CHECK(f.note(ids[0]).at("velocity").get<double>() == Approx(0.5).margin(1e-4));

	// The line tool draws a ramp over them.
	f.tool("line");
	f.drag(f.at(0, 0, 0.0), f.at(0, 12, 0.75));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("velocity").get<double>() < 0.05; }));
	CHECK(f.note(ids[1]).at("velocity").get<double>() == Approx(0.25).margin(0.03));
	CHECK(f.note(ids[3]).at("velocity").get<double>() == Approx(0.75).margin(0.03));
}

TEST_CASE("with Acoustic Feedback a velocity edit plays its note at the velocity set", "[ui]")
{
	// Reference manual p. 1259 (#1766): a value drag on a velocity bar plays the note at its own velocity, then moved
	// by as far as the mouse went, which the release sets; the draw tool plays the note it paints at the value under
	// the mouse; both until the release; off, nothing plays.
	Fixture f;
	const std::vector<uint64_t> ids = f.add({4, 8});
	test::NoteProbe sound(f.app, f.track);
	f.app.call("editor.set", {{"editor", "window"}, {"acousticFeedback", true}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements(".key-input[setting=acousticFeedback].checked").empty(); }));
	const auto midi = [](double velocity) { return static_cast<int>(std::lround(velocity * 127.0)); };

	// Pressed below the bar's top: the note's own velocity, not the value under the mouse.
	f.app.ui().press(f.window, f.at(0, 4.1, 0.3), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(sound.plays({{0x90, 60, midi(0.5)}}));
	f.app.ui().move(f.window, f.at(0, 4.1, 0.55));
	f.app.ui().release(f.window, f.at(0, 4.1, 0.55), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("velocity").get<double>() > 0.7; }));
	const int set = midi(f.note(ids[0]).at("velocity").get<double>());
	CHECK(set == Approx(midi(0.75)).margin(4));
	CHECK(sound.plays({{0x90, 60, midi(0.5)}, {0x80, 60, 0}, {0x90, 60, set}, {0x80, 60, 0}}));

	// The draw tool paints from the bar at 4 to the bar at 8: each note at the value under the mouse as it gets there
	// (the lowest, velocity 1).
	sound.clear();
	f.tool("draw");
	f.app.ui().press(f.window, f.at(0, 4.1, 1.0), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(sound.plays({{0x90, 60, 127}}));
	f.app.ui().move(f.window, f.at(0, 8.1, 0.0));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(sound.plays({{0x90, 60, 127}, {0x80, 60, 0}, {0x90, 60, 1}}));
	f.app.ui().release(f.window, f.at(0, 8.1, 0.0), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(sound.plays({{0x90, 60, 127}, {0x80, 60, 0}, {0x90, 60, 1}, {0x80, 60, 0}}));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).at("velocity").get<double>() < 0.1; }));

	f.app.call("editor.set", {{"editor", "window"}, {"acousticFeedback", false}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-input[setting=acousticFeedback].checked").empty(); }));
	sound.clear();
	f.drag(f.at(0, 4.1, 0.25), f.at(0, 4.1, 0.25));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("velocity").get<double>() < 0.3; }));
	CHECK(sound.plays({}));
}

TEST_CASE(
	"the lanes' buttons lie inside their header and the footer, in every theme and with the keyboard focus", "[ui]")
{
	// #1774: a button's 64 dp minimum width made the lane-type button wider than its 48 dp header, which cut it off,
	// and the footer's buttons were 2 dp higher than the footer.
	Fixture f;
	f.choose("#controller-lane-create", R"(#controller-create-menu menuitem[lane-type="controller"][lane-number="1"])");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-type").size() == 2; }));
	const auto right = [](const Json& box) { return box.at("x").get<int>() + box.at("width").get<int>(); };
	const auto bottom = [](const Json& box) { return box.at("y").get<int>() + box.at("height").get<int>(); };
	const auto inside = [&](const Json& inner, const Json& outer)
	{
		INFO(inner.dump() << " in " << outer.dump());
		CHECK(inner.at("x").get<int>() >= outer.at("x").get<int>());
		CHECK(inner.at("y").get<int>() >= outer.at("y").get<int>());
		CHECK(right(inner) <= right(outer));
		CHECK(bottom(inner) <= bottom(outer));
	};
	// The lane with the keyboard focus, which the themes frame inside its header: the Articulations lane takes it on a
	// click, and needs the track's articulation map.
	const Json map = f.app.call("articulationMap.add",
		{{"name", "Strings"}, {"articulations", {{{"name", "Arco"}, {"type", "direction"}, {"group", 0}}}},
			{"slots", {{{"name", "Arco"}}}}});
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", map.at("map").at("id")}});
	Json lanes = f.view().at("lanes");
	lanes.push_back({{"type", "articulations"}});
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", lanes}});
	// An articulation's row, not the sound slots row, which shows before the map's rows do and then moves (#1887).
	const std::string row = ".controller-lane[lane-kind=articulations] .articulation-row[articulation-row]";
	REQUIRE(
		f.app.waitUntil([&] { return f.elements(".controller-lane-type").size() == 3 && !f.elements(row).empty(); }));
	for (const std::string& theme : test::themes(GNUBASE_RESOURCES_DIR))
	{
		INFO("theme " << theme);
		f.app.call("settings.set", {{"key", "ui.theme"}, {"value", theme}});
		REQUIRE(f.app.waitUntil([&f, theme] { return f.app.shell().theme() == theme; }));
		for (const bool focus : {false, true})
		{
			INFO("keyboard focus " << focus);
			// A click on the Articulations lane gives it the keyboard focus, as in the app; a click on the toolbar's
			// spare space takes it away. The frame must be there when the boxes are read.
			f.click(focus ? of(row) : f.spare());
			REQUIRE(
				f.app.waitUntil([&] { return f.elements(".controller-lane.focused").size() == (focus ? 1U : 0U); }));
			const Json headers = f.elements(".controller-lane-header");
			const Json types = f.elements(".controller-lane-type");
			REQUIRE(headers.size() == 3);
			REQUIRE(types.size() == 3);
			for (size_t lane = 0; lane < 3; ++lane)
				inside(types.at(lane).at("box"), headers.at(lane).at("box"));
			const Json footer = f.box(".controller-lanes-footer");
			inside(f.box("#controller-lane-create"), footer);
			inside(f.box("#controller-lane-setup"), footer);
		}
	}
}

TEST_CASE("controller lanes come from the menus and the tools add, select, change and erase events", "[ui]")
{
	Fixture f;
	f.add({0});
	// Create Controller Lane adds a lane of the type chosen.
	f.choose("#controller-lane-create", R"(#controller-create-menu menuitem[lane-type="controller"][lane-number="1"])");
	REQUIRE(f.app.waitUntil([&] { return f.lanes().size() == 2; }));
	CHECK(f.lanes()[1] == Json{{"type", "controller"}, {"number", 1}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1)).size() == 1; }));
	CHECK(f.elements(".controller-lane-type").at(1).at("text") == "Modulation (CC 1)");

	// The draw tool adds an event at the snapped position, with the value at the mouse.
	f.tool("draw");
	f.click(f.at(1, 4.5, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 1; }));
	Json event = f.controllers()[0];
	CHECK(event.at("number") == 1);
	CHECK(event.at("position") == 4 * g_sixteenth);
	CHECK(event.at("value").get<double>() == Approx(0.5).margin(0.03));
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1) + " .controller-step").size() == 1; }));
	// A drag paints an event every length quantize step, replacing those there.
	f.drag(f.at(1, 2.5, 0.25), f.at(1, 6.5, 0.25));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 5; }));
	for (const Json& each : f.controllers())
		CHECK(each.at("value").get<double>() == Approx(0.25).margin(0.03));
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1) + " .controller-step").size() == 5; }));

	// Object selection: a click selects an event, a drag changes the selected events' values.
	f.tool("objectSelection");
	const uint64_t third = f.controllers()[2].at("id").get<uint64_t>();
	f.click(f.at(1, 4.5, 0.1));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 1; }));
	CHECK(f.view().at("controllerSelection").at(0).at("controller") == third);
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json found = f.elements(".controller-step.selected");
			return found.size() == 1;
		}));
	f.drag(f.at(1, 4.5, 0.1), f.at(1, 4.5, 0.6));
	REQUIRE(f.app.waitUntil([&] { return f.controllers()[2].at("value").get<double>() > 0.7; }));
	CHECK(f.controllers()[1].at("value").get<double>() == Approx(0.25).margin(0.03));

	// The erase tool removes the event clicked.
	f.tool("erase");
	f.click(f.at(1, 2.5, 0.1));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 4; }));
}

TEST_CASE("a muted controller event is dimmed, the value before it plays on, and the mute tool toggles it", "[ui]")
{
	// #2454: a muted event's step has the state class .muted (the themes dim it, as muted notes) and the event before
	// it keeps playing past it, as in the Articulations lane (#1799). The mute tool toggles the events it clicks and
	// those its rectangle encloses, the events of several parts in one undo step, as in the list editor (p. 1255).
	Fixture f;
	// A second part over the first one, so that a lane gesture reaches the events of both.
	const uint64_t second = f.app.call("midiPart.add", {{"track", f.track}, {"position", 0}, {"length", g_bar}})
								.at("part")
								.at("id")
								.get<uint64_t>();
	const Json added = f.app
						   .call("controller.add",
							   {{"part", f.part},
								   {"controllers",
									   Json::array({{{"position", 4 * g_sixteenth}, {"number", 1}, {"value", 0.2}},
										   {{"position", 8 * g_sixteenth}, {"number", 1}, {"value", 0.8}},
										   {{"position", 12 * g_sixteenth}, {"number", 1}, {"value", 0.5}}})}})
						   .at("controllers");
	const uint64_t first = added.at(0).at("id").get<uint64_t>();
	const uint64_t middle = added.at(1).at("id").get<uint64_t>();
	const uint64_t third = added.at(2).at("id").get<uint64_t>();
	const Json others = f.app
							.call("controller.add",
								{{"part", second},
									{"controllers",
										Json::array({{{"position", 4 * g_sixteenth}, {"number", 1}, {"value", 0.3}},
											{{"position", 12 * g_sixteenth}, {"number", 1}, {"value", 0.6}}})}})
							.at("controllers");
	const uint64_t otherFirst = others.at(0).at("id").get<uint64_t>();
	const uint64_t otherThird = others.at(1).at("id").get<uint64_t>();
	const auto event = [&](uint64_t part, uint64_t id)
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("midiParts"))
			if (each.at("id") == part)
				for (const Json& found : each.at("controllers"))
					if (found.at("id") == id)
						return found;
		return Json::object();
	};
	const auto muted = [&](uint64_t part, uint64_t id) { return event(part, id).value("muted", false); };
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part, second})}});
	f.choose("#controller-lane-create", R"(#controller-create-menu menuitem[lane-type="controller"][lane-number="1"])");
	const std::string step = Fixture::area(1) + " .controller-step";
	REQUIRE(f.app.waitUntil([&] { return f.elements(step).size() == 5; }));

	// Muted through the engine, as the list editor does, the event's step is .muted, keeps its own span, and the
	// step before it goes on through it to the next event that plays.
	f.app.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", middle}, {"muted", true}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1) + " .controller-step.muted").size() == 1; }));
	const auto selector = [&](uint64_t id)
	{ return Fixture::area(1) + " .controller-step[controller=\"" + std::to_string(id) + "\"]"; };
	const auto left = [&](uint64_t id) { return f.box(selector(id)).at("x").get<double>(); };
	const auto right = [&](uint64_t id) { return left(id) + f.box(selector(id)).at("width").get<double>(); };
	const Json area = f.box(Fixture::area(1));
	const auto at = [&](double sixteenths)
	{ return area.at("x").get<double>() + (sixteenths / 16.0 * area.at("width").get<double>()); };
	CHECK(f.elements(Fixture::area(1) + " .controller-step.muted").at(0).at("attributes").at("controller") ==
		std::to_string(middle));
	CHECK(std::abs(left(middle) - at(8)) <= 1.0);
	CHECK(std::abs(right(middle) - at(12)) <= 1.0);
	CHECK(std::abs(left(first) - at(4)) <= 1.0);
	CHECK(std::abs(right(first) - at(12)) <= 1.0);
	CHECK(std::abs(right(third) - at(16)) <= 1.0);

	// The mute tool's click toggles the event pressed, without selecting it, one undo step each way.
	f.tool("mute");
	const size_t clicking = f.steps();
	f.click(f.at(1, 8.5, 0.8));
	REQUIRE(f.app.waitUntil([&] { return !muted(f.part, middle); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1) + " .controller-step.muted").empty(); }));
	f.expectStep(clicking, "Change controllers");
	f.click(f.at(1, 8.5, 0.8));
	REQUIRE(f.app.waitUntil([&] { return muted(f.part, middle); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1) + " .controller-step.muted").size() == 1; }));
	f.expectStep(clicking + 1, "Change controllers");
	CHECK(f.view().at("controllerSelection").empty());
	// A click beside the events changes and selects nothing, and leaves a selection alone.
	f.app.call(
		"editor.set", {{"editor", "window"}, {"controllerSelection", {{{"part", f.part}, {"controller", first}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 1; }));
	const size_t beside = f.steps();
	f.click(f.at(1, 1, 0.95));
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().binding().waiting() == 0; }));
	CHECK(f.view().at("controllerSelection").size() == 1);
	CHECK(f.steps() == beside);
	f.app.call("editor.set", {{"editor", "window"}, {"controllerSelection", Json::array()}});

	// A rectangle from beside the events toggles each event it encloses, those of both parts, in one undo step.
	const size_t enclosing = f.steps();
	f.drag(f.at(1, 1, 0.95), f.at(1, 14, 0.05));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return muted(f.part, first) && !muted(f.part, middle) && muted(f.part, third) &&
				muted(second, otherFirst) && muted(second, otherThird);
		}));
	f.expectStep(enclosing, "Change controllers");
	CHECK(f.view().at("controllerSelection").empty());
}

TEST_CASE("the line tool's modes draw lines, parabolas and periodic curves on a controller lane", "[ui]")
{
	Fixture f;
	// The quantize grid, the period of the periodic modes below, comes with the project that the editor reads after
	// quantize.changed. It is set first, so that the project showing the line's events has it.
	f.app.call("quantize.set", {{"settings", {{"grid", "1/4"}}}});
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "pitchBend"}}}}});
	f.app.call("editor.set", {{"editor", "window"}, {"lengthQuantize", "1/16"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-type").at(0).at("text") == "Pitchbend"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#key-length-quantize").at(0).at("text") == "1/16"; }));
	f.tool("line");
	f.drag(f.at(0, 0, 0.0), f.at(0, 8, 1.0));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 9; })); // every sixteenth, and the end
	CHECK(f.controllers()[4].at("type") == "pitchBend");
	CHECK(f.controllers()[4].at("value").get<double>() == Approx(0.5).margin(0.05));
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 9; }));
	// Quantize Link takes the density from the quantize grid, 1/4: over the two quarters an event on each, and the
	// end (#832).
	f.app.call("editor.set", {{"editor", "window"}, {"lengthQuantize", "link"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#key-length-quantize").at(0).at("text") == "Quantize Link"; }));
	f.drag(f.at(0, 0, 0.0), f.at(0, 8, 1.0));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 3; }));
	CHECK(f.controllers()[1].at("value").get<double>() == Approx(0.5).margin(0.05));

	// A second click on the line tool opens its modes, whose menu is in the document but closed until then. Square
	// goes from the start value to the end value and back every period, the quantize grid; the length quantize sets
	// the density of the events.
	f.app.call("editor.set", {{"editor", "window"}, {"lengthQuantize", "1/8"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#key-length-quantize").at(0).at("text") == "1/8"; }));
	CHECK(!f.visible("#key-line-menu menuitem[line-mode=square]"));
	f.choose(".key-tool[key-tool=line]", "#key-line-menu menuitem[line-mode=square]");
	f.drag(f.at(0, 0, 0.0), f.at(0, 8, 1.0));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 5; })); // every eighth
	std::vector<double> values;
	for (const Json& each : f.controllers())
		values.push_back(std::round(each.at("value").get<double>()));
	CHECK(values == std::vector<double>{0.0, 1.0, 0.0, 1.0, 0.0});

	// Parabola, sine and triangle with an event every 1/32 (half a sixteenth): the values at a thirty-second, a
	// sixteenth and a quarter tell them apart.
	f.app.call("editor.set", {{"editor", "window"}, {"lengthQuantize", "1/32"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#key-length-quantize").at(0).at("text") == "1/32"; }));
	const auto valueAt = [&](int64_t position)
	{
		for (const Json& each : f.controllers())
			if (each.at("position") == position)
				return each.at("value").get<double>();
		return -1.0;
	};
	// Draws in the mode and waits until the value at the position shows that the line arrived.
	const auto mode = [&](const std::string& name, int64_t position, double expected)
	{
		f.choose(".key-tool[key-tool=line]", "#key-line-menu menuitem[line-mode=" + name + "]");
		f.drag(f.at(0, 0, 0.0), f.at(0, 8, 1.0));
		REQUIRE(f.app.waitUntil([&] { return std::abs(valueAt(position) - expected) < 0.01; }));
		CHECK(f.controllers().size() == 17);
	};
	mode("parabola", 4 * g_sixteenth, 0.25); // slowly first: a quarter of the way at half the time
	CHECK(valueAt(g_sixteenth) == Approx(1.0 / 64.0).margin(0.01));
	mode("sine", g_sixteenth / 2, 0.146); // up and back down once a quarter
	CHECK(valueAt(2 * g_sixteenth) == Approx(1.0).margin(0.01));
	CHECK(valueAt(4 * g_sixteenth) == Approx(0.0).margin(0.01));
	mode("triangle", g_sixteenth / 2, 0.25);
	CHECK(valueAt(g_sixteenth) == Approx(0.5).margin(0.01));
	CHECK(valueAt(2 * g_sixteenth) == Approx(1.0).margin(0.01));

	// Paint paints like the draw tool: an event every length quantize step, replacing those there.
	REQUIRE(f.app.waitUntil([&] { return f.shows(0); }));
	const std::vector<Json> triangle = f.controllers();
	f.choose(".key-tool[key-tool=line]", "#key-line-menu menuitem[line-mode=paint]");
	f.drag(f.at(0, 0.25, 0.75), f.at(0, 4.75, 0.75));
	REQUIRE(f.app.waitUntil([&] { return std::abs(valueAt(g_sixteenth) - 0.75) < 0.03; }));
	CHECK(f.controllers().size() == 17);
	const std::vector<Json> painted = f.controllers();
	for (size_t i = 0; i < painted.size() && i < triangle.size(); ++i)
	{
		const auto position = painted[i].at("position").get<int64_t>();
		INFO("position " << position);
		CHECK(position == triangle[i].at("position"));
		const double expected = position <= 9 * (g_sixteenth / 2) ? 0.75 : triangle[i].at("value").get<double>();
		CHECK(painted[i].at("value").get<double>() == Approx(expected).margin(0.03));
	}
}

TEST_CASE("Show Used adds no lane for text, lyrics and SMF events", "[ui]")
{
	// A MIDI file's text events (#719) have no controller lane, so Show Used passes over them.
	Fixture f;
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"number", 7}, {"value", 0.5}},
					{{"position", 0}, {"type", "text"}, {"text", "Intro"}},
					{{"position", 0}, {"type", "lyrics"}, {"text", "la"}},
					{{"position", 0}, {"type", "smf"}, {"number", 0x7F}, {"data", {0x00, 0x21}}}}}});
	f.add({0}); // once its velocity shows, the editor has the events added before
	REQUIRE(f.lanes().size() == 1);
	f.choose("#controller-lane-create", "#controller-create-menu menuitem[lane-action=showUsed]");
	REQUIRE(f.app.waitUntil([&] { return f.lanes().size() == 2; }));
	CHECK(f.lanes()[1] == Json{{"type", "controller"}, {"number", 7}});
}

TEST_CASE("the lane menus change and remove lanes, select their events and apply play probability", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({0, 4});
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"number", 7}, {"value", 0.5}},
					{{"position", g_quarter}, {"type", "channelPressure"}, {"value", 0.5}},
					// A direction (#175) has no controller lane.
					{{"position", g_quarter}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
	f.app.call(
		"editor.set", {{"editor", "window"}, {"lanes", {{{"type", "velocity"}}, {{"type", "channelPressure"}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1) + " .controller-step").size() == 1; }));
	// Show Used Controllers adds a lane for every kind of event used that has none.
	f.choose("#controller-lane-create", "#controller-create-menu menuitem[lane-action=showUsed]");
	REQUIRE(f.app.waitUntil([&] { return f.lanes().size() == 3; }));
	CHECK(f.lanes()[2] == Json{{"type", "controller"}, {"number", 7}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-type").size() == 3; }));

	// A lane's menu changes its type, selects its events and removes it.
	f.choose(".controller-lane-type[lane-menu=\"2\"]", "#controller-lane-menu menuitem[lane-type=probability]");
	REQUIRE(f.app.waitUntil([&] { return f.lanes()[2].at("type") == "probability"; }));
	f.choose(".controller-lane-type[lane-menu=\"1\"]", "#controller-lane-menu menuitem[lane-action=selectAll]");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 1; }));
	f.choose(".controller-lane-type[lane-menu=\"1\"]", "#controller-lane-menu menuitem[lane-action=remove]");
	REQUIRE(f.app.waitUntil([&] { return f.lanes().size() == 2; }));
	CHECK(f.lanes()[1].at("type") == "probability");

	// Play probability drawn on its lane, then applied: notes of probability 0 go.
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1) + " .controller-bar").size() == 2; }));
	f.tool("draw");
	f.click(f.at(1, 4.1, 0.0));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).value("probability", 1.0) < 0.05; }));
	const size_t applying = f.steps();
	f.choose(".controller-lane-type[lane-menu=\"1\"]", "#controller-lane-menu menuitem[lane-action=applyProbability]");
	f.expectStep(applying, "Apply note modifiers"); // the lone command's name, as over several parts (#2106)
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[1]).is_null(); }));
	CHECK_FALSE(f.note(ids[0]).is_null());
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1) + " .controller-bar").size() == 1; }));
	// Reset sets it back to 100 %.
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", ids[0]}, {"probability", 0.5}}}}});
	const size_t resetting = f.steps();
	f.choose(".controller-lane-type[lane-menu=\"1\"]", "#controller-lane-menu menuitem[lane-action=resetProbability]");
	f.expectStep(resetting, "Change notes");
	REQUIRE(f.app.waitUntil([&] { return !f.note(ids[0]).contains("probability"); }));

	// Show/Hide Controller Lanes, and Show Velocity Lane Only.
	f.choose("#controller-lane-create", "#controller-create-menu menuitem[lane-action=toggle]");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("showLanes") == false; }));
	f.choose("#controller-lane-create", "#controller-create-menu menuitem[lane-action=velocityOnly]");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("showLanes") == true && f.lanes().size() == 1; }));
	CHECK(f.lanes()[0].at("type") == "velocity");
}

TEST_CASE("a right click below a lane's name adds lanes and removes that one", "[ui]")
{
	// Reference manual p. 1261.
	Fixture f;
	REQUIRE(f.lanes().size() == 1);
	// A right click in a lane's header, below its name button, opens the lane's context menu there.
	const auto rightClickBelow = [&](size_t lane)
	{
		const Json header = f.elements(".controller-lane-header").at(lane).at("box");
		const Json button = f.elements(".controller-lane-type").at(lane).at("box");
		const int x = header.at("x").get<int>() + (header.at("width").get<int>() / 2);
		const int below = button.at("y").get<int>() + button.at("height").get<int>();
		const int bottom = header.at("y").get<int>() + header.at("height").get<int>();
		REQUIRE(below < bottom);
		f.app.ui().click(
			f.window, {"", 0, ui::Point{x, below + ((bottom - below) / 2)}}, ui::MouseButton::Right, 1, {});
		f.app.shell().step(std::chrono::milliseconds(0));
	};

	// The context menu adds a lane of a type...
	rightClickBelow(0);
	REQUIRE(f.app.waitUntil([&] { return f.visible("#controller-lane-context-menu menuitem[lane-action=remove]"); }));
	f.click(of(R"(#controller-lane-context-menu menuitem[lane-type="controller"][lane-number="1"])"));
	REQUIRE(f.app.waitUntil([&] { return f.lanes().size() == 2; }));
	CHECK(f.lanes()[1] == Json{{"type", "controller"}, {"number", 1}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-area").size() == 2; }));

	// ...and removes the lane it opened for: the new one, right-clicked below its name.
	rightClickBelow(1);
	REQUIRE(f.app.waitUntil([&] { return f.visible("#controller-lane-context-menu menuitem[lane-action=remove]"); }));
	f.click(of("#controller-lane-context-menu menuitem[lane-action=remove]"));
	REQUIRE(f.app.waitUntil([&] { return f.lanes().size() == 1; }));
	CHECK(f.lanes()[0].at("type") == "velocity");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-area").size() == 1; }));

	// The left click on the name button still opens the lane's own menu, not the context menu.
	f.click(of(".controller-lane-type[lane-menu=\"0\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#controller-lane-menu menuitem[lane-action=selectAll]"); }));
	CHECK_FALSE(f.visible("#controller-lane-context-menu menuitem[lane-action=remove]"));
}

TEST_CASE("Auto Select Controllers selects the controllers of the notes selected, and they move with them", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({0, 8});
	const Json added = f.app.call("controller.add",
		{{"part", f.part}, {"controllers", {{{"position", g_sixteenth / 2}, {"number", 1}, {"value", 0.5}}}}});
	const uint64_t controller = added.at("controllers").at(0).at("id").get<uint64_t>();
	f.click(of(".key-input[setting=autoSelectControllers]"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("autoSelectControllers") == true; }));
	f.app.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", ids[0]}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.selected").size() == 1; }));
	// Moving the note in the note display moves its controller event too (p. 1188).
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow()->keyEditor()->scrollToPitch(60); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	const Json grid = f.box(".key-editor-grid");
	const auto point = [&](double sixteenths)
	{
		const double x = grid.at("x").get<double>() + (sixteenths / 16.0 * grid.at("width").get<double>());
		const double y = grid.at("y").get<double>() + (67.5 / 128.0 * grid.at("height").get<double>());
		return ui::Target{"", 0, ui::Point{static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))}};
	};
	f.drag(point(0.5), point(4.5));
	REQUIRE(f.app.waitUntil([&] { return f.note(ids[0]).at("position") == g_quarter; }));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().at(0).at("position") == g_quarter + (g_sixteenth / 2); }));
	CHECK(f.controllers().at(0).at("id") == controller);
}

TEST_CASE("controller lane presets save the lanes shown and bring them back", "[ui]")
{
	Fixture f;
	f.app.call("settings.set", {{"key", "ui.controllerLanePresets"}, {"value", Json::array()}});
	f.app.call("editor.set",
		{{"editor", "window"},
			{"lanes", {{{"type", "velocity"}}, {{"type", "pitchBend"}}, {{"type", "controller"}, {"number", 11}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-type").size() == 3; }));
	f.choose("#controller-lane-setup", "#controller-setup-menu menuitem[lane-action=addPreset]");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#lane-preset-name").empty(); }));
	CHECK(f.elements("#lane-preset-name").at(0).at("attributes").value("title", "") == "Name");
	f.app.ui().text(f.window, "Expressive");
	f.app.ui().key(f.window, "Enter");
	const auto presets = [&] { return f.app.call("settings.get", {{"key", "ui.controllerLanePresets"}}).at("value"); };
	REQUIRE(f.app.waitUntil([&] { return presets().size() == 1; }));
	CHECK(presets().at(0).at("name") == "Expressive");
	CHECK(presets().at(0).at("lanes").size() == 3);

	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "velocity"}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-type").size() == 1; }));
	f.choose("#controller-lane-setup", "#controller-setup-menu menuitem[lane-preset=Expressive]");
	REQUIRE(f.app.waitUntil([&] { return f.lanes().size() == 3; }));
	CHECK(f.lanes()[2] == Json{{"type", "controller"}, {"number", 11}});

	// Organize Presets (#737, p. 1166) renames the first preset and deletes the second.
	const Json expressive = presets().at(0);
	f.app.call("settings.set",
		{{"key", "ui.controllerLanePresets"},
			{"value", Json::array({expressive, {{"name", "Plain"}, {"lanes", {{{"type", "velocity"}}}}}})}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#controller-setup-menu menuitem[lane-preset=Plain]").empty(); }));
	f.choose("#controller-lane-setup", "#controller-setup-menu menuitem[lane-action=organizePresets]");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#zoom-presets-list .preset").size() == 2; }));
	f.click(of("#zoom-presets-list .preset input"));
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "Soft");
	f.click(of("#zoom-presets-list .preset[index=\"1\"] button"));
	f.click(of("#zoom-presets-dialog button[result=ok]"));
	REQUIRE(f.app.waitUntil([&] { return presets().size() == 1; }));
	CHECK(presets().at(0).at("name") == "Soft");
	CHECK(presets().at(0).at("lanes") == expressive.at("lanes"));

	// A preset renamed to the name of another that is kept keeps its old name: the setup menu finds presets by name.
	f.app.call("settings.set",
		{{"key", "ui.controllerLanePresets"},
			{"value",
				Json::array({presets().at(0), {{"name", "Plain"}, {"lanes", {{{"type", "velocity"}}}}},
					{{"name", "Other"}, {"lanes", {{{"type", "velocity"}}}}}})}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#controller-setup-menu menuitem[lane-preset=Other]").empty(); }));
	f.choose("#controller-lane-setup", "#controller-setup-menu menuitem[lane-action=organizePresets]");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#zoom-presets-list .preset").size() == 3; }));
	f.click(of("#zoom-presets-list .preset[index=\"1\"] input"));
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "Soft");
	f.click(of("#zoom-presets-list .preset[index=\"2\"] input"));
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "Third");
	f.click(of("#zoom-presets-dialog button[result=ok]"));
	REQUIRE(f.app.waitUntil([&] { return presets().size() == 3 && presets().at(2).at("name") == "Third"; }));
	CHECK(presets().at(0).at("name") == "Soft");
	CHECK(presets().at(1).at("name") == "Plain");
}

TEST_CASE("the setup menu sets Type of New Controller Events", "[ui]")
{
	// #737, reference manual p. 1159: the Controller Lane Setup menu's setting.
	Fixture f;
	f.app.call("settings.set", {{"key", "midi.newControllerEvents"}, {"value", "step"}});
	f.click(of("#controller-lane-setup"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#controller-setup-menu menuitem[lane-action=addPreset]"); }));
	f.app.ui().move(f.window, {"#controller-setup-menu menuitem[lane-curve-menu=\"1\"]", 0, std::nullopt});
	const std::string ramp = "#controller-setup-menu menuitem[lane-curve=\"ramp\"]";
	REQUIRE(f.app.waitUntil([&] { return f.visible(ramp); }));
	f.click(of(ramp));
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.call("settings.get", {{"key", "midi.newControllerEvents"}}).at("value") == "ramp"; }));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json items = f.elements(ramp);
			return !items.empty() && items.at(0).at("attributes").contains("checked");
		}));
	const std::string step = "#controller-setup-menu menuitem[lane-curve=\"step\"]";
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json items = f.elements(step);
			return !items.empty() && !items.at(0).at("attributes").contains("checked");
		}));
}

TEST_CASE("a ramp between controller events draws its line on the lane", "[ui]")
{
	// #737, reference manual pp. 1181-1182: a ramp event gets a line from the event before it, rotated to its slope.
	Fixture f;
	const Json events = Json::array({{{"position", 0}, {"type", "controller"}, {"number", 7}, {"value", 0.0}},
		{{"position", g_quarter}, {"type", "controller"}, {"number", 7}, {"value", 1.0}, {"curve", "ramp"}},
		{{"position", 2 * g_quarter}, {"type", "controller"}, {"number", 7}, {"value", 0.5}}});
	f.app.call("controller.add", {{"part", f.part}, {"controllers", events}});
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 7}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-area .controller-step").size() == 3; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-area .controller-ramp").size() == 1; }));
	const uint64_t id = f.controllers().at(1).at("id").get<uint64_t>();
	const auto line = [&]
	{
		const Json found = f.elements(".controller-lane-area .controller-ramp");
		return found.empty() ? Json() : found.at(0);
	};
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json shown = line();
			return !shown.is_null() && shown.at("attributes").at("controller") == std::to_string(id);
		}));
	// The last event is a step: it has no line.
	CHECK(f.elements(".controller-lane-area .controller-ramp").size() == 1);
}

TEST_CASE("controller lanes that are gone before the presets' answer comes leave the answer alone", "[ui]")
{
	Fixture f;
	f.app.call("settings.set",
		{{"key", "ui.controllerLanePresets"},
			{"value", Json::parse(R"([{"name": "Expressive", "lanes": [{"type": "pitchBend"}]}])")}});
	// All in one step: the list editor, the key editor with new lanes, which ask for the presets, and the list editor
	// again, which takes the lanes away before the answer is handed on.
	for (const char* content : {"list", "key", "list"})
		f.app.call("editor.set", {{"editor", "window"}, {"content", content}});
	REQUIRE(f.app.waitUntil(
		[&] { return !f.elements(".list-editor").empty() && f.elements(".controller-lane-area").empty(); }));
	f.app.waitUntil([] { return false; }, std::chrono::milliseconds(300)); // time for the answers to be handed on
	f.app.call("editor.set", {{"editor", "window"}, {"content", "key"}});
	CHECK(f.app.waitUntil([&] { return f.elements(".controller-lane-area").size() == 1; }));
}

TEST_CASE("controller events drawn on a lane play back", "[ui]")
{
	Fixture f;
	f.app.call("audio.setDevice", {{"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 1}});
	f.app.call("channel.set",
		{{"channel", f.app.call("project.get").at("tracks").at(0).at("channel")}, {"instrument", "testSynth"}});
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 7}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-type").at(0).at("text") == "Volume (CC 7)"; }));
	f.tool("draw");
	f.click(f.at(0, 0.5, 1.0));
	f.click(f.at(0, 2.5, 0.0));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 2; }));
	f.app.call("midi.capture", {{"start", true}});
	f.app.call("transport.play");
	f.app.call("audio.render", {{"frames", 13000}}); // an eighth is 12000 frames at 120 BPM
	std::vector<int> volumes;
	const Json captured = f.app.call("midi.capture");
	for (const Json& message : captured.at("captured"))
	{
		const auto bytes = message.at("bytes").get<std::vector<int>>();
		if ((bytes[0] & 0xF0) == 0xB0 && bytes[1] == 7)
			volumes.push_back(bytes[2]);
	}
	CHECK(volumes == std::vector<int>{127, 0});
	f.app.call("transport.stop");
}

TEST_CASE(
	"a poly pressure lane takes the pitch of the first selected note, a program change lane draws programs", "[ui]")
{
	Fixture f;
	const uint64_t low = f.add({0}).at(0);
	const Json added = f.app.call("note.add",
		{{"part", f.part},
			{"notes", {{{"position", g_quarter}, {"length", g_sixteenth}, {"pitch", 64}, {"velocity", 0.5}}}}});
	const uint64_t high = added.at("notes").at(0).at("id").get<uint64_t>();
	f.app.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", high}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.selected").size() == 1; }));
	f.choose("#controller-lane-create", R"(#controller-create-menu menuitem[lane-type="polyPressure"])");
	REQUIRE(f.app.waitUntil([&] { return f.lanes().size() == 2; }));
	CHECK(f.lanes()[1] == Json{{"type", "polyPressure"}, {"number", 64}});
	// Its events are poly pressure of that pitch.
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1)).size() == 1; }));
	f.tool("draw");
	f.click(f.at(1, 4.5, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 1; }));
	CHECK(f.controllers()[0].at("type") == "polyPressure");
	CHECK(f.controllers()[0].at("number") == 64);
	CHECK(f.controllers()[0].at("value").get<double>() == Approx(0.5).margin(0.03));
	// With two notes selected, the first one's pitch, not the other one's, nor 60, which a lane takes without a
	// selected note (#864).
	f.app.call("editor.set",
		{{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", high}}, {{"part", f.part}, {"note", low}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.selected").size() == 2; }));
	f.choose("#controller-lane-create", R"(#controller-create-menu menuitem[lane-type="polyPressure"])");
	REQUIRE(f.app.waitUntil([&] { return f.lanes().size() == 3; }));
	CHECK(f.lanes()[2] == Json{{"type", "polyPressure"}, {"number", 64}});

	// On a program change lane the value is the program, 0 at the bottom, 127 at the top.
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "program"}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-type").at(0).at("text") == "Program Change"; }));
	const auto programs = [&]
	{
		std::vector<int> found;
		for (const Json& each : f.controllers())
			if (each.at("type") == "program")
				found.push_back(each.at("number").get<int>());
		return found;
	};
	f.click(f.at(0, 8.5, 1.0));
	REQUIRE(f.app.waitUntil([&] { return programs().size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 1; }));
	f.click(f.at(0, 12.5, 0.5));
	REQUIRE(f.app.waitUntil([&] { return programs().size() == 2; }));
	CHECK(programs()[0] >= 124);
	CHECK(std::abs(programs()[1] - 64) <= 2);
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 2; }));
}

TEST_CASE("a press on a lane's top pixel row reaches the lane, not the note display above it, at any UI scale", "[ui]")
{
	// The pixel where the display ends and the lane begins belongs to the element that covers its centre (#864).
	const double scale = GENERATE(1.0, 1.1, 1.25, 1.3, 1.5, 1.75, 2.0);
	CAPTURE(scale);
	Fixture f;
	// High enough for a lane beside the toolbars, the ruler and the note display at the largest scale.
	f.growWindow();
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "program"}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-type").at(0).at("text") == "Program Change"; }));
	const double width = f.box(Fixture::area(0)).at("width").get<double>();
	f.app.call("settings.set", {{"key", "ui.scale"}, {"value", scale}});
	// A scale that doesn't change the layout, 1, has nothing to wait for.
	if (scale != 1.0)
		REQUIRE(f.app.waitUntil([&] { return f.box(Fixture::area(0)).at("width").get<double>() != width; }));
	f.tool("draw");
	f.click(f.at(0, 8.5, 1.0));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 1; }));
	CHECK(f.controllers()[0].at("type") == "program");
	CHECK(f.controllers()[0].at("number").get<int>() >= 124);
}

TEST_CASE("a poly pressure lane's pitch menu, the topmost one following the selected note, Ctrl+Alt editing its events",
	"[ui]")
{
	// Reference manual pp. 1179-1180.
	Fixture f;
	f.add({0});
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "polyPressure"}, {"number", 62}, {"value", 0.25}},
					{{"position", g_quarter}, {"type", "polyPressure"}, {"number", 67}, {"value", 0.25}},
					{{"position", 2 * g_quarter}, {"type", "polyPressure"}, {"number", 67}, {"value", 0.25}}}}});
	f.app.call("editor.set",
		{{"editor", "window"},
			{"lanes",
				{{{"type", "velocity"}}, {{"type", "polyPressure"}, {"number", 60}},
					{{"type", "polyPressure"}, {"number", 60}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".poly-pressure-pitch").size() == 2; }));
	CHECK(f.elements(".poly-pressure-pitch").at(1).at("text") == engine::midi::pitchName(60));
	// The menu beside the pitch lists the pitches with poly pressure events, and those of the lanes.
	const auto pitches = [&]
	{
		std::vector<std::string> found;
		for (const Json& item : f.elements("#controller-pitch-menu menuitem"))
			found.push_back(item.at("attributes").at("lane-pitch").get<std::string>());
		return found;
	};
	REQUIRE(f.app.waitUntil([&] { return pitches() == std::vector<std::string>{"60", "62", "67"}; }));
	f.choose(R"(.poly-pressure-pitch[lane-menu="2"])", R"(#controller-pitch-menu menuitem[lane-pitch="67"])");
	REQUIRE(f.app.waitUntil([&] { return f.lanes()[2].at("number") == 67; }));
	CHECK(f.lanes()[1].at("number") == 60);
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(2) + " .controller-step").size() == 2; }));

	// A selected note sets the pitch of the topmost poly pressure lane only.
	const Json added = f.app.call("note.add",
		{{"part", f.part},
			{"notes", {{{"position", g_quarter}, {"length", g_sixteenth}, {"pitch", 64}, {"velocity", 0.5}}}}});
	f.app.call("editor.set",
		{{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", added.at("notes").at(0).at("id")}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.lanes()[1].at("number") == 64; }));
	CHECK(f.lanes()[2].at("number") == 67);

	// The draw tool with Ctrl+Alt (Cmd+Opt) edits the values of the lane's events where it paints, adding none.
	f.tool("draw");
	const size_t before = f.steps();
	f.app.ui().drag(f.window, f.at(2, 2, 0.75), f.at(2, 10, 0.75), {"ctrl", "alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps() == before + 1; }));
	const std::vector<Json> events = f.controllers();
	REQUIRE(events.size() == 3);
	CHECK(events[0].at("value").get<double>() == Approx(0.25)); // another pitch's
	CHECK(events[1].at("value").get<double>() == Approx(0.75).margin(0.03));
	CHECK(events[2].at("value").get<double>() == Approx(0.75).margin(0.03));
}

TEST_CASE("a poly pressure lane takes the pitch of the first selected note when two notes are selected", "[ui]")
{
	// #864: the note listed first in the selection sets the pitch, not the lowest, the highest or the last one.
	Fixture f;
	f.add({0});
	const auto addNote = [&](int sixteenths, int pitch)
	{
		return f.app
			.call("note.add",
				{{"part", f.part},
					{"notes",
						{{{"position", sixteenths * g_sixteenth}, {"length", g_sixteenth}, {"pitch", pitch},
							{"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id");
	};
	const Json high = addNote(4, 67);
	const Json low = addNote(8, 64);
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-bar").size() == 3; }));
	f.app.call("editor.set",
		{{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", high}}, {{"part", f.part}, {"note", low}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-bar.selected").size() == 2; }));

	// A lane added from the menu shows the first selected note's pitch.
	f.choose("#controller-lane-create", R"(#controller-create-menu menuitem[lane-type="polyPressure"])");
	REQUIRE(f.app.waitUntil([&] { return f.lanes().size() == 2; }));
	CHECK(f.lanes()[1].at("number") == 67);

	// The same selection the other way round sets the existing lane to the other pitch.
	f.app.call("editor.set",
		{{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", low}}, {{"part", f.part}, {"note", high}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.lanes()[1].at("number") == 64; }));
}

TEST_CASE("Ctrl and the draw tool paint controller events only where the mouse went", "[ui]")
{
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	REQUIRE(
		f.app.waitUntil([&] { return f.elements(".controller-lane-type").at(0).at("text") == "Modulation (CC 1)"; }));
	f.tool("draw");
	// Without Ctrl an event every length quantize step, a sixteenth: three from the first sixteenth to the third.
	f.drag(f.at(0, 0.5, 0.5), f.at(0, 2.5, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 3; }));
	// The lanes show them, so that the next paint replaces them.
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 3; }));
	// With Ctrl one where the mouse was pressed and one at each of the drag's moves, off the grid, more than the two
	// steps there; those there go, the one at the start stays.
	f.app.ui().drag(f.window, f.at(0, 0.5, 0.25), f.at(0, 2.5, 0.25), {"ctrl"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() > 4; }));
	const std::vector<Json> events = f.controllers();
	CHECK(events[0].at("position") == 0);
	CHECK(events[0].at("value").get<double>() == Approx(0.5).margin(0.03));
	CHECK(events[1].at("position").get<int64_t>() % g_sixteenth != 0);
	for (size_t i = 1; i < events.size(); ++i)
		CHECK(events[i].at("value").get<double>() == Approx(0.25).margin(0.03));
}

TEST_CASE("with the editor's Snap off the lanes' tools are free, and Ctrl snaps them", "[ui]")
{
	// Reference manual pp. 1186, 1213 (#2898).
	Fixture f;
	f.app.call("settings.set", {{"key", "midi.newControllerEvents"}, {"value", "step"}});
	f.app.call(
		"editor.set", {{"editor", "window"}, {"snap", false}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	REQUIRE(
		f.app.waitUntil([&] { return f.elements(".controller-lane-type").at(0).at("text") == "Modulation (CC 1)"; }));
	f.settle();
	const auto onGrid = [&f]
	{
		const std::vector<Json> events = f.controllers();
		return std::all_of(events.begin(), events.end(),
			[](const Json& each) { return each.at("position").get<int64_t>() % g_sixteenth == 0; });
	};
	const auto undo = [&f]
	{
		f.app.call("history.undo");
		REQUIRE(f.controllers().empty());
		f.settle();
	};
	f.tool("draw");
	f.drag(f.at(0, 0.5, 0.5), f.at(0, 2.5, 0.5));
	REQUIRE(f.app.waitUntil([&] { return !f.controllers().empty(); }));
	CHECK(f.controllers().front().at("position").get<int64_t>() > g_sixteenth / 4);
	CHECK(!onGrid());
	undo();
	f.app.ui().drag(f.window, f.at(0, 0.5, 0.5), f.at(0, 2.5, 0.5), {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 3; }));
	CHECK(onGrid());
	undo();
	f.tool("line");
	f.drag(f.at(0, 1.4, 0.0), f.at(0, 8.4, 1.0));
	REQUIRE(f.app.waitUntil([&] { return !f.controllers().empty(); }));
	CHECK(std::abs(f.controllers().front().at("position").get<double>() - (1.4 * g_sixteenth)) < g_sixteenth / 8.0);
	undo();

	// The selection rectangle encloses only what it covers; snapped, its left edge goes to the event at 4.
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 4 * g_sixteenth}, {"number", 1}, {"value", 0.5}},
					{{"position", 6 * g_sixteenth}, {"number", 1}, {"value", 0.5}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.shows(0); }));
	// Both the engine's view and the lane, which a click adds to.
	const auto selects = [&f](const std::vector<uint64_t>& ids)
	{
		return f.app.waitUntil(
			[&]
			{
				std::vector<uint64_t> selected;
				const Json view = f.view();
				for (const Json& each : view.at("controllerSelection"))
					selected.push_back(each.at("controller").get<uint64_t>());
				std::vector<uint64_t> shown;
				for (const Json& step : f.elements(Fixture::area(0) + " .controller-step.selected"))
					shown.push_back(std::stoull(step.at("attributes").at("controller").get<std::string>()));
				std::sort(selected.begin(), selected.end());
				std::sort(shown.begin(), shown.end());
				return selected == ids && shown == ids;
			});
	};
	const uint64_t first = added.at("controllers").at(0).at("id").get<uint64_t>();
	const uint64_t second = added.at("controllers").at(1).at("id").get<uint64_t>();
	f.tool("objectSelection");
	f.drag(f.at(0, 4.4, 0.9), f.at(0, 8.4, 0.1));
	CHECK(selects({second}));
	f.click(f.at(0, 2.5, 0.9));
	CHECK(selects({}));
	// Ctrl still adds to the selection, and a plain click still doesn't.
	f.click(f.at(0, 4.5, 0.25));
	CHECK(selects({first}));
	f.click(f.at(0, 6.5, 0.25));
	CHECK(selects({second}));
	f.click(f.at(0, 4.5, 0.25), {"ctrl"});
	CHECK(selects({first, second}));
}

TEST_CASE("Remove Preset removes a controller lane preset", "[ui]")
{
	Fixture f;
	f.app.call("settings.set",
		{{"key", "ui.controllerLanePresets"},
			{"value", Json::parse(R"([{"name": "Expressive", "lanes": [{"type": "pitchBend"}]},
				{"name": "Plain", "lanes": [{"type": "velocity"}]}])")}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#controller-remove-preset").empty(); }));
	f.click(of("#controller-lane-setup"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#controller-remove-preset"); }));
	f.app.ui().move(f.window, of("#controller-remove-preset"));
	f.app.shell().step(std::chrono::milliseconds(0));
	const std::string expressive = "#controller-setup-menu menuitem[remove-preset=Expressive]";
	REQUIRE(f.app.waitUntil([&] { return f.visible(expressive); }));
	f.click(of(expressive));
	const auto presets = [&] { return f.app.call("settings.get", {{"key", "ui.controllerLanePresets"}}).at("value"); };
	REQUIRE(f.app.waitUntil([&] { return presets().size() == 1; }));
	CHECK(presets().at(0).at("name") == "Plain");
	// The menu lists what's left.
	REQUIRE(
		f.app.waitUntil([&] { return f.elements("#controller-setup-menu menuitem[lane-preset=Expressive]").empty(); }));
	CHECK(f.elements("#controller-setup-menu menuitem[lane-preset=Plain]").size() == 1);
}

TEST_CASE("Apply and Reset MIDI Velocity Variance change the notes of every part as one undo step", "[ui]")
{
	Fixture f;
	const std::vector<uint64_t> ids = f.add({0, 4});
	const uint64_t second = f.app.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}})
								.at("part")
								.at("id")
								.get<uint64_t>();
	const uint64_t third =
		f.app
			.call("note.add",
				{{"part", second},
					{"notes", {{{"position", 0}, {"length", g_sixteenth}, {"pitch", 60}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.app.call("note.set",
		{{"part", f.part},
			{"notes", {{{"id", ids[0]}, {"velocityVariance", 0.5}}, {{"id", ids[1]}, {"velocityVariance", 0.5}}}}});
	f.app.call("note.set", {{"part", second}, {"notes", {{{"id", third}, {"velocityVariance", 0.5}}}}});
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {f.part, second}}});
	f.app.call(
		"editor.set", {{"editor", "window"}, {"lanes", {{{"type", "velocity"}}, {{"type", "velocityVariance"}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1) + " .controller-bar").size() == 3; }));
	// The notes of both parts that have a velocity variance, and their velocities.
	const auto varied = [&]
	{
		size_t count = 0;
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("midiParts"))
			for (const Json& note : each.at("notes"))
				count += note.contains("velocityVariance") ? 1 : 0;
		return count;
	};
	const auto velocities = [&]
	{
		std::vector<double> found;
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("midiParts"))
			for (const Json& note : each.at("notes"))
				found.push_back(note.at("velocity").get<double>());
		return found;
	};
	REQUIRE(varied() == 3);

	// Apply gives the notes of both parts the velocity they play with, in one history.transaction: one undo step,
	// named as the lone note.apply over one part is (#2106).
	const size_t applying = f.steps();
	f.choose(R"(.controller-lane-type[lane-menu="1"])", "#controller-lane-menu menuitem[lane-action=applyVariance]");
	f.expectStep(applying, "Apply note modifiers");
	REQUIRE(f.app.waitUntil([&] { return varied() == 0; }));
	for (const double velocity : velocities())
		CHECK(velocity >= 0.5 - 1e-4);
	const std::vector<double> applied = velocities();
	CHECK(*std::max_element(applied.begin(), applied.end()) > 0.51); // varied up, not only reset
	f.app.call("history.undo");
	CHECK(varied() == 3);
	for (const double velocity : velocities())
		CHECK(velocity == Approx(0.5).margin(1e-4));

	// Reset sets the variance back to 0 and keeps the velocities, also one undo step.
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1) + " .controller-bar").size() == 3; }));
	const size_t resetting = f.app.call("history.get").at("position").get<size_t>(); // the undone step goes
	f.choose(R"(.controller-lane-type[lane-menu="1"])", "#controller-lane-menu menuitem[lane-action=resetVariance]");
	f.expectStep(resetting, "Change notes");
	REQUIRE(f.app.waitUntil([&] { return varied() == 0; }));
	for (const double velocity : velocities())
		CHECK(velocity == Approx(0.5).margin(1e-4));
	f.app.call("history.undo");
	CHECK(varied() == 3);
}

TEST_CASE("the line tool and painting replace the events of every channel and keep the lane's channel", "[ui]")
{
	Fixture f;
	const auto event = [](int64_t position, int channel)
	{ return Json{{"position", position}, {"number", 1}, {"value", 0.5}, {"channel", channel}}; };
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{event(0, 2), event(2 * g_sixteenth, 2), event(4 * g_sixteenth, 2), event(6 * g_sixteenth, 3),
					event(12 * g_sixteenth, 2)}}});
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 5; }));
	const auto channels = [&]
	{
		std::vector<int> found;
		for (const Json& each : f.controllers())
			found.push_back(each.at("channel").get<int>());
		return found;
	};

	// A line over the first half bar: an event every sixteenth on the channel of the events there, and none of
	// another channel left in between.
	f.tool("line");
	f.drag(f.at(0, 0, 0.0), f.at(0, 8, 1.0));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 10; }));
	CHECK(channels() == std::vector<int>(10, 2));
	CHECK(f.controllers()[4].at("value").get<double>() == Approx(0.5).margin(0.03));
	// One undo step brings the events back.
	f.app.call("history.undo");
	CHECK(channels() == std::vector<int>({2, 2, 2, 3, 2}));

	// Painting where the lane has no events takes the channel of its first event in the part.
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 5; }));
	f.tool("draw");
	f.click(f.at(0, 14.5, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 6; }));
	CHECK(f.controllers().back().at("channel") == 2);
	CHECK(f.controllers().back().at("position") == 14 * g_sixteenth);
}

TEST_CASE("a drag on a lane released outside the lanes ends there, and one whose mouseup never came at the next press",
	"[ui]")
{
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	f.app.call("controller.add",
		{{"part", f.part}, {"controllers", {{{"position", 4 * g_sixteenth}, {"number", 1}, {"value", 0.25}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 1; }));
	const auto value = [&] { return f.controllers().at(0).at("value").get<double>(); };
	// Waits until the lanes' commands so far have arrived: a lane added from the menu comes after them.
	size_t lanes = 1;
	const auto settle = [&]
	{
		f.choose("#controller-lane-create", R"(#controller-create-menu menuitem[lane-type="pitchBend"])");
		++lanes;
		REQUIRE(f.app.waitUntil([&] { return f.lanes().size() == lanes; }));
	};

	// A value drag released above the lanes, over the window's toolbar, sets the value there: the top.
	f.drag(f.at(0, 4.5, 0.1), f.spare());
	REQUIRE(f.app.waitUntil([&] { return value() > 0.95; }));
	const size_t before = f.steps();
	// It has ended: a press outside the lanes and a release over them change nothing.
	f.drag(f.spare(), f.at(0, 4.5, 0.5));
	settle();
	CHECK(value() > 0.95);
	CHECK(f.steps() == before);

	// A paint whose mouseup never came (released outside the window) ends without its effect at the next press.
	f.tool("draw");
	f.app.ui().press(f.window, f.at(0, 10.5, 0.5), ui::MouseButton::Left);
	f.app.ui().press(f.window, f.spare(), ui::MouseButton::Left);
	f.app.ui().release(f.window, f.spare(), ui::MouseButton::Left);
	settle();
	CHECK(f.controllers().size() == 1);
	CHECK(f.steps() == before);
	// The draw tool paints again after it.
	f.click(f.at(0, 10.5, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 2; }));
}

TEST_CASE("a drag on a lane released over another document of the window ends there, and a press there ends one "
		  "whose mouseup never came",
	"[ui]")
{
	// #864: a floating panel is a document of its own in the window's context. The lanes hear the mouseup and the
	// press that ends a gesture in every document of the window, not only in their own.
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	f.app.call("controller.add",
		{{"part", f.part}, {"controllers", {{{"position", 4 * g_sixteenth}, {"number", 1}, {"value", 0.25}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 1; }));
	const auto value = [&] { return f.controllers().at(0).at("value").get<double>(); };
	// A panel over the toolbar's spare space, above the lanes, and above the editor's document, which a press brings to
	// the front.
	const ui::Point spare = f.spare().point.value_or(ui::Point{});
	ui::Window* window = f.window ? f.app.shell().find(*f.window) : nullptr;
	REQUIRE(window != nullptr);
	Rml::ElementDocument* panel = window->context().LoadDocumentFromMemory(
		"<rml><head><style>body { position: absolute; left: " + std::to_string(spare.x - 20) +
		"px; top: " + std::to_string(spare.y - 8) +
		"px; width: 40px; height: 16px; z-index: 100; }</style></head>"
		"<body id=\"floating-panel\"/></rml>");
	REQUIRE(panel != nullptr);
	panel->Show();
	f.app.shell().step(std::chrono::milliseconds(0));
	const ui::Target over{"", 0, spare};
	REQUIRE(f.app.ui().move(f.window, over).at("element").at("id") == "floating-panel");
	size_t lanes = 1;
	const auto settle =
		[&] // until the lanes' commands so far have arrived: a lane added from the menu comes after them
	{
		f.choose("#controller-lane-create", R"(#controller-create-menu menuitem[lane-type="pitchBend"])");
		++lanes;
		REQUIRE(f.app.waitUntil([&] { return f.lanes().size() == lanes; }));
	};

	// A value drag released over the panel sets the value there, the top, and ends.
	f.drag(f.at(0, 4.5, 0.1), over);
	REQUIRE(f.app.waitUntil([&] { return value() > 0.95; }));
	const size_t before = f.steps();
	f.drag(over, f.at(0, 4.5, 0.5));
	settle();
	CHECK(value() > 0.95);
	CHECK(f.steps() == before);

	// A paint whose mouseup never came ends without its effect at a press over the panel, whose release over the
	// lanes then paints nothing either.
	f.tool("draw");
	f.app.ui().press(f.window, f.at(0, 10.5, 0.5), ui::MouseButton::Left);
	f.app.ui().press(f.window, over, ui::MouseButton::Left);
	f.app.ui().release(f.window, f.at(0, 12.5, 0.5), ui::MouseButton::Left);
	settle();
	CHECK(f.controllers().size() == 1);
	CHECK(f.steps() == before);
	window->context().UnloadDocument(panel);
}

TEST_CASE("only the left button ends a gesture on a lane", "[ui]")
{
	// #864: a right release and press while a value drag goes on neither end nor cancel it; the left release edits.
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	f.app.call("controller.add",
		{{"part", f.part}, {"controllers", {{{"position", 4 * g_sixteenth}, {"number", 1}, {"value", 0.25}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 1; }));
	const auto value = [&] { return f.controllers().at(0).at("value").get<double>(); };
	const size_t before = f.steps();
	f.app.ui().press(f.window, f.at(0, 4.5, 0.1), ui::MouseButton::Left);
	f.app.ui().move(f.window, f.at(0, 4.5, 0.3));
	// A right release over the lanes and a right press over the toolbar on the way: no edit.
	f.app.ui().release(f.window, f.at(0, 4.5, 0.6), ui::MouseButton::Right);
	f.app.ui().press(f.window, f.spare(), ui::MouseButton::Right);
	f.app.call("engine.version");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(value() == Approx(0.25).margin(1e-6));
	CHECK(f.steps() == before);
	// The left release ends the drag with its effect: the value goes up by as much as the mouse went.
	f.app.ui().release(f.window, f.at(0, 4.5, 0.6), ui::MouseButton::Left);
	REQUIRE(f.app.waitUntil([&] { return value() > 0.7; }));
	CHECK(value() == Approx(0.75).margin(0.03));
	CHECK(f.steps() == before + 1);
}

TEST_CASE("the line tool released outside the lanes draws to where it went up, within the part", "[ui]")
{
	// #864: released left of the lane area, before the part's start, the line starts at the part's first tick;
	// released above the lanes, over the toolbar past the part's end, it ends at the top value at the part's end.
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	REQUIRE(
		f.app.waitUntil([&] { return f.elements(".controller-lane-type").at(0).at("text") == "Modulation (CC 1)"; }));
	f.tool("line");
	const Json header = f.box(".controller-lane-header");
	const ui::Target left{"", 0,
		ui::Point{static_cast<int>(std::lround(header.at("x").get<double>() + (header.at("width").get<double>() / 2))),
			f.at(0, 0, 0.0).point.value_or(ui::Point{}).y}};
	f.drag(f.at(0, 8, 1.0), left);
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 9; })); // every sixteenth from 0 to 8
	CHECK(f.controllers().front().at("position") == 0);
	CHECK(f.controllers().front().at("value").get<double>() == Approx(0.0).margin(0.03));
	CHECK(f.controllers().at(4).at("value").get<double>() == Approx(0.5).margin(0.05));
	CHECK(f.controllers().back().at("position") == 8 * g_sixteenth);
	CHECK(f.controllers().back().at("value").get<double>() == Approx(1.0).margin(0.03));
	REQUIRE(f.app.waitUntil([&] { return f.shows(0); }));

	// From the bottom at 12 sixteenths to the toolbar, right of the part's end: it replaces nothing before 12 and
	// ends at the part's last tick, at the top.
	const Json area = f.box(Fixture::area(0));
	const ui::Target above{"", 0,
		ui::Point{static_cast<int>(std::lround(area.at("x").get<double>() + area.at("width").get<double>() + 4)),
			f.spare().point.value_or(ui::Point{}).y}};
	f.drag(f.at(0, 12, 0.0), above);
	REQUIRE(f.app.waitUntil([&] { return f.controllers().back().at("position") > 12 * g_sixteenth; }));
	const std::vector<Json> events = f.controllers();
	REQUIRE(events.size() > 10);
	CHECK(events.at(8).at("position") == 8 * g_sixteenth);
	CHECK(events.at(9).at("position") == 12 * g_sixteenth);
	CHECK(events.at(9).at("value").get<double>() == Approx(0.0).margin(0.03));
	CHECK(events.back().at("position").get<int64_t>() <= g_bar - 1);
	CHECK(events.back().at("position").get<int64_t>() >= 15 * g_sixteenth);
	CHECK(events.back().at("value").get<double>() == Approx(1.0).margin(0.03));
}

TEST_CASE("a value drag on a selected bar changes the selected notes of every part in one undo step", "[ui]")
{
	// #864: finishValue sends one history.transaction for the selected values of several parts.
	Fixture f;
	const std::vector<uint64_t> ids = f.add({0, 4});
	const uint64_t second = f.app.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}})
								.at("part")
								.at("id")
								.get<uint64_t>();
	const uint64_t third =
		f.app
			.call("note.add",
				{{"part", second},
					{"notes", {{{"position", 0}, {"length", g_sixteenth}, {"pitch", 60}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	f.app.call("editor.open", {{"editor", "window"}, {"parts", {f.part, second}}});
	f.app.call("editor.set",
		{{"editor", "window"},
			{"selection", {{{"part", f.part}, {"note", ids[0]}}, {{"part", second}, {"note", third}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-bar").size() == 3; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-bar.selected").size() == 2; }));
	const auto velocity = [&](uint64_t part, uint64_t id)
	{
		const Json project = f.app.call("project.get"); // kept: a range-for keeps no temporary it reaches into
		for (const Json& each : project.at("midiParts"))
			if (each.at("id") == part)
				for (const Json& note : each.at("notes"))
					if (note.at("id") == id)
						return note.at("velocity").get<double>();
		return -1.0;
	};
	const size_t before = f.steps();
	// A drag up from the middle of the first note's bar.
	const Json bar = f.box(Fixture::area(0) + " .controller-bar[note=\"" + std::to_string(ids[0]) + "\"]");
	const Json lane = f.box(Fixture::area(0));
	const auto y = [&lane](double value)
	{
		return static_cast<int>(
			std::lround(lane.at("y").get<double>() + ((1.0 - value) * (lane.at("height").get<double>() - 1.0))));
	};
	const int x = static_cast<int>(std::lround(bar.at("x").get<double>() + 1));
	f.drag({"", 0, ui::Point{x, y(0.5)}}, {"", 0, ui::Point{x, y(0.75)}});
	REQUIRE(f.app.waitUntil([&] { return velocity(second, third) > 0.7; }));
	CHECK(velocity(f.part, ids[0]) == Approx(0.75).margin(0.03));
	CHECK(velocity(second, third) == Approx(0.75).margin(0.03));
	CHECK(velocity(f.part, ids[1]) == Approx(0.5).margin(1e-4));
	CHECK(f.steps() == before + 1);
	f.app.call("history.undo");
	CHECK(velocity(f.part, ids[0]) == Approx(0.5).margin(1e-4));
	CHECK(velocity(second, third) == Approx(0.5).margin(1e-4));
}

TEST_CASE("a paint on a controller lane goes into the part where it was pressed, wherever it is released", "[ui]")
{
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	REQUIRE(
		f.app.waitUntil([&] { return f.elements(".controller-lane-type").at(0).at("text") == "Modulation (CC 1)"; }));
	f.tool("draw");
	// Pressed at 4.5 sixteenths and released left of the lane area, over the lane's header, before the part's start:
	// an event every length quantize step, a sixteenth, from the part's start to the pressed one.
	const Json header = f.box(".controller-lane-header");
	const ui::Target left{"", 0,
		ui::Point{static_cast<int>(std::lround(header.at("x").get<double>() + (header.at("width").get<double>() / 2))),
			f.at(0, 4.5, 0.5).point.value_or(ui::Point{}).y}};
	f.drag(f.at(0, 4.5, 0.5), left);
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 5; }));
	for (size_t i = 0; i < 5; ++i)
		CHECK(f.controllers()[i].at("position") == static_cast<int64_t>(i) * g_sixteenth);
}

TEST_CASE("a controller step that another event now starts with loses its width", "[ui]")
{
	// #1580: the lanes keep their elements while their RML is the same, so a width the step no longer has must go.
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 2 * g_sixteenth}, {"number", 1}, {"value", 0.5}},
					{{"position", 4 * g_sixteenth}, {"number", 1}, {"value", 0.25}}}}});
	const std::string first = Fixture::area(0) + " .controller-step[controller=\"" +
		std::to_string(added.at("controllers").at(0).at("id").get<uint64_t>()) + "\"]";
	const double width = f.box(Fixture::area(0)).at("width").get<double>();
	REQUIRE(f.app.waitUntil([&] { return f.shows(0); }));
	REQUIRE(f.app.waitUntil([&] { return std::abs(f.box(first).at("width").get<double>() - (width / 8.0)) <= 2.0; }));
	f.app.call("controller.set",
		{{"part", f.part},
			{"controllers", {{{"id", added.at("controllers").at(1).at("id")}, {"position", 2 * g_sixteenth}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.box(first).at("width").get<double>() < width / 16.0; }));
}

TEST_CASE("the object selection tool shows a pointing hand over pitchbend events", "[ui]")
{
	Fixture f;
	f.app.call("editor.set",
		{{"editor", "window"}, {"lanes", {{{"type", "pitchBend"}}, {{"type", "controller"}, {"number", 1}}}}});
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 4 * g_sixteenth}, {"type", "pitchBend"}, {"value", 0.9}},
					{{"position", 4 * g_sixteenth}, {"type", "controller"}, {"number", 1}, {"value", 0.9}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step").size() == 2; }));
	const auto pointer = [&f](int lane)
	{
		f.app.ui().move(f.window, of(Fixture::area(lane) + " .controller-step"));
		f.app.shell().step(std::chrono::milliseconds(0));
		return f.app.ui().windows().at("cursor").get<std::string>();
	};
	// p. 1176; other controllers keep the arrow.
	CHECK(pointer(0) == "pointer");
	CHECK(pointer(1).empty());
	f.tool("draw");
	CHECK(pointer(0) == "tool-draw");
	f.tool("objectSelection");
	CHECK(pointer(0) == "pointer");
}

TEST_CASE("the tools show their pointers on the controller lanes where a press does what they do", "[ui]")
{
	// Reference manual pp. 1180-1181, 1186: the draw and line tools add events on the lanes, the erase tool removes
	// controller events but leaves the notes' bars. Pp. 1288-1289: on the Articulations lane the draw tool adds
	// articulations to their rows, the erase and mute tools act on articulations.
	Fixture f;
	f.add({4});
	const Json map =
		f.app
			.call("articulationMap.add",
				{{"name", "Strings"}, {"articulations", {{{"name", "Arco"}, {"type", "direction"}, {"group", 0}}}}})
			.at("map")
			.at("id");
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", map}});
	f.app.call("editor.set",
		{{"editor", "window"},
			{"lanes", {{{"type", "velocity"}}, {{"type", "controller"}, {"number", 1}}, {{"type", "articulations"}}}}});
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 8 * g_sixteenth}, {"type", "controller"}, {"number", 1}, {"value", 0.5}},
					{{"position", 8 * g_sixteenth}, {"type", "articulation"}, {"articulation", "Arco"}}}}});
	const std::string step = Fixture::area(1) + " .controller-step";
	const std::string direction = ".articulation-item.direction";
	const std::string row = ".articulation-row[articulation-row=\"0\"]";
	REQUIRE(f.app.waitUntil([&] { return f.elements(step).size() == 1 && f.elements(direction).size() == 1; }));
	// The row of the articulation left of its direction, and the lanes above the bars and the step.
	const Json rowBox = f.box(row);
	const ui::Target emptyRow{"", 0,
		ui::Point{f.at(0, 2, 0.5).point.value_or(ui::Point{}).x,
			static_cast<int>(std::lround(rowBox.at("y").get<double>() + (rowBox.at("height").get<double>() / 2)))}};
	const ui::Target velocity = f.at(0, 12, 0.9);
	const ui::Target controller = f.at(1, 12, 0.9);
	const auto over = [&f](const ui::Target& target)
	{
		f.app.ui().move(f.window, target);
		f.app.shell().step(std::chrono::milliseconds(0));
		return f.app.ui().windows().at("cursor").get<std::string>();
	};
	CHECK(over(controller).empty()); // the object selection tool
	f.tool("draw");
	CHECK(over(velocity) == "tool-draw");
	CHECK(over(controller) == "tool-draw");
	CHECK(over(of(step)) == "tool-draw");
	CHECK(over(emptyRow) == "tool-draw");
	f.tool("line");
	CHECK(over(velocity) == "tool-line");
	CHECK(over(controller) == "tool-line");
	CHECK(over(emptyRow).empty());
	f.tool("erase");
	CHECK(over(of(step)) == "tool-erase");
	CHECK(over(of(direction)) == "tool-erase");
	CHECK(over(of(Fixture::area(0) + " .controller-bar")).empty());
	CHECK(over(controller).empty());
	CHECK(over(emptyRow).empty());
	f.tool("mute");
	CHECK(over(of(direction)) == "tool-mute");
	CHECK(over(of(step)) == "tool-mute");
	CHECK(over(controller) == "tool-mute");
	CHECK(over(velocity).empty()); // the mute tool toggles controller events, not the notes' bars
	CHECK(over(emptyRow).empty());
}

TEST_CASE(
	"the MIDI Controller Setup hides controllers from the lane menus, and its dialog shows and hides them", "[ui]")
{
	// #737, reference manual p. 1165.
	Fixture f;
	const std::string modulation = R"(#controller-create-menu menuitem[lane-type="controller"][lane-number="1"])";
	const std::string group = R"(#controller-create-menu menuitem[lane-type="controller"][lane-number="20"])";
	const auto hidden = [&] { return f.app.call("settings.get", {{"key", "ui.hiddenControllers"}}).at("value"); };
	REQUIRE(f.elements(modulation).size() == 2); // named and in Continuous Controllers
	f.app.call("settings.set", {{"key", "ui.hiddenControllers"}, {"value", {1, 20}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(modulation).empty(); }));
	CHECK(f.elements(group).empty());
	CHECK(f.elements(R"(#controller-lane-menu menuitem[lane-type="controller"][lane-number="1"])").empty());
	CHECK(f.elements(R"(#controller-create-menu menuitem[lane-type="controller"][lane-number="21"])").size() == 1);

	// Set up Available Controllers opens the dialog: Add >> shows CC 1 again, Search finds CC 7 by its name, which
	// << Remove hides; Cancel keeps the setting, OK saves it.
	const auto open = [&] { return !f.elements("#controller-setup-dialog").empty(); };
	f.choose("#controller-lane-setup", "#controller-setup-menu #controller-available");
	REQUIRE(f.app.waitUntil(open));
	CHECK(f.elements("#hidden-controllers > listitem.cc").size() == 2);
	CHECK(f.elements("#visible-controllers > listitem.cc").size() == 126);
	f.click(of("#hidden-controllers > [value=\"1\"]"));
	f.click(of("#controllers-add"));
	CHECK(f.elements("#visible-controllers > [value=\"1\"]").size() == 1);
	f.click(of("#controllers-cancel"));
	REQUIRE(f.app.waitUntil([&] { return !open(); }));
	CHECK(hidden() == Json({1, 20}));

	f.choose("#controller-lane-setup", "#controller-setup-menu #controller-available");
	REQUIRE(f.app.waitUntil(open));
	f.click(of("#hidden-controllers > [value=\"1\"]"));
	f.click(of("#controllers-add"));
	f.click(of("#controller-search"));
	f.app.ui().text(f.window, "volume");
	REQUIRE(f.app.waitUntil([&] { return f.elements("#visible-controllers > listitem.cc").size() == 1; }));
	CHECK(f.elements("#hidden-controllers > listitem").empty());
	f.click(of("#visible-controllers > [value=\"7\"]"));
	f.click(of("#controllers-remove"));
	CHECK(f.elements("#hidden-controllers > [value=\"7\"]").size() == 1);
	f.click(of("#controllers-ok"));
	REQUIRE(f.app.waitUntil([&] { return hidden() == Json({7, 20}); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(modulation).size() == 2; }));
	CHECK(f.elements(R"(#controller-create-menu menuitem[lane-type="controller"][lane-number="7"])").empty());
}

TEST_CASE("the MIDI Controller Setup shows registered and assignable controllers, which then have lanes", "[ui]")
{
	// #177, reference manual p. 1165: hidden until the dialog adds them.
	Fixture f;
	const std::string rpn = R"(#controller-create-menu menuitem[lane-type="registered"][lane-number="0"])";
	CHECK(f.elements(rpn).empty());
	CHECK(f.elements(R"(#controller-create-menu menuitem[lane-type="assignable"])").empty());

	// Collapse All, then open Registered Controllers and its bank 0, which gets all its 128 rows; Add >> moves Pitch
	// Bend Sensitivity into the visible list, opened there.
	f.choose("#controller-lane-setup", "#controller-setup-menu #controller-available");
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#controller-setup-dialog").empty(); }));
	CHECK(f.elements(R"(#visible-controllers > [value="kind:cc"][expanded])").size() == 1);
	CHECK(f.elements(R"(#visible-controllers > [value="kind:registered"])").empty());
	f.click(of("#controllers-collapse"));
	CHECK(f.elements(R"(#visible-controllers > [expanded])").empty());
	f.click(of(R"(#hidden-controllers > [value="kind:registered"] .tree-toggle)"));
	CHECK(f.elements(R"(#hidden-controllers > [value="registered:1"])").empty()); // a closed bank's first row only
	f.click(of(R"(#hidden-controllers > [value="bank:registered:0"] .tree-toggle)"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(R"(#hidden-controllers > .registered)").size() == 128 + 127; }));
	f.click(of(R"(#hidden-controllers > [value="registered:0"])"));
	f.click(of("#controllers-add"));
	CHECK(f.elements(R"(#hidden-controllers > [value="registered:0"])").empty());
	CHECK(f.elements(R"(#visible-controllers > [value="registered:0"])").at(0).at("text") ==
		"Pitch Bend Sensitivity (RPN 0/0)");
	CHECK(f.elements(R"(#visible-controllers > [value="bank:registered:0"][expanded])").size() == 1);
	// Expand All opens the kinds, not the banks.
	f.click(of("#controllers-expand"));
	CHECK(f.elements(R"(#hidden-controllers > [value="kind:assignable"][expanded])").size() == 1);
	CHECK(f.elements(R"(#hidden-controllers > [value="bank:assignable:0"][expanded])").empty());
	f.click(of("#controllers-ok"));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.app.call("settings.get", {{"key", "ui.parameterControllers"}}).at("value") ==
				Json{{"registered", {0}}, {"assignable", Json::array()}};
		}));

	// Registered Controllers in the menu adds its lane, which the draw tool draws on.
	f.add({0});
	REQUIRE(f.app.waitUntil([&] { return f.elements(rpn).size() == 1; }));
	const std::string submenu = R"(#controller-create-menu menuitem[lane-kinds="registered"])";
	f.click(of("#controller-lane-create"));
	REQUIRE(f.app.waitUntil([&] { return f.visible(submenu); }));
	f.app.ui().move(f.window, of(submenu));
	REQUIRE(f.app.waitUntil([&] { return f.visible(rpn); }));
	f.click(of(rpn));
	REQUIRE(f.app.waitUntil([&] { return f.lanes().size() == 2; }));
	CHECK(f.lanes()[1] == Json{{"type", "registered"}, {"number", 0}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1)).size() == 1; }));
	CHECK(f.elements(".controller-lane-type").at(1).at("text") == "Pitch Bend Sensitivity (RPN 0/0)");
	f.tool("draw");
	f.click(f.at(1, 4.5, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 1; }));
	CHECK(f.controllers()[0].at("type") == "registered");
	CHECK(f.controllers()[0].at("number") == 0);
}

TEST_CASE("the lane menus leave out a group of sixteen with all its controllers hidden, and Continuous Controllers "
		  "with all 128 hidden",
	"[ui]")
{
	// #737, reference manual p. 1165.
	Fixture f;
	const auto controller = [](int number)
	{
		return R"(#controller-create-menu menuitem[lane-type="controller"][lane-number=")" + std::to_string(number) +
			R"("])";
	};
	const std::string groups = "#controller-create-menu menu menu";
	REQUIRE(f.elements(groups).size() == 8);
	Json hidden = Json::array();
	for (int number = 16; number < 32; ++number)
		hidden.push_back(number);
	f.app.call("settings.set", {{"key", "ui.hiddenControllers"}, {"value", hidden}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(groups).size() == 7; }));
	for (int number = 16; number < 32; ++number)
		CHECK(f.elements(controller(number)).empty());
	CHECK(f.elements(controller(0)).size() == 1);
	CHECK(f.elements(controller(32)).size() == 1);

	hidden = Json::array();
	for (int number = 0; number < 128; ++number)
		hidden.push_back(number);
	f.app.call("settings.set", {{"key", "ui.hiddenControllers"}, {"value", hidden}});
	REQUIRE(f.app.waitUntil([&] { return f.elements("#controller-create-menu menu").empty(); }));
	CHECK(f.elements(R"(#controller-create-menu menuitem[lane-type="controller"])").empty());
	CHECK(f.elements(R"(#controller-create-menu menuitem[lane-type="velocity"])").size() == 1);
}

TEST_CASE("the lane context menu cuts, copies, pastes and pastes at origin controller events", "[ui]")
{
	// Reference manual p. 1160.
	Fixture f;
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"number", 7}, {"value", 0.25}},
					{{"position", g_quarter}, {"number", 7}, {"value", 0.5}},
					{{"position", 2 * g_quarter}, {"number", 7}, {"value", 0.75}}}}});
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 7}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 3; }));

	// A right click in a lane's header, below its name button, opens the lane's context menu there.
	const auto rightClickBelow = [&](size_t lane)
	{
		const Json header = f.elements(".controller-lane-header").at(lane).at("box");
		const Json button = f.elements(".controller-lane-type").at(lane).at("box");
		const int x = header.at("x").get<int>() + (header.at("width").get<int>() / 2);
		const int below = button.at("y").get<int>() + button.at("height").get<int>();
		const int bottom = header.at("y").get<int>() + header.at("height").get<int>();
		REQUIRE(below < bottom);
		f.app.ui().click(
			f.window, {"", 0, ui::Point{x, below + ((bottom - below) / 2)}}, ui::MouseButton::Right, 1, {});
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto contextItem = [&](const char* action)
	{
		const std::string item = std::string("#controller-lane-context-menu menuitem[lane-action=") + action + "]";
		REQUIRE(f.app.waitUntil([&] { return f.visible(item); }));
		return of(item);
	};

	// Select all the lane's events from its menu, then Cut from the context menu: the events go, one undo step Cut.
	f.choose(".controller-lane-type[lane-menu=\"0\"]", "#controller-lane-menu menuitem[lane-action=selectAll]");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 3; }));
	const size_t cutting = f.steps();
	rightClickBelow(0);
	f.click(contextItem("cut"));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().empty(); }));
	f.expectStep(cutting, "Cut");

	// Paste at Origin brings them back where they were, as new events.
	const size_t pasting = f.steps();
	rightClickBelow(0);
	f.click(contextItem("pasteAtOrigin"));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 3; }));
	f.expectStep(pasting, "Paste");
	std::vector<int64_t> positions;
	for (const Json& event : f.controllers())
	{
		CHECK(event.at("number") == 7);
		positions.push_back(event.at("position").get<int64_t>());
	}
	std::sort(positions.begin(), positions.end());
	CHECK(positions == std::vector<int64_t>{0, g_quarter, 2 * g_quarter});
	// The lane shows the pasted events, not the cut ones it may still show from before: a count of three would do
	// for those too, and Select All below sends the engine the ids the lane shows, which it refuses for events
	// that are gone.
	REQUIRE(f.app.waitUntil([&] { return f.shows(0); }));

	// Copy leaves the events and records no undo step; Paste at the project cursor lands the first of them there.
	f.app.call("editor.set", {{"editor", "window"}, {"controllerSelection", Json::array()}});
	f.choose(".controller-lane-type[lane-menu=\"0\"]", "#controller-lane-menu menuitem[lane-action=selectAll]");
	const bool selected = f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 3; });
	// This timed out once on a sanitizer's CI without a local repro: say which side was behind, the engine's view
	// or the lane's steps, whose ids Select All sends.
	INFO("view controllerSelection: " << f.view().value("controllerSelection", Json::array()).dump());
	INFO("lane steps: " << f.elements(Fixture::area(0) + " .controller-step").dump());
	REQUIRE(selected);
	rightClickBelow(0);
	f.click(contextItem("copy"));
	CHECK(f.steps() == pasting + 1); // copy changes nothing in the project
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 3; }));
	f.app.call("transport.locate", {{"position", 24000}}); // a quarter at 120 BPM, 48000 samples a second
	const size_t pastingAt = f.steps();
	rightClickBelow(0);
	f.click(contextItem("paste"));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 4; })); // the one at 0 stays, outside the span
	f.expectStep(pastingAt, "Paste");
	positions.clear();
	for (const Json& event : f.controllers())
		positions.push_back(event.at("position").get<int64_t>());
	std::sort(positions.begin(), positions.end());
	CHECK(positions == std::vector<int64_t>{0, g_quarter, 2 * g_quarter, 3 * g_quarter});
}

TEST_CASE("the lane context menu shows the keys of Cut, Copy and Paste", "[ui]")
{
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 7}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-header").size() == 1; }));
	const Json header = f.elements(".controller-lane-header").at(0).at("box");
	const Json button = f.elements(".controller-lane-type").at(0).at("box");
	const int x = header.at("x").get<int>() + (header.at("width").get<int>() / 2);
	const int below = button.at("y").get<int>() + button.at("height").get<int>();
	const int bottom = header.at("y").get<int>() + header.at("height").get<int>();
	REQUIRE(below < bottom);
	f.app.ui().click(f.window, {"", 0, ui::Point{x, below + ((bottom - below) / 2)}}, ui::MouseButton::Right, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#controller-lane-context-menu menuitem[lane-action=cut]"); }));
	const auto shown = [&](const std::string& action)
	{
		const Json keys = f.elements("#controller-lane-context-menu menuitem[lane-action=" + action + "] .menu-keys");
		return keys.empty() ? std::string() : keys.at(0).value("text", std::string());
	};
	const auto key = [](const char* name) { return ui::keyName(ui::parseKeys(name)); };
	REQUIRE(f.app.waitUntil([&] { return shown("cut") == key("Mod+X"); }));
	CHECK(shown("copy") == key("Mod+C"));
	CHECK(shown("paste") == key("Mod+V"));
	CHECK(f.elements("#controller-lane-context-menu .menu-keys").size() == 3); // the other items have none
}

namespace
{
	// Two events on CC 7 and a note in the fixture's part, with a velocity, a CC 7 and a CC 11 lane.
	void addLanes(Fixture& f)
	{
		f.add({0});
		f.app.call("controller.add",
			{{"part", f.part},
				{"controllers",
					{{{"position", 0}, {"number", 7}, {"value", 0.25}},
						{{"position", 2 * g_quarter}, {"number", 7}, {"value", 0.75}}}}});
		f.app.call("editor.set",
			{{"editor", "window"},
				{"lanes",
					{{{"type", "velocity"}}, {{"type", "controller"}, {"number", 7}},
						{{"type", "controller"}, {"number", 11}}}}});
		REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1) + " .controller-step").size() == 2; }));
		f.tool("objectSelection");
	}

	std::string focusedLane(int lane)
	{
		return ".controller-lane.focused[lane=\"" + std::to_string(lane) + "\"]";
	}

	Json clipboard(Fixture& f)
	{
		return f.app.call("note.clipboard");
	}
}

TEST_CASE("Mod+X, Mod+C and Mod+V on a controller lane cut, copy and paste its events", "[ui]")
{
	// Reference manual pp. 1160, 1180, 1189 (#2866).
	Fixture f;
	addLanes(f);
	// A part of another track at the same place, which the editor doesn't show: nothing pastes there.
	const uint64_t otherTrack = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	f.app.call("midiPart.add", {{"track", otherTrack}, {"position", 0}, {"length", g_bar}});
	const auto notes = [&] { return f.midiPart().at("notes").size(); };
	f.click(of(".key-note"));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selection").size() == 1; }));
	CHECK(f.elements(".controller-lane.focused").empty());

	// A press on an event selects it and gives its lane the keyboard focus, which the lane's frame shows without
	// taking room. Copy takes the selected events, not the selected note, and changes nothing.
	const Json before = f.box(Fixture::area(1));
	f.click(f.at(1, 1, 0.1));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.selected").size() == 1; }));
	f.click(f.at(1, 9, 0.1), {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.selected").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.visible(focusedLane(1) + " .controller-lane-frame"); }));
	CHECK(f.box(Fixture::area(1)) == before);
	CHECK(f.box(focusedLane(1) + " .controller-lane-frame") == f.box(focusedLane(1)));
	const size_t copying = f.steps();
	f.app.ui().key(f.window, "Mod+C");
	REQUIRE(f.app.waitUntil([&] { return clipboard(f).at("controllers") == 2; }));
	CHECK(clipboard(f).at("notes") == 0);
	CHECK(f.steps() == copying);

	// Paste goes on the lane pressed last, at the project cursor, in one undo step.
	f.app.call("transport.locate", {{"position", 24000}}); // a quarter at 120 BPM, 48000 samples a second
	f.click(f.at(2, 14, 0.9));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(focusedLane(2)).empty(); }));
	const size_t pasting = f.steps();
	f.app.ui().key(f.window, "Mod+V");
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 4; }));
	f.expectStep(pasting, "Paste");
	CHECK(f.controllers()[1].at("number") == 11);
	CHECK(f.controllers()[1].at("position") == g_quarter);
	CHECK(f.controllers()[3].at("number") == 11);
	CHECK(f.controllers()[3].at("position") == 3 * g_quarter);
	CHECK(notes() == 1);

	// Cut removes the selected event in one undo step, not the note.
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(2) + " .controller-step").size() == 2; }));
	f.click(f.at(1, 1, 0.1));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.selected").size() == 1; }));
	const size_t cutting = f.steps();
	f.app.ui().key(f.window, "Mod+X");
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 3; }));
	f.expectStep(cutting, "Cut");
	CHECK(clipboard(f).at("controllers") == 1);
	CHECK(notes() == 1);

	// Notes copied in the note display paste on a controller lane as modulation.
	f.click(of(".key-note"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane.focused").empty(); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.selected").size() == 1; }));
	f.app.ui().key(f.window, "Mod+C");
	REQUIRE(f.app.waitUntil([&] { return clipboard(f).at("notes") == 1; }));
	f.click(f.at(1, 14, 0.9));
	const size_t modulating = f.steps();
	f.app.ui().key(f.window, "Mod+V");
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 4; }));
	f.expectStep(modulating, "Paste");
	CHECK(notes() == 1);

	// A note lane leaves the keys to the notes.
	f.click(f.at(0, 14, 0.9));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane.focused").empty(); }));
	f.app.ui().key(f.window, "Mod+V");
	REQUIRE(f.app.waitUntil([&] { return notes() == 2; }));
	CHECK(f.controllers().size() == 4);
}

TEST_CASE("a controller lane keeps the keys when its type changes and other lanes go", "[ui]")
{
	// Reference manual pp. 1163, 1189 (#2866): copy, show another controller on the lane, paste.
	Fixture f;
	addLanes(f);
	f.click(f.at(1, 1, 0.1));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.selected").size() == 1; }));
	f.app.ui().key(f.window, "Mod+C");
	REQUIRE(f.app.waitUntil([&] { return clipboard(f).at("controllers") == 1; }));
	f.choose(".controller-lane-type[lane-menu=\"1\"]",
		R"(#controller-lane-menu menuitem[lane-type="controller"][lane-number="1"])");
	REQUIRE(
		f.app.waitUntil([&] { return f.elements(".controller-lane-type").at(1).at("text") == "Modulation (CC 1)"; }));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(focusedLane(1)).empty(); }));

	f.app.call("editor.set",
		{{"editor", "window"},
			{"lanes", {{{"type", "controller"}, {"number", 1}}, {{"type", "controller"}, {"number", 11}}}}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements(focusedLane(0)).empty(); }));
	f.app.ui().key(f.window, "Mod+V");
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 1; }));
	CHECK(f.controllers().size() == 3);

	// Once the lane itself is gone, no lane has the keys.
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 11}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane").size() == 1; }));
	CHECK(f.elements(".controller-lane.focused").empty());

	// Nor once it is a note lane, whose keys are the notes'.
	f.click(f.at(0, 14, 0.9));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(focusedLane(0)).empty(); }));
	f.choose(".controller-lane-type[lane-menu=\"0\"]", R"(#controller-lane-menu menuitem[lane-type="velocity"])");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane[lane-kind=velocity]").size() == 1; }));
	CHECK(f.elements(".controller-lane.focused").empty());
}

TEST_CASE("a button in a controller lane's header gives that lane the keys", "[ui]")
{
	// #2866: not the lane that had them before, when the button brings the focus back into the lanes.
	Fixture f;
	f.add({0});
	f.app.call("editor.set",
		{{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 7}}, {{"type", "pitchBend"}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane[lane-kind=pitchBend]").size() == 1; }));
	f.tool("objectSelection");
	f.click(f.at(0, 14, 0.9));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(focusedLane(0)).empty(); }));
	f.click(of(".key-note"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-note.selected").size() == 1; }));
	f.app.ui().key(f.window, "Mod+C");
	REQUIRE(f.app.waitUntil([&] { return clipboard(f).at("notes") == 1; }));

	f.click(of(".pitchbend-control[lane-action=snapPitchbend]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".pitchbend-control.on").size() == 1; }));
	CHECK(f.elements(focusedLane(0)).empty());
	CHECK(f.elements(focusedLane(1)).size() == 1);
	f.app.ui().key(f.window, "Mod+V");
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 1; }));
	CHECK(f.controllers()[0].at("type") == "pitchBend");
}

TEST_CASE("the lane context menu pastes into no part that the editor doesn't show", "[ui]")
{
	// #2866: the project cursor is where only another track has a part.
	Fixture f;
	addLanes(f);
	const uint64_t otherTrack = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	f.app.call("midiPart.add", {{"track", otherTrack}, {"position", g_bar}, {"length", g_bar}});
	const Json copied = f.controllers().at(0).at("id");
	f.app.call("controller.copy", {{"copies", {{{"part", f.part}, {"controllers", {copied}}}}}});
	const auto value = [&]
	{ return f.elements(R"(.controller-lane-header[lane="1"] .controller-lane-value)").at(0).value("text", ""); };
	REQUIRE(f.app.waitUntil([&] { return !value().empty(); }));
	f.app.call("transport.locate", {{"position", 96000 + 24000}}); // in the second bar
	REQUIRE(f.app.waitUntil([&] { return value().empty(); }));     // the lanes know the new cursor

	const auto paste = [&](const std::string& action)
	{
		const Json header = f.box(R"(.controller-lane-header[lane="1"])");
		const Json button = f.box(R"(.controller-lane-type[lane-menu="1"])");
		const int x = header.at("x").get<int>() + (header.at("width").get<int>() / 2);
		const int below = button.at("y").get<int>() + button.at("height").get<int>();
		const int bottom = header.at("y").get<int>() + header.at("height").get<int>();
		f.app.ui().click(
			f.window, {"", 0, ui::Point{x, below + ((bottom - below) / 2)}}, ui::MouseButton::Right, 1, {});
		f.app.shell().step(std::chrono::milliseconds(0));
		const std::string item = "#controller-lane-context-menu menuitem[lane-action=" + action + "]";
		REQUIRE(f.app.waitUntil([&] { return f.visible(item); }));
		f.click(of(item));
		REQUIRE(f.app.waitUntil([&] { return !f.visible(item); }));
	};
	const size_t steps = f.steps();
	paste("paste");
	paste("pasteAtOrigin");

	// Back in the editor's part, Paste is the only step, so the others changed nothing.
	f.app.call("transport.locate", {{"position", 24000}}); // a quarter at 120 BPM, 48000 samples a second
	REQUIRE(f.app.waitUntil([&] { return !value().empty(); }));
	paste("paste");
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 3; }));
	f.expectStep(steps, "Paste");
}

TEST_CASE("Edit > Cut, Copy and Paste act on the controller lane with the keyboard focus", "[ui]")
{
	// #2866: the menu bar's items run in the zone that had the focus before the menu took it.
	Fixture f;
	f.app.appUi().docking().setVisible("editorWindow", "menuBar", true);
	addLanes(f);
	const auto disabled = [&](const std::string& command) { return f.disabled(command); };
	const auto menu = [&](const std::string& command) { f.editMenu(command); };

	// A selected note doesn't count while the lane has the focus and none of its events are selected.
	f.click(of(".key-note"));
	REQUIRE(f.app.waitUntil([&] { return !disabled("edit.cut") && !disabled("edit.copy"); }));
	f.click(f.at(1, 14, 0.95));
	REQUIRE(f.app.waitUntil([&] { return disabled("edit.cut") && disabled("edit.copy"); }));
	CHECK(f.view().at("selection").size() == 1);
	CHECK(disabled("edit.paste"));

	f.click(f.at(1, 1, 0.1));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.selected").size() == 1; }));
	menu("edit.copy");
	REQUIRE(f.app.waitUntil([&] { return clipboard(f).at("controllers") == 1; }));

	f.app.call("transport.locate", {{"position", 24000}}); // a quarter at 120 BPM, 48000 samples a second
	f.click(f.at(1, 1, 0.1));                              // the menu bar took the keyboard focus
	const size_t pasting = f.steps();
	menu("edit.paste");
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 3; }));
	f.expectStep(pasting, "Paste");
	CHECK(f.controllers()[1].at("position") == g_quarter);
	CHECK(f.midiPart().at("notes").size() == 1);

	f.click(f.at(1, 1, 0.1));
	const size_t cutting = f.steps();
	menu("edit.cut");
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 2; }));
	f.expectStep(cutting, "Cut");
	CHECK(f.controllers()[0].at("position") == g_quarter);
	CHECK(f.midiPart().at("notes").size() == 1);

	// No editable part at the project cursor: nothing to paste into.
	f.click(f.at(1, 14, 0.95));
	REQUIRE(f.app.waitUntil([&] { return !disabled("edit.paste"); }));
	f.app.call("transport.locate", {{"position", 2 * 96000}}); // the third bar
	REQUIRE(f.app.waitUntil([&] { return disabled("edit.paste"); }));
}

TEST_CASE("the keys of a controller lane in the lower zone leave the project window's selection alone", "[ui]")
{
	// #2866: the lanes' focus zone lies in the key editor's, that in the lower zone's.
	Fixture f;
	addLanes(f);
	f.app.call("editor.close", {{"editor", "window"}});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().editorWindow() == nullptr; }));
	ui::EventDisplay& display = f.app.appUi().showProject();
	f.app.appUi().docking().setSize("project", "lower", 400.0); // room for the whole lane
	f.window = f.app.main().id();
	f.app.call("editor.open", {{"editor", "lower"}, {"parts", Json::array({f.part})}});
	f.app.call("editor.set",
		{{"editor", "lower"}, {"keepContents", true}, {"lanes", {{{"type", "controller"}, {"number", 7}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.box(".controller-lane-list").at("height").get<double>() >= 63.5; }));
	const uint64_t otherTrack = f.app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t otherPart = f.app.call("midiPart.add", {{"track", otherTrack}, {"position", 0}, {"length", g_bar}})
								   .at("part")
								   .at("id")
								   .get<uint64_t>();
	// The event display keeps only events it has selected.
	REQUIRE(f.app.waitUntil(
		[&] { return display.project().is_object() && display.project().at("midiParts").size() == 2; }));
	display.select({otherPart});
	const size_t parts = f.app.call("project.get").at("midiParts").size();
	const uint64_t note = f.midiPart().at("notes").at(0).at("id").get<uint64_t>();
	f.app.call("note.set", {{"part", f.part}, {"notes", {{{"id", note}, {"position", g_sixteenth / 4}}}}});

	f.click({".controller-step", 1, std::nullopt});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.selected").size() == 1; }));
	f.app.ui().key(f.window, "Mod+X");
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 1; }));
	CHECK(f.app.call("project.get").at("midiParts").size() == parts);
	CHECK(f.midiPart().at("notes").size() == 1);
	CHECK(display.selection() == std::vector<uint64_t>{otherPart});
	// A command bound everywhere still finds the editor around the lanes' zone.
	f.app.ui().key(f.window, "Q");
	REQUIRE(f.app.waitUntil([&] { return f.note(note).at("position") == 0; }));
	// Nor does the project window's Edit > Delete, which acts on the lane too (#3004).
	REQUIRE(f.app.waitUntil([&] { return f.disabled("edit.delete"); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step").size() == 1; }));
	f.click(of(".controller-step"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.selected").size() == 1; }));
	f.editMenu("edit.delete");
	REQUIRE(f.app.waitUntil([&] { return f.controllers().empty(); }));
	CHECK(f.app.call("project.get").at("midiParts").size() == parts);
	CHECK(f.midiPart().at("notes").size() == 1);
	CHECK(display.selection() == std::vector<uint64_t>{otherPart});
}

TEST_CASE("Delete with a controller lane focused removes the selected controller events of every part", "[ui]")
{
	// #3004, reference manual p. 1139: with the keys and from the editor window's Edit menu, not the selected notes.
	// The project window has the edited part, a selection range or a marker selected: none of it is deleted.
	enum class Selected : uint8_t
	{
		Part,
		Range,
		Marker,
	};
	const auto [with, inProject] = GENERATE(std::pair<std::string, Selected>{"Delete", Selected::Part},
		std::pair<std::string, Selected>{"Backspace", Selected::Part},
		std::pair<std::string, Selected>{"menu", Selected::Part},
		std::pair<std::string, Selected>{"menu", Selected::Range},
		std::pair<std::string, Selected>{"menu", Selected::Marker});
	CAPTURE(with, static_cast<int>(inProject));
	Fixture f;
	f.app.appUi().docking().setVisible("editorWindow", "menuBar", true);
	addLanes(f);
	const uint64_t second = f.app.call("midiPart.add", {{"track", f.track}, {"position", 0}, {"length", g_bar}})
								.at("part")
								.at("id")
								.get<uint64_t>();
	const Json added = f.app.call("controller.add",
		{{"part", second}, {"controllers", {{{"position", g_quarter}, {"number", 7}, {"value", 0.5}}}}});
	f.app.call("editor.set", {{"editor", "window"}, {"parts", {f.part, second}}, {"keepContents", true}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1) + " .controller-step").size() == 3; }));

	ui::EventDisplay& display = f.app.appUi().showProject();
	const uint64_t marker = f.app.call("marker.add", {{"position", 48000}}).at("marker").at("id").get<uint64_t>();
	REQUIRE(f.app.waitUntil(
		[&] { return display.project().is_object() && display.project().at("midiParts").size() == 2; }));
	if (inProject == Selected::Part)
		display.select({f.part});
	else if (inProject == Selected::Range)
		display.setRange(ui::RangeSelection{0, 48000, {f.track}});
	else
		f.app.appUi().markerLines()->setSelection({marker});

	// The lane gets the focus, then the events and a note are selected.
	f.click(f.at(1, 14, 0.95));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(focusedLane(1)).empty(); }));
	const uint64_t note = f.midiPart().at("notes").at(0).at("id").get<uint64_t>();
	f.app.call("editor.set",
		{{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", note}}}},
			{"controllerSelection",
				{{{"part", f.part}, {"controller", f.controllers()[0].at("id")}},
					{{"part", second}, {"controller", added.at("controllers").at(0).at("id")}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.selected").size() == 2; }));

	const size_t before = f.steps();
	if (with == "menu")
		f.editMenu("edit.delete");
	else
		f.app.ui().key(f.window, with);
	f.expectStep(before, "Remove controllers");
	CHECK(f.controllers().size() == 1);
	const Json project = f.app.call("project.get");
	REQUIRE(project.at("midiParts").size() == 2);
	for (const Json& part : project.at("midiParts"))
		if (part.at("id") == second)
			CHECK(part.at("controllers").empty());
	CHECK(f.midiPart().at("notes").size() == 1);
	CHECK(f.view().at("selection").size() == 1);
	CHECK(f.app.call("marker.list").at("markers").size() == 1);

	// Nothing is selected on the lane any more, and in the note display the note is.
	f.click(f.at(1, 14, 0.95));
	REQUIRE(f.app.waitUntil([&] { return f.disabled("edit.delete"); }));
	f.click(of(".key-note"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane.focused").empty(); }));
	const size_t notes = f.steps();
	if (with == "menu")
		f.editMenu("edit.delete");
	else
		f.app.ui().key(f.window, with);
	f.expectStep(notes, "Remove notes");
	CHECK(f.midiPart().at("notes").empty());
	REQUIRE(f.app.waitUntil([&] { return f.disabled("edit.delete"); }));
	CHECK(f.app.call("project.get").at("midiParts").size() == 2);
}

TEST_CASE("the lane context menu pastes copied notes as modulation", "[ui]")
{
	// Reference manual p. 1180: copy note events in the note display, paste them on a controller lane.
	Fixture f;
	const std::vector<uint64_t> ids = f.add({0, 4, 8});
	// Copy (Mod+C, a key command of the note display's focus zone) puts the selected notes on the lane clipboard.
	const auto noteSel = [](uint64_t id) { return ".key-note[note=\"" + std::to_string(id) + "\"]"; };
	f.click(of(noteSel(ids[0])));
	f.click(of(noteSel(ids[1])), {"shift"});
	f.click(of(noteSel(ids[2])), {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("selection").size() == 3; }));
	f.app.ui().key(f.window, "Mod+C");
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	REQUIRE(
		f.app.waitUntil([&] { return f.elements(".controller-lane-type").at(0).at("text") == "Modulation (CC 1)"; }));

	const auto rightClickBelow = [&](size_t lane)
	{
		const Json header = f.elements(".controller-lane-header").at(lane).at("box");
		const Json button = f.elements(".controller-lane-type").at(lane).at("box");
		const int x = header.at("x").get<int>() + (header.at("width").get<int>() / 2);
		const int below = button.at("y").get<int>() + button.at("height").get<int>();
		const int bottom = header.at("y").get<int>() + header.at("height").get<int>();
		f.app.ui().click(
			f.window, {"", 0, ui::Point{x, below + ((bottom - below) / 2)}}, ui::MouseButton::Right, 1, {});
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const size_t pasting = f.steps();
	rightClickBelow(0);
	const std::string item = "#controller-lane-context-menu menuitem[lane-action=pasteAtOrigin]";
	REQUIRE(f.app.waitUntil([&] { return f.visible(item); }));
	f.click(of(item));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 3; }));
	f.expectStep(pasting, "Paste");
	std::vector<int64_t> positions;
	for (const Json& event : f.controllers())
	{
		CHECK(event.at("type") == "controller");
		CHECK(event.at("number") == 1);
		CHECK(event.at("value").get<double>() == Approx(0.5).margin(0.03));
		positions.push_back(event.at("position").get<int64_t>());
	}
	std::sort(positions.begin(), positions.end());
	CHECK(positions == std::vector<int64_t>{0, 4 * g_sixteenth, 8 * g_sixteenth});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 3; }));
}

TEST_CASE("the lane context menu cuts and pastes the events of two parts in one go", "[ui]")
{
	// Reference manual p. 1160: Cut and Copy take the selected events of every part, so a paste brings them all back.
	Fixture f;
	const uint64_t other = f.app.call("midiPart.add", {{"track", f.track}, {"position", 0}, {"length", g_bar}})
							   .at("part")
							   .at("id")
							   .get<uint64_t>();
	f.app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({f.part, other})}});
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"number", 7}, {"value", 0.25}},
					{{"position", g_quarter}, {"number", 7}, {"value", 0.5}}}}});
	f.app.call("controller.add",
		{{"part", other},
			{"controllers",
				{{{"position", 2 * g_quarter}, {"number", 7}, {"value", 0.75}},
					{{"position", 3 * g_quarter}, {"number", 7}, {"value", 1.0}}}}});
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 7}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 4; }));
	const auto allControllers = [&]
	{
		const Json project = f.app.call("project.get");
		Json all = Json::array();
		for (const Json& part : project.at("midiParts"))
			for (const Json& event : part.at("controllers"))
				all.push_back(event);
		return all;
	};

	const auto rightClickBelow = [&](size_t lane)
	{
		const Json header = f.elements(".controller-lane-header").at(lane).at("box");
		const Json button = f.elements(".controller-lane-type").at(lane).at("box");
		const int x = header.at("x").get<int>() + (header.at("width").get<int>() / 2);
		const int below = button.at("y").get<int>() + button.at("height").get<int>();
		const int bottom = header.at("y").get<int>() + header.at("height").get<int>();
		f.app.ui().click(
			f.window, {"", 0, ui::Point{x, below + ((bottom - below) / 2)}}, ui::MouseButton::Right, 1, {});
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto contextItem = [&](const char* action)
	{
		const std::string item = std::string("#controller-lane-context-menu menuitem[lane-action=") + action + "]";
		REQUIRE(f.app.waitUntil([&] { return f.visible(item); }));
		return of(item);
	};

	// Select all the lane's events, of both parts, and cut them from the context menu: both parts lose them, one
	// undo step.
	f.choose(".controller-lane-type[lane-menu=\"0\"]", "#controller-lane-menu menuitem[lane-action=selectAll]");
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 4; }));
	const size_t cutting = f.steps();
	rightClickBelow(0);
	f.click(contextItem("cut"));
	REQUIRE(f.app.waitUntil([&] { return allControllers().empty(); }));
	f.expectStep(cutting, "Cut");

	// Paste at Origin brings back all four events, both parts', not just the last part's.
	rightClickBelow(0);
	f.click(contextItem("pasteAtOrigin"));
	REQUIRE(f.app.waitUntil([&] { return allControllers().size() == 4; }));
	std::vector<int64_t> positions;
	for (const Json& event : allControllers())
	{
		CHECK(event.at("number") == 7);
		positions.push_back(event.at("position").get<int64_t>());
	}
	std::sort(positions.begin(), positions.end());
	CHECK(positions == std::vector<int64_t>{0, g_quarter, 2 * g_quarter, 3 * g_quarter});
}

TEST_CASE(
	"a selection rectangle on a lane opens the controller event editor, whose smart controls edit the events", "[ui]")
{
	Fixture f;
	// A CC7 lane with events at the sixteenths 2, 5, 8 and 11, values 0.3 to 0.9.
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 7}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0)).size() == 1; }));
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 2 * g_sixteenth}, {"number", 7}, {"value", 0.3}},
					{{"position", 5 * g_sixteenth}, {"number", 7}, {"value", 0.5}},
					{{"position", 8 * g_sixteenth}, {"number", 7}, {"value", 0.7}},
					{{"position", 11 * g_sixteenth}, {"number", 7}, {"value", 0.9}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 4; }));

	// A click on an event selects it, Shift and a click beside the events keeps the selection, a click beside them
	// deselects them, without an editor (p. 1187).
	f.tool("objectSelection");
	f.click(f.at(0, 5.5, 0.2));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 1; }));
	f.click(f.at(0, 14, 0.95), {"shift"});
	CHECK(f.view().at("controllerSelection").size() == 1);
	f.click(f.at(0, 14, 0.95));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").empty(); }));
	CHECK(!f.visible(".controller-event-editor"));

	// A drag from beside the events draws the selection rectangle, which selects the events inside it and opens the
	// controller event editor over the rectangle.
	f.drag(f.at(0, 1, 1.0), f.at(0, 12, 0.0));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 4; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.selected").size() == 4; }));
	REQUIRE(f.app.waitUntil([&] { return f.visible(".controller-event-editor"); }));
	const Json areaBox = f.box(Fixture::area(0));
	const Json editorBox = f.box(".controller-event-editor");
	CHECK(editorBox.at("x").get<double>() ==
		Approx(areaBox.at("x").get<double>() + (areaBox.at("width").get<double>() / 16.0)).margin(2));
	CHECK(editorBox.at("width").get<double>() == Approx(areaBox.at("width").get<double>() * 11.0 / 16.0).margin(2));

	// The middle of the editor's right border scales the curve around the absolute center, 0.5 (p. 1187): dragging
	// it up by 0.4 scales every value around 0.5 by 1.4. One undo step.
	const size_t scaling = f.steps();
	const Json right = f.box(".controller-event-editor .smart-handle.edge-right");
	const ui::Target fromRight{"", 0,
		ui::Point{static_cast<int>(std::lround(right.at("x").get<double>() + (right.at("width").get<double>() / 2))),
			static_cast<int>(std::lround(right.at("y").get<double>() + (right.at("height").get<double>() / 2)))}};
	f.drag(fromRight, f.at(0, 12, 0.9));
	REQUIRE(f.app.waitUntil([&] { return f.controllers()[0].at("value").get<double>() < 0.28; }));
	CHECK(f.controllers()[0].at("value").get<double>() == Approx(0.22).margin(0.05)); // 0.5 + (0.3 - 0.5) * 1.4
	CHECK(f.controllers()[1].at("value").get<double>() == Approx(0.5).margin(0.05));
	CHECK(f.controllers()[2].at("value").get<double>() == Approx(0.78).margin(0.05));
	CHECK(f.controllers()[3].at("value").get<double>() == Approx(1.0).margin(0.05)); // 1.06, clamped
	f.expectStep(scaling, "Edit controller events");
	CHECK(f.visible(".controller-event-editor")); // the editor stays open over the selection

	// Alt (Opt) on the upper left corner compresses the left part of the curve toward the range's end: a drag right
	// by two sixteenths moves every event right, and the editor's range starts where the corner went.
	const size_t compressing = f.steps();
	const Json corner = f.box(".controller-event-editor .smart-handle.corner-left");
	const ui::Target fromCorner{"", 0,
		ui::Point{static_cast<int>(std::lround(corner.at("x").get<double>() + (corner.at("width").get<double>() / 2))),
			static_cast<int>(std::lround(corner.at("y").get<double>() + (corner.at("height").get<double>() / 2)))}};
	f.app.ui().drag(f.window, fromCorner, f.at(0, 3, 1.0), {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.controllers()[0].at("position").get<int64_t>() > 3 * g_sixteenth; }));
	f.expectStep(compressing, "Edit controller events");
	// Wait for the lanes to show the compressed positions before stretching again.
	REQUIRE(f.app.waitUntil(
		[&]
		{
			const Json area = f.box(Fixture::area(0));
			const Json step = f.box(Fixture::area(0) + " .controller-step");
			return step.at("x").get<double>() >
				area.at("x").get<double>() + ((3.0 / 16.0) * area.at("width").get<double>());
		}));

	// The lower border stretches the curve horizontally around the range's middle, and the editor's range stretches
	// with it: the event that the stretch moves out of the old range is still in the editor's.
	const size_t stretching = f.steps();
	const Json bottom = f.box(".controller-event-editor .smart-handle.edge-bottom");
	const ui::Target fromBottom{"", 0,
		ui::Point{static_cast<int>(std::lround(bottom.at("x").get<double>() + (bottom.at("width").get<double>() / 2))),
			static_cast<int>(std::lround(bottom.at("y").get<double>() + (bottom.at("height").get<double>() / 2)))}};
	f.drag(fromBottom, f.at(0, 11.5, 0.0));
	REQUIRE(f.app.waitUntil([&] { return f.controllers()[0].at("position").get<int64_t>() < 3 * g_sixteenth; }));
	f.expectStep(stretching, "Edit controller events");

	// The upper border moves the whole curve vertically, the event the stretch moved included: all four selected
	// events change, one undo step.
	const size_t moving = f.steps();
	const std::vector<double> before = {f.controllers()[0].at("value").get<double>(),
		f.controllers()[1].at("value").get<double>(), f.controllers()[2].at("value").get<double>(),
		f.controllers()[3].at("value").get<double>()};
	const Json top = f.box(".controller-event-editor .smart-handle.edge-top");
	CHECK(top.at("width").get<double>() > 20); // the whole upper border, not the middle handle on it
	f.drag(f.at(0, 4, 0.98), f.at(0, 4, 0.6)); // off the middle, where the scale-vertical handle is
	REQUIRE(f.app.waitUntil([&] { return f.controllers()[0].at("value").get<double>() < before[0] - 0.2; }));
	for (size_t i = 0; i < 4; ++i)
	{
		INFO("event " << i);
		CHECK(f.controllers()[i].at("value").get<double>() < before[i]);
	}
	CHECK(f.controllers()[0].at("value").get<double>() < 0.05); // 0.22 moved down by the drag, clamped at 0
	f.expectStep(moving, "Edit controller events");
}

TEST_CASE("the line tool's modifier keys shape the curve on a lane", "[ui]")
{
	// Reference manual p. 1186: Ctrl (Cmd) reverses the parabola and changes a periodic curve's phase, Alt (Opt) moves
	// the whole curve, Shift the parabola's exponent or sets a periodic curve's period, Shift+Ctrl the triangle's
	// maximum or the square's pulse.
	Fixture f;
	f.app.call("quantize.set", {{"settings", {{"grid", "1/4"}}}});
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "pitchBend"}}}}});
	f.app.call("editor.set", {{"editor", "window"}, {"lengthQuantize", "1/16"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-type").at(0).at("text") == "Pitchbend"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#key-length-quantize").at(0).at("text") == "1/16"; }));
	f.tool("line");
	const auto valueAt = [&](int64_t position)
	{
		for (const Json& each : f.controllers())
			if (each.at("position") == position)
				return each.at("value").get<double>();
		return -1.0;
	};
	const auto mode = [&](const std::string& name)
	{ f.choose(".key-tool[key-tool=line]", "#key-line-menu menuitem[line-mode=" + name + "]"); };
	// A press, moves each holding its own modifiers, and a release holding the last move's keys: the line goes from
	// the press to the last plain move.
	const auto gesture = [&](const std::vector<std::pair<ui::Target, std::vector<std::string>>>& path)
	{
		f.app.ui().press(f.window, path.front().first, ui::MouseButton::Left);
		f.app.shell().step(std::chrono::milliseconds(0));
		for (size_t i = 1; i < path.size(); ++i)
		{
			f.app.ui().move(f.window, path[i].first, path[i].second);
			f.app.shell().step(std::chrono::milliseconds(0));
		}
		f.app.ui().release(f.window, path.back().first, ui::MouseButton::Left, path.back().second);
		f.app.shell().step(std::chrono::milliseconds(0));
	};

	// Ctrl (Cmd) at the release reverses the parabola: fast first, 3/4 of the way at half the time.
	mode("parabola");
	f.app.ui().drag(f.window, f.at(0, 0, 0.0), f.at(0, 8, 1.0), {"ctrl"});
	REQUIRE(f.app.waitUntil([&] { return std::abs(valueAt(g_quarter) - 0.75) < 0.02; }));

	// Alt (Opt) while the drag goes on moves the whole curve up by as far as the mouse went: 0.5 at the start,
	// 0.75 half way, clamped at the lane's top at the end.
	gesture({{f.at(0, 0, 0.0), {}}, {f.at(0, 8, 0.5), {"alt"}}, {f.at(0, 8, 1.0), {}}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(valueAt(0) - 0.5) < 0.03; }));
	CHECK(valueAt(g_quarter) == Approx(0.75).margin(0.02));
	CHECK(valueAt(2 * g_quarter) == Approx(1.0).margin(0.02));

	// Shift while the drag goes on raises the parabola's exponent: an eighth of the way at half the time.
	gesture({{f.at(0, 0, 0.0), {}}, {f.at(0, 8, 0.25), {"shift"}}, {f.at(0, 8, 1.0), {}}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(valueAt(g_quarter) - 0.125) < 0.02; }));

	// Ctrl (Cmd) on a periodic curve changes its phase: the sine starts at its middle, a quarter of a period in.
	mode("sine");
	gesture({{f.at(0, 0, 0.0), {}}, {f.at(0, 4, 1.0), {}}, {f.at(0, 5, 1.0), {"ctrl"}}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(valueAt(0) - 0.5) < 0.02; }));
	CHECK(valueAt(g_sixteenth) == Approx(1.0).margin(0.02));

	// Shift+Ctrl on a square curve sets its pulse (a sawtooth): half a sixteenth of drag puts it at 5/8 of a
	// period, so the curve is low at half a period and high at three quarters of it.
	mode("square");
	gesture({{f.at(0, 0, 0.0), {}}, {f.at(0, 0.5, 0.5), {"shift", "ctrl"}}, {f.at(0, 8, 1.0), {}}});
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 9; }));
	CHECK(valueAt(g_quarter / 2) == Approx(0.0).margin(0.02));
	CHECK(valueAt(3 * g_quarter / 4) == Approx(1.0).margin(0.02));
	CHECK(valueAt(g_quarter) == Approx(0.0).margin(0.02)); // the period starts over

	// Shift alone sets the period freely, a multiple of the quantize grid with Snap on: the sine goes up and back
	// over the drag's two quarters, so it peaks at one quarter.
	mode("sine");
	gesture({{f.at(0, 0, 0.0), {}}, {f.at(0, 8, 1.0), {"shift"}}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(valueAt(g_quarter) - 1.0) < 0.02; }));
	CHECK(valueAt(g_quarter / 2) == Approx(0.5).margin(0.02));

	// A move that shapes the curve doesn't move the line's end: draw to an end first, then hold Alt (Opt) and move
	// up, and the start and the end rise by the same amount, so the whole curve moves (p. 1186).
	mode("parabola");
	gesture({{f.at(0, 0, 0.0), {}}, {f.at(0, 8, 0.5), {}}, {f.at(0, 8, 0.75), {"alt"}}});
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(valueAt(0) - 0.25) < 0.03 && std::abs(valueAt(2 * g_quarter) - 0.75) < 0.03; }));

	// Shift changes the exponent without moving the end: the end value stays, and the curve bends more.
	gesture({{f.at(0, 0, 0.0), {}}, {f.at(0, 8, 0.5), {}}, {f.at(0, 8, 0.75), {"shift"}}});
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(valueAt(2 * g_quarter) - 0.5) < 0.03 && std::abs(valueAt(g_quarter) - 0.0625) < 0.02; }));

	// Ctrl (Cmd) on the sine shifts its phase without moving the end position: the line still ends at the eighth
	// sixteenth, and starts three quarters of a period in (so at its start it is at its middle).
	mode("sine");
	gesture({{f.at(0, 0, 0.0), {}}, {f.at(0, 8, 1.0), {}}, {f.at(0, 11, 1.0), {"ctrl"}}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(valueAt(0) - 0.5) < 0.02 && valueAt(11 * g_sixteenth) < 0.0; }));
	CHECK(f.controllers().size() == 9); // the line ends at 8 sixteenths, not past the 11 the Ctrl move went to
}

TEST_CASE("the key editor's info line shows the selected controller event", "[ui]")
{
	// Reference manual p. 1181: with a controller event of a lane selected, the key editor's info line shows its
	// Type, Start position, Value, Channel and Curve Type; with a note selected last, the note's fields again. The
	// Value is the list editor's, in MIDI 1.0's units.
	Fixture f;
	const std::vector<uint64_t> notes = f.add({0, 4});
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	REQUIRE(
		f.app.waitUntil([&] { return f.elements(".controller-lane-type").at(0).at("text") == "Modulation (CC 1)"; }));
	// A controller at 0.1, a pitch bend, an RPN at its maximum and a program change, besides the modulation at 0.5.
	constexpr double maxController = 4294967295.0;
	Json controllers = Json::array();
	controllers.push_back({{"position", 4 * g_sixteenth}, {"number", 1}, {"value", 0.5}, {"channel", 3}});
	controllers.push_back({{"position", 6 * g_sixteenth}, {"number", 7}, {"value", 0.1}});
	controllers.push_back({{"position", 8 * g_sixteenth}, {"type", "pitchBend"},
		{"value", engine::midi::pitchBendFromMidi1(8192 + 4096) / maxController}});
	controllers.push_back({{"position", 10 * g_sixteenth}, {"type", "registered"}, {"number", 0}, {"value", 1.0}});
	controllers.push_back({{"position", 12 * g_sixteenth}, {"type", "program"}, {"number", 5}});
	const Json added = f.app.call("controller.add", {{"part", f.part}, {"controllers", std::move(controllers)}});
	std::vector<uint64_t> events;
	for (const Json& each : added.at("controllers"))
		events.push_back(each.at("id").get<uint64_t>());
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 1; }));
	const auto field = [&](const std::string& name)
	{
		const Json found = f.elements(".key-editor-info textdisplay[field=" + name + "]");
		return found.empty() ? std::string() : found.at(0).at("attributes").value("value", std::string());
	};

	// Selecting each event shows its fields; the Value each shows is remembered for the list editor below.
	f.tool("objectSelection");
	std::vector<std::pair<uint64_t, std::string>> shown; // the event and the Value it showed
	const std::vector<std::pair<uint64_t, std::string>> types = {{events[0], "Modulation (CC 1)"},
		{events[1], "Volume (CC 7)"}, {events[2], "Pitchbend"}, {events[3], "Pitch Bend Sensitivity (RPN 0/0)"},
		{events[4], "Program Change"}};
	for (const auto& entry : types)
	{
		const uint64_t id = entry.first;
		Json selection = Json::array();
		selection.push_back({{"part", f.part}, {"controller", id}});
		f.app.call("editor.set", {{"editor", "window"}, {"controllerSelection", std::move(selection)}});
		REQUIRE(f.app.waitUntil([&, name = entry.second] { return field("controllerType") == name; }));
		shown.emplace_back(id, field("controllerValue"));
	}
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-editor-info.empty").empty(); }));
	CHECK(f.elements(".key-editor-info .info-field[info-field=controllerType]:not(.unavailable)").size() == 1);
	CHECK(f.elements(".key-editor-info .info-field[info-field=pitch].unavailable").size() == 1);

	// The list editor shows the same values: 0.1 as 12, not 13; the RPN's 14 bits at its maximum; the pitch bend in
	// steps and the program change's program number in their Subtype.
	f.app.call("editor.set", {{"editor", "window"}, {"content", "list"}});
	const auto cell = [&](uint64_t id, const std::string& name)
	{
		const Json found =
			f.elements(".list-row[controller=" + std::to_string(id) + "] textdisplay[field=" + name + "]");
		return found.empty() ? std::string() : found.at(0).at("attributes").value("value", std::string());
	};
	REQUIRE(f.app.waitUntil([&] { return !cell(events[1], "value").empty(); }));
	for (const auto& entry : shown)
	{
		// The pitch bend and the program change show in the list's Subtype column, the rest in Main Value.
		const uint64_t id = entry.first;
		const std::string list = (id == events[2] || id == events[4]) ? cell(id, "subtype") : cell(id, "value");
		INFO("event " << id);
		CHECK(entry.second == list);
	}
	CHECK(shown[1].second == "12");    // 0.1 in MIDI 1.0's 0-127
	CHECK(shown[2].second == "4096");  // the pitch bend's steps
	CHECK(shown[3].second == "16383"); // the RPN's 14 bits at its maximum
	CHECK(shown[4].second == "5");     // the program change's program number

	// Back in the key editor: a click on the lane's event selects it, and the info line shows it.
	f.app.call("editor.set", {{"editor", "window"}, {"content", "key"}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(0) + " .controller-step").size() == 1; }));
	f.click(f.at(0, 5, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.view().at("controllerSelection").size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return field("controllerType") == "Modulation (CC 1)"; }));
	CHECK(field("controllerValue") == "64");
	CHECK(!field("controllerStart").empty());
	CHECK(field("controllerChannel") == "4"); // the modulation's channel 3
	const Json curve = test::selectOptions(f.app, ".key-editor-info select[field=curveType]", f.window);
	REQUIRE(curve.size() == 2);
	CHECK(curve.at(0).at("value") == "step");
	CHECK(curve.at(0).at("selected") == true);
	CHECK(curve.at(1).at("value") == "ramp");

	// A note selected last brings the note's fields back.
	f.app.call("editor.set", {{"editor", "window"}, {"selection", {{{"part", f.part}, {"note", notes[1]}}}}});
	REQUIRE(f.app.waitUntil([&] { return field("pitch") == engine::midi::pitchName(60); }));
	CHECK(f.elements(".key-editor-info .info-field[info-field=pitch]:not(.unavailable)").size() == 1);
	CHECK(f.elements(".key-editor-info .info-field[info-field=controllerType].unavailable").size() == 1);

	// The event selected again shows the controller's fields again.
	f.click(f.at(0, 5, 0.5));
	REQUIRE(f.app.waitUntil([&] { return field("controllerType") == "Modulation (CC 1)"; }));

	// Nothing selected leaves the info line empty.
	f.app.call(
		"editor.set", {{"editor", "window"}, {"selection", Json::array()}, {"controllerSelection", Json::array()}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".key-editor-info.empty").size() == 1; }));
}

TEST_CASE("the info line sets the curve type of the selected controller events", "[ui]")
{
	// #737, reference manual p. 1181: the info line's Curve Type field sets the curve type of the selected
	// controller events, several at once in one undo step; a type that cannot curve has no Curve Type.
	Fixture f;
	f.app.call("settings.set", {{"key", "midi.newControllerEvents"}, {"value", "step"}});
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	REQUIRE(
		f.app.waitUntil([&] { return f.elements(".controller-lane-type").at(0).at("text") == "Modulation (CC 1)"; }));
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				Json::array({{{"position", g_sixteenth}, {"number", 1}, {"value", 0.25}},
					{{"position", 2 * g_sixteenth}, {"type", "polyPressure"}, {"number", 60}, {"value", 0.5}},
					{{"position", 3 * g_sixteenth}, {"type", "registered"}, {"number", 0}, {"value", 0.5}},
					{{"position", 4 * g_sixteenth}, {"type", "program"}, {"number", 5}}})}});
	const std::vector<uint64_t> ids = {added.at("controllers").at(0).at("id").get<uint64_t>(),
		added.at("controllers").at(1).at("id").get<uint64_t>(), added.at("controllers").at(2).at("id").get<uint64_t>(),
		added.at("controllers").at(3).at("id").get<uint64_t>()};
	const std::string selector = ".key-editor-info select[field=curveType]";
	const auto options = [&] { return test::selectOptions(f.app, selector, f.window); };
	const auto selectedValue = [&]
	{
		for (const Json& option : options())
			if (option.at("selected").get<bool>())
				return option.at("value").get<std::string>();
		return std::string();
	};
	const auto curveOf = [&](uint64_t id)
	{
		for (const Json& event : f.controllers())
			if (event.at("id") == id)
				return event.value("curve", std::string("step"));
		return std::string();
	};
	const auto choose = [&](const std::string& value)
	{
		const Json list = options();
		int selectedIndex = -1;
		int foundIndex = -1;
		for (int i = 0; i < static_cast<int>(list.size()); ++i)
		{
			if (list.at(static_cast<size_t>(i)).at("selected").get<bool>())
				selectedIndex = i;
			if (list.at(static_cast<size_t>(i)).at("value") == value)
				foundIndex = i;
		}
		REQUIRE(selectedIndex >= 0);
		REQUIRE(foundIndex >= 0);
		if (selectedIndex == foundIndex)
			return;
		f.click(of(selector));
		for (int i = selectedIndex; i != foundIndex; i += foundIndex > selectedIndex ? 1 : -1)
			f.app.ui().key(f.window, foundIndex > selectedIndex ? "Down" : "Up");
		f.click(of(selector));
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	// The modulation, poly pressure and registered controller selected together.
	f.app.call("editor.set",
		{{"editor", "window"},
			{"controllerSelection",
				{{{"part", f.part}, {"controller", ids[0]}}, {{"part", f.part}, {"controller", ids[1]}},
					{{"part", f.part}, {"controller", ids[2]}}}}});
	const auto typeText = [&]
	{
		const Json found = f.elements(".key-editor-info textdisplay[field=controllerType]");
		return found.empty() ? std::string() : found.at(0).at("attributes").value("value", std::string());
	};
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return typeText() == "Modulation (CC 1)" &&
				f.elements(".key-editor-info .info-field[info-field=curveType].unavailable").empty() &&
				selectedValue() == "step";
		}));
	CHECK(options().size() == 2);
	CHECK(f.app.call("settings.get", {{"key", "midi.newControllerEvents"}}).at("value") == "step");
	REQUIRE(curveOf(ids[0]) == "step");
	const size_t steps = f.steps();
	choose("ramp");
	REQUIRE(f.app.waitUntil(
		[&] { return curveOf(ids[0]) == "ramp" && curveOf(ids[1]) == "ramp" && curveOf(ids[2]) == "ramp"; }));
	f.expectStep(steps, "Change controllers");
	REQUIRE(f.app.waitUntil([&] { return selectedValue() == "ramp"; }));
	// The program change's type cannot curve.
	f.app.call(
		"editor.set", {{"editor", "window"}, {"controllerSelection", {{{"part", f.part}, {"controller", ids[3]}}}}});
	REQUIRE(f.app.waitUntil(
		[&] { return f.elements(".key-editor-info .info-field[info-field=curveType].unavailable").size() == 1; }));
	// Back to the modulation: its ramp shows in the info line, and one undo puts them back to steps.
	f.app.call(
		"editor.set", {{"editor", "window"}, {"controllerSelection", {{{"part", f.part}, {"controller", ids[0]}}}}});
	REQUIRE(f.app.waitUntil([&] { return selectedValue() == "ramp"; }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil(
		[&] { return curveOf(ids[0]) == "step" && curveOf(ids[1]) == "step" && curveOf(ids[2]) == "step"; }));
}

TEST_CASE("double-clicking the handle between two controller events changes the curve type", "[ui]")
{
	// #737, reference manual p. 1181: a handle between two controller events changes the later one's curve
	// type from Step to Ramp and back when double-clicked, on continuous controllers and poly pressure.
	Fixture f;
	f.app.call("settings.set", {{"key", "midi.newControllerEvents"}, {"value", "step"}});
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				Json::array({{{"position", g_sixteenth}, {"number", 1}, {"value", 0.0}},
					{{"position", 2 * g_sixteenth}, {"number", 1}, {"value", 1.0}},
					{{"position", 3 * g_sixteenth}, {"type", "polyPressure"}, {"number", 60}, {"value", 0.25}},
					{{"position", 4 * g_sixteenth}, {"type", "polyPressure"}, {"number", 60}, {"value", 0.75}}})}});
	const uint64_t mod = added.at("controllers").at(1).at("id").get<uint64_t>();
	const uint64_t pressure = added.at("controllers").at(3).at("id").get<uint64_t>();
	f.app.call("editor.set",
		{{"editor", "window"},
			{"lanes", {{{"type", "controller"}, {"number", 1}}, {{"type", "polyPressure"}, {"number", 60}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-curve-handle").size() == 2; }));
	const auto curveOf = [&](uint64_t id)
	{
		for (const Json& event : f.controllers())
			if (event.at("id") == id)
				return event.value("curve", std::string("step"));
		return std::string();
	};
	const auto handle = [](uint64_t id)
	{ return R"(.controller-curve-handle[controller=")" + std::to_string(id) + R"("])"; };
	const auto handleCurve = [&](uint64_t id)
	{
		const Json found = f.elements(handle(id));
		return found.empty() ? std::string() : found.at(0).at("attributes").value("curve", std::string());
	};
	const auto doubleClick = [&](uint64_t id)
	{
		f.app.ui().click(f.window, of(handle(id)), ui::MouseButton::Left, 2, {});
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	// The modulation event's handle: Step to Ramp, with its line, and back to Step.
	doubleClick(mod);
	REQUIRE(f.app.waitUntil([&] { return curveOf(mod) == "ramp"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-area .controller-ramp").size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return handleCurve(mod) == "ramp"; }));
	doubleClick(mod);
	REQUIRE(f.app.waitUntil([&] { return curveOf(mod) == "step"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-area .controller-ramp").empty(); }));
	// The poly pressure lane has a handle too.
	doubleClick(pressure);
	REQUIRE(f.app.waitUntil([&] { return curveOf(pressure) == "ramp"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-area .controller-ramp").size() == 1; }));
}

TEST_CASE("dragging the handle on a ramp bends it into a curve", "[ui]")
{
	// #737, reference manual p. 1182: the handle of a ramp, moved up or down, turns it into a curve: the event's
	// bend, with the line drawn along the curve.
	Fixture f;
	f.app.call("settings.set", {{"key", "midi.newControllerEvents"}, {"value", "step"}});
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				Json::array({{{"position", 2 * g_sixteenth}, {"number", 1}, {"value", 0.2}},
					{{"position", 6 * g_sixteenth}, {"number", 1}, {"value", 0.8}, {"curve", "ramp"}},
					{{"position", 8 * g_sixteenth}, {"number", 1}, {"value", 0.5}}})}});
	const uint64_t ramp = added.at("controllers").at(1).at("id").get<uint64_t>();
	const uint64_t step = added.at("controllers").at(2).at("id").get<uint64_t>();
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-curve-handle").size() == 2; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-area .controller-ramp").size() == 1; }));
	const auto bendOf = [&](uint64_t id)
	{
		for (const Json& event : f.controllers())
			if (event.at("id") == id)
				return event.value("bend", 0.0);
		return -2.0;
	};
	const auto handle = [](uint64_t id)
	{ return R"(.controller-curve-handle[controller=")" + std::to_string(id) + R"("])"; };

	// Up: a curve above the straight line, drawn in pieces, and its handle is on the curve, above the middle.
	f.drag(of(handle(ramp)), f.at(0, 4, 0.8));
	REQUIRE(f.app.waitUntil([&] { return bendOf(ramp) > 0.5; }));
	f.settle(); // the drag's preview draws the curve before the project does
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-area .controller-ramp").size() == 16; }));
	CHECK(f.app.call("history.get").at("steps").back().at("action") == "Change controllers");
	// Down: below it.
	f.drag(of(handle(ramp)), f.at(0, 4, 0.2));
	REQUIRE(f.app.waitUntil([&] { return bendOf(ramp) < -0.5; }));
	f.settle();
	// Back to the middle of the straight line: straight, one line.
	f.drag(of(handle(ramp)), f.at(0, 4, 0.5));
	REQUIRE(f.app.waitUntil([&] { return bendOf(ramp) == 0.0; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-area .controller-ramp").size() == 1; }));
	// A drag of a step's handle changes nothing.
	const size_t steps = f.steps();
	f.drag(of(handle(step)), f.at(0, 7, 0.9));
	CHECK(bendOf(step) == 0.0);
	CHECK(f.steps() == steps);
}

TEST_CASE("dragging the handle on a ramp previews the curve before the release", "[ui]")
{
	// #2834, reference manual p. 1182: the line and its handle follow the drag, the engine hears of the bend only at
	// the release.
	Fixture f;
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				Json::array({{{"position", 2 * g_sixteenth}, {"number", 1}, {"value", 0.2}},
					{{"position", 6 * g_sixteenth}, {"number", 1}, {"value", 0.8}, {"curve", "ramp"}}})}});
	const uint64_t ramp = added.at("controllers").at(1).at("id").get<uint64_t>();
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	const std::string handle = R"(.controller-curve-handle[controller=")" + std::to_string(ramp) + R"("])";
	const std::string lines = ".controller-lane-area .controller-ramp";
	REQUIRE(f.app.waitUntil([&] { return f.elements(handle).size() == 1 && f.elements(lines).size() == 1; }));
	const auto height = [&] { return f.box(handle).at("y").get<double>(); };
	const auto bend = [&] { return f.controllers().at(1).value("bend", 0.0); };
	// Every piece of the curve is placed: its length is its width.
	const auto drawn = [&]
	{
		const Json pieces = f.elements(lines);
		return pieces.size() == 16 &&
			std::all_of(pieces.begin(), pieces.end(),
				[](const Json& piece) { return piece.at("box").at("width").get<double>() > 0.0; });
	};
	const size_t steps = f.steps();
	const double straight = height();

	f.app.ui().press(f.window, of(handle), ui::MouseButton::Left, {});
	f.app.ui().move(f.window, f.at(0, 4, 0.65));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(drawn());
	CHECK(height() < straight);
	// Out over the window's toolbar, where no mousemove reaches the lanes: the preview follows to the full bend.
	const double inside = height();
	f.app.ui().move(f.window, f.spare());
	f.app.shell().step(std::chrono::milliseconds(0));
	const double curved = height();
	CHECK(curved < inside);
	CHECK(f.steps() == steps);
	CHECK(bend() == 0.0);
	f.app.ui().release(f.window, f.spare(), ui::MouseButton::Left, {});
	f.expectStep(steps, "Change controllers");
	CHECK(bend() == 1.0);
	CHECK(drawn());
	f.settle();
	CHECK(height() == curved);

	// A drag back to where it started ends without a bend: the preview goes, and nothing changes.
	f.app.ui().press(f.window, of(handle), ui::MouseButton::Left, {});
	const Json box = f.box(handle);
	const ui::Target pressed{"", 0,
		ui::Point{static_cast<int>(std::lround(box.at("x").get<double>() + (box.at("width").get<double>() / 2.0))),
			static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() / 2.0)))}};
	f.app.ui().move(f.window, f.at(0, 4, 0.1));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(height() > straight);
	f.app.ui().move(f.window, pressed);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(height() == curved);
	f.app.ui().release(f.window, pressed, ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.steps() == steps + 1);
	CHECK(height() == curved);

	// A drag whose mouseup never came (released outside the window) ends without its bend at the next press.
	f.click(f.spare()); // so that the next press on the handle is not the second of a double click
	f.app.ui().press(f.window, of(handle), ui::MouseButton::Left, {});
	f.app.ui().move(f.window, f.at(0, 4, 0.1));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(height() > curved);
	// In the lane before its first event, at the height of the last move: the way there keeps the preview, so only the
	// press ends it.
	f.app.ui().press(f.window, f.at(0, 1, 0.1), ui::MouseButton::Left, {});
	f.app.ui().release(f.window, f.at(0, 1, 0.1), ui::MouseButton::Left, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(height() == curved);
	CHECK(drawn());
	CHECK(f.steps() == steps + 1);
}

TEST_CASE("a click off the center of a ramp's handle doesn't bend it", "[ui]")
{
	// #737: the bend follows how far the mouse moved since the press, not where it is released: a click or a double
	// click a few pixels off the handle's center leaves the bend at 0, and the double click only toggles the curve.
	Fixture f;
	f.app.call("settings.set", {{"key", "midi.newControllerEvents"}, {"value", "step"}});
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				Json::array({{{"position", 2 * g_sixteenth}, {"number", 1}, {"value", 0.2}},
					{{"position", 6 * g_sixteenth}, {"number", 1}, {"value", 0.8}, {"curve", "ramp"}}})}});
	const uint64_t ramp = added.at("controllers").at(1).at("id").get<uint64_t>();
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-curve-handle").size() == 1; }));
	const auto event = [&]
	{
		for (const Json& each : f.controllers())
			if (each.at("id") == ramp)
				return each;
		return Json::object();
	};
	const std::string handle = R"(.controller-curve-handle[controller=")" + std::to_string(ramp) + R"("])";
	const Json box = f.box(handle);
	const ui::Target off{"", 0,
		ui::Point{static_cast<int>(std::lround(box.at("x").get<double>() + (box.at("width").get<double>() / 2))),
			static_cast<int>(std::lround(box.at("y").get<double>() + (box.at("height").get<double>() / 2))) + 3}};
	const size_t steps = f.steps();
	f.click(off);
	f.app.shell().step(std::chrono::milliseconds(50));
	CHECK_FALSE(event().contains("bend"));
	CHECK(f.steps() == steps);
	f.app.ui().click(f.window, off, ui::MouseButton::Left, 2, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return event().value("curve", std::string("step")) == "step"; }));
	CHECK_FALSE(event().contains("bend"));
	CHECK(f.steps() == steps + 1);
}

TEST_CASE("the draw tool paints over the curve handle between two controller events", "[ui]")
{
	// #737: the curve handle only takes the object selection tool's double click; the draw tool's press on it reaches
	// the lane and paints there.
	Fixture f;
	f.app.call("settings.set", {{"key", "midi.newControllerEvents"}, {"value", "step"}});
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				Json::array({{{"position", g_sixteenth + (g_sixteenth / 2)}, {"number", 1}, {"value", 0.5}},
					{{"position", (3 * g_sixteenth) + (g_sixteenth / 2)}, {"number", 1}, {"value", 0.5}}})}});
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane").size() == 1; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-curve-handle").size() == 1; }));
	f.tool("draw");
	// The press lies on the handle, halfway between the two events.
	f.drag(f.at(0, 2.5, 0.5), f.at(0, 6.5, 0.2));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 6 && f.shows(0); }));
	// The paint replaced the second event and added events falling from 0.5 to 0.2.
	const std::vector<Json> painted = f.controllers();
	CHECK(painted.front().at("value").get<double>() == Approx(0.5).margin(0.03));
	CHECK(painted.back().at("value").get<double>() == Approx(0.24).margin(0.05));
}
TEST_CASE("the pitchbend lane's semitones grid, its Grid Settings and Snap Pitchbend Events", "[ui]")
{
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "pitchBend"}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane[lane-kind=pitchBend]").size() == 1; }));
	// No grid while the track's Show Semitones Grid is off.
	CHECK(f.elements(".semitone-line").empty());

	// On: the +/- 2 semitones of the default range (p. 1175), five lines, the middle one at the lane's half, each
	// labelled with its value.
	f.app.call("track.set", {{"track", f.track}, {"pitchbendGrid", {{"show", true}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".semitone-line").size() == 5; }));
	const Json laneBox = f.box(Fixture::area(0));
	const Json zeroBox = f.box(".semitone-line.zero");
	CHECK(std::abs(zeroBox.at("y").get<double>() -
			  (laneBox.at("y").get<double>() + (laneBox.at("height").get<double>() / 2.0))) < 2.0);
	std::vector<std::string> labels;
	for (const Json& label : f.elements(".semitone-label"))
		labels.push_back(label.at("text").get<std::string>());
	CHECK(labels == std::vector<std::string>{"-2", "-1", "0", "+1", "+2"});

	// Set up Grid (p. 1175) opens the Grid Settings pane filled from the track; OK sends the fields with track.set.
	f.click(of(".pitchbend-control[lane-action=setupGrid]"));
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#pitchbend-grid-dialog").empty(); }));
	CHECK(f.elements("#grid-show").at(0).at("attributes").contains("checked"));
	CHECK(f.elements("#grid-up").at(0).at("attributes").at("value") == "2");
	CHECK(f.elements("#grid-down").at(0).at("attributes").at("value") == "-2");
	CHECK(f.elements("#grid-link").at(0).at("attributes").contains("checked"));
	// Type 12 into Pitchbend Range: Up; with Link on, Down follows to -12 on OK.
	REQUIRE(f.app.waitUntil([&] { return f.visible("#grid-up"); }));
	f.app.ui().click(f.window, of("#grid-up"), ui::MouseButton::Left, 2, {});
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "12");
	f.app.ui().key(f.window, "Enter");
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click(of("#pitchbend-grid-dialog button[result=ok]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".semitone-line").size() == 25; }));
	const auto grid = [&f]
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("tracks"))
			if (each.at("id") == f.track)
				return each.at("pitchbendGrid");
		return Json();
	};
	CHECK(grid().at("up") == 12);
	CHECK(grid().at("down") == -12);
	CHECK(grid().at("show") == true);

	// With Link on, a changed Down range is the one that counts too (p. 1175): -5 makes Up 5.
	f.click(of(".pitchbend-control[lane-action=setupGrid]"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#grid-down"); }));
	f.app.ui().click(f.window, of("#grid-down"), ui::MouseButton::Left, 2, {});
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "-5");
	f.app.ui().key(f.window, "Enter");
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click(of("#pitchbend-grid-dialog button[result=ok]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".semitone-line").size() == 11; }));
	CHECK(grid().at("up") == 5);
	CHECK(grid().at("down") == -5);

	// Back to +/- 2 for the snapping below. Snap Pitchbend Events on the lane's button also shows the grid (p. 1174).
	f.app.call("track.set", {{"track", f.track}, {"pitchbendGrid", {{"show", false}, {"up", 2}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".semitone-line").empty(); }));
	f.click(of(".pitchbend-control[lane-action=snapPitchbend]"));
	REQUIRE(f.app.waitUntil([&] { return grid().at("snap") == true; }));
	CHECK(grid().at("show") == true);
	REQUIRE(f.app.waitUntil([&] { return f.elements(".semitone-line").size() == 5; }));
	CHECK(f.elements(".pitchbend-control.on").size() == 1);

	// The draw tool's events snap to the grid: 0.7 is 0.8 semitones up over 2, the nearest line +1, value 0.75.
	f.tool("draw");
	f.drag(f.at(0, 2.5, 0.7), f.at(0, 6.5, 0.7));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 5 && f.shows(0); }));
	for (const Json& event : f.controllers())
		CHECK(event.at("value").get<double>() == Approx(0.75).margin(0.03));

	// Snap off: the same paint stays at 0.7.
	f.click(of(".pitchbend-control[lane-action=snapPitchbend]"));
	REQUIRE(f.app.waitUntil([&] { return grid().at("snap") == false; }));
	f.drag(f.at(0, 2.5, 0.7), f.at(0, 6.5, 0.7));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 5 && f.shows(0); }));
	for (const Json& event : f.controllers())
		CHECK(event.at("value").get<double>() == Approx(0.7).margin(0.03));
}

TEST_CASE(
	"the lane menus mark the controllers with events, and each lane shows its value at the project cursor", "[ui]")
{
	Fixture f;
	f.app.call("note.add",
		{{"part", f.part},
			{"notes",
				{{{"position", 0}, {"length", g_sixteenth}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", g_sixteenth}, {"pitch", 62}, {"velocity", 1.0}}}}});
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"number", 7}, {"value", 1.0}},
					{{"position", g_quarter}, {"number", 7}, {"value", 0.0}},
					{{"position", 0}, {"type", "polyPressure"}, {"number", 64}, {"value", 0.5}}}}});
	f.app.call("editor.set",
		{{"editor", "window"}, {"lanes", {{{"type", "velocity"}}, {{"type", "controller"}, {"number", 7}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1) + " .controller-step").size() == 2; }));

	// A rhombus before the controllers that have events, and before the submenus that hold one (pp. 1161-1162).
	const auto marked = [&f](const std::string& item)
	{
		const Json found = f.elements(item);
		REQUIRE(!found.empty());
		const Json classes = found.at(0).value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "has-events") != classes.end();
	};
	for (const std::string menu : {"#controller-create-menu", "#controller-lane-menu", "#controller-lane-context-menu"})
	{
		INFO(menu);
		CHECK(marked(menu + R"( menuitem[lane-type=controller][lane-number="7"])"));
		CHECK(marked(menu + " menuitem[lane-type=polyPressure]")); // events of any pitch
		CHECK(!marked(menu + R"( menuitem[lane-type=controller][lane-number="1"])"));
		CHECK(!marked(menu + " menuitem[lane-type=pitchBend]"));
		CHECK(!marked(menu + " menuitem[lane-type=velocity]")); // notes aren't controller events
	}
	// Volume (CC 7) by name and in Continuous Controllers > CC 0-15, and Poly Pressure.
	CHECK(f.elements("#controller-create-menu menuitem.has-events").size() == 5);
	// The menus' new items when the MIDI Controller Setup hides a controller keep the marks.
	f.app.call("settings.set", {{"key", "ui.hiddenControllers"}, {"value", {20}}});
	REQUIRE(f.app.waitUntil([&]
		{ return f.elements(R"(#controller-create-menu menuitem[lane-type=controller][lane-number="20"])").empty(); }));
	for (const std::string menu : {"#controller-create-menu", "#controller-lane-menu", "#controller-lane-context-menu"})
	{
		INFO(menu);
		CHECK(marked(menu + R"( menuitem[lane-type=controller][lane-number="7"])"));
		CHECK(f.elements(menu + " menuitem.has-events").size() == 5);
	}
	f.app.call("controller.add",
		{{"part", f.part}, {"controllers", {{{"position", 0}, {"type", "pitchBend"}, {"value", 1.0}}}}});
	REQUIRE(f.app.waitUntil([&] { return marked("#controller-create-menu menuitem[lane-type=pitchBend]"); }));

	// Each lane's value at the project cursor below its menu (p. 1166), in the info line's units.
	const auto value = [&f](int lane)
	{
		const Json found =
			f.elements(R"(.controller-lane-header[lane=")" + std::to_string(lane) + R"("] .controller-lane-value)");
		return found.empty() ? std::string("none") : found.at(0).value("text", std::string());
	};
	REQUIRE(f.app.waitUntil([&] { return value(0) == "64" && value(1) == "127"; }));
	f.app.call("transport.locate", {{"position", 24000}}); // a quarter at 120 BPM, 48000 samples a second
	REQUIRE(f.app.waitUntil([&] { return value(0) == "127" && value(1) == "0"; }));
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "probability"}}, {{"type", "pitchBend"}}}}});
	REQUIRE(f.app.waitUntil([&] { return value(0) == "100%" && value(1) == "8191"; }));
	f.app.call("transport.locate", {{"position", 2 * 4 * 24000}}); // past the part
	REQUIRE(f.app.waitUntil([&] { return value(0).empty() && value(1).empty(); }));
}

TEST_CASE("a drag of the divider between the note display and the lanes sizes the lanes", "[ui]")
{
	Fixture f;
	f.app.shell().step(std::chrono::milliseconds(0));
	const auto height = [&f] { return f.box(".controller-lane-list").at("height").get<double>(); };
	const double before = height();
	const Json divider = f.box(".controller-lanes-divider");
	const int x = divider.at("x").get<int>() + (divider.at("width").get<int>() / 2);
	const int y = divider.at("y").get<int>() + (divider.at("height").get<int>() / 2);
	// Up makes the lanes higher (p. 1158), and the view keeps their height.
	f.drag({"", 0, ui::Point{x, y}}, {"", 0, ui::Point{x, y - 100}});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("lanesHeight").get<int>() > 0; }));
	CHECK(f.view().at("lanesHeight").get<double>() == Approx(before + 100).margin(2));
	REQUIRE(f.app.waitUntil([&] { return std::abs(height() - (before + 100)) <= 2; }));
	// The view's height is what the lanes have, also from editor.set.
	f.app.call("editor.set", {{"editor", "window"}, {"lanesHeight", 120}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(height() - 120) <= 0.5; }));
	f.app.call("editor.set", {{"editor", "window"}, {"lanesHeight", 0}});
	REQUIRE(f.app.waitUntil([&] { return std::abs(height() - before) <= 0.5; }));
}

TEST_CASE(
	"a drag of the divider up gives the lanes more than 60 % of the editor, down to a minimum for the notes", "[ui]")
{
	Fixture f;
	// High enough that the rows above the note display and its minimum are well under 40 % of the editor.
	f.growWindow();
	const auto top = [&f](const std::string& selector) { return f.box(selector).at("y").get<double>(); };
	const auto bottom = [&f](const std::string& selector)
	{ return f.box(selector).at("y").get<double>() + f.box(selector).at("height").get<double>(); };
	const auto height = [&f](const std::string& selector) { return f.box(selector).at("height").get<double>(); };
	const double editor = height(".key-editor");
	const double notesBefore = height(".key-editor-body");
	const Json divider = f.box(".controller-lanes-divider");
	const int x = divider.at("x").get<int>() + (divider.at("width").get<int>() / 2);
	const int y = divider.at("y").get<int>() + (divider.at("height").get<int>() / 2);
	// A drag far past what the editor can give: the lanes take the room, down to the note display's minimum.
	f.drag({"", 0, ui::Point{x, y}}, {"", 0, ui::Point{x, 2}});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("lanesHeight").get<int>() > 0; }));
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(height(".controller-lane-list") - f.view().at("lanesHeight").get<double>()) <= 1; }));
	const double lanes = f.view().at("lanesHeight").get<double>();
	// The notes keep a minimum, well under the 40 % they start from, and nothing runs out of the editor.
	CHECK(height(".key-editor-body") < 0.75 * notesBefore);
	const double notesMin = height(".key-editor-body");
	CHECK(notesMin >= 60);
	CHECK(height(".controller-lanes") > 0.6 * editor);
	CHECK(bottom(".controller-lanes") <= bottom(".key-editor") + 1);
	CHECK(top(".controller-lanes") >= bottom(".key-editor-body") - 1);
	// Back down, the lanes get lower again and the notes get their room.
	const Json moved = f.box(".controller-lanes-divider");
	const int movedY = moved.at("y").get<int>() + (moved.at("height").get<int>() / 2);
	f.drag({"", 0, ui::Point{x, movedY}}, {"", 0, ui::Point{x, movedY + 100}});
	REQUIRE(f.app.waitUntil([&] { return f.view().at("lanesHeight").get<double>() < lanes; }));
	REQUIRE(f.app.waitUntil([&] { return height(".key-editor-body") > notesMin + 50; }));
}

TEST_CASE("each lane's value at the project cursor follows the playback position", "[ui]")
{
	Fixture f;
	f.app.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"number", 7}, {"value", 1.0}},
					{{"position", g_quarter}, {"number", 7}, {"value", 0.0}}}}});
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 7}}}}});
	const auto value = [&f]
	{
		const Json found = f.elements(R"(.controller-lane-header[lane="0"] .controller-lane-value)");
		return found.empty() ? std::string("none") : found.at(0).value("text", std::string());
	};
	REQUIRE(f.app.waitUntil([&] { return value() == "127"; }));
	// Playing past the second event on the dummy device, offline: no transport.changed comes as the position moves.
	f.app.call("audio.setDevice", {{"blockSize", 128}, {"inputChannels", 0}});
	f.app.call("transport.play");
	f.app.call("audio.render", {{"frames", 30000}}); // a quarter is 24000 frames at 120 BPM
	REQUIRE(f.app.waitUntil([&] { return value() == "0"; }));
	f.app.call("transport.stop");
}

TEST_CASE("the Dynamics lane adds symbols and changes them with their menu, the wheel and Up and Down", "[ui]")
{
	// #737, reference manual pp. 1177-1178.
	Fixture f;
	f.add({0});
	const std::string item = "[lane-type=dynamics]";
	f.choose("#controller-lane-create", "#controller-create-menu menuitem" + item);
	REQUIRE(f.app.waitUntil([&] { return f.elements(Fixture::area(1)).size() == 1; }));
	CHECK(f.lanes()[1] == Json{{"type", "dynamics"}, {"number", 0}});
	const auto symbols = [&f]
	{
		std::vector<std::string> found;
		for (const Json& event : f.controllers())
			found.push_back(event.at("dynamics").get<std::string>());
		return found;
	};
	const auto shown = [&f](size_t index)
	{
		const Json steps = f.elements(".controller-step.symbol");
		return index < steps.size() ? steps.at(index).value("text", std::string()) : std::string();
	};
	using Symbols = std::vector<std::string>;

	// The draw tool inserts mezzo forte at the snapped position, also over an event before it, which lasts until there.
	f.tool("draw");
	f.click(f.at(1, 2.1, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.symbol").size() == 1; }));
	f.click(f.at(1, 8.1, 0.2));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.symbol").size() == 2; }));
	CHECK(symbols() == Symbols{"mf", "mf"});
	CHECK(f.controllers()[0].at("position") == 2 * g_sixteenth);
	CHECK(f.controllers()[1].at("position") == 8 * g_sixteenth);
	CHECK(shown(0) == "mf");
	const Json first = f.elements(".controller-step.symbol").at(0).at("box");
	const Json second = f.elements(".controller-step.symbol").at(1).at("box");
	CHECK(first.at("x").get<double>() + first.at("width").get<double>() ==
		Approx(second.at("x").get<double>()).margin(1.5));
	CHECK(first.at("height").get<double>() == Approx(f.box(Fixture::area(1)).at("height").get<double>()).margin(2.0));

	// The triangle's menu chooses another symbol.
	f.tool("objectSelection");
	const uint64_t firstId = f.controllers()[0].at("id").get<uint64_t>();
	const std::string event = ".controller-step[controller=\"" + std::to_string(firstId) + "\"]";
	f.click(f.at(1, 5.0, 0.3));
	REQUIRE(f.app.waitUntil([&] { return f.elements(event + ".selected").size() == 1; }));
	const auto info = [&f](const std::string& field)
	{ return f.elements("textdisplay[field=" + field + "]").at(0).at("attributes").value("value", ""); };
	CHECK(info("controllerType") == "Dynamics");
	CHECK(info("controllerValue") == "mf");
	CHECK(info("controllerChannel").empty());
	f.choose(event + " .articulation-menu-arrow", "#controller-dynamics-menu menuitem[lane-dynamics=\"8\"]");
	REQUIRE(f.app.waitUntil([&] { return symbols() == Symbols{"fff", "mf"}; }));
	REQUIRE(f.app.waitUntil([&] { return shown(0) == "fff"; }));

	// Several selected ones change by the same steps, each from its own symbol, up to the list's end.
	f.click(f.at(1, 12.0, 0.3), {"shift"});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.symbol.selected").size() == 2; }));
	f.app.ui().key(f.window, "Up");
	REQUIRE(f.app.waitUntil([&] { return symbols() == Symbols{"ffff", "f"}; }));
	REQUIRE(f.app.waitUntil([&] { return shown(0) == "ffff" && shown(1) == "f"; }));
	f.app.ui().key(f.window, "Up");
	REQUIRE(f.app.waitUntil([&] { return symbols() == Symbols{"ffff", "ff"}; }));
	REQUIRE(f.app.waitUntil([&] { return shown(1) == "ff"; }));
	f.app.ui().key(f.window, "Down");
	REQUIRE(f.app.waitUntil([&] { return symbols() == Symbols{"fff", "f"}; }));
	REQUIRE(f.app.waitUntil([&] { return shown(0) == "fff" && shown(1) == "f"; }));
	CHECK(f.midiPart().at("notes").at(0).at("pitch") == 60); // the keys left the notes alone
	// Presses that come faster than the project read that shows the last step each count.
	f.app.ui().key(f.window, "Down");
	f.app.ui().key(f.window, "Down");
	REQUIRE(f.app.waitUntil([&] { return symbols() == Symbols{"f", "mp"}; }));
	f.app.ui().key(f.window, "Up");
	f.app.ui().key(f.window, "Up");
	REQUIRE(f.app.waitUntil([&] { return symbols() == Symbols{"fff", "f"}; }));
	REQUIRE(f.app.waitUntil([&] { return shown(0) == "fff" && shown(1) == "f"; }));

	// The wheel over one that isn't selected changes that one.
	f.click(f.at(1, 0.5, 0.3)); // beside the events
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.symbol.selected").empty(); }));
	f.app.ui().wheel(f.window, f.at(1, 12.0, 0.3), 0.0F, 1.0F);
	REQUIRE(f.app.waitUntil([&] { return symbols() == Symbols{"fff", "mf"}; }));
	REQUIRE(f.app.waitUntil([&] { return shown(1) == "mf"; }));
	f.app.ui().wheel(f.window, f.at(1, 12.0, 0.3), 0.0F, 1.0F);
	f.app.ui().wheel(f.window, f.at(1, 12.0, 0.3), 0.0F, 1.0F);
	REQUIRE(f.app.waitUntil([&] { return symbols() == Symbols{"fff", "p"}; }));
	REQUIRE(f.app.waitUntil([&] { return shown(1) == "p"; }));

	// A rectangle selects what starts in it, whatever its height, and opens no controller event editor (p. 1187).
	f.drag(f.at(1, 0.5, 0.2), f.at(1, 9.0, 0.4));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.symbol.selected").size() == 2; }));
	CHECK(f.elements(".controller-event-editor.open").empty());

	// The list editor lists them with their symbols.
	f.app.call("editor.set", {{"editor", "window"}, {"content", "list"}});
	const std::string row = ".list-row[controller=\"" + std::to_string(firstId) + "\"]";
	REQUIRE(f.app.waitUntil([&] { return f.elements(row).size() == 1; }));
	CHECK(f.elements(row + " .list-type").at(0).at("text") == "Dynamics");
	CHECK(f.elements(row + " textdisplay[field=attributes]").at(0).value("text", "") == "fff");
}

TEST_CASE("the Dynamics lane's Map button and Dynamics Mapping Setup set the track's dynamics mapping", "[ui]")
{
	// #737, reference manual pp. 1178-1179.
	Fixture f;
	f.app.call("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "dynamics"}}}}});
	const std::string map = ".pitchbend-control[lane-action=mapDynamics]";
	REQUIRE(f.app.waitUntil([&] { return f.visible(map); }));
	const auto mapping = [&f]
	{
		const Json project = f.app.call("project.get");
		for (const Json& each : project.at("tracks"))
			if (each.at("id") == f.track)
				return each.at("dynamicsMapping");
		return Json();
	};
	f.click(of(map));
	REQUIRE(f.app.waitUntil([&] { return mapping().at("active") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(map + ".on").size() == 1; }));
	f.app.call("track.set",
		{{"track", f.track},
			{"dynamicsMapping",
				{{"sendVolume", "cc7"}, {"sendController", 2}, {"levels", {{"pp", {{"velocity", 33}}}}}}}});

	// The setup, from the lane's button, shows the track's mapping; Initialize fills the table for the range chosen.
	f.settle();
	f.click(of(".pitchbend-control[lane-action=setupDynamics]"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#dynamics-velocity-pp"); }));
	const auto value = [&f](const std::string& id) { return f.elements(id).at(0).at("attributes").value("value", ""); };
	CHECK(value("#dynamics-velocity-pp") == "33");
	CHECK(value("#dynamics-send-volume") == "cc7");
	CHECK(value("#dynamics-send-controller") == "2");
	CHECK(f.elements("#dynamics-active").at(0).at("attributes").contains("checked"));
	f.click(of("#dynamics-range")); // the list's first option is pp-ff
	f.app.ui().key(f.window, "Up");
	f.app.ui().key(f.window, "Enter");
	REQUIRE(f.app.waitUntil([&] { return value("#dynamics-range") == "pp-ff"; }));
	f.click(of("#dynamics-initialize"));
	const Json levels = f.app.call("dynamics.levels", {{"range", "pp-ff"}}).at("levels");
	const std::string velocity = std::to_string(levels.at("pppp").at("velocity").get<int>());
	REQUIRE(f.app.waitUntil([&] { return value("#dynamics-velocity-pppp") == velocity; }));
	f.click(of("label[for=dynamics-change-velocities]"));
	f.click(of("#dynamics-ok"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#dynamics-mapping-dialog").empty(); }));
	CHECK(mapping() ==
		Json({{"active", true}, {"changeVelocities", false}, {"sendVolume", "cc7"}, {"sendController", 2},
			{"levels", levels}}));

	// From the Controller Lane Setup menu too, and Cancel changes nothing.
	f.choose("#controller-lane-setup", "#controller-setup-menu menuitem[lane-action=setupDynamics]");
	REQUIRE(f.app.waitUntil([&] { return f.visible("#dynamics-initialize"); }));
	const Json before = mapping();
	f.click(of("#dynamics-initialize"));
	f.click(of("#dynamics-cancel"));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#dynamics-mapping-dialog").empty(); }));
	CHECK(mapping() == before);
}

TEST_CASE("the SysEx lane shows a part's messages, adds them and opens the MIDI SysEx Editor", "[ui]")
{
	// #737, reference manual p. 1158.
	Fixture f;
	const Json added = f.app.call("controller.add",
		{{"part", f.part},
			{"controllers", {{{"position", 0}, {"type", "sysEx"}, {"data", {0xF0, 0x41, 0x10, 0xF7}}}}}});
	f.add({0}); // once its velocity shows, the editor has the event added before
	f.choose("#controller-lane-create", "#controller-create-menu menuitem[lane-action=showUsed]");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.symbol").size() == 1; }));
	CHECK(f.lanes()[1] == Json{{"type", "sysEx"}, {"number", 0}});
	CHECK(f.elements(".controller-lane-type").at(1).at("text") == "SysEx");
	CHECK(f.elements(".controller-step.symbol").at(0).at("text") == "F0 41 10 F7");

	f.tool("draw");
	f.click(f.at(1, 8.1, 0.5));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-step.symbol").size() == 2; }));
	CHECK(f.controllers()[1].at("data") == Json({0xF0, 0xF7}));
	CHECK(f.controllers()[1].at("position") == 8 * g_sixteenth);

	// The triangle opens the MIDI SysEx Editor (p. 1258) for the message.
	f.tool("objectSelection");
	const std::string event = ".controller-step[controller=\"" +
		std::to_string(added.at("controllers").at(0).at("id").get<uint64_t>()) + "\"]";
	f.click(f.at(1, 4.0, 0.3));
	REQUIRE(f.app.waitUntil([&] { return f.elements(event + ".selected").size() == 1; }));
	f.click(of(event + " .articulation-menu-arrow"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#sysex-editor-delete"); }));
	CHECK(f.elements("#sysex-editor-bytes .sysex-byte").size() == 4);
	f.click(of("#sysex-editor-delete"));
	f.click(of("#sysex-editor-ok"));
	REQUIRE(f.app.waitUntil([&] { return f.controllers()[0].at("data") == Json({0xF0, 0x10, 0xF7}); }));

	// A drag of an event changes nothing, and the erase tool removes it.
	const size_t steps = f.steps();
	f.drag(f.at(1, 4.0, 0.3), f.at(1, 4.0, 0.9));
	f.settle();
	CHECK(f.steps() == steps);
	f.tool("erase");
	f.click(f.at(1, 4.0, 0.3));
	REQUIRE(f.app.waitUntil([&] { return f.controllers().size() == 1; }));
	CHECK(f.controllers()[0].at("data") == Json({0xF0, 0xF7}));
}

TEST_CASE("the controller lanes take their names, controls and menus from the string table", "[ui]")
{
	Fixture f(true);
	const auto pseudo = [](const char* text) { return ui::pseudoLocalize(text); };
	// The whole set of lanes at once: the named types, the ones of a pitch and of a controller, and the lane whose
	// names are the track's articulation map, which stays as the user typed it.
	const Json map = f.app.call("articulationMap.add",
		{{"name", "Strings"}, {"articulations", {{{"name", "Arco"}, {"type", "direction"}, {"group", 0}}}},
			{"slots", {{{"name", "Arco"}}}}});
	f.app.call("track.set", {{"track", f.track}, {"articulationMap", map.at("map").at("id")}});
	f.app.call("editor.set",
		{{"editor", "window"},
			{"lanes",
				{{{"type", "velocity"}}, {{"type", "pitchBend"}}, {{"type", "dynamics"}},
					{{"type", "polyPressure"}, {"number", 64}}, {{"type", "controller"}, {"number", 11}},
					{{"type", "articulations"}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.elements(".controller-lane-type").size() == 6; }));

	// The footer's buttons, each lane's name beside its value and its own controls, and the articulation's names.
	f.audit(".controller-lanes-footer");
	f.audit(".controller-lane-list");
	CHECK(f.elements("#controller-lane-create").at(0).at("attributes").value("title", "") ==
		pseudo("Create Controller Lane"));
	CHECK(f.elements("#controller-lane-setup").at(0).at("attributes").value("title", "") ==
		pseudo("Controller Lane Setup"));
	CHECK(f.text(".controller-lane[lane-kind=dynamics] .controller-lane-type") == pseudo("Dynamics"));
	CHECK(f.text(".controller-lane[lane-kind=pitchBend] .controller-lane-type") == pseudo("Pitchbend"));
	// A poly pressure lane's name takes the pitch that the lane shows, which stays as it is.
	std::string named = pseudo("Poly Pressure {pitch}");
	REQUIRE(named.find("{pitch}") != std::string::npos);
	CHECK(f.text(".controller-lane[lane-kind=polyPressure] .controller-lane-type") ==
		named.replace(named.find("{pitch}"), 7, engine::midi::pitchName(64)));
	CHECK(f.text(".pitchbend-control[lane-action=snapPitchbend]") == pseudo("Snap"));
	CHECK(f.elements(".pitchbend-control[lane-action=snapPitchbend]").at(0).at("attributes").value("title", "") ==
		pseudo("Snap Pitchbend Events"));
	CHECK(f.text(".pitchbend-control[lane-action=setupGrid]") == pseudo("Grid"));
	CHECK(f.elements(".pitchbend-control[lane-action=setupGrid]").at(0).at("attributes").value("title", "") ==
		pseudo("Set up Grid"));
	CHECK(f.text(".pitchbend-control[lane-action=mapDynamics]") == pseudo("Map"));
	CHECK(f.elements(".pitchbend-control[lane-action=mapDynamics]").at(0).at("attributes").value("title", "") ==
		pseudo("Dynamics Mapping"));
	CHECK(f.text(".pitchbend-control[lane-action=setupDynamics]") == pseudo("Set"));
	CHECK(f.elements(".pitchbend-control[lane-action=setupDynamics]").at(0).at("attributes").value("title", "") ==
		pseudo("Set up Dynamic Mapping"));
	CHECK(f.elements(".articulation-control[lane-action=collapseGroups]").at(0).at("attributes").value("title", "") ==
		pseudo("Collapse All Groups"));
	// The lanes' own menus: the lane's type menu with the named controllers, the one that creates a lane, the lane's
	// context menu, the setup with its presets and the type of new events, a pitch and the dynamics symbols.
	for (const char* menu :
		{"#controller-lane-menu", "#controller-create-menu", "#controller-lane-context-menu", "#controller-setup-menu",
			"#controller-pitch-menu", "#controller-dynamics-menu", "#controller-articulation-menu"})
	{
		INFO(menu);
		f.audit(menu);
	}
	CHECK(f.text("#controller-lane-menu menuitem[lane-type=velocity]") == pseudo("Velocity"));
	CHECK(f.text("#controller-lane-menu menuitem[lane-type=program]") == pseudo("Program Change"));
	CHECK(f.text("#controller-lane-menu menuitem[lane-action=selectAll]") == pseudo("Select All Events on Lane"));
	CHECK(f.text("#controller-lane-context-menu menuitem[lane-action=cut]") == pseudo("Cut"));
	CHECK(f.text("#controller-lane-context-menu menuitem[lane-action=pasteAtOrigin]") == pseudo("Paste at Origin"));
	CHECK(f.text("#controller-create-menu menuitem[lane-action=velocityOnly]") == pseudo("Show Velocity Lane Only"));
	CHECK(f.text("#controller-create-menu menuitem[lane-action=toggle]") == pseudo("Show/Hide Controller Lanes"));
	CHECK(f.text("#controller-setup-menu menuitem[lane-action=addPreset]") == pseudo("Add Preset..."));
	CHECK(f.text("#controller-setup-menu menuitem[lane-curve=\"step\"]") == pseudo("Step"));
	CHECK(f.text("#controller-setup-menu menuitem[lane-curve=\"ramp\"]") == pseudo("Ramp"));
	CHECK(f.text("#controller-setup-menu #controller-available") == pseudo("Set up Available Controllers..."));
	CHECK(f.text("#controller-setup-menu menuitem[lane-action=setupDynamics]") == pseudo("Set up Dynamic Mapping..."));
}
