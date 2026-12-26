// SPDX-License-Identifier: GPL-3.0-or-later
// UI tests of the mouse pointer by context (#469, #1857, docs/features/pointers.md): hovering an element through
// ui::Automation shows the pointer that says what a drag or click there does, as MCP's ui_windows reports the one the
// window system was asked for. The event lanes' other tool pointers are in uiapp_tests.cpp and eventediting_tests.cpp,
// the sample and audio part editors' in their own tests.
#include "uiapp.h"

#include "engine/time/tempomap.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/eventdisplay.h"
#include "ui/keyeditor.h"
#include "ui/midieditor.h"
#include "ui/shell.h"
#include "ui/tracklist.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Input.h>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	ui::Target at(const std::string& selector)
	{
		return {selector, 0, std::nullopt};
	}

	ui::Target point(int x, int y)
	{
		return {"", 0, ui::Point{x, y}};
	}

	// The middle of the one element the selector matches, in the window's pixels.
	ui::Target middle(test::UiApp& app, const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 0).at("elements");
		REQUIRE(found.size() == 1);
		const Json& box = found[0].at("box");
		return point(box.at("x").get<int>() + (box.at("width").get<int>() / 2),
			box.at("y").get<int>() + (box.at("height").get<int>() / 2));
	}

	// The middle of the part of an element that a scrolling container shows, for an element larger than the
	// container: scrolling it into view only lines up one of its edges, which leaves its middle hidden.
	ui::Target middleShown(test::UiApp& app, const std::string& selector, const std::string& container)
	{
		const auto box = [&](const std::string& matching)
		{ return app.ui().dom(std::nullopt, matching, 0).at("elements").at(0).at("box"); };
		const Json shown = box(selector);
		const Json view = box(container);
		const auto centre = [&](const char* start, const char* length)
		{
			const int from = std::max(shown.at(start).get<int>(), view.at(start).get<int>());
			const int to = std::min(shown.at(start).get<int>() + shown.at(length).get<int>(),
				view.at(start).get<int>() + view.at(length).get<int>());
			return from + ((to - from) / 2);
		};
		return point(centre("x", "width"), centre("y", "height"));
	}

	// The pointer that shows, by the name the style sheets give it: empty for the OS's arrow.
	std::string pointer(test::UiApp& app)
	{
		app.shell().step(std::chrono::milliseconds(0));
		return app.ui().windows().at("cursor").get<std::string>();
	}

	std::string pointerOver(test::UiApp& app, const ui::Target& target)
	{
		app.ui().move(std::nullopt, target);
		return pointer(app);
	}
}

TEST_CASE("splitters show the OS's double arrow in the direction they move, also while a drag leaves them", "[ui]")
{
	test::UiApp app({1000, 700});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "left", true);
	app.appUi().docking().setVisible("project", "lower", true);
	app.shell().step(std::chrono::milliseconds(0));

	// Left-right between the zones of a row and beside the track list, up-down above the lower zone.
	CHECK(pointerOver(app, middle(app, "splitter[for=left]")) == "ew-resize");
	CHECK(pointerOver(app, middle(app, "splitter[for=trackList]")) == "ew-resize");
	CHECK(pointerOver(app, middle(app, "splitter[for=lower]")) == "ns-resize");
	CHECK(pointerOver(app, point(5, 5)).empty());

	// The left zone stops at its minimum of 120 dp, so the mouse leaves the splitter over the zone; the pointer stays
	// the splitter's until the button goes up.
	const ui::Target left = middle(app, "splitter[for=left]");
	const ui::Point from = left.point.value_or(ui::Point{});
	app.ui().press(std::nullopt, left, ui::MouseButton::Left);
	app.ui().move(std::nullopt, point(from.x - 100, from.y));
	app.ui().move(std::nullopt, point(40, from.y));
	CHECK(pointer(app) == "ew-resize");
	app.ui().release(std::nullopt, point(40, from.y), ui::MouseButton::Left);
	CHECK(pointerOver(app, point(41, from.y)) != "ew-resize");
}

