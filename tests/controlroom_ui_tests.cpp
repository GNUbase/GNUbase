// SPDX-License-Identifier: GPL-3.0-or-later
// The control room in the app (#191, docs/features/control-room.md), driven through its automation API: the Control
// Room page of Audio Connections and the Control Room window.
#include "uiapp.h"

#include "engine/engine.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/rmlui.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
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
	app.keys().run("dialog.audioConnections", Json::object(), app.main(), nullptr);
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

	// A level typed is heard at once and saved; Use Reference Level switches the reference level on, which keeps
	// the level there (p. 527).
	const auto saved = [&](const char* key)
	{ return app.call("settings.get", {{"key", "audio.controlRoom"}}).at("value").at(key); };
	enter(app, window, field("room", 0, "level"), "-9");
	REQUIRE(app.waitUntil([&] { return room(app).at("level") == -9.0; }));
	CHECK(app.waitUntil([&] { return saved("level") == -9.0; }));
	enter(app, window, field("room", 0, "referenceLevel"), "-20");
	REQUIRE(app.waitUntil([&] { return room(app).at("referenceLevel") == -20.0; }));
	click(app, window, field("room", 0, "reference"));
	REQUIRE(app.waitUntil([&] { return room(app).at("level") == -20.0; }));
	CHECK(app.waitUntil([&] { return checked(app, window, field("room", 0, "reference")); }));
	CHECK(app.waitUntil([&] { return shows(field("room", 0, "level"), -20.0); }));
	// The switch keeps the level at the reference level while it is on, and a level of its own switches it off.
	enter(app, window, field("room", 0, "referenceLevel"), "-24");
	REQUIRE(app.waitUntil([&] { return room(app).at("level") == -24.0; }));
	CHECK(app.waitUntil([&] { return shows(field("room", 0, "level"), -24.0); }));
	enter(app, window, field("room", 0, "level"), "-3");
	REQUIRE(app.waitUntil([&] { return room(app).at("reference") == false; }));
	CHECK(app.waitUntil([&] { return !checked(app, window, field("room", 0, "reference")); }));
	CHECK(app.waitUntil([&] { return saved("level") == -3.0; }));
	// Back to the reference level the steps below expect, the switch off again.
	enter(app, window, field("room", 0, "referenceLevel"), "-20");
	REQUIRE(app.waitUntil([&] { return room(app).at("referenceLevel") == -20.0; }));
	click(app, window, field("room", 0, "reference"));
	REQUIRE(app.waitUntil([&] { return room(app).at("level") == -20.0; }));
	click(app, window, field("room", 0, "reference"));
	REQUIRE(app.waitUntil([&] { return room(app).at("reference") == false; }));

	// Ctrl-click sets the reference level there and the defaults of the other levels.
	const auto reset = [&](const std::string& selector)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
		app.shell().step(std::chrono::milliseconds(0));
	};
	app.call("controlRoom.addChannel", {{"type", "phones"}});
	REQUIRE(app.waitUntil([&] { return elements(app, window, "[room=phones]").size() == 1; }));
	app.call("controlRoom.set", {{"level", -1}, {"dimLevel", -1}, {"talkDim", -1}});
	REQUIRE(app.waitUntil([&] { return shows(field("room", 0, "talkDim"), -1.0); }));
	reset(field("room", 0, "level"));
	CHECK(app.waitUntil([&] { return saved("level") == -20.0; }));
	reset(field("phones", 1, "level"));
	CHECK(app.waitUntil([&] { return saved("phones")[0].at("level") == -20.0; }));
	reset(field("room", 0, "dimLevel"));
	CHECK(app.waitUntil([&] { return saved("dimLevel") == -30.0; }));
	reset(field("room", 0, "talkDim"));
	CHECK(app.waitUntil([&] { return saved("talkDim") == -20.0; }));
	const auto listenDim = [&] { return app.call("settings.get", {{"key", "audio.listenDim"}}).at("value"); };
	app.call("settings.set", {{"key", "audio.listenDim"}, {"value", -10}});
	REQUIRE(app.waitUntil([&] { return shows(field("setting", 0, "audio.listenDim"), -10.0); }));
	reset(field("setting", 0, "audio.listenDim"));
	CHECK(app.waitUntil([&] { return listenDim() == -144.0; }));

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

TEST_CASE("the Control Room window sets the speaker solos and the monitor's downmix preset", "[ui]")
{
	test::UiApp app({1000, 680});
	app.appUi().showProject();
	app.call("controlRoom.addChannel", {{"type", "monitor"}, {"name", "Big"}, {"format", "stereo"}});
	app.call("controlRoom.set", {{"enabled", true}});
	app.keys().run("window.controlRoom", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().controlRoomWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().controlRoomWindow();
	const auto shows = [&](const std::string& selector, double value)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && std::stod(found[0].at("attributes").value("value", std::string("0"))) == value;
	};
	const auto isDisabled = [&](const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && found[0].at("attributes").contains("disabled");
	};
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "[room=channels]").empty(); }));
	// The project's main mix is stereo, so the switches for the speakers it lacks are disabled (p. 524).
	CHECK(isDisabled(field("room", 0, "soloSurround")));
	CHECK(isDisabled(field("room", 0, "soloSurroundFront")));
	CHECK(isDisabled(field("room", 0, "soloLfe")));
	CHECK(!isDisabled(field("room", 0, "soloFront")));
	CHECK(!isDisabled(field("room", 0, "soloLeftRight")));
	click(app, window, field("room", 0, "soloFront"));
	REQUIRE(app.waitUntil([&] { return room(app).at("soloFront") == true; }));
	CHECK(app.waitUntil([&] { return checked(app, window, field("room", 0, "soloFront")); }));
	click(app, window, field("room", 0, "soloLeftRight"));
	REQUIRE(app.waitUntil([&] { return room(app).at("soloLeftRight") == true; }));
	click(app, window, field("room", 0, "soloFront"));
	REQUIRE(app.waitUntil([&] { return room(app).at("soloFront") == false; }));

	// Downmix Presets: the selected monitor's output configuration and the levels of the channels it downmixes.
	REQUIRE(app.waitUntil([&] { return elements(app, window, "[room=downmix]").size() == 1; }));
	enter(app, window, field("monitor", 1, "downmix.centerLevel"), "-6");
	REQUIRE(
		app.waitUntil([&] { return room(app).at("monitors")[0].at("downmixPresets")[0].at("centerLevel") == -6.0; }));
	enter(app, window, field("monitor", 1, "downmix.lfeLevel"), "-3");
	enter(app, window, field("monitor", 1, "downmix.surroundLevel"), "-12");
	enter(app, window, field("monitor", 1, "downmix.sideLevel"), "-8");
	enter(app, window, field("monitor", 1, "downmix.topLevel"), "-10");
	enter(app, window, field("monitor", 1, "downmix.gain"), "-1");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json downmix = room(app).at("monitors")[0].at("downmixPresets")[0];
			return downmix.at("lfeLevel") == -3.0 && downmix.at("surroundLevel") == -12.0 &&
				downmix.at("sideLevel") == -8.0 && downmix.at("topLevel") == -10.0 && downmix.at("gain") == -1.0;
		}));
	choose(app, window, field("monitor", 1, "downmix.format"), 1); // the next configuration after stereo
	REQUIRE(app.waitUntil([&] { return room(app).at("monitors")[0].at("downmixPresets")[0].at("format") == "LRC"; }));
	CHECK(room(app).at("monitors")[0].at("format") == "stereo");
	// The LFE low-pass and the Lt/Rt encoding need a main mix they act on: a stereo one has no LFE channel, and no
	// surround channels to encode (p. 835).
	CHECK(isDisabled(field("monitor", 1, "downmix.lfeLowPass")));
	CHECK(isDisabled(field("monitor", 1, "downmix.ltRt")));
	CHECK(isDisabled(field("monitor", 1, "downmix.ltRtPhaseShift")));

	// Another client's change shows.
	app.call("controlRoom.setChannel", {{"type", "monitor"}, {"number", 1}, {"downmix", {{"gain", -6.0}}}});
	CHECK(app.waitUntil([&] { return shows(field("monitor", 1, "downmix.gain"), -6.0); }));
	app.call("controlRoom.set", {{"soloLeftRight", true}});
	CHECK(app.waitUntil([&] { return checked(app, window, field("room", 0, "soloLeftRight")); }));
}

