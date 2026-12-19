// SPDX-License-Identifier: GPL-3.0-or-later
// Registered (RPN) and assignable (NRPN) controllers in the engine (#177, docs/features/controller-lanes.md, reference
// manual p. 1165): controller events of their types, how they play and export as MIDI 1.0 control changes, the lanes
// that show them and the user setting of those the MIDI Controller Setup shows. tests/controllerlanes_ui_tests.cpp
// drives them in the app.
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/midi/midivalues.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_bar = 4 * time::g_ticksPerQuarter;

	struct Fixture
	{
		Fixture()
		{
			track = call("track.add", {{"type", "instrument"}}).at("track").at("id").get<uint64_t>();
			part = call("midiPart.add", {{"track", track}, {"position", 0}, {"length", g_bar}})
					   .at("part")
					   .at("id")
					   .get<uint64_t>();
		}

		Json call(const std::string& command, Json parameters = Json::object())
		{
			const engine::Result result = client.call(command, std::move(parameters));
			INFO(command << " failed: " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string fails(const std::string& command, Json parameters)
		{
			const engine::Result result = client.call(command, std::move(parameters));
			INFO(command << " succeeded: " << result.value.dump());
			REQUIRE(!result.ok());
			return result.error;
		}

		Json controllers()
		{
			const Json project = call("project.get");
			for (const Json& each : project.at("midiParts"))
				if (each.at("id") == part)
					return each.at("controllers");
			return nullptr;
		}

		// The controller events the snapshot renders: a registered or assignable controller is one event, which the
		// sequencer plays as its four control changes (tests/midieffects_tests.cpp).
		std::vector<engine::RenderController> rendered()
		{
			return engine.renderSnapshots().acquire().channels.at(0).controllers;
		}

		engine::Engine engine;
		engine::Client client{engine};
		uint64_t track = 0;
		uint64_t part = 0;
	};

	// Bank 2, index 3: the parameter number's MSB and LSB.
	constexpr int g_number = (2 * 128) + 3;
}

TEST_CASE("registered and assignable controllers are controller events with numbers 0 to 16383", "[unit]")
{
	Fixture f;
	const Json added = f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "registered"}, {"number", 16383}, {"value", 0.5}, {"channel", 2}},
					{{"position", 10}, {"type", "assignable"}, {"number", 0}, {"value", 1.0}}}}});
	const Json events = f.controllers();
	REQUIRE(events.size() == 2);
	CHECK(events.at(0).at("type") == "registered");
	CHECK(events.at(0).at("number") == 16383);
	CHECK(events.at(0).at("value").get<double>() == Approx(0.5));
	CHECK(events.at(0).at("channel") == 2);
	CHECK(events.at(1).at("type") == "assignable");

	CHECK_THAT(f.fails("controller.add",
				   {{"part", f.part},
					   {"controllers", {{{"position", 0}, {"type", "assignable"}, {"number", 16384}, {"value", 0}}}}}),
		ContainsSubstring("number"));
	CHECK_THAT(f.fails("controller.add",
				   {{"part", f.part},
					   {"controllers", {{{"position", 0}, {"type", "controller"}, {"number", 128}, {"value", 0}}}}}),
		ContainsSubstring("number"));
	// controller.set takes their numbers as controller.add does, and refuses fields they don't have.
	const uint64_t id = added.at("controllers").at(1).at("id").get<uint64_t>();
	f.call("controller.set", {{"part", f.part}, {"controllers", {{{"id", id}, {"number", 300}}}}});
	CHECK(f.controllers().at(1).at("number") == 300);
	CHECK_THAT(f.fails("controller.set", {{"part", f.part}, {"controllers", {{{"id", id}, {"bank", 1}}}}}),
		ContainsSubstring("doesn't apply"));
}

TEST_CASE("registered and assignable controllers are saved with the project", "[integration]")
{
	const test::TempDir dir;
	Fixture f;
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "registered"}, {"number", g_number}, {"value", 0.25}},
					{{"position", 10}, {"type", "assignable"}, {"number", 16383}, {"value", 0.75}}}}});
	const Json before = f.controllers();
	const std::string file = (dir.path() / "song.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.load", {{"path", file}});
	f.part = f.call("project.get").at("midiParts").at(0).at("id").get<uint64_t>();
	CHECK(f.controllers() == before);
}

TEST_CASE(
	"registered and assignable controllers render as one event each, with their number and 32-bit value", "[unit]")
{
	// They play as MIDI 1.0's RPN (101, 100) and NRPN (99, 98) numbers, then the value's 14 bits as data entry MSB and
	// LSB (6, 38), when the track's sequencer hands its events on (tests/midieffects_tests.cpp); in between, the MIDI
	// effects see each as one event.
	Fixture f;
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "registered"}, {"number", g_number}, {"value", 0.5}},
					{{"position", 10}, {"type", "assignable"}, {"number", g_number}, {"value", 1.0}}}}});
	const std::vector<engine::RenderController> events = f.rendered();
	REQUIRE(events.size() == 2);
	CHECK(events[0].type == engine::ControllerType::Registered);
	CHECK(events[0].number == g_number);
	CHECK(events[0].value / 4294967295.0 == Approx(0.5));
	CHECK(events[1].type == engine::ControllerType::Assignable);
	CHECK(events[1].number == g_number);
	CHECK(events[1].value == 0xFFFFFFFFU);
}

