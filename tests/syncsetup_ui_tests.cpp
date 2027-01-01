// SPDX-License-Identifier: GPL-3.0-or-later
// The Project Synchronization Setup dialog, the transport bar's external sync and the MMC Master Panel (#197,
// docs/features/sync.md, reference manual pp. 1507-1514), driven as MCP's UI tools drive them.
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "ui/automation.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using Json = nlohmann::json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	Json element(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		INFO(selector);
		REQUIRE(found.size() == 1);
		return found[0];
	}

	bool has(test::UiApp& app, const std::string& selector, const std::string& attribute)
	{
		return element(app, selector).value("attributes", Json::object()).contains(attribute);
	}

	void click(test::UiApp& app, const std::string& selector, const std::vector<std::string>& modifiers = {})
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
	}

	Json sync(test::UiApp& app)
	{
		return app.call("sync.get");
	}

	// Chooses an option of a drop-down list that is at its first one.
	void choose(test::UiApp& app, const std::string& selector, const std::string& value)
	{
		click(app, selector);
		const Json options = element(app, selector).at("options");
		for (size_t i = 0; i < options.size() && options[i].at("value") != value; ++i)
			app.ui().key(std::nullopt, "Down");
		app.ui().key(std::nullopt, "Enter");
	}

	void type(test::UiApp& app, const std::string& selector, const std::string& text)
	{
		click(app, selector);
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
	}

	// A MIDI backend with the loopbacks "Tape" and "Synth".
	std::vector<std::unique_ptr<midi::Backend>> loopbacks(midi::DummyBackend*& backend)
	{
		auto dummy = std::make_unique<midi::DummyBackend>();
		dummy->addLoopback("Tape");
		dummy->addLoopback("Synth");
		backend = dummy.get();
		std::vector<std::unique_ptr<midi::Backend>> midi;
		midi.push_back(std::move(dummy));
		return midi;
	}
}

TEST_CASE("the Project Synchronization Setup dialog sets the sources and destinations", "[ui]")
{
	midi::DummyBackend* backend = nullptr;
	test::UiApp app({1024, 700}, loopbacks(backend));
	app.keys().run("window.syncSetup", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return elements(app, "#sync-setup").size() == 1; }));
	CHECK(has(app, "#sync-internal", "checked"));
	CHECK(has(app, "#sync-lock", "disabled")); // only for MIDI timecode

	click(app, "#sync-mtc");
	REQUIRE(app.waitUntil([&app] { return sync(app).at("sources").at("timecode") == "mtc"; }));
	CHECK(!has(app, "#sync-lock", "disabled"));
	click(app, "#sync-external");
	click(app, "#sync-detect");
	click(app, "#sync-lock");
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "5");
	click(app, "#sync-drop-out"); // the number counts when its field is left
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "1000"); // more than the 100 that go: refused
	click(app, "#sync-inhibit");
	const Json sources = sync(app).at("sources");
	CHECK(sources.at("externalSync") == true);
	CHECK(sources.at("detectFrameRateChanges") == true);
	CHECK(sources.at("lockFrames") == 5);
	CHECK(sources.at("dropOutFrames") == 10);
	CHECK(element(app, "#sync-drop-out").at("attributes").at("value") == "10");
	CHECK(!element(app, "#sync-message").value("text", std::string()).empty());

	click(app, "#sync-input"); // opens at All MIDI Inputs; the inputs follow in order
	const Json options = element(app, "#sync-input").at("options");
	for (size_t i = 0; i < options.size() && options[i].at("value") != "dummy/in/Tape"; ++i)
		app.ui().key(std::nullopt, "Down");
	app.ui().key(std::nullopt, "Enter");
	REQUIRE(app.waitUntil([&app] { return sync(app).at("sources").at("mtcInput") == "dummy/in/Tape"; }));

	click(app, "#sync-destinations-tab");
	click(app, "#sync-midiClock-ports input[port=\"dummy/out/Synth\"]");
	click(app, "#sync-mtc-ports input[port=\"dummy/out/Tape\"]");
	click(app, "#sync-mtc-ports input[port=\"dummy/out/Synth\"]");
	click(app, "#sync-mtc-ports input[port=\"dummy/out/Tape\"]");
	click(app, "#sync-in-stop");
	click(app, "#sync-follows-position");
	click(app, "#sync-follows-time");
	CHECK(sync(app).at("midiClock") ==
		Json{{"ports", {"dummy/out/Synth"}}, {"alwaysSendStart", false}, {"sendInStop", true},
			{"followsProjectPosition", false}});
	CHECK(sync(app).at("mtc") == Json{{"ports", {"dummy/out/Synth"}}, {"followsProjectTime", false}});
	click(app, "#sync-midiClock-ports input[port=\"dummy/out/Synth\"]");
	CHECK(sync(app).at("midiClock").at("ports").empty());

	click(app, "#sync-start-stop");
	CHECK(app.call("transport.get").at("playing") == true);
	click(app, "#sync-start-stop");
	CHECK(app.call("transport.get").at("playing") == false);
	click(app, "#sync-close");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#sync-setup").empty(); }));

	// Opened again, it shows what is set.
	app.keys().run("window.syncSetup", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return elements(app, "#sync-setup").size() == 1; }));
	CHECK(has(app, "#sync-external", "checked"));
	CHECK(has(app, "#sync-mtc", "checked"));
	CHECK(element(app, "#sync-lock").at("attributes").at("value") == "5");
	CHECK(element(app, "#sync-input").at("attributes").at("value") == "dummy/in/Tape");
	CHECK(has(app, "#sync-mtc-ports input[port=\"dummy/out/Synth\"]", "checked"));
	CHECK(!has(app, "#sync-follows-position", "checked"));
	CHECK(!has(app, "#sync-follows-time", "checked"));
}

