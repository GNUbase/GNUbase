// SPDX-License-Identifier: GPL-3.0-or-later
// The control room in the app (#191, docs/features/control-room.md), driven through its automation API: the Control
// Room page of Audio Connections and the Control Room window.
#include "uiapp.h"

#include "engine/engine.h"
#include "ui/automation.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <optional>
#include <string>

using namespace gnubase;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::optional<ui::WindowId>& window, const std::string& selector)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	void click(test::UiApp& app, const std::optional<ui::WindowId>& window, const std::string& selector, int count = 1)
	{
		INFO(selector);
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, count, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Types into a value field, whose double click opens it.
	void enter(test::UiApp& app, ui::WindowId window, const std::string& selector, const std::string& text)
	{
		click(app, window, selector, 2);
		app.ui().key(window, "Mod+A");
		app.ui().text(window, text);
		app.ui().key(window, "Enter");
	}

	// Chooses the option that many places after the one selected.
	void choose(test::UiApp& app, const std::optional<ui::WindowId>& window, const std::string& selector, int down)
	{
		click(app, window, selector);
		for (int i = 0; i < down; ++i)
			app.ui().key(window, "Down");
		click(app, window, selector);
	}

	Json room(test::UiApp& app)
	{
		return app.call("controlRoom.get");
	}

	bool checked(test::UiApp& app, ui::WindowId window, const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && found[0].at("attributes").contains("checked");
	}

	std::string field(const std::string& type, int number, const std::string& name)
	{
		return "[room-type=\"" + type + "\"][room-number=\"" + std::to_string(number) + "\"][room-field=\"" + name +
			"\"]";
	}
}

