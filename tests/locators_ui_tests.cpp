// SPDX-License-Identifier: GPL-3.0-or-later
// UI tests of the locators in the project window's ruler (#2879, #2902, reference manual pp. 313-315), and of the
// commands that locate, set the locators and zoom by the selection (#2886, #2903, #2907, pp. 102-104, 301-303, 1571).
#include "uiapp.h"

#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/eventdisplay.h"
#include "ui/tracklist.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using engine::Json;

namespace
{
	constexpr int64_t g_bar = 96000; // samples, at 120 BPM and 48 kHz
	constexpr int g_upper = 6;       // dp from the ruler's top, in its upper half
	constexpr int g_lower = 18;      // and in its lower half

	// The project window at a dp ratio of 1, showing the first eight seconds: four bars.
	struct Window
	{
		test::UiApp app{ui::Size{1024, 700}};
		ui::EventDisplay& display = app.appUi().showProject();

		explicit Window(bool snap)
		{
			app.setDpRatio(1.0F);
			app.call("snap.set", {{"on", snap}});
			app.shell().step(std::chrono::milliseconds(0));
			display.zoomTo(0.0, 8.0);
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json element(const std::string& selector)
		{
			const Json found = app.ui().dom(std::nullopt, selector, 0).at("elements");
			REQUIRE(found.size() == 1);
			return found[0];
		}

		bool visible(const std::string& selector) { return element(selector).at("visible").get<bool>(); }

		bool hasClass(const std::string& selector, const std::string& name)
		{
			const Json classes = element(selector).value("classes", Json::array());
			return std::find(classes.begin(), classes.end(), name) != classes.end();
		}

		bool has(const std::string& selector, const char* attribute)
		{
			return element(selector).value("attributes", Json::object()).contains(attribute);
		}

		double samplesPerPixel() const { return display.view().scale * 48000.0; }

		// Where a project position is in the ruler, in the window's pixels.
		ui::Point at(int64_t sample, int down = g_upper)
		{
			const Json box = element("ruler.timeline-ruler").at("box");
			const double x = ((static_cast<double>(sample) / 48000.0) - display.view().start) / display.view().scale;
			return {box.at("x").get<int>() + static_cast<int>(std::lround(x)), box.at("y").get<int>() + down};
		}

		void click(ui::Point point, const std::vector<std::string>& modifiers = {})
		{
			app.ui().click(std::nullopt, {"", 0, point}, ui::MouseButton::Left, 1, modifiers);
		}

		void drag(ui::Point from, ui::Point to) { app.ui().drag(std::nullopt, {"", 0, from}, {"", 0, to}); }

		int64_t transport(const char* key) { return app.call("transport.get").at(key).get<int64_t>(); }

		// Waits until the locators are there, within two pixels unless exact.
		bool locators(int64_t left, int64_t right, bool exact = false)
		{
			const double margin = exact ? 0.0 : 2.0 * samplesPerPixel();
			return app.waitUntil(
				[&]
				{
					return std::abs(static_cast<double>(transport("left") - left)) <= margin &&
						std::abs(static_cast<double>(transport("right") - right)) <= margin;
				});
		}

		// Sets the locators as another client does, and waits until the ruler shows them.
		void setLocators(int64_t left, int64_t right)
		{
			app.call("transport.set", {{"left", left}, {"right", right}});
			REQUIRE(showsAt(".locator-handle.left-locator", left));
			REQUIRE(showsAt(".locator-handle.right-locator", right, 8));
		}

		// Waits until the element's left edge, or before pixels right of it, is at the position.
		bool showsAt(const std::string& selector, int64_t sample, int before = 0)
		{
			return app.waitUntil(
				[&] { return std::abs(element(selector).at("box").at("x").get<int>() + before - at(sample).x) <= 1; });
		}

		uint64_t addTrack()
		{
			const Json track = app.call("track.add", {{"type", "midi"}, {"timeBase", "linear"}}).at("track");
			return track.at("id").get<uint64_t>();
		}

		uint64_t addPart(uint64_t track, int64_t position, int64_t length)
		{
			const Json part =
				app.call("midiPart.add", {{"track", track}, {"position", position}, {"length", length}}).at("part");
			const uint64_t id = part.at("id").get<uint64_t>();
			REQUIRE(app.waitUntil(
				[&]
				{
					display.select({id});
					return display.selectionBounds().has_value(); // once the display shows it
				}));
			display.select({});
			return id;
		}

		// Shows a submenu of a menu bar's menu.
		void openSubmenu(const std::string& menu, const std::string& submenu, const std::string& item)
		{
			app.ui().click(
				std::nullopt, {"#menu-bar button[menu=" + menu + "]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.ui().move(std::nullopt, {"#" + submenu, 0, std::nullopt});
			REQUIRE(app.waitUntil([&] { return visible(item); }));
		}

		void clickItem(const std::string& menu, const std::string& submenu, const std::string& item)
		{
			openSubmenu(menu, submenu, item);
			app.ui().click(std::nullopt, {item, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		}

		bool cursorAt(int64_t position)
		{
			return app.waitUntil([&] { return transport("position") == position; });
		}
	};
}

TEST_CASE("the ruler's upper half sets the locators with the mouse, without snap", "[ui]")
{
	Window window(false);

	// A drag defines the range, in either direction; a click outside it changes nothing.
	window.drag(window.at(g_bar), window.at(2 * g_bar));
	CHECK(window.locators(g_bar, 2 * g_bar));
	window.drag(window.at(3 * g_bar), window.at((2 * g_bar) + 24000));
	CHECK(window.locators((2 * g_bar) + 24000, 3 * g_bar));
	const Json before = window.app.call("transport.get");
	window.click(window.at(24000));
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.app.call("transport.get") == before);

	// The handles move one locator each, also past the other one.
	window.setLocators(g_bar, 2 * g_bar);
	window.drag({window.at(g_bar).x + 2, window.at(g_bar).y}, {window.at(g_bar + 24000).x + 2, window.at(g_bar).y});
	CHECK(window.locators(g_bar + 24000, 2 * g_bar));
	CHECK(window.transport("right") == 2 * g_bar);
	const int64_t left = window.transport("left");
	REQUIRE(window.showsAt(".locator-handle.left-locator", left));
	window.drag({window.at(2 * g_bar).x - 3, window.at(0).y}, {window.at(24000).x - 3, window.at(0).y});
	CHECK(window.locators(left, 24000));
	CHECK(window.transport("left") == left);

	// A drag inside the range moves it, with its length, and not before the project start.
	window.setLocators(g_bar, 2 * g_bar);
	window.drag(window.at(g_bar + 48000), window.at(g_bar + 48000 + 36000));
	CHECK(window.locators(g_bar + 36000, (2 * g_bar) + 36000));
	CHECK(window.transport("right") - window.transport("left") == g_bar);
	window.setLocators(24000, 24000 + g_bar);
	window.drag(window.at(g_bar), window.at(0));
	CHECK(window.locators(0, g_bar, true));

	// A click with Ctrl (Cmd) sets the left locator, with Alt the right one, with both both.
	window.click(window.at(3 * g_bar), {"Mod"});
	CHECK(window.locators(3 * g_bar, g_bar));
	CHECK(window.transport("right") == g_bar);
	window.click(window.at((3 * g_bar) + 48000), {"Alt"});
	CHECK(window.locators(3 * g_bar, (3 * g_bar) + 48000));
	window.click(window.at(24000), {"Mod", "Alt"});
	CHECK(window.locators(24000, 24000));
	CHECK(window.transport("left") == window.transport("right"));

	// None of it switched cycle mode or moved the cursor.
	CHECK(window.app.call("transport.get").at("cycle") == false);
	CHECK(window.transport("position") == 0);
}

TEST_CASE("the locators snap to the grid in the ruler while snap is on", "[ui]")
{
	Window window(true);
	const int off = 12000; // less than half a bar beside the grid lines
	window.drag(window.at(g_bar + off), window.at((2 * g_bar) - off));
	CHECK(window.locators(g_bar, 2 * g_bar, true));

	// The handles, held a few pixels inside the range.
	REQUIRE(window.showsAt(".locator-handle.right-locator", 2 * g_bar, 8));
	window.drag({window.at(2 * g_bar).x - 3, window.at(0).y}, {window.at((3 * g_bar) - off).x, window.at(0).y});
	CHECK(window.locators(g_bar, 3 * g_bar, true));
	REQUIRE(window.showsAt(".locator-handle.left-locator", g_bar));
	window.drag({window.at(g_bar).x + 3, window.at(0).y}, {window.at(off).x, window.at(0).y});
	CHECK(window.locators(0, 3 * g_bar, true));

	// Moving a range that isn't on the grid puts its start there and keeps its length.
	window.setLocators(g_bar + 10000, (2 * g_bar) + 30000);
	window.drag(window.at((2 * g_bar) - 24000), window.at((3 * g_bar) - 30000));
	CHECK(window.locators(2 * g_bar, (3 * g_bar) + 20000, true));

	window.click(window.at(g_bar - off), {"Mod"});
	CHECK(window.locators(g_bar, (3 * g_bar) + 20000, true));
	window.click(window.at((2 * g_bar) + off), {"Alt"});
	CHECK(window.locators(g_bar, 2 * g_bar, true));
	window.click(window.at((3 * g_bar) + off), {"Mod", "Alt"});
	CHECK(window.locators(3 * g_bar, 3 * g_bar, true));
}

TEST_CASE("a click on the locator range switches cycle mode, and the lower half of the ruler still locates", "[ui]")
{
	Window window(false);
	window.setLocators(g_bar, 2 * g_bar);
	const auto cycles = [&](bool on)
	{ return window.app.waitUntil([&] { return window.hasClass(".locator-range", "cycle") == on; }); };
	window.click(window.at(g_bar + 48000));
	CHECK(cycles(true));
	CHECK(window.app.call("transport.get").at("cycle") == true);
	window.click(window.at(g_bar + 48000));
	CHECK(cycles(false));
	CHECK(window.app.call("transport.get").at("cycle") == false);
	CHECK(window.locators(g_bar, 2 * g_bar, true));

	// A press that moves less than 3 dp is still a click.
	const ui::Point shaky = window.at(g_bar + 48000);
	window.drag(shaky, {shaky.x + 2, shaky.y});
	CHECK(cycles(true));
	CHECK(window.locators(g_bar, 2 * g_bar, true));
	window.click(shaky);
	CHECK(cycles(false));

	// Under the range, a click locates and a drag down zooms.
	window.click(window.at(g_bar + 48000, g_lower));
	CHECK(window.app.waitUntil(
		[&]
		{
			return static_cast<double>(window.transport("position")) ==
				Approx(g_bar + 48000).margin(2.0 * window.samplesPerPixel());
		}));
	const double scale = window.display.view().scale;
	const ui::Point from = window.at(g_bar + 48000, g_lower);
	window.drag(from, {from.x, from.y + 40});
	CHECK(window.display.view().scale == Approx(scale / 2.0));
	CHECK(window.locators(g_bar, 2 * g_bar, true));
	CHECK(window.app.call("transport.get").at("cycle") == false);
}

TEST_CASE("a drag of the locators ends when the button goes up outside the window", "[ui]")
{
	Window window(false);
	const auto step = [&] { window.app.shell().step(std::chrono::milliseconds(0)); };
	// The mouse back over the ruler with no button held moves nothing.
	const auto stays = [&]
	{
		step();
		const Json before = window.app.call("transport.get");
		for (const int64_t to : {g_bar, 2 * g_bar, 3 * g_bar})
			window.app.ui().move(std::nullopt, {"", 0, window.at(to)});
		step();
		CHECK(window.app.call("transport.get") == before);
	};
	const int y = window.at(0).y;

	window.setLocators(g_bar, 2 * g_bar);
	window.drag({window.at(g_bar).x + 2, y}, {-40, y}); // the left handle
	stays();
	CHECK(window.transport("right") == 2 * g_bar);
	window.setLocators(g_bar, 2 * g_bar);
	window.drag(window.at(g_bar + 48000), {-40, y}); // the range
	stays();
	CHECK(window.transport("right") - window.transport("left") == g_bar);
	window.setLocators(g_bar, 2 * g_bar);
	window.drag(window.at(3 * g_bar), {-40, y}); // a new range
	stays();

	// The next click with Ctrl (Cmd) sets the left locator and doesn't switch cycle mode.
	window.setLocators(g_bar, 2 * g_bar);
	window.drag(window.at(g_bar + 48000), {-40, y});
	window.setLocators(g_bar, 2 * g_bar);
	window.click(window.at(g_bar + 48000), {"Mod"});
	CHECK(window.locators(g_bar + 48000, 2 * g_bar));
	step();
	CHECK(window.app.call("transport.get").at("cycle") == false);
}

TEST_CASE("the locator range follows the engine, zoom, scrolling and the tempo", "[ui]")
{
	Window window(false);
	CHECK_FALSE(window.visible(".locator-range")); // both locators at the project start
	const auto shown = [&](int64_t left, int64_t right)
	{
		return window.showsAt(".locator-handle.left-locator", left) &&
			window.showsAt(".locator-handle.right-locator", right, 8) &&
			window.showsAt(".locator-range", std::min(left, right)) &&
			window.showsAt(".locator-area", std::min(left, right)) &&
			std::abs(window.element(".locator-range").at("box").at("width").get<double>() -
				(static_cast<double>(std::abs(right - left)) / window.samplesPerPixel())) <= 1.5;
	};
	window.setLocators(g_bar, 2 * g_bar);
	CHECK(window.visible(".locator-range"));
	CHECK(window.visible(".locator-area"));
	CHECK(shown(g_bar, 2 * g_bar));

	window.display.zoomTo(1.0, 5.0);
	CHECK(shown(g_bar, 2 * g_bar));
	window.display.scrollTo(1.5);
	CHECK(shown(g_bar, 2 * g_bar));
	// At another tempo the locators stay at their bars (#2881).
	window.app.call("project.set", {{"tempo", 90.0}});
	constexpr int64_t slowBar = g_bar * 120 / 90;
	CHECK(shown(slowBar, 2 * slowBar));

	// The right locator before the left one: the range shows from it, marked as skipped.
	CHECK_FALSE(window.hasClass(".locator-range", "reversed"));
	window.app.call("transport.exchangeLocators");
	REQUIRE(window.app.waitUntil([&] { return window.hasClass(".locator-range", "reversed"); }));
	CHECK(window.hasClass(".locator-area", "reversed"));
	CHECK(shown(2 * slowBar, slowBar));
}

TEST_CASE("the locator range looks different with cycle mode on and with the locators reversed", "[ui]")
{
	test::UiApp app({800, 300});
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", false); // the image is the event display's
	app.setDpRatio(1.0F);
	app.call("project.set", {{"length", 60.0}});
	const Json track = app.call("track.add", {{"type", "midi"}}).at("track");
	app.call("midiPart.add",
		{{"track", track.at("id")}, {"position", 2 * time::g_ticksPerQuarter},
			{"length", 4 * time::g_ticksPerQuarter}});
	const auto has = [&app](const char* name)
	{
		const Rml::Element* range = app.main().context().GetDocument(0)->QuerySelector(".locator-range");
		return range != nullptr && range->IsClassSet("shown") && range->IsClassSet(name);
	};
	REQUIRE(app.waitUntil(
		[&app]
		{
			auto* lanes =
				dynamic_cast<ui::EventLanes*>(app.main().context().GetDocument(0)->QuerySelector("event-lanes.events"));
			return lanes != nullptr && !lanes->lanes().empty() && !lanes->lanes()[0].events.empty();
		}));
	app.call("transport.set", {{"left", 24000}, {"right", 120000}});
	REQUIRE(app.waitUntil([&] { return has("shown"); }));
	app.shell().step(std::chrono::milliseconds(0));
	test::UiApp::checkGolden("locators", app.screenshot("locators", {800, 300}));
	app.call("transport.set", {{"cycle", true}});
	REQUIRE(app.waitUntil([&] { return has("cycle"); }));
	app.shell().step(std::chrono::milliseconds(0));
	test::UiApp::checkGolden("locators-cycle", app.screenshot("locators-cycle", {800, 300}));
	app.call("transport.exchangeLocators");
	REQUIRE(app.waitUntil([&] { return has("reversed"); }));
	app.shell().step(std::chrono::milliseconds(0));
	test::UiApp::checkGolden("locators-reversed", app.screenshot("locators-reversed", {800, 300}));
}

TEST_CASE("Locators to Selection takes the selection range, or else the selected events", "[ui]")
{
	Window window(false);
	const uint64_t track = window.addTrack();
	const uint64_t part = window.addPart(track, 24000, 48000);
	window.setLocators(1000, 2000);

	window.app.ui().key(std::nullopt, "P"); // nothing selected
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.locators(1000, 2000, true));

	window.display.setTool(ui::Tool::RangeSelection);
	window.display.setRange(ui::RangeSelection{g_bar, g_bar, {track}}); // a click's, of no length
	window.app.ui().key(std::nullopt, "P");
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.locators(1000, 2000, true));
	window.display.setRange(ui::RangeSelection{g_bar, 3 * g_bar, {track}});
	window.app.ui().key(std::nullopt, "P");
	CHECK(window.locators(g_bar, 3 * g_bar, true));

	window.display.setTool(ui::Tool::ObjectSelection);
	window.display.select({part});
	window.app.ui().key(std::nullopt, "P");
	CHECK(window.locators(24000, 72000, true));

	// Events selected beside a range of no length, as Select All after a click with the range selection tool.
	window.setLocators(1000, 2000);
	window.display.setTool(ui::Tool::RangeSelection);
	window.display.setRange(ui::RangeSelection{g_bar, g_bar, {track}});
	window.app.ui().key(std::nullopt, "Mod+A");
	REQUIRE(window.app.waitUntil([&] { return window.display.selection() == std::vector<uint64_t>{part}; }));
	REQUIRE(window.display.range().has_value());
	CHECK(window.display.hasSelection());
	window.app.ui().key(std::nullopt, "P");
	CHECK(window.locators(24000, 72000, true));
	window.app.ui().key(std::nullopt, "L"); // the engine has the same bounds
	CHECK(window.cursorAt(24000));
}

TEST_CASE("the Transport menu and its keys locate to the selection and to events", "[ui]")
{
	Window window(false);
	const uint64_t first = window.addTrack();
	const uint64_t second = window.addTrack();
	const uint64_t part = window.addPart(first, 24000, 48000);
	window.addPart(second, 30000, 1000);
	ui::TrackList* tracks = window.app.appUi().trackList();
	REQUIRE(tracks != nullptr);
	tracks->select({});
	window.app.call("transport.locate", {{"position", 5000}});

	// The key command editor lists them, with their default keys.
	const Json commands = window.app.keys().commands();
	const auto keysOf = [&commands](const char* id)
	{
		const auto found = std::find_if(
			commands.begin(), commands.end(), [id](const Json& command) { return command.at("command") == id; });
		return found == commands.end() ? Json() : found->at("keys");
	};
	CHECK(keysOf("locate.selectionStart") == Json::array({"L"}));
	CHECK(keysOf("locate.selectionEnd") == Json::array());
	CHECK(keysOf("locate.nextEvent") == Json::array({"N"}));
	CHECK(keysOf("locate.previousEvent") == Json::array({"B"}));

	// Without a selection and a selected track they are disabled, and their keys do nothing.
	const std::vector<std::string> items = {
		"#locate-selection-start", "#locate-selection-end", "#locate-next-event", "#locate-previous-event"};
	window.openSubmenu("transport-menu", "cursor-submenu", items[0]);
	for (const std::string& item : items)
		CHECK(window.app.waitUntil([&] { return window.has(item, "disabled"); }));
	window.app.ui().key(std::nullopt, "Escape");
	window.app.ui().key(std::nullopt, "Escape");
	for (const char* key : {"L", "N", "B"})
		window.app.ui().key(std::nullopt, key);
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.transport("position") == 5000);

