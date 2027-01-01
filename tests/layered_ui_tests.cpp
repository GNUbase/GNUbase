// SPDX-License-Identifier: GPL-3.0-or-later
// The inspector's Layered Instrument section (#1854, docs/features/layered-instruments.md), driven with ui::Automation
// as MCP's UI tools drive it.
#include "uiapp.h"

#include "engine/engine.h"
#include "ui/automation.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	bool shown(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		if (found.size() != 1)
			return false;
		const Json classes = found[0].value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "unavailable") == classes.end();
	}

	std::string value(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		return found.size() == 1 ? found[0].at("attributes").value("value", std::string()) : std::string();
	}

	void click(test::UiApp& app, const std::string& selector, const std::vector<std::string>& modifiers = {})
	{
		INFO(selector);
		REQUIRE(app.waitUntil([&] { return elements(app, selector).size() == 1; }));
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	}

	Json layered(test::UiApp& app)
	{
		return app.call("layered.list").at("layered");
	}
}

TEST_CASE("the inspector makes a layered instrument, edits its layers' filters, and adds and removes layers", "[ui]")
{
	test::UiApp app({1200, 900});
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	app.shell().step(std::chrono::milliseconds(0));
	const auto add = [&app](const char* type, const char* name)
	{ return app.call("track.add", {{"type", type}, {"name", name}}).at("track").at("id").get<uint64_t>(); };
	const auto row = [](uint64_t track)
	{ return "#track-list listitem[value=\"" + std::to_string(track) + "\"] .track-name"; };
	const std::string section = ".inspector [section=layers]";
	const uint64_t audio = add("audio", "Vox");
	const uint64_t keys = add("midi", "Keys");
	const uint64_t pad = add("instrument", "Pad");
	const uint64_t bass = add("instrument", "Bass");

	click(app, row(audio));
	REQUIRE(app.waitUntil([&] { return elements(app, section).size() == 1 && !shown(app, section); }));
	click(app, row(keys));
	click(app, row(pad), {"ctrl"});
	click(app, row(bass), {"ctrl"});
	REQUIRE(app.waitUntil([&] { return shown(app, section) && shown(app, section + " .inspector-layers-create"); }));
	CHECK(!shown(app, section + " .inspector-layer-add"));
	click(app, section + " .inspector-layers-create");
	REQUIRE(app.waitUntil([&] { return layered(app).size() == 1; }));
	CHECK(layered(app).at(0).at("source") == keys);
	REQUIRE(layered(app).at(0).at("layers").size() == 2);

	// Two blocks, each with its filter; the button that made it goes.
	REQUIRE(app.waitUntil([&] { return elements(app, section + " .inspector-layer").size() == 2; }));
	CHECK(!shown(app, section + " .inspector-layers-create"));
	const auto field = [&section, bass](const std::string& key)
	{ return section + " valuefield[control=layer-" + std::to_string(bass) + "-" + key + "]"; };
	CHECK(value(app, field("keyLow")) == "0");
	CHECK(value(app, field("keyHigh")) == "127");
	const auto type = [&](const std::string& key, const std::string& text)
	{
		app.ui().click(std::nullopt, {field(key), 0, std::nullopt}, ui::MouseButton::Left, 2, {});
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
		app.ui().key(std::nullopt, "Enter");
	};
	const auto layer = [&app, bass]
	{
		const Json layers = layered(app).at(0).at("layers");
		for (const Json& each : layers)
			if (each.at("track") == bass)
				return each;
		return Json();
	};
	type("keyHigh", "48");
	REQUIRE(app.waitUntil([&] { return layer().at("keyHigh") == 48; }));
	REQUIRE(app.waitUntil([&] { return value(app, field("keyHigh")) == "48"; }));
	// The other end of the range comes along.
	type("keyLow", "60");
	REQUIRE(app.waitUntil([&] { return layer().at("keyLow") == 60; }));
	CHECK(layer().at("keyHigh") == 60);
	REQUIRE(app.waitUntil([&] { return value(app, field("keyHigh")) == "60"; }));
	type("transpose", "-12");
	REQUIRE(app.waitUntil([&] { return layer().at("transpose") == -12; }));
	// What another client changes shows too.
	app.call("layered.setLayer", {{"folder", layered(app).at(0).at("folder")}, {"track", bass}, {"velocityLow", 40}});
	REQUIRE(app.waitUntil([&] { return value(app, field("velocityLow")) == "40"; }));

	// The MIDI channels switch one by one; the last one stays on.
	const auto channel = [&section, bass](int number)
	{
		return section + " .inspector-layer[layer=\"" + std::to_string(bass) +
			"\"] .inspector-layer-channel[channel=\"" + std::to_string(number) + "\"]";
	};
	const auto on = [&](int number)
	{
		const Json classes = elements(app, channel(number)).at(0).value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), "checked") != classes.end();
	};
	CHECK(on(1));
	click(app, channel(16));
	REQUIRE(app.waitUntil([&] { return layer().at("channels").size() == 15 && !on(16); }));
	click(app, channel(16));
	REQUIRE(app.waitUntil([&] { return layer().at("channels").size() == 16 && on(16); }));
	app.call("layered.setLayer", {{"folder", layered(app).at(0).at("folder")}, {"track", bass}, {"channels", {3}}});
	REQUIRE(app.waitUntil([&] { return on(3) && !on(1); }));
	click(app, channel(3));
	click(app, channel(5));
	REQUIRE(app.waitUntil([&] { return layer().at("channels") == Json({3, 5}); }));

	click(app, section + " .inspector-layer-add");
	REQUIRE(app.waitUntil([&] { return elements(app, section + " .inspector-layer").size() == 3; }));
	click(app, section + " .inspector-layer[layer=\"" + std::to_string(bass) + "\"] .inspector-layer-remove");
	REQUIRE(app.waitUntil([&] { return elements(app, section + " .inspector-layer").size() == 2; }));
	CHECK(layer().is_null());
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, section + " .inspector-layer").size() == 3; }));
}
