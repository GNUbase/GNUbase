// SPDX-License-Identifier: GPL-3.0-or-later
// The pattern editor in the app (#181, docs/features/pattern-editor.md), driven with ui::Automation as MCP's UI tools
// drive it: the step lanes of a pattern event's pattern, the draw and step selection tools, the lane controls, the
// parameter lane, the toolbar's settings and pattern management. tests/patterns_tests.cpp checks the engine's side.
#include "engine/time/tempomap.h"
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/midieditor.h"
#include "ui/patterneditor.h"
#include "ui/rmlui.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_bar = 4 * time::g_ticksPerQuarter;

	ui::Target of(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	std::string cell(int pitch, int index)
	{
		return ".pattern-lane[pitch=\"" + std::to_string(pitch) + "\"] .pattern-step[index=\"" + std::to_string(index) +
			"\"]";
	}

	// Moves the UI's clock on a second, so that a click or press after the one before is no double click.
	void advanceUi()
	{
		if (auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface()))
			clock->advance(1.0);
	}

	// An instrument track with a one-bar pattern event of a new drum pattern, open in the editor window.
	struct Fixture
	{
		explicit Fixture(bool pseudoLocalized = false) : app({1200, 800}, pseudoLocalized)
		{
			track = app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
			pattern = app.call("pattern.add", {{"track", track}}).at("pattern").at("id").get<uint64_t>();
			part =
				app.call("midiPart.add",
					   {{"track", track}, {"position", 0}, {"length", g_bar}, {"name", "Beat"}, {"pattern", pattern}})
					.at("part")
					.at("id")
					.get<uint64_t>();
			app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part})}});
			REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
			window = app.appUi().editorWindowId();
			REQUIRE(app.waitUntil([&] { return elements(".pattern-editor .pattern-step").size() == 64; }));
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

		std::string text(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.empty() ? "" : found.at(0).value("text", "");
		}

		Json patternJson(uint64_t id = 0)
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("patterns"))
				if (each.at("id") == (id != 0 ? id : pattern))
					return each;
			return nullptr;
		}

		// The lane of that pitch, null for none.
		Json lane(int pitch)
		{
			const Json json = patternJson();
			for (const Json& each : json.at("lanes"))
				if (each.at("pitch") == pitch)
					return each;
			return nullptr;
		}

		// The indexes of the steps of the lane of that pitch.
		std::vector<int> steps(int pitch)
		{
			std::vector<int> indexes;
			const Json found = lane(pitch);
			if (found.is_object())
				for (const Json& step : found.at("steps"))
					indexes.push_back(step.at("index").get<int>());
			return indexes;
		}

		// Waits until the editor has the pattern as the engine has it: it hears of a change and then asks for the
		// project, which takes a while in sanitized builds.
		void settle()
		{
			REQUIRE(app.waitUntil(
				[&]
				{
					ui::MidiEditor* shown = app.appUi().editorWindow();
					const ui::PatternEditor* editor = shown != nullptr ? shown->patternEditor() : nullptr;
					if (editor == nullptr)
						return false;
					const Json expected = patternJson();
					for (const Json& each : editor->project().value("patterns", Json::array()))
						if (each.at("id") == pattern)
							return each == expected;
					return false;
				}));
		}

		void click(const ui::Target& target, int count = 1, const std::vector<std::string>& modifiers = {})
		{
			app.ui().click(window, target, ui::MouseButton::Left, count, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		ui::Target center(const std::string& selector, double down = 0.5)
		{
			const Json box = elements(selector).at(0).at("box");
			return {"", 0,
				ui::Point{
					static_cast<int>(std::lround(box.at("x").get<double>() + (box.at("width").get<double>() / 2))),
					static_cast<int>(
						std::lround(box.at("y").get<double>() + (box.at("height").get<double>() * down)))}};
		}

		// A point inside the element, inset pixels from its right or left edge, vertically at down.
		ui::Target edge(const std::string& selector, double inset, bool left, double down = 0.5)
		{
			const Json box = elements(selector).at(0).at("box");
			return {"", 0,
				ui::Point{static_cast<int>(std::lround(
							  box.at("x").get<double>() + (left ? inset : box.at("width").get<double>() - inset))),
					static_cast<int>(
						std::lround(box.at("y").get<double>() + (box.at("height").get<double>() * down)))}};
		}

		bool visible(const std::string& selector)
		{
			const Json found = elements(selector);
			return !found.empty() && found.at(0).value("visible", false);
		}

		void rightClick(const ui::Target& target, const std::vector<std::string>& modifiers = {})
		{
			app.ui().click(window, target, ui::MouseButton::Right, 1, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		test::UiApp app;
		std::optional<ui::WindowId> window;
		uint64_t track = 0;
		uint64_t pattern = 0;
		uint64_t part = 0;
	};
}

TEST_CASE("the pattern editor shows a pattern event's step lanes, and the draw tool adds and removes steps", "[ui]")
{
	Fixture f;
	CHECK(f.app.call("editor.get", {{"editor", "window"}}).at("content") == "pattern");
	CHECK(f.elements(".pattern-lane").size() == 4);
	CHECK(f.text(".pattern-lane[pitch=\"36\"] .pattern-lane-name") == "Bass Drum 1");
	CHECK(f.text("#pattern-select") == "Pattern 1");
	CHECK(f.text("#pattern-length") == "16 Steps");
	CHECK(f.has(".pattern-mode[pattern-mode=drum]", "checked"));
	CHECK(f.has(".pattern-tool[pattern-tool=draw]", "checked"));

	// A click adds a step, another removes it (p. 923).
	f.click(of(cell(38, 4)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{4}; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(38, 4), "on"); }));
	f.click(of(cell(38, 4)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(38).empty(); }));
	// A drag to the right adds a series of steps, in one undo step.
	f.app.ui().drag(f.window, f.center(cell(36, 0)), f.center(cell(36, 3)));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 1, 2, 3}; }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return !f.has(cell(36, 0), "on"); }));
	CHECK(f.steps(36).empty());
}

TEST_CASE("a draw gesture keeps its steps when the project changes under it, and a refused one goes", "[ui]")
{
	Fixture f;
	// A change from elsewhere while the gesture goes on, e.g. a script's, doesn't drop the steps it drew (#1040).
	f.app.ui().press(f.window, f.center(cell(36, 0)), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.has(cell(36, 0), "on"));
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"swing", 0.5}});
	f.settle();
	f.app.ui().move(f.window, f.center(cell(36, 1)));
	f.app.ui().move(f.window, f.center(cell(36, 2)));
	f.app.ui().release(f.window, f.center(cell(36, 2)), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 1, 2}; });
	REQUIRE(f.steps(36) == std::vector<int>{0, 1, 2});
	CHECK(f.patternJson().at("swing") == 0.5);

	// Steps that changed meanwhile on the lanes the gesture doesn't edit stay as the engine has them (#1091).
	f.app.ui().press(f.window, f.center(cell(42, 0)), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.has(cell(42, 0), "on"));
	Json lanes = f.patternJson().at("lanes");
	for (Json& each : lanes)
		if (each.at("pitch") == 38)
			each["steps"] = {{{"index", 8}}};
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"lanes", lanes}});
	f.settle();
	f.app.ui().move(f.window, f.center(cell(42, 1)));
	f.app.ui().release(f.window, f.center(cell(42, 1)), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.waitUntil([&] { return f.steps(42) == std::vector<int>{0, 1}; });
	REQUIRE(f.steps(42) == std::vector<int>{0, 1});
	CHECK(f.steps(38) == std::vector<int>{8});
	CHECK(f.steps(36) == std::vector<int>{0, 1, 2});
	f.app.call("history.undo");
	CHECK(f.steps(42).empty());
	CHECK(f.steps(38) == std::vector<int>{8});

	// Steps the pattern no longer has room for are refused: the editor shows the engine's pattern again.
	f.app.ui().press(f.window, f.center(cell(38, 4)), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"length", 4}});
	f.settle();
	f.app.ui().release(f.window, f.center(cell(38, 4)), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".pattern-lane[pitch=\"38\"] .pattern-step").size() == 4; }));
	CHECK(f.steps(38).empty());
	CHECK(f.text("#pattern-length") == "4 Steps");
}

TEST_CASE("a project read before the editor's last pattern.set doesn't undo it", "[ui]")
{
	Fixture f;
	ui::PatternEditor* editor = f.app.appUi().editorWindow()->patternEditor();
	REQUIRE(editor != nullptr);
	const Json old = editor->project();
	const Json view = f.app.call("editor.get", {{"editor", "window"}});
	f.click(of(cell(36, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0}; }));
	f.settle();
	// A project that was read before it shows after it, e.g. a project.get answered before it, or the project the
	// editor has with a newer view (#1202): the lanes sent stay, and the next gesture keeps them.
	editor->show(old, view, 0);
	CHECK(f.has(cell(36, 0), "on"));
	f.click(of(cell(38, 4)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{4}; }));
	CHECK(f.steps(36) == std::vector<int>{0});
	f.settle();
	// The same while a gesture goes on: it doesn't take the other lanes from that project.
	f.app.ui().press(f.window, f.center(cell(42, 0)), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	editor->show(old, view, 0);
	f.app.ui().release(f.window, f.center(cell(42, 0)), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(42) == std::vector<int>{0}; }));
	CHECK(f.steps(36) == std::vector<int>{0});
	CHECK(f.steps(38) == std::vector<int>{4});
}

TEST_CASE("a gesture right after Double Length keeps the lanes it sent", "[ui]")
{
	Fixture f;
	ui::PatternEditor* editor = f.app.appUi().editorWindow()->patternEditor();
	REQUIRE(editor != nullptr);
	f.click(of(cell(36, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0}; }));
	f.settle();
	const Json old = editor->project();
	const Json view = f.app.call("editor.get", {{"editor", "window"}});
	f.click(of("#pattern-double-length"));
	REQUIRE(f.app.waitUntil([&] { return f.patternJson().at("length") == 32; }));
	// A project read before Double Length's pattern.set shows after it (#1347): the lanes it sent stay, and the next
	// gesture keeps them.
	editor->show(old, view, 0);
	CHECK(f.has(cell(36, 16), "on"));
	f.click(of(cell(38, 20)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{20}; }));
	CHECK(f.steps(36) == std::vector<int>{0, 16});
	CHECK(f.patternJson().at("length") == 32);
	// That project shown once more after the gesture still has the length Double Length sent (#1410).
	editor->show(old, view, 0);
	CHECK(f.text("#pattern-length") == "32 Steps");
	CHECK(f.elements(".pattern-lane[pitch=\"36\"] .pattern-step").size() == 32);
	CHECK(f.has(cell(36, 16), "on"));
	CHECK(f.has(cell(38, 20), "on"));
}

TEST_CASE("a gesture right after a mode switch edits the pattern as the engine has it", "[ui]")
{
	Fixture f;
	ui::PatternEditor* editor = f.app.appUi().editorWindow()->patternEditor();
	REQUIRE(editor != nullptr);
	f.click(of(cell(36, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0}; }));
	f.settle();
	const Json old = editor->project();
	const Json view = f.app.call("editor.get", {{"editor", "window"}});
	// Switching from drum to melodic mode clears the lanes (p. 913).
	f.click(of(".pattern-mode[pattern-mode=poly]"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".pattern-mode[pattern-mode=poly]", "checked"); }));
	REQUIRE(f.patternJson().at("lanes").empty());
	// A project read before the switch shows after it (#1410): the pattern shows as the engine has it, without the
	// lanes, and the next gesture doesn't bring them back.
	editor->show(old, view, 0);
	CHECK(f.has(".pattern-mode[pattern-mode=poly]", "checked"));
	CHECK_FALSE(f.has(cell(36, 0), "on"));
	f.click(of(cell(60, 4)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{4}; }));
	CHECK(f.patternJson().at("lanes").size() == 1);
	CHECK(f.patternJson().at("mode") == "poly");
}