// A drag moves the locator range in the ruler's upper half, a drag of a handle its locator (reference manual
// pp. 314-315); a press in the lower half locates (#1857).
TEST_CASE("the ruler's locator range shows the hand, and its handles the left-right double arrow", "[ui]")
{
	test::UiApp app({1000, 700});
	app.setDpRatio(1.0F);
	ui::EventDisplay& display = app.appUi().showProject();
	display.zoomTo(0.0, 8.0);
	app.call("transport.set", {{"left", 96000}, {"right", 288000}}); // from 2 to 6 seconds
	const auto range = [&app] { return app.ui().dom(std::nullopt, ".locator-range.shown", 0).at("elements"); };
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = range();
			return found.size() == 1 && found[0].at("box").at("width").get<double>() * display.view().scale > 3.9;
		}));
	const ui::Target middleOfRange = middle(app, ".locator-range");
	CHECK(pointerOver(app, middleOfRange) == "pointer");
	CHECK(pointerOver(app, middle(app, ".locator-handle.left-locator")) == "ew-resize");
	CHECK(pointerOver(app, middle(app, ".locator-handle.right-locator")) == "ew-resize");
	const ui::Point inside = middleOfRange.point.value_or(ui::Point{});
	CHECK(pointerOver(app, point(inside.x, inside.y + 12)).empty()); // the ruler's lower half
}

TEST_CASE("the MIDI inserts' divider and the edit history's separator show the up-down double arrow", "[ui]")
{
	test::UiApp app({1200, 900});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.appUi().docking().open("inspector");
	app.appUi().trackList()->select({app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>()});
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json found =
				app.ui().dom(std::nullopt, ".inspector [section=modifiers] .section-header", 0).at("elements");
			return found.size() == 1 && found[0].at("visible").get<bool>();
		}));
	// The sections above the MIDI inserts closed, so that their divider is in view.
	for (const char* section : {"basics", "routing", "modifiers"})
		app.ui().click(std::nullopt, at(".inspector [section=" + std::string(section) + "] .section-header"),
			ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil(
		[&app] { return !app.ui().dom(std::nullopt, ".inspector .midi-divider[gap=0]", 0).at("elements").empty(); }));
	CHECK(pointerOver(app, middle(app, ".inspector .midi-divider[gap=0]")) == "ns-resize");

	app.keys().run("window.history", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(
		[&app] { return app.ui().dom(std::nullopt, "#history .history-separator", 0).at("elements").size() == 1; }));
	CHECK(pointerOver(app, middle(app, "#history .history-separator")) == "ns-resize");
	CHECK(pointerOver(app, point(5, 5)).empty());
}

TEST_CASE("text fields show the text I-beam", "[ui]")
{
	test::UiApp app({1024, 500});
	app.appUi().showProject();
	app.keys().run("tempo.insertAtCursor", Json::object(), app.main(), nullptr);
	REQUIRE(
		app.waitUntil([&app] { return !app.ui().dom(std::nullopt, "#insert-tempo-value", 0).at("elements").empty(); }));
	CHECK(pointerOver(app, at("#insert-tempo-value")) == "text");
	CHECK(pointerOver(app, at("#insert-tempo-ok")).empty());
}

// A drag on these does what the element plainly is for, so they keep the OS's arrow (docs/features/pointers.md).
TEST_CASE("dialog title bars, dock tabs and value widgets keep the OS's arrow", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "lower", true);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(pointerOver(app, at("tab[panel=mixer]")).empty());

	app.keys().run("tempo.insertAtCursor", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app]
		{ return !app.ui().dom(std::nullopt, "#insert-tempo-dialog .dialog-titlebar", 0).at("elements").empty(); }));
	CHECK(pointerOver(app, at("#insert-tempo-dialog .dialog-titlebar")).empty());
}

TEST_CASE("the time warp tool shows a clock with arrows over the event lanes", "[ui]")
{
	test::UiApp app({800, 300});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.call("track.add", {{"type", "midi"}});
	app.shell().step(std::chrono::milliseconds(0));
	const ui::Target lanes = middle(app, "event-lanes.events");
	app.keys().run("tool.timeWarp", Json::object(), app.main(), nullptr);
	CHECK(pointerOver(app, lanes) == "tool-timewarp");
}