TEST_CASE("MIDI file export writes registered and assignable controllers as control changes", "[integration]")
{
	const test::TempDir dir;
	Fixture f;
	f.call("controller.add",
		{{"part", f.part},
			{"controllers", {{{"position", 0}, {"type", "assignable"}, {"number", g_number}, {"value", 0.5}}}}});
	const auto path = dir.path() / "song.mid";
	f.call("midiFile.export", {{"path", path.u8string()}, {"type", 0}});
	std::ifstream file(path, std::ios::binary);
	const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	// A control change on channel 1, then running status, each after a delta of 0.
	const std::vector<uint8_t> expected = {0xB0, 99, 2, 0, 98, 3, 0, 6, 64, 0, 38, 0};
	CHECK(std::search(bytes.begin(), bytes.end(), expected.begin(), expected.end()) != bytes.end());
}

TEST_CASE("controller lanes show and draw registered and assignable controllers", "[unit]")
{
	Fixture f;
	f.call("editor.open", {{"editor", "window"}, {"parts", {f.part}}});
	const Json view = f.call("editor.set",
		{{"editor", "window"},
			{"lanes", {{{"type", "registered"}, {"number", 16383}}, {{"type", "assignable"}, {"number", 5}}}}});
	CHECK(view.at("lanes").at(0) == Json{{"type", "registered"}, {"number", 16383}});
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "assignable"}, {"number", 16384}}}}}),
		ContainsSubstring("lanes[0].number must be 0 to 16383"));
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"lanes", {{{"type", "controller"}, {"number", 128}}}}}),
		ContainsSubstring("lanes[0].number must be 0 to 127"));

	// The line tool replaces the lane's events of that number only.
	f.call("controller.add",
		{{"part", f.part},
			{"controllers",
				{{{"position", 0}, {"type", "assignable"}, {"number", 6}, {"value", 0.0}},
					{{"position", 0}, {"type", "assignable"}, {"number", g_number}, {"value", 0.0}}}}});
	const Json drawn = f.call("controller.line",
		{{"part", f.part}, {"lane", {{"type", "assignable"}, {"number", g_number}}}, {"mode", "line"},
			{"from", {{"position", 0}, {"value", 0.0}}}, {"to", {{"position", 100}, {"value", 1.0}}}, {"density", 50}});
	CHECK(drawn.at("removed").size() == 1);
	CHECK(drawn.at("controllers").size() == 3);
	for (const Json& event : drawn.at("controllers"))
		CHECK(event.at("number") == g_number);
	CHECK_THAT(f.fails("controller.line",
				   {{"part", f.part}, {"lane", {{"type", "registered"}, {"number", 16384}}}, {"mode", "line"},
					   {"from", {{"position", 0}, {"value", 0.0}}}, {"to", {{"position", 100}, {"value", 1.0}}}}),
		ContainsSubstring("lane.number must be 0 to 16383"));

	// Copied CC events paste onto a registered lane as its events.
	f.call(
		"controller.add", {{"part", f.part}, {"controllers", {{{"position", 200}, {"number", 7}, {"value", 0.25}}}}});
	Json cc;
	for (const Json& each : f.controllers())
		if (each.at("type") == "controller")
			cc = each;
	f.call("controller.copy", {{"copies", {{{"part", f.part}, {"controllers", {cc.at("id")}}}}}});
	f.call("controller.paste",
		{{"part", f.part}, {"lane", {{"type", "registered"}, {"number", 16383}}}, {"position", 300}});
	const Json events = f.controllers();
	CHECK(std::any_of(events.begin(), events.end(), [](const Json& each)
		{ return each.at("type") == "registered" && each.at("number") == 16383 && each.at("position") == 300; }));
}

TEST_CASE(
	"ui.parameterControllers takes the registered and assignable controllers the MIDI Controller Setup shows", "[unit]")
{
	// #177, reference manual p. 1165: none by default.
	engine::Engine engine;
	engine::Client client(engine);
	const auto get = [&client]
	{ return client.call("settings.get", {{"key", "ui.parameterControllers"}}).value.at("value"); };
	CHECK(get() == Json{{"registered", Json::array()}, {"assignable", Json::array()}});
	const auto set = [&client](const Json& value)
	{ return client.call("settings.set", {{"key", "ui.parameterControllers"}, {"value", value}}).ok(); };
	CHECK(set({{"registered", {0, 16383}}, {"assignable", {5}}}));
	CHECK_FALSE(set({{"registered", {16384}}, {"assignable", Json::array()}}));
	CHECK_FALSE(set({{"registered", {-1}}, {"assignable", Json::array()}}));
	CHECK_FALSE(set({{"controllers", {1}}}));
	CHECK(get() == Json{{"registered", {0, 16383}}, {"assignable", {5}}});
	// Lua's empty tables come as empty objects: where the setting takes a list, they are empty lists.
	CHECK(set({{"registered", Json::object()}, {"assignable", {5}}}));
	CHECK(get() == Json{{"registered", Json::array()}, {"assignable", {5}}});
	// Also among several settings at once.
	CHECK(client
			.call("settings.set",
				{{"values", {{"ui.parameterControllers", {{"registered", {1}}, {"assignable", Json::object()}}}}}})
			.ok());
	CHECK(get() == Json{{"registered", {1}}, {"assignable", Json::array()}});
	CHECK(client.call("settings.set", {{"key", "ui.hiddenControllers"}, {"value", Json::object()}}).ok());
}
