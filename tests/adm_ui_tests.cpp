// SPDX-License-Identifier: GPL-3.0-or-later
// The ADM authoring window in the app (#189, docs/features/object-audio.md, reference manual pp. 848-853), driven
// through the automation API as MCP's UI tools drive it.
#include "uiapp.h"

#include "engine/engine.h"
#include "ui/automation.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, std::optional<ui::WindowId> window, const std::string& selector)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	void click(test::UiApp& app, std::optional<ui::WindowId> window, const std::string& selector,
		const std::vector<std::string>& modifiers = {})
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	}
}

TEST_CASE("the ADM authoring window creates objects from the selected tracks and applies source track names", "[ui]")
{
	test::UiApp app({800, 500});
	app.appUi().showProject();
	const auto track = [&app](const std::string& name)
	{ return app.call("track.add", {{"type", "audio"}, {"name", name}}).at("track").at("id").get<uint64_t>(); };
	const uint64_t drums = track("Drums");
	const uint64_t bass = track("Bass");
	REQUIRE(app.waitUntil([&app] { return elements(app, std::nullopt, "#track-list listitem").size() == 2; }));
	click(app, std::nullopt, "#track-list listitem[value=\"" + std::to_string(drums) + "\"] .track-name");
	click(app, std::nullopt, "#track-list listitem[value=\"" + std::to_string(bass) + "\"] .track-name", {"ctrl"});

	CHECK(elements(app, std::nullopt, "#project-menu menuitem[command=\"window.admAuthoring\"]").size() == 1);
	app.keys().run("window.admAuthoring", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(
		[&app]
		{
			return app.appUi().admAuthoringWindow() != 0 &&
				app.shell().find(app.appUi().admAuthoringWindow()) != nullptr;
		}));
	const ui::WindowId window = app.appUi().admAuthoringWindow();
	REQUIRE(app.waitUntil([&app, window] { return elements(app, window, "#adm-rows").size() == 1; }));

	click(app, window, "#adm-functions");
	click(app, window, "#adm-create-from-tracks");
	REQUIRE(app.waitUntil([&app] { return app.call("adm.get").at("objects").size() == 2; }));
	Json objects = app.call("adm.get").at("objects");
	CHECK(objects.at(0).at("name") == "Drums");
	CHECK(objects.at(0).at("track") == drums);
	CHECK(objects.at(1).at("name") == "Bass");
	CHECK(objects.at(1).at("track") == bass);
	const uint64_t first = objects.at(0).at("id").get<uint64_t>();
	REQUIRE(app.waitUntil(
		[&app, window, first] { return elements(app, window, "#adm-obj-" + std::to_string(first)).size() == 1; }));

	app.call("track.set", {{"track", drums}, {"name", "Live Drums"}});
	REQUIRE(app.waitUntil(
		[&app, window, first]
		{
			return elements(app, window, "#adm-obj-" + std::to_string(first) + " .adm-track")
					   .at(0)
					   .at("options")
					   .at(1)
					   .at("text") == "Live Drums";
		}));
	click(app, window, "#adm-obj-" + std::to_string(first) + " .adm-kind");
	click(app, window, "#adm-functions");
	click(app, window, "#adm-apply-source-name");
	REQUIRE(app.waitUntil([&app] { return app.call("adm.get").at("objects").at(0).at("name") == "Live Drums"; }));

	app.keys().run("window.admAuthoring", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app, window] { return app.shell().find(window) == nullptr; }));
}
