// SPDX-License-Identifier: GPL-3.0-or-later
// What the automation plays at the project cursor (#2874, reference manual pp. 871, 873): automation.values, its event,
// and the controls of the UI that follow it; and that the UI tells the engine when a control is let go (#2873, pp.
// 885, 894). Playback is driven offline: the dummy device isn't started, so audio.render advances it by exactly the
// frames given.
#include "engine/engine.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using engine::Json;

namespace
{
	Json run(engine::Client& client, const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	// A lane for a target of a track (or a bus, with key "bus") with points that play; its id.
	Json addLane(const std::function<Json(const std::string&, const Json&)>& call, const char* key, const Json& owner,
		const Json& target, const Json& points, bool write = false)
	{
		const Json lane =
			call("automationLane.add", {{key, owner}, {"target", target}, {"write", write}}).at("lane").at("id");
		call("automationPoint.add", {{"lane", lane}, {"points", points}});
		return lane;
	}

	Json point(int64_t position, double value, const char* shape = "linear")
	{
		return {{"position", position}, {"value", value}, {"shape", shape}};
	}

	// The value that automation.values has for a target of a channel or bus, or null.
	Json valueOf(const Json& values, const Json& target, const char* owner = "channel")
	{
		for (const Json& item : values.at("channels"))
			for (const Json& each : item.at("values"))
				if (item.contains(owner) && each.at("target") == target)
					return each.at("value");
		return nullptr;
	}

	Json volumeTarget()
	{
		return {{"type", "volume"}};
	}

	Json muteTarget()
	{
		return {{"type", "mute"}};
	}
}

TEST_CASE("automation.values gives what reading lanes play at the cursor and changes nothing", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	std::mutex mutex;
	std::vector<Json> announced;
	const engine::Listener listener(engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "automation.values")
				announced.push_back(event.data);
		});
	const auto events = [&]
	{
		const std::scoped_lock lock(mutex);
		return announced.size();
	};
	const auto last = [&]
	{
		const std::scoped_lock lock(mutex);
		return announced.empty() ? Json{{"channels", Json::array()}} : announced.back();
	};
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json& channel = track.at("channel");
	CHECK(run(client, "automation.values").at("channels").empty());
	CHECK(events() == 0); // nothing plays, nothing to say
	const auto call = [&](const std::string& command, const Json& parameters)
	{ return run(client, command, parameters); };
	const auto add = [&](const Json& target, const Json& points)
	{ return addLane(call, "track", track.at("id"), target, points); };
	const Json volume = add(volumeTarget(), {point(4800, 0.0, "step"), point(9600, -12.0, "step")});
	add(muteTarget(), {point(0, 0.0, "step"), point(9600, 1.0, "step")});
	const Json gain = {{"type", "strip"}, {"parameter", 0}};
	add(gain, {point(0, 0.0), point(9600, 6.0)});
	run(client, "channel.set", {{"channel", channel}, {"volume", -30.0}});

	SECTION("the query and the event follow the cursor while stopped")
	{
		const Json history = run(client, "history.get");
		const Json project = run(client, "project.get");
		run(client, "transport.locate", {{"position", 9600}});
		const Json values = run(client, "automation.values");
		CHECK(valueOf(values, volumeTarget()).get<double>() == Approx(-12.0));
		CHECK(valueOf(values, muteTarget()) == 1.0);
		CHECK(valueOf(values, gain).get<double>() == Approx(6.0));
		CHECK(last() == values);
		// The channel's keys as project.get has them, with the played values.
		const Json shown = values.at("channels").at(0).at("shown");
		CHECK(values.at("channels").at(0).at("channel") == channel);
		CHECK(shown.at("volume").get<double>() == Approx(-12.0));
		CHECK(shown.at("mute") == true);
		CHECK(shown.at("pre").at("gain").get<double>() == Approx(6.0));
		CHECK(!shown.contains("pan"));
		// The project stays as it is.
		CHECK(run(client, "history.get") == history);
		CHECK(run(client, "project.get") == project);
		// A locate to where the values are the same says nothing.
		const size_t before = events();
		run(client, "transport.locate", {{"position", 12000}});
		CHECK(events() == before);
	}

	SECTION("a changed curve, a suspended lane and a gap are announced")
	{
		run(client, "transport.locate", {{"position", 6000}});
		CHECK(valueOf(last(), volumeTarget()).get<double>() == Approx(0.0).margin(1e-9));
		call("automationPoint.add", {{"lane", volume}, {"points", Json::array({point(5000, -3.0, "step")})}});
		CHECK(valueOf(last(), volumeTarget()).get<double>() == Approx(-3.0));
		run(client, "history.undo");
		CHECK(valueOf(last(), volumeTarget()).get<double>() == Approx(0.0).margin(1e-9));
		run(client, "automationLane.set", {{"lane", volume}, {"suspendRead", true}});
		CHECK(valueOf(last(), volumeTarget()) == nullptr);
		CHECK(valueOf(last(), muteTarget()) == 0.0);
		run(client, "automationLane.set", {{"lane", volume}, {"suspendRead", false}});
		run(client, "automation.set", {{"suspendRead", {"volume"}}}); // of all lanes of the group
		CHECK(valueOf(last(), volumeTarget()) == nullptr);
		CHECK(valueOf(last(), muteTarget()) == 0.0);
		run(client, "automation.set", {{"suspendRead", Json::array()}});
		CHECK(valueOf(last(), volumeTarget()).get<double>() == Approx(0.0).margin(1e-9));
		run(client, "transport.locate", {{"position", 100}});
		CHECK(valueOf(last(), volumeTarget()).get<double>() == Approx(0.0).margin(1e-9));
		run(client, "automation.set", {{"virginTerritory", true}}); // now a gap before the first point
		CHECK(valueOf(last(), volumeTarget()) == nullptr);
		run(client, "project.new");
		CHECK(last().at("channels").empty());
	}

	SECTION("changed merge modes of a controller's part and lane are announced")
	{
		const Json midi = run(client, "track.add", {{"type", "instrument"}, {"timeBase", "linear"}}).at("track");
		const Json part = run(client, "midiPart.add", {{"track", midi.at("id")}, {"position", 0}, {"length", 48000}});
		run(client, "controller.add",
			{{"part", part.at("part").at("id")}, {"controllers", {{{"position", 0}, {"number", 1}, {"value", 0.75}}}}});
		const Json controller = {{"type", "controller"}, {"number", 1}};
		addLane(call, "track", midi.at("id"), controller, Json::array({point(0, 0.25, "step")}));
		run(client, "transport.locate", {{"position", 1000}});
		const auto plays = [&]
		{
			const Json values = last();
			for (const Json& item : values.at("channels"))
				for (const Json& each : item.at("values"))
					if (each.at("target").at("type") == "controller")
						return each.at("value").get<double>();
			return -1.0;
		};
		CHECK(plays() == Approx(0.75)); // Replace 1: the part's
		run(client, "ccAutomation.set", {{"globalMergeMode", "average"}});
		CHECK(plays() == Approx(0.5));
		run(client, "ccAutomation.loadDefault");
		CHECK(plays() == Approx(0.75));
	}

	SECTION("automation.syncValues announces the values while it plays, without the command log")
	{
		run(client, "transport.locate", {{"position", 0}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 4800}});
		const size_t before = events();
		const Json log = run(client, "engine.commandLog").at("commands");
		run(client, "automation.syncValues");
		CHECK(events() == before + 1);
		CHECK(valueOf(last(), gain).get<double>() > 1.0);
		run(client, "automation.syncValues");
		CHECK(events() == before + 1);
		const Json commands = run(client, "engine.commandLog").at("commands");
		CHECK(std::none_of(commands.begin(), commands.end(),
			[](const Json& command) { return command.at("command") == "automation.syncValues"; }));
		run(client, "transport.stop");
	}

	SECTION("a running device announces the values as it plays")
	{
		add({{"type", "pan"}}, {point(0, -1.0), point(480000000, 1.0)}); // moves for hours
		run(client, "audio.start");
		run(client, "transport.play");
		double before = -1.0;
		for (int announcement = 0; announcement < 5; ++announcement)
		{
			// The first ones waiting are from before the lane, without its value.
			const auto next = test::waitForEvent(client, "automation.values",
				[&](const Json& data)
				{
					const Json value = valueOf(data, {{"type", "pan"}});
					return value.is_number() && value.get<double>() > before;
				});
			REQUIRE(next.has_value());
			before = valueOf(next.value_or(Json()), {{"type", "pan"}}).get<double>();
		}
		run(client, "transport.stop");
		run(client, "audio.stop");
	}

	SECTION("a VCA fader's volume isn't in the value of the channel it controls, and a bus has its own")
	{
		const Json bus = run(client, "project.get").at("busses").at(0).at("id");
		addLane(call, "bus", bus, gain, Json::array({point(0, -6.0)}));
		const Json other = run(client, "track.add", {{"type", "audio"}}).at("track").at("channel");
		const Json group = run(client, "linkGroup.add", {{"channels", {channel, other}}}).at("group").at("id");
		const Json vca = run(client, "track.add", {{"type", "vca"}}).at("track").at("channel");
		run(client, "linkGroup.set", {{"group", group}, {"vca", vca}});
		run(client, "channel.set", {{"channel", vca}, {"volume", -10.0}});
		run(client, "transport.locate", {{"position", 9600}});
		const Json values = run(client, "automation.values");
		CHECK(valueOf(values, volumeTarget()).get<double>() == Approx(-12.0));
		CHECK(valueOf(values, gain, "bus").get<double>() == Approx(-6.0));
	}
}

