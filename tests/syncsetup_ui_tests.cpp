// SPDX-License-Identifier: GPL-3.0-or-later
// The Project Synchronization Setup dialog and the transport bar's external sync (#197, docs/features/sync.md,
// reference manual pp. 1507-1514), driven as MCP's UI tools drive them.
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "ui/automation.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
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
	CHECK(sync(app).at("midiClock") ==
		Json{{"ports", {"dummy/out/Synth"}}, {"alwaysSendStart", false}, {"sendInStop", true}});
	CHECK(sync(app).at("mtc") == Json{{"ports", {"dummy/out/Synth"}}});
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
