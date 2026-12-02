// SPDX-License-Identifier: GPL-3.0-or-later
// Audio Connections (#108), driven through the app's automation API.
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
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

	void click(test::UiApp& app, const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	void type(test::UiApp& app, const std::string& selector, const std::string& text)
	{
		click(app, selector);
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
	}

	void choose(test::UiApp& app, const std::string& selector, const std::string& value)
	{
		const Json options = test::selectOptions(app, selector);
		const auto found = std::find_if(
			options.begin(), options.end(), [&value](const Json& option) { return option.at("value") == value; });
		REQUIRE(found != options.end());
		const auto selected = std::find_if(
			options.begin(), options.end(), [](const Json& option) { return option.at("selected").get<bool>(); });
		REQUIRE(selected != options.end());
		click(app, selector);
		for (auto it = selected; it != found; it += found > selected ? 1 : -1)
			app.ui().key(std::nullopt, found > selected ? "Down" : "Up");
		click(app, selector);
	}

	void open(test::UiApp& app)
	{
		app.appUi().showProject();
		app.ui().key(std::nullopt, "F4");
		REQUIRE(app.waitUntil([&app] { return elements(app, "#audio-connections").size() == 1; }));
		app.shell().step(std::chrono::milliseconds(0));
	}

	Json busses(test::UiApp& app)
	{
		return app.call("project.get").at("busses");
	}

	std::string row(const Json& bus)
	{
		return ".connection-bus[bus='" + std::to_string(bus.at("id").get<uint64_t>()) + "']";
	}
}

TEST_CASE("Audio Connections adds, renames and removes busses and sets the Main Mix", "[ui]")
{
	test::UiApp app({1000, 700});
	const Json before = busses(app);
	open(app);
	CHECK(busses(app) == before); // laying out the port lists must not make automatic ports explicit
	CHECK(elements(app, ".connection-bus").size() == 1); // inputs first
	click(app, "#connections-outputs");
	click(app, "#connections-add");
	type(app, "#bus-name", "Speakers & phones");
	choose(app, "#bus-format", "mono");
	click(app, "#bus-create");
	REQUIRE(app.waitUntil([&app] { return busses(app).size() == 3; }));
	const Json added = busses(app).back();
	CHECK(added.at("direction") == "output");
	CHECK(added.at("format") == "mono");
	CHECK(added.at("name") == "Speakers & phones");
	const std::string addedRow = row(added);
	REQUIRE(app.waitUntil([&] { return elements(app, addedRow).size() == 1; }));
	type(app, addedRow + " .bus-name", "Phones <near>");
	app.ui().key(std::nullopt, "Return");
	REQUIRE(app.waitUntil([&app] { return busses(app).back().at("name") == "Phones <near>"; }));
	click(app, addedRow + " .bus-main");
	REQUIRE(app.waitUntil([&app] { return busses(app).back().at("mainMix") == true; }));
	app.call("history.undo");
	REQUIRE(
		app.waitUntil([&] { return !elements(app, addedRow + " .bus-main")[0].at("attributes").contains("checked"); }));
	click(app, addedRow + " .bus-remove");
	REQUIRE(app.waitUntil([&app] { return busses(app).size() == 2; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, addedRow).size() == 1; }));
	click(app, "#connections-close");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#audio-connections").empty(); }));
	// Reopening subscribes once and keeps showing changes from another client.
	app.ui().key(std::nullopt, "F4");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#audio-connections").size() == 1; }));
	app.call("bus.add", {{"direction", "input"}});
	REQUIRE(app.waitUntil([&app] { return elements(app, ".connection-bus").size() == 2; }));
}

TEST_CASE("Audio Connections maps speaker ports and follows missing, hidden and renamed ports", "[ui]")
{
	test::UiApp app({1000, 700});
	app.call("audio.setDevice", {{"inputChannels", 4}, {"outputChannels", 4}});
	app.call("audio.setPort", {{"input", true}, {"name", "Input 3"}, {"showAs", "Microphone"}});
	app.call("audio.setPort", {{"input", true}, {"name", "Input 4"}, {"visible", false}});
	open(app);
	const std::string input = row(busses(app)[0]);
	const std::string left = input + " .bus-port[speaker='1']";
	const std::string right = input + " .bus-port[speaker='2']";
	CHECK(test::selectedOption(app, left) == "Input 1 [Stereo In]");
	CHECK(test::selectOptions(app, left).size() == 4); // none, three visible ports
	choose(app, left, "Input 3");
	REQUIRE(app.waitUntil([&app] { return busses(app)[0].at("ports") == Json({"Input 3", "Input 2"}); }));
	CHECK(test::selectedOption(app, left) == "Microphone [Stereo In]");
	choose(app, right, "Input 1");
	REQUIRE(app.waitUntil([&app] { return busses(app)[0].at("ports") == Json({"Input 3", "Input 1"}); }));
	choose(app, right, "");
	REQUIRE(app.waitUntil([&app] { return busses(app)[0].at("ports") == Json({"Input 3", ""}); }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, right) == "Input 1 [Stereo In]"; }));
	app.call("bus.set", {{"bus", busses(app)[0].at("id")}, {"ports", {"Absent & port", "Input 4"}}});
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, left) == "Absent & port (Missing)"; }));
	CHECK(test::selectedOption(app, right) == "Input 4 (Hidden)");
	// Editing one speaker keeps the other's hidden assignment.
	choose(app, left, "Input 1");
	REQUIRE(app.waitUntil([&app] { return busses(app)[0].at("ports") == Json({"Input 1", "Input 4"}); }));
	app.call("audio.setPort", {{"input", true}, {"name", "Input 1"}, {"showAs", "Line"}});
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, left) == "Line [Stereo In]"; }));
	// Child busses show inherited connections and cannot change the parent's ports.
	const Json child =
		app.call("bus.add", {{"parent", busses(app)[0].at("id")}, {"format", "mono"}, {"parentChannels", {0}}})
			.at("bus");
	REQUIRE(app.waitUntil([&] { return elements(app, row(child)).size() == 1; }));
	CHECK(elements(app, row(child) + " .bus-port")[0].at("attributes").contains("disabled"));
	app.call("project.new");
	REQUIRE(app.waitUntil([&app] { return elements(app, ".connection-bus").size() == 2; }));
}

