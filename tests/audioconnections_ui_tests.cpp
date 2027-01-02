// SPDX-License-Identifier: GPL-3.0-or-later
// Audio Connections (#108), driven through the app's automation API.
#include "engine/engine.h"
#include "engine/plugins/pluginmanager.h"
#include "platform/midi/dummyport.h"
#ifndef GNUBASE_NO_TEST_PLUGINS
#include "pluginhost/testformat.h"
#endif
#include "ui/mixer.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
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
		app.keys().run("dialog.audioConnections", Json::object(), app.main(), nullptr);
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

	Json channel(test::UiApp& app, const Json& id)
	{
		const Json channels = app.call("project.get").at("channels");
		const auto found =
			std::find_if(channels.begin(), channels.end(), [&id](const Json& item) { return item.at("id") == id; });
		REQUIRE(found != channels.end());
		return *found;
	}

	std::string groupRow(const Json& id)
	{
		return ".connection-group[channel='" + std::to_string(id.get<uint64_t>()) + "']";
	}

	void settle(test::UiApp& app)
	{
		REQUIRE(!app.lua().run("gnubase.engine.version()", "connections event barrier").has_value());
		REQUIRE(app.waitUntil(
			[&] { return !app.lua().run("assert(not AudioConnections.pending)", "connections settled").has_value(); }));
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
	app.keys().run("dialog.audioConnections", Json::object(), app.main(), nullptr);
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

TEST_CASE("Audio Connections lists cue mixes with the busses in the device port menu", "[ui]")
{
	test::UiApp app({1000, 700});
	app.call("audio.setDevice", {{"outputChannels", 4}});
	open(app);
	click(app, "#connections-outputs");
	const std::string port = ".connection-bus .bus-port[speaker='1']";
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, port) == "Output 1 [Stereo Out]"; }));
	const Json ports = Json::array({"Output 1", "Output 3"});
	app.call("cue.add", {{"name", "Vocals"}, {"ports", ports}});
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, port) == "Output 1 [Stereo Out] [Vocals]"; }));
	app.call("cue.set", {{"slot", 1}, {"name", "Drums"}});
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, port) == "Output 1 [Stereo Out] [Drums]"; }));
	for (int cue = 2; cue <= 4; ++cue)
		app.call("cue.add", {{"ports", ports}});
	REQUIRE(
		app.waitUntil([&] { return test::selectedOption(app, port) == "Output 1 [Stereo Out] [Drums] [Cue 2] (+2)"; }));
	for (int cue = 1; cue <= 4; ++cue)
		app.call("cue.remove", {{"slot", cue}});
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, port) == "Output 1 [Stereo Out]"; }));
}

TEST_CASE("Audio Connections adds, names, formats, connects and removes cue mixes on the Control Room page", "[ui]")
{
	test::UiApp app({1000, 700});
	app.call("audio.setDevice", {{"outputChannels", 6}});
	open(app);
	click(app, "#connections-cues");
	settle(app);
	const auto cues = [&app] { return app.call("project.get").at("cueMixes"); };
	const auto cueRow = [](int slot) { return ".connection-cue[cue='" + std::to_string(slot) + "']"; };
	const auto rows = [&app] { return elements(app, ".connection-cue").size(); };
	CHECK(elements(app, ".connection-bus").empty());
	CHECK(elements(app, "#connections-add")[0].at("visible") == false);
	CHECK(elements(app, "#connections-remove-selected")[0].at("visible") == false);
	click(app, "#connections-add-cue");
	REQUIRE(app.waitUntil([&] { return rows() == 1; }));
	CHECK(cues()[0].at("format") == "stereo");
	CHECK(cues()[0].at("ports").empty()); // laying out the port lists doesn't connect it

	type(app, cueRow(1) + " .bus-name", "Singer <1>");
	app.ui().key(std::nullopt, "Return");
	REQUIRE(app.waitUntil([&] { return cues()[0].at("name") == "Singer <1>"; }));
	settle(app);
	choose(app, cueRow(1) + " .bus-port[speaker='2']", "Output 4");
	REQUIRE(app.waitUntil([&] { return cues()[0].at("ports") == Json::array({"", "Output 4"}); }));
	settle(app);
	choose(app, cueRow(1) + " .bus-port[speaker='1']", "Output 3");
	REQUIRE(app.waitUntil([&] { return cues()[0].at("ports") == Json::array({"Output 3", "Output 4"}); }));
	settle(app);
	CHECK(test::selectedOption(app, cueRow(1) + " .bus-port[speaker='1']") == "Output 3 [Singer <1>]");
	choose(app, cueRow(1) + " .cue-format", "mono");
	REQUIRE(app.waitUntil([&] { return cues()[0].at("format") == "mono"; }));
	CHECK(cues()[0].at("ports").empty());
	REQUIRE(app.waitUntil([&] { return elements(app, cueRow(1) + " .bus-port").size() == 1; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, cueRow(1) + " .bus-port").size() == 2; }));

	// Up to eight; another client's cue mixes show too.
	for (int cue = 2; cue <= 7; ++cue)
		app.call("cue.add");
	REQUIRE(app.waitUntil([&] { return rows() == 7; }));
	click(app, "#connections-add-cue");
	REQUIRE(app.waitUntil([&] { return rows() == 8; }));
	CHECK(elements(app, "#connections-add-cue")[0].at("attributes").contains("disabled"));
	click(app, "#connections-collapse");
	settle(app);
	CHECK(elements(app, ".connection-cue.collapsed").size() == 8);
	click(app, cueRow(1) + " .bus-remove");
	REQUIRE(app.waitUntil([&] { return rows() == 7; }));
	CHECK(cues()[0].at("slot") == 2);
	CHECK(!elements(app, "#connections-add-cue")[0].at("attributes").contains("disabled"));
	click(app, "#connections-outputs");
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-bus").size() == 1; }));
	CHECK(elements(app, "#connections-add-cue")[0].at("visible") == false);
}

TEST_CASE("Audio Connections stores, applies and removes presets of the control room's channels", "[ui]")
{
	test::UiApp app({1000, 700});
	app.call("audio.setDevice", {{"outputChannels", 6}});
	open(app);
	click(app, "#connections-cues");
	settle(app);
	const auto room = [&app] { return app.call("controlRoom.get"); };
	const auto presets = [&app] { return app.call("controlRoom.presets").at("presets"); };
	CHECK(elements(app, "#room-preset").size() == 1);
	CHECK(test::selectedOption(app, "#room-preset") == "Select Preset");
	CHECK(elements(app, "#room-preset-remove")[0].at("attributes").contains("disabled"));

	// A monitor on outputs 3 and 4, stored as a preset.
	app.call("controlRoom.addChannel", {{"type", "monitor"}, {"ports", {"Output 3", "Output 4"}}});
	app.call("controlRoom.set", {{"enabled", true}});
	REQUIRE(app.waitUntil([&] { return !elements(app, ".connection-room[room='monitor1']").empty(); }));
	type(app, "#room-preset-name", "Studio <A>");
	click(app, "#room-preset-save");
	REQUIRE(app.waitUntil([&app] { return test::selectedOption(app, "#room-preset") == "Studio <A>"; }));
	CHECK(!elements(app, "#room-preset-remove")[0].at("attributes").contains("disabled"));
	CHECK(presets().size() == 1);

	// Another monitor position, stored as a second preset.
	app.call("controlRoom.setChannel", {{"type", "monitor"}, {"number", 1}, {"ports", {"Output 5", "Output 6"}}});
	REQUIRE(
		app.waitUntil([&] { return room().at("monitors")[0].at("ports") == Json::array({"Output 5", "Output 6"}); }));
	type(app, "#room-preset-name", "Studio B");
	click(app, "#room-preset-save");
	REQUIRE(app.waitUntil([&app] { return test::selectedOption(app, "#room-preset") == "Studio B"; }));
	CHECK(presets().size() == 2);

	// Choosing the first one brings its ports back, and the page shows them.
	choose(app, "#room-preset", "Studio <A>");
	REQUIRE(
		app.waitUntil([&] { return room().at("monitors")[0].at("ports") == Json::array({"Output 3", "Output 4"}); }));
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json port = elements(app, ".connection-room[room='monitor1'] .bus-port[speaker='1']");
			return !port.empty() &&
				test::selectedOption(app, ".connection-room[room='monitor1'] .bus-port[speaker='1']") ==
				"Output 3 [Monitor 1]";
		}));

	// Apply keeps applying the selected preset; Remove deletes it and clears the selection.
	app.call("controlRoom.setChannel", {{"type", "monitor"}, {"number", 1}, {"ports", {"Output 1", "Output 2"}}});
	REQUIRE(
		app.waitUntil([&] { return room().at("monitors")[0].at("ports") == Json::array({"Output 1", "Output 2"}); }));
	click(app, "#room-preset-apply");
	REQUIRE(
		app.waitUntil([&] { return room().at("monitors")[0].at("ports") == Json::array({"Output 3", "Output 4"}); }));
	click(app, "#room-preset-remove");
	REQUIRE(app.waitUntil([&app] { return test::selectedOption(app, "#room-preset") == "Select Preset"; }));
	CHECK(elements(app, "#room-preset-remove")[0].at("attributes").contains("disabled"));
	CHECK(presets().size() == 1);
	CHECK(presets()[0].at("name") == "Studio B");

	// Another client's presets show too, and the row is the Control Room page's only.
	app.call("controlRoom.savePreset", {{"name", "Studio C"}});
	REQUIRE(app.waitUntil([&app] { return test::selectOptions(app, "#room-preset").size() == 3; }));
	click(app, "#connections-outputs");
	REQUIRE(app.waitUntil([&app] { return elements(app, ".connection-bus").size() == 1; }));
	CHECK(elements(app, "#room-preset")[0].at("visible") == false);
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
	app.keys().run("dialog.audioConnections", Json::object(), app.main(), nullptr);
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
	app.keys().run("dialog.audioConnections", Json::object(), app.main(), nullptr);
	CHECK(elements(app, "#audio-connections").size() == 1);
	CHECK(elements(app, "#bus-preset-name")[0].at("value") == "Unfinished");
}

