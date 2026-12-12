// SPDX-License-Identifier: GPL-3.0-or-later
// A plugin that failed in its host process is offered for reloading in the project window (#65), through the engine
// API only.
#include "engine/plugins/hostmanager.h"
#include "plugin/remote/proxy.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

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
	click(app, "#plugin-failed-reload");

	// The plugin runs again in a new host process, the notice goes away, and the engine keeps running.
	REQUIRE(app.waitUntil([&] { return remote->failure() == plugin::remote::Failure::None; }));
	REQUIRE(app.waitUntil([&] { return elements(app, "#plugin-failed-dialog").empty(); }));
	CHECK(app.call("engine.version").is_object());
}