TEST_CASE("the pattern editor takes no edit of the steps before a mode switch's answer", "[ui]")
{
	Fixture f;
	f.click(of(cell(36, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0}; }));
	f.settle();
	// The answer comes only in a step: the click on a step goes while the switch is out, with the drum lanes still
	// shown, and doesn't bring them back into the cleared melodic pattern (#1410).
	f.app.ui().click(f.window, of(".pattern-mode[pattern-mode=poly]"), ui::MouseButton::Left, 1, {});
	f.app.ui().click(f.window, of(cell(36, 4)), ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".pattern-mode[pattern-mode=poly]", "checked"); }));
	f.settle();
	CHECK(f.patternJson().at("mode") == "poly");
	CHECK(f.patternJson().at("lanes").empty());
	CHECK(f.elements(".pattern-step.on").empty());
}

TEST_CASE("while a mode switch is out, the editor neither edits the lanes nor shows them in the new mode", "[ui]")
{
	Fixture f;
	ui::PatternEditor* editor = f.app.appUi().editorWindow()->patternEditor();
	REQUIRE(editor != nullptr);
	f.click(of(cell(36, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0}; }));
	f.settle();
	const Json old = editor->project();
	const Json view = f.app.call("editor.get", {{"editor", "window"}});
	// The answer comes only in a step: the mute goes while the switch is out. It doesn't show, and doesn't bring the
	// drum lanes back into the cleared melodic pattern (#1532, #1535).
	const std::string mute = ".pattern-lane[pitch=\"38\"] .pattern-lane-mute";
	f.app.ui().click(f.window, of(".pattern-mode[pattern-mode=poly]"), ui::MouseButton::Left, 1, {});
	f.app.ui().click(f.window, of(mute), ui::MouseButton::Left, 1, {});
	CHECK_FALSE(f.has(mute, "checked"));
	// A project read before the switch shows as it is until the answer, not its drum lanes as rows of melodic mode.
	editor->show(old, view, 0);
	CHECK(f.has(".pattern-mode[pattern-mode=drum]", "checked"));
	CHECK(f.elements(".pattern-lane").size() == 4);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".pattern-mode[pattern-mode=poly]", "checked"); }));
	f.settle();
	CHECK(f.patternJson().at("mode") == "poly");
	CHECK(f.patternJson().at("lanes").empty());
	CHECK(f.elements(".pattern-step.on").empty());
}

TEST_CASE("while a mode switch is out, the step selection tool's double click and Delete don't edit the lanes", "[ui]")
{
	Fixture f;
	f.click(of(cell(36, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0}; }));
	f.settle();
	f.click(of(".pattern-tool[pattern-tool=select]"));
	f.click(of(cell(36, 0)));
	REQUIRE(f.has(cell(36, 0), "selected"));
	// The answer comes only in a step: the double click and Delete go while the switch is out, and don't bring the
	// drum lanes back into the cleared melodic pattern (#1615).
	SECTION("Delete")
	{
		f.app.ui().click(f.window, of(".pattern-mode[pattern-mode=poly]"), ui::MouseButton::Left, 1, {});
		f.app.ui().key(f.window, "Delete");
	}
	SECTION("double click")
	{
		f.app.ui().click(f.window, of(".pattern-mode[pattern-mode=poly]"), ui::MouseButton::Left, 1, {});
		f.app.ui().click(f.window, of(cell(38, 4)), ui::MouseButton::Left, 2, {});
	}
	CHECK(f.has(cell(36, 0), "on"));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(".pattern-mode[pattern-mode=poly]", "checked"); }));
	f.settle();
	CHECK(f.patternJson().at("mode") == "poly");
	CHECK(f.patternJson().at("lanes").empty());
	CHECK(f.elements(".pattern-step.on").empty());
}

TEST_CASE("the selection drops the steps that the pattern no longer has", "[ui]")
{
	Fixture f;
	f.click(of(cell(36, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0}; }));
	f.settle();
	f.click(of(".pattern-tool[pattern-tool=select]"));
	f.click(of(cell(36, 0)));
	REQUIRE(f.has(cell(36, 0), "selected"));
	// A script removes the step selected: one drawn later where it was doesn't show selected (#1615).
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"lanes", {{{"pitch", 36}, {"steps", Json::array()}}}}});
	REQUIRE(f.app.waitUntil([&] { return !f.has(cell(36, 0), "on"); }));
	f.click(of(".pattern-tool[pattern-tool=draw]"));
	f.click(of(cell(36, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(36, 0), "on"); }));
	CHECK_FALSE(f.has(cell(36, 0), "selected"));
	// A mode switch clears the step selected: Tie ties all steps, not the selected ones that are gone.
	f.click(of(".pattern-tool[pattern-tool=select]"));
	f.click(of(cell(36, 0)));
	REQUIRE(f.has(cell(36, 0), "selected"));
	f.click(of(".pattern-mode[pattern-mode=poly]"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".pattern-mode[pattern-mode=poly]", "checked"); }));
	f.settle();
	f.click(of(".pattern-tool[pattern-tool=draw]"));
	f.click(of(cell(60, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{0}; }));
	f.click(of(cell(60, 1)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{0, 1}; }));
	f.click(of("#pattern-tie"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{0}; }));
	CHECK(f.lane(60).at("steps").at(0).at("length") == 2);
}

TEST_CASE("the selection doesn't go along to another pattern", "[ui]")
{
	Fixture f;
	const Json two = Json::array({{{"index", 0}}, {{"index", 1}}});
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"lanes", {{{"pitch", 36}, {"steps", two}}}}});
	const uint64_t other = f.app.call("pattern.add", {{"track", f.track}}).at("pattern").at("id").get<uint64_t>();
	f.app.call("pattern.set", {{"pattern", other}, {"lanes", {{{"pitch", 36}, {"steps", two}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(36, 1), "on"); }));
	f.click(of(".pattern-tool[pattern-tool=select]"));
	f.click(of(cell(36, 0)));
	REQUIRE(f.has(cell(36, 0), "selected"));
	// The part plays the other pattern, which has a step at the same cell: it isn't selected (#1693).
	f.click(of("#pattern-select"));
	f.click(of("#pattern-menu menuitem[pattern-id=\"" + std::to_string(other) + "\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.text("#pattern-select") == "Pattern 2"; }));
	REQUIRE(f.has(cell(36, 0), "on"));
	CHECK_FALSE(f.has(cell(36, 0), "selected"));
	// Tie ties all steps, not the selected ones of the pattern before.
	f.click(of("#pattern-tie"));
	REQUIRE(f.app.waitUntil([&] { return f.patternJson(other).at("lanes").at(0).at("steps").size() == 1; }));
	CHECK(f.patternJson(other).at("lanes").at(0).at("steps").at(0).at("length") == 2);
}

TEST_CASE("the selection doesn't go along to another part that plays the same pattern", "[ui]")
{
	Fixture f;
	const uint64_t other =
		f.app.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}, {"pattern", f.pattern}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	f.app.call("pattern.set",
		{{"pattern", f.pattern}, {"lanes", {{{"pitch", 36}, {"steps", Json::array({{{"index", 0}}})}}}}});
	f.app.call("editor.set", {{"editor", "window"}, {"parts", {f.part, other}}, {"activePart", f.part}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(36, 0), "on"); }));
	f.settle();
	f.click(of(".pattern-tool[pattern-tool=select]"));
	f.click(of(cell(36, 0)));
	REQUIRE(f.has(cell(36, 0), "selected"));
	// The other part shows the same pattern: its step isn't selected (#1753).
	f.app.call("editor.set", {{"editor", "window"}, {"parts", {f.part, other}}, {"activePart", other}});
	REQUIRE(f.app.waitUntil(
		[&] { return f.app.appUi().editorWindow()->view().value("activePart", uint64_t{0}) == other; }));
	REQUIRE(f.has(cell(36, 0), "on"));
	CHECK_FALSE(f.has(cell(36, 0), "selected"));
}

TEST_CASE("the Number of Steps menu shortens a 16-step lane to 12 steps and undo restores it", "[ui]")
{
	Fixture f;
	f.click(of(cell(42, 14)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(42) == std::vector<int>{14}; }));
	f.settle();
	const Json original = f.patternJson();
	REQUIRE(f.has(cell(42, 14), "on"));
	REQUIRE(f.elements(".pattern-lane[pitch=\"42\"] .pattern-step").size() == 16);

	f.click(of("#pattern-length"));
	f.click(of("#pattern-length-menu menuitem[length=\"12\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.text("#pattern-length") == "12 Steps"; }));
	f.settle();
	CHECK(f.patternJson().at("length") == 12);
	CHECK(f.steps(42).empty());
	CHECK(f.elements(".pattern-lane[pitch=\"42\"] .pattern-step").size() == 12);
	CHECK(f.elements(".pattern-step.on").empty());
	CHECK(f.elements(".pattern-step.tied").empty());

	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.text("#pattern-length") == "16 Steps"; }));
	f.settle();
	CHECK(f.patternJson() == original);
	CHECK(f.elements(".pattern-lane[pitch=\"42\"] .pattern-step").size() == 16);
	CHECK(f.has(cell(42, 14), "on"));
}

TEST_CASE("a shorter Number of Steps edits the pattern as the engine has it, after its answer only", "[ui]")
{
	Fixture f;
	ui::PatternEditor* editor = f.app.appUi().editorWindow()->patternEditor();
	REQUIRE(editor != nullptr);
	f.click(of(cell(36, 12)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{12}; }));
	f.settle();
	const Json old = editor->project();
	const Json view = f.app.call("editor.get", {{"editor", "window"}});
	// 8 Steps drops the step at 12 (#1410).
	f.click(of("#pattern-length"));
	f.click(of("#pattern-length-menu menuitem[length=\"8\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.text("#pattern-length") == "8 Steps"; }));
	REQUIRE(f.steps(36).empty());
	// A project read before it shows after it (#1532): 8 steps without the step that went, also not as a tie further
	// left, and the next gesture's pattern.set doesn't bring it back, which the engine would refuse.
	editor->show(old, view, 0);
	CHECK(f.text("#pattern-length") == "8 Steps");
	CHECK(f.elements(".pattern-lane[pitch=\"36\"] .pattern-step").size() == 8);
	CHECK(f.elements(".pattern-step.on").empty());
	CHECK(f.elements(".pattern-step.tied").empty());
	f.click(of(cell(38, 2)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{2}; }));
	CHECK(f.steps(36).empty());
	f.settle();
	// Until the answer of 4 Steps the editor takes no edit of the steps: a click on a step right after it goes.
	f.click(of("#pattern-length"));
	f.app.ui().click(f.window, of("#pattern-length-menu menuitem[length=\"4\"]"), ui::MouseButton::Left, 1, {});
	f.app.ui().click(f.window, of(cell(42, 1)), ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.text("#pattern-length") == "4 Steps"; }));
	f.settle();
	CHECK(f.steps(42).empty());
	CHECK(f.steps(38) == std::vector<int>{2});
}