TEST_CASE("automation.values shows the direct routing switches as their lanes play them", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json& channel = track.at("channel");
	const Json effect = run(client, "track.add", {{"type", "effect"}}).at("track").at("channel");
	run(client, "channel.set",
		{{"channel", channel}, {"directRouting", {{"routes", Json::array({{{"slot", 2}, {"destination", effect}}})}}}});
	const auto call = [&](const std::string& command, const Json& parameters)
	{ return run(client, command, parameters); };
	const auto shown = [&]
	{
		const Json channels = run(client, "automation.values").at("channels");
		return channels.empty() ? Json::object() : channels.at(0).at("shown");
	};
	const auto routing = [&]
	{
		const Json project = run(client, "project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id") == channel)
				return each.at("directRouting");
		return Json();
	};
	const auto add = [&](int slot, const Json& points)
	{ return addLane(call, "track", track.at("id"), {{"type", "directRoute"}, {"number", slot}}, points); };
	Json expected = routing();
	REQUIRE(expected.at("routes").at(1).at("destination") == effect);
	CHECK(!shown().contains("directRouting"));

	// Slot 1 has no lane: it plays its static switch, which is on. Slot 3 has no destination, so nothing plays there.
	const Json lane = add(2, {point(0, 0.0, "step"), point(9600, 1.0, "step")});
	add(3, Json::array({point(0, 1.0, "step")}));
	CHECK(shown().at("directRouting") == expected);
	run(client, "transport.locate", {{"position", 9600}});
	expected["routes"][1]["active"] = true;
	CHECK(shown().at("directRouting") == expected);
	CHECK(routing().at("routes").at(1).at("active") == false); // the static switch stays

	// One that switches slot 1 away, and none once the lanes don't read.
	add(1, {point(0, 1.0, "step"), point(9600, 0.0, "step")});
	expected["routes"][0]["active"] = false;
	CHECK(shown().at("directRouting") == expected);
	run(client, "automationLane.set", {{"lane", lane}, {"read", false}});
	expected["routes"][1]["active"] = false;
	CHECK(shown().at("directRouting") == expected);
	run(client, "automation.set", {{"suspendRead", {"others"}}});
	CHECK(!shown().contains("directRouting"));
}