TEST_CASE("the key editor's tools show their pointers over the note display, the trim tool a knife", "[ui]")
{
	test::UiApp app({1200, 800});
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	const Json part =
		app.call("midiPart.add", {{"track", track.at("id")}, {"position", 0}, {"length", 4 * time::g_ticksPerQuarter}})
			.at("part");
	app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part.at("id")})}});
	REQUIRE(app.waitUntil([&app] { return app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId window = app.appUi().editorWindowId();
	REQUIRE(app.waitUntil([&] { return app.ui().dom(window, ".editor-part", 0).at("elements").size() == 1; }));
	const auto over = [&app, window](const std::string& tool)
	{
		if (!tool.empty())
			app.ui().click(window, at(".key-tool[key-tool=" + tool + "]"), ui::MouseButton::Left, 1, {});
		app.ui().move(window, at(".key-editor-grid"));
		return pointer(app);
	};
	CHECK(over("").empty()); // the object selection tool
	CHECK(over("draw") == "tool-draw");
	CHECK(over("line") == "tool-line");
	CHECK(over("erase") == "tool-erase");
	CHECK(over("trim") == "tool-split");
	CHECK(over("split") == "tool-split");
	CHECK(over("glue") == "tool-glue");
	CHECK(over("mute") == "tool-mute");
	CHECK(over("objectSelection").empty());
}

TEST_CASE("a note's ends in the key editor show the resize pointer, unless Shift or Ctrl adds the note instead", "[ui]")
{
	test::UiApp app({1200, 800});
	app.setDpRatio(1.0F);
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	const Json part =
		app.call("midiPart.add", {{"track", track.at("id")}, {"position", 0}, {"length", 4 * time::g_ticksPerQuarter}})
			.at("part");
	app.call("note.add",
		{{"part", part.at("id")},
			{"notes", {{{"position", 0}, {"length", 2 * time::g_ticksPerQuarter}, {"pitch", 60}, {"velocity", 0.5}}}}});
	app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part.at("id")})}});
	REQUIRE(app.waitUntil([&app] { return app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId window = app.appUi().editorWindowId();
	REQUIRE(app.waitUntil([&] { return app.ui().dom(window, ".key-note", 0).at("elements").size() == 1; }));
	REQUIRE(app.waitUntil([&app] { return app.appUi().editorWindow()->keyEditor()->scrollToPitch(60); }));
	app.shell().step(std::chrono::milliseconds(0));
	const Json box = app.ui().dom(window, ".key-note", 0).at("elements").at(0).at("box");
	const int x = box.at("x").get<int>();
	const int y = box.at("y").get<int>() + (box.at("height").get<int>() / 2);
	const int width = box.at("width").get<int>();
	const auto over = [&app, window](int at, int height, const std::vector<std::string>& modifiers = {})
	{
		app.ui().move(window, point(at, height), modifiers);
		return pointer(app);
	};
	// Within 6 dp of an end a press resizes the note (pp. 1213-1214), elsewhere it moves it.
	CHECK(over(x + 2, y) == "resize");
	CHECK(over(x + width - 2, y) == "resize");
	CHECK(over(x + (width / 2), y).empty());
	// The modifiers held while the mouse moves count.
	CHECK(over(x + width - 2, y, {"shift"}).empty());
	CHECK(over(x + width - 3, y, {"ctrl"}).empty());
	CHECK(over(x + width - 2, y) == "resize");
	// And those going down and up while the mouse rests (#1857), also before the key event's modifiers say so.
	Rml::Context& context = app.shell().find(window)->context();
	context.ProcessKeyDown(Rml::Input::KI_LSHIFT, Rml::Input::KM_SHIFT);
	CHECK(pointer(app).empty());
	context.ProcessKeyUp(Rml::Input::KI_LSHIFT, 0);
	CHECK(pointer(app) == "resize");
	context.ProcessKeyDown(Rml::Input::KI_LCONTROL, 0);
	CHECK(pointer(app).empty());
	context.ProcessKeyUp(Rml::Input::KI_LCONTROL, Rml::Input::KM_CTRL);
	CHECK(pointer(app) == "resize");
	// The draw tool draws there.
	app.ui().click(window, at(".key-tool[key-tool=draw]"), ui::MouseButton::Left, 1, {});
	CHECK(over(x + width - 2, y) == "tool-draw");
}

TEST_CASE("a mixer channel's name, which a drag moves, shows the pointing hand, its fader the arrow", "[ui]")
{
	test::UiApp app({1200, 800});
	const Json added = app.call("track.add", {{"type", "audio"}});
	const std::string name = ".mixer-channel[channel=" + std::to_string(added.at("channel").at("id").get<uint64_t>()) +
		"] .mixer-channel-name";
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.appUi().mixer(1) != nullptr; }));
	const ui::WindowId mixer = app.appUi().mixerWindow(1);
	REQUIRE(app.waitUntil([&] { return app.ui().dom(mixer, name, 0).at("elements").size() == 1; }));
	app.ui().move(mixer, at(name));
	CHECK(pointer(app) == "pointer"); // p. 496
	// The fader, a value widget, keeps the OS's arrow (docs/features/pointers.md).
	const std::string fader = ".mixer-channel[channel=" + std::to_string(added.at("channel").at("id").get<uint64_t>()) +
		"] .mixer-fader fader";
	REQUIRE(app.ui().dom(mixer, fader, 0).at("elements").size() == 1);
	app.ui().move(mixer, at(fader));
	CHECK(pointer(app).empty());
}

