// SPDX-License-Identifier: GPL-3.0-or-later
// Automation lanes of input and output busses (#2339, docs/features/channel-strip.md): their pre, equalizer and strip
// parameters have lanes owned by the bus, which play before the bus fader, write while playback runs and are saved
// with the project.
#include "engine/engine.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const std::string given = parameters.dump();
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " " << given);
		REQUIRE(!result.ok());
		return result.error;
	}

	Json preGain()
	{
		return {{"type", "strip"}, {"parameter", 0}};
	}

	Json phase()
	{
		return {{"type", "strip"}, {"parameter", 1}};
	}

	// A sine on the device input, monitored by an audio track into the main output bus, rendered offline: the bus's
	// strip changes its level.
	struct Output
	{
		Engine engine;
		Client client{engine};
		ObjectId bus = 0;

		explicit Output(double dbfs = -6.0)
		{
			const Json project = run(client, "project.get");
			for (const Json& each : project.at("busses"))
				if (each.at("direction") == "output")
					bus = each.at("id").get<ObjectId>();
			const ObjectId channel =
				run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
			run(client, "audio.setDevice",
				{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 60},
					{"input",
						{{"processor", "sine"},
							{"parameters", {{"Frequency", 1000.0}, {"Level", std::pow(10.0, dbfs / 20.0)}}}}}});
		}
		~Output() { run(client, "transport.stop"); }

		ObjectId lane(const Json& target)
		{
			return run(client, "automationLane.add", {{"bus", bus}, {"target", target}})
				.at("lane")
				.at("id")
				.get<ObjectId>();
		}

		Json lanes() { return run(client, "automationLane.list", {{"bus", bus}}).at("lanes"); }

		// Renders frames and returns the left output's peak in dB over the last half of them.
		double render(int64_t frames)
		{
			const auto start = run(client, "audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>();
			run(client, "audio.render", {{"frames", frames}});
			const double peak = run(client, "audio.analyze",
				{{"channels", {0}}, {"start", start + (frames / 2)}, {"frames", frames - (frames / 2)}})
									.at("channels")
									.at(0)
									.at("peak")
									.get<double>();
			return peak > 0.0 ? 20.0 * std::log10(peak) : -200.0;
		}
	};
}

TEST_CASE("a bus's strip parameters have lanes owned by the bus", "[unit]")
{
	Output output;
	const ObjectId track = run(output.client, "project.get").at("tracks").at(0).at("id").get<ObjectId>();
	const ObjectId lane = output.lane(preGain());
	const Json added = run(output.client, "automationLane.list", {{"bus", output.bus}}).at("lanes");
	REQUIRE(added.size() == 1);
	CHECK(added.at(0).at("id") == lane);
	CHECK(added.at(0).at("bus") == output.bus);
	CHECK(added.at(0).at("track") == 0);
	CHECK(added.at(0).at("read") == true);
	// The tracks' list is the tracks' lanes alone.
	CHECK(run(output.client, "automationLane.list").at("lanes").empty());
	CHECK(run(output.client, "project.get").at("automation").size() == 1);

	CHECK_THAT(reject(output.client, "automationLane.add", {{"bus", output.bus}, {"target", preGain()}}),
		ContainsSubstring("already has this automation lane"));
	CHECK_THAT(reject(output.client, "automationLane.add", {{"bus", output.bus}, {"target", {{"type", "volume"}}}}),
		ContainsSubstring("strip parameters only"));
	CHECK_THAT(reject(output.client, "automationLane.add", {{"bus", output.bus}, {"target", {{"type", "strip"}}}}),
		ContainsSubstring("parameter"));
	CHECK_THAT(
		reject(output.client, "automationLane.add", {{"bus", output.bus}, {"track", track}, {"target", phase()}}),
		ContainsSubstring("either a track or a bus"));
	CHECK_THAT(
		reject(output.client, "automationLane.add", {{"bus", 999999}, {"target", phase()}}), ContainsSubstring("bus"));

	// Points are checked against the parameter's range, and stay on the bus's lane.
	CHECK_THAT(reject(output.client, "automationPoint.add",
				   {{"lane", lane}, {"points", {{{"position", 0}, {"value", 30.0}}}}}),
		ContainsSubstring("from -24 to 24"));
	run(output.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.0}}, {{"position", 960}, {"value", -12.0}}}}});
	CHECK(output.lanes().at(0).at("points").size() == 2);

	// automationLane.targets lists the sections' parameters with the lane the bus has for each.
	const Json targets = run(output.client, "automationLane.targets", {{"bus", output.bus}}).at("targets");
	CHECK(targets.size() > 30);
	CHECK(targets.at(0).at("target") == preGain());
	CHECK(targets.at(0).at("group") == "Pre");
	CHECK(targets.at(0).at("lane") == lane);
	CHECK(targets.at(1).at("lane") == 0);
	CHECK(targets.back().at("group") == "Strip");

	// Undo and redo take the lane with its points.
	run(output.client, "history.undo", {{"steps", 2}});
	CHECK(output.lanes().empty());
	run(output.client, "history.redo", {{"steps", 2}});
	CHECK(output.lanes().at(0).at("points").size() == 2);

	// Saved with the project and loaded again.
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "bus.dawproject").u8string();
	run(output.client, "project.save", {{"path", path}});
	run(output.client, "project.new");
	run(output.client, "project.load", {{"path", path}});
	const Json loaded = run(output.client, "project.get");
	REQUIRE(loaded.at("automation").size() == 1);
	CHECK(loaded.at("automation").at(0).at("bus") == output.bus);
	CHECK(loaded.at("automation").at(0).at("points").size() == 2);

	// Removing the bus takes its lanes away, in the same undo step.
	run(output.client, "bus.remove", {{"bus", output.bus}});
	CHECK(run(output.client, "project.get").at("automation").empty());
	run(output.client, "history.undo");
	CHECK(run(output.client, "project.get").at("automation").size() == 1);

	// A child bus has lanes too.
	const ObjectId child =
		run(output.client, "bus.add", {{"parent", output.bus}, {"format", "mono"}, {"parentChannels", {0}}})
			.at("bus")
			.at("id")
			.get<ObjectId>();
	run(output.client, "automationLane.add", {{"bus", child}, {"target", phase()}});
	CHECK(run(output.client, "automationLane.list", {{"bus", child}}).at("lanes").size() == 1);
	CHECK(output.lanes().size() == 1);
}