TEST_CASE("Audio Connections saves, applies and removes bus presets for each direction", "[ui]")
{
	test::UiApp app({1000, 700});
	open(app);
	type(app, "#bus-preset-name", "My inputs");
	click(app, "#bus-preset-save");
	REQUIRE(app.waitUntil([&app] { return test::selectedOption(app, "#bus-preset") == "My inputs (user)"; }));
	click(app, "#connections-add");
	click(app, "#bus-create");
	REQUIRE(app.waitUntil([&app] { return elements(app, ".connection-bus").size() == 2; }));
	click(app, "#bus-preset-apply");
	REQUIRE(app.waitUntil([&app] { return elements(app, ".connection-bus").size() == 1; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&app] { return elements(app, ".connection-bus").size() == 2; }));
	click(app, "#bus-preset-remove");
	REQUIRE(app.waitUntil([&app] { return test::selectedOption(app, "#bus-preset") == "Select Preset"; }));
	CHECK(app.call("bus.presets", {{"direction", "input"}}).at("presets").size() == 6);
	click(app, "#connections-outputs");
	choose(app, "#bus-preset", "Mono");
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json all = busses(app);
			return std::any_of(all.begin(), all.end(),
				[](const Json& bus) { return bus.at("direction") == "output" && bus.at("format") == "mono"; });
		}));
	CHECK(elements(app, "#bus-preset-remove")[0].at("attributes").contains("disabled"));
	CHECK(busses(app).size() == 3); // input busses are unchanged
}

TEST_CASE("Audio Connections expands busses, reports errors and follows external presets", "[ui]")
{
	test::UiApp app({1000, 700});
	const Json commands = app.keys().commands();
	CHECK(std::none_of(commands.begin(), commands.end(),
		[](const Json& command)
		{
			return command.at("command") == "bus.refreshConnections" ||
				command.at("command") == "ui.refreshConnections";
		}));
	app.appUi().showProject();
	click(app, "#menu-bar button[menu=studio-menu]");
	click(app, "menuitem[command='window.audioConnections']");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#audio-connections").size() == 1; }));
	click(app, "#connections-collapse");
	CHECK(elements(app, ".bus-port[speaker='1']")[0].at("visible") == true);
	CHECK(test::selectedOption(app, ".bus-port[speaker='1']") == "Input 1 [Stereo In]");
	CHECK(elements(app, ".bus-port[speaker='2']")[0].at("visible") == false);
	click(app, "#connections-expand");
	CHECK(elements(app, ".bus-port[speaker='1']")[0].at("visible") == true);
	CHECK(elements(app, ".bus-port[speaker='2']")[0].at("visible") == true);
	click(app, ".bus-heading > button:first-child");
	CHECK(elements(app, ".bus-port[speaker='1']")[0].at("visible") == true);
	CHECK(elements(app, ".bus-port[speaker='2']")[0].at("visible") == false);
	click(app, "#connections-expand");
	click(app, "#bus-preset-save"); // an empty name must report the engine's error
	CHECK(!elements(app, "#connections-message")[0].at("text").get<std::string>().empty());
	app.call("bus.savePreset", {{"direction", "input"}, {"name", "Other client"}});
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json options = test::selectOptions(app, "#bus-preset");
			return std::any_of(options.begin(), options.end(),
				[](const Json& option) { return option.at("value") == "Other client"; });
		}));
	// Bringing the existing dialog forward leaves a partially typed preset name alone.
	type(app, "#bus-preset-name", "Unfinished");
	app.keys().run("window.audioConnections", Json::object(), app.main(), nullptr);
	CHECK(elements(app, "#audio-connections").size() == 1);
	CHECK(elements(app, "#bus-preset-name")[0].at("value") == "Unfinished");
}