TEST_CASE("automation.values shows a cue send's level as its lane plays it", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json& channel = track.at("channel");
	const Json cue = run(client, "cue.add", {{"format", "stereo"}, {"ports", {"Cue L", "Cue R"}}}).at("cue");
	run(client, "channel.set", {{"channel", channel}, {"cueSends", {{{"cue", 1}, {"on", true}, {"level", -3.0}}}}});
	const auto shown = [&]
	{
		const Json channels = run(client, "automation.values").at("channels");
		return channels.empty() ? Json::object() : channels.at(0).at("shown");
	};
	const auto level = [&]
	{
		const Json project = run(client, "project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id") == channel)
				return each.at("cueSends").at(0).at("level").get<double>();
		return 0.0;
	};
	// Nothing plays before a lane of a cue send's level reads: the channel's own is what the controls show.
	CHECK(!shown().contains("cueSends"));
	REQUIRE(cue.at("slot") == 1);
	const auto call = [&](const std::string& command, const Json& parameters)
	{ return run(client, command, parameters); };
	const Json lane = addLane(call, "track", track.at("id"), {{"type", "cueSendLevel"}, {"number", 1}},
		{point(0, -6.0, "step"), point(9600, -20.0, "step")});

	// The cue sends as channel.set's cueSends has them, with the level that the lane plays.
	CHECK(shown().at("cueSends").at(0).at("cue").get<int>() == 1);
	CHECK(shown().at("cueSends").at(0).at("level").get<double>() == Approx(-6.0));
	CHECK(shown().at("cueSends").at(0).at("on") == true);
	run(client, "transport.locate", {{"position", 9600}});
	CHECK(shown().at("cueSends").at(0).at("level").get<double>() == Approx(-20.0));
	CHECK(level() == Approx(-3.0)); // the static level stays

	// It goes away with the lane's read switch, and the controls show the static level again.
	run(client, "automationLane.set", {{"lane", lane}, {"read", false}});
	CHECK(!shown().contains("cueSends"));
}

TEST_CASE("automation.release lets go of controls without a value", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json& channel = track.at("channel");
	addLane([&](const std::string& command, const Json& parameters) { return run(client, command, parameters); },
		"track", track.at("id"), volumeTarget(), Json::array({point(0, 0.0)}), true);
	const auto writing = [&] { return !run(client, "automation.get").at("writingLanes").empty(); };
	const auto release = [&](const Json& control)
	{
		run(client, "history.transaction",
			{{"description", "Change Volume"}, {"merge", "drag 1"},
				{"commands", {{{"command", "automation.release"}, {"parameters", {{"controls", {control}}}}}}}});
	};
	const auto drag = [&](double value)
	{
		run(client, "history.transaction",
			{{"description", "Change Volume"}, {"merge", "drag 1"},
				{"commands",
					{{{"command", "channel.set"}, {"parameters", {{"channel", channel}, {"volume", value}}}}}}});
	};
	const auto position = [&] { return run(client, "history.get").at("position").get<int64_t>(); };
	run(client, "transport.set", {{"left", 0}, {"right", 24000}, {"cycle", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4800}});

	SECTION("in Touch mode the pass punches out and the curve returns, in the drag's undo step")
	{
		run(client, "automation.set", {{"writeMode", "touch"}});
		const int64_t before = position();
		drag(-12.0);
		run(client, "audio.render", {{"frames", 4800}});
		CHECK(writing());
		release({{"channel", channel}, {"pan", 0.0}}); // another control
		CHECK(writing());
		release({{"channel", channel}, {"volume", -99.0}}); // its value is ignored
		CHECK(!writing());
		CHECK(position() == before + 1);
		CHECK(run(client, "automation.values").at("channels").at(0).at("shown").at("volume").get<double>() ==
			Approx(0.0).margin(1e-9));
	}

	SECTION("in latch mode the pass goes on, and after a lap the lane writes again")
	{
		drag(-12.0);
		const Json history = run(client, "history.get");
		release({{"channel", channel}, {"target", volumeTarget()}});
		CHECK(run(client, "history.get") == history);
		CHECK(writing());
		run(client, "audio.render", {{"frames", 24000}});
		run(client, "automation.syncLaps");
		CHECK(!writing());
		drag(-6.0);
		CHECK(writing());
	}

	SECTION("in Touch mode a send's On and an equalizer band's On latch")
	{
		run(client, "automation.set", {{"writeMode", "touch"}});
		const Json sendOn = {{"type", "sendOn"}, {"number", 1}};
		const Json bandOn = {{"type", "strip"}, {"parameter", 11}};
		const auto add = [&](const Json& target)
		{
			return addLane([&](const std::string& command, const Json& given) { return run(client, command, given); },
				"track", track.at("id"), target, Json::array({point(0, 0.0, "step")}), true);
		};
		const Json lanes = Json::array({add(sendOn), add(bandOn)});
		run(client, "channel.set",
			{{"channel", channel}, {"sends", {{{"send", 1}, {"on", true}}}},
				{"eq", {{"bands", {{{"band", 1}, {"on", true}}}}}}, {"volume", -12.0}});
		CHECK(run(client, "automation.get").at("writingLanes").size() == 3);
		run(client, "audio.render", {{"frames", 4800}});
		release({{"channel", channel}, {"sends", {{{"send", 1}, {"on", true}}}},
			{"eq", {{"bands", {{{"band", 1}, {"on", true}}}}}}, {"volume", 0.0}});
		CHECK(run(client, "automation.get").at("writingLanes") == lanes); // the fader's lane punched out
	}

	SECTION("released with only a send's destination leaves the channel's passes alone")
	{
		run(client, "automation.set", {{"writeMode", "touch"}});
		drag(-12.0);
		REQUIRE(writing());
		run(client, "channel.set",
			{{"channel", channel}, {"sends", {{{"send", 1}, {"destination", 0}}}}, {"released", true}});
		CHECK(writing());
	}

	SECTION("a change with held false doesn't block the lane at the lap, as the generic remote's")
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", volumeTarget()}, {"value", -12.0}, {"held", false}});
		CHECK(writing());
		run(client, "audio.render", {{"frames", 24000}});
		run(client, "parameter.set",
			{{"channel", channel}, {"target", volumeTarget()}, {"value", -6.0}, {"held", false}});
		CHECK(writing());
	}
	run(client, "transport.stop");
}