	window.display.select({part});
	window.app.ui().key(std::nullopt, "L");
	CHECK(window.cursorAt(24000));
	window.clickItem("transport-menu", "cursor-submenu", "#locate-selection-end");
	CHECK(window.cursorAt(72000));
	window.clickItem("transport-menu", "cursor-submenu", "#locate-selection-start");
	CHECK(window.cursorAt(24000));
	window.display.setTool(ui::Tool::RangeSelection);
	window.display.setRange(ui::RangeSelection{g_bar, 2 * g_bar, {first}});
	window.app.ui().key(std::nullopt, "L");
	CHECK(window.cursorAt(g_bar));

	// The starts and ends of the events on the selected track only.
	tracks->select({first});
	window.app.ui().key(std::nullopt, "B");
	CHECK(window.cursorAt(72000));
	window.clickItem("transport-menu", "cursor-submenu", "#locate-previous-event");
	CHECK(window.cursorAt(24000));
	window.app.ui().key(std::nullopt, "N");
	CHECK(window.cursorAt(72000));
	window.app.ui().key(std::nullopt, "N"); // no event after it
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.transport("position") == 72000);
	window.app.call("transport.locate", {{"position", 0}});
	window.clickItem("transport-menu", "cursor-submenu", "#locate-next-event");
	CHECK(window.cursorAt(24000));
}