TEST_CASE("in mono mode the draw tool moves tied steps to the pitch drawn", "[ui]")
{
	Fixture f;
	f.app.call("pattern.set",
		{{"pattern", f.pattern}, {"mode", "mono"},
			{"lanes", {{{"pitch", 60}, {"steps", {{{"index", 0}, {"length", 4}, {"velocity", 90}}}}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 3), "tied"); }));
	// In the middle of a tie, the tied steps from there on move (p. 913).
	f.click(of(cell(62, 2)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(62) == std::vector<int>{2}; }));
	CHECK(f.lane(60).at("steps").at(0).at("length") == 2);
	CHECK(f.lane(62).at("steps").at(0).at("length") == 2);
	CHECK(f.lane(62).at("steps").at(0).at("velocity") == 90);
	// At its start, all of them.
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 1), "tied"); }));
	f.click(of(cell(64, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(64) == std::vector<int>{0}; }));
	CHECK(f.steps(60).empty());
	CHECK(f.lane(64).at("steps").at(0).at("length") == 2);
}

TEST_CASE("Double Step Resolution and Double Length leave the lanes' rhythms as they were", "[ui]")
{
	Fixture f;
	const Json one = Json::array({{{"index", 1}}});
	f.app.call("pattern.set",
		{{"pattern", f.pattern},
			{"lanes",
				{{{"pitch", 36}, {"steps", one}}, {{"pitch", 38}, {"length", 3}, {"steps", one}},
					{{"pitch", 42}, {"resolution", "1/8"}, {"steps", one}},
					{{"pitch", 46}, {"length", 100}, {"steps", {{{"index", 99}}}}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(46, 99), "on"); }));
	// The lanes that follow the pattern's resolution get twice the steps, those of their own length too; one that
	// can't keeps the resolution as its own, and one of its own resolution stays.
	f.click(of("#pattern-double-resolution"));
	REQUIRE(f.app.waitUntil([&] { return f.patternJson().at("resolution") == "1/32"; }));
	CHECK(f.patternJson().at("length") == 32);
	CHECK(f.lane(36).at("steps").at(0) ==
		Json({{"index", 2}, {"length", 2}, {"velocity", 100}, {"repeats", 1}, {"offset", 0.0}, {"probability", 1.0},
			{"velocityVariance", 0.0}, {"gate", 1.0}}));
	CHECK(f.lane(38).at("length") == 6);
	CHECK(f.steps(38) == std::vector<int>{2});
	CHECK(f.lane(42).at("resolution") == "1/8");
	CHECK(f.lane(42).at("length") == 16);
	CHECK(f.steps(42) == std::vector<int>{1});
	CHECK(f.lane(46).at("length") == 100);
	CHECK(f.lane(46).at("resolution") == "1/16");
	CHECK(f.steps(46) == std::vector<int>{99});
	// Double Length repeats the steps of the lanes that follow the pattern's length; the others loop on their own.
	REQUIRE(f.app.waitUntil([&] { return f.elements(".pattern-lane[pitch=\"36\"] .pattern-step").size() == 32; }));
	f.click(of("#pattern-double-length"));
	REQUIRE(f.app.waitUntil([&] { return f.patternJson().at("length") == 64; }));
	CHECK(f.steps(36) == std::vector<int>{2, 34});
	CHECK(f.steps(38) == std::vector<int>{2});
	CHECK(f.lane(46).at("length") == 100);
}

TEST_CASE("Double Step Resolution moves the selection along with the steps", "[ui]")
{
	Fixture f;
	f.app.call("pattern.set",
		{{"pattern", f.pattern},
			{"lanes",
				{{{"pitch", 36}, {"steps", {{{"index", 1}}, {{"index", 2}}}}},
					{{"pitch", 38}, {"resolution", "1/8"}, {"steps", {{{"index", 2}}}}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(38, 2), "on"); }));
	f.settle();
	f.click(of(".pattern-tool[pattern-tool=select]"));
	f.click(of(cell(36, 2)));
	f.click(of(cell(38, 2)), 1, {"shift"});
	REQUIRE(f.has(cell(36, 2), "selected"));
	// The selected step goes to 4 and stays selected; the one from 1 at 2 isn't. The lane of its own resolution
	// keeps its steps and their selection (#1693).
	f.click(of("#pattern-double-resolution"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{2, 4}; }));
	f.settle();
	CHECK(f.has(cell(36, 4), "selected"));
	CHECK_FALSE(f.has(cell(36, 2), "selected"));
	CHECK(f.has(cell(38, 2), "selected"));
	f.app.ui().key(f.window, "Delete");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{2}; }));
	CHECK(f.steps(38).empty());
}

TEST_CASE("undoing Double Step Resolution clears the selection that went along with the steps", "[ui]")
{
	Fixture f;
	f.app.call("pattern.set",
		{{"pattern", f.pattern}, {"lanes", {{{"pitch", 36}, {"steps", {{{"index", 2}}, {{"index", 4}}}}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(36, 4), "on"); }));
	f.settle();
	f.click(of(".pattern-tool[pattern-tool=select]"));
	f.click(of(cell(36, 2)));
	REQUIRE(f.has(cell(36, 2), "selected"));
	f.click(of("#pattern-double-resolution"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{4, 8}; }));
	f.settle();
	REQUIRE(f.has(cell(36, 4), "selected"));
	// The undo moves the steps back but not the selection: the step at 4 was never selected (#1753).
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{2, 4}; }));
	f.settle();
	CHECK_FALSE(f.has(cell(36, 4), "selected"));
	CHECK_FALSE(f.has(cell(36, 2), "selected"));
	// A Step Resolution chosen in the toolbar keeps the steps where they are, and their selection.
	f.click(of(cell(36, 2)));
	REQUIRE(f.has(cell(36, 2), "selected"));
	f.click(of("#pattern-resolution"));
	f.click(of("#pattern-resolution-menu menuitem[resolution=\"1/8\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.patternJson().at("resolution") == "1/8"; }));
	f.settle();
	CHECK(f.has(cell(36, 2), "selected"));
}

TEST_CASE("the step selection tool selects and deletes steps, and the edit functions tie and split them", "[ui]")
{
	Fixture f;
	f.app.call("pattern.set",
		{{"pattern", f.pattern},
			{"lanes", {{{"pitch", 42}, {"steps", {{{"index", 0}}, {{"index", 1}}, {{"index", 8}}}}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(42, 8), "on"); }));
	f.click(of(".pattern-tool[pattern-tool=select]"));
	REQUIRE(f.has(".pattern-tool[pattern-tool=select]", "checked"));
	// Tie Adjacent Steps without a selection ties all.
	f.click(of("#pattern-tie"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(42) == std::vector<int>{0, 8}; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(42, 1), "tied"); }));
	f.click(of("#pattern-split"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(42) == std::vector<int>{0, 1, 8}; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(42, 1), "on"); }));
	// A click selects, Shift adds; Delete deletes the selected steps.
	f.click(of(cell(42, 1)));
	f.click(of(cell(42, 8)), 1, {"shift"});
	REQUIRE(f.has(cell(42, 8), "selected"));
	REQUIRE(f.has(cell(42, 1), "selected"));
	CHECK(!f.has(cell(42, 0), "selected"));
	f.app.ui().key(f.window, "Delete");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(42) == std::vector<int>{0}; }));
	// With no step selected any more, Shift+Delete does nothing, not even to the project's selected track (#2934).
	f.app.appUi().showProject();
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().trackList() != nullptr; }));
	f.app.appUi().trackList()->select({f.track});
	f.app.ui().key(f.window, "Shift+Delete");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.ui().dom(std::nullopt, "#remove-tracks-dialog", 0).at("elements").empty());
	CHECK(f.steps(42) == std::vector<int>{0});
	// So does Edit > Delete, with a step selected (#3004).
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	f.click(of(cell(42, 0)));
	CHECK(f.app.keys().canRun("edit.delete", *window, nullptr));
	f.app.keys().run("edit.delete", Json::object(), *window, nullptr);
	REQUIRE(f.app.waitUntil([&] { return f.steps(42).empty(); }));
	CHECK(!f.app.keys().canRun("edit.delete", *window, nullptr));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(42, 0), "on"); }));
	// A double click adds a step and another one removes it (p. 924).
	f.click(of(cell(42, 5)), 2);
	REQUIRE(f.app.waitUntil([&] { return f.steps(42) == std::vector<int>{0, 5}; }));
	f.settle();
	f.click(of(cell(42, 5)), 2);
	REQUIRE(f.app.waitUntil([&] { return f.steps(42) == std::vector<int>{0}; }));
}

TEST_CASE("the lane controls, the parameter lane and the toolbar change the pattern", "[ui]")
{
	Fixture f;
	f.click(of(cell(36, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0}; }));
	// Mute and solo.
	f.click(of(".pattern-lane[pitch=\"38\"] .pattern-lane-mute"));
	REQUIRE(f.app.waitUntil([&] { return f.patternJson().at("lanes").at(1).at("mute") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(".pattern-lane[pitch=\"38\"] .pattern-lane-mute", "checked"); }));

	// The parameter lane shows the selected lane's steps; a click near the top of a bar sets a high velocity.
	REQUIRE(f.app.waitUntil([&] { return f.elements(".pattern-bar").size() == 1; }));
	f.click(f.center(".pattern-bar-cell[index=\"0\"]", 0.05));
	REQUIRE(f.app.waitUntil(
		[&] { return f.patternJson().at("lanes").at(0).at("steps").at(0).at("velocity").get<int>() > 115; }));
	f.click(of(".pattern-parameter[parameter=probability]"));
	REQUIRE(f.has(".pattern-parameter[parameter=probability]", "checked"));
	f.click(f.center(".pattern-bar-cell[index=\"0\"]", 0.5));
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return std::abs(f.patternJson().at("lanes").at(0).at("steps").at(0).at("probability").get<double>() - 0.5) <
				0.1;
		}));

	// Number of Steps, Step Resolution and Play Direction from their menus, Double Length with the steps.
	f.click(of("#pattern-length"));
	f.click(of("#pattern-length-menu menuitem[length=\"8\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".pattern-lane[pitch=\"36\"] .pattern-step").size() == 8; }));
	f.click(of("#pattern-resolution"));
	f.click(of("#pattern-resolution-menu menuitem[resolution=\"1/8\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.patternJson().at("resolution") == "1/8"; }));
	f.click(of("#pattern-direction"));
	f.click(of("#pattern-direction-menu menuitem[direction=\"alternating\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.patternJson().at("direction") == "alternating"; }));
	f.click(of("#pattern-double-length"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 8}; }));
	CHECK(f.patternJson().at("length") == 16);

	// Add Lane and melodic mode, which shows a row per pitch.
	f.click(of("#pattern-add-lane"));
	REQUIRE(f.app.waitUntil([&] { return f.patternJson().at("lanes").size() == 5; }));
	f.click(of(".pattern-mode[pattern-mode=poly]"));
	REQUIRE(f.app.waitUntil([&] { return f.patternJson().at("mode") == "poly"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".pattern-lane").size() == 25; }));
	f.click(of(cell(60, 2)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{2}; }));
}