TEST_CASE(
	"a bus's lane plays its parameter before the bus fader, and the static value plays without it", "[integration]")
{
	Output output;
	CHECK_THAT(output.render(9600), WithinAbs(-6.0, 0.2));
	const ObjectId lane = output.lane(preGain());
	// 12 dB down from the beat on (960 ticks, 24000 samples), a step.
	run(output.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}, {"shape", "step"}},
					{{"position", gnubase::test::ticks(24000)}, {"value", -12.0}, {"shape", "step"}}}}});
	run(output.client, "transport.play");
	CHECK_THAT(output.render(23000), WithinAbs(-6.0, 0.2));
	CHECK_THAT(output.render(23000), WithinAbs(-18.0, 0.2));

	// With reading off the static gain plays again, and a lane that reads takes over from the bus's own setting.
	run(output.client, "automationLane.set", {{"lane", lane}, {"read", false}});
	CHECK_THAT(output.render(9600), WithinAbs(-6.0, 0.2));
	run(output.client, "bus.set", {{"bus", output.bus}, {"pre", {{"gain", 6.0}}}});
	CHECK_THAT(output.render(9600), WithinAbs(0.0, 0.2));
	run(output.client, "automationLane.set", {{"lane", lane}, {"read", true}});
	CHECK_THAT(output.render(9600), WithinAbs(-18.0, 0.2));
	run(output.client, "automationLane.remove", {{"lane", lane}});
	CHECK_THAT(output.render(9600), WithinAbs(0.0, 0.2));
}

