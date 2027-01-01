// SPDX-License-Identifier: GPL-3.0-or-later
// The Deactivate All buttons of the mixer's toolbar and of the project window's toolbar for the own mute and solo of
// folders without a group channel (#2745, docs/features/folder-tracks.md, reference manual pp. 58, 221, 466), driven
// with ui::Automation as MCP's UI tools drive it.
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/keycommands.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

using namespace gnubase;
using engine::Json;

namespace
{
	using Window = std::optional<ui::WindowId>;

	bool lit(test::UiApp& app, Window window, const std::string& selector)
	{
		const Json found = app.ui().dom(window, selector, 0).at("elements");
		REQUIRE(found.size() == 1);
		const Json names = found.at(0).value("classes", Json::array());
		return std::find(names.begin(), names.end(), "checked") != names.end();
	}

	void click(test::UiApp& app, Window window, const std::string& selector)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	Json folder(test::UiApp& app, uint64_t id)
	{
		Json found;
		const Json project = app.call("project.get");
		for (const Json& track : project.at("tracks"))
			if (track.at("id") == id)
				found = track;
		REQUIRE(found.is_object());
		return found;
	}
}

TEST_CASE("the Deactivate All buttons light for a folder's own mute and solo and turn them off", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	// CI's monitors can be too narrow for every toolbar section, so only the state buttons are shown.
	ui::Docking& docking = app.appUi().docking();
	for (const std::string& section : docking.sections("project", "toolbar"))
		docking.setSectionHidden("project", "toolbar", section, section != "states");
	const uint64_t band =
		app.call("track.add", {{"type", "folder"}, {"name", "Band"}}).at("track").at("id").get<uint64_t>();
	app.call("track.add", {{"type", "audio"}, {"name", "Vocals"}, {"parent", band}});
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const Window mixer = app.appUi().mixerWindow(1);
	const auto project = [&](const char* state)
	{ return lit(app, std::nullopt, std::string("#toolbar button[deactivate=") + state + "]"); };
	const auto mixerButton = [&](const char* state)
	{ return lit(app, mixer, std::string(".mixer-toolbar button[deactivate=") + state + "]"); };
	CHECK_FALSE(project("mute"));
	CHECK_FALSE(mixerButton("solo"));

	// A folder's mute lights the mute buttons, its solo the solo buttons, in both toolbars, as the folder changes.
	app.call("track.set", {{"track", band}, {"mute", true}});
	REQUIRE(app.waitUntil([&] { return project("mute") && mixerButton("mute"); }));
	CHECK_FALSE(project("solo"));
	CHECK_FALSE(mixerButton("solo"));
	app.call("track.set", {{"track", band}, {"solo", true}});
	REQUIRE(app.waitUntil([&] { return project("solo") && mixerButton("solo"); }));
	app.call("track.set", {{"track", band}, {"mute", false}});
	REQUIRE(app.waitUntil([&] { return !project("mute") && !mixerButton("mute"); }));
	CHECK(project("solo"));

	// Undo and redo take them back and bring them again.
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return project("mute") && mixerButton("mute"); }));
	app.call("history.redo");
	REQUIRE(app.waitUntil([&] { return !project("mute") && !mixerButton("mute"); }));

	// A click on either toolbar's Deactivate All Solo turns the folder's solo off, and Mute its mute.
	click(app, std::nullopt, "#toolbar button[deactivate=solo]");
	REQUIRE(app.waitUntil([&] { return !project("solo") && !mixerButton("solo"); }));
	CHECK(folder(app, band).at("solo") == false);
	app.call("track.set", {{"track", band}, {"mute", true}, {"solo", true}});
	REQUIRE(app.waitUntil([&] { return mixerButton("mute") && mixerButton("solo"); }));
	click(app, mixer, ".mixer-toolbar button[deactivate=mute]");
	click(app, mixer, ".mixer-toolbar button[deactivate=solo]");
	REQUIRE(app.waitUntil(
		[&] { return !project("mute") && !project("solo") && !mixerButton("mute") && !mixerButton("solo"); }));
	CHECK(folder(app, band).at("mute") == false);
	CHECK(folder(app, band).at("solo") == false);
}