TEST_CASE("the Control Room window's Downmix Presets follow the selected monitor", "[ui]")
{
	test::UiApp app({1000, 680});
	app.call("audio.setDevice", {{"outputChannels", 4}});
	app.appUi().showProject();
	app.call("controlRoom.addChannel",
		{{"type", "monitor"}, {"name", "One"}, {"format", "stereo"}, {"ports", {"Output 1", "Output 2"}}});
	app.call("controlRoom.addChannel",
		{{"type", "monitor"}, {"name", "Two"}, {"format", "stereo"}, {"ports", {"Output 3", "Output 4"}}});
	app.call("controlRoom.set", {{"enabled", true}});
	app.keys().run("window.controlRoom", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().controlRoomWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().controlRoomWindow();
	REQUIRE(app.waitUntil([&] { return elements(app, window, "[room=downmix]").size() == 1; }));
	// Select the second monitor in the Monitors section.
	choose(app, window, field("room", 0, "monitor"), 1);
	REQUIRE(app.waitUntil([&] { return room(app).at("monitor") == 2; }));
	REQUIRE(
		app.waitUntil([&] { return elements(app, window, field("monitor", 2, "downmix.centerLevel")).size() == 1; }));
	enter(app, window, field("monitor", 2, "downmix.centerLevel"), "-9");
	REQUIRE(
		app.waitUntil([&] { return room(app).at("monitors")[1].at("downmixPresets")[0].at("centerLevel") == -9.0; }));
	CHECK(room(app).at("monitors")[0].at("downmixPresets")[0].at("centerLevel") == 0.0);
	enter(app, window, field("monitor", 2, "downmix.gain"), "-3");
	REQUIRE(app.waitUntil([&] { return room(app).at("monitors")[1].at("downmixPresets")[0].at("gain") == -3.0; }));
	CHECK(room(app).at("monitors")[0].at("downmixPresets")[0].at("gain") == 0.0);
	// Its output configuration changes only the preset's format, keeping the monitor's own format and ports.
	choose(app, window, field("monitor", 2, "downmix.format"), 1);
	REQUIRE(app.waitUntil([&] { return room(app).at("monitors")[1].at("downmixPresets")[0].at("format") == "LRC"; }));
	CHECK(room(app).at("monitors")[1].at("format") == "stereo");
	CHECK(room(app).at("monitors")[1].at("ports") == Json{"Output 3", "Output 4"});
	CHECK(!room(app).at("monitors")[0].at("downmixPresets")[0].contains("format"));
}

TEST_CASE("the Control Room window adds, selects and removes the monitor's downmix presets", "[ui]")
{
	test::UiApp app({1000, 680});
	app.appUi().showProject();
	app.call("controlRoom.addChannel", {{"type", "monitor"}, {"name", "Big"}, {"format", "stereo"}});
	app.call("controlRoom.set", {{"enabled", true}});
	app.keys().run("window.controlRoom", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().controlRoomWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().controlRoomWindow();
	const auto shows = [&](const std::string& selector, double value)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && std::stod(found[0].at("attributes").value("value", std::string("0"))) == value;
	};
	const auto isDisabled = [&](const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && found[0].at("attributes").contains("disabled");
	};
	REQUIRE(app.waitUntil([&] { return elements(app, window, "[room=downmix]").size() == 1; }));
	// A monitor keeps one downmix preset, so Remove is off and its levels are the first preset's.
	CHECK(isDisabled("#downmix-remove"));
	enter(app, window, field("monitor", 1, "downmix.gain"), "-6");
	REQUIRE(app.waitUntil([&] { return room(app).at("monitors")[0].at("downmixPresets")[0].at("gain") == -6.0; }));
	// Add gives a second preset, selected, at 0 dB, and Remove turns on.
	click(app, window, "#downmix-add");
	REQUIRE(app.waitUntil([&] { return room(app).at("monitors")[0].at("downmixPresets").size() == 2; }));
	CHECK(room(app).at("monitors")[0].at("downmixPreset") == 2);
	CHECK(app.waitUntil([&] { return shows(field("monitor", 1, "downmix.gain"), 0.0); }));
	CHECK(app.waitUntil([&] { return !isDisabled("#downmix-remove"); }));
	// Its levels are its own.
	enter(app, window, field("monitor", 1, "downmix.gain"), "-3");
	REQUIRE(app.waitUntil([&] { return room(app).at("monitors")[0].at("downmixPresets")[1].at("gain") == -3.0; }));
	// The selector goes back to the first preset, whose own level shows.
	click(app, window, field("monitor", 1, "downmixPreset"));
	app.ui().key(window, "Up");
	click(app, window, field("monitor", 1, "downmixPreset"));
	REQUIRE(app.waitUntil([&] { return room(app).at("monitors")[0].at("downmixPreset") == 1; }));
	CHECK(app.waitUntil([&] { return shows(field("monitor", 1, "downmix.gain"), -6.0); }));
	// Remove takes the selected preset away and leaves the other one, selected, which shows its own level.
	click(app, window, "#downmix-remove");
	REQUIRE(app.waitUntil([&] { return room(app).at("monitors")[0].at("downmixPresets").size() == 1; }));
	CHECK(room(app).at("monitors")[0].at("downmixPreset") == 1);
	CHECK(room(app).at("monitors")[0].at("downmixPresets")[0].at("gain") == -3.0);
	CHECK(app.waitUntil([&] { return isDisabled("#downmix-remove"); }));
	CHECK(app.waitUntil([&] { return shows(field("monitor", 1, "downmix.gain"), -3.0); }));
}

TEST_CASE("the Control Room window enables the solo switches the main mix has speakers for", "[ui]")
{
	test::UiApp app({1000, 680});
	app.call("audio.setDevice", {{"outputChannels", 8}});
	app.appUi().showProject();
	const Json bus = app.call("bus.add", {{"direction", "output"}, {"name", "Surround"}, {"format", "5.1"}}).at("bus");
	app.call("bus.set", {{"bus", bus.at("id")}, {"mainMix", true}});
	app.call("controlRoom.addChannel", {{"type", "monitor"}, {"format", "stereo"}});
	app.call("controlRoom.set", {{"enabled", true}});
	app.keys().run("window.controlRoom", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().controlRoomWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().controlRoomWindow();
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "[room=channels]").empty(); }));
	const auto isDisabled = [&](const std::string& selector)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && found[0].at("attributes").contains("disabled");
	};
	CHECK(!isDisabled(field("room", 0, "soloLeftRight")));
	CHECK(!isDisabled(field("room", 0, "soloFront")));
	CHECK(!isDisabled(field("room", 0, "soloSurround")));
	CHECK(!isDisabled(field("room", 0, "soloSurroundFront")));
	CHECK(!isDisabled(field("room", 0, "soloLfe")));
	click(app, window, field("room", 0, "soloLfe"));
	REQUIRE(app.waitUntil([&] { return room(app).at("soloLfe") == true; }));
	CHECK(app.waitUntil([&] { return checked(app, window, field("room", 0, "soloLfe")); }));

	// The Downmix Presets section's switches, which this 5.1 main mix and the monitor's stereo preset allow (p. 835).
	REQUIRE(app.waitUntil([&] { return elements(app, window, "[room=downmix]").size() == 1; }));
	CHECK(!isDisabled(field("monitor", 1, "downmix.lfeLowPass")));
	CHECK(!isDisabled(field("monitor", 1, "downmix.ltRt")));
	CHECK(!isDisabled(field("monitor", 1, "downmix.ltRtPhaseShift")));
	click(app, window, field("monitor", 1, "downmix.lfeLowPass"));
	REQUIRE(
		app.waitUntil([&] { return room(app).at("monitors")[0].at("downmixPresets")[0].at("lfeLowPass") == true; }));
	CHECK(app.waitUntil([&] { return checked(app, window, field("monitor", 1, "downmix.lfeLowPass")); }));
	click(app, window, field("monitor", 1, "downmix.ltRt"));
	REQUIRE(app.waitUntil([&] { return room(app).at("monitors")[0].at("downmixPresets")[0].at("ltRt") == true; }));
	// The encoding sets the surround level, and the phase shift is a switch of its own.
	CHECK(
		app.waitUntil([&] { return room(app).at("monitors")[0].at("downmixPresets")[0].at("surroundLevel") == -1.2; }));
	click(app, window, field("monitor", 1, "downmix.ltRtPhaseShift"));
	REQUIRE(app.waitUntil(
		[&] { return room(app).at("monitors")[0].at("downmixPresets")[0].at("ltRtPhaseShift") == true; }));
	// A preset whose output configuration keeps the surround channels turns the encoding's switches off.
	choose(app, window, field("monitor", 1, "downmix.format"), 1);
	REQUIRE(app.waitUntil([&] { return room(app).at("monitors")[0].at("downmixPresets")[0].at("format") == "LRC"; }));
	CHECK(app.waitUntil([&] { return isDisabled(field("monitor", 1, "downmix.ltRt")); }));
	CHECK(app.waitUntil([&] { return isDisabled(field("monitor", 1, "downmix.ltRtPhaseShift")); }));
	CHECK(!isDisabled(field("monitor", 1, "downmix.lfeLowPass")));
}