TEST_CASE("the Control Room page enables the control room and adds, connects and removes its channels", "[ui]")
{
	test::UiApp app({1000, 680});
	app.call("audio.setDevice", {{"inputChannels", 2}, {"outputChannels", 4}});
	app.appUi().showProject();
	app.keys().run("window.audioConnections", Json::object(), app.main(), nullptr);
	const auto main = std::nullopt;
	REQUIRE(app.waitUntil([&] { return !elements(app, main, "#connections-cues").empty(); }));
	click(app, main, "#connections-cues");
	REQUIRE(app.waitUntil([&] { return elements(app, main, "#control-room-enabled")[0].at("visible") == true; }));
	click(app, main, "#control-room-enabled");
	REQUIRE(app.waitUntil([&] { return room(app).at("enabled") == true; }));

	// Add Channel lists the types: external input, talkback, phones and monitor.
	const auto add = [&](int item)
	{
		click(app, main, "#control-room-add");
		app.ui().click(main, {"#control-room-add-menu menuitem", item, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	add(3);
	REQUIRE(app.waitUntil([&] { return elements(app, main, "[room=monitor1]").size() == 1; }));
	add(1);
	REQUIRE(app.waitUntil([&] { return elements(app, main, "[room=talkback1]").size() == 1; }));
	CHECK(room(app).at("monitors")[0].at("ports").empty()); // laying out the port lists doesn't connect it
	CHECK(elements(app, main, "[room=monitor1] .bus-port").size() == 2);
	CHECK(elements(app, main, "[room=talkback1] .bus-port").size() == 1);

	// A port, an input for the talkback, whose list then names the channel.
	choose(app, main, "[room=monitor1] .bus-port[speaker='1']", 3);
	REQUIRE(app.waitUntil([&] { return room(app).at("monitors")[0].at("ports") == Json{"Output 3", ""}; }));
	REQUIRE(app.waitUntil(
		[&] { return test::selectedOption(app, "[room=monitor1] .bus-port[speaker='1']") == "Output 3 [Monitor 1]"; }));
	choose(app, main, "[room=talkback1] .bus-port", 2);
	REQUIRE(app.waitUntil([&] { return room(app).at("talkbacks")[0].at("ports") == Json{"Input 2"}; }));

	click(app, main, "[room=monitor1] .bus-name");
	app.ui().key(main, "Mod+A");
	app.ui().text(main, "Big <L>");
	app.ui().key(main, "Return");
	REQUIRE(app.waitUntil([&] { return room(app).at("monitors")[0].at("name") == "Big <L>"; }));
	app.call("controlRoom.setChannel", {{"type", "monitor"}, {"format", "5.1"}}); // another client's change
	REQUIRE(app.waitUntil([&] { return elements(app, main, "[room=monitor1] .bus-port").size() == 6; }));
	click(app, main, "[room=talkback1] .bus-remove");
	REQUIRE(app.waitUntil([&] { return room(app).at("talkbacks").empty(); }));
	REQUIRE(app.waitUntil([&] { return elements(app, main, "[room=talkback1]").empty(); }));

	click(app, main, "#control-room-open");
	CHECK(app.waitUntil([&] { return app.shell().find(app.appUi().controlRoomWindow()) != nullptr; }));
}

TEST_CASE("the Control Room window sets what the control room, the phones and the cue channels play", "[ui]")
{
	test::UiApp app({1000, 680});
	app.appUi().showProject();
	app.keys().run("window.controlRoom", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().controlRoomWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().controlRoomWindow();
	const auto shows = [&](const std::string& selector, double value)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && std::stod(found[0].at("attributes").value("value", std::string("0"))) == value;
	};
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "#control-room-enable").empty(); }));
	click(app, window, "#control-room-enable");
	REQUIRE(app.waitUntil([&] { return room(app).at("enabled") == true; }));
	REQUIRE(app.waitUntil([&] { return elements(app, window, field("room", 0, "on"))[0].at("visible") == true; }));
	CHECK(elements(app, window, field("room", 0, "monitor")).empty());

	// The channels and the project's cue mixes come and go with the engine's.
	app.call("controlRoom.addChannel", {{"type", "monitor"}, {"name", "Big"}});
	app.call("controlRoom.addChannel", {{"type", "monitor"}, {"name", "Small"}});
	app.call("controlRoom.addChannel", {{"type", "talkback"}});
	app.call("cue.add", {{"name", "Singer"}});
	REQUIRE(app.waitUntil([&] { return elements(app, window, "[room=cue1]").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return elements(app, window, "[room=gain-monitor2]").size() == 1; }));

	click(app, window, field("room", 0, "dim"));
	REQUIRE(app.waitUntil([&] { return room(app).at("dim") == true; }));
	CHECK(app.waitUntil([&] { return checked(app, window, field("room", 0, "dim")); }));
	click(app, window, field("room", 0, "talk"));
	REQUIRE(app.waitUntil([&] { return room(app).at("talk") == true; }));
	choose(app, window, field("room", 0, "source"), 1);
	REQUIRE(app.waitUntil([&] { return room(app).at("source") == "cue1"; }));
	choose(app, window, field("room", 0, "monitor"), 1);
	REQUIRE(app.waitUntil([&] { return room(app).at("monitor") == 2; }));

	// A level typed is heard at once and saved; Use Reference Level sets the level.
	const auto saved = [&](const char* key)
	{ return app.call("settings.get", {{"key", "audio.controlRoom"}}).at("value").at(key); };
	enter(app, window, field("room", 0, "level"), "-9");
	REQUIRE(app.waitUntil([&] { return room(app).at("level") == -9.0; }));
	CHECK(app.waitUntil([&] { return saved("level") == -9.0; }));
	enter(app, window, field("room", 0, "referenceLevel"), "-20");
	REQUIRE(app.waitUntil([&] { return room(app).at("referenceLevel") == -20.0; }));
	click(app, window, "#reference-level");
	REQUIRE(app.waitUntil([&] { return room(app).at("level") == -20.0; }));
	CHECK(app.waitUntil([&] { return shows(field("room", 0, "level"), -20.0); }));

	enter(app, window, field("cue", 1, "talkbackLevel"), "-3");
	REQUIRE(app.waitUntil([&] { return room(app).at("cues").at("1").at("talkbackLevel") == -3.0; }));
	click(app, window, field("cue", 1, "talkback"));
	REQUIRE(app.waitUntil([&] { return room(app).at("cues").at("1").at("talkback") == false; }));

	// Another client's change shows, and the project's cue mixes leave with it.
	app.call("controlRoom.setChannel", {{"type", "monitor"}, {"number", 2}, {"phase", true}, {"gain", 4}});
	CHECK(app.waitUntil([&] { return checked(app, window, field("monitor", 2, "phase")); }));
	app.call("cue.remove", {{"slot", 1}});
	CHECK(app.waitUntil([&] { return elements(app, window, "[room=cue1]").empty(); }));

	app.keys().run("window.controlRoom", Json::object(), app.main(), nullptr);
	CHECK(app.waitUntil([&] { return app.shell().find(window) == nullptr; }));
}
