// SPDX-License-Identifier: GPL-3.0-or-later
// Audio > Extensions (#185, docs/features/extensions.md) in the app's UI, driven with ui::Automation as MCP's UI tools
// drive it, with the ARA test plugin. tests/extensions_tests.cpp checks the commands themselves.
#include "engine/plugins/hostmanager.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

// CMake passes the full paths; the fallbacks only serve tools that compile this file on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif
#ifndef GNUBASE_TEST_PLUGINS_DIR
#define GNUBASE_TEST_PLUGINS_DIR "plugins"
#endif

using namespace gnubase;
using engine::Json;

TEST_CASE("Audio > Extensions gives the selected events an extension of their own and opens its editor", "[ui]")
{
	const test::TempDir dir;
	test::UiApp app({1000, 680});
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	app.engine().pluginHosts().setLaunchTimeout(std::chrono::seconds(60));
	ui::EventDisplay& display = app.appUi().showProject();
	const auto elements = [&](const std::string& selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements"); };
	const auto visible = [&](const std::string& selector)
	{
		const Json found = elements(selector);
		return !found.empty() && found.at(0).at("visible") == true;
	};
	const auto enabled = [&](const std::string& selector)
	{
		const Json found = elements(selector);
		return !found.empty() && !found.at(0).at("attributes").contains("disabled");
	};
	const auto click = [&](const std::string& selector)
	{
		INFO(selector);
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	// Clicks an item of the submenu.
	const auto choose = [&](const std::string& item)
	{
		const std::string selector = "#extensions-menu menuitem" + item;
		REQUIRE(app.waitUntil([&] { return enabled(selector); }));
		click("#menu-bar button[menu=audio-menu]");
		app.ui().move(std::nullopt, {"#extensions-submenu", 0, std::nullopt});
		REQUIRE(app.waitUntil([&] { return visible(selector); }));
		click(selector);
	};
	const auto processesOf = [&](uint64_t event)
	{
		const Json project = app.call("project.get");
		Json clip;
		for (const Json& each : project.at("audioEvents"))
			if (each.at("id") == event)
				clip = each.at("clip");
		for (const Json& each : project.at("clips"))
			if (each.at("id") == clip)
				return each.at("processes").size();
		FAIL("no clip");
	};
	const auto marked = [&](uint64_t event)
	{ return !elements(".part-mark.extension[part='" + std::to_string(event) + "']").empty(); };

	// Two events play one clip.
	test::Audio audio;
	audio.samples.assign(9600, 0.5F);
	test::writeWav(dir.path() / "take.wav", audio);
	const auto track = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const Json media = app.call("media.add", {{"path", (dir.path() / "take.wav").u8string()}}).at("media");
	const Json clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	std::vector<uint64_t> events;
	for (const int64_t position : {0, 48000})
		events.push_back(
			app.call("audioEvent.add",
				   {{"track", track}, {"clip", clip}, {"position", position}, {"offset", 0}, {"length", 9600}})
				.at("event")
				.at("id")
				.get<uint64_t>());
	REQUIRE(app.waitUntil([&] { return display.audioEventSpans().size() == 2; }));

	// The menu lists the plugins with ARA once a scan found them.
	CHECK(elements("#extensions-menu menuitem[extension]").empty());
	const std::filesystem::path plugins = std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "clap";
	app.call("plugins.scan",
		{{"paths",
			 Json::array(
				 {(plugins / "gnubase-test-ara.clap").u8string(), (plugins / "gnubase-test-gain.clap").u8string()})},
			{"timeout", 60000}});
	REQUIRE(app.waitUntil([&] { return elements("#extensions-menu menuitem[extension]").size() == 1; }));

	const auto steps = [&] { return app.call("history.get").at("steps").size(); };
	const size_t before = steps();
	display.select({events[0]});
	REQUIRE(app.waitUntil([&] { return !enabled("#extensions-menu menuitem[command='audio.removeExtension']"); }));
	choose("[extension]");
	// Its editor opens, in which the test plugin makes an edit at once: a second undo step.
	REQUIRE(app.waitUntil([&] { return steps() == before + 2; }));
	REQUIRE(app.waitUntil([&] { return marked(events[0]); }));
	CHECK(processesOf(events[0]) == 1);
	CHECK(processesOf(events[1]) == 0); // it keeps the clip as it was
	CHECK(!marked(events[1]));

	choose("[command='audio.removeExtension']");
	REQUIRE(app.waitUntil([&] { return !marked(events[0]); }));
	CHECK(processesOf(events[0]) == 0);

	// Both events, one after the other.
	const size_t removed = steps();
	display.select(events);
	choose("[extension]");
	REQUIRE(app.waitUntil([&] { return steps() == removed + 3; })); // and the edit in the first one's editor
	REQUIRE(app.waitUntil([&] { return marked(events[0]) && marked(events[1]); }));
	choose("[command='audio.makeExtensionPermanent']");
	REQUIRE(app.waitUntil([&] { return !marked(events[0]) && !marked(events[1]); }));
}