TEST_CASE("the controller lanes show the tools' pointers in the drum and the in-place editors too", "[ui]")
{
	// tests/controllerlanes_ui_tests.cpp checks each tool on the key editor's lanes; the style sheets choose by the
	// tool of the .key-editor around them, which the drum and the in-place editors are as well.
	test::UiApp app({1200, 800});
	app.setDpRatio(1.0F);
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const Json part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * time::g_ticksPerQuarter}})
			.at("part");
	const Json lanes = {{{"type", "velocity"}}, {{"type", "controller"}, {"number", 1}}};
	SECTION("the drum editor, whose draw tool is the drumstick in the note display")
	{
		app.call("track.set", {{"track", track}, {"drumMap", app.call("project.get").at("drumMaps").at(0).at("id")}});
		app.call("editor.open", {{"editor", "window"}, {"parts", Json::array({part.at("id")})}});
		REQUIRE(app.waitUntil([&app] { return app.appUi().editorWindow() != nullptr; }));
		const ui::WindowId window = app.appUi().editorWindowId();
		app.call("editor.set", {{"editor", "window"}, {"lanes", lanes}});
		const std::string area = ".drum-editor .controller-lane[lane-kind=controller] .controller-lane-area";
		REQUIRE(app.waitUntil([&] { return app.ui().dom(window, area, 0).at("elements").size() == 1; }));
		app.ui().click(window, at(".key-tool[key-tool=draw]"), ui::MouseButton::Left, 1, {});
		app.ui().move(window, at(area));
		CHECK(pointer(app) == "tool-draw");
		app.ui().click(window, at(".key-tool[key-tool=line]"), ui::MouseButton::Left, 1, {});
		app.ui().move(window, at(area));
		CHECK(pointer(app) == "tool-line");
	}
	SECTION("the in-place editor")
	{
		app.appUi().showProject();
		app.appUi().trackList()->select({track});
		app.call("editor.inPlace", {{"tracks", {track}}, {"open", true}});
		app.call("editor.set", {{"editor", "inPlace:" + std::to_string(track)}, {"lanes", lanes}});
		const std::string editor = ".in-place-editor[track=\"" + std::to_string(track) + "\"]";
		const std::string area = editor + " .controller-lane[lane-kind=controller] .controller-lane-area";
		REQUIRE(app.waitUntil([&] { return app.ui().dom(std::nullopt, area, 0).at("elements").size() == 1; }));
		// The toolbar shows with the triangle in the track's row (reference manual p. 1259).
		app.ui().click(std::nullopt,
			at(".track-list listitem[value=\"" + std::to_string(track) + "\"] .in-place-toolbar-toggle"),
			ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		app.ui().click(std::nullopt, at(editor + " .key-tool[key-tool=draw]"), ui::MouseButton::Left, 1, {});
		app.ui().move(std::nullopt, at(area));
		CHECK(pointer(app) == "tool-draw");
		app.ui().click(std::nullopt, at(editor + " .key-tool[key-tool=erase]"), ui::MouseButton::Left, 1, {});
		app.ui().move(std::nullopt, at(area));
		CHECK(pointer(app).empty()); // no controller event there to erase
	}
}