TEST_CASE("Audio Connections Group Effect adds tracks and follows routing without offering loops", "[ui]")
{
	test::UiApp app({1000, 700});
	open(app);
	click(app, "#connections-groups");
	click(app, "#connections-add-group");
	REQUIRE(elements(app, "#track-name").size() == 1);
	type(app, "#track-name", "Submix & drums");
	click(app, "#add-track-confirm");
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-group").size() == 1; }));
	const Json group = app.call("project.get").at("tracks").back();
	CHECK(group.at("type") == "group");
	click(app, "#connections-add-effect");
	type(app, "#track-name", "Room");
	click(app, "#add-track-confirm");
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-group").size() == 2; }));
	const Json effect = app.call("project.get").at("tracks").back();
	CHECK(effect.at("type") == "effect");
	const std::string source = groupRow(group.at("channel"));
	const std::string destination = groupRow(effect.at("channel"));
	choose(app, source + " .group-output", std::to_string(effect.at("channel").get<uint64_t>()));
	REQUIRE(app.waitUntil([&] { return channel(app, group.at("channel")).at("output") == effect.at("channel"); }));
	const Json options = test::selectOptions(app, destination + " .group-output");
	CHECK(std::none_of(options.begin(), options.end(),
		[&](const Json& option) { return option.at("value") == std::to_string(group.at("channel").get<uint64_t>()); }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, source + " .group-output") == "Stereo Out"; }));
	// An off send closes a potential loop too, and changes from another client update the lists.
	app.call("channel.set",
		{{"channel", effect.at("channel")}, {"sends", {{{"send", 1}, {"destination", group.at("channel")}}}}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json choices = test::selectOptions(app, source + " .group-output");
			return std::none_of(choices.begin(), choices.end(), [&](const Json& option)
				{ return option.at("value") == std::to_string(effect.at("channel").get<uint64_t>()); });
		}));
	// An output bus feeding a recording track can also lead back to the group.
	app.call("channel.set", {{"channel", group.at("channel")}, {"output", 0}});
	const Json recording = app.call("track.add", {{"type", "audio"}}).at("channel").at("id");
	const Json outputBus = busses(app)[1].at("id");
	app.call("channel.set", {{"channel", recording}, {"input", outputBus}, {"output", group.at("channel")}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json choices = test::selectOptions(app, source + " .group-output");
			return std::none_of(choices.begin(), choices.end(),
				[&](const Json& option) { return option.at("value") == std::to_string(outputBus.get<uint64_t>()); });
		}));
	type(app, source + " .group-name", "Drums <mix>");
	app.ui().key(std::nullopt, "Return");
	REQUIRE(app.waitUntil([&] { return app.call("project.get").at("tracks")[0].at("name") == "Drums <mix>"; }));
	settle(app);
	const Json output = busses(app)[1].at("id");
	REQUIRE(!app.lua()
			.run(R"lua(
		local get = gnubase.project.get
		connectionProjectReads = 0
		gnubase.project.get = function(...)
			connectionProjectReads = connectionProjectReads + 1
			return get(...)
		end
	)lua",
				"count connections project reads")
			.has_value());
	app.call("channel.set", {{"channel", group.at("channel")}, {"volume", -6.0}});
	app.call("channel.set", {{"channel", effect.at("channel")}, {"sends", {{{"send", 1}, {"level", -12.0}}}}});
	app.call("bus.set", {{"bus", output}, {"volume", -3.0}});
	settle(app);
	CHECK(!app.lua().run("assert(connectionProjectReads == 0)", "no level-only project reads").has_value());
	click(app, destination + " .group-remove");
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-group").size() == 1; }));
	CHECK(app.call("project.get").at("tracks").size() == 2);
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("Audio Connections Group/Effect lists offer each side-chain input of a plugin", "[ui]")
{
	test::UiApp app({1000, 700});
	app.engine().setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/, plugin::Host& host)
		{ return testformat::createTestPlugin(plugin, host); });
	const auto registerPlugin = [&](const std::string& name, const std::string& display, const char* feature)
	{
		plugin::Descriptor descriptor;
		descriptor.id = "test:" + name;
		descriptor.format = "test";
		descriptor.formatId = "org.gnubase.test." + name;
		descriptor.name = display;
		descriptor.vendor = "GNUbase";
		descriptor.version = "1";
		descriptor.features = {feature};
		app.engine().pluginManager().noteLoaded({descriptor.id, "", "GNUbase"}, descriptor);
	};
	registerPlugin("twosidechains", "Ducker", "audio-effect");
	registerPlugin("twosidechaininstrument", "Ducker Instrument", "instrument");
	app.appUi().showProject();
	const Json bass = app.call("track.add", {{"type", "audio"}, {"name", "Bass"}});
	const Json group = app.call("track.add", {{"type", "group"}, {"name", "Group"}});
	const Json keys = app.call("track.add", {{"type", "instrument"}, {"name", "Keys"}});
	const uint64_t bassChannel = bass.at("channel").at("id").get<uint64_t>();
	const uint64_t groupChannel = group.at("channel").at("id").get<uint64_t>();
	const uint64_t keysChannel = keys.at("channel").at("id").get<uint64_t>();
	app.call("channel.set", {{"channel", keysChannel}, {"instrument", "test:twosidechaininstrument"}});
	const uint64_t slot = app.call("plugin.insert", {{"channel", bassChannel}, {"plugin", "test:twosidechains"}})
							  .at("slot")
							  .at("id")
							  .get<uint64_t>();
	open(app);
	click(app, "#connections-groups");
	const std::string row = groupRow(group.at("channel").at("id"));
	const std::string selector = row + " .group-output";
	REQUIRE(app.waitUntil([&] { return elements(app, row).size() == 1; }));
	const auto optionText = [&](const std::string& value) -> std::string
	{
		for (const Json& option : test::selectOptions(app, selector))
			if (option.at("value") == value)
				return option.at("text").get<std::string>();
		return {};
	};
	const auto selectedValue = [&]() -> std::string
	{
		for (const Json& option : test::selectOptions(app, selector))
			if (option.at("selected").get<bool>())
				return option.at("value").get<std::string>();
		return {};
	};
	const std::string first = std::to_string(slot);
	const std::string second = first + ":1";
	const std::string keysFirst = std::to_string(keysChannel);
	const std::string keysSecond = keysFirst + ":1";
	// Not before the plugin's side-chain switch is on.
	CHECK(optionText(first).empty());
	CHECK(optionText(second).empty());
	// An insert's side-chain switch offers each of its two inputs, and takes them away again.
	app.call("plugin.set", {{"slot", slot}, {"sideChainEnabled", true}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return optionText(first) == "Bass / Ducker Side-Chain: Side-chain In" &&
				optionText(second) == "Bass / Ducker Side-Chain: Second Side-chain";
		},
		std::chrono::seconds(30)));
	app.call("plugin.set", {{"slot", slot}, {"sideChainEnabled", false}});
	REQUIRE(app.waitUntil([&] { return optionText(first).empty() && optionText(second).empty(); }));
	app.call("plugin.set", {{"slot", slot}, {"sideChainEnabled", true}});
	REQUIRE(app.waitUntil([&] { return !optionText(second).empty(); }));
	// Picking the second input routes the group there, and shows the selected entry.
	choose(app, selector, second);
	REQUIRE(app.waitUntil(
		[&] { return channel(app, group.at("channel").at("id")).value("outputSideChainInput", 0U) == 1; }));
	CHECK(channel(app, group.at("channel").at("id")).at("output") == slot);
	CHECK(selectedValue() == second);
	// Another client's changes show, both of the input and of the side-chain switch of a hosted instrument.
	app.call("channel.set", {{"channel", groupChannel}, {"output", slot}, {"outputSideChainInput", 0}});
	REQUIRE(app.waitUntil([&] { return selectedValue() == first; }));
	app.call("channel.set", {{"channel", groupChannel}, {"output", slot}, {"outputSideChainInput", 1}});
	REQUIRE(app.waitUntil([&] { return selectedValue() == second; }));
	app.call("instrument.setSideChain", {{"channel", keysChannel}, {"sideChainEnabled", true}});
	REQUIRE(app.waitUntil(
		[&]
		{
			return optionText(keysFirst) == "Keys Side-Chain: Side-chain In" &&
				optionText(keysSecond) == "Keys Side-Chain: Second Side-chain";
		},
		std::chrono::seconds(30)));
	app.call("instrument.setSideChain", {{"channel", keysChannel}, {"sideChainEnabled", false}});
	REQUIRE(app.waitUntil([&] { return optionText(keysFirst).empty() && optionText(keysSecond).empty(); }));
}
#endif

