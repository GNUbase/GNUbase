// SPDX-License-Identifier: GPL-3.0-or-later
#include "uiapp.h"

#include "ui/automation.h"
#include "ui/docking.h"

#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <string>

using namespace gnubase;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		return app.ui().dom(window, selector, 0).at("elements");
	}

	Json element(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		const Json found = elements(app, selector, window);
		REQUIRE(found.size() == 1);
		return found[0];
	}

	void click(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	}

	bool checked(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		return element(app, selector, window).at("attributes").contains("checked");
	}

	std::string value(test::UiApp& app, const std::string& selector)
	{
		return element(app, selector).at("attributes").value("value", std::string());
	}

	void type(test::UiApp& app, const std::string& selector, const std::string& text)
	{
		click(app, selector);
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
	}

	void open(test::UiApp& app)
	{
		app.keys().run("window.metronomeSetup", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return elements(app, "#metronome-setup").size() == 1; }));
	}

	bool closed(test::UiApp& app)
	{
		return app.waitUntil([&app] { return elements(app, "#metronome-setup").empty(); });
	}
}

TEST_CASE("the count-in switches in the transport bar and panel follow the metronome settings", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.65F);
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "transportBar", true);
	app.call("metronome.set", {{"countIn", {{"enabled", true}, {"bars", 3}}}});
	REQUIRE(app.waitUntil([&app] { return elements(app, "#count-in").size() == 1; }));
	REQUIRE(app.waitUntil([&app] { return checked(app, "#count-in"); }));
	click(app, "#count-in");
	REQUIRE(app.waitUntil([&app] { return app.call("metronome.get").at("countIn").at("enabled") == false; }));
	CHECK(app.call("metronome.get").at("countIn").at("bars") == 3);
	app.ui().key(std::nullopt, "F2");
	REQUIRE(app.appUi().transportPanel() != nullptr);
	const ui::WindowId panel = app.appUi().transportPanel()->id();
	REQUIRE(app.waitUntil([&app, panel] { return !checked(app, "#count-in", panel); }));
	click(app, "#count-in", panel);
	REQUIRE(app.waitUntil([&app] { return checked(app, "#count-in"); }));
	CHECK(app.call("transport.get").at("metronome") == false);
	app.call("project.new");
	REQUIRE(app.waitUntil([&app, panel] { return !checked(app, "#count-in") && !checked(app, "#count-in", panel); }));
	click(app, "#metronome-setup-button", panel);
	REQUIRE(app.waitUntil([&app, panel] { return elements(app, "#metronome-setup", panel).size() == 1; }));
}

TEST_CASE("metronome setup changes the general settings and keeps the click sounds and patterns", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.85F);
	app.appUi().showProject();
	const Json bus = app.call("bus.add", {{"direction", "output"}, {"name", "Click"}, {"format", "stereo"}}).at("bus");
	app.call("metronome.setPattern", {{"numerator", 4}, {"denominator", 4}, {"accents", {1, 0, 3}}});
	const Json before = app.call("metronome.get");
	const Json history = app.call("history.get");
	open(app);
	CHECK(checked(app, "#click-audio"));
	CHECK(!checked(app, "#click-midi"));
	CHECK(value(app, "#count-in-bars") == "1");
	click(app, "#click-active");
	click(app, "#click-audio");
	click(app, "#click-midi");
	click(app, "#click-playing");
	click(app, "#click-recording");
	click(app, "#click-count-in");
	type(app, "#count-in-bars", "3");
	click(app, "#count-in-custom");
	type(app, "#count-in-numerator", "7");
	type(app, "#count-in-denominator", "8");
	click(app, "#click-output-" + bus.at("id").dump());
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	const Json after = app.call("metronome.get");
	CHECK(after.at("audio").at("enabled") == false);
	CHECK(after.at("audio").at("outputs") == Json::array({bus.at("id")}));
	CHECK(after.at("midi").at("enabled") == true);
	CHECK(after.at("whilePlaying") == false);
	CHECK(after.at("whileRecording") == false);
	CHECK(after.at("countIn") ==
		Json({{"enabled", true}, {"bars", 3}, {"signature", "custom"},
			{"customSignature", {{"numerator", 7}, {"denominator", 8}}}}));
	CHECK(after.at("patterns") == before.at("patterns"));
	CHECK(after.at("audio").at("beeps") == before.at("audio").at("beeps"));
	CHECK(app.call("transport.get").at("metronome") == true);
	CHECK(app.call("history.get") == history);
	open(app);
	CHECK(value(app, "#count-in-bars") == "3");
	CHECK(checked(app, "#count-in-custom"));
	click(app, "#count-in-project");
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	CHECK(app.call("metronome.get").at("countIn").at("signature") == "project");
}

TEST_CASE("metronome setup cancels changes and reports invalid count-ins without applying them", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.85F);
	app.appUi().showProject();
	const Json before = app.call("metronome.get");
	open(app);
	click(app, "#click-active");
	click(app, "#click-playing");
	type(app, "#count-in-bars", "0");
	click(app, "#metronome-ok");
	REQUIRE(app.waitUntil([&app] { return !element(app, "#metronome-message").value("text", "").empty(); }));
	CHECK(app.call("metronome.get") == before);
	CHECK(app.call("transport.get").at("metronome") == false);
	type(app, "#count-in-bars", "16");
	click(app, "#count-in-custom");
	type(app, "#count-in-denominator", "3");
	click(app, "#metronome-ok");
	CHECK(app.call("metronome.get") == before);
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
	open(app);
	CHECK(value(app, "#count-in-bars") == "1");
	click(app, "#metronome-cancel");
	REQUIRE(closed(app));
}

TEST_CASE("metronome setup preserves untouched remote edits and closes when the project changes", "[ui]")
{
	test::UiApp app({1024, 700});
	app.setDpRatio(0.85F);
	app.appUi().showProject();
	const Json bus =
		app.call("bus.add", {{"direction", "output"}, {"name", "Click & Cue"}, {"format", "stereo"}}).at("bus");
	app.call("metronome.set", {{"audio", {{"outputs", {bus.at("id")}}}}});
	click(app, "#menu-bar button[menu=transport-menu]");
	click(app, "#transport-menu > menuitem[command=\"window.metronomeSetup\"]");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#metronome-setup").size() == 1; }));
	CHECK(checked(app, "#click-output-" + bus.at("id").dump()));
	// Bringing the open dialog forward keeps its edits.
	type(app, "#count-in-bars", "16");
	open(app);
	CHECK(value(app, "#count-in-bars") == "16");
	CHECK(elements(app, "#metronome-setup").size() == 1);
	app.call("metronome.set",
		{{"whilePlaying", false}, {"audio", {{"level", -12}}},
			{"countIn", {{"enabled", true}, {"signature", "project"}}}});
	app.call("metronome.setPattern", {{"numerator", 3}, {"denominator", 4}, {"accents", {1, 0, 4}}});
	const Json remote = app.call("metronome.get");
	click(app, "#click-output-" + bus.at("id").dump());
	click(app, "#metronome-ok");
	REQUIRE(closed(app));
	Json expected = remote;
	expected["audio"]["outputs"] = Json::array();
	expected["countIn"]["bars"] = 16;
	CHECK(app.call("metronome.get") == expected);
	open(app);
	app.call("project.new");
	REQUIRE(closed(app));
}