TEST_CASE("linked channels move from the value that from gives, as the control that shows its automation did", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	const auto add = [&] { return run(client, "track.add", {{"type", "audio"}}).at("track").at("channel"); };
	const Json a = add();
	const Json b = add();
	const Json quick = add();
	run(client, "linkGroup.add", {{"channels", {a, b}}, {"pan", true}, {"eq", true}, {"dynamics", true}});
	const auto of = [&](const Json& channel)
	{
		const Json channels = run(client, "project.get").at("channels");
		const auto found =
			std::find_if(channels.begin(), channels.end(), [&](const Json& each) { return each.at("id") == channel; });
		return found != channels.end() ? *found : Json();
	};
	const auto set = [&](Json change, const Json& from)
	{
		change["channel"] = a;
		change["quickLink"] = Json::array({quick});
		change["from"] = from;
		run(client, "channel.set", change);
	};

	set({{"volume", -19.0}, {"pan", 0.5}}, {{"volume", -20.0}, {"pan", 0.25}});
	CHECK(of(a).at("volume") == -19.0);
	for (const Json& other : {b, quick})
	{
		CHECK(of(other).at("volume").get<double>() == Approx(1.0));
		CHECK(of(other).at("pan").get<double>() == Approx(0.25));
	}
	set({{"volume", -18.0}}, Json::object()); // without it from the static value
	CHECK(of(b).at("volume").get<double>() == Approx(2.0));

	// A threshold and a band's gain by as much, a switch as it is now also where its static value stays.
	const double threshold = of(b).at("strip").at("compressor").at("threshold").get<double>();
	run(client, "channel.set", {{"channel", b}, {"linked", false}, {"strip", {{"compressor", {{"on", true}}}}}});
	set({{"strip", {{"compressor", {{"threshold", -41.0}, {"on", false}}}}},
			{"eq", {{"bands", {{{"band", 2}, {"gain", 7.0}}}}}}},
		{{"strip", {{"compressor", {{"threshold", -40.0}, {"on", true}}}}},
			{"eq", {{"bands", {{{"band", 2}, {"gain", 4.0}}}}}}});
	CHECK(of(b).at("strip").at("compressor").at("threshold").get<double>() == Approx(threshold - 1.0));
	CHECK(of(b).at("strip").at("compressor").at("on") == false);
	CHECK(of(b).at("eq").at("bands").at(1).at("gain").get<double>() == Approx(3.0));

	set({{"sends", {{{"send", 3}, {"level", -9.0}}}}}, {{"sends", {{{"send", 3}, {"level", -6.0}}}}});
	CHECK(of(b).at("sends").at(2).at("level").get<double>() == Approx(-3.0));

	// A cue send's level by as much as it moved, from the level that its lane plays rather than the static one.
	run(client, "cue.add", {{"format", "stereo"}, {"ports", {"Cue L", "Cue R"}}});
	set({{"cueSends", {{{"cue", 1}, {"level", -9.0}}}}}, {{"cueSends", {{{"cue", 1}, {"level", -12.0}}}}});
	CHECK(of(quick).at("cueSends").at(0).at("level").get<double>() == Approx(3.0));
	CHECK(of(a).at("cueSends").at(0).at("level").get<double>() == Approx(-9.0));
	CHECK(of(b).at("cueSends").at(0).at("level").get<double>() == Approx(0.0)); // no group links cue sends

	run(client, "parameter.set",
		{{"channel", a}, {"target", volumeTarget()}, {"value", -30.0}, {"from", -29.0},
			{"quickLink", Json::array({quick})}});
	CHECK(of(b).at("volume").get<double>() == Approx(1.0));
	CHECK(of(quick).at("volume").get<double>() == Approx(1.0));
}

TEST_CASE("channel.set and bus.set write a section's static value where its lane plays another one", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const auto call = [&](const std::string& command, const Json& parameters)
	{ return run(client, command, parameters); };
	const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json bus = run(client, "project.get").at("busses").at(0).at("id");
	const bool onBus = GENERATE(false, true);
	const char* const owner = onBus ? "bus" : "track";
	const Json id = onBus ? bus : track.at("id");
	const Json on = {{"type", "strip"}, {"parameter", 60}}; // the compressor's
	const Json gain = {{"type", "strip"}, {"parameter", 0}};
	const Json lane = addLane(call, owner, id, on, Json::array({point(0, 1.0, "step")}), true);
	addLane(call, owner, id, gain, Json::array({point(0, 6.0)}), true);
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4800}});
	const auto set = [&](const Json& compressor)
	{
		run(client, onBus ? "bus.set" : "channel.set",
			{{onBus ? "bus" : "channel", onBus ? bus : track.at("channel")}, {"strip", {{"compressor", compressor}}},
				{"released", true}});
	};
	const auto writing = [&] { return run(client, "automation.get").at("writingLanes"); };
	set({{"threshold", -20.0}}); // names no parameter whose lane plays another value
	CHECK(writing().empty());
	set({{"on", false}}); // off already, but the lane plays on
	CHECK(writing() == Json::array({lane}));
	const Json lanes = run(client, "automationLane.list", {{owner, id}}).at("lanes");
	const auto written =
		std::find_if(lanes.begin(), lanes.end(), [&](const Json& each) { return each.at("id") == lane; });
	REQUIRE(written != lanes.end());
	CHECK(written->at("points").back().at("value") == 0.0);
	CHECK(valueOf(run(client, "automation.values"), on, onBus ? "bus" : "channel") == 0.0);
	run(client, "transport.stop");
}

namespace
{
	// The app with a write-enabled linear audio track, in the lower zone's mixer.
	struct App
	{
		test::UiApp app{{1200, 684}};
		Json track;
		Json channel;
		std::string strip;
		std::string fader;

		App()
		{
			app.appUi().showProject();
			app.call("audio.setDevice", {{"blockSize", 64}});
			track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
			channel = track.at("channel");
			track = track.at("id");
			app.appUi().docking().open("mixer");
			strip = "#lower-zone .mixer-channel[channel=" + channel.dump() + "]";
			fader = strip + " fader";
			REQUIRE(app.waitUntil([&] { return count(fader) == 1; }));
		}

		// Shows a section of the mixer's strips, which get its controls then (#3177).
		void showSection(const std::string& section)
		{
			app.appUi().docking().setSectionHidden("project", "channel", section, false);
			REQUIRE(app.waitUntil([&] { return count(strip + " [section=" + section + "] *") > 0; }));
		}

		size_t count(const std::string& selector) { return app.ui().dom({}, selector, 0).at("elements").size(); }