TEST_CASE("the project window's tool pointer doesn't show through the in-place editor", "[ui]")
{
	// The in-place editor sits in the event lanes; where its own tool sets no pointer, the OS's arrow shows, not the
	// project window's draw tool (#2171).
	test::UiApp app({1200, 800});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * time::g_ticksPerQuarter}});
	app.shell().step(std::chrono::milliseconds(0));
	app.keys().run("tool.draw", Json::object(), app.main(), nullptr);
	REQUIRE(pointerOver(app, middle(app, "event-lanes.events")) == "tool-draw"); // over the project window's lanes
	app.appUi().trackList()->select({track});
	app.call("editor.inPlace", {{"tracks", {track}}, {"open", true}});
	app.call("editor.set",
		{{"editor", "inPlace:" + std::to_string(track)}, {"lanes", {{{"type", "controller"}, {"number", 1}}}}});
	const std::string editor = ".in-place-editor[track=\"" + std::to_string(track) + "\"]";
	const std::string grid = editor + " .key-editor-grid";
	const std::string area = editor + " .controller-lane[lane-kind=controller] .controller-lane-area";
	REQUIRE(app.waitUntil([&] { return app.ui().dom(std::nullopt, area, 0).at("elements").size() == 1; }));
	app.ui().click(std::nullopt,
		at(".track-list listitem[value=\"" + std::to_string(track) + "\"] .in-place-toolbar-toggle"),
		ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	// Where the note display shows the grid: in a window smaller than asked for, such as CI's, the display is shorter
	// than the grid's 128 pitch rows.
	const std::string body = editor + " .key-editor-body";
	CHECK(pointerOver(app, middleShown(app, grid, body)).empty()); // the in-place object selection tool
	CHECK(pointerOver(app, at(area)).empty());
	app.ui().click(std::nullopt, at(editor + " .key-tool[key-tool=erase]"), ui::MouseButton::Left, 1, {});
	CHECK(pointerOver(app, at(area)).empty()); // no controller event there to erase
	CHECK(pointerOver(app, middleShown(app, grid, body)) == "tool-erase");
}

// While a dock tab or a setup pane's section button is dragged, the not-allowed pointer shows where a drop does
// nothing: anywhere but over another tab of its own tab group or another section button of its own pane (#1857). It
// goes when the button goes up.
TEST_CASE("a dragged dock tab or setup section shows the not-allowed pointer where it can't be dropped", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.75F); // the transport bar's Click section fits
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "left", true);
	app.appUi().docking().setVisible("project", "lower", true);
	app.appUi().docking().setVisible("project", "transportBar", true);
	app.shell().step(std::chrono::milliseconds(0));
	const auto tabs = [&app]
	{
		std::vector<std::string> names;
		const Json found = app.ui().dom(std::nullopt, "#lower-zone tab", 0).at("elements");
		for (const Json& tab : found)
			names.push_back(tab.at("attributes").at("panel").get<std::string>());
		return names;
	};
	const std::vector<std::string> before = tabs();

	const ui::Target mixer = middle(app, "tab[panel=mixer]");
	const ui::Point from = mixer.point.value_or(ui::Point{});
	app.ui().press(std::nullopt, mixer, ui::MouseButton::Left);
	CHECK(pointerOver(app, point(from.x + 4, from.y)) == "not-allowed"); // over itself, where it stays
	CHECK(pointerOver(app, middle(app, "tab[panel=pool]")).empty());
	CHECK(pointerOver(app, middle(app, "#lower-zone")) == "not-allowed");
	CHECK(pointerOver(app, middle(app, "tab[panel=inspector]")) == "not-allowed"); // another tab group's
	CHECK(pointerOver(app, middle(app, "tab[panel=editor]")).empty());
	app.ui().move(std::nullopt, middle(app, "#lower-zone"));
	app.ui().release(std::nullopt, middle(app, "#lower-zone"), ui::MouseButton::Left);
	CHECK(tabs() == before);
	CHECK(pointerOver(app, middle(app, "tab[panel=mixer]")).empty());

	app.ui().click(std::nullopt, at("#transport-bar [section=click]"), ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json found = app.ui().dom(std::nullopt, "#transport-setup", 0).at("elements");
			return found.size() == 1 && found[0].at("visible").get<bool>();
		}));
	app.ui().press(std::nullopt, middle(app, "#transport-setup [setup-section=locators]"), ui::MouseButton::Left);
	CHECK(pointerOver(app, middle(app, "#transport-setup [setup-section=punchPoints]")).empty());
	CHECK(pointerOver(app, middle(app, "#transport-setup [setup-all=transport]")) == "not-allowed");
	CHECK(pointerOver(app, middle(app, "#transport-setup [setup-section=locators]")) == "not-allowed"); // itself
	app.ui().release(std::nullopt, middle(app, "#transport-setup [setup-section=locators]"), ui::MouseButton::Left);
	CHECK(pointerOver(app, middle(app, "#transport-setup [setup-section=locators]")).empty());
}

