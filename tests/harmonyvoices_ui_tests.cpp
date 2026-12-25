// SPDX-License-Identifier: GPL-3.0-or-later
// Audio > Generate Harmony Voices (#184, docs/features/harmony-voices.md) in the app's UI, driven with ui::Automation
// as MCP's UI tools drive them. tests/harmonyvoices_tests.cpp checks the command itself.
#include "testutils/heldjob.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/keycommands.h"
#include "ui/sampleeditor.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

namespace
{
	const std::string g_command = "audio.generateHarmonyVoices";

	struct Fixture
	{
		Fixture() : display(app.appUi().showProject())
		{
			track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
		}

		uint64_t addEvent(const std::string& name, float level, int64_t position)
		{
			test::Audio audio;
			for (int i = 0; i < 9600; ++i)
				audio.samples.push_back(
					level * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 220.0 * i / 48000.0)));
			const std::filesystem::path file = dir.path() / (name + ".wav");
			test::writeWav(file, audio);
			const Json media = app.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
			const Json clip = app.call("clip.add", {{"media", media}, {"name", name}}).at("clip").at("id");
			const auto id =
				app.call("audioEvent.add",
					   {{"track", track}, {"clip", clip}, {"position", position}, {"offset", 0}, {"length", 9600}})
					.at("event")
					.at("id")
					.get<uint64_t>();
			REQUIRE(app.waitUntil([&] { return display.audioEventSpans().count(id) != 0; }));
			return id;
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }
		std::string text(const std::string& selector) { return elements(selector).at(0).value("text", std::string()); }

		void click(const std::string& selector)
		{
			INFO(selector);
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void open()
		{
			REQUIRE(app.waitUntil([&] { return app.keys().canRun(g_command, app.main(), nullptr); }));
			app.keys().run(g_command, Json::object(), app.main(), nullptr);
			REQUIRE(app.waitUntil([&] { return !elements("#harmony-voices").empty(); }));
		}

		void waitClosed()
		{
			REQUIRE(app.waitUntil([&] { return elements("#harmony-voices").empty(); }));
		}

		size_t tracks() { return app.call("project.get").at("tracks").size(); }

		test::TempDir dir;
		test::UiApp app{{1000, 680}};
		ui::EventDisplay& display;
		Json track;
	};
}

TEST_CASE("Audio > Generate Harmony Voices makes the voices that its dialog asks for", "[ui]")
{
	Fixture f;
	const uint64_t event = f.addEvent("lead", 0.5F, 0);
	const uint64_t other = f.addEvent("other", 0.5F, 48000);
	f.display.select({event, other});
	REQUIRE(f.app.waitUntil([&] { return f.display.selection().size() == 2; }));
	CHECK(!f.app.keys().canRun(g_command, f.app.main(), nullptr)); // one event at a time
	f.display.select({event});

	f.click("#menu-bar button[menu=audio-menu]");
	const std::string item = "#audio-menu menuitem[command='" + g_command + "']";
	REQUIRE(f.app.waitUntil([&] { return f.elements(item).at(0).at("visible") == true; }));
	f.click(item);
	REQUIRE(f.app.waitUntil([&] { return !f.elements("#harmony-voices").empty(); }));
	f.click("#harmony-voices-count");
	f.app.ui().key(std::nullopt, "Up");
	f.app.ui().key(std::nullopt, "Up");
	f.click("#harmony-voices-count");
	f.click("#harmony-voices-open");
	f.click("#harmony-voices-ok");
	f.waitClosed();
	CHECK(f.tracks() == 3); // the original's and two voices
	const Json project = f.app.call("project.get");
	const Json voice = project.at("audioEvents").at(2);
	CHECK(voice.at("track") != f.track);
	REQUIRE(f.app.waitUntil([&] { return f.app.call("sampleEditor.get").at("event") == voice.at("id"); }));
	f.app.call("history.undo");
	CHECK(f.tracks() == 1);

	// The next time it shows the options last used.
	f.app.call("sampleEditor.close");
	f.display.select({event});
	f.open();
	CHECK(f.elements("#harmony-voices-count").at(0).at("attributes").at("value") == "2");
	CHECK(f.elements("#harmony-voices-open").at(0).at("attributes").contains("checked"));
	f.click("#harmony-voices-cancel");
	f.waitClosed();
	CHECK(f.tracks() == 1);
}

TEST_CASE("the harmony voices dialog tells why it failed, and Cancel stops its job", "[ui]")
{
	Fixture f;
	const uint64_t silent = f.addEvent("silence", 0.0F, 0);
	const uint64_t event = f.addEvent("lead", 0.5F, 48000);
	f.display.select({silent});
	f.open();
	f.click("#harmony-voices-ok");
	REQUIRE(f.app.waitUntil([&] { return f.text("#harmony-voices-message").find("monophonic") != std::string::npos; }));
	CHECK(!f.elements("#harmony-voices-ok").at(0).at("attributes").contains("disabled"));
	f.click("#harmony-voices-cancel");
	f.waitClosed();

	f.display.select({event});
	f.open();
	test::HeldJob held(f.app.engine(), "event.generateHarmonyVoices");
	f.click("#harmony-voices-ok");
	REQUIRE(f.app.waitUntil([&] { return held.held(); }));
	f.click("#harmony-voices-cancel");
	f.waitClosed();
	REQUIRE(held.release());
	const uint64_t job = held.job();
	REQUIRE(
		f.app.waitUntil([&] { return f.app.call("job.get", {{"job", job}}).at("job").at("state") == "cancelled"; }));
	CHECK(f.tracks() == 1);
}