TEST_CASE("the Control Room window keeps a source that isn't there and changes nothing by itself", "[ui]")
{
	test::UiApp app({1000, 680});
	app.appUi().showProject();
	app.call("cue.add", {{"name", "Singer"}});
	app.call("controlRoom.addChannel", {{"type", "phones"}});
	app.call("controlRoom.setChannel", {{"type", "phones"}, {"source", "cue1"}});
	app.call("controlRoom.set", {{"enabled", true}, {"source", "cue2"}});
	const auto settle = [&]
	{
		for (int i = 0; i < 10; ++i)
		{
			app.shell().step(std::chrono::milliseconds(0));
			app.call("engine.version"); // after the commands that the step sent
		}
	};
	settle();
	engine::Client watch(app.engine());
	app.keys().run("window.controlRoom", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().controlRoomWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().controlRoomWindow();
	const auto shown = [&](const std::string& selector)
	{
		for (const Json& option : test::selectOptions(app, selector, window))
			if (option.at("selected") == true)
				return option.at("text").get<std::string>();
		return std::string();
	};
	const std::string source = field("room", 0, "source");
	const std::string phones = field("phones", 1, "source");
	REQUIRE(app.waitUntil([&] { return elements(app, window, "[room=cue1]").size() == 1; }));
	settle();
	CHECK(room(app).at("source") == "cue2");
	CHECK(shown(source) == "Cue Mix 2 (Missing)");
	CHECK(shown(phones) == "Singer");

	app.call("cue.remove", {{"slot", 1}});
	REQUIRE(app.waitUntil([&] { return elements(app, window, "[room=cue1]").empty(); }));
	settle();
	CHECK(room(app).at("source") == "cue2");
	CHECK(room(app).at("phones")[0].at("source") == "cue1");
	CHECK(shown(phones) == "Cue Mix 1 (Missing)");
	CHECK(!test::waitForEvent(watch, "controlRoom.changed", nullptr, std::chrono::milliseconds(0)));

	// The user's choice still goes through, and the missing one leaves the list with it.
	click(app, window, source);
	app.ui().key(window, "Up");
	click(app, window, source);
	REQUIRE(app.waitUntil([&] { return room(app).at("source") == "mix"; }));
	settle();
	CHECK(test::selectOptions(app, source, window).size() == 1);
	CHECK(room(app).at("phones")[0].at("source") == "cue1");
}

TEST_CASE("the Control Room window sets the click, the listen mode and the momentary talkback", "[ui]")
{
	test::UiApp app({1000, 680});
	app.call("audio.setDevice",
		{{"blockSize", 128}, {"inputChannels", 2}, {"outputChannels", 8}, {"captureSeconds", 1},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
	app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "audio"}}).at("channel").at("id").get<uint64_t>();
	// Panned hard right, so the signal meter has to show the loudest channel, not the left one.
	app.call("channel.set", {{"channel", track}, {"monitor", true}, {"pan", 1.0}});
	app.call("controlRoom.addChannel", {{"type", "monitor"}, {"ports", {"Output 3", "Output 4"}}});
	app.call("controlRoom.addChannel", {{"type", "talkback"}, {"ports", {"Input 1"}}});
	app.call("controlRoom.addChannel", {{"type", "phones"}, {"ports", {"Output 7", "Output 8"}}});
	app.call("cue.add", {{"name", "Singer"}, {"ports", {"Output 5", "Output 6"}}});

	app.keys().run("window.controlRoom", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().controlRoomWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().controlRoomWindow();
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "#control-room-enable").empty(); }));
	click(app, window, "#control-room-enable");
	REQUIRE(app.waitUntil([&] { return room(app).at("enabled") == true; }));
	REQUIRE(app.waitUntil([&] { return elements(app, window, field("room", 0, "on"))[0].at("visible") == true; }));

	// The click's switch, level and pan of the control room channel, the phones and a cue channel.
	click(app, window, field("room", 0, "click"));
	REQUIRE(app.waitUntil([&] { return room(app).at("click") == true; }));
	CHECK(app.waitUntil([&] { return checked(app, window, field("room", 0, "click")); }));
	enter(app, window, field("room", 0, "clickLevel"), "-6");
	REQUIRE(app.waitUntil([&] { return room(app).at("clickLevel") == -6.0; }));
	enter(app, window, field("room", 0, "clickPan"), "0.5");
	REQUIRE(app.waitUntil([&] { return room(app).at("clickPan") == 0.5; }));
	click(app, window, field("phones", 1, "click"));
	REQUIRE(app.waitUntil([&] { return room(app).at("phones")[0].at("click") == true; }));
	enter(app, window, field("cue", 1, "clickLevel"), "-3");
	REQUIRE(app.waitUntil([&] { return room(app).at("cues").at("1").at("clickLevel") == -3.0; }));

	// The listen mode: PFL instead of AFL.
	CHECK(room(app).at("listenMode") == "afl");
	choose(app, window, field("room", 0, "listenMode"), 1);
	REQUIRE(app.waitUntil([&] { return room(app).at("listenMode") == "pfl"; }));

	// The Talk button: held (ui.talkHold 0, so any press counts as a hold), the talkback is momentary.
	app.call("settings.set", {{"key", "ui.talkHold"}, {"value", 0.0}});
	app.ui().press(window, {field("room", 0, "talk"), 0, std::nullopt}, ui::MouseButton::Left);
	REQUIRE(app.waitUntil([&] { return room(app).at("talk") == true; }));
	app.ui().release(window, {field("room", 0, "talk"), 0, std::nullopt}, ui::MouseButton::Left);
	CHECK(app.waitUntil([&] { return room(app).at("talk") == false; }));

	// A click latches it on, another click off.
	app.call("settings.set", {{"key", "ui.talkHold"}, {"value", 60.0}});
	click(app, window, field("room", 0, "talk"));
	REQUIRE(app.waitUntil([&] { return room(app).at("talk") == true; }));
	click(app, window, field("room", 0, "talk"));
	CHECK(app.waitUntil([&] { return room(app).at("talk") == false; }));

	// Letting go beside the button still ends the press: the body takes the mouse up.
	app.call("settings.set", {{"key", "ui.talkHold"}, {"value", 0.0}});
	app.ui().press(window, {field("room", 0, "talk"), 0, std::nullopt}, ui::MouseButton::Left);
	REQUIRE(app.waitUntil([&] { return room(app).at("talk") == true; }));
	app.ui().release(window, {field("room", 0, "dimCues"), 0, std::nullopt}, ui::MouseButton::Left);
	CHECK(app.waitUntil([&] { return room(app).at("talk") == false; }));

	// Enter or Space on the focused Talk button switches the talkback as a click does. The click below also
	// focuses the button; the keys then switch it on their own.
	app.call("settings.set", {{"key", "ui.talkHold"}, {"value", 60.0}});
	click(app, window, field("room", 0, "talk"));
	REQUIRE(app.waitUntil([&] { return room(app).at("talk") == true; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, field("room", 0, "talk"));
			return found.size() == 1 && found[0].at("pseudoClasses").dump().find("focus") != std::string::npos;
		}));
	app.ui().key(window, "Return");
	CHECK(app.waitUntil([&] { return room(app).at("talk") == false; }));
	app.ui().key(window, "Space");
	CHECK(app.waitUntil([&] { return room(app).at("talk") == true; }));

	// A click whose hold crosses a full second still latches: the hold is measured in fractions of a second, where
	// counting whole seconds would make it a hold of a whole one. The key test left the talkback on, so switch it off
	// first: the press below has to latch it on.
	click(app, window, field("room", 0, "talk"));
	REQUIRE(app.waitUntil([&] { return room(app).at("talk") == false; }));
	app.call("settings.set", {{"key", "ui.talkHold"}, {"value", 1.0}});
	{
		auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
		REQUIRE(clock != nullptr);
		clock->freeze(true);
		const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
		const double elapsed = Rml::GetSystemInterface()->GetElapsedTime();
		const double fraction = elapsed - std::floor(elapsed);
		double toQuarter = 0.75 - fraction; // the clock's fraction to 0.75, so the hold crosses a full second
		if (toQuarter < 0.0)
			toQuarter += 1.0;
		clock->advance(toQuarter);
		app.ui().press(window, {field("room", 0, "talk"), 0, std::nullopt}, ui::MouseButton::Left);
		REQUIRE(app.waitUntil([&] { return room(app).at("talk") == true; }));
		clock->advance(0.5); // past the full second, but held for half a one
		app.ui().release(window, {field("room", 0, "talk"), 0, std::nullopt}, ui::MouseButton::Left);
		CHECK(app.waitUntil([&] { return room(app).at("talk") == true; })); // latched, not momentary
		app.call("settings.set", {{"key", "ui.talkHold"}, {"value", 60.0}});
		click(app, window, field("room", 0, "talk"));
		CHECK(app.waitUntil([&] { return room(app).at("talk") == false; }));
	}

	// The signal meter and the source indicators come with controlRoom.meters while the device runs. The track is
	// panned hard right, so the meter shows the loudest channel, not the left one.
	app.call("audio.start");
	app.call("transport.play");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "[room-meter]");
			return found.size() == 1 && found[0].at("attributes").value("value", "-60") != "-60";
		}));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, window, "[room-indicator]");
			return found.size() >= 3 && found[0].at("classes").dump().find("lit") != std::string::npos;
		}));
	app.call("transport.stop");
	app.call("audio.stop");
}
namespace
{
	// The channel's cue sends as project.get shows them.
	Json sendsOf(test::UiApp& app, uint64_t channel)
	{
		const Json project = app.call("project.get");
		for (const Json& item : project.at("channels"))
			if (item.at("id") == channel)
				return item.at("cueSends");
		FAIL("no channel " << channel);
	}