TEST_CASE("Audio Connections creates mapped child busses and refuses duplicate parent channels", "[ui]")
{
	test::UiApp app({1000, 700});
	app.call("audio.setDevice", {{"outputChannels", 8}});
	const Json parent = app.call("bus.add", {{"direction", "output"}, {"format", "5.1"}}).at("bus");
	open(app);
	click(app, "#connections-outputs");
	click(app, row(parent) + " .bus-add-child");
	choose(app, "#bus-format", "stereo");
	type(app, "#bus-name", "Rear pair");
	choose(app, ".child-channel[index='1']", "4");
	choose(app, ".child-channel[index='2']", "5");
	click(app, "#bus-create");
	REQUIRE(app.waitUntil([&] { return busses(app).size() == 4; }));
	const Json child = busses(app).back();
	CHECK(child.at("parent") == parent.at("id"));
	CHECK(child.at("parentChannels") == Json({4, 5}));
	REQUIRE(app.waitUntil([&] { return elements(app, row(child)).size() == 1; }));
	CHECK(elements(app, row(child) + " .bus-port")[0].at("attributes").contains("disabled"));
	click(app, row(parent) + " .bus-format");
	app.ui().click(std::nullopt, {row(child) + " .bus-format", 0, std::nullopt}, ui::MouseButton::Left, 1, {"Shift"});
	click(app, "#connections-remove-selected");
	REQUIRE(app.waitUntil([&] { return busses(app).size() == 2; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, row(child)).size() == 1; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, row(child)).empty(); }));
	click(app, row(parent) + " .bus-add-child");
	choose(app, ".child-channel[index='2']", "0");
	click(app, "#bus-create");
	CHECK(!elements(app, "#add-bus-message")[0].at("text").get<std::string>().empty());
	CHECK(busses(app).size() == 3);
	app.call("project.new");
	REQUIRE(app.waitUntil([&] { return elements(app, "#add-bus").empty(); }));
}

TEST_CASE("Audio Connections selects ranges and renames or removes selected busses in one undo step", "[ui]")
{
	test::UiApp app({1000, 700});
	const Json second = app.call("bus.add", {{"direction", "input"}}).at("bus");
	const Json third = app.call("bus.add", {{"direction", "input"}}).at("bus");
	open(app);
	const Json first = busses(app)[0];
	click(app, row(first) + " .bus-format");
	app.ui().click(std::nullopt, {row(third) + " .bus-format", 0, std::nullopt}, ui::MouseButton::Left, 1, {"Shift"});
	CHECK(elements(app, ".connection-bus.selected").size() == 3);
	type(app, row(second) + " .bus-name", "Input 09");
	app.ui().key(std::nullopt, "Return");
	REQUIRE(app.waitUntil([&] { return busses(app).back().at("name") == "Input 10"; }));
	CHECK(busses(app)[0].at("name") == "Input 11");
	app.call("history.undo");
	REQUIRE(
		app.waitUntil([&] { return elements(app, row(second) + " .bus-name")[0].at("value") == second.at("name"); }));
	settle(app);
	app.ui().click(std::nullopt, {row(second) + " .bus-format", 0, std::nullopt}, ui::MouseButton::Left, 1, {"Mod"});
	CHECK(elements(app, ".connection-bus.selected").size() == 2);
	type(app, row(first) + " .bus-name", "Bus A");
	app.ui().key(std::nullopt, "Backspace");
	app.ui().text(std::nullopt, "A");
	CHECK(busses(app).size() == 4); // Backspace in a text field must not remove busses
	app.ui().key(std::nullopt, "Return");
	REQUIRE(app.waitUntil([&] { return busses(app).back().at("name") == "Bus B"; }));
	CHECK(busses(app)[0].at("name") == "Bus A");
	app.call("history.undo");
	settle(app);
	app.ui().click(std::nullopt, {row(first) + " .bus-format", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	click(app, "#connections-remove-menu");
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-bus").size() == 1; }));
	CHECK(busses(app).back().at("id") == second.at("id"));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-bus").size() == 3; }));
	settle(app);
	click(app, row(first) + " .bus-format");
	app.ui().key(std::nullopt, "Backspace");
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-bus").size() == 2; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-bus").size() == 3; }));
}

TEST_CASE("Audio Connections assigns ports to selected busses consecutively or with the same mapping", "[ui]")
{
	const bool same = GENERATE(false, true);
	INFO("same mapping: " << same);
	test::UiApp app({1000, 700});
	app.call("audio.setDevice", {{"inputChannels", 5}});
	app.call("audio.setPort", {{"input", true}, {"name", "Input 3"}, {"visible", false}});
	const Json second = app.call("bus.add", {{"direction", "input"}}).at("bus");
	const Json before = busses(app);
	open(app);
	const std::string first = row(before[0]);
	click(app, first + " .bus-format");
	app.ui().click(std::nullopt, {row(second) + " .bus-format", 0, std::nullopt}, ui::MouseButton::Left, 1, {"Mod"});
	const std::vector<std::string> held =
		same ? std::vector<std::string>{"Shift", "Alt"} : std::vector<std::string>{"Shift"};
	const ui::Target port{first + " .bus-port[speaker='1']", 0, std::nullopt};
	app.ui().click(std::nullopt, port, ui::MouseButton::Left, 1, held);
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().key(std::nullopt, same ? "Shift+Alt+Down" : "Shift+Down");
	app.ui().key(std::nullopt, "Return");
	app.shell().step(std::chrono::milliseconds(0));
	const Json after = busses(app);
	CHECK(after[0].at("ports") == Json({"Input 2", "Input 4"}));
	CHECK(after.back().at("ports") == (same ? Json({"Input 2", "Input 4"}) : Json({"Input 5", ""})));
	CHECK(after[1] == before[1]);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return busses(app) == before; }));
	settle(app);
	CHECK(busses(app) == before);
}