TEST_CASE("pattern management makes a part a pattern event, duplicates and converts patterns", "[ui]")
{
	Fixture f;
	// A part without a pattern offers new ones.
	const uint64_t plain = f.app.call("midiPart.add", {{"track", f.track}, {"position", g_bar}, {"length", g_bar}})
							   .at("part")
							   .at("id")
							   .get<uint64_t>();
	f.app.call("editor.set", {{"editor", "window"}, {"parts", {f.part, plain}}, {"activePart", plain}});
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#pattern-new-melodic").empty(); }));
	f.click(of("#pattern-new-melodic"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("project.get").at("patterns").size() == 2; }));
	const Json added = f.app.call("project.get").at("patterns").at(1);
	CHECK(added.at("mode") == "poly");
	REQUIRE(f.app.waitUntil([&] { return f.text("#pattern-select") == "Pattern 2"; }));

	// The menu lists the track's patterns, the part's checked; choosing one makes the part play it.
	f.click(of("#pattern-select"));
	CHECK(f.elements("#pattern-menu menuitem[pattern-id]").size() == 2);
	CHECK(f.elements("#pattern-menu menuitem[checked]").at(0).value("text", "") == "Pattern 2");
	f.click(of("#pattern-menu menuitem[pattern-id=\"" + std::to_string(f.pattern) + "\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.text("#pattern-select") == "Pattern 1"; }));
	f.click(of("#pattern-select"));
	f.click(of("#pattern-menu menuitem[pattern-action=duplicate]"));
	REQUIRE(f.app.waitUntil([&] { return f.text("#pattern-select") == "Pattern 1 Copy"; }));
	f.click(of("#pattern-select"));
	f.click(of("#pattern-menu menuitem[pattern-action=convert]"));
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#pattern-new-drum").empty(); }));
	const Json converted = f.app.call("project.get");
	for (const Json& each : converted.at("midiParts"))
		if (each.at("id") == plain)
			CHECK(each.at("pattern") == 0);
}

TEST_CASE("Open Pattern Editor opens the selected MIDI parts in the pattern editor window", "[ui]")
{
	test::UiApp app{{1200, 800}};
	ui::EventDisplay& display = app.appUi().showProject();
	const auto track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const auto part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
						  .at("part")
						  .at("id")
						  .get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return display.project().at("midiParts").size() == 1; }));
	display.select({part});
	app.shell().step(std::chrono::milliseconds(0));
	for (const char* command : {"editor.openPattern", "pattern.loadPreset", "pattern.savePreset"})
		CHECK(app.ui()
				  .dom(std::nullopt, std::string("#edit-menu menuitem[command=\"") + command + "\"]", 0)
				  .at("elements")
				  .size() == 1);
	app.keys().run("editor.openPattern", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().editorWindow() != nullptr; }));
	CHECK(app.call("editor.get", {{"editor", "window"}}).at("content") == "pattern");
	const ui::WindowId window = app.appUi().editorWindowId();
	// The part plays no pattern yet: the editor offers new ones.
	REQUIRE(app.waitUntil([&] { return app.ui().dom(window, "#pattern-new-drum", 0).at("elements").size() == 1; }));
}

TEST_CASE("the draw tool, and the step selection tool with Alt, show the pencil over the steps", "[ui]")
{
	Fixture f;
	// Over one step, then another: the pointer follows the modifiers held while the mouse moves.
	int index = 0;
	const auto pointer = [&f, &index](const std::vector<std::string>& modifiers = {})
	{
		index = 5 - index;
		f.app.ui().move(f.window, of(cell(38, index)), modifiers);
		f.app.shell().step(std::chrono::milliseconds(0));
		return f.app.ui().windows().at("cursor").get<std::string>();
	};
	CHECK(pointer() == "tool-draw");
	CHECK(pointer({"alt"}) == "tool-draw");
	f.click(of(".pattern-tool[pattern-tool=select]"));
	CHECK(pointer().empty());
	// With Alt a click adds a step or removes it, and the pointer turns into the draw tool's (p. 924).
	CHECK(pointer({"alt"}) == "tool-draw");
	CHECK(pointer().empty());
	f.app.ui().move(f.window, of(".pattern-tool[pattern-tool=draw]"), {"alt"});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.ui().windows().at("cursor").get<std::string>().empty());
	// Alt going down and up while the mouse rests over a step changes it at once (#1857).
	CHECK(pointer().empty());
	const auto alt = [&f](ui::KeyAction action)
	{
		f.app.ui().key(f.window, "Alt", action);
		f.app.shell().step(std::chrono::milliseconds(0));
		return f.app.ui().windows().at("cursor").get<std::string>();
	};
	CHECK(alt(ui::KeyAction::Down) == "tool-draw");
	CHECK(alt(ui::KeyAction::Up).empty());
}

TEST_CASE("the inspector's generators fill, nudge and generate steps, with undo", "[ui]")
{
	Fixture f;
	// The inspector (pp. 905-912) is shown; the toolbar button hides it again.
	CHECK(f.elements(".pattern-inspector .inspector-section[section=laneGenerators]").size() == 1);
	CHECK(f.has("#pattern-inspector-toggle", "checked"));
	f.click(of("#pattern-inspector-toggle"));
	CHECK(f.elements(".pattern-inspector.hidden").size() == 1);
	CHECK_FALSE(f.has("#pattern-inspector-toggle", "checked"));
	f.click(of("#pattern-inspector-toggle"));
	CHECK(f.elements(".pattern-inspector.hidden").empty());
	CHECK(f.has("#pattern-inspector-toggle", "checked"));
	// A section header closes and opens its section.
	f.click(of(".pattern-inspector [section=laneGenerators] .section-header"));
	CHECK(f.has(".pattern-inspector [section=laneGenerators]", "collapsed"));
	f.click(of(".pattern-inspector [section=laneGenerators] .section-header"));
	CHECK_FALSE(f.has(".pattern-inspector [section=laneGenerators]", "collapsed"));

	const auto totalSteps = [&]()
	{
		size_t count = 0;
		const Json json = f.patternJson();
		for (const Json& lane : json.at("lanes"))
			count += lane.at("steps").size();
		return count;
	};
	const auto type = [&](const std::string& selector, const std::string& text)
	{
		f.click(of(selector), 2);
		f.app.ui().key(f.window, "Mod+A");
		f.app.ui().text(f.window, text);
		f.app.ui().key(f.window, "Enter");
		f.app.shell().step(std::chrono::milliseconds(0));
	};

	// Select lane 38, add every 2nd step, nudge it left and undo.
	f.click(of(".pattern-lane[pitch=\"38\"] .pattern-lane-name"));
	REQUIRE(f.has(".pattern-lane[pitch=\"38\"]", "selected"));
	f.click(of(".pattern-inspector [pattern-generator=every][every=\"2\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{0, 2, 4, 6, 8, 10, 12, 14}; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(38, 2), "on"); }));
	f.click(of(".pattern-inspector [pattern-generator=nudge][direction=left]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{1, 3, 5, 7, 9, 11, 13, 15}; }));
	f.settle(); // the undo brings back what the editor showed before: without this, the next settle() passes at once
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{0, 2, 4, 6, 8, 10, 12, 14}; }));
	f.settle();

	// Euclidean: 4 pulses, then rotation 2 moves them.
	f.click(of(".pattern-inspector [pattern-generator=euclidean]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{0, 4, 8, 12}; }));
	f.settle();
	type(".pattern-inspector valuefield[pattern-setting=rotation]", "2");
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{2, 6, 10, 14}; }));
	f.settle();

	// Drum Randomization: density 100 fills lane 42.
	f.click(of(".pattern-lane[pitch=\"42\"] .pattern-lane-name"));
	type(".pattern-inspector valuefield[pattern-setting=drumDensity]", "100");
	f.click(of(".pattern-inspector [pattern-generator=randomize]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(42).size() == 16; }));
	f.settle();

	// Melodic mode: Shapes, Randomization, Voices, Variation and Density.
	f.click(of(".pattern-mode[pattern-mode=poly]"));
	REQUIRE(f.app.waitUntil([&] { return f.patternJson().at("mode") == "poly"; }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".pattern-inspector [pattern-generator=shape]").size() == 8; }));
	type(".pattern-inspector valuefield[pattern-setting=shapeAmount]", "4");
	f.click(of(".pattern-inspector [pattern-generator=shape][shape=up]"));
	REQUIRE(f.app.waitUntil([&] { return f.patternJson().at("lanes").size() == 4; }));
	CHECK(f.lane(60).at("steps").at(0).at("index") == 0);
	CHECK(f.lane(66).at("steps").at(0).at("index") == 3);
	f.settle();

	// Randomization with Ties 0 fills the pattern with single steps.
	f.click(of(".pattern-inspector [pattern-generator=randomize]"));
	REQUIRE(f.app.waitUntil([&] { return totalSteps() == 16; }));
	f.settle();
	// Voices: Add Voice adds a third above each step, Remove Highest Voice takes it away.
	f.click(of(".pattern-inspector [pattern-generator=voices][action=add]"));
	REQUIRE(f.app.waitUntil([&] { return totalSteps() == 32; }));
	f.settle();
	f.click(of(".pattern-inspector [pattern-generator=voices][action=remove]"));
	REQUIRE(f.app.waitUntil([&] { return totalSteps() == 16; }));
	f.settle();
	// Variation changes pitches; undo restores them.
	const Json beforeVariation = f.patternJson();
	f.click(of(".pattern-inspector [pattern-generator=variation]"));
	REQUIRE(f.app.waitUntil([&] { return f.patternJson() != beforeVariation; }));
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.patternJson() == beforeVariation; }));
	f.settle();
	// Density -100 removes all steps; undo restores them.
	type(".pattern-inspector valuefield[pattern-setting=densityAmount]", "-100");
	f.click(of(".pattern-inspector [pattern-generator=density]"));
	REQUIRE(f.app.waitUntil([&] { return totalSteps() == 0; }));
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return totalSteps() == 16; }));
}

TEST_CASE("Euclidean Rotation rotates a drawn lane, and one wheel gesture is one undo step", "[ui]")
{
	// Reference manual pp. 905, 911, docs/features/pattern-editor.md.
	Fixture f;
	Json lanes = f.patternJson().at("lanes");
	for (Json& lane : lanes)
		if (lane.at("pitch") == 38)
			lane["steps"] = {
				{{"index", 1}, {"velocity", 90}}, {{"index", 5}, {"velocity", 80}}, {{"index", 9}, {"velocity", 70}}};
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"lanes", lanes}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(38, 1), "on"); }));
	f.settle();
	f.click(of(".pattern-lane[pitch=\"38\"] .pattern-lane-name"));
	const auto type = [&](const std::string& selector, const std::string& text)
	{
		f.click(of(selector), 2);
		f.app.ui().key(f.window, "Mod+A");
		f.app.ui().text(f.window, text);
		f.app.ui().key(f.window, "Enter");
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto velocity = [&](int index)
	{
		const Json lane = f.lane(38);
		for (const Json& step : lane.at("steps"))
			if (step.at("index") == index)
				return step.at("velocity").get<int>();
		return -1;
	};
	// Rotation on the drawn lane rotates its steps and keeps their velocities; one undo puts them back.
	type(".pattern-inspector valuefield[pattern-setting=rotation]", "2");
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{3, 7, 11}; }));
	CHECK(velocity(3) == 90);
	CHECK(velocity(7) == 80);
	CHECK(velocity(11) == 70);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{1, 5, 9}; }));
	f.settle();
	// Several wheel notches before the answer go afterwards, as one undo step.
	const std::string field = ".pattern-inspector valuefield[pattern-setting=rotation]";
	const int before = std::stoi(f.elements(field).at(0).at("attributes").at("value").get<std::string>());
	const int position = f.app.call("history.get").at("position").get<int>();
	f.app.ui().wheel(f.window, of(field), 0.0F, -1.0F);
	f.app.ui().wheel(f.window, of(field), 0.0F, -1.0F);
	f.app.ui().wheel(f.window, of(field), 0.0F, -1.0F);
	f.app.shell().step(std::chrono::milliseconds(0));
	const int after = std::stoi(f.elements(field).at(0).at("attributes").at("value").get<std::string>());
	REQUIRE(after != before);
	const int delta = after - before;
	std::vector<int> expected;
	for (const int index : {1, 5, 9})
		expected.push_back((((index + delta) % 16) + 16) % 16);
	std::sort(expected.begin(), expected.end());
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == expected; }));
	f.settle();
	CHECK(f.app.call("history.get").at("position").get<int>() == position + 1);
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{1, 5, 9}; }));
}