	bool hasClass(test::UiApp& app, const std::optional<ui::WindowId>& window, const std::string& selector,
		const std::string& name)
	{
		const Json found = elements(app, window, selector);
		return found.size() == 1 && found[0].value("classes", Json::array()).dump().find(name) != std::string::npos;
	}

	// Opens the cue channel's context menu on a right click, and its submenu of one cue or of all of them.
	void openCueMenu(test::UiApp& app, ui::WindowId window, int slot, bool all)
	{
		app.ui().click(
			window, {"[room=cue" + std::to_string(slot) + "]", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil(
			[&] { return !elements(app, window, "#cue-menu-" + std::to_string(slot) + ".open").empty(); }));
		const std::string own = "#cue-" + std::to_string(slot) + (all ? "-all" : "-own");
		app.ui().move(window, {own, 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json menu = elements(app, window, own + " > menu");
				return menu.size() == 1 && menu[0].at("visible") == true;
			}));
	}

	// Opens a cue channel's own submenu of the Functions menu's Control Room Cue Channels (p. 462).
	void openMixerCue(test::UiApp& app, ui::WindowId window, int slot)
	{
		click(app, window, "#mixer-functions");
		REQUIRE(app.waitUntil([&] { return !elements(app, window, "#mixer-functions-menu.open").empty(); }));
		app.ui().move(window, {"#mixer-cue-channels", 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json menu = elements(app, window, "#mixer-cue-channels > menu");
				return menu.size() == 1 && menu[0].at("visible") == true;
			}));
		const std::string cue = "#mixer-cue-" + std::to_string(slot);
		app.ui().move(window, {cue, 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil(
			[&]
			{
				const Json menu = elements(app, window, cue + " > menu");
				return menu.size() == 1 && menu[0].at("visible") == true;
			}));
	}
}