TEST_CASE("Play Selection, Loop Selection and their solo variants have the reference's keys", "[ui]")
{
	Window window(false);
	const uint64_t track = window.addTrack();
	const uint64_t part = window.addPart(track, 24000, 48000);
	window.app.ui().key(std::nullopt, "Alt+Space"); // nothing selected
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.app.call("transport.get").at("playing") == false);

	// A range of no length, as a click with the range selection tool makes: the keys change nothing.
	window.setLocators(1000, 2000);
	window.display.setTool(ui::Tool::RangeSelection);
	window.display.setRange(ui::RangeSelection{g_bar, g_bar, {track}});
	window.app.shell().step(std::chrono::milliseconds(0));
	const Json before = window.app.call("transport.get");
	for (const char* keys : {"Alt+Space", "Mod+Alt+Space", "Alt+P", "Alt+Shift+P"})
	{
		INFO(keys);
		window.app.ui().key(std::nullopt, keys);
		window.app.shell().step(std::chrono::milliseconds(0));
		CHECK(window.app.call("transport.get") == before);
	}
	window.display.setTool(ui::Tool::ObjectSelection);

	window.display.select({part});
	const auto solo = [&]
	{
		const Json channels = window.app.call("project.get").at("channels");
		return std::any_of(
			channels.begin(), channels.end(), [](const Json& channel) { return channel.at("solo") == true; });
	};
	struct Key
	{
		const char* keys;
		bool loops;
		bool solos;
	};
	for (const Key& key : {Key{"Alt+Space", false, false}, Key{"Mod+Alt+Space", false, true}, Key{"Alt+P", true, false},
			 Key{"Alt+Shift+P", true, true}})
	{
		INFO(key.keys);
		window.app.call("transport.set", {{"left", 0}, {"right", 0}, {"cycle", false}});
		window.app.ui().key(std::nullopt, key.keys);
		REQUIRE(window.app.waitUntil([&] { return window.app.call("transport.get").at("playing") == true; }));
		const Json state = window.app.call("transport.get");
		CHECK(state.at("start") == 24000);
		CHECK(state.at("cycle") == key.loops);
		CHECK(state.at("right") == (key.loops ? 72000 : 0));
		CHECK(solo() == key.solos);
		window.app.call("transport.stop");
		REQUIRE(window.app.waitUntil([&] { return !solo(); }));
	}
}