TEST_CASE("the inspector keeps its scroll position while the generators answer", "[ui]")
{
	Fixture f;
	f.app.call("pattern.set",
		{{"pattern", f.pattern}, {"mode", "poly"}, {"lanes", {{{"pitch", 60}, {"steps", {{{"index", 0}}}}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 0), "on"); }));
	f.settle();
	ui::Window* window = f.app.shell().find(f.app.appUi().editorWindowId());
	REQUIRE(window != nullptr);
	Rml::Element* inspector = window->context().GetDocument(0)->QuerySelector(".pattern-inspector");
	REQUIRE(inspector != nullptr);
	f.app.shell().step(std::chrono::milliseconds(0));
	inspector->SetScrollTop(10000.0F);
	f.app.shell().step(std::chrono::milliseconds(0));
	const float scrolled = inspector->GetScrollTop();
	REQUIRE(scrolled > 0.0F);
	f.click(of(".pattern-inspector [pattern-generator=nudge][direction=left]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{15}; }));
	f.settle();
	CHECK(window->context().GetDocument(0)->QuerySelector(".pattern-inspector") == inspector);
	CHECK(inspector->GetScrollTop() == scrolled);
	f.click(of(".pattern-inspector [pattern-generator=nudge][direction=left]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{14}; }));
	f.settle();
	CHECK(inspector->GetScrollTop() == scrolled);
}

TEST_CASE("the inspector's generators act on the selected steps across lanes and keep the selection", "[ui]")
{
	// Reference manual p. 923, docs/features/pattern-editor.md.
	Fixture f;
	f.app.call("pattern.set",
		{{"pattern", f.pattern}, {"mode", "poly"},
			{"lanes",
				{{{"pitch", 60}, {"steps", {{{"index", 0}, {"velocity", 90}}, {{"index", 4}, {"velocity", 80}}}}},
					{{"pitch", 64},
						{"steps", {{{"index", 0}, {"velocity", 70}}, {{"index", 8}, {"velocity", 60}}}}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 0), "on") && f.has(cell(64, 8), "on"); }));
	f.settle();
	f.click(of(".pattern-tool[pattern-tool=select]"));
	f.click(of(cell(60, 0)));
	f.click(of(cell(64, 8)), 1, {"shift"});
	REQUIRE(f.has(cell(60, 0), "selected"));
	REQUIRE(f.has(cell(64, 8), "selected"));
	// Nudge Left twice moves the selected steps on both lanes both times; the unselected stay.
	f.click(of(".pattern-inspector [pattern-generator=nudge][direction=left]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{4, 15}; }));
	REQUIRE(f.app.waitUntil([&] { return f.steps(64) == std::vector<int>{0, 7}; }));
	f.settle();
	REQUIRE(f.has(cell(60, 15), "selected"));
	REQUIRE(f.has(cell(64, 7), "selected"));
	CHECK_FALSE(f.has(cell(60, 4), "selected"));
	CHECK_FALSE(f.has(cell(64, 0), "selected"));
	f.click(of(".pattern-inspector [pattern-generator=nudge][direction=left]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{4, 14}; }));
	REQUIRE(f.app.waitUntil([&] { return f.steps(64) == std::vector<int>{0, 6}; }));
	f.settle();
	REQUIRE(f.has(cell(60, 14), "selected"));
	REQUIRE(f.has(cell(64, 6), "selected"));
	// Randomize with the selection keeps the unselected steps and lanes; its answer keeps the selection.
	const auto type = [&](const std::string& selector, const std::string& text)
	{
		f.click(of(selector), 2);
		f.app.ui().key(f.window, "Mod+A");
		f.app.ui().text(f.window, text);
		f.app.ui().key(f.window, "Enter");
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	type(".pattern-inspector valuefield[pattern-setting=jumps]", "0");
	f.click(of(".pattern-inspector [pattern-generator=randomize]"));
	// Both selected steps land on the selected lane's pitch, 64, and the unselected steps stay.
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{4}; }));
	REQUIRE(f.app.waitUntil([&] { return f.steps(64) == std::vector<int>{0, 6, 14}; }));
	f.settle();
	CHECK(f.elements(".pattern-step.selected").size() == 2);
	// Density -100 removes the selected steps only.
	type(".pattern-inspector valuefield[pattern-setting=densityAmount]", "-100");
	f.click(of(".pattern-inspector [pattern-generator=density]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{4}; }));
	REQUIRE(f.app.waitUntil([&] { return f.steps(64) == std::vector<int>{0}; }));
	f.settle();
	CHECK(f.elements(".pattern-step.selected").empty());
}

TEST_CASE(
	"a generator's answer comes before a step drawn right after it, and field changes while it is out follow", "[ui]")
{
	Fixture f;
	// Add Every 2nd on lane 36, and a click on lane 38 before the answer: the click waits for the answer.
	f.click(of(".pattern-lane[pitch=\"36\"] .pattern-lane-name"));
	f.app.ui().click(
		f.window, of(".pattern-inspector [pattern-generator=every][every=\"2\"]"), ui::MouseButton::Left, 1, {});
	f.app.ui().click(f.window, of(cell(38, 4)), ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 2, 4, 6, 8, 10, 12, 14}; }));
	f.settle();
	CHECK(f.steps(38).empty());

	// A change of Pulses while Euclidean is out goes afterwards.
	f.click(of(".pattern-inspector [pattern-generator=euclidean]"));
	f.app.ui().wheel(f.window, of(".pattern-inspector valuefield[pattern-setting=pulses]"), 0.0F, -1.0F);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 3, 6, 9, 12}; }));
}

TEST_CASE("the pattern editor, its menus and its parameter lane have no untranslated text in pseudo mode", "[ui]")
{
	Fixture f(true);
	const auto audit = [&](const std::string& selector)
	{
		const Json found = f.app.ui().dom(f.window, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found.dump());
		CHECK(found.at(0).at("visible") == true);
		CHECK(test::translatedTree(found.at(0)));
	};
	audit(".pattern-editor");
	for (const auto& [button, menu] :
		{std::pair{"#pattern-select", "#pattern-menu"}, std::pair{"#pattern-length", "#pattern-length-menu"},
			std::pair{"#pattern-resolution", "#pattern-resolution-menu"},
			std::pair{"#pattern-direction", "#pattern-direction-menu"}})
	{
		f.click(of(button));
		f.app.shell().step(std::chrono::milliseconds(0));
		audit(menu);
		f.app.ui().key(f.window, "Escape");
		f.app.shell().step(std::chrono::milliseconds(0));
	}
	// The step lane's and step's context menus, and the melodic mode's toolbar and inspector.
	f.rightClick(of(".pattern-lane[pitch=\"36\"] .pattern-lane-controls"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#pattern-lane-menu [pattern-context=renameLane]"); }));
	audit("#pattern-lane-menu");
	f.app.ui().key(f.window, "Escape");
	f.app.shell().step(std::chrono::milliseconds(0));
	f.rightClick(of(cell(36, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#pattern-step-menu [pattern-context=duplicate]"); }));
	audit("#pattern-step-menu");
	f.app.ui().key(f.window, "Escape");
	f.app.shell().step(std::chrono::milliseconds(0));
	f.click(of(".pattern-mode[pattern-mode=poly]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".pattern-inspector [pattern-edit=legato]").size() == 1; }));
	audit(".pattern-editor");
}

TEST_CASE("the step selection tool moves and copies steps by dragging, and edits them on the clipboard", "[ui]")
{
	Fixture f;
	Json lanes = Json::array();
	lanes.push_back({{"pitch", 36}, {"steps", {{{"index", 0}, {"velocity", 90}}, {{"index", 4}, {"velocity", 80}}}}});
	lanes.push_back({{"pitch", 38}, {"steps", {{{"index", 2}}}}});
	lanes.push_back({{"pitch", 42}, {"steps", Json::array()}});
	lanes.push_back({{"pitch", 46}, {"steps", Json::array()}});
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"lanes", lanes}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(36, 4), "on"); }));
	f.settle();
	f.click(of(".pattern-tool[pattern-tool=select]"));
	// A drag of a selected step moves it to another lane and index (p. 926).
	advanceUi();
	f.click(of(cell(36, 0)));
	REQUIRE(f.has(cell(36, 0), "selected"));
	advanceUi();
	f.app.ui().drag(f.window, f.center(cell(36, 0)), f.center(cell(38, 5)));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{2, 5}; }));
	CHECK(f.steps(36) == std::vector<int>{4});
	CHECK(f.lane(38).at("steps").at(1).at("velocity") == 90);
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(38, 5), "selected"); }));
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 4}; }));
	CHECK(f.steps(38) == std::vector<int>{2});
	f.settle();
	// With Alt held during the drag the step is copied and stays.
	advanceUi();
	f.click(of(cell(36, 0)));
	REQUIRE(f.has(cell(36, 0), "selected"));
	advanceUi();
	f.app.ui().press(f.window, f.center(cell(36, 0)), ui::MouseButton::Left);
	f.app.ui().move(f.window, f.center(cell(36, 2)), {"alt"});
	f.app.ui().release(f.window, f.center(cell(36, 2)), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 2, 4}; }));
	CHECK(f.lane(36).at("steps").at(1).at("velocity") == 90);
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 4}; }));
	f.settle();
	// Copy (Mod+C) and paste (Mod+V) at the selected step, cut (Mod+X) and duplicate (Mod+D).
	advanceUi();
	f.click(of(cell(36, 0)));
	f.click(of(cell(36, 4)), 1, {"shift"});
	REQUIRE(f.has(cell(36, 4), "selected"));
	f.app.ui().key(f.window, "Mod+C");
	f.app.shell().step(std::chrono::milliseconds(0));
	advanceUi();
	f.click(of(cell(38, 2)));
	REQUIRE(f.has(cell(38, 2), "selected"));
	f.app.ui().key(f.window, "Mod+V");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{2, 6}; }));
	CHECK(f.lane(38).at("steps").at(1).at("velocity") == 80);
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{2}; }));
	f.settle();
	advanceUi();
	f.click(of(cell(36, 0)));
	f.click(of(cell(36, 4)), 1, {"shift"});
	f.app.ui().key(f.window, "Mod+D");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 4, 5, 9}; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(36, 5), "selected"); }));
	f.app.ui().key(f.window, "Mod+X");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 4}; }));
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 4, 5, 9}; }));
}