TEST_CASE("the Control Room window's cue mix context menu applies its functions to the selected channels", "[ui]")
{
	test::UiApp app({1100, 700});
	app.appUi().showProject();
	const Json track = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}});
	const uint64_t channel = track.at("channel").at("id").get<uint64_t>();
	app.call("cue.add", {{"name", "Singer"}}); // slot 1
	app.call("cue.add", {{"name", "Bass"}});   // slot 2
	app.call("channel.set",
		{{"channel", channel}, {"volume", -10.0}, {"pan", -0.5},
			{"cueSends", {{{"cue", 1}, {"on", true}, {"level", -6.0}}, {{"cue", 2}, {"on", true}, {"level", -3.0}}}}});

	// Select the channel in a mixer window, as the context menu's functions work on the selected channels.
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const ui::WindowId mixer = app.appUi().mixerWindow(1);
	const std::string strip = ".mixer-channel[channel=" + std::to_string(channel) + "]";
	REQUIRE(app.waitUntil([&] { return !elements(app, mixer, strip + " .mixer-channel-name").empty(); }));
	click(app, mixer, strip + " .mixer-channel-name");
	REQUIRE(app.waitUntil([&] { return hasClass(app, mixer, strip, "selected"); }));

	app.keys().run("window.controlRoom", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().controlRoomWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().controlRoomWindow();
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "#control-room-enable").empty(); }));
	click(app, window, "#control-room-enable");
	REQUIRE(app.waitUntil([&] { return room(app).at("enabled") == true; }));
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "[room=cue1]").empty(); }));

	// Deactivate Cue Sends for this cue only.
	openCueMenu(app, window, 1, false);
	click(app, window, "#cue-menu-1 menuitem[cue-action=deactivate][cue-all=false]");
	REQUIRE(app.waitUntil([&] { return sendsOf(app, channel)[0].at("on") == false; }));
	CHECK(sendsOf(app, channel)[1].at("on") == true);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return sendsOf(app, channel)[0].at("on") == true; }));

	// Use Current Mix Levels copies the fader and makes the send pre-fader; Use Current Pan Settings the pan.
	openCueMenu(app, window, 1, false);
	click(app, window, "#cue-menu-1 menuitem[cue-action=useMixLevels][cue-all=false]");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json sends = sendsOf(app, channel);
			return sends[0].at("level") == -10.0 && sends[0].at("preFader") == true;
		}));
	CHECK(sendsOf(app, channel)[1].at("level") == -3.0); // only this cue
	openCueMenu(app, window, 1, false);
	click(app, window, "#cue-menu-1 menuitem[cue-action=usePanSettings][cue-all=false]");
	REQUIRE(app.waitUntil([&] { return sendsOf(app, channel)[0].at("pan") == -0.5; }));
	app.call("history.undo");
	app.call("history.undo");

	// All Cues applies to every cue mix: Reset Cue Sends switches them off, at 0 dB, after the fader.
	openCueMenu(app, window, 1, true);
	click(app, window, "#cue-menu-1 menuitem[cue-action=reset][cue-all=true]");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json sends = sendsOf(app, channel);
			return sends[0].at("on") == false && sends[1].at("on") == false && sends[0].at("level") == 0.0 &&
				sends[0].at("preFader") == false;
		}));
	app.call("history.undo");

	// Change Cue Sends Levels asks for a level and Relative Mode in the cue value dialog (pp. 531-532): relative
	// moves the existing levels by it. OK confirms the dialog, Escape cancels it.
	openCueMenu(app, window, 1, false);
	click(app, window, "#cue-menu-1 menuitem[cue-action=changeLevels][cue-all=false]");
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "#cue-value-dialog").empty(); }));
	// Relative Mode belongs to Change Cue Sends Levels: the row is shown, not hidden by cue-value.rml.
	CHECK(app.waitUntil(
		[&]
		{
			const Json row = elements(app, window, "#cue-value-relative-row");
			return row.size() == 1 && row[0].at("visible") == true;
		}));
	click(app, window, "#cue-value-relative");
	enter(app, window, "#cue-value-field", "-3"); // its Enter confirms the dialog, as OK does
	REQUIRE(app.waitUntil([&] { return sendsOf(app, channel)[0].at("level") == -9.0; }));
	CHECK(sendsOf(app, channel)[1].at("level") == -3.0);
	CHECK(app.waitUntil([&] { return elements(app, window, "#cue-value-dialog").empty(); }));
	// Escape cancels the dialog: the sends stay as they are.
	openCueMenu(app, window, 1, false);
	click(app, window, "#cue-menu-1 menuitem[cue-action=changeLevels][cue-all=false]");
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "#cue-value-dialog").empty(); }));
	click(app, window, "#cue-value-field", 2);
	app.ui().key(window, "Mod+A");
	app.ui().text(window, "0");
	app.ui().key(window, "Escape");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(app.waitUntil([&] { return elements(app, window, "#cue-value-dialog").empty(); }));
	CHECK(sendsOf(app, channel)[0].at("level") == -9.0);
}

TEST_CASE("the mixer's Functions menu switches the control room's cue channels", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const Json track = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}});
	const uint64_t channel = track.at("channel").at("id").get<uint64_t>();
	app.call("cue.add", {{"name", "Singer"}});

	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const ui::WindowId window = app.appUi().mixerWindow(1);
	const std::string strip = ".mixer-channel[channel=" + std::to_string(channel) + "]";
	REQUIRE(app.waitUntil([&] { return !elements(app, window, strip + " .mixer-channel-name").empty(); }));
	click(app, window, strip + " .mixer-channel-name");
	REQUIRE(app.waitUntil([&] { return hasClass(app, window, strip, "selected"); }));

	// The Functions menu's Control Room Cue Channels (p. 462): the cue channel's on, then its level in the cue
	// value dialog, which Enter confirms too.
	openMixerCue(app, window, 1);
	CHECK(room(app).at("cues").at("1").at("on") == true);
	click(app, window, "#mixer-cue-1 > menu menuitem[cue-on=\"1\"]");
	REQUIRE(app.waitUntil([&] { return room(app).at("cues").at("1").at("on") == false; }));
	openMixerCue(app, window, 1);
	click(app, window, "#mixer-cue-1 > menu menuitem[cue-level=\"1\"]");
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "#cue-value-dialog").empty(); }));
	// No Relative Mode for a cue channel's level: cue-value.rml hides the row.
	CHECK(app.waitUntil(
		[&]
		{
			const Json row = elements(app, window, "#cue-value-relative-row");
			return row.size() == 1 && row[0].at("visible") == false;
		}));
	enter(app, window, "#cue-value-field", "-6"); // its Enter confirms the dialog, as OK does
	REQUIRE(app.waitUntil([&] { return room(app).at("cues").at("1").at("level") == -6.0; }));
	CHECK(app.waitUntil([&] { return elements(app, window, "#cue-value-dialog").empty(); }));
	openMixerCue(app, window, 1);
	click(app, window, "#mixer-cue-1 > menu menuitem[cue-level=\"1\"]");
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "#cue-value-dialog").empty(); }));
	click(app, window, "#cue-value-cancel"); // Cancel closes the dialog without sending
	CHECK(app.waitUntil([&] { return elements(app, window, "#cue-value-dialog").empty(); }));
	CHECK(room(app).at("cues").at("1").at("level") == -6.0);

	// Click Pan... sets the cue channel's click pan, the only pan p. 524 gives a cue channel, read back from
	// controlRoom.get.
	openMixerCue(app, window, 1);
	click(app, window, "#mixer-cue-1 > menu menuitem[cue-click-pan=\"1\"]");
	REQUIRE(app.waitUntil([&] { return !elements(app, window, "#cue-value-dialog").empty(); }));
	// No Relative Mode for the click pan either: cue-value.rml hides the row.
	CHECK(app.waitUntil(
		[&]
		{
			const Json row = elements(app, window, "#cue-value-relative-row");
			return row.size() == 1 && row[0].at("visible") == false;
		}));
	enter(app, window, "#cue-value-field", "0.5");
	REQUIRE(app.waitUntil([&] { return room(app).at("cues").at("1").at("clickPan") == 0.5; }));
	CHECK(app.waitUntil([&] { return elements(app, window, "#cue-value-dialog").empty(); }));
	CHECK(!room(app).at("cues").at("1").contains("pan")); // a cue channel has no pan of its own
}