TEST_CASE("the Project Synchronization Setup dialog sets linear timecode and machine control", "[ui]")
{
	midi::DummyBackend* backend = nullptr;
	test::UiApp app({1024, 700}, loopbacks(backend));
	app.call("audio.setDevice");
	const Json ports = app.call("audio.ports").at("inputs");
	REQUIRE(ports.size() == 2);
	app.keys().run("window.syncSetup", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return elements(app, "#sync-setup").size() == 1; }));
	CHECK(has(app, "#sync-ltc-input", "disabled"));
	click(app, "#sync-ltc");
	REQUIRE(app.waitUntil([&app] { return sync(app).at("sources").at("timecode") == "ltc"; }));
	CHECK(!has(app, "#sync-ltc-input", "disabled"));
	CHECK(!has(app, "#sync-lock", "disabled"));
	CHECK(has(app, "#sync-input", "disabled")); // MIDI timecode's
	choose(app, "#sync-ltc-input", ports[1].at("name").get<std::string>());
	REQUIRE(app.waitUntil([&] { return sync(app).at("sources").at("ltcInput") == ports[1].at("name"); }));

	click(app, "#sync-machine-tab");
	CHECK(has(app, "#sync-mmc-slave-input", "disabled"));
	CHECK(element(app, "#sync-mmc-slave-id").at("attributes").at("value") == "127");
	CHECK(element(app, "#sync-mmc-master-id").at("attributes").at("value") == "All");
	click(app, "#sync-mmc-slave");
	REQUIRE(app.waitUntil([&app] { return sync(app).at("machineControlInput").at("active") == true; }));
	choose(app, "#sync-mmc-slave-input", "dummy/in/Tape");
	choose(app, "#sync-mmc-slave-output", "dummy/out/Tape");
	type(app, "#sync-mmc-slave-id", "5");
	click(app, "#sync-mmc-master");
	choose(app, "#sync-mmc-master-input", "dummy/in/Synth");
	choose(app, "#sync-mmc-master-output", "dummy/out/Synth");
	type(app, "#sync-mmc-master-id", "6");
	type(app, "#sync-mmc-tracks", "8");
	click(app, "#sync-mmc-master-id"); // a number counts when its field is left
	CHECK(sync(app).at("machineControlInput") ==
		Json{{"active", true}, {"input", "dummy/in/Tape"}, {"output", "dummy/out/Tape"}, {"deviceId", 5}});
	CHECK(sync(app).at("machineControl") ==
		Json{{"active", true}, {"input", "dummy/in/Synth"}, {"output", "dummy/out/Synth"}, {"deviceId", 6},
			{"tracks", 8}});
	type(app, "#sync-mmc-master-id", "all"); // no number: what was there
	click(app, "#sync-mmc-tracks");
	CHECK(element(app, "#sync-mmc-master-id").at("attributes").at("value") == "6");
	type(app, "#sync-mmc-master-id", "All");
	click(app, "#sync-mmc-tracks");
	CHECK(sync(app).at("machineControl").at("deviceId") == 127);
	CHECK(element(app, "#sync-message").value("text", std::string()).empty());
	click(app, "#sync-close");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#sync-setup").empty(); }));

	// Opened again, it shows what is set.
	app.keys().run("window.syncSetup", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return elements(app, "#sync-setup").size() == 1; }));
	CHECK(has(app, "#sync-ltc", "checked"));
	CHECK(element(app, "#sync-ltc-input").at("attributes").at("value") == ports[1].at("name"));
	CHECK(has(app, "#sync-mmc-slave", "checked"));
	CHECK(element(app, "#sync-mmc-slave-input").at("attributes").at("value") == "dummy/in/Tape");
	CHECK(element(app, "#sync-mmc-master-output").at("attributes").at("value") == "dummy/out/Synth");
	CHECK(element(app, "#sync-mmc-tracks").at("attributes").at("value") == "8");
	click(app, "#sync-machine-tab");
	click(app, "#sync-mmc-master-output");
	for (size_t i = 0; i < element(app, "#sync-mmc-master-output").at("options").size(); ++i)
		app.ui().key(std::nullopt, "Up"); // to the first one, Not Connected
	app.ui().key(std::nullopt, "Enter");
	CHECK(sync(app).at("machineControl").at("output") == "");
}