// A chord pad dragged onto another one swaps their chords, with Alt copies its chord there (reference manual
// pp. 1361-1362), under the copy pointer; a locked pad takes neither, and shows the not-allowed pointer, as does a
// locked pad dragged without Alt, which can't be swapped away but can be copied from (#1857).
TEST_CASE("a chord pad dragged with Alt shows the copy pointer, onto a locked pad the not-allowed one", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	app.keys().run("window.chordPads", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.ui().dom(std::nullopt, ".chord-pad", 0).at("elements").size() == 12; }));
	app.call("chordPads.setPad", {{"pad", 2}, {"locked", true}});
	app.shell().step(std::chrono::milliseconds(0));
	// The middle of a pad, or a few pixels right of it: the modifiers count from mouse moves.
	const auto pad = [&app](int index, int right = 0)
	{
		const ui::Target found = middle(app, ".chord-pad[pad=\"" + std::to_string(index) + "\"]");
		const ui::Point at = found.point.value_or(ui::Point{});
		return point(at.x + right, at.y);
	};
	const Json chord = app.call("chordPads.get").at("pads").at(0).at("chord");

	app.ui().press(std::nullopt, pad(0), ui::MouseButton::Left);
	CHECK(pointerOver(app, pad(1)).empty()); // a swap
	app.ui().move(std::nullopt, pad(1, 4), {"alt"});
	CHECK(pointer(app) == "copy");
	app.ui().move(std::nullopt, pad(0), {"alt"});
	CHECK(pointer(app).empty()); // over itself
	app.ui().move(std::nullopt, pad(2), {"alt"});
	CHECK(pointer(app) == "not-allowed");
	app.ui().move(std::nullopt, pad(2, 4));
	CHECK(pointer(app) == "not-allowed");
	app.ui().move(std::nullopt, pad(1), {"alt"});
	CHECK(pointer(app) == "copy");
	app.ui().release(std::nullopt, pad(1), ui::MouseButton::Left, {"alt"});
	REQUIRE(app.waitUntil([&app, &chord] { return app.call("chordPads.get").at("pads").at(1).at("chord") == chord; }));
	CHECK(pointerOver(app, pad(1)).empty());
	CHECK(pointerOver(app, pad(2)).empty());

	app.ui().press(std::nullopt, pad(2), ui::MouseButton::Left);
	CHECK(pointerOver(app, pad(1)) == "not-allowed"); // a swap, which a locked pad refuses
	app.ui().move(std::nullopt, pad(1, 4), {"alt"});
	CHECK(pointer(app) == "copy");
	app.ui().move(std::nullopt, pad(2));
	app.ui().release(std::nullopt, pad(2), ui::MouseButton::Left);
	CHECK(pointerOver(app, pad(1)).empty());
}

// Text that runs something when clicked, as a link does, shows the pointing hand (#1857).
TEST_CASE("the status line's record format, which opens Project Setup, shows the pointing hand", "[ui]")
{
	test::UiApp app({1024, 700});
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "statusLine", true);
	// The field is empty, and has no width to point at, until the engine has answered with the format.
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json format = app.ui().dom(std::nullopt, "#record-format", 0).at("elements");
			return format.size() == 1 && !format[0].value("text", std::string()).empty();
		}));
	CHECK(pointerOver(app, middle(app, "#record-format")) == "pointer");
}