TEST_CASE("ties are drawn by dragging a step's end and cut with the scissors pointer", "[ui]")
{
	Fixture f;
	Json lanes = Json::array();
	lanes.push_back({{"pitch", 36}, {"steps", {{{"index", 1}}}}});
	lanes.push_back({{"pitch", 38}, {"steps", {{{"index", 15}}}}});
	lanes.push_back({{"pitch", 42}, {"steps", Json::array()}});
	lanes.push_back({{"pitch", 46}, {"steps", Json::array()}});
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"lanes", lanes}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(36, 1), "on"); }));
	f.settle();
	// At a step's end the pointer is the tie's double arrow; dragging right ties the cells it covers.
	const ui::Target end = f.edge(cell(36, 1), 4.0, false);
	f.app.ui().move(f.window, end);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.ui().windows().at("cursor").get<std::string>() == "ew-resize");
	f.app.ui().press(f.window, end, ui::MouseButton::Left);
	f.app.ui().move(f.window, f.center(cell(36, 3)));
	f.app.ui().release(f.window, f.center(cell(36, 3)), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.lane(36).at("steps").at(0).at("length") == 3; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(36, 3), "tied"); }));
	CHECK(f.has(cell(36, 2), "tied"));
	// Over a tie's grid line the pointer is the scissors; a click splits the tie there (p. 927).
	const ui::Target line = f.edge(cell(36, 2), 3.0, true);
	f.app.ui().move(f.window, line);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.app.ui().windows().at("cursor").get<std::string>() == "tool-split");
	f.app.ui().click(f.window, line, ui::MouseButton::Left, 1, {});
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{1, 2}; }));
	CHECK(f.lane(36).at("steps").at(0).at("length") == 1);
	CHECK(f.lane(36).at("steps").at(1).at("length") == 2);
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.lane(36).at("steps").at(0).at("length") == 3; }));
	f.settle();
	// Dragging one cell left of the step's start leaves it one cell; its other steps stay (p. 927).
	f.app.call("pattern.set",
		{{"pattern", f.pattern}, {"lanes", {{{"pitch", 42}, {"steps", {{{"index", 4}}, {{"index", 8}}}}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(42, 8), "on"); }));
	f.settle();
	const ui::Target end4 = f.edge(cell(42, 4), 4.0, false);
	f.app.ui().press(f.window, end4, ui::MouseButton::Left);
	f.app.ui().move(f.window, f.center(cell(42, 3)));
	f.app.ui().release(f.window, f.center(cell(42, 3)), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.steps(42) == std::vector<int>{4, 8});
	CHECK(f.lane(42).at("steps").at(0).at("length") == 1);
	CHECK_FALSE(f.has(cell(42, 4), "tied"));
}

TEST_CASE("Apply Legato extends steps to the next step and Remove Legato sets them back", "[ui]")
{
	Fixture f;
	Json lanes = Json::array();
	lanes.push_back({{"pitch", 60}, {"steps", {{{"index", 0}}, {{"index", 4}}}}});
	lanes.push_back({{"pitch", 64}, {"steps", {{{"index", 0}}, {{"index", 8}}}}});
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"mode", "poly"}, {"lanes", lanes}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 4), "on"); }));
	f.settle();
	f.click(of(".pattern-inspector [pattern-edit=legato]"));
	REQUIRE(f.app.waitUntil([&] { return f.lane(60).at("steps").at(0).at("length") == 4; }));
	// Both lanes follow the pattern's length and resolution, so the next step of either lane is next (p. 903).
	CHECK(f.lane(60).at("steps").at(1).at("length") == 4);
	CHECK(f.lane(64).at("steps").at(0).at("length") == 4);
	CHECK(f.lane(64).at("steps").at(1).at("length") == 8);
	f.settle();
	f.click(of(".pattern-tool[pattern-tool=select]"));
	f.click(of(cell(60, 4)));
	REQUIRE(f.has(cell(60, 4), "selected"));
	f.click(of(".pattern-inspector [pattern-edit=removeLegato]"));
	REQUIRE(f.app.waitUntil([&] { return f.lane(60).at("steps").at(1).at("length") == 1; }));
	CHECK(f.lane(60).at("steps").at(0).at("length") == 4);
	CHECK(f.lane(64).at("steps").at(1).at("length") == 8);
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.lane(60).at("steps").at(1).at("length") == 4; }));
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.lane(60).at("steps").at(0).at("length") == 1; }));
	CHECK(f.lane(64).at("steps").at(0).at("length") == 1);
	// In mono mode the steps are on different lanes: each extends to the next start in the pattern (p. 903).
	Json mono = Json::array();
	mono.push_back({{"pitch", 60}, {"steps", {{{"index", 0}}, {{"index", 8}}}}});
	mono.push_back({{"pitch", 64}, {"steps", {{{"index", 4}}}}});
	mono.push_back({{"pitch", 67}, {"steps", {{{"index", 12}}}}});

	f.app.call("pattern.set", {{"pattern", f.pattern}, {"mode", "mono"}, {"lanes", mono}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(67, 12), "on"); }));
	f.settle();
	f.click(of(".pattern-inspector [pattern-edit=legato]"));
	REQUIRE(f.app.waitUntil([&] { return f.lane(60).at("steps").at(0).at("length") == 4; }));
	CHECK(f.lane(64).at("steps").at(0).at("length") == 4);
	CHECK(f.lane(60).at("steps").at(1).at("length") == 4);
	CHECK(f.lane(67).at("steps").at(0).at("length") == 4);
	// With the step selection tool only the selected step changes.
	f.settle();
	f.click(of(".pattern-tool[pattern-tool=select]"));
	f.click(of(cell(64, 4)));
	f.click(of(".pattern-inspector [pattern-edit=removeLegato]"));
	REQUIRE(f.app.waitUntil([&] { return f.lane(64).at("steps").at(0).at("length") == 1; }));
	CHECK(f.lane(60).at("steps").at(0).at("length") == 4);
	CHECK(f.lane(67).at("steps").at(0).at("length") == 4);
}

TEST_CASE("step input in the pattern editor inserts steps, moves the cursor and clears positions", "[ui]")
{
	Fixture f;
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"mode", "poly"}});
	REQUIRE(f.app.waitUntil([&] { return f.has(".pattern-mode[pattern-mode=poly]", "checked"); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".pattern-step").size() == 400U; }));
	REQUIRE(f.elements("#pattern-step-input").size() == 1);
	CHECK_FALSE(f.has(cell(60, 0), "step-input"));
	f.click(of("#pattern-step-input"));
	REQUIRE(f.app.waitUntil([&] { return f.app.call("editor.get", {{"editor", "window"}}).at("stepInput") == true; }));
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 0), "step-input"); }));
	// Notes played through the engine go in at the cursor; the cursor moves on.
	const Json added =
		f.app.call("editor.input", {{"editor", "window"}, {"notes", Json::array({{{"pitch", 60}}, {{"pitch", 64}}})}});
	CHECK(added.at("steps").size() == 2);
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 0), "on") && f.has(cell(64, 0), "on"); }));
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 1), "step-input"); }));
	// A click in the steps moves the step input cursor (p. 920).
	f.click(of(cell(64, 4)));
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 4), "step-input"); }));
	CHECK(f.app.call("editor.get", {{"editor", "window"}}).at("stepPosition") == 4);
	// Right and Left Arrow move the cursor one cell.
	f.app.ui().key(f.window, "Right");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 5), "step-input"); }));
	f.app.ui().key(f.window, "Left");
	f.app.ui().key(f.window, "Left");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 3), "step-input"); }));
	// Delete clears the input position from all lanes; Shift+Right clears the next column and moves there.
	f.app.call("editor.set", {{"editor", "window"}, {"stepPosition", 4}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 4), "step-input"); }));
	f.app.call("editor.input", {{"editor", "window"}, {"notes", Json::array({{{"pitch", 60}}, {{"pitch", 64}}})}});
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{0, 4}; }));
	REQUIRE(f.app.waitUntil([&] { return f.steps(64) == std::vector<int>{0, 4}; }));
	f.settle();
	f.app.call("editor.set", {{"editor", "window"}, {"stepPosition", 4}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 4), "step-input"); }));
	f.settle();
	f.app.ui().key(f.window, "Delete");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{0}; }));
	REQUIRE(f.app.waitUntil([&] { return f.steps(64) == std::vector<int>{0}; }));
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{0, 4}; }));
	f.settle();
	f.app.call("editor.set", {{"editor", "window"}, {"stepPosition", 3}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 3), "step-input"); }));
	f.app.ui().key(f.window, "Shift+Right");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{0}; }));
	REQUIRE(f.app.waitUntil([&] { return f.steps(64) == std::vector<int>{0}; }));
	CHECK(f.app.call("editor.get", {{"editor", "window"}}).at("stepPosition") == 4);
	// A shorter Number of Steps wraps the cursor into the pattern.
	f.app.call("editor.set", {{"editor", "window"}, {"stepPosition", 10}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 10), "step-input"); }));
	f.click(of("#pattern-length"));
	f.click(of("#pattern-length-menu menuitem[length=\"8\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 2), "step-input"); }));
	CHECK(f.app.call("editor.get", {{"editor", "window"}}).at("content") == "pattern");
	// In drum mode the toolbar has no Step Input button.
	f.click(of(".pattern-mode[pattern-mode=drum]"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".pattern-mode[pattern-mode=drum]", "checked"); }));
	REQUIRE(f.app.waitUntil([&] { return f.elements("#pattern-step-input").empty(); }));
}

