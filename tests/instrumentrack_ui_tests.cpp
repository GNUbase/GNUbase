// SPDX-License-Identifier: GPL-3.0-or-later
#include "uiapp.h"

#include "ui/automation.h"
#include "ui/docking.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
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

	void click(test::UiApp& app, const std::string& selector, std::optional<ui::WindowId> window = std::nullopt)
	{
		app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	}

	void open(test::UiApp& app)
	{
		app.appUi().showProject();
		app.keys().run("window.instrumentRack", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-rack")[0].at("visible") == true; }));
	}

	std::string row(const Json& track)
	{
		return "#instrument-" + std::to_string(track.at("track").at("id").get<uint64_t>());
	}
}

TEST_CASE("the instrument rack follows track instruments and project history", "[ui]")
{
	test::UiApp app({900, 640});
	const Json synth =
		app.call("track.add", {{"type", "instrument"}, {"name", "Lead <one>"}, {"instrument", "testSynth"}});
	app.call("track.add", {{"type", "audio"}});
	app.call("track.add", {{"type", "midi"}, {"output", synth.at("channel").at("id")}});
	app.call("track.add", {{"type", "instrument"}}); // no instrument loaded
	open(app);
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").size() == 1; }));
	CHECK(elements(app, row(synth) + " .instrument-name")[0].at("text") == "Lead <one>");
	CHECK(elements(app, row(synth) + " .instrument-type")[0].at("text") == "Test synth");

	app.call("track.set", {{"track", synth.at("track").at("id")}, {"name", "Renamed"}});
	REQUIRE(app.waitUntil([&] { return elements(app, row(synth) + " .instrument-name")[0].at("text") == "Renamed"; }));
	app.call("channel.set", {{"channel", synth.at("channel").at("id")}, {"instrument", ""}});
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").empty(); }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").size() == 1; }));
	app.call("track.remove", {{"track", synth.at("track").at("id")}});
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").empty(); }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").size() == 1; }));
	app.call("project.new");
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").empty(); }));
	CHECK(elements(app, "#instrument-rack-empty")[0].at("visible") == true);
}

TEST_CASE("the instrument rack adds MIDI tracks routed to the chosen instrument", "[ui]")
{
	test::UiApp app({900, 640});
	app.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json synth = app.call("track.add", {{"type", "instrument"}, {"name", "Lead"}, {"instrument", "testSynth"}});
	open(app);
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry").size() == 2; }));
	click(app, row(synth) + " .instrument-add-midi");
	REQUIRE(app.waitUntil([&] { return app.call("project.get").at("tracks").size() == 3; }));
	const Json project = app.call("project.get");
	const Json& midi = project.at("tracks").back();
	CHECK(midi.at("type") == "midi");
	CHECK(midi.at("name") == "Lead");
	Json channel;
	for (const Json& each : project.at("channels"))
		if (each.at("id") == midi.at("channel"))
			channel = each;
	CHECK(channel.at("output") == synth.at("channel").at("id"));
	app.call("history.undo");
	CHECK(app.call("project.get").at("tracks").size() == 2);
	app.call("history.redo");
	CHECK(app.call("project.get").at("tracks").size() == 3);
}

TEST_CASE("the instruments window shares the rack and opens Add Track on the instrument page", "[ui]")
{
	test::UiApp app({900, 640});
	open(app);
	click(app, "button[menu=studio-menu]");
	click(app, "menuitem[command=window.instruments]");
	REQUIRE(app.waitUntil([&] { return app.appUi().docking().windowOf("instruments") != nullptr; }));
	const ui::WindowId window = app.appUi().docking().windowOf("instruments")->id();
	REQUIRE(app.waitUntil([&] { return elements(app, "#instrument-rack", window).size() == 1; }));
	click(app, "#instrument-add-track", window);
	REQUIRE(app.waitUntil(
		[&] { return elements(app, "#track-types", window)[0].at("attributes").at("value") == "instrument"; }));
	click(app, "#track-instrument", window);
	app.ui().key(window, "Down");
	click(app, "#track-instrument", window);
	click(app, "#add-track-confirm", window);
	REQUIRE(app.waitUntil([&] { return elements(app, ".instrument-entry", window).size() == 1; }));
	CHECK(app.call("project.get").at("tracks")[0].at("type") == "instrument");
	click(app, "#dock", window);
	REQUIRE(app.waitUntil([&] { return app.appUi().docking().windowOf("instruments") == nullptr; }));
	app.keys().run("window.instrumentRack", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, "#instrument-rack")[0].at("visible") == true &&
				elements(app, ".instrument-entry").size() == 1;
		}));
	click(app, "#instrument-add-track");
	REQUIRE(
		app.waitUntil([&] { return elements(app, "#track-types")[0].at("attributes").at("value") == "instrument"; }));
}