TEST_CASE(
	"the Control Room panel in the right zone sets the control room's channels and the main mix's speakers", "[ui]")
{
	test::UiApp app({1000, 680});
	app.call("audio.setDevice", {{"outputChannels", 8}});
	app.appUi().showProject();
	app.call("controlRoom.addChannel", {{"type", "monitor"}, {"format", "stereo"}});
	app.call("controlRoom.addChannel", {{"type", "phones"}});
	app.call("cue.add", {{"name", "Singer"}});
	app.call("controlRoom.set", {{"enabled", true}});
	const auto main = std::nullopt;
	const auto isDisabled = [&](const std::string& selector)
	{
		const Json found = elements(app, main, selector);
		return found.size() == 1 && found[0].at("attributes").contains("disabled");
	};
	const auto shows = [&](const std::string& selector, double value)
	{
		const Json found = elements(app, main, selector);
		return found.size() == 1 && std::stod(found[0].at("attributes").value("value", std::string("0"))) == value;
	};
	// The panel is a tab of the project window's right zone, which the key command shows (p. 520).
	app.keys().run("window.controlRoomPanel", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !elements(app, main, "#control-room-panel").empty(); }));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json zone = elements(app, main, "#right-zone");
			return zone.size() == 1 && zone[0].at("visible") == true;
		}));
	REQUIRE(app.waitUntil([&] { return elements(app, main, "[room=cue1]").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return elements(app, main, "[room=speakers]").size() == 1; }));

	// The project's main mix is stereo, so its speakers show and the switches for the speakers it lacks are disabled
	// (p. 524).
	REQUIRE(app.waitUntil([&] { return elements(app, main, "[room=speakers] [speaker=\"L\"]").size() == 1; }));
	CHECK(elements(app, main, "[room=speakers] [speaker=\"R\"]").size() == 1);
	CHECK(elements(app, main, "[room=speakers] [speaker=\"C\"]").empty());
	CHECK(isDisabled(field("room", 0, "soloSurround")));
	CHECK(isDisabled(field("room", 0, "soloLfe")));
	CHECK(!isDisabled(field("room", 0, "soloLeftRight")));
	// A 5.1 main mix shows its speakers and enables every switch.
	const Json bus = app.call("bus.add", {{"direction", "output"}, {"name", "Surround"}, {"format", "5.1"}}).at("bus");
	app.call("bus.set", {{"bus", bus.at("id")}, {"mainMix", true}});
	REQUIRE(app.waitUntil([&] { return elements(app, main, "[room=speakers] [speaker=\"LFE\"]").size() == 1; }));
	CHECK(elements(app, main, "[room=speakers] [speaker=\"Ls\"]").size() == 1);
	CHECK(elements(app, main, "[room=speakers] [speaker=\"Rs\"]").size() == 1);
	CHECK(!isDisabled(field("room", 0, "soloSurround")));
	CHECK(!isDisabled(field("room", 0, "soloLfe")));
	click(app, main, field("room", 0, "soloFront"));
	REQUIRE(app.waitUntil([&] { return room(app).at("soloFront") == true; }));
	CHECK(app.waitUntil([&] { return checked(app, app.main().id(), field("room", 0, "soloFront")); }));

	// The control room channel's switches, its source, its level and its monitor.
	const bool on = room(app).at("on").get<bool>();
	click(app, main, field("room", 0, "on"));
	REQUIRE(app.waitUntil([&] { return room(app).at("on") == !on; }));
	click(app, main, field("room", 0, "dim"));
	REQUIRE(app.waitUntil([&] { return room(app).at("dim") == true; }));
	click(app, main, field("room", 0, "click"));
	REQUIRE(app.waitUntil([&] { return room(app).at("click") == true; }));
	choose(app, main, field("room", 0, "source"), 1);
	REQUIRE(app.waitUntil([&] { return room(app).at("source") == "cue1"; }));
	enter(app, app.main().id(), field("room", 0, "level"), "-6");
	REQUIRE(app.waitUntil([&] { return room(app).at("level") == -6.0; }));
	// Letting go of a level field saves it (p. 527).
	CHECK(app.waitUntil(
		[&]
		{
			const Json saved = app.call("settings.get", {{"key", "audio.controlRoom"}}).at("value");
			return saved.at("level") == -6.0;
		}));

	// The phones and the cue channel have their switches, their sources and their levels too (pp. 526-528).
	const bool phonesOn = room(app).at("phones")[0].at("on").get<bool>();
	click(app, main, field("phones", 1, "on"));
	REQUIRE(app.waitUntil([&] { return room(app).at("phones")[0].at("on") == !phonesOn; }));
	enter(app, app.main().id(), field("cue", 1, "level"), "-9");
	REQUIRE(app.waitUntil([&] { return room(app).at("cues").at("1").at("level") == -9.0; }));
	REQUIRE(app.waitUntil([&] { return shows(field("cue", 1, "level"), -9.0); }));
	// A cue channel takes the talkback and the metronome's click (p. 524).
	const bool talkback = room(app).at("cues").at("1").at("talkback").get<bool>();
	click(app, main, field("cue", 1, "talkback"));
	REQUIRE(app.waitUntil([&] { return room(app).at("cues").at("1").at("talkback") == !talkback; }));
	const bool clickOn = room(app).at("cues").at("1").at("click").get<bool>();
	click(app, main, field("cue", 1, "click"));
	REQUIRE(app.waitUntil([&] { return room(app).at("cues").at("1").at("click") == !clickOn; }));

	// Another client's change shows, and a cue mix that goes takes its section with it.
	app.call("controlRoom.set", {{"listen", true}});
	CHECK(app.waitUntil([&] { return checked(app, app.main().id(), field("room", 0, "listen")); }));
	app.call("cue.remove", {{"slot", 1}});
	CHECK(app.waitUntil([&] { return elements(app, main, "[room=cue1]").empty(); }));

	// Disabled, the panel offers to enable the control room, which its button does.
	app.call("controlRoom.set", {{"enabled", false}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json off = elements(app, main, "#room-panel-off");
			return off.size() == 1 && off[0].at("visible") == true;
		}));
	click(app, main, "#room-panel-enable");
	REQUIRE(app.waitUntil([&] { return room(app).at("enabled") == true; }));
	CHECK(app.waitUntil(
		[&]
		{
			const Json off = elements(app, main, "#room-panel-off");
			return off.size() == 1 && off[0].at("visible") == false;
		}));
}