TEST_CASE("the context menus edit lanes, steps and patterns", "[ui]")
{
	Fixture f;
	Json lanes = Json::array();
	lanes.push_back({{"pitch", 36}, {"steps", {{{"index", 0}}, {{"index", 4}}}}});
	lanes.push_back({{"pitch", 38}, {"steps", Json::array()}});
	lanes.push_back({{"pitch", 42}, {"steps", Json::array()}});
	lanes.push_back({{"pitch", 46}, {"steps", Json::array()}});
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"lanes", lanes}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(36, 4), "on"); }));
	f.settle();
	// Right-clicking a lane opens its menu; Copy Steps to Lane copies the steps to another lane.
	f.rightClick(of(".pattern-lane[pitch=\"36\"] .pattern-lane-controls"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#pattern-lane-menu [pattern-context=renameLane]"); }));
	f.app.ui().move(f.window, of("#pattern-lane-menu menuitem[submenu=copyToLane]"));
	REQUIRE(
		f.app.waitUntil([&] { return f.visible("#pattern-lane-menu [pattern-context=copyToLane][pitch=\"38\"]"); }));
	f.click(of("#pattern-lane-menu [pattern-context=copyToLane][pitch=\"38\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{0, 4}; }));
	// Rename Step Lane opens a field in place; every keystroke changes it, Enter keeps the typed name.
	f.rightClick(of(".pattern-lane[pitch=\"36\"] .pattern-lane-controls"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#pattern-lane-menu [pattern-context=renameLane]"); }));
	f.click(of("#pattern-lane-menu [pattern-context=renameLane]"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".pattern-lane[pitch=\"36\"]", "renaming"); }));
	f.app.ui().key(f.window, "Mod+A");
	f.app.ui().text(f.window, "Ki");
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.has(".pattern-lane[pitch=\"36\"]", "renaming"));
	f.app.ui().text(f.window, "ck");
	f.app.ui().key(f.window, "Enter");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.text(".pattern-lane[pitch=\"36\"] .pattern-lane-name") == "Kick"; }));
	CHECK(f.lane(36).at("name") == "Kick");
	// A lane without a name keeps it empty when the field goes away without another name typed.
	f.rightClick(of(".pattern-lane[pitch=\"38\"] .pattern-lane-controls"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#pattern-lane-menu [pattern-context=renameLane]"); }));
	f.click(of("#pattern-lane-menu [pattern-context=renameLane]"));
	REQUIRE(f.app.waitUntil([&] { return f.has(".pattern-lane[pitch=\"38\"]", "renaming"); }));
	f.app.ui().key(f.window, "Enter");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return !f.has(".pattern-lane[pitch=\"38\"]", "renaming"); }));
	CHECK(f.lane(38).value("name", std::string()).empty());
	// Only drum mode renames lanes: no name field is built for melodic mode's rows.
	CHECK(f.elements(".pattern-lane-name-field").size() == 4);
	// Double Step Resolution of Step Lane doubles the lane's resolution, length and steps.
	f.rightClick(of(".pattern-lane[pitch=\"36\"] .pattern-lane-controls"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#pattern-lane-menu [pattern-context=doubleLaneResolution]"); }));
	f.click(of("#pattern-lane-menu [pattern-context=doubleLaneResolution]"));
	REQUIRE(f.app.waitUntil([&] { return f.lane(36).at("resolution") == "1/32"; }));
	CHECK(f.lane(36).at("length") == 32);
	CHECK(f.steps(36) == std::vector<int>{0, 8});
	CHECK(f.patternJson().at("length") == 16);
	// Remove all Steps from Step Lane and from the Pattern, and Remove Step Lane.
	f.rightClick(of(".pattern-lane[pitch=\"36\"] .pattern-lane-controls"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#pattern-lane-menu [pattern-context=clearLane]"); }));
	f.click(of("#pattern-lane-menu [pattern-context=clearLane]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36).empty(); }));
	f.rightClick(of(".pattern-lane[pitch=\"38\"] .pattern-lane-controls"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#pattern-lane-menu [pattern-context=clearPattern]"); }));
	f.click(of("#pattern-lane-menu [pattern-context=clearPattern]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(38).empty(); }));
	f.settle();
	f.app.call("history.undo");
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 8}; }));
	f.settle();
	f.rightClick(of(".pattern-lane[pitch=\"38\"] .pattern-lane-controls"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#pattern-lane-menu [pattern-context=removeLane]"); }));
	f.click(of("#pattern-lane-menu [pattern-context=removeLane]"));
	REQUIRE(f.app.waitUntil([&] { return f.elements(".pattern-lane").size() == 3; }));
	CHECK(f.lane(38).is_null());
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.elements(".pattern-lane").size() == 4; }));
	f.settle();
	// Sort Lanes by Pitch orders the lanes by pitch.
	Json sorted = Json::array();
	sorted.push_back({{"pitch", 46}, {"steps", {{{"index", 0}}}}});
	sorted.push_back({{"pitch", 36}, {"steps", {{{"index", 0}}}}});
	sorted.push_back({{"pitch", 42}, {"steps", {{{"index", 0}}}}});
	sorted.push_back({{"pitch", 38}, {"steps", {{{"index", 0}}}}});
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"lanes", sorted}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(46, 0), "on"); }));
	f.settle();
	f.rightClick(of(".pattern-lane[pitch=\"46\"] .pattern-lane-controls"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#pattern-lane-menu [pattern-context=sortLanes]"); }));
	f.click(of("#pattern-lane-menu [pattern-context=sortLanes]"));
	REQUIRE(f.app.waitUntil([&] { return f.patternJson().at("lanes").at(0).at("pitch") == 36; }));
	REQUIRE(f.app.waitUntil([&] { return !f.elements(".pattern-lane").at(0).at("box").empty(); }));
	// Right-clicking a step opens the step menu, which selects it and has no lane control options.
	f.click(of(".pattern-tool[pattern-tool=select]"));
	advanceUi();
	f.rightClick(of(cell(36, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#pattern-step-menu [pattern-context=duplicate]"); }));
	CHECK(f.elements("#pattern-step-menu [pattern-context=renameLane]").empty());
	REQUIRE(f.has(cell(36, 0), "selected"));
	f.click(of("#pattern-step-menu [pattern-context=duplicate]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 1}; }));
}

TEST_CASE("Randomize Parameter randomizes the chosen parameter between its minimum and maximum", "[ui]")
{
	Fixture f;
	Json lanes = Json::array();
	lanes.push_back({{"pitch", 36}, {"steps", {{{"index", 0}, {"velocity", 100}}, {{"index", 4}, {"velocity", 80}}}}});
	lanes.push_back({{"pitch", 38}, {"steps", Json::array()}});
	lanes.push_back({{"pitch", 42}, {"steps", Json::array()}});
	lanes.push_back({{"pitch", 46}, {"steps", Json::array()}});
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"lanes", lanes}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(36, 4), "on"); }));
	f.settle();
	const auto type = [&](const std::string& selector, const std::string& text)
	{
		f.click(of(selector), 2);
		f.app.ui().key(f.window, "Mod+A");
		f.app.ui().text(f.window, text);
		f.app.ui().key(f.window, "Enter");
		f.app.shell().step(std::chrono::milliseconds(0));
	};
	const std::string minField = ".pattern-parameters valuefield[pattern-randomize=minimum]";
	const std::string maxField = ".pattern-parameters valuefield[pattern-randomize=maximum]";
	// Minimum and maximum of 60 set the lane's velocities to 60.
	type(minField, "60");
	type(maxField, "60");
	f.click(of("#pattern-randomize-parameter"));
	REQUIRE(f.app.waitUntil([&] { return f.lane(36).at("steps").at(0).at("velocity") == 60; }));
	CHECK(f.lane(36).at("steps").at(1).at("velocity") == 60);
	// The range is per parameter: probability has its own, and fractional values round to two decimals.
	f.click(of(".pattern-parameter[parameter=probability]"));
	REQUIRE(f.has(".pattern-parameter[parameter=probability]", "checked"));
	type(minField, "0.25");
	type(maxField, "0.25");
	f.click(of("#pattern-randomize-parameter"));
	REQUIRE(f.app.waitUntil(
		[&] { return std::abs(f.lane(36).at("steps").at(0).at("probability").get<double>() - 0.25) < 1e-6; }));
	f.settle();
	// Selected steps only: selecting the step at 4 and setting velocity to 30 changes just it.
	f.click(of(".pattern-parameter[parameter=velocity]"));
	REQUIRE(f.has(".pattern-parameter[parameter=velocity]", "checked"));
	type(minField, "30");
	type(maxField, "30");
	f.click(of(".pattern-tool[pattern-tool=select]"));
	f.click(of(cell(36, 4)));
	REQUIRE(f.has(cell(36, 4), "selected"));
	f.click(of("#pattern-randomize-parameter"));
	REQUIRE(f.app.waitUntil([&] { return f.lane(36).at("steps").at(1).at("velocity") == 30; }));
	CHECK(f.lane(36).at("steps").at(0).at("velocity") == 60);
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.lane(36).at("steps").at(1).at("velocity") == 60; }));
}

TEST_CASE("in drum mode moving, copying and pasting steps follows the lanes' rows", "[ui]")
{
	Fixture f;
	Json lanes = Json::array();
	lanes.push_back({{"pitch", 36}, {"steps", {{{"index", 0}}}}});
	lanes.push_back({{"pitch", 38}, {"steps", Json::array()}});
	lanes.push_back({{"pitch", 42}, {"steps", {{{"index", 0}}}}});
	lanes.push_back({{"pitch", 46}, {"steps", Json::array()}});
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"lanes", lanes}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(42, 0), "on"); }));
	f.settle();
	f.click(of(".pattern-tool[pattern-tool=select]"));
	advanceUi();
	f.click(of(cell(36, 0)));
	f.click(of(cell(42, 0)), 1, {"shift"});
	REQUIRE(f.has(cell(42, 0), "selected"));
	// Dragging the selected steps one lane down moves 36 to 38 and 42 to 46; no lane 44 is made.
	advanceUi();
	f.app.ui().drag(f.window, f.center(cell(36, 0)), f.center(cell(38, 0)));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{0}; }));
	CHECK(f.steps(46) == std::vector<int>{0});
	CHECK(f.steps(36).empty());
	CHECK(f.steps(42).empty());
	CHECK(f.lane(44).is_null());
	CHECK(f.elements(".pattern-lane").size() == 4);
	f.settle();
	// A step that would end beyond the last row is left out: 38 goes to 42, 46 stays.
	advanceUi();
	f.click(of(cell(38, 0)));
	f.click(of(cell(46, 0)), 1, {"shift"});
	REQUIRE(f.has(cell(46, 0), "selected"));
	advanceUi();
	f.app.ui().drag(f.window, f.center(cell(38, 0)), f.center(cell(42, 0)));
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(42) == std::vector<int>{0}; }));
	CHECK(f.steps(46) == std::vector<int>{0});
	CHECK(f.steps(38).empty());
	CHECK(f.elements(".pattern-lane").size() == 4);
	CHECK(f.lane(44).is_null());
	f.settle();
	// Paste by rows too: copying steps of 36 and 42 and pasting at 38 puts them on 38 and 46.
	Json paste = Json::array();
	paste.push_back({{"pitch", 36}, {"steps", {{{"index", 0}}}}});
	paste.push_back({{"pitch", 38}, {"steps", Json::array()}});
	paste.push_back({{"pitch", 42}, {"steps", {{{"index", 0}}}}});
	paste.push_back({{"pitch", 46}, {"steps", Json::array()}});
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"lanes", paste}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(42, 0), "on"); }));
	f.settle();
	advanceUi();
	f.click(of(cell(36, 0)));
	f.click(of(cell(42, 0)), 1, {"shift"});
	f.app.ui().key(f.window, "Mod+C");
	f.app.shell().step(std::chrono::milliseconds(0));
	advanceUi();
	f.click(of(cell(38, 0)));
	f.app.ui().key(f.window, "Mod+V");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(38, 0), "on"); }));
	CHECK(f.steps(46) == std::vector<int>{0});
	CHECK(f.lane(44).is_null());
	CHECK(f.elements(".pattern-lane").size() == 4);
}

TEST_CASE("pasting, duplicating and copying steps keeps ties, lane lengths and the clicked cell", "[ui]")
{
	Fixture f;
	Json lanes = Json::array();
	lanes.push_back({{"pitch", 36}, {"length", 32},
		{"steps", {{{"index", 0}, {"length", 4}}, {{"index", 8}}, {{"index", 20}}, {{"index", 30}}}}});
	lanes.push_back({{"pitch", 38}, {"steps", Json::array()}});
	lanes.push_back({{"pitch", 42}, {"steps", Json::array()}});
	lanes.push_back({{"pitch", 46}, {"steps", Json::array()}});
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"lanes", lanes}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(36, 30), "on"); }));
	f.settle();
	f.click(of(".pattern-tool[pattern-tool=select]"));
	// Duplicating a 4-cell step puts its copy after its span, not inside it.
	advanceUi();
	f.click(of(cell(36, 1)));
	REQUIRE(f.has(cell(36, 0), "selected"));
	f.app.ui().key(f.window, "Mod+D");
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 4, 8, 20, 30}; }));
	CHECK(f.lane(36).at("steps").at(0).at("length") == 4);
	CHECK(f.lane(36).at("steps").at(1).at("length") == 4);
	CHECK(f.lane(36).at("steps").at(1).at("index") == 4);
	f.settle();
	f.app.call("history.undo");
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 8, 20, 30}; }));
	f.settle();
	// Copying the lane to a 16-step lane keeps the steps and ties that fit and leaves the others out.
	f.rightClick(of(".pattern-lane[pitch=\"36\"] .pattern-lane-controls"));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#pattern-lane-menu [pattern-context=renameLane]"); }));
	f.app.ui().move(f.window, of("#pattern-lane-menu menuitem[submenu=copyToLane]"));
	REQUIRE(
		f.app.waitUntil([&] { return f.visible("#pattern-lane-menu [pattern-context=copyToLane][pitch=\"38\"]"); }));
	f.click(of("#pattern-lane-menu [pattern-context=copyToLane][pitch=\"38\"]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(38) == std::vector<int>{0, 8}; }));
	CHECK(f.lane(38).at("steps").at(0).at("length") == 4);
	CHECK(f.lane(36).at("steps").size() == 4);
	// In mono mode a pasted tie removes what it covers, and the context menu's Paste uses the cell
	// clicked.
	f.app.call("pattern.set",
		{{"pattern", f.pattern}, {"mode", "mono"},
			{"lanes", {{{"pitch", 60}, {"steps", {{{"index", 0}, {"length", 4}}, {{"index", 8}}}}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(60, 0), "on"); }));
	f.settle();
	advanceUi();
	f.click(of(cell(60, 0)));
	REQUIRE(f.has(cell(60, 0), "selected"));
	f.app.ui().key(f.window, "Mod+C");
	f.app.shell().step(std::chrono::milliseconds(0));
	advanceUi();
	f.rightClick(of(cell(62, 6)));
	REQUIRE(f.app.waitUntil([&] { return f.visible("#pattern-step-menu [pattern-context=paste]"); }));
	f.click(of("#pattern-step-menu [pattern-context=paste]"));
	REQUIRE(f.app.waitUntil([&] { return f.steps(62) == std::vector<int>{6}; }));
	CHECK(f.lane(62).at("steps").at(0).at("length") == 4);
	CHECK(f.steps(60) == std::vector<int>{0});
	CHECK(f.lane(60).at("steps").at(0).at("length") == 4);
}

TEST_CASE("a click on a step's end removes it when narrow cells make the whole cell a tie handle", "[ui]")
{
	Fixture f;
	f.app.call("pattern.set",
		{{"pattern", f.pattern}, {"length", 128}, {"lanes", {{{"pitch", 36}, {"steps", {{{"index", 0}}}}}}}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(36, 0), "on"); }));
	f.settle();
	// The cells are narrower than 12dp, so the whole cell is the tie handle: a click without a drag
	// still removes the step, as elsewhere on it (p. 923).
	f.click(of(cell(36, 0)));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36).empty(); }));
}