TEST_CASE("the MMC Master Panel arms a machine's tracks and controls its transport", "[ui]")
{
	midi::DummyBackend* backend = nullptr;
	test::UiApp app({1024, 700}, loopbacks(backend));
	app.appUi().showProject();
	std::mutex mutex;
	std::vector<std::vector<uint8_t>> sent;
	const std::unique_ptr<midi::Input> machine = backend->openInput("Tape",
		[&](const audio::MidiMessage& message, HostTime)
		{
			const std::scoped_lock lock(mutex);
			sent.emplace_back(message.bytes.begin(), message.bytes.begin() + message.size);
		});
	const auto got = [&](const std::vector<uint8_t>& command)
	{
		std::vector<uint8_t> message{0xF0, 0x7F, 0x07, 0x06};
		message.insert(message.end(), command.begin(), command.end());
		message.push_back(0xF7);
		return app.waitUntil(
			[&]
			{
				const std::scoped_lock lock(mutex);
				return std::find(sent.begin(), sent.end(), message) != sent.end();
			});
	};
	CHECK(elements(app, "#studio-menu menuitem[command=\"window.mmcMaster\"]").size() == 1);
	app.keys().run("window.mmcMaster", Json::object(), app.main(), nullptr);
	const auto open = [&app]
	{ return app.appUi().mmcMasterWindow() != 0 && app.shell().find(app.appUi().mmcMasterWindow()) != nullptr; };
	REQUIRE(app.waitUntil(open));
	const ui::WindowId window = app.appUi().mmcMasterWindow();
	const auto all = [&](const std::string& selector) { return app.ui().dom(window, selector, 0).at("elements"); };
	const auto press = [&](const std::string& selector)
	{ app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {}); };
	const auto text = [&](const std::string& selector) { return all(selector).at(0).value("text", std::string()); };
	REQUIRE(app.waitUntil([&] { return all("#mmc-tracks button").size() == 8; })); // 4, A1, A2, TC and VD
	CHECK(text("#mmc-id") == "MMC - ID All");
	CHECK(text("#mmc-status") == "Offline");
	CHECK(text("#mmc-motion-state") == "--");
	CHECK(text("#mmc-record-state") == "--");
	CHECK(all("#mmc-transport button:disabled").size() == 5);
	press("#mmc-online"); // no output is named: refused, with the reason
	REQUIRE(app.waitUntil([&] { return !text("#mmc-message").empty(); }));
	CHECK(all("#mmc-online.checked").empty());

	app.call("sync.set",
		{{"machineControl",
			{{"input", "dummy/in/Synth"}, {"output", "dummy/out/Tape"}, {"deviceId", 7}, {"tracks", 6}}}});
	REQUIRE(app.waitUntil([&] { return all("#mmc-tracks button").size() == 10; }));
	CHECK(text("#mmc-id") == "MMC - ID 7");
	press("#mmc-arm-2");
	REQUIRE(app.waitUntil([&] { return all("#mmc-arm-2.checked").size() == 1; }));
	CHECK(got({0x40, 0x04, 0x4F, 0x02, 0x40, 0x00}));
	press("#mmc-arm-VD");
	REQUIRE(app.waitUntil([&] { return all("#mmc-arm-VD.checked").size() == 1; }));
	CHECK(got({0x40, 0x04, 0x4F, 0x02, 0x41, 0x00}));
	press("#mmc-arm-2");
	REQUIRE(app.waitUntil([&] { return all("#mmc-arm-2.checked").empty(); }));
	CHECK(app.call("sync.machine").at("armed") == Json{"VD"});
	CHECK(text("#mmc-message").empty());

	press("#mmc-online");
	REQUIRE(app.waitUntil([&] { return all("#mmc-online.checked").size() == 1; }));
	CHECK(all("#mmc-transport button:disabled").empty());
	for (const auto& [button, command] : {std::pair{"#mmc-play", 0x02}, std::pair{"#mmc-stop", 0x01},
			 std::pair{"#mmc-forward", 0x04}, std::pair{"#mmc-rewind", 0x05}, std::pair{"#mmc-record", 0x06}})
	{
		INFO(button);
		press(button);
		CHECK(got({static_cast<uint8_t>(command)}));
	}

	// The machine answers the polls with its timecode; it keeps answering, as it would, until the panel shows it.
	app.call("audio.setDevice", {{"blockSize", 512}});
	app.call("audio.start");
	const std::unique_ptr<midi::Output> tape = backend->openOutput("Synth");
	CHECK(app.waitUntil(
		[&]
		{
			audio::MidiMessage message;
			message.size = 11; // its timecode alone: motion state and record status unknown
			message.bytes = {0xF0, 0x7F, 0x07, 0x07, 0x01, 0x21, 0x02, 0x03, 0x04, 0x00, 0xF7};
			tape->send(message, hostTime() - 1000000000);
			return text("#mmc-time") == "01:02:03:04" && text("#mmc-status") == "Connected";
		}));
	CHECK(text("#mmc-motion-state") == "Unknown");
	CHECK(text("#mmc-record-state") == "Unknown");
	CHECK(app.waitUntil(
		[&]
		{
			audio::MidiMessage message;
			message.size = 19;
			message.bytes = {0xF0, 0x7F, 0x07, 0x07, 0x01, 0x21, 0x02, 0x03, 0x04, 0x00, 0x48, 0x03, 0x02, 0x7F, 0x11,
				0x4D, 0x01, 0x01, 0xF7};
			tape->send(message, hostTime() - 1000000000);
			return text("#mmc-motion-state") == "Playing" && text("#mmc-record-state") == "Recording";
		}));
	CHECK(app.waitUntil([&] { return text("#mmc-status") == "Offline"; })); // it answers no more
	CHECK(text("#mmc-motion-state") == "--");
	CHECK(text("#mmc-record-state") == "--");
	press("#mmc-online");
	REQUIRE(app.waitUntil([&] { return all("#mmc-transport button:disabled").size() == 5; }));
	app.keys().run("window.mmcMaster", Json::object(), app.main(), nullptr);
	CHECK(app.waitUntil([&] { return !open(); }));
}