TEST_CASE("Audio Connections creates and edits group effect child destinations", "[ui]")
{
	const std::string typeName = GENERATE("group", "effect");
	test::UiApp app({1100, 800});
	const Json parent = app.call("track.add", {{"type", typeName}, {"name", "Surround & mix"}, {"format", "5.1"}});
	const Json parentId = parent.at("channel").at("id");
	const Json source = app.call("track.add", {{"type", "group"}, {"name", "Source"}}).at("channel").at("id");
	open(app);
	click(app, "#connections-groups");
	const std::string parentRow = groupRow(parentId);
	click(app, parentRow + " .group-add-child");
	REQUIRE(elements(app, "#add-bus").size() == 1);
	type(app, "#bus-name", "Rear <pair>");
	choose(app, ".child-channel[index='1']", "4");
	choose(app, ".child-channel[index='2']", "5");
	click(app, "#bus-create");
	REQUIRE(app.waitUntil([&] { return busses(app).size() == 3; }));
	const Json child = busses(app).back();
	CHECK(child.at("parent") == parentId);
	CHECK(child.at("parentChannels") == Json({4, 5}));
	const std::string childRow = row(child);
	REQUIRE(app.waitUntil([&] { return elements(app, childRow).size() == 1; }));
	CHECK(elements(app, childRow + " .bus-port").empty());
	CHECK(elements(app, childRow + " .child-channels")[0].at("text") == "Parent channels 5, 6");
	const Json outputs = test::selectOptions(app, groupRow(source) + " .group-output");
	CHECK(std::any_of(outputs.begin(), outputs.end(),
		[&](const Json& option) { return option.at("text") == "Surround & mix / Rear <pair>"; }));
	choose(app, groupRow(source) + " .group-output", std::to_string(child.at("id").get<uint64_t>()));
	REQUIRE(app.waitUntil([&] { return channel(app, source).at("output") == child.at("id"); }));
	settle(app);
	const Json blocked = test::selectOptions(app, parentRow + " .group-output");
	CHECK(std::none_of(blocked.begin(), blocked.end(),
		[&](const Json& option) { return option.at("value") == std::to_string(child.at("id").get<uint64_t>()); }));
	type(app, childRow + " .bus-name", "Rear pair");
	app.ui().key(std::nullopt, "Return");
	REQUIRE(app.waitUntil([&] { return busses(app).back().at("name") == "Rear pair"; }));
	settle(app);
	click(app, parentRow + " .group-toggle");
	REQUIRE(app.waitUntil([&] { return elements(app, childRow).empty(); }));
	click(app, "#connections-expand");
	REQUIRE(app.waitUntil([&] { return elements(app, childRow).size() == 1; }));
	click(app, "#connections-collapse");
	REQUIRE(app.waitUntil([&] { return elements(app, childRow).empty(); }));
	click(app, "#connections-expand");
	REQUIRE(app.waitUntil([&] { return elements(app, childRow).size() == 1; }));
	click(app, childRow + " .bus-remove");
	REQUIRE(app.waitUntil([&] { return elements(app, childRow).empty(); }));
	CHECK(channel(app, source).at("output") == 0);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return elements(app, childRow).size() == 1; }));
	CHECK(channel(app, source).at("output") == child.at("id"));
	// The same destination is offered, qualified by its parent, when adding a track.
	click(app, "#connections-add-group");
	const Json addOutputs = test::selectOptions(app, "#track-output");
	CHECK(std::any_of(addOutputs.begin(), addOutputs.end(),
		[&](const Json& option) { return option.at("text") == "Surround & mix / Rear pair"; }));
}