TEST_CASE("cutting ties with the step selection tool cuts the clicked tie or the selected ones", "[ui]")
{
	Fixture f;
	const auto ties = []
	{
		Json lanes = Json::array();
		for (const int pitch : {60, 64, 67})
			lanes.push_back({{"pitch", pitch}, {"steps", {{{"index", 0}, {"length", 4}}}}});
		return lanes;
	};
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"mode", "poly"}, {"lanes", ties()}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(67, 3), "tied"); }));
	f.settle();
	f.click(of(".pattern-tool[pattern-tool=select]"));
	// The clicked tie isn't selected: only it is cut, not the selected step's tie on the other lane.
	advanceUi();
	f.click(of(cell(64, 0)));
	REQUIRE(f.has(cell(64, 0), "selected"));
	advanceUi();
	f.click(f.edge(cell(60, 1), 3.0, true), 1, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{0, 1}; }));
	CHECK(f.lane(60).at("steps").at(0).at("length") == 1);
	CHECK(f.steps(64) == std::vector<int>{0});
	CHECK(f.lane(64).at("steps").at(0).at("length") == 4);
	CHECK(f.steps(67) == std::vector<int>{0});
	f.settle();
	// With the clicked tie selected, the selected steps' ties at the line are cut; unselected ones
	// stay.
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"mode", "poly"}, {"lanes", ties()}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(67, 3), "tied"); }));
	f.settle();
	advanceUi();
	f.click(of(cell(60, 0)));
	f.click(of(cell(64, 0)), 1, {"shift"});
	REQUIRE(f.has(cell(60, 0), "selected"));
	REQUIRE(f.has(cell(64, 0), "selected"));
	advanceUi();
	f.click(f.edge(cell(60, 1), 3.0, true), 1, {"alt"});
	REQUIRE(f.app.waitUntil([&] { return f.steps(60) == std::vector<int>{0, 1}; }));
	REQUIRE(f.app.waitUntil([&] { return f.steps(64) == std::vector<int>{0, 1}; }));
	CHECK(f.lane(60).at("steps").at(0).at("length") == 1);
	CHECK(f.lane(64).at("steps").at(0).at("length") == 1);
	CHECK(f.steps(67) == std::vector<int>{0});
	CHECK(f.lane(67).at("steps").at(0).at("length") == 4);
}

TEST_CASE("a plain click selects only one of several selected steps, and Alt changes a drag as it is pressed", "[ui]")
{
	Fixture f;
	Json lanes = Json::array();
	lanes.push_back({{"pitch", 36}, {"steps", {{{"index", 0}}, {{"index", 8}}}}});
	f.app.call("pattern.set", {{"pattern", f.pattern}, {"lanes", lanes}});
	REQUIRE(f.app.waitUntil([&] { return f.has(cell(36, 8), "on"); }));
	f.settle();
	f.click(of(".pattern-tool[pattern-tool=select]"));
	advanceUi();
	f.click(of(cell(36, 0)));
	f.click(of(cell(36, 8)), 1, {"shift"});
	REQUIRE(f.has(cell(36, 0), "selected"));
	REQUIRE(f.has(cell(36, 8), "selected"));
	// A plain click on one of them selects only that one.
	advanceUi();
	f.click(of(cell(36, 0)));
	CHECK(f.has(cell(36, 0), "selected"));
	CHECK_FALSE(f.has(cell(36, 8), "selected"));
	// Drag with the mouse, then press Alt: the steps are copied instead of moved (p. 926).
	advanceUi();
	f.app.ui().press(f.window, f.center(cell(36, 0)), ui::MouseButton::Left);
	f.app.ui().move(f.window, f.center(cell(36, 2)));
	REQUIRE(f.has(cell(36, 2), "on"));
	CHECK_FALSE(f.has(cell(36, 0), "on"));
	f.app.ui().key(f.window, "Alt", ui::KeyAction::Down);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.has(cell(36, 0), "on"));
	REQUIRE(f.has(cell(36, 2), "on"));
	f.app.ui().release(f.window, f.center(cell(36, 2)), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 2, 8}; }));
	f.settle();
	// Drag with Alt, then release it: the steps move instead of being copied.
	advanceUi();
	f.click(of(cell(36, 8)));
	REQUIRE(f.has(cell(36, 8), "selected"));
	advanceUi();
	f.app.ui().press(f.window, f.center(cell(36, 8)), ui::MouseButton::Left);
	f.app.ui().move(f.window, f.center(cell(36, 10)), {"alt"});
	REQUIRE(f.has(cell(36, 8), "on"));
	REQUIRE(f.has(cell(36, 8), "on"));
	REQUIRE(f.has(cell(36, 10), "on"));
	f.app.ui().key(f.window, "Alt", ui::KeyAction::Up);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.has(cell(36, 10), "on"));
	CHECK_FALSE(f.has(cell(36, 8), "on"));
	f.app.ui().release(f.window, f.center(cell(36, 10)), ui::MouseButton::Left);
	f.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(f.app.waitUntil([&] { return f.steps(36) == std::vector<int>{0, 2, 10}; }));
}

TEST_CASE("the pattern editor's keys act only while it has the focus, and the Edit commands reach it", "[ui]")
{
	test::UiApp app{{1200, 800}};
	app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
	const uint64_t pattern = app.call("pattern.add", {{"track", track}}).at("pattern").at("id").get<uint64_t>();
	const uint64_t part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}, {"pattern", pattern}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	app.call("midiPart.add", {{"track", track}, {"position", g_bar}, {"length", g_bar}});
	app.call("pattern.set",
		{{"pattern", pattern}, {"mode", "poly"},
			{"lanes",
				{{{"pitch", 60}, {"steps", {{{"index", 0}, {"velocity", 90}}, {{"index", 4}, {"velocity", 60}}}}}}}});
	app.call("editor.open", {{"editor", "lower"}, {"parts", {part}}});
	const auto elements = [&](const std::string& selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements"); };
	const auto has = [&](int pitch, int index, const std::string& name)
	{
		const Json found = elements("#lower-zone " + cell(pitch, index));
		if (found.empty())
			return false;
		const Json names = found.at(0).value("classes", Json::array());
		return std::find(names.begin(), names.end(), name) != names.end();
	};
	REQUIRE(app.waitUntil([&] { return !elements("#lower-zone .pattern-editor .pattern-step").empty(); }));
	app.call("editor.set", {{"editor", "lower"}, {"stepInput", true}});
	REQUIRE(app.waitUntil([&] { return has(60, 0, "step-input"); }));
	REQUIRE(app.waitUntil([&] { return app.appUi().trackList() != nullptr; }));
	// With the focus in the project window, Delete doesn't clear the pattern steps and the pattern editor takes
	// no keys.
	advanceUi();
	app.ui().click(std::nullopt, of("#track-list listitem[value=\"" + std::to_string(track) + "\"] .track-name"),
		ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	advanceUi();
	app.ui().key(std::nullopt, "Delete");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.call("project.get").at("midiParts").size() == 2);
	CHECK(app.call("editor.get", {{"editor", "lower"}}).at("stepPosition") == 0);
	CHECK(has(60, 0, "on"));
	app.ui().key(std::nullopt, "Mod+A");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(has(60, 0, "selected"));
	// With the focus in the pattern editor, the arrow keys move the step input cursor and Delete clears the steps
	// at it, not the project's events.
	advanceUi();
	app.ui().click(std::nullopt, of("#lower-zone " + cell(60, 0)), ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().key(std::nullopt, "Right");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return app.call("editor.get", {{"editor", "lower"}}).at("stepPosition") == 1; }));
	app.ui().key(std::nullopt, "Left");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return app.call("editor.get", {{"editor", "lower"}}).at("stepPosition") == 0; }));
	REQUIRE(app.waitUntil([&] { return has(60, 0, "step-input"); }));
	app.ui().key(std::nullopt, "Delete");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return !has(60, 0, "on"); }));
	CHECK(app.call("project.get").at("midiParts").size() == 2);
	CHECK(has(60, 4, "on"));
	// The Edit menu's commands and their keys act on the pattern editor's steps.
	app.call("editor.set", {{"editor", "lower"}, {"stepInput", false}});
	REQUIRE(app.waitUntil([&] { return !has(60, 0, "step-input"); }));
	app.ui().click(std::nullopt, of("#lower-zone .pattern-tool[pattern-tool=select]"), ui::MouseButton::Left, 1, {});
	advanceUi();
	app.ui().click(std::nullopt, of("#lower-zone " + cell(60, 4)), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return has(60, 4, "selected"); }));
	app.ui().key(std::nullopt, "Mod+C");
	app.shell().step(std::chrono::milliseconds(0));
	// Paste the copied step over the step at 0 at the empty cell 8 by the context menu? The keyboard
	// pastes at the selected step; duplicate the step at 4 to 5, then cut it again.
	app.ui().key(std::nullopt, "Mod+D");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return has(60, 5, "on"); }));
	CHECK(has(60, 5, "selected"));
	app.ui().key(std::nullopt, "Mod+X");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return !has(60, 5, "on"); }));
	// Select All and Select None reach the pattern editor too, also from the menu (no zone).
	app.keys().run("edit.selectAll", Json::object(), app.main(), nullptr);
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return has(60, 4, "selected"); }));
	CHECK(app.keys().canRun("edit.cut", app.main(), nullptr));
	app.keys().run("edit.selectNone", Json::object(), app.main(), nullptr);
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return !has(60, 4, "selected"); }));
	CHECK_FALSE(app.keys().canRun("edit.cut", app.main(), nullptr));
	// Cut the step at 4 and paste it at the selected step 4 again: the copied step is inserted.
	advanceUi();
	app.ui().click(std::nullopt, of("#lower-zone " + cell(60, 4)), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return has(60, 4, "selected"); }));
	app.ui().key(std::nullopt, "Mod+X");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return !has(60, 4, "on"); }));
	app.ui().key(std::nullopt, "Mod+V");
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return has(60, 0, "on"); }));
	CHECK(app.call("project.get").at("midiParts").size() == 2);
}