TEST_CASE("the Control Room panel reads the project only as its cue mixes and main mix change", "[ui]")
{
	// Every step of a level drag and every setting that changes arrive with the control room itself, in
	// controlRoom.changed's data, so the panel reads no project for them (#191).
	test::UiApp app({1000, 680});
	app.call("audio.setDevice", {{"outputChannels", 8}});
	app.appUi().showProject();
	app.call("controlRoom.addChannel", {{"type", "monitor"}, {"format", "stereo"}});
	app.call("cue.add", {{"name", "Singer"}});
	app.call("controlRoom.set", {{"enabled", true}});
	const auto main = std::nullopt;
	app.keys().run("window.controlRoomPanel", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, main, "[room=cue1]").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return elements(app, main, "[room=speakers] [speaker=\"L\"]").size() == 1; }));

	ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil([&] { return binding.waiting("project.get") == 0; }));
	size_t reads = 0;
	const ui::Subscription counted = binding.onResult("project.get", [&](const engine::Result&) { ++reads; });
	for (const char* level : {"-3", "-6", "-9"})
	{
		enter(app, app.main().id(), field("room", 0, "level"), level);
		REQUIRE(app.waitUntil([&] { return room(app).at("level") == std::stod(level); }));
	}
	app.call("controlRoom.set", {{"dim", true}});
	REQUIRE(app.waitUntil([&] { return checked(app, app.main().id(), field("room", 0, "dim")); }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(reads == 0);

	// A cue mix that comes changes the panel's sections: the panel reads the project then, as the views share reads.
	app.call("cue.add", {{"name", "Second"}});
	REQUIRE(app.waitUntil([&] { return elements(app, main, "[room=cue2]").size() == 1; }));
	CHECK(reads >= 1);
}

TEST_CASE("opening the Control Room panel sends nothing to the control room", "[ui]")
{
	// A list reports its value once more in the next update, which nobody chose: the panel sends no change for it and
	// saves no setting, as the Control Room window guards against (control-room.rml, #191).
	test::UiApp app({1000, 680});
	app.call("audio.setDevice", {{"outputChannels", 8}});
	app.appUi().showProject();
	app.call("controlRoom.addChannel", {{"type", "monitor"}, {"format", "stereo"}});
	app.call("controlRoom.addChannel", {{"type", "phones"}});
	app.call("controlRoom.addChannel", {{"type", "external"}, {"name", "Tape"}});
	app.call("cue.add", {{"name", "Singer"}});
	app.call("cue.add", {{"name", "Drummer"}});
	app.call("controlRoom.set", {{"enabled", true}});
	const Json saved = app.call("settings.get", {{"key", "audio.controlRoom"}}).at("value");
	ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil([&] { return binding.waiting("controlRoom.get") == 0; }));
	size_t sent = 0;
	const ui::Subscription set = binding.onResult("controlRoom.set", [&](const engine::Result&) { ++sent; });
	const ui::Subscription channel = binding.onResult("controlRoom.setChannel", [&](const engine::Result&) { ++sent; });
	app.keys().run("window.controlRoomPanel", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "[room=cue2]").size() == 1; }));
	for (int step = 0; step < 3; ++step)
		app.shell().step(std::chrono::milliseconds(0));
	CHECK(sent == 0);

	// A section rebuilt, as a cue mix that comes rebuilds it, sends nothing either.
	app.call("cue.add", {{"name", "Third"}});
	REQUIRE(app.waitUntil([&] { return elements(app, std::nullopt, "[room=cue3]").size() == 1; }));
	for (int step = 0; step < 3; ++step)
		app.shell().step(std::chrono::milliseconds(0));
	CHECK(sent == 0);
	CHECK(app.call("settings.get", {{"key", "audio.controlRoom"}}).at("value") == saved);
}

TEST_CASE("the Control Room panel sets the click, the reference level and the listen settings", "[ui]")
{
	test::UiApp app({1000, 680});
	app.call("audio.setDevice", {{"outputChannels", 8}});
	app.appUi().showProject();
	app.call("controlRoom.addChannel", {{"type", "monitor"}, {"format", "stereo"}});
	app.call("controlRoom.addChannel", {{"type", "phones"}});
	app.call("cue.add", {{"name", "Singer"}});
	app.call("controlRoom.set", {{"enabled", true}});
	const auto main = std::nullopt;
	const auto shows = [&](const std::string& selector, double value)
	{
		const Json found = elements(app, main, selector);
		return found.size() == 1 && std::stod(found[0].at("attributes").value("value", std::string("0"))) == value;
	};
	const auto setting = [&](const std::string& key) { return app.call("settings.get", {{"key", key}}).at("value"); };
	app.keys().run("window.controlRoomPanel", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, main, "[room=cue1]").size() == 1; }));

	// The control room channel's click has its level and pan, and the section the dim volume and the reference level
	// (p. 527).
	enter(app, app.main().id(), field("room", 0, "clickLevel"), "-6");
	REQUIRE(app.waitUntil([&] { return room(app).at("clickLevel") == -6.0; }));
	enter(app, app.main().id(), field("room", 0, "clickPan"), "0.5");
	REQUIRE(app.waitUntil([&] { return room(app).at("clickPan") == 0.5; }));
	enter(app, app.main().id(), field("room", 0, "dimLevel"), "-40");
	REQUIRE(app.waitUntil([&] { return room(app).at("dimLevel") == -40.0; }));
	// A level steps by half a dB and a pan finely, so that a turn of the wheel or an arrow key shows in the field,
	// which shows one decimal (p. 527).
	const auto step = [&](const std::string& selector)
	{ return std::stod(elements(app, main, selector).at(0).at("attributes").value("step", std::string("0"))); };
	CHECK(step(field("room", 0, "dimLevel")) == 0.5);
	CHECK(step(field("room", 0, "clickPan")) == 0.05);
	app.ui().wheel(main, {field("room", 0, "dimLevel"), 0, std::nullopt}, 0, -1);
	REQUIRE(app.waitUntil([&] { return room(app).at("dimLevel") == -39.5; }));
	app.ui().wheel(main, {field("room", 0, "clickPan"), 0, std::nullopt}, 0, -1);
	REQUIRE(app.waitUntil([&] { return std::abs(room(app).at("clickPan").get<double>() - 0.55) < 0.001; }));
	enter(app, app.main().id(), field("room", 0, "referenceLevel"), "-18");
	REQUIRE(app.waitUntil([&] { return room(app).at("referenceLevel") == -18.0; }));
	// Use Reference Level switches the reference level on, and the level follows it while it is on (p. 527).
	const auto refSwitch = field("room", 0, "reference");
	click(app, main, refSwitch);
	REQUIRE(app.waitUntil([&] { return room(app).at("level") == -18.0; }));
	CHECK(app.waitUntil([&] { return shows(field("room", 0, "level"), -18.0); }));
	CHECK(app.waitUntil([&] { return checked(app, app.main().id(), refSwitch); }));
	enter(app, app.main().id(), field("room", 0, "referenceLevel"), "-21");
	REQUIRE(app.waitUntil([&] { return room(app).at("level") == -21.0; }));
	CHECK(app.waitUntil([&] { return shows(field("room", 0, "level"), -21.0); }));
	// Switched off, the level stays where the reference level left it.
	click(app, main, refSwitch);
	REQUIRE(app.waitUntil([&] { return room(app).at("reference") == false; }));
	CHECK(app.waitUntil([&] { return !checked(app, app.main().id(), refSwitch); }));
	CHECK(app.waitUntil([&] { return room(app).at("level") == -21.0; }));

	// The control room channel's and the phones' level Ctrl-click sets to the reference level, which showMarkup sets
	// rather than the markup, as it changes during a drag (pp. 526-527).
	const auto defaultValue = [&](const std::string& selector)
	{ return std::stod(elements(app, main, selector).at(0).at("attributes").value("default", std::string("0"))); };
	app.call("controlRoom.set", {{"referenceLevel", -12}});
	REQUIRE(app.waitUntil([&] { return defaultValue(field("room", 0, "level")) == -12.0; }));
	CHECK(defaultValue(field("phones", 1, "level")) == -12.0);
	CHECK(defaultValue(field("room", 0, "dimLevel")) == -30.0); // a dim keeps its own default

	// A drag of the reference level goes on over its steps and saves the last value when it ends: the level fields'
	// defaults follow the reference level, and building the markup again for each step would replace the dragged
	// field, whose gestureend never came then (p. 527).
	const std::string reference = field("room", 0, "referenceLevel");
	const auto centre = [&](const std::string& selector)
	{
		const Json box = elements(app, main, selector).at(0).at("box");
		return ui::Point{box.at("x").get<int>() + (box.at("width").get<int>() / 2),
			box.at("y").get<int>() + (box.at("height").get<int>() / 2)};
	};
	const auto near = [&](const std::string& selector, double value)
	{
		const Json found = elements(app, main, selector);
		return found.size() == 1 &&
			std::abs(std::stod(found[0].at("attributes").value("value", std::string("0"))) - value) < 0.01;
	};
	const double start = room(app).at("referenceLevel").get<double>();
	app.ui().press(main, {reference, 0, std::nullopt}, ui::MouseButton::Left);
	const ui::Point at = centre(reference);
	app.ui().move(main, {"", 0, ui::Point{at.x, at.y - 12}});
	REQUIRE(app.waitUntil([&] { return room(app).at("referenceLevel") != start; }));
	const double first = room(app).at("referenceLevel").get<double>();
	// The panel has taken the step, and with it the new default of the two levels, before the drag goes on.
	REQUIRE(app.waitUntil([&] { return std::abs(defaultValue(field("room", 0, "level")) - first) < 0.01; }));
	CHECK(elements(app, main, reference).size() == 1); // the field stayed, so the drag goes on
	app.ui().move(main, {"", 0, ui::Point{at.x, at.y - 24}});
	REQUIRE(app.waitUntil([&] { return room(app).at("referenceLevel") != first; }));
	const double last = room(app).at("referenceLevel").get<double>();
	CHECK(elements(app, main, reference).size() == 1);
	app.ui().release(main, {"", 0, ui::Point{at.x, at.y - 24}}, ui::MouseButton::Left);
	CHECK(app.waitUntil([&] { return near(reference, last); }));
	CHECK(app.waitUntil([&] { return room(app).at("referenceLevel") == last; }));
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json saved = app.call("settings.get", {{"key", "audio.controlRoom"}}).at("value");
			return saved.at("referenceLevel") == last;
		}));

	// The AFL/PFL listen mode and the listen bus's level and dim, which are the user's settings (pp. 527-528).
	choose(app, main, field("room", 0, "listenMode"), 1);
	REQUIRE(app.waitUntil([&] { return room(app).at("listenMode") == "pfl"; }));
	enter(app, app.main().id(), field("setting", 0, "audio.listenLevel"), "-12");
	REQUIRE(app.waitUntil([&] { return setting("audio.listenLevel") == -12.0; }));
	enter(app, app.main().id(), field("setting", 0, "audio.listenDim"), "-40");
	REQUIRE(app.waitUntil([&] { return setting("audio.listenDim") == -40.0; }));

	// A pan and the click of the phones and of the cue channel, and the cue channel's talkback level (p. 524).
	enter(app, app.main().id(), field("phones", 1, "clickLevel"), "-9");
	REQUIRE(app.waitUntil([&] { return room(app).at("phones")[0].at("clickLevel") == -9.0; }));
	enter(app, app.main().id(), field("cue", 1, "clickPan"), "-0.5");
	REQUIRE(app.waitUntil([&] { return room(app).at("cues").at("1").at("clickPan") == -0.5; }));
	enter(app, app.main().id(), field("cue", 1, "talkbackLevel"), "-15");
	REQUIRE(app.waitUntil([&] { return room(app).at("cues").at("1").at("talkbackLevel") == -15.0; }));

	// Another client's changes show, of the control room and of the settings it doesn't keep.
	app.call("controlRoom.set", {{"clickLevel", -3}, {"listenMode", "afl"}});
	REQUIRE(app.waitUntil([&] { return shows(field("room", 0, "clickLevel"), -3.0); }));
	CHECK(app.waitUntil(
		[&] { return test::selectedOption(app, field("room", 0, "listenMode")) == "AFL (after fader and pan)"; }));
	app.call("settings.set", {{"key", "audio.listenLevel"}, {"value", -6}});
	REQUIRE(app.waitUntil([&] { return shows(field("setting", 0, "audio.listenLevel"), -6.0); }));
}