TEST_CASE("child routing choices follow parent edges and qualify destinations", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	const auto run = [&](const std::string& command, const Json& parameters)
	{
		const auto result = client.call(command, parameters);
		INFO(result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const Json group =
		run("track.add", {{"type", "group"}, {"name", "Group"}, {"format", "5.1"}}).at("channel").at("id");
	const Json child =
		run("bus.add", {{"parent", group}, {"name", "Rear"}, {"parentChannels", {4, 5}}}).at("bus").at("id");
	const Json source = run("track.add", {{"type", "audio"}}).at("channel").at("id");
	const auto owns = [&](const ui::widgets::Options& choices, const Json& id)
	{
		return std::find_if(choices.begin(), choices.end(),
			[&](const auto& choice) { return choice.first == std::to_string(id.get<uint64_t>()); });
	};
	Json project = run("project.get", Json::object());
	CHECK(ui::routesTo(project, child.get<uint64_t>(), group.get<uint64_t>()));
	const auto choices = ui::outputChoices(project, "audio", source.get<uint64_t>());
	const auto found = owns(choices, group);
	REQUIRE(found != choices.end());
	REQUIRE(found + 1 != choices.end());
	CHECK((found + 1)->first == std::to_string(child.get<uint64_t>()));
	CHECK((found + 1)->second == "Group / Rear");
	const auto own = ui::outputChoices(project, "group", group.get<uint64_t>());
	CHECK(owns(own, child) == own.end());
	// A child can remain a valid recording source when its downstream parent is excluded.
	run("channel.set", {{"channel", source}, {"output", group}});
	project = run("project.get", Json::object());
	const auto inputs = ui::inputChoices(project, source.get<uint64_t>());
	CHECK(owns(inputs, group) == inputs.end());
	const auto input = owns(inputs, child);
	REQUIRE(input != inputs.end());
	CHECK(input->second == "Group / Rear");
	run("channel.set", {{"channel", source}, {"input", child}});
	const Json hardware = run("bus.add", {{"direction", "output"}, {"format", "5.1"}}).at("bus").at("id");
	const Json sub = run("bus.add", {{"parent", hardware}}).at("bus").at("id");
	run("channel.set", {{"channel", source}, {"input", hardware}});
	project = run("project.get", Json::object());
	const auto feedback = ui::outputChoices(project, "group", group.get<uint64_t>());
	CHECK(owns(feedback, sub) == feedback.end());
}

TEST_CASE("the input choices name the control room's external inputs and its talkback", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	const auto run = [&](const std::string& command, const Json& parameters)
	{
		const auto result = client.call(command, parameters);
		INFO(result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	const Json source = run("track.add", {{"type", "audio"}, {"name", "Vox"}}).at("channel").at("id");
	Json project = run("project.get", Json::object());
	const auto find = [](const ui::widgets::Options& choices, const std::string& value)
	{ return std::find_if(choices.begin(), choices.end(), [&](const auto& each) { return each.first == value; }); };
	const std::string external = "controlRoom/external/1";
	const std::string talkback = "controlRoom/talkback/1";
	// Without a control room channel, the list is the project's.
	Json room = run("controlRoom.get", Json::object());
	auto choices = ui::inputChoices(project, room, source.get<uint64_t>());
	CHECK(find(choices, external) == choices.end());
	CHECK(find(choices, talkback) == choices.end());
	run("controlRoom.addChannel", {{"type", "external"}});
	run("controlRoom.addChannel", {{"type", "talkback"}});
	room = run("controlRoom.get", Json::object());
	choices = ui::inputChoices(project, room, source.get<uint64_t>());
	const auto input = find(choices, external);
	REQUIRE(input != choices.end());
	CHECK(input->second == "External Input 1");
	REQUIRE(input + 1 != choices.end());
	CHECK((input + 1)->first == talkback);
	CHECK((input + 1)->second == "Talkback");
	// The control room's inputs lie beside the input busses, before the output busses and the tracks.
	const Json& busses = project.at("busses");
	REQUIRE(!busses.empty());
	const auto bus = find(choices, std::to_string(busses[0].at("id").get<uint64_t>()));
	REQUIRE(bus != choices.end());
	CHECK(bus < input);
	// A choice this computer's control room doesn't have keeps its entry, and says that it isn't connected.
	run("channel.set", {{"channel", source}, {"controlRoomInput", {{"type", "external"}, {"number", 2}}}});
	project = run("project.get", Json::object());
	choices = ui::inputChoices(project, room, source.get<uint64_t>());
	const auto missing = find(choices, "controlRoom/external/2");
	REQUIRE(missing != choices.end());
	CHECK(missing->second == "External Input 2 (Not Connected)");
}

TEST_CASE("Audio Connections sets up, connects, measures and removes external effects", "[ui]")
{
	test::UiApp app({1000, 680});
	app.call("audio.setDevice", {{"inputChannels", 4}, {"outputChannels", 4}});
	open(app);
	click(app, "#connections-external");
	settle(app);
	CHECK(elements(app, "#connections-add")[0].at("visible") == false);
	const auto effects = [&app] { return app.call("externalEffect.list").at("effects"); };

	click(app, "#connections-add-external");
	REQUIRE(app.waitUntil([&] { return elements(app, "#add-bus.external").size() == 1; }));
	CHECK(elements(app, "#add-bus-title")[0].at("text") == "Add External Effect");
	const Json document = elements(app, "[data-i18n-help='help.dialog.addBus']");
	REQUIRE(document.size() == 1);
	CHECK(document[0].at("attributes").at("help").get<std::string>().find("hardware effect") != std::string::npos);
	click(app, "#bus-create"); // it needs a name
	CHECK(!elements(app, "#add-bus-message")[0].at("text").get<std::string>().empty());
	type(app, "#bus-name", "Tank & <spring>");
	choose(app, "#bus-format", "mono");
	click(app, "#bus-create");
	REQUIRE(app.waitUntil([&] { return effects().size() == 1; }));
	CHECK(effects()[0].at("name") == "Tank & <spring>");
	CHECK(effects()[0].at("sendPorts") == Json::array({""}));
	CHECK(effects()[0].at("returnPorts") == Json({"", ""}));

	const std::string row = ".connection-external[value=external1]";
	REQUIRE(app.waitUntil([&] { return elements(app, row).size() == 1; }));
	settle(app);
	CHECK(elements(app, row + " .external-name")[0].at("text") == "Tank & <spring>");
	// Sends play on outputs, returns come from inputs.
	choose(app, row + " .bus-port[side=sendPorts][speaker='1']", "Output 3");
	REQUIRE(app.waitUntil([&] { return effects()[0].at("sendPorts") == Json::array({"Output 3"}); }));
	settle(app);
	choose(app, row + " .bus-port[side=returnPorts][speaker='2']", "Input 4");
	REQUIRE(app.waitUntil([&] { return effects()[0].at("returnPorts") == Json({"", "Input 4"}); }));
	settle(app);

	// The value fields, also when another client changes them.
	const auto field = [&row](const char* name) { return row + " valuefield[field=" + name + "]"; };
	app.ui().click(std::nullopt, {field("delay"), 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "2.5");
	app.ui().key(std::nullopt, "Return");
	REQUIRE(app.waitUntil([&] { return effects()[0].at("delay") == 2.5; }));
	const auto shows = [&](const char* name, const std::string& text)
	{ return elements(app, field(name) + " .valuefield-text")[0].at("text") == text; };
	REQUIRE(app.waitUntil([&] { return shows("delay", "2.50 ms"); }));
	CHECK(elements(app, "#connections-message")[0].value("text", "").empty()); // nothing was refused
	app.call("externalEffect.set", {{"name", "Tank & <spring>"}, {"returnGain", -6.0}});
	REQUIRE(app.waitUntil([&] { return shows("returnGain", "-6.00 dB"); }));
	settle(app);

	// A drag sends its last value once, as each command writes the settings file, and neither it nor another client's
	// change reads the project. The other pages leave them alone.
	REQUIRE(!app.lua()
			.run(R"lua(
		externalCalls = {}
		for _, command in ipairs({{"project", "get"}, {"externalEffect", "set"}, {"audio", "ports"}}) do
			local group, name = gnubase[command[1]], command[2]
			local run = group[name]
			externalCalls[name] = 0
			group[name] = function(...)
				externalCalls[name] = externalCalls[name] + 1
				return run(...)
			end
		end
		local settingsGet = gnubase.settings.get
		midiDeviceReads = 0
		gnubase.settings.get = function(parameters, ...)
			if parameters and parameters.key == "midi.devices" then midiDeviceReads = midiDeviceReads + 1 end
			return settingsGet(parameters, ...)
		end
	)lua",
				"count the page's commands")
			.has_value());
	app.ui().drag(std::nullopt, {field("sendGain"), 0, std::nullopt}, {"#connections-external", 0, std::nullopt});
	const std::string dragged = elements(app, field("sendGain") + " .valuefield-text")[0].at("text").get<std::string>();
	CHECK(std::stod(dragged) > 0.0);
	REQUIRE(
		app.waitUntil([&] { return std::abs(effects()[0].at("sendGain").get<double>() - std::stod(dragged)) < 0.01; }));
	settle(app);
	CHECK(shows("sendGain", dragged));
	CHECK(!app.lua().run("assert(externalCalls.set == 1, externalCalls.set)", "one command per drag").has_value());
	CHECK(!app.lua().run("assert(midiDeviceReads == 0, midiDeviceReads)", "no MIDI device reads").has_value());
	app.call("externalEffect.set", {{"name", "Tank & <spring>"}, {"sendGain", 0.0}});
	REQUIRE(app.waitUntil([&] { return shows("sendGain", "0.00 dB"); }));
	CHECK(!app.lua().run("assert(externalCalls.get == 0, externalCalls.get)", "no project reads").has_value());
	CHECK(!app.lua().run("assert(midiDeviceReads == 0, midiDeviceReads)", "no MIDI device reads").has_value());
	click(app, "#connections-inputs");
	settle(app);
	REQUIRE(!app.lua().run("externalCalls.get, externalCalls.ports = 0, 0", "count again").has_value());
	app.call("externalEffect.set", {{"name", "Tank & <spring>"}, {"sendGain", 1.0}});
	settle(app);
	CHECK(!app.lua()
			.run("assert(externalCalls.get == 0 and externalCalls.ports == 0)", "no refresh of another page")
			.has_value());
	click(app, "#connections-external");
	REQUIRE(app.waitUntil([&] { return shows("sendGain", "1.00 dB"); }));
	settle(app);

	// Measure Delay says why it failed: at once, and at the end of its job, as nothing comes back here.
	const auto message = [&app] { return elements(app, "#connections-message")[0].value("text", std::string()); };
	click(app, row + " .external-measure");
	CHECK(message().find("isn't running") != std::string::npos);
	app.call("audio.start");
	settle(app);
	click(app, row + " .external-measure");
	CHECK(message() == "Measuring the delay of Tank & <spring>...");
	REQUIRE(app.waitUntil([&] { return message().find("no signal came back") != std::string::npos; }));
	app.call("audio.stop");
	settle(app);
	// The loopback brings the click back, without a delay of its own, and nothing is left to tell.
	app.call("audio.setDevice",
		{{"blockSize", 64}, {"inputChannels", 4}, {"outputChannels", 4}, {"inputLatency", 100}, {"outputLatency", 156},
			{"loopback", true}});
	app.call("externalEffect.set", {{"name", "Tank & <spring>"}, {"returnPorts", {"", "Input 3"}}});
	app.call("audio.start");
	settle(app);
	click(app, row + " .external-measure");
	REQUIRE(app.waitUntil([&] { return effects()[0].at("delay") == 0.0 && shows("delay", "0.00 ms"); }));
	REQUIRE(app.waitUntil([&] { return message().empty(); }));
	app.call("audio.stop");
	settle(app);

	// Backspace in a value field leaves the effect alone, on its row it removes it.
	click(app, field("sendGain"));
	app.ui().key(std::nullopt, "Backspace");
	settle(app);
	CHECK(effects().size() == 1);
	click(app, row + " .external-name");
	app.ui().key(std::nullopt, "Backspace");
	REQUIRE(app.waitUntil([&] { return elements(app, row).empty(); }));
	CHECK(effects().empty());
}

TEST_CASE(
	"Audio Connections associates an external effect with a MIDI device and Measure Delay opens its window", "[ui]")
{
	test::UiApp app({1000, 680});
	app.call("audio.setDevice",
		{{"blockSize", 64}, {"inputChannels", 4}, {"outputChannels", 4}, {"inputLatency", 100}, {"outputLatency", 156},
			{"loopback", true}});
	app.call("midiDevice.install", {{"name", "Synth"}});
	app.call("midiDevice.install", {{"name", "Rack"}});
	open(app);
	click(app, "#connections-external");
	settle(app);
	const auto effects = [&app] { return app.call("externalEffect.list").at("effects"); };

	// Add External Effect offers the installed devices by name.
	click(app, "#connections-add-external");
	REQUIRE(app.waitUntil([&] { return elements(app, "#add-bus.external").size() == 1; }));
	const Json choices = test::selectOptions(app, "#bus-midi-device");
	REQUIRE(choices.size() == 3);
	CHECK(choices[0].at("value") == "");
	CHECK(choices[0].at("text") == "None");
	CHECK(choices[1].at("value") == "Rack");
	CHECK(choices[2].at("value") == "Synth");
	type(app, "#bus-name", "Tank");
	choose(app, "#bus-midi-device", "Rack");
	click(app, "#bus-create");
	REQUIRE(app.waitUntil([&] { return effects().size() == 1; }));
	CHECK(effects()[0].at("midiDevice") == "Rack");

	// The page's row changes the association and shows a device that is no longer installed.
	const std::string row = ".connection-external[value=external1]";
	const std::string device = row + " select.external-midi-device";
	REQUIRE(app.waitUntil([&] { return elements(app, device).size() == 1; }));
	settle(app);
	CHECK(test::selectedOption(app, device) == "Rack");
	choose(app, device, "Synth");
	REQUIRE(app.waitUntil([&] { return effects()[0].at("midiDevice") == "Synth"; }));
	settle(app);
	app.call("midiDevice.remove", {{"name", "Synth"}});
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, device) == "Synth (not installed)"; }));
	CHECK(effects()[0].at("midiDevice") == "Synth");
	choose(app, device, "");
	REQUIRE(app.waitUntil([&] { return effects()[0].at("midiDevice").get<std::string>().empty(); }));
	settle(app);
	choose(app, device, "Rack");
	REQUIRE(app.waitUntil([&] { return effects()[0].at("midiDevice") == "Rack"; }));
	settle(app);
	// Another client's new device appears in the selector.
	app.call("midiDevice.install", {{"name", "Desk"}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json list = test::selectOptions(app, device);
			return std::any_of(
				list.begin(), list.end(), [](const Json& option) { return option.at("value") == "Desk"; });
		}));
	app.call("midiDevice.remove", {{"name", "Desk"}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json list = test::selectOptions(app, device);
			return std::none_of(
				list.begin(), list.end(), [](const Json& option) { return option.at("value") == "Desk"; });
		}));

	// Measure Delay opens the associated MIDI device's window, unless that device isn't installed.
	app.call("externalEffect.set", {{"name", "Tank"}, {"sendPorts", {"Output 3"}}, {"returnPorts", {"Input 3"}}});
	app.call("audio.start");
	settle(app);
	const auto message = [&app] { return elements(app, "#connections-message")[0].value("text", std::string()); };
	app.call("midiDevice.remove", {{"name", "Rack"}});
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, device) == "Rack (not installed)"; }));
	settle(app);
	click(app, row + " .external-measure");
	REQUIRE(app.waitUntil([&] { return message().empty(); }));
	settle(app);
	CHECK(app.shell().find(app.appUi().devicePanelWindow()) == nullptr);
	app.call("midiDevice.install", {{"name", "Rack"}});
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, device) == "Rack"; }));
	settle(app);
	click(app, row + " .external-measure");
	REQUIRE(app.waitUntil([&] { return app.shell().find(app.appUi().devicePanelWindow()) != nullptr; }));
	const ui::WindowId panel = app.appUi().devicePanelWindow();
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json title = app.ui().dom(panel, "#device-panel-title", 0).at("elements");
			return title.size() == 1 && title[0].at("text") == "Rack";
		}));
	app.call("audio.stop");
	settle(app);
}

