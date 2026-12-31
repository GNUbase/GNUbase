// SPDX-License-Identifier: GPL-3.0-or-later
// A plugin that failed in its host process is offered for reloading in the project window (#65), through the engine
// API only.
#include "engine/plugins/hostmanager.h"
#include "plugin/remote/proxy.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

using namespace gnubase;
using namespace std::chrono_literals;

namespace
{
	engine::Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	void click(test::UiApp& app, const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(0ms);
	}
}

TEST_CASE("a failed plugin's notice reloads it and reports it again", "[ui]")
{
	test::UiApp app;
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	std::unique_ptr<plugin::remote::RemotePlugin> remote =
		app.engine().pluginHosts().create({"test:gain", "", "GNUbase"});
	REQUIRE(remote->init());
	REQUIRE(app.engine().pluginHosts().kill(remote->host()->processId()));

	// The notice offers the reload, and names the plugin.
	REQUIRE(app.waitUntil([&] { return elements(app, "#plugin-failed-dialog").size() == 1; }));
	CHECK(elements(app, "#plugin-failed-message").at(0).at("text").get<std::string>().find("Test Gain") !=
		std::string::npos);
	REQUIRE(elements(app, "#plugin-failed-reload").size() == 1);
	CHECK(elements(app, "#plugin-failed-reload").at(0).at("attributes").value("help", "") ==
		"Loads the plug-ins again with the state each last saved.");
	CHECK(elements(app, "#plugin-failed-dismiss").at(0).at("attributes").value("help", "") ==
		"Leaves the plug-ins off and closes the message.");
	click(app, "#plugin-failed-reload");

	// The plugin runs again in a new host process, the notice goes away, and the engine keeps running.
	REQUIRE(app.waitUntil([&] { return remote->failure() == plugin::remote::Failure::None; }));
	REQUIRE(app.waitUntil([&] { return elements(app, "#plugin-failed-dialog").empty(); }));
	CHECK(app.call("engine.version").is_object());
}

TEST_CASE("a failed reload's error stays in the plugin notice", "[ui]")
{
	test::UiApp app;
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	std::unique_ptr<plugin::remote::RemotePlugin> remote =
		app.engine().pluginHosts().create({"test:gain", "", "GNUbase"});
	REQUIRE(remote->init());
	REQUIRE(app.engine().pluginHosts().kill(remote->host()->processId()));
	REQUIRE(app.waitUntil([&] { return elements(app, "#plugin-failed-dialog").size() == 1; }));

	// No new host process can start, so the reload fails: the notice stays open and shows why.
	app.engine().pluginHosts().setExecutable(std::filesystem::path("no-such-pluginhost"));
	click(app, "#plugin-failed-reload");
	REQUIRE(app.waitUntil(
		[&]
		{
			const engine::Json dialog = elements(app, "#plugin-failed-dialog");
			if (dialog.empty())
				return false;
			const engine::Json message = elements(app, "#plugin-failed-message");
			return !message.empty() &&
				message.at(0).at("text").get<std::string>().find("couldn't be reloaded") != std::string::npos;
		}));
	CHECK(remote->failure() != plugin::remote::Failure::None);
	CHECK(app.call("engine.version").is_object());
}

TEST_CASE("the plugin notice drops a plugin that is gone when it is reloaded", "[ui]")
{
	test::UiApp app;
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	std::unique_ptr<plugin::remote::RemotePlugin> remote =
		app.engine().pluginHosts().create({"test:gain", "", "GNUbase"});
	REQUIRE(remote->init());
	REQUIRE(app.engine().pluginHosts().kill(remote->host()->processId()));
	REQUIRE(app.waitUntil([&] { return elements(app, "#plugin-failed-dialog").size() == 1; }));

	// Its owner destroys the plugin, as a crashed extension's editor does (#185): nothing is left to reload.
	remote = nullptr;
	click(app, "#plugin-failed-reload");
	REQUIRE(app.waitUntil([&] { return elements(app, "#plugin-failed-dialog").empty(); }));
	CHECK(app.call("engine.version").is_object());
}

TEST_CASE("the plugin notice reloads every failed plugin of a crashed process at once", "[ui]")
{
	test::UiApp app;
	app.engine().pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	std::unique_ptr<plugin::remote::RemotePlugin> gain =
		app.engine().pluginHosts().create({"test:gain", "", "GNUbase"});
	REQUIRE(gain->init());
	std::unique_ptr<plugin::remote::RemotePlugin> synth =
		app.engine().pluginHosts().create({"test:synth", "", "GNUbase"});
	REQUIRE(synth->init());
	REQUIRE(app.engine().pluginHosts().hosts().size() == 1); // the same vendor: the same process
	REQUIRE(app.engine().pluginHosts().kill(gain->host()->processId()));

	// Both failures collect in the one notice.
	REQUIRE(app.waitUntil(
		[&]
		{
			const engine::Json message = elements(app, "#plugin-failed-message");
			if (message.empty())
				return false;
			const std::string text = message.at(0).at("text").get<std::string>();
			return text.find("Test Gain") != std::string::npos && text.find("Test Synth") != std::string::npos;
		}));
	click(app, "#plugin-failed-reload");

	// Reload reloads both, and the notice goes away once they run.
	REQUIRE(app.waitUntil(
		[&]
		{
			return gain->failure() == plugin::remote::Failure::None &&
				synth->failure() == plugin::remote::Failure::None;
		}));
	REQUIRE(app.waitUntil([&] { return elements(app, "#plugin-failed-dialog").empty(); }));
	CHECK(app.call("engine.version").is_object());
}