TEST_CASE("the transport bar switches external sync and shows when playback locks to the timecode", "[ui]")
{
	midi::DummyBackend* backend = nullptr;
	test::UiApp app({1920, 700}, loopbacks(backend));
	app.call("sync.set", {{"sources", {{"timecode", "mtc"}, {"mtcInput", "dummy/in/Tape"}, {"dropOutFrames", 100}}}});
	app.setDpRatio(0.75F);
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", true);
	app.appUi().docking().setSectionHidden("project", "transport", "externalSync", false);
	// It keeps the sections after it, such as this one, shown also in a small window.
	app.appUi().docking().setSectionHidden("project", "transport", "rightDivider", false);
	app.shell().step(std::chrono::milliseconds(0));
	const auto status = [&app](const std::string& text)
	{
		return app.waitUntil(
			[&] { return element(app, "#transport-bar #sync-status").value("text", std::string()) == text; });
	};
	CHECK(status(""));
	click(app, "#transport-bar #external-sync");
	REQUIRE(app.waitUntil([&app] { return sync(app).at("sources").at("externalSync") == true; }));
	CHECK(has(app, "#transport-bar #external-sync", "checked"));
	CHECK(status("Waiting"));

	// Two frames from 00:00:10:00 at 25 fps on, long ago: at the next block's first frame.
	app.call("audio.setDevice", {{"blockSize", 512}});
	app.call("audio.start");
	const std::unique_ptr<midi::Output> tape = backend->openOutput("Tape");
	const auto send = [&tape]
	{
		for (const int data : {0x00, 0x10, 0x2A, 0x30, 0x40, 0x50, 0x60, 0x72, 0x02})
		{
			audio::MidiMessage message;
			message.size = 2;
			message.bytes = {0xF1, static_cast<uint8_t>(data), 0};
			tape->send(message, hostTime() - 1000000000);
		}
	};
	// It drops out after four seconds: a machine that didn't show the lock by then gets the timecode again.
	std::optional<HostTime> sent;
	CHECK(app.waitUntil(
		[&]
		{
			if (!sent || hostTime() - *sent > 6000000000)
			{
				send();
				sent = hostTime();
			}
			return element(app, "#transport-bar #sync-status").value("text", std::string()) == "Lock 25";
		}));
	CHECK(status("Waiting")); // the timecode dropped out

	// Ctrl-click opens the setup; the menu switches external sync off.
	click(app, "#transport-bar #external-sync", {"Ctrl"});
	REQUIRE(app.waitUntil([&app] { return elements(app, "#sync-setup").size() == 1; }));
	CHECK(sync(app).at("sources").at("externalSync") == true);
	click(app, "#sync-close");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#sync-setup").empty(); }));
	click(app, "#menu-bar button[menu=transport-menu]");
	CHECK(has(app, "#external-sync-toggle", "checked"));
	click(app, "#external-sync-toggle");
	CHECK(status(""));
	CHECK(sync(app).at("sources").at("externalSync") == false);
}