TEST_CASE("the row of an external effect or instrument sets up its MIDI device, output and sync", "[ui]")
{
	const bool instruments = GENERATE(false, true);
	CAPTURE(instruments);
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Synth");
	backend->addLoopback("Drums");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	test::UiApp app({1000, 680}, std::move(backends));
	app.call("midi.setPort", {{"id", "Synth"}, {"input", false}, {"showAs", "Stage <Synth>"}});
	const std::string group = instruments ? "externalInstrument" : "externalEffect";
	const auto items = [&] { return app.call(group + ".list").at(instruments ? "instruments" : "effects"); };
	const auto devices = [&app] { return app.call("settings.get", {{"key", "midi.devices"}}).at("value"); };
	const auto destinations = [&app](const char* kind) { return app.call("sync.get").at(kind).at("ports"); };
	open(app);
	click(app, instruments ? "#connections-external-instruments" : "#connections-external");
	settle(app);

	// The Add dialog's Create Device installs a device with its output, and the dialog then associates it (p. 46).
	click(app, instruments ? "#connections-add-instrument" : "#connections-add-external");
	REQUIRE(app.waitUntil([&] { return elements(app, "#bus-create-device").size() == 1; }));
	type(app, "#bus-name", "Lead & <brass>");
	click(app, "#bus-create-device");
	REQUIRE(app.waitUntil([&] { return elements(app, "#create-midi-device").size() == 1; }));
	click(app, "#new-device-create"); // it needs a name
	CHECK(!elements(app, "#create-midi-device-message")[0].at("text").get<std::string>().empty());
	CHECK(devices().empty());
	type(app, "#new-device-name", "Rack & <1>");
	choose(app, "#new-device-template", "gm");
	choose(app, "#new-device-output", "dummy/out/Synth");
	click(app, "#new-device-create");
	REQUIRE(app.waitUntil([&] { return elements(app, "#create-midi-device").empty(); }));
	CHECK(devices().at("Rack & <1>").at("output") == "dummy/out/Synth");
	CHECK(devices().at("Rack & <1>").at("banks").size() == 1);
	CHECK(items().empty());
	CHECK(test::selectedOption(app, "#bus-midi-device") == "Rack & <1>");
	click(app, "#bus-create");
	REQUIRE(app.waitUntil([&] { return items().size() == 1; }));
	CHECK(items()[0].at("midiDevice") == "Rack & <1>");

	// The row has the device's output, with the clock and the timecode that go there.
	const std::string row = instruments ? "[value=instrument1]" : "[value=external1]";
	const std::string device = row + " .external-midi-device";
	const std::string output = row + " .external-midi-output";
	const auto sync = [&row](const char* kind) { return row + " .external-sync[sync=" + kind + "]"; };
	const auto has = [&app](const std::string& selector, const char* attribute)
	{ return elements(app, selector)[0].at("attributes").contains(attribute); };
	REQUIRE(app.waitUntil([&] { return elements(app, output).size() == 1; }));
	settle(app);
	CHECK(test::selectedOption(app, device) == "Rack & <1>");
	CHECK(test::selectedOption(app, output) == "Stage <Synth>");
	CHECK(!has(sync("midiClock"), "checked"));
	app.call("sync.set", {{"midiClock", {{"ports", {"dummy/out/Drums"}}}}});
	settle(app);
	click(app, sync("midiClock"));
	REQUIRE(app.waitUntil([&] { return destinations("midiClock") == Json({"dummy/out/Drums", "dummy/out/Synth"}); }));
	CHECK(destinations("mtc").empty());
	settle(app);
	click(app, sync("mtc"));
	REQUIRE(app.waitUntil([&] { return destinations("mtc") == Json::array({"dummy/out/Synth"}); }));
	settle(app);
	CHECK(has(sync("midiClock"), "checked"));
	CHECK(has(sync("mtc"), "checked"));
	click(app, sync("midiClock"));
	REQUIRE(app.waitUntil([&] { return destinations("midiClock") == Json::array({"dummy/out/Drums"}); }));
	settle(app);

	// Another output: the device keeps its patches, and the boxes show what goes there.
	choose(app, output, "dummy/out/Drums");
	REQUIRE(app.waitUntil([&] { return devices().at("Rack & <1>").at("output") == "dummy/out/Drums"; }));
	CHECK(devices().at("Rack & <1>").at("banks").size() == 1);
	REQUIRE(app.waitUntil([&] { return has(sync("midiClock"), "checked") && !has(sync("mtc"), "checked"); }));
	// What another client and the ports do shows too.
	app.call("sync.set", {{"mtc", {{"ports", {"dummy/out/Drums"}}}}});
	REQUIRE(app.waitUntil([&] { return has(sync("mtc"), "checked"); }));
	dummy.removeLoopback("Drums");
	app.call("midi.refresh");
	REQUIRE(
		app.waitUntil([&] { return test::selectedOption(app, output).find("(unavailable)") != std::string::npos; }));
	settle(app);

	// The row's own Create Device associates the new device with the effect or instrument.
	click(app, row + " .external-create-device");
	REQUIRE(app.waitUntil([&] { return elements(app, "#create-midi-device").size() == 1; }));
	CHECK(elements(app, "#new-device-name")[0].at("value") == "Lead & <brass>");
	click(app, "#new-device-create");
	REQUIRE(app.waitUntil([&] { return items()[0].at("midiDevice") == "Lead & <brass>"; }));
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, output) == "Not Connected"; }));
	CHECK(has(sync("midiClock"), "disabled"));
	// Without a device there is no output to choose.
	app.call(group + ".set", {{"name", "Lead & <brass>"}, {"midiDevice", ""}});
	REQUIRE(app.waitUntil([&] { return has(output, "disabled"); }));
	settle(app);

	click(app, row + " .external-device-manager");
	CHECK(app.waitUntil([&] { return elements(app, "#midi-devices").size() == 1; }));
}

TEST_CASE("Audio Connections keeps external effects as favorites and recalls them", "[ui]")
{
	test::UiApp app({1000, 680});
	const auto listed = [&app](const char* list) { return app.call("externalEffect.list").at(list); };
	app.call("externalEffect.add", {{"name", "Multi 100%"}, {"delay", 4.0}});
	app.call("externalEffect.add", {{"name", "Plate"}});
	open(app);
	click(app, "#connections-external");
	settle(app);
	const auto choice = [&](const std::string& item)
	{
		click(app, "#connections-favorites");
		REQUIRE(app.waitUntil([&] { return elements(app, "#connections-favorites-menu.open").size() == 1; }));
		click(app, item);
		settle(app);
	};
	choice("#external-favorite-add"); // nothing is selected
	CHECK(listed("favorites").empty());
	CHECK(!elements(app, "#connections-message")[0].at("text").get<std::string>().empty());
	click(app, "[external='Multi 100%'] .external-name");
	choice("#external-favorite-add");
	REQUIRE(listed("favorites").size() == 1);
	CHECK(listed("favorites")[0].at("name") == "Multi 100%");

	// Recalling it sets it up again.
	click(app, "[external='Multi 100%'] .bus-remove");
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-external").size() == 1; }));
	REQUIRE(elements(app, ".external-favorite").size() == 1);
	CHECK(elements(app, ".external-favorite")[0].at("text") == "Multi 100%");
	choice(".external-favorite");
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-external").size() == 2; }));
	CHECK(listed("effects")[0].at("delay") == 4.0);

	click(app, "#connections-favorites");
	REQUIRE(app.waitUntil([&] { return elements(app, "#connections-favorites-menu.open").size() == 1; }));
	app.ui().move(std::nullopt, {"#external-favorites-remove", 0, std::nullopt});
	click(app, ".external-favorite-remove");
	REQUIRE(app.waitUntil([&] { return elements(app, ".external-favorite").empty(); }));
	CHECK(listed("favorites").empty());
	CHECK(listed("effects").size() == 2);
}