TEST_CASE("the Control Room panel shows the talkback, the external inputs and the monitor's downmix presets", "[ui]")
{
	test::UiApp app({1000, 680});
	app.call("audio.setDevice", {{"outputChannels", 8}});
	app.appUi().showProject();
	app.call("controlRoom.addChannel", {{"type", "monitor"}, {"format", "stereo"}});
	app.call("controlRoom.addChannel", {{"type", "talkback"}, {"name", "Booth"}});
	app.call("controlRoom.addChannel", {{"type", "external"}, {"name", "Tape"}});
	app.call("cue.add", {{"name", "Singer"}});
	app.call("controlRoom.set", {{"enabled", true}});
	const auto main = std::nullopt;
	app.keys().run("window.controlRoomPanel", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return elements(app, main, "[room=talkback]").size() == 1; }));
	REQUIRE(app.waitUntil([&] { return elements(app, main, "[room=gain-external1]").size() == 1; }));

	// The talkback: its Talk switch, its dimming of the cue channels and the level it turns the others down to
	// (pp. 522, 528). The panel's Talk is a plain switch, so it names a tooltip of its own, not the window's, which
	// says that holding the button is momentary.
	const Json talk = elements(app, main, field("room", 0, "talk"));
	REQUIRE(talk.size() == 1);
	CHECK(talk[0].at("attributes").value("title", std::string()) == "Activate Talkback");
	click(app, main, field("room", 0, "talk"));
	REQUIRE(app.waitUntil([&] { return room(app).at("talk") == true; }));
	CHECK(app.waitUntil([&] { return checked(app, app.main().id(), field("room", 0, "talk")); }));
	click(app, main, field("room", 0, "dimCues"));
	REQUIRE(app.waitUntil([&] { return room(app).at("dimCues") == true; }));
	enter(app, app.main().id(), field("room", 0, "talkDim"), "-30");
	REQUIRE(app.waitUntil([&] { return room(app).at("talkDim") == -30.0; }));

	// The talkback channel's and the external input's input gain and phase (pp. 529-530).
	enter(app, app.main().id(), field("talkback", 1, "gain"), "6");
	REQUIRE(app.waitUntil([&] { return room(app).at("talkbacks")[0].at("gain") == 6.0; }));
	click(app, main, field("talkback", 1, "phase"));
	REQUIRE(app.waitUntil([&] { return room(app).at("talkbacks")[0].at("phase") == true; }));
	enter(app, app.main().id(), field("external", 1, "gain"), "-6");
	REQUIRE(app.waitUntil([&] { return room(app).at("externals")[0].at("gain") == -6.0; }));
	click(app, main, field("external", 1, "phase"));
	REQUIRE(app.waitUntil([&] { return room(app).at("externals")[0].at("phase") == true; }));
	CHECK(app.waitUntil([&] { return checked(app, app.main().id(), field("external", 1, "phase")); }));

	// The selected monitor's downmix presets: the panel lists them, selects one, and follows the monitor's presets
	// (pp. 527-528).
	const std::string presets = field("monitor", 1, "downmixPreset");
	REQUIRE(app.waitUntil([&] { return test::selectOptions(app, presets).size() == 1; }));
	app.call("controlRoom.addDownmixPreset", {{"number", 1}});
	REQUIRE(app.waitUntil([&] { return test::selectOptions(app, presets).size() == 2; }));
	CHECK(app.waitUntil([&] { return test::selectedOption(app, presets) == "Downmix 2"; }));
	click(app, main, presets);
	app.ui().key(main, "Up");
	click(app, main, presets);
	REQUIRE(app.waitUntil([&] { return room(app).at("monitors")[0].at("downmixPreset") == 1; }));
	CHECK(app.waitUntil([&] { return test::selectedOption(app, presets) == "Downmix 1"; }));
	// A preset removed, as another client removes one, leaves the one that stays.
	app.call("controlRoom.removeDownmixPreset", {{"number", 1}, {"preset", 1}});
	REQUIRE(app.waitUntil([&] { return test::selectOptions(app, presets).size() == 1; }));
	CHECK(app.waitUntil([&] { return test::selectedOption(app, presets) == "Downmix 1"; }));
}