// A drag of an event with the copy tool modifier (Alt) copies it (reference manual p. 270), under the copy pointer;
// where Alt is also Split Event's, the copy pointer wins over the split one, as a press drags. A drag of a selection
// range's contents on one of its tracks with Alt copies them (p. 291), also under the copy pointer (#1857).
TEST_CASE("the event display shows the copy pointer over an event and a range's contents with Alt", "[ui]")
{
	test::UiApp app({1000, 700});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	app.call("midiPart.add", {{"track", track.at("id")}, {"position", 0}, {"length", 64 * time::g_ticksPerQuarter}});
	REQUIRE(app.waitUntil(
		[&app]
		{
			auto* lanes =
				dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
			return lanes != nullptr && !lanes->lanes().empty() && !lanes->lanes()[0].events.empty();
		}));
	app.shell().step(std::chrono::milliseconds(0));
	const Json lanes = app.ui().dom(std::nullopt, "event-lanes.events", 0).at("elements").at(0).at("box");
	const auto over = [&app, &lanes](int x, int y, const std::vector<std::string>& modifiers = {})
	{
		app.ui().move(std::nullopt, point(lanes.at("x").get<int>() + x, lanes.at("y").get<int>() + y), modifiers);
		return pointer(app);
	};

	// The object selection tool: a press on the part drags it, and with Alt the drag copies it, under the copy pointer,
	// not the split one, which the same Alt also is by default. (A move only counts where it goes, so each modifier
	// move goes a pixel on.)
	CHECK(over(400, 10).empty());
	CHECK(over(401, 10, {"alt"}) == "copy");
	// Alt going down and up while the mouse rests over the event changes the pointer too.
	Rml::Context& context = app.main().context();
	context.ProcessKeyDown(Rml::Input::KI_LMENU, Rml::Input::KM_ALT);
	CHECK(pointer(app) == "copy");
	context.ProcessKeyUp(Rml::Input::KI_LMENU, 0);
	CHECK(pointer(app).empty());

	// The range selection tool: a press inside the range on one of its tracks drags its contents, with Alt a copy of
	// them, under the copy pointer.
	app.keys().run("tool.rangeSelection", Json::object(), app.main(), nullptr);
	const ui::Target from = point(lanes.at("x").get<int>() + 100, lanes.at("y").get<int>() + 10);
	const ui::Target to = point(lanes.at("x").get<int>() + 400, lanes.at("y").get<int>() + 10);
	app.ui().press(std::nullopt, from, ui::MouseButton::Left);
	app.ui().move(std::nullopt, to);
	app.ui().release(std::nullopt, to, ui::MouseButton::Left);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(over(250, 10) == "tool-range");
	CHECK(over(251, 10, {"alt"}) == "copy");
	context.ProcessKeyDown(Rml::Input::KI_LMENU, Rml::Input::KM_ALT);
	CHECK(pointer(app) == "copy");
	context.ProcessKeyUp(Rml::Input::KI_LMENU, 0);
	CHECK(pointer(app) == "tool-range");
}

// An event in the list editor's event display, which a drag with Alt (Opt) copies (reference manual p. 1255), shows the
// copy pointer; not at a note's end, where a drag resizes it (#1857).
TEST_CASE("the list editor's events show the copy pointer with Alt, not at a note's end", "[ui]")
{
	test::UiApp app({1200, 800});
	app.setDpRatio(1.0F);
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
	const uint64_t part =
		app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * time::g_ticksPerQuarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	const uint64_t note = app.call("note.add",
								 {{"part", part},
									 {"notes",
										 Json::array({{{"position", 0}, {"length", 2 * time::g_ticksPerQuarter},
											 {"pitch", 60}, {"velocity", 0.5}}})}})
							  .at("notes")
							  .at(0)
							  .at("id")
							  .get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return display.project().at("midiParts").size() == 1; }));
	display.select({part});
	app.shell().step(std::chrono::milliseconds(0));
	app.keys().run("editor.openList", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.appUi().editorWindow() != nullptr; }));
	const ui::WindowId window = app.appUi().editorWindowId();
	const std::string shown = ".list-editor-rows .list-row[note=\"" + std::to_string(note) + "\"] .list-event";
	REQUIRE(app.waitUntil([&] { return app.ui().dom(window, shown, 0).at("elements").size() == 1; }));
	app.shell().step(std::chrono::milliseconds(0));
	const Json box = app.ui().dom(window, shown, 0).at("elements").at(0).at("box");
	const int y = box.at("y").get<int>() + (box.at("height").get<int>() / 2);
	const int middle = box.at("x").get<int>() + (box.at("width").get<int>() / 2);
	const int end = box.at("x").get<int>() + box.at("width").get<int>() - 3;
	const auto over = [&app, window, y](int x, const std::vector<std::string>& modifiers = {})
	{
		app.ui().move(window, point(x, y), modifiers);
		return pointer(app);
	};
	CHECK(over(middle).empty());
	CHECK(over(middle + 1, {"alt"}) == "copy"); // a move only counts where it goes, so a pixel on
	// At the note's end a drag resizes it, not copies: no copy pointer there.
	CHECK(over(end, {"alt"}).empty());
	// Alt going down and up while the mouse rests over the event changes the pointer too.
	app.ui().move(window, point(middle, y));
	Rml::Context& context = app.shell().find(window)->context();
	context.ProcessKeyDown(Rml::Input::KI_LMENU, Rml::Input::KM_ALT);
	CHECK(pointer(app) == "copy");
	context.ProcessKeyUp(Rml::Input::KI_LMENU, 0);
	CHECK(pointer(app).empty());
}