TEST_CASE("Audio Connections shows an external effect the project misses and connects it", "[ui]")
{
	test::UiApp app({1000, 680});
	open(app);
	click(app, "#connections-external");
	settle(app);
	app.call("externalEffect.add", {{"name", "Plate"}});
	const Json channel = app.call("track.add", {{"type", "audio"}}).at("channel").at("id");
	app.call("plugin.insert", {{"channel", channel}, {"plugin", "external:Plate"}});
	app.call("externalEffect.remove", {{"name", "Plate"}});
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-external.missing").size() == 1; }));
	settle(app);
	CHECK(elements(app, ".missing .external-name")[0].at("text") == "Plate (Missing)");
	app.ui().click(std::nullopt, {".missing .external-name", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#connections-connect-external");
	REQUIRE(app.waitUntil([&] { return elements(app, "#add-bus.external").size() == 1; }));
	CHECK(elements(app, "#bus-name")[0].at("value") == "Plate");
	CHECK(elements(app, "#bus-name")[0].at("attributes").contains("disabled"));
	click(app, "#bus-create");
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-external:not(.missing)").size() == 1; }));
	CHECK(elements(app, ".connection-external.missing").empty());
	CHECK(app.call("externalEffect.list").at("missing").empty());

	// A missing one goes with the last slot that uses it.
	app.call("externalEffect.remove", {{"name", "Plate"}});
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-external.missing").size() == 1; }));
	app.call("plugin.remove", {{"slot", app.call("plugin.list", {{"channel", channel}}).at("slots")[0].at("id")}});
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-external").empty(); }));
}

TEST_CASE("Audio Connections sets up, edits, connects and removes external instruments", "[ui]")
{
	test::UiApp app({1000, 680});
	app.call("audio.setDevice", {{"inputChannels", 4}, {"outputChannels", 4}});
	app.call("midiDevice.install", {{"name", "Rack"}});
	open(app);
	click(app, "#connections-external-instruments");
	settle(app);
	// The controls of the other pages are gone.
	CHECK(elements(app, "#connections-add")[0].at("visible") == false);
	CHECK(elements(app, "#connections-add-external")[0].at("visible") == false);
	const auto instruments = [&app] { return app.call("externalInstrument.list").at("instruments"); };

	click(app, "#connections-add-instrument");
	REQUIRE(app.waitUntil([&] { return elements(app, "#add-bus.instrument").size() == 1; }));
	CHECK(elements(app, "#add-bus-title")[0].at("text") == "Add External Instrument");
	const Json document = elements(app, "[data-i18n-help='help.dialog.addBus']");
	REQUIRE(document.size() == 1);
	CHECK(document[0].at("attributes").at("help").get<std::string>().find("hardware instrument") != std::string::npos);
	// An instrument has returns only, mono and stereo ones, so there is no send to configure.
	CHECK(elements(app, "#bus-format")[0].at("visible") == false);
	CHECK(elements(app, "#bus-return-format")[0].at("visible") == false);
	const auto enter = [&app](const std::string& field, const std::string& text)
	{
		app.ui().click(std::nullopt, {field, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
		app.ui().key(std::nullopt, "Return");
	};
	click(app, "#bus-create"); // it needs a name
	CHECK(!elements(app, "#add-bus-message")[0].at("text").get<std::string>().empty());
	type(app, "#bus-name", "Lead & <brass>");
	choose(app, "#bus-midi-device", "Rack");
	enter("#bus-stereo-returns", "0");
	click(app, "#bus-create");
	CHECK(elements(app, "#add-bus-message")[0].at("text") == "An external instrument needs at least one return.");
	CHECK(instruments().empty());
	enter("#bus-mono-returns", "1");
	click(app, "#bus-create");
	REQUIRE(app.waitUntil([&] { return instruments().size() == 1; }));
	CHECK(instruments()[0].at("name") == "Lead & <brass>");
	CHECK(instruments()[0].at("returnPorts") == Json::array({""}));
	CHECK(instruments()[0].at("furtherReturns").empty());
	CHECK(instruments()[0].at("delay") == 0.0);
	CHECK(instruments()[0].at("midiDevice") == "Rack");

	const std::string row = ".connection-instrument[value=instrument1]";
	REQUIRE(app.waitUntil([&] { return elements(app, row).size() == 1; }));
	settle(app);
	CHECK(elements(app, row + " .instrument-name")[0].at("text") == "Lead & <brass>");
	// Returns come in on the device's inputs.
	choose(app, row + " .bus-port[side=returnPorts][speaker='1']", "Input 3");
	REQUIRE(app.waitUntil([&] { return instruments()[0].at("returnPorts") == Json::array({"Input 3"}); }));
	settle(app);

	// The value fields, also when another client changes them.
	const auto field = [&row](const char* name) { return row + " valuefield[field=" + name + "]"; };
	app.ui().click(std::nullopt, {field("delay"), 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "2.5");
	app.ui().key(std::nullopt, "Return");
	REQUIRE(app.waitUntil([&] { return instruments()[0].at("delay") == 2.5; }));
	const auto shows = [&](const char* name, const std::string& text)
	{ return elements(app, field(name) + " .valuefield-text")[0].at("text") == text; };
	REQUIRE(app.waitUntil([&] { return shows("delay", "2.50 ms"); }));
	CHECK(elements(app, "#connections-message")[0].value("text", "").empty()); // nothing was refused
	app.call("externalInstrument.set", {{"name", "Lead & <brass>"}, {"returnGain", -6.0}});
	REQUIRE(app.waitUntil([&] { return shows("returnGain", "-6.00 dB"); }));
	settle(app);

	// A drag sends its last value once, as each command writes the settings file, and neither it nor another
	// client's change reads the project.
	REQUIRE(!app.lua()
			.run(R"lua(
		projectReads, settingReads = 0, 0
		local projectGet = gnubase.project.get
		gnubase.project.get = function(...)
			projectReads = projectReads + 1
			return projectGet(...)
		end
		local settingsGet = gnubase.settings.get
		gnubase.settings.get = function(parameters, ...)
			if parameters == nil or parameters.key ~= "midi.devices" then settingReads = settingReads + 1 end
			return settingsGet(parameters, ...)
		end
	)lua",
				"count the page's reads")
			.has_value());
	app.ui().drag(
		std::nullopt, {field("returnGain"), 0, std::nullopt}, {"#connections-external-instruments", 0, std::nullopt});
	const std::string dragged =
		elements(app, field("returnGain") + " .valuefield-text")[0].at("text").get<std::string>();
	REQUIRE(app.waitUntil(
		[&] { return std::abs(instruments()[0].at("returnGain").get<double>() - std::stod(dragged)) < 0.01; }));
	settle(app);
	CHECK(shows("returnGain", dragged));
	CHECK(!app.lua().run("assert(projectReads == 0, projectReads)", "no project reads").has_value());
	CHECK(!app.lua().run("assert(settingReads == 0, settingReads)", "no settings reads").has_value());
	app.call("externalInstrument.set", {{"name", "Lead & <brass>"}, {"returnGain", 0.0}});
	REQUIRE(app.waitUntil([&] { return shows("returnGain", "0.00 dB"); }));

	// Backspace in a value field leaves the instrument alone, on its row it removes it.
	click(app, field("delay"));
	app.ui().key(std::nullopt, "Backspace");
	settle(app);
	CHECK(instruments().size() == 1);
	click(app, row + " .instrument-name");
	app.ui().key(std::nullopt, "Backspace");
	REQUIRE(app.waitUntil([&] { return elements(app, row).empty(); }));
	CHECK(instruments().empty());
}

TEST_CASE("Audio Connections connects each return of an external instrument and keeps instruments as favorites", "[ui]")
{
	test::UiApp app({1000, 680});
	app.call("audio.setDevice", {{"inputChannels", 4}, {"outputChannels", 4}});
	app.call("externalEffect.add", {{"name", "Plate"}});
	app.call("externalEffect.saveFavorite", {{"name", "Plate"}});
	open(app);
	click(app, "#connections-external-instruments");
	settle(app);
	const auto listed = [&app](const char* list) { return app.call("externalInstrument.list").at(list); };

	click(app, "#connections-add-instrument");
	REQUIRE(app.waitUntil([&] { return elements(app, "#add-bus.instrument").size() == 1; }));
	type(app, "#bus-name", "Brass");
	app.ui().click(std::nullopt, {"#bus-mono-returns", 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "2");
	app.ui().key(std::nullopt, "Return");
	click(app, "#bus-create");
	REQUIRE(app.waitUntil([&] { return listed("instruments").size() == 1; }));
	CHECK(listed("instruments")[0].at("returnPorts") == Json({"", ""}));
	CHECK(listed("instruments")[0].at("furtherReturns") == Json::array({Json::array({""}), Json::array({""})}));

	const std::string row = ".connection-instrument[value=instrument1]";
	REQUIRE(app.waitUntil([&] { return elements(app, row + " .bus-port").size() == 4; }));
	settle(app);
	const Json labels = elements(app, row + " .bus-speaker > span");
	REQUIRE(labels.size() == 4);
	CHECK(labels[1].at("text") == "Return 1, Channel 2");
	CHECK(labels[3].at("text") == "Return 3, Channel 1");
	choose(app, row + " .bus-port[return='0'][speaker='2']", "Input 2");
	REQUIRE(app.waitUntil([&] { return listed("instruments")[0].at("returnPorts") == Json({"", "Input 2"}); }));
	settle(app);
	choose(app, row + " .bus-port[return='2'][speaker='1']", "Input 4");
	const Json connected = Json::array({Json::array({""}), Json::array({"Input 4"})});
	REQUIRE(app.waitUntil([&] { return listed("instruments")[0].at("furtherReturns") == connected; }));
	settle(app);

	// The Favorites menu is the instruments' here: it has none yet, also not the effects'.
	const auto openFavorites = [&]
	{
		click(app, "#connections-favorites");
		REQUIRE(app.waitUntil([&] { return elements(app, "#connections-favorites-menu.open").size() == 1; }));
	};
	CHECK(elements(app, ".external-favorite").empty());
	openFavorites();
	CHECK(elements(app, "#external-favorite-add")[0].at("text") == "Add Selected Instrument to Favorites");
	click(app, "#external-favorite-add"); // nothing is selected
	settle(app);
	CHECK(listed("favorites").empty());
	CHECK(elements(app, "#connections-message")[0].at("text") == "Select an external instrument in the list first.");
	click(app, row + " .instrument-name");
	openFavorites();
	click(app, "#external-favorite-add");
	REQUIRE(app.waitUntil([&] { return elements(app, ".external-favorite").size() == 1; }));
	CHECK(listed("favorites")[0].at("furtherReturns") == connected);

	// Recalling it sets the instrument up again with all its returns.
	click(app, row + " .bus-remove");
	REQUIRE(app.waitUntil([&] { return elements(app, row).empty(); }));
	settle(app);
	openFavorites();
	click(app, ".external-favorite");
	REQUIRE(app.waitUntil([&] { return elements(app, row + " .bus-port").size() == 4; }));
	CHECK(listed("instruments")[0].at("furtherReturns") == connected);
	settle(app);
	openFavorites();
	app.ui().move(std::nullopt, {"#external-favorites-remove", 0, std::nullopt});
	click(app, ".external-favorite-remove");
	REQUIRE(app.waitUntil([&] { return elements(app, ".external-favorite").empty(); }));
	CHECK(listed("favorites").empty());
	CHECK(listed("instruments").size() == 1);
	CHECK(app.call("externalEffect.list").at("favorites").size() == 1);
}

TEST_CASE("Audio Connections shows an external instrument the project misses and connects it", "[ui]")
{
	test::UiApp app({1000, 680});
	app.call("midiDevice.install", {{"name", "Rack"}});
	open(app);
	click(app, "#connections-external-instruments");
	settle(app);
	app.call("externalInstrument.add", {{"name", "Lead"}});
	const Json channel = app.call("track.add", {{"type", "instrument"}}).at("channel").at("id");
	app.call("channel.set", {{"channel", channel}, {"instrument", "externalInstrument:Lead"}});
	app.call("externalInstrument.remove", {{"name", "Lead"}});
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-instrument.missing").size() == 1; }));
	settle(app);
	CHECK(elements(app, ".missing .instrument-name")[0].at("text") == "Lead (Missing)");
	app.ui().click(std::nullopt, {".missing .instrument-name", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, "#connections-connect-instrument");
	REQUIRE(app.waitUntil([&] { return elements(app, "#add-bus.instrument").size() == 1; }));
	CHECK(elements(app, "#bus-name")[0].at("value") == "Lead");
	CHECK(elements(app, "#bus-name")[0].at("attributes").contains("disabled"));
	click(app, "#bus-create");
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-instrument:not(.missing)").size() == 1; }));
	CHECK(elements(app, ".connection-instrument.missing").empty());
	CHECK(app.call("externalInstrument.list").at("missing").empty());

	// A missing one goes with the last track that plays it.
	app.call("externalInstrument.remove", {{"name", "Lead"}});
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-instrument.missing").size() == 1; }));
	app.call("channel.set", {{"channel", channel}, {"instrument", ""}});
	REQUIRE(app.waitUntil([&] { return elements(app, ".connection-instrument").empty(); }));
}

TEST_CASE("Audio Connections keeps a drag in a value field while the dialog refreshes in full", "[ui]")
{
	test::UiApp app({1000, 680});
	app.call("audio.setDevice", {{"inputChannels", 4}, {"outputChannels", 4}});
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json audio = app.call("track.add", {{"type", "audio"}, {"name", "Guitar"}});
	open(app);
	app.call("externalEffect.add", {{"name", "Tank"}});
	app.call("externalInstrument.add", {{"name", "Horn"}});

	// A renamed track changes, which refreshes the whole dialog: the rows of both hardware pages stay as they are, so
	// a drag that runs doesn't end in its value field or in an open drop-down.
	int renames = 0;
	const auto rename = [&]
	{
		app.call("track.set", {{"track", audio.at("track").at("id")}, {"name", "Guitar " + std::to_string(++renames)}});
		settle(app);
	};
	const auto text = [&](const std::string& selector)
	{ return elements(app, selector + " .valuefield-text")[0].at("text").get<std::string>(); };
	const auto centre = [&](const std::string& selector)
	{
		const Json box = elements(app, selector)[0].at("box");
		return ui::Point{box.at("x").get<int>() + (box.at("width").get<int>() / 2),
			box.at("y").get<int>() + (box.at("height").get<int>() / 2)};
	};
	const auto keepsDrag = [&](const std::string& page, const std::string& field, const std::function<Json()>& entry)
	{
		CAPTURE(page);
		click(app, page);
		settle(app);
		REQUIRE(app.waitUntil([&] { return elements(app, field).size() == 1; }));
		// A value field drags vertically: up goes up.
		const ui::Point at = centre(field);
		app.ui().press(std::nullopt, {field, 0, std::nullopt}, ui::MouseButton::Left);
		app.ui().move(std::nullopt, {"", 0, ui::Point{at.x, at.y - 12}});
		const std::string started = text(field);
		CHECK(started != "0.00 dB"); // the drag moved the value
		rename();
		CHECK(elements(app, field).size() == 1); // the row stayed, so the drag goes on
		app.ui().move(std::nullopt, {"", 0, ui::Point{at.x, at.y - 24}});
		const std::string dragged = text(field);
		CHECK(dragged != started);
		CHECK(dragged != "0.00 dB");
		app.ui().release(std::nullopt, {"", 0, ui::Point{at.x, at.y - 24}}, ui::MouseButton::Left);
		REQUIRE(app.waitUntil(
			[&] { return std::abs(entry().at("returnGain").get<double>() - std::stod(dragged)) < 0.01; }));
		settle(app);
		CHECK(text(field) == dragged);
	};
	keepsDrag("#connections-external", ".connection-external[value=external1] valuefield[field=returnGain]",
		[&] { return app.call("externalEffect.list").at("effects")[0]; });
	keepsDrag("#connections-external-instruments",
		".connection-instrument[value=instrument1] valuefield[field=returnGain]",
		[&] { return app.call("externalInstrument.list").at("instruments")[0]; });
}