		bool has(const std::string& selector, const std::string& name)
		{
			const Json found = app.ui().dom({}, selector, 0).at("elements");
			const Json names = found.at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), name) != names.end();
		}

		Json lane(const Json& target, const Json& points, bool write = false)
		{
			return addLane([this](const std::string& command, const Json& parameters)
				{ return app.call(command, parameters); }, "track", track, target, points, write);
		}

		void render(int64_t frames) { app.call("audio.render", {{"frames", frames}}); }
		bool writing() { return !app.call("automation.get").at("writingLanes").empty(); }
	};
}

TEST_CASE("a fader dragged with the mouse punches out on release in Touch mode, and the curve returns", "[ui]")
{
	App f;
	f.lane(volumeTarget(), Json::array({point(0, 0.0)}), true);
	f.app.call("automation.set", {{"writeMode", "touch"}});
	const auto position = [&] { return f.app.call("history.get").at("position").get<int64_t>(); };
	const int64_t before = position();
	f.app.call("transport.play");
	f.render(4800);
	test::LateDrag drag(f.app, {}, f.fader);
	const double dragged = drag.move(5, 1);
	REQUIRE(dragged < -1.0);
	CHECK(f.writing());
	f.render(4800);
	drag.release(false);
	REQUIRE(f.app.waitUntil([&] { return !f.writing(); }));
	CHECK(position() == before + 1); // one undo step with its drag
	const Json points = f.app.call("automationLane.list", {{"track", f.track}}).at("lanes").at(0).at("points");
	CHECK(points.back().at("position") == 9600);
	CHECK(points.back().at("value") == 0.0);
	// And the fader shows the curve again, not the static value that the drag left.
	REQUIRE(f.app.waitUntil([&] { return test::controlValue(f.app, {}, f.fader) == Approx(0.0).margin(1e-3); }));
	f.app.call("transport.stop");
}