TEST_CASE("a bus writes its section parameters into lanes while playback runs", "[unit]")
{
	Output output;
	const auto points = [&output](const Json& target)
	{
		for (const Json& lane : output.lanes())
			if (lane.at("target") == target)
				return lane.at("points");
		return Json::array();
	};
	run(output.client, "audio.render", {{"frames", 4800}});
	CHECK(run(output.client, "project.get").at("busses").at(0).at("writeAutomation") == false);

	SECTION("without Write Automation or a lane that writes, a change creates no lane")
	{
		run(output.client, "transport.play");
		run(output.client, "audio.render", {{"frames", 4800}});
		run(output.client, "bus.set", {{"bus", output.bus}, {"pre", {{"gain", 3.0}}}});
		CHECK(output.lanes().empty());
	}

	SECTION("a lane that writes gets a point at the cursor, and undo takes it back")
	{
		const ObjectId lane = output.lane(preGain());
		run(output.client, "automationLane.set", {{"lane", lane}, {"write", true}});
		run(output.client, "transport.play");
		run(output.client, "audio.render", {{"frames", 4800}});
		run(output.client, "bus.set", {{"bus", output.bus}, {"pre", {{"gain", 3.0}}}});
		REQUIRE(points(preGain()).size() == 2); // the value before the first write from the project's start (#2990)
		CHECK(points(preGain()).at(0).at("value") == 0.0);
		CHECK(points(preGain()).at(0).at("position") == 0);
		CHECK(points(preGain()).at(1).at("value") == 3.0);
		CHECK(points(preGain()).at(1).at("position") == gnubase::test::ticks(4800));
		run(output.client, "history.undo");
		CHECK(points(preGain()).empty());
	}

	SECTION("Write Automation writes every parameter, creating the lanes, and turns reading on")
	{
		const ObjectId existing = output.lane(phase());
		run(output.client, "automationLane.set", {{"lane", existing}, {"read", false}});
		CHECK(run(output.client, "bus.set", {{"bus", output.bus}, {"writeAutomation", true}})
				  .at("bus")
				  .at("writeAutomation") == true);
		CHECK(output.lanes().at(0).at("read") == true);
		run(output.client, "transport.play");
		run(output.client, "audio.render", {{"frames", 4800}});
		run(output.client, "bus.set", {{"bus", output.bus}, {"eq", {{"bands", {{{"band", 2}, {"gain", 4.0}}}}}}});
		const Json gain = points({{"type", "strip"}, {"parameter", 24}});
		REQUIRE(gain.size() == 2);
		CHECK(gain.at(0).at("value") == 0.0);
		CHECK(gain.at(1).at("value") == 4.0);
		const auto writing = run(output.client, "automation.get").at("writingLanes");
		CHECK(writing.size() == 1);

		// Turned off, the pass ends and a later change writes nothing more.
		run(output.client, "bus.set", {{"bus", output.bus}, {"writeAutomation", false}});
		CHECK(run(output.client, "automation.get").at("writingLanes").empty());
		run(output.client, "bus.set", {{"bus", output.bus}, {"eq", {{"bands", {{{"band", 2}, {"gain", 6.0}}}}}}});
		CHECK(points({{"type", "strip"}, {"parameter", 24}}).size() == 2);

		// It is saved with the project.
		run(output.client, "bus.set", {{"bus", output.bus}, {"writeAutomation", true}});
		const gnubase::test::TempDir dir;
		const std::string path = (dir.path() / "write.dawproject").u8string();
		run(output.client, "transport.stop");
		run(output.client, "project.save", {{"path", path}});
		run(output.client, "project.new");
		run(output.client, "project.load", {{"path", path}});
		const Json busses = run(output.client, "project.get").at("busses");
		CHECK(std::any_of(
			busses.begin(), busses.end(), [](const Json& bus) { return bus.value("writeAutomation", false); }));
	}
}

TEST_CASE(
	"bus.set's released punches out a touch pass of the changed section and leaves a latch pass running", "[unit]")
{
	Output output;
	const std::string mode = GENERATE(as<std::string>{}, "touch", "latch");
	INFO(mode);
	run(output.client, "automation.set", {{"writeMode", mode}});
	const ObjectId lane = output.lane(preGain());
	run(output.client, "automationLane.set", {{"lane", lane}, {"write", true}});
	run(output.client, "transport.play");
	run(output.client, "audio.render", {{"frames", 4800}});
	run(output.client, "bus.set", {{"bus", output.bus}, {"pre", {{"gain", 3.0}}}});
	CHECK(run(output.client, "automation.get").at("writingLanes") == Json::array({lane}));

	// Another section's key released leaves the pass alone.
	run(output.client, "bus.set",
		{{"bus", output.bus}, {"eq", {{"bands", {{{"band", 2}, {"gain", 1.0}}}}}}, {"released", true}});
	CHECK(run(output.client, "automation.get").at("writingLanes") == Json::array({lane}));

	run(output.client, "bus.set", {{"bus", output.bus}, {"pre", {{"gain", 4.0}}}, {"released", true}});
	const Json writing = run(output.client, "automation.get").at("writingLanes");
	if (mode == "touch")
		CHECK(writing.empty());
	else
		CHECK(writing == Json::array({lane}));
}

TEST_CASE("bus.applyPreset takes the lanes of the busses it replaces with them", "[unit]")
{
	Output output;
	const ObjectId lane = output.lane(preGain());
	run(output.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -3.0}, {"shape", "step"}}}}});
	run(output.client, "bus.savePreset", {{"direction", "output"}, {"name", "Mine"}});
	run(output.client, "bus.applyPreset", {{"direction", "output"}, {"name", "Mine"}});
	// The old bus is gone with its lane, and the one that took its place has none.
	ObjectId replaced = 0;
	const Json project = run(output.client, "project.get");
	for (const Json& each : project.at("busses"))
		if (each.at("direction") == "output")
			replaced = each.at("id").get<ObjectId>();
	REQUIRE(replaced != output.bus);
	CHECK(run(output.client, "automationLane.list", {{"bus", replaced}}).at("lanes").empty());

	// The next publish compiles, and the project saves and loads.
	run(output.client, "transport.play");
	run(output.client, "audio.render", {{"frames", 4800}});
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "preset.dawproject").u8string();
	run(output.client, "transport.stop");
	run(output.client, "project.save", {{"path", path}});
	run(output.client, "project.new");
	run(output.client, "project.load", {{"path", path}});
	CHECK(run(output.client, "project.get").at("busses").size() > 0);
}