TEST_CASE("the Transport menu has Go to Project End and Return to Start Position on Stop", "[ui]")
{
	Window window(false);
	window.addPart(window.addTrack(), 24000, 48000);
	window.app.call("note.add",
		{{"part", window.app.call("project.get").at("midiParts")[0].at("id")},
			{"notes", {{{"position", 0}, {"length", time::g_ticksPerQuarter}, {"pitch", 60}, {"velocity", 1.0}}}}});
	const Json end = window.app.call("transport.locate", {{"target", "projectEnd"}}).at("position");
	CHECK(end > 0);
	window.app.call("transport.locate", {{"position", 0}});
	window.app.ui().click(
		std::nullopt, {"#menu-bar button[menu=transport-menu]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	window.app.ui().click(std::nullopt, {"#go-to-project-end", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	CHECK(window.cursorAt(end.get<int64_t>()));

	const std::string item = "#return-to-start";
	window.openSubmenu("transport-menu", "start-mode-submenu", item);
	CHECK_FALSE(window.has(item, "checked"));
	window.app.ui().click(std::nullopt, {item, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	CHECK(window.app.waitUntil([&] { return window.app.call("transport.get").at("returnToStart") == true; }));
	CHECK(window.app.waitUntil([&] { return window.has(item, "checked"); }));
	window.app.call("transport.set", {{"returnToStart", false}}); // another client's change shows too
	CHECK(window.app.waitUntil([&] { return !window.has(item, "checked"); }));
}

TEST_CASE("Zoom to Selection fills the view with the selected events or the selection range", "[ui]")
{
	Window window(false);
	std::array<uint64_t, 12> tracks{};
	for (uint64_t& track : tracks)
		track = window.addTrack();
	const uint64_t upper = window.addPart(tracks[6], 2 * g_bar, g_bar);
	const uint64_t lower = window.addPart(tracks[8], 3 * g_bar, g_bar);
	const ui::TimelineView before = window.display.view();
	const auto same = [&](const ui::TimelineView& view)
	{
		const ui::TimelineView& now = window.display.view();
		return now.start == Approx(view.start) && now.scale == Approx(view.scale) && now.top == Approx(view.top) &&
			now.trackZoom == Approx(view.trackZoom);
	};

	// Whether from and to are just inside the view's edges, within a twentieth of it.
	const auto fills = [&](double from, double to)
	{
		const double length = window.display.visibleLength();
		const double left = (from - window.display.view().start) / length;
		const double right = (window.display.view().start + length - to) / length;
		return left >= 0.0 && left < 0.05 && right >= 0.0 && right < 0.05;
	};
	const auto fillsDown = [&](size_t first, size_t last)
	{
		const double height = window.element("event-lanes.events").at("box").at("height").get<double>();
		const double above = window.display.laneTops().at(first) - window.display.view().top;
		const double below = window.display.view().top + height - window.display.laneTops().at(last + 1);
		return above >= 0.0 && above < 0.05 * height && below >= 0.0 && below < 0.05 * height;
	};

	// Without a selection the commands are disabled, and so are Undo and Redo Zoom without steps to go to.
	window.openSubmenu("edit-menu", "zoom-submenu", "#edit-zoom-selection");
	for (const char* item : {"#edit-zoom-selection", "#edit-zoom-selection-horizontally", "#edit-zoom-redo"})
		CHECK(window.app.waitUntil([&] { return window.has(item, "disabled"); }));
	for (const char* item :
		{"#edit-zoom-in", "#edit-zoom-out", "#edit-zoom-full", "#edit-zoom-in-vertically", "#edit-zoom-out-vertically"})
		CHECK_FALSE(window.has(item, "disabled"));
	window.app.ui().key(std::nullopt, "Escape");
	window.app.ui().key(std::nullopt, "Escape");
	window.app.ui().key(std::nullopt, "Alt+S");
	CHECK(same(before));

	// Selected events, across and down; one step in the zoom history.
	window.display.select({upper, lower});
	window.app.ui().key(std::nullopt, "Alt+S");
	REQUIRE(window.app.waitUntil([&] { return !same(before); }));
	CHECK(fills(4.0, 8.0));
	CHECK(fillsDown(6, 8));
	CHECK(window.display.undoZoom());
	CHECK(same(before));

	// Only across, from the menu.
	window.clickItem("edit-menu", "zoom-submenu", "#edit-zoom-selection-horizontally");
	REQUIRE(window.app.waitUntil([&] { return !same(before); }));
	CHECK(fills(4.0, 8.0));
	CHECK(window.display.view().trackZoom == before.trackZoom);
	CHECK(window.display.view().top == before.top);
	window.clickItem("edit-menu", "zoom-submenu", "#edit-zoom-undo");
	CHECK(window.app.waitUntil([&] { return same(before); }));
	window.clickItem("edit-menu", "zoom-submenu", "#edit-zoom-redo");
	CHECK(window.app.waitUntil([&] { return fills(4.0, 8.0); }));
	CHECK(window.display.undoZoom());

	// A selection range, on its tracks; one of no length zooms nothing.
	window.display.setTool(ui::Tool::RangeSelection);
	window.display.setRange(ui::RangeSelection{g_bar, g_bar, {tracks[2]}});
	window.app.ui().key(std::nullopt, "Alt+S");
	CHECK(same(before));
	window.display.setRange(ui::RangeSelection{g_bar, g_bar + 24000, {tracks[2], tracks[3], tracks[4], tracks[5]}});
	window.clickItem("edit-menu", "zoom-submenu", "#edit-zoom-selection");
	REQUIRE(window.app.waitUntil([&] { return !same(before); }));
	CHECK(fills(2.0, 2.5));
	CHECK(fillsDown(2, 5));
	CHECK(window.display.undoZoom());
	CHECK(same(before));
}