TEST_CASE("a fader let go before the cycle jumps writes again when touched in the next lap", "[ui]")
{
	App f;
	f.lane(volumeTarget(), Json::array({point(0, 0.0)}), true);
	f.app.call("transport.set", {{"left", 0}, {"right", 24000}, {"cycle", true}});
	f.app.call("transport.play");
	f.render(4800);
	const auto drag = [&](int direction)
	{
		test::LateDrag dragged(f.app, {}, f.fader);
		dragged.move(5, direction);
		dragged.release(false);
	};
	drag(1);
	REQUIRE(f.app.waitUntil([&] { return f.writing(); })); // latch: the pass goes on after the release
	f.render(24000);
	f.app.call("automation.syncLaps");
	CHECK(!f.writing());
	drag(-1);
	REQUIRE(f.app.waitUntil([&] { return f.writing(); }));
	// Also a wheel turn, whose gesture ends as the mouse leaves the fader, and a click on a button.
	f.lane(muteTarget(), Json::array({point(0, 0.0, "step")}), true);
	f.app.ui().wheel({}, {f.fader, 0, std::nullopt}, 0.0F, 1.0F);
	f.app.ui().click({}, {f.strip + " button[control=mute]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.app.call("automation.get").at("writingLanes").size() == 2; }));
	f.render(24000);
	f.app.call("automation.syncLaps");
	CHECK(!f.writing());
	f.app.ui().wheel({}, {f.fader, 0, std::nullopt}, 0.0F, 1.0F);
	f.app.ui().click({}, {f.strip + " button[control=mute]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.app.call("automation.get").at("writingLanes").size() == 2; }));
	f.app.call("transport.stop");
}

TEST_CASE("the wheel lets go of a fader a moment after its last turn, with the mouse still on it", "[ui]")
{
	App f;
	f.lane(volumeTarget(), Json::array({point(0, 0.0)}), true);
	const auto position = [&] { return f.app.call("history.get").at("position").get<int64_t>(); };
	const auto turn = [&] { f.app.ui().wheel({}, {f.fader, 0, std::nullopt}, 0.0F, 1.0F); };
	const int64_t before = position();

	SECTION("in Touch mode the pass punches out, and turns after it are still the same undo step")
	{
		f.app.call("automation.set", {{"writeMode", "touch"}});
		f.app.call("transport.play");
		f.render(4800);
		for (int pass = 0; pass < 2; ++pass)
		{
			turn();
			REQUIRE(f.writing()); // the turn sent it already
			f.render(4800);
			REQUIRE(f.app.waitUntil([&] { return !f.writing(); }));
			f.render(4800);
		}
		CHECK(position() == before + 1);
	}

	SECTION("in latch mode the pass goes on, and turns after a cycle lap write again")
	{
		f.app.call("transport.set", {{"left", 0}, {"right", 24000}, {"cycle", true}});
		f.app.call("transport.play");
		f.render(4800);
		turn();
		REQUIRE(f.writing()); // the turn sent it already
		const auto released = [&]
		{
			const Json log = f.app.call("engine.commandLog").at("commands");
			return std::any_of(log.begin(), log.end(),
				[](const Json& each)
				{
					return each.at("command") == "history.transaction" &&
						each.at("parameters").at("commands").back().at("command") == "automation.release";
				});
		};
		REQUIRE(f.app.waitUntil(released));
		CHECK(f.writing());
		f.render(24000);
		f.app.call("automation.syncLaps");
		CHECK(!f.writing());
		turn();
		REQUIRE(f.writing()); // the turn sent it already
	}
	f.app.call("transport.stop");
}

TEST_CASE("a channel linked to one whose lane plays moves by as much as the dragged fader does", "[ui]")
{
	App f;
	f.lane(volumeTarget(), Json::array({point(0, -20.0)}));
	const Json other = f.app.call("track.add", {{"type", "audio"}}).at("track").at("channel");
	f.app.call("linkGroup.add", {{"channels", {f.channel, other}}});
	REQUIRE(f.app.waitUntil(
		[&]
		{
			return f.count("#lower-zone .mixer-channel[channel=" + other.dump() + "] fader") == 1 &&
				f.app.appUi().binding().waiting() == 0 &&
				test::controlValue(f.app, {}, f.fader) == Approx(-20.0).margin(1e-3);
		}));
	const auto volume = [&](const Json& channel)
	{
		return f.app.call("parameter.get", {{"channel", channel}, {"target", volumeTarget()}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	test::LateDrag drag(f.app, {}, f.fader);
	const double dragged = drag.move(5, -1);
	REQUIRE(dragged > -20.0);
	drag.release(false);
	REQUIRE(f.app.waitUntil([&] { return volume(f.channel) == Approx(dragged).margin(1e-3); }));
	CHECK(volume(other) == Approx(std::min(dragged + 20.0, 6.0)).margin(1e-2));
}

TEST_CASE("a strip's switch shows what its lane plays, and a click writes the other value", "[ui]")
{
	App f;
	f.lane({{"type", "strip"}, {"parameter", 60}}, Json::array({point(0, 1.0, "step")}), true);
	REQUIRE(f.app.appUi().openChannelSettings(f.track.get<uint64_t>()) != nullptr);
	const auto window = f.app.appUi().channelSettingsWindow();
	const std::string button = ".mixer-channel[channel=" + f.channel.dump() + "] [param=\"strip.compressor.on\"]";
	const auto lit = [&]
	{
		const Json found = f.app.ui().dom(window, button, 0).at("elements");
		const Json names = found.at(0).value("classes", Json::array());
		return std::find(names.begin(), names.end(), "checked") != names.end();
	};
	REQUIRE(f.app.waitUntil(lit)); // off, but its lane plays on
	f.app.call("transport.play");
	f.render(4800);
	f.app.ui().click(window, {button, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.writing(); }));
	CHECK(f.app.waitUntil([&] { return !lit(); }));
	f.app.call("transport.stop");
}

TEST_CASE("a send's level and a bus's strip follow their lanes", "[ui]")
{
	App f;
	f.app.appUi().docking().open("inspector");
	f.showSection("sends");
	f.showSection("pre");
	f.app.appUi().trackList()->select({f.track.get<uint64_t>()});
	f.lane({{"type", "sendLevel"}, {"number", 1}}, {point(0, -6.0, "step"), point(9600, -20.0, "step")});
	const Json busses = f.app.call("project.get").at("busses");
	const auto output =
		std::find_if(busses.begin(), busses.end(), [](const Json& each) { return each.at("direction") == "output"; });
	REQUIRE(output != busses.end());
	const Json bus = output->at("id");
	addLane([&](const std::string& command, const Json& parameters) { return f.app.call(command, parameters); }, "bus",
		bus, {{"type", "strip"}, {"parameter", 0}}, {point(0, 3.0, "step"), point(9600, 9.0, "step")});
	const std::string gain = "#lower-zone .mixer-channel[channel=" + bus.dump() + "] [param=\"pre.gain\"]";
	const auto shows = [&](double level, double gained)
	{
		return f.app.waitUntil(
			[&]
			{
				return test::controlValue(f.app, {}, f.strip + " [param=\"sends.1.level\"]") ==
					Approx(level).margin(1e-3) &&
					test::controlValue(f.app, {}, ".inspector [control=send-1-level]") == Approx(level).margin(1e-3) &&
					test::controlValue(f.app, {}, gain) == Approx(gained).margin(1e-3);
			});
	};
	CHECK(shows(-6.0, 3.0));
	f.app.call("transport.locate", {{"position", 9600}});
	CHECK(shows(-20.0, 9.0));
}

TEST_CASE("a cue send's level knob shows what its lane plays, and a drag of it writes the lane", "[ui]")
{
	App f;
	const Json cue = f.app.call("cue.add", {{"format", "stereo"}, {"ports", {"Cue L", "Cue R"}}}).at("cue");
	REQUIRE(cue.at("slot") == 1);
	f.app.call("channel.set", {{"channel", f.channel}, {"cueSends", {{{"cue", 1}, {"on", true}, {"level", 0.0}}}}});
	// The channel settings window has the Cue Sends section, which the mixer in the project window hasn't.
	REQUIRE(f.app.appUi().openChannelSettings(f.track.get<uint64_t>()) != nullptr);
	const auto window = f.app.appUi().channelSettingsWindow();
	const std::string strip = ".mixer-channel[channel=" + f.channel.dump() + "]";
	REQUIRE(f.app.waitUntil([&] { return !f.app.ui().dom(window, strip, 0).at("elements").empty(); }));
	f.app.appUi().docking().setSectionHidden("channelSettings", "channel", "cueSends", false);
	const std::string knob = strip + " [param=\"cueSends.1.level\"]";
	REQUIRE(f.app.waitUntil([&] { return !f.app.ui().dom(window, knob, 0).at("elements").empty(); }));
	f.lane({{"type", "cueSendLevel"}, {"number", 1}}, {point(0, -6.0, "step"), point(9600, -20.0, "step")}, true);
	const auto shows = [&](double level)
	{ return f.app.waitUntil([&] { return test::controlValue(f.app, window, knob) == Approx(level).margin(1e-3); }); };
	CHECK(shows(-6.0));
	f.app.call("transport.locate", {{"position", 9600}});
	CHECK(shows(-20.0));

	// A drag of it writes the lane, and the pass punches out when it is let go in Touch mode.
	f.app.call("automation.set", {{"writeMode", "touch"}});
	f.app.call("transport.play");
	f.render(4800);
	test::LateDrag drag(f.app, window, knob);
	drag.move(5, -1);
	REQUIRE(f.app.waitUntil([&] { return f.writing(); }));
	drag.release(false);
	REQUIRE(f.app.waitUntil([&] { return !f.writing(); }));
	f.app.call("transport.stop");
}

TEST_CASE("direct routing switches follow their lanes in the mixer and the channel settings", "[ui]")
{
	App f;
	const Json effect = f.app.call("track.add", {{"type", "effect"}}).at("track").at("channel");
	const auto route = [&](const Json& destination)
	{
		f.app.call("channel.set",
			{{"channel", f.channel},
				{"directRouting", {{"routes", Json::array({{{"slot", 2}, {"destination", destination}}})}}}});
	};
	f.showSection("directRouting");
	route(effect);
	REQUIRE(f.app.appUi().openChannelSettings(f.track.get<uint64_t>()) != nullptr);
	const auto window = f.app.appUi().channelSettingsWindow();
	const std::string settings = ".mixer-channel[channel=" + f.channel.dump() + "]";
	REQUIRE(f.app.waitUntil([&] { return !f.app.ui().dom(window, settings, 0).at("elements").empty(); }));
	f.app.appUi().docking().setSectionHidden("channelSettings", "channel", "directRouting", false);
	const auto lit = [&](const std::optional<ui::WindowId>& in, const std::string& strip, int slot)
	{
		const std::string control = strip + " [param=\"directRouting.routes." + std::to_string(slot) + ".active\"]";
		const Json found = f.app.ui().dom(in, control, 0).at("elements");
		const Json names = found.empty() ? Json::array() : found.at(0).value("classes", Json::array());
		return std::find(names.begin(), names.end(), "checked") != names.end();
	};
	const auto shows = [&](bool first, bool second)
	{
		return f.app.waitUntil(
			[&]
			{
				return lit({}, f.strip, 1) == first && lit({}, f.strip, 2) == second &&
					lit(window, settings, 1) == first && lit(window, settings, 2) == second;
			});
	};
	CHECK(shows(true, false));
	f.lane({{"type", "directRoute"}, {"number", 1}}, {point(0, 1.0, "step"), point(9600, 0.0, "step")});
	f.lane({{"type", "directRoute"}, {"number", 2}}, {point(0, 0.0, "step"), point(9600, 1.0, "step")});
	f.app.call("transport.locate", {{"position", 9600}});
	CHECK(shows(false, true));
	f.app.call("transport.locate", {{"position", 0}});
	CHECK(shows(true, false));
	f.app.call("transport.play");
	f.render(9700);
	f.app.call("automation.syncValues"); // as the cue thread of a running device posts it
	CHECK(shows(false, true));
	f.app.call("transport.stop");

	// Without its lanes reading, the static switches show again.
	f.app.call("transport.locate", {{"position", 9600}});
	const Json lanes = f.app.call("automationLane.list", {{"track", f.track}}).at("lanes");
	for (const Json& lane : lanes)
		f.app.call("automationLane.set", {{"lane", lane.at("id")}, {"read", false}});
	CHECK(shows(true, false));
}

TEST_CASE("faders, knobs and buttons move with their lanes, during playback and after a locate", "[ui]")
{
	App f;
	f.app.appUi().docking().open("inspector");
	f.app.appUi().trackList()->select({f.track.get<uint64_t>()});
	const std::string field = ".inspector valuefield[control=volume]";
	const std::string listed = "#track-list button[control=mute]";
	REQUIRE(f.app.waitUntil([&] { return f.count(field) == 1; }));
	f.lane(volumeTarget(), {point(0, -6.0), point(9600, -6.0, "step"), point(9600, -20.0, "step")});
	f.lane({{"type", "pan"}}, {point(0, 0.0, "step"), point(9600, 0.5, "step")});
	f.lane(muteTarget(), {point(0, 0.0, "step"), point(9600, 1.0, "step")});
	const std::string pan = f.strip + " [param=pan]";
	const std::string mute = f.strip + " button[control=mute]";
	const auto shows = [&](double volume, double panned, bool muted)
	{
		return f.app.waitUntil(
			[&]
			{
				return test::controlValue(f.app, {}, f.fader) == Approx(volume).margin(1e-3) &&
					test::controlValue(f.app, {}, field) == Approx(volume).margin(1e-3) &&
					test::controlValue(f.app, {}, pan) == Approx(panned).margin(1e-3) &&
					f.has(mute, "checked") == muted && f.has(listed, "checked") == muted;
			});
	};
	CHECK(shows(-6.0, 0.0, false));
	f.app.call("transport.locate", {{"position", 9600}});
	CHECK(shows(-20.0, 0.5, true));
	f.app.call("transport.locate", {{"position", 0}});
	CHECK(shows(-6.0, 0.0, false));
	f.app.call("transport.play");
	f.render(9700);
	f.app.call("automation.syncValues"); // as the cue thread of a running device posts it
	CHECK(shows(-20.0, 0.5, true));

	// A drag starts from the value shown, not from the static one (0 dB), and keeps the mouse's while it goes on.
	test::LateDrag drag(f.app, {}, f.fader);
	const double dragged = drag.move(1, -1);
	CHECK(dragged > -20.0);
	CHECK(dragged < -15.0);
	f.app.call("transport.locate", {{"position", 100}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(drag.value() == Approx(dragged).margin(1e-3));
	drag.release(false);
	f.app.call("transport.stop");
	f.app.call("transport.locate", {{"position", 100}});
	CHECK(shows(-6.0, 0.0, false));

	// Without its lanes reading, the static values show again.
	const Json lanes = f.app.call("automationLane.list", {{"track", f.track}}).at("lanes");
	for (const Json& lane : lanes)
		f.app.call("automationLane.set", {{"lane", lane.at("id")}, {"read", false}});
	CHECK(shows(dragged, 0.0, false));
}

namespace
{
	void quickControlsFollowAutomation(const std::string& view)
	{
		CAPTURE(view);
		App f; // whose track's parameters are the other track's
		const Json added =
			f.app.call("track.add", {{"type", "instrument"}, {"timeBase", "linear"}, {"instrument", "testSynth"}});
		const Json track = added.at("track").at("id");
		const Json level = {{"type", "instrument"}, {"parameter", 0}};
		const auto call = [&](const std::string& command, const Json& parameters)
		{ return f.app.call(command, parameters); };
		const Json own = addLane(call, "track", track, level, {point(0, 0.75, "step"), point(9600, 0.25, "step")});
		const Json other = f.lane(volumeTarget(), {point(0, -6.0, "step"), point(9600, -20.0, "step")});
		f.lane(muteTarget(), {point(0, 0.0, "step"), point(9600, 1.0, "step")});
		const auto assign = [&](int slot, Json target)
		{
			target["track"] = f.track;
			f.app.call("quickControl.assign", {{"track", track}, {"slot", slot}, {"target", target}});
		};
		f.app.call("quickControl.assign", {{"track", track}, {"slot", 0}, {"target", level}});
		assign(1, volumeTarget());
		assign(2, muteTarget());

		const std::string rack = "#instrument-" + track.dump();
		const std::string global = rack + " .instrument-global-value[slot=0]";
		const auto control = [&](int slot)
		{
			const std::string number = std::to_string(slot);
			if (view == "rack")
				return rack + " .instrument-quick-value[slot=" + number + "]";
			return (view == "mixer" ? "#lower-zone .mixer-channel[channel=" + added.at("channel").at("id").dump() + "]"
									: std::string(".inspector")) +
				" [control=quickControl-" + number + "-value]";
		};
		const auto click = [&](const std::string& selector)
		{ f.app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {}); };
		f.app.appUi().trackList()->select({track.get<uint64_t>()});
		if (view == "inspector")
		{
			f.app.appUi().docking().open("inspector");
		}
		else if (view == "mixer")
		{
			click("#lower-zone #mixer-layout");
			click("#mixer-layout-pane [setup-section=quickControls]");
			f.app.ui().key(std::nullopt, "Escape");
		}
		else
		{
			f.app.keys().run("window.instrumentRack", Json::object(), f.app.main(), nullptr);
			REQUIRE(f.app.waitUntil([&] { return f.count(rack + " .instrument-quick-toggle") == 1; }));
			click(rack + " .instrument-quick-toggle");
			click(rack + " .instrument-global-toggle"); // the instrument's own quick controls (pp. 1089-1090)
			REQUIRE(f.app.waitUntil([&] { return f.count(global) == 1; }));
		}
		REQUIRE(f.app.waitUntil(
			[&] { return f.count(control(0)) == 1 && f.count(control(1)) == 1 && f.count(control(2)) == 1; }));
		const auto shows = [&](double played, double volume, const std::string& muted)
		{
			return f.app.waitUntil(
				[&]
				{
					return test::controlValue(f.app, {}, control(0)) == Approx(played).margin(1e-3) &&
						test::controlValue(f.app, {}, control(1)) == Approx(volume).margin(1e-3) &&
						test::selectedOption(f.app, control(2)) == muted &&
						(view != "rack" || test::controlValue(f.app, {}, global) == Approx(played).margin(1e-3));
				});
		};
		CHECK(shows(0.75, -6.0, "Off"));
		f.app.call("transport.locate", {{"position", 9600}});
		CHECK(shows(0.25, -20.0, "On"));
		f.app.call("transport.locate", {{"position", 0}});
		CHECK(shows(0.75, -6.0, "Off"));
		f.app.call("transport.play");
		f.render(9700);
		f.app.call("automation.syncValues"); // as the cue thread of a running device posts it
		CHECK(shows(0.25, -20.0, "On"));

		// A drag starts from the value shown, not from the static one, and keeps the mouse's while it goes on. With
		// Write on it records, and letting go punches out in Touch mode (#2875).
		f.app.call("automation.set", {{"writeMode", "touch"}});
		const int slot = GENERATE(0, 1);
		const double start = slot == 0 ? 0.25 : -20.0;
		f.app.call("automationLane.set", {{"lane", slot == 0 ? own : other}, {"write", true}});
		REQUIRE(f.app.waitUntil([&] { return f.app.appUi().binding().waiting() == 0; }));
		f.app.ui().move({}, {control(slot), 0, std::nullopt}, {}); // scrolls it into view
		test::LateDrag drag(f.app, {}, control(slot));
		const double dragged = drag.move(1, -1);
		CHECK(dragged > start);
		CHECK(dragged < start + (slot == 0 ? 0.2 : 5.0));
		CHECK(f.writing());
		f.render(4800);
		f.app.call("automation.syncValues");
		f.app.shell().step(std::chrono::milliseconds(0));
		CHECK(drag.value() == Approx(dragged).margin(1e-3));
		drag.release(false);
		CHECK(f.app.waitUntil([&] { return !f.writing(); }));
		CHECK(shows(0.25, -20.0, "On")); // the curves are back
		f.app.call("transport.stop");
	}
}

// A test for each view, as each starts the app twice: together they took the sanitizer job 202 of its 300 seconds.
TEST_CASE("the inspector's quick controls show what automation plays, also of another track's parameter", "[ui]")
{
	quickControlsFollowAutomation("inspector");
}

TEST_CASE("the mixer's quick controls show what automation plays, also of another track's parameter", "[ui]")
{
	quickControlsFollowAutomation("mixer");
}

TEST_CASE("the instrument rack's quick controls show what automation plays, also of another track's parameter", "[ui]")
{
	quickControlsFollowAutomation("rack");
}

TEST_CASE("an output bus's direct routing switches follow their lanes in the mixer", "[ui]")
{
	App f;
	const Json busses = f.app.call("project.get").at("busses");
	const auto main =
		std::find_if(busses.begin(), busses.end(), [](const Json& each) { return each.at("mainMix") == true; });
	REQUIRE(main != busses.end());
	const Json bus = main->at("id");
	f.app.call("bus.set",
		{{"bus", bus},
			{"directRouting",
				{{"routes",
					Json::array({{{"slot", 2}, {"format", "stereo"}, {"ports", {"Output 1", "Output 2"}}}})}}}});
	const std::string strip = ".mixer-channel[channel=" + bus.dump() + "]";
	const auto lit = [&](int slot)
	{
		const std::string control = strip + " [param=\"directRouting.routes." + std::to_string(slot) + ".active\"]";
		const Json found = f.app.ui().dom({}, control, 0).at("elements");
		const Json names = found.empty() ? Json::array() : found.at(0).value("classes", Json::array());
		return std::find(names.begin(), names.end(), "checked") != names.end();
	};
	const auto shows = [&](bool first, bool second)
	{ return f.app.waitUntil([&] { return lit(1) == first && lit(2) == second; }); };
	CHECK(shows(true, false));
	const auto call = [&](const std::string& command, const Json& parameters)
	{ return f.app.call(command, parameters); };
	addLane(
		call, "bus", bus, {{"type", "directRoute"}, {"number", 1}}, {point(0, 1.0, "step"), point(9600, 0.0, "step")});
	addLane(
		call, "bus", bus, {{"type", "directRoute"}, {"number", 2}}, {point(0, 0.0, "step"), point(9600, 1.0, "step")});
	f.app.call("transport.locate", {{"position", 96000}});
	CHECK(shows(false, true));
	const Json shown = f.app.call("automation.values").at("channels").at(0).at("shown").at("directRouting");
	CHECK(shown.at("routes").at(0).at("active") == false);
	CHECK(shown.at("routes").at(1).at("active") == true);
	f.app.call("transport.locate", {{"position", 0}});
	CHECK(shows(true, false));
}