// A step of the inspector's Current Arranger Chain list, which a drag with Alt (Opt) copies (reference manual p. 410),
// shows the copy pointer; not on the step's buttons, where a press runs a command (#1857).
TEST_CASE("the arranger chain's steps show the copy pointer with Alt, not on their buttons", "[ui]")
{
	test::UiApp app({1200, 900});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const Json a =
		app.call("arranger.add", {{"position", 0}, {"end", 8 * time::g_ticksPerQuarter}}).at("event").at("id");
	const Json b =
		app.call("arranger.add", {{"position", 8 * time::g_ticksPerQuarter}, {"end", 16 * time::g_ticksPerQuarter}})
			.at("event")
			.at("id");
	app.call("arranger.setChain", {{"steps", Json::array({{{"event", a}}, {{"event", b}}})}});
	app.call("arranger.setMode", {{"mode", true}}); // the step arrows work, so a press on one runs a command
	REQUIRE(app.waitUntil([&app]
		{ return app.ui().dom(std::nullopt, "listitem[type=arranger] .track-name", 0).at("elements").size() == 1; }));
	app.ui().click(std::nullopt, at("listitem[type=arranger] .track-name"), ui::MouseButton::Left, 1, {});
	app.appUi().docking().open("inspector");
	const std::string steps = ".inspector .inspector-arranger-steps ";
	const std::string row = steps + ".arranger-row[step=\"0\"]";
	REQUIRE(app.waitUntil(
		[&] { return app.ui().dom(std::nullopt, steps + ".arranger-row", 0).at("elements").size() == 2; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = app.ui().dom(std::nullopt, row + " button.arranger-locate", 0).at("elements");
			return !found.empty() && !found.at(0).at("attributes").contains("disabled");
		}));
	app.shell().step(std::chrono::milliseconds(0));
	const Json name = app.ui().dom(std::nullopt, row + " .name", 0).at("elements").at(0).at("box");
	const Json arrow = app.ui().dom(std::nullopt, row + " button.arranger-locate", 0).at("elements").at(0).at("box");
	const auto over = [&app](const Json& box, const std::vector<std::string>& modifiers = {})
	{
		app.ui().move(std::nullopt,
			point(box.at("x").get<int>() + (box.at("width").get<int>() / 2) + (modifiers.empty() ? 0 : 1),
				box.at("y").get<int>() + (box.at("height").get<int>() / 2)),
			modifiers);
		return pointer(app);
	};
	CHECK(over(name).empty());
	CHECK(over(name, {"alt"}) == "copy"); // a move only counts where it goes, so a pixel on
	// On the step's arrow, a press runs a command, not a drag: no copy pointer there.
	CHECK(over(arrow, {"alt"}).empty());
	// Alt going down and up while the mouse rests over the step changes the pointer too.
	app.ui().move(std::nullopt,
		point(name.at("x").get<int>() + (name.at("width").get<int>() / 2),
			name.at("y").get<int>() + (name.at("height").get<int>() / 2)));
	Rml::Context& context = app.main().context();
	context.ProcessKeyDown(Rml::Input::KI_LMENU, Rml::Input::KM_ALT);
	CHECK(pointer(app) == "copy");
	context.ProcessKeyUp(Rml::Input::KI_LMENU, 0);
	CHECK(pointer(app).empty());
}

// Alt going down or up while the mouse rests during a chord pad's drag changes the pointer too: the copy pointer while
// it is held over another pad, which the drag then copies its chord onto (#1857).
TEST_CASE("a chord pad's drag pointer follows Alt going down and up while the mouse rests", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	app.keys().run("window.chordPads", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.ui().dom(std::nullopt, ".chord-pad", 0).at("elements").size() == 12; }));
	const auto pad = [&app](int index) { return middle(app, ".chord-pad[pad=\"" + std::to_string(index) + "\"]"); };
	app.ui().press(std::nullopt, pad(0), ui::MouseButton::Left);
	app.ui().move(std::nullopt, pad(1));
	CHECK(pointer(app).empty()); // a swap
	Rml::Context& context = app.main().context();
	context.ProcessKeyDown(Rml::Input::KI_LMENU, Rml::Input::KM_ALT);
	CHECK(pointer(app) == "copy");
	context.ProcessKeyUp(Rml::Input::KI_LMENU, 0);
	CHECK(pointer(app).empty());
	app.ui().release(std::nullopt, pad(1), ui::MouseButton::Left);
	CHECK(pointerOver(app, pad(1)).empty());
}
