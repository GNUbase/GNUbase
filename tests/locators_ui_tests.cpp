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
	const uint64_t part = window.addPart(window.addTrack(), 24000, 48000);
	window.app.ui().key(std::nullopt, "Alt+Space"); // nothing selected
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.app.call("transport.get").at("playing") == false);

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
