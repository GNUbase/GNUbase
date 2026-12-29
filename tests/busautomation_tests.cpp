// SPDX-License-Identifier: GPL-3.0-or-later
// Automation lanes of input and output busses (#2339, docs/features/channel-strip.md): their pre, equalizer and strip
// parameters have lanes owned by the bus, which play before the bus fader, write while playback runs and are saved
// with the project.
#include "engine/engine.h"
#include "testutils/heldjob.h"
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

TEST_CASE("a bus's volume lane plays through the bus fader", "[integration]")
{
	Output output;
	const ObjectId lane = output.lane({{"type", "volume"}});
	run(output.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});
	run(output.client, "transport.play");
	CHECK_THAT(output.render(9600), WithinAbs(-12.0, 0.2));
	run(output.client, "automationLane.set", {{"lane", lane}, {"read", false}});
	CHECK_THAT(output.render(9600), WithinAbs(-6.0, 0.2));
}

TEST_CASE("a bus's volume lane keeps playing when the graph is built again", "[integration]")
{
	Output output;
	run(output.client, "bus.set", {{"bus", output.bus}, {"volume", 0.0}});
	const ObjectId lane = output.lane({{"type", "volume"}});
	run(output.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -20.0}, {"shape", "step"}}}}});
	run(output.client, "transport.play");
	CHECK_THAT(output.render(9600), WithinAbs(-26.0, 0.2));
	// Adding a track builds the graph again while the lane plays: the fader keeps its value.
	run(output.client, "track.add", {{"type", "audio"}});
	CHECK_THAT(output.render(9600), WithinAbs(-26.0, 0.2));
}

TEST_CASE("a bus's volume lane does not trim, and trim commands refuse it", "[unit]")
{
	Output output;
	const ObjectId lane = output.lane({{"type", "volume"}});
	run(output.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});
	run(output.client, "automation.set", {{"trim", true}});
	run(output.client, "bus.set", {{"bus", output.bus}, {"writeAutomation", true}});
	run(output.client, "transport.play");
	run(output.client, "audio.render", {{"frames", 4800}});
	run(output.client, "bus.set", {{"bus", output.bus}, {"volume", -12.0}});
	const Json written = output.lanes().at(0);
	CHECK(written.at("trim").empty());
	CHECK(std::any_of(written.at("points").begin(), written.at("points").end(),
		[](const Json& point) { return point.at("value") == -12.0; }));
	// Switching Trim off succeeds, also with a volume curve on the bus.
	run(output.client, "automation.set", {{"trim", false}});

	const Json point = {{"position", 0}, {"value", -3.0}, {"shape", "step"}};
	const ObjectId pointId = written.at("points").at(0).at("id").get<ObjectId>();
	CHECK_THAT(reject(output.client, "automationLane.set", {{"lane", lane}, {"trim", Json::array({point})}}),
		ContainsSubstring("trim"));
	CHECK_THAT(reject(output.client, "automationPoint.add", {{"lane", lane}, {"points", {point}}, {"trim", true}}),
		ContainsSubstring("trim"));
	CHECK_THAT(reject(output.client, "automationPoint.set",
				   {{"lane", lane}, {"points", {{{"id", pointId}, {"value", -4.0}}}}, {"trim", true}}),
		ContainsSubstring("trim"));
	CHECK_THAT(reject(output.client, "automationPoint.remove", {{"lane", lane}, {"points", {pointId}}, {"trim", true}}),
		ContainsSubstring("trim"));
	CHECK_THAT(reject(output.client, "automationPoint.duplicate",
				   {{"lane", lane}, {"points", {{{"id", pointId}, {"position", 100}}}}, {"trim", true}}),
		ContainsSubstring("trim"));
	CHECK_THAT(reject(output.client, "automationPoint.copy", {{"lanes", {{{"lane", lane}, {"trim", true}}}}}),
		ContainsSubstring("trim"));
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
	CHECK_THAT(reject(output.client, "automationLane.add", {{"bus", output.bus}, {"target", {{"type", "sendLevel"}}}}),
		ContainsSubstring("must be volume, strip, plugin or directRoute"));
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
	CHECK(targets.at(targets.size() - 9).at("group") == "Strip"); // then the eight direct routing switches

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

namespace
{
	// The output bus with a pre gain lane of points {position in samples, value}, and an audio track.
	struct BusLane : Output
	{
		ObjectId track = 0;
		ObjectId gain = 0;

		explicit BusLane(const std::vector<std::pair<int64_t, double>>& points)
		{
			track = run(client, "project.get").at("tracks").at(0).at("id").get<ObjectId>();
			gain = lane(preGain());
			Json added = Json::array();
			for (const auto& [position, value] : points)
				added.push_back({{"position", gnubase::test::ticks(position)}, {"value", value}, {"shape", "step"}});
			run(client, "automationPoint.add", {{"lane", gain}, {"points", added}});
		}

		// The points of the bus's only lane, as given.
		std::vector<std::pair<int64_t, double>> points()
		{
			const Json all = lanes();
			REQUIRE(all.size() == 1);
			return pointsOf(all.at(0));
		}

		static std::vector<std::pair<int64_t, double>> pointsOf(const Json& lane)
		{
			std::vector<std::pair<int64_t, double>> result;
			for (const Json& point : lane.at("points"))
				result.emplace_back(point.at("position").get<int64_t>(), point.at("value").get<double>());
			return result;
		}

		static std::pair<int64_t, double> at(int64_t samples, double value)
		{
			return {gnubase::test::ticks(samples), value};
		}
	};

	using Points = std::vector<std::pair<int64_t, double>>;
}

TEST_CASE("automation.delete and automation.fillGaps take the lanes of busses as they take a track's", "[unit]")
{
	BusLane bus({{0, 0.0}, {24000, -3.0}, {48000, -6.0}});

	SECTION("the whole project's automation goes, and with tracks only what they name")
	{
		run(bus.client, "automation.delete", {{"tracks", {bus.track}}});
		CHECK(bus.points().size() == 3);
		run(bus.client, "automation.delete", {{"tracks", {bus.bus}}});
		CHECK(bus.lanes().empty());
		run(bus.client, "history.undo");
		CHECK(bus.points().size() == 3);
		run(bus.client, "automation.delete");
		CHECK(bus.lanes().empty());
		CHECK_THAT(
			reject(bus.client, "automation.delete", {{"tracks", {999999}}}), ContainsSubstring("no track 999999"));
	}

	SECTION("a range goes out of it")
	{
		run(bus.client, "automation.delete", {{"start", 12000}, {"end", 36000}});
		// The value it arrives at the start with holds up to the end.
		CHECK(bus.points() ==
			Points{BusLane::at(0, 0.0), BusLane::at(12000, 0.0), BusLane::at(36000, -3.0), BusLane::at(48000, -6.0)});
	}

	SECTION("a gap gets the bus's current value")
	{
		run(bus.client, "automationPoint.add",
			{{"lane", bus.gain},
				{"points",
					{{{"position", gnubase::test::ticks(30000)}, {"value", -3.0}, {"shape", "step"},
						{"terminator", true}}}}});
		run(bus.client, "bus.set", {{"bus", bus.bus}, {"pre", {{"gain", 5.0}}}});
		CHECK(run(bus.client, "automation.fillGaps", {{"tracks", {bus.track}}}).at("gaps") == 0);
		CHECK(run(bus.client, "automation.fillGaps", {{"currentValue", true}}).at("gaps") == 1);
		const Points points = bus.points();
		CHECK(std::count(points.begin(), points.end(), BusLane::at(30000, 5.0)) == 1);
	}
}

TEST_CASE("automation.copy and automation.paste take the lanes of busses, and a bus takes strip parameters", "[unit]")
{
	BusLane bus({{0, 0.0}, {24000, -3.0}});
	const auto trackLanes = [&bus]
	{ return run(bus.client, "automationLane.list", {{"track", bus.track}}).at("lanes"); };

	SECTION("back onto the bus, of everything or of its lane")
	{
		const Json what = GENERATE(Json::object(), Json{{"lanes", true}}, Json{{"tracks", true}});
		Json copy = {{"start", 0}, {"end", 48000}};
		if (what.contains("lanes"))
			copy["lanes"] = {bus.gain};
		if (what.contains("tracks"))
			copy["tracks"] = {bus.bus};
		CHECK(run(bus.client, "automation.copy", copy).at("lanes") == 1);
		CHECK(run(bus.client, "automation.paste", {{"start", 96000}, {"end", 144000}}).at("lanes") ==
			Json::array({bus.gain}));
		const Points points = bus.points();
		CHECK(std::count(points.begin(), points.end(), BusLane::at(120000, -3.0)) == 1);
	}

	SECTION("from a bus onto a track and back onto a parameter of the bus")
	{
		run(bus.client, "automation.copy", {{"start", 0}, {"end", 48000}, {"tracks", {bus.bus}}});
		run(bus.client, "automation.paste", {{"start", 0}, {"end", 48000}, {"tracks", {bus.track}}});
		REQUIRE(trackLanes().size() == 1);
		CHECK(trackLanes().at(0).at("target") == preGain());
		run(bus.client, "automation.delete", {{"tracks", {bus.bus}}});
		run(bus.client, "automation.copy", {{"start", 0}, {"end", 48000}, {"tracks", {bus.track}}});
		run(bus.client, "automation.paste",
			{{"start", 0}, {"end", 48000}, {"targets", {{{"bus", bus.bus}, {"target", preGain()}}}}});
		const Points points = bus.points();
		CHECK(std::count(points.begin(), points.end(), BusLane::at(24000, -3.0)) == 1);
		CHECK_THAT(reject(bus.client, "automation.paste",
					   {{"start", 0}, {"end", 48000}, {"targets", {{{"target", preGain()}}}}}),
			ContainsSubstring("either a track or a bus"));
	}

	SECTION("a bus leaves out what it doesn't have")
	{
		// The fader, and the surround panner's position (#188).
		for (const Json& target : {Json{{"type", "volume"}}, Json{{"type", "strip"}, {"parameter", 80}}})
		{
			const ObjectId lane = run(bus.client, "automationLane.add", {{"track", bus.track}, {"target", target}})
									  .at("lane")
									  .at("id")
									  .get<ObjectId>();
			run(bus.client, "automationPoint.add",
				{{"lane", lane}, {"points", {{{"position", 0}, {"value", -0.5}, {"shape", "linear"}}}}});
		}
		run(bus.client, "automation.copy", {{"start", 0}, {"end", 48000}, {"tracks", {bus.track}}});
		CHECK(run(bus.client, "automation.paste", {{"start", 0}, {"end", 48000}, {"tracks", {bus.bus}}})
				.at("lanes")
				.empty());
		CHECK(bus.lanes().size() == 1);
	}
}

TEST_CASE("the range edits that act on every track take the automation of busses", "[unit]")
{
	BusLane bus({{0, 0.0}, {24000, -3.0}, {72000, -6.0}});

	SECTION("Insert Silence and Delete Time move it")
	{
		run(bus.client, "range.insertSilence", {{"start", 48000}, {"end", 96000}});
		Points points = bus.points();
		CHECK(std::count(points.begin(), points.end(), BusLane::at(120000, -6.0)) == 1);
		run(bus.client, "range.delete", {{"start", 48000}, {"end", 96000}, {"time", true}});
		points = bus.points();
		CHECK(std::count(points.begin(), points.end(), BusLane::at(72000, -6.0)) == 1);
	}

	SECTION("only with the bus among the tracks")
	{
		run(bus.client, "range.insertSilence", {{"start", 48000}, {"end", 96000}, {"tracks", {bus.track}}});
		CHECK(bus.points() == Points{BusLane::at(0, 0.0), BusLane::at(24000, -3.0), BusLane::at(72000, -6.0)});
		run(bus.client, "range.insertSilence", {{"start", 48000}, {"end", 96000}, {"tracks", {bus.bus}}});
		const Points points = bus.points();
		CHECK(std::count(points.begin(), points.end(), BusLane::at(120000, -6.0)) == 1);
	}

	SECTION("Copy and Paste, Paste Time, and moving the range")
	{
		CHECK(run(bus.client, "range.copy", {{"start", 0}, {"end", 48000}}).at("lanes") == 1);
		run(bus.client, "range.paste", {{"position", 96000}, {"time", true}});
		Points points = bus.points();
		CHECK(std::count(points.begin(), points.end(), BusLane::at(120000, -3.0)) == 1);
		run(bus.client, "history.undo");
		// Onto other tracks: the bus keeps its own.
		run(bus.client, "range.paste", {{"position", 96000}, {"track", bus.track}});
		points = bus.points();
		CHECK(std::count(points.begin(), points.end(), BusLane::at(120000, -3.0)) == 1);
		run(bus.client, "history.undo");
		const bool copy = GENERATE(false, true);
		run(bus.client, "range.move",
			{{"start", 12000}, {"end", 48000}, {"tracks", {bus.track, bus.bus}}, {"position", 108000}, {"copy", copy}});
		points = bus.points();
		CHECK(std::count(points.begin(), points.end(), BusLane::at(120000, -3.0)) == 1);
		CHECK(std::count(points.begin(), points.end(), BusLane::at(24000, -3.0)) == (copy ? 1 : 0));
	}

	SECTION("Flatten Chain repeats it with the sections")
	{
		const int64_t end = gnubase::test::ticks(48000);
		const Json event = run(bus.client, "arranger.add", {{"position", 0}, {"end", end}}).at("event").at("id");
		run(bus.client, "arranger.setChain", {{"steps", {{{"event", event}, {"repeats", 2}}}}});
		run(bus.client, "arranger.flatten");
		const Points points = bus.points();
		CHECK(std::count(points.begin(), points.end(), BusLane::at(24000, -3.0)) == 1);
		CHECK(std::count(points.begin(), points.end(), BusLane::at(72000, -3.0)) == 1);
	}
}

TEST_CASE("a bus's row has a height in the track layout, saved with the project", "[unit]")
{
	Output output;
	run(output.client, "trackLayout.set", {{"heights", {{{"track", output.bus}, {"height", 80.0}}}}});
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "layout.dawproject").u8string();
	run(output.client, "project.save", {{"path", path}});
	run(output.client, "project.new");
	run(output.client, "project.load", {{"path", path}});
	const Json heights = run(output.client, "trackLayout.get").at("heights");
	REQUIRE(heights.size() == 1);
	CHECK(heights.at(0).at("track") == output.bus);
	CHECK(heights.at(0).at("height") == 80.0);
}

namespace
{
	// An output bus with a second pair of ports in its direct routing slot 2 (reference manual pp. 492-493), on a
	// device with four outputs.
	struct Switched : Output
	{
		Switched()
		{
			run(client, "audio.setDevice",
				{{"sampleRate", 48000.0}, {"blockSize", 64}, {"outputChannels", 4}, {"captureSeconds", 60},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 1000.0}, {"Level", 0.5}}}}}});
			set({{"routes",
				{{{"slot", 2}, {"format", "stereo"}, {"ports", {"Output 3", "Output 4"}}, {"active", false}}}}});
		}

		void set(const Json& routing) { run(client, "bus.set", {{"bus", bus}, {"directRouting", routing}}); }

		static Json route(int number) { return {{"type", "directRoute"}, {"number", number}}; }

		// A lane of the switch of a slot that is on or off from the start and switches at a sample.
		void switchAt(int number, double before, int64_t sample)
		{
			run(client, "automationPoint.add",
				{{"lane", lane(route(number))},
					{"points",
						{{{"position", 0}, {"value", before}, {"shape", "step"}},
							{{"position", gnubase::test::ticks(sample)}, {"value", 1.0 - before},
								{"shape", "step"}}}}});
		}

		// Which of the two pairs of ports play in the last half of the next frames.
		std::pair<bool, bool> plays(int64_t frames)
		{
			const auto start = run(client, "audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>();
			run(client, "audio.render", {{"frames", frames}});
			const Json channels = run(client, "audio.analyze",
				{{"channels", {0, 2}}, {"start", start + (frames / 2)}, {"frames", frames - (frames / 2)}})
									  .at("channels");
			return {channels.at(0).at("peak").get<double>() > 0.1, channels.at(1).at("peak").get<double>() > 0.1};
		}

		std::vector<double> values(int number)
		{
			std::vector<double> list;
			const Json all = lanes();
			for (const Json& each : all)
				if (each.at("target").value("type", "") == "directRoute" && each.at("target").at("number") == number)
					for (const Json& point : each.at("points"))
						list.push_back(point.at("value").get<double>());
			return list;
		}
	};
}

TEST_CASE("an output bus's direct routing switches have lanes, which switch its ports as they play", "[unit]")
{
	// Reference manual p. 493.
	Switched f;
	const Json targets = run(f.client, "automationLane.targets", {{"bus", f.bus}}).at("targets");
	CHECK(std::count_if(targets.begin(), targets.end(),
			  [](const Json& each) { return each.at("target").at("type") == "directRoute"; }) == 8);
	CHECK(targets.back().at("name") == "Direct routing 8");
	CHECK(targets.back().at("group") == "Direct Routing");
	CHECK(f.plays(960) == std::pair{true, false});

	// The lanes play over what the bus has set, without Summing Mode too, and a stop at the start goes back.
	f.switchAt(1, 1.0, 7200);
	f.switchAt(2, 0.0, 7200);
	run(f.client, "transport.locate", {{"position", 0}});
	run(f.client, "transport.play");
	CHECK(f.plays(4800) == std::pair{true, false});
	CHECK(f.plays(9600) == std::pair{false, true});
	run(f.client, "transport.locate", {{"position", 0}});
	CHECK(f.plays(2400) == std::pair{true, false});
	run(f.client, "transport.stop");

	// Without reading, the set ones.
	const Json lanes = f.lanes();
	for (const Json& lane : lanes)
		run(f.client, "automationLane.set", {{"lane", lane.at("id")}, {"read", false}});
	f.set({{"routes", {{{"slot", 2}, {"active", true}}}}});
	CHECK(f.plays(960) == std::pair{false, true});

	// The lanes are saved with the project.
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "switches.dawproject").u8string();
	run(f.client, "project.save", {{"path", path}});
	run(f.client, "project.new");
	run(f.client, "project.load", {{"path", path}});
	CHECK(run(f.client, "project.get").at("automation").size() == 2);

	// Only a top-level output bus has the switches.
	const Json busses = run(f.client, "project.get").at("busses");
	for (const Json& bus : busses)
		if (bus.at("direction") == "input")
			CHECK_THAT(reject(f.client, "automationLane.add", {{"bus", bus.at("id")}, {"target", Switched::route(1)}}),
				ContainsSubstring("top-level output bus"));
	CHECK_THAT(reject(f.client, "automationLane.add", {{"bus", f.bus}, {"target", Switched::route(9)}}),
		ContainsSubstring("target.number"));
}

TEST_CASE("an output bus with inserts follows its direct routing switch lanes", "[unit]")
{
	const int preFaderSlots = GENERATE(0, 1);
	CAPTURE(preFaderSlots);
	Switched f;
	run(f.client, "plugin.insert", {{"channel", f.bus}, {"plugin", "builtin:gainPan"}});
	run(f.client, "bus.set", {{"bus", f.bus}, {"preFaderSlots", preFaderSlots}});
	f.switchAt(1, 1.0, 7200);
	f.switchAt(2, 0.0, 7200);
	run(f.client, "transport.locate", {{"position", 0}});
	run(f.client, "transport.play");
	CHECK(f.plays(4800) == std::pair{true, false});
	CHECK(f.plays(9600) == std::pair{false, true});
}

TEST_CASE(
	"switching an output bus's direct routing while it writes automation records both halves of the switch", "[unit]")
{
	// Reference manual p. 493.
	Switched f;
	run(f.client, "bus.set", {{"bus", f.bus}, {"writeAutomation", true}});
	run(f.client, "transport.play");
	CHECK(f.plays(4800) == std::pair{true, false});
	f.set({{"routes", {{{"slot", 2}, {"active", true}}}}});
	CHECK(f.plays(4800) == std::pair{false, true});
	run(f.client, "transport.stop");
	REQUIRE(!f.values(1).empty());
	REQUIRE(!f.values(2).empty());
	CHECK(f.values(1).front() == 1.0);
	CHECK(f.values(1).back() == 0.0);
	CHECK(f.values(2).front() == 0.0);
	CHECK(f.values(2).back() == 1.0);

	// It plays back where it was made.
	run(f.client, "bus.set", {{"bus", f.bus}, {"writeAutomation", false}});
	run(f.client, "transport.locate", {{"position", 0}});
	run(f.client, "transport.play");
	CHECK(f.plays(3840) == std::pair{true, false});
	CHECK(f.plays(4800) == std::pair{false, true});
}

TEST_CASE("an output bus's direct routing switch lanes are copied and pasted, not onto an input bus", "[unit]")
{
	// Reference manual pp. 878-879.
	Switched f;
	f.switchAt(2, 0.0, 7200);
	const ObjectId lane = f.lanes().at(0).at("id").get<ObjectId>();
	const auto addBus = [&f](const char* direction)
	{
		return run(f.client, "bus.add", {{"direction", direction}, {"format", "stereo"}})
			.at("bus")
			.at("id")
			.get<ObjectId>();
	};
	const auto lanesOf = [&f](ObjectId bus)
	{ return run(f.client, "automationLane.list", {{"bus", bus}}).at("lanes"); };
	const auto switchedOnAt = [&lanesOf](ObjectId bus, int64_t sample)
	{
		const Points points = BusLane::pointsOf(lanesOf(bus).at(0));
		return std::count(points.begin(), points.end(), BusLane::at(sample, 1.0)) == 1;
	};
	CHECK(run(f.client, "automation.copy", {{"start", 0}, {"end", 24000}, {"tracks", {f.bus}}}).at("lanes") == 1);

	// Later onto its own bus, as Paste Automation of All Tracks does and onto its lane.
	CHECK(run(f.client, "automation.paste", {{"start", 48000}, {"end", 72000}}).at("lanes") == Json::array({lane}));
	CHECK(switchedOnAt(f.bus, 55200));
	CHECK(run(f.client, "automation.paste", {{"start", 96000}, {"end", 120000}, {"lanes", {lane}}}).at("lanes") ==
		Json::array({lane}));
	CHECK(switchedOnAt(f.bus, 103200));

	// Onto a second output bus, which gets a lane.
	const ObjectId output = addBus("output");
	CHECK(run(f.client, "automation.paste", {{"start", 0}, {"end", 24000}, {"tracks", {output}}}).at("lanes").size() ==
		1);
	REQUIRE(lanesOf(output).size() == 1);
	CHECK(lanesOf(output).at(0).at("target") == Switched::route(2));
	CHECK(switchedOnAt(output, 7200));

	// An input bus has no switches.
	const ObjectId input = addBus("input");
	CHECK(run(f.client, "automation.paste", {{"start", 0}, {"end", 24000}, {"tracks", {input}}}).at("lanes").empty());
	CHECK(lanesOf(input).empty());
}

TEST_CASE("the test signal and the main meter follow an output bus's switch lanes", "[unit]")
{
	// docs/features/routing.md; only the test signal sounds, no input.
	Switched f;
	run(f.client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"blockSize", 64}, {"outputChannels", 4}, {"captureSeconds", 60}});
	f.switchAt(1, 1.0, 9600);
	f.switchAt(2, 0.0, 9600);
	run(f.client, "transport.locate", {{"position", 0}});
	run(f.client, "transport.play");
	run(f.client, "audio.testSignal", {{"enabled", true}});
	const auto mainPeak = [&f] { return run(f.client, "meter.get").at("main").at("peak").at(0).get<double>(); };
	const auto plays = [&f](int64_t frames)
	{
		const auto start = run(f.client, "audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>();
		run(f.client, "audio.render", {{"frames", frames}});
		const Json channels = run(f.client, "audio.analyze",
			{{"channels", {0, 2}}, {"start", start + (frames / 2)}, {"frames", frames - (frames / 2)}})
								  .at("channels");
		return std::pair{channels.at(0).at("peak").get<double>(), channels.at(1).at("peak").get<double>()};
	};
	const auto before = plays(7200);
	CHECK_THAT(before.first, WithinAbs(0.1, 0.001));
	CHECK(before.second == 0.0);
	CHECK_THAT(mainPeak(), WithinAbs(-20.0, 0.1));
	const auto after = plays(19200);
	CHECK(after.first == 0.0);
	CHECK_THAT(after.second, WithinAbs(0.1, 0.001));
	CHECK_THAT(mainPeak(), WithinAbs(-20.0, 0.1)); // of the pair that plays now
}

TEST_CASE("a bus's inserts have automation lanes for their parameters", "[unit]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const ObjectId main = run(client, "project.get").at("busses").at(0).at("id").get<ObjectId>();
	const ObjectId slot = run(client, "plugin.insert", {{"channel", main}, {"plugin", "builtin:gainPan"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	gnubase::test::waitForPlugin(client, slot);
	const Json target = {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}};

	// automationLane.targets lists the plugin's parameters with the bus's group and set.
	const Json targets = run(client, "automationLane.targets", {{"bus", main}}).at("targets");
	const auto listed = std::find_if(
		targets.begin(), targets.end(), [&target](const Json& each) { return each.at("target") == target; });
	REQUIRE(listed != targets.end());
	CHECK(listed->at("name") == "Gain");
	CHECK(listed->at("group") == "Gain and pan");
	CHECK(listed->at("parameterGroup") == "inserts");
	CHECK(listed->at("parameterSet") == 1);
	CHECK(listed->at("lane") == 0);

	const ObjectId lane =
		run(client, "automationLane.add", {{"bus", main}, {"target", target}}).at("lane").at("id").get<ObjectId>();
	const Json laneJson = run(client, "automationLane.list", {{"bus", main}}).at("lanes").at(0);
	CHECK(laneJson.at("id") == lane);
	CHECK(laneJson.at("bus") == main);
	CHECK(laneJson.at("track") == 0);
	const Json withLane = run(client, "automationLane.targets", {{"bus", main}}).at("targets");
	const auto marked = std::find_if(
		withLane.begin(), withLane.end(), [&target](const Json& each) { return each.at("target") == target; });
	REQUIRE(marked != withLane.end());
	CHECK(marked->at("lane") == lane);
	CHECK_THAT(reject(client, "automationLane.add", {{"bus", main}, {"target", target}}),
		ContainsSubstring("already has this automation lane"));
	CHECK_THAT(reject(client, "automationLane.add",
				   {{"bus", main}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 9999}}}}),
		ContainsSubstring("has no parameter"));

	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});

	// The lane goes with the plugin and undo brings it back.
	run(client, "plugin.remove", {{"slot", slot}});
	CHECK(run(client, "automationLane.list", {{"bus", main}}).at("lanes").empty());
	run(client, "history.undo");
	CHECK(run(client, "automationLane.list", {{"bus", main}}).at("lanes").size() == 1);

	// Moving the plugin to another slot of the bus keeps the lane; another bus or a channel takes it away.
	run(client, "plugin.insert", {{"channel", main}, {"plugin", "builtin:eq"}});
	run(client, "plugin.move", {{"slot", slot}, {"index", 1}});
	CHECK(run(client, "automationLane.list", {{"bus", main}}).at("lanes").size() == 1);
	const ObjectId other = run(client, "bus.add", {{"direction", "input"}}).at("bus").at("id").get<ObjectId>();
	run(client, "plugin.move", {{"slot", slot}, {"channel", other}, {"index", 0}});
	CHECK(run(client, "automationLane.list", {{"bus", main}}).at("lanes").empty());
	run(client, "history.undo");
	CHECK(run(client, "automationLane.list", {{"bus", main}}).at("lanes").size() == 1);
	const ObjectId channelId = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	run(client, "plugin.move", {{"slot", slot}, {"channel", channelId}, {"index", 0}});
	CHECK(run(client, "automationLane.list", {{"bus", main}}).at("lanes").empty());
	run(client, "history.undo");
	CHECK(run(client, "automationLane.list", {{"bus", main}}).at("lanes").size() == 1);

	// Saved with the project and loaded again.
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "plugin-lane.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.new");
	run(client, "project.load", {{"path", path}});
	const Json loaded = run(client, "project.get").at("automation");
	REQUIRE(loaded.size() == 1);
	CHECK(loaded.at(0).at("bus") == main);
	CHECK(loaded.at(0).at("target") == target);
	CHECK(loaded.at(0).at("points").size() == 1);
}

TEST_CASE("an output bus insert's parameter lane writes during playback, plays sample-accurately and is saved",
	"[integration]")
{
	Output output;
	const ObjectId slot = run(output.client, "plugin.insert", {{"channel", output.bus}, {"plugin", "builtin:gainPan"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	gnubase::test::waitForPlugin(output.client, slot);
	const Json target = {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}};
	const ObjectId lane = output.lane(target);
	run(output.client, "automationLane.set", {{"lane", lane}, {"write", true}});

	// A curve written while playback runs: 0 dB, then -12 dB, -6 dB and back to 0 dB every 2400 samples.
	run(output.client, "transport.play");
	const auto writeGain = [&](double value)
	{ run(output.client, "parameter.set", {{"channel", output.bus}, {"target", target}, {"value", value}}); };
	run(output.client, "audio.render", {{"frames", 2400}});
	writeGain(-12.0);
	run(output.client, "audio.render", {{"frames", 2400}});
	writeGain(-6.0);
	run(output.client, "audio.render", {{"frames", 2400}});
	writeGain(0.0);
	run(output.client, "transport.stop");
	const Json points = output.lanes().at(0).at("points");
	// The middle write is on the line from the first to the last, so reduction keeps the ramp's ends.
	REQUIRE(points.size() == 3);
	CHECK(points.at(0).at("position") == gnubase::test::ticks(0));
	CHECK(points.at(1).at("position") == gnubase::test::ticks(2400));
	CHECK(points.at(2).at("position") == gnubase::test::ticks(7200));
	CHECK(points.at(1).at("value").get<double>() == -12.0);
	CHECK(points.at(2).at("value").get<double>() == 0.0);

	// Saved with the project, and it plays the same curve after loading.
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "master-automation.dawproject").u8string();
	run(output.client, "project.save", {{"path", path}});
	run(output.client, "project.new");
	run(output.client, "project.load", {{"path", path}});
	gnubase::test::waitForPlugin(output.client, slot);
	run(output.client, "transport.locate", {{"position", 0}});
	run(output.client, "transport.play");
	const auto renderAndCapture = [&](int64_t frames)
	{
		const auto start = run(output.client, "audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>();
		run(output.client, "audio.render", {{"frames", frames}});
		return run(output.client, "audio.capture", {{"channel", 0}, {"start", start}, {"frames", frames}})
			.at("samples")
			.get<std::vector<float>>();
	};
	const std::vector<float> played = renderAndCapture(9600);

	// Without reading, the static 0 dB plays: the reference for the sine.
	run(output.client, "automationLane.set", {{"lane", lane}, {"read", false}});
	run(output.client, "transport.locate", {{"position", 0}});
	const std::vector<float> reference = renderAndCapture(9600);
	const auto gain = [](double decibels) { return std::pow(10.0, decibels / 20.0); };
	const auto expected = [&gain](int64_t position)
	{
		if (position < 2400)
			return gain(0.0);
		if (position < 7200)
		{
			const int64_t sampled = 2400 + ((position - 2400) / 64 * 64);
			return gain(-12.0 + (12.0 * static_cast<double>(sampled - 2400) / 4800.0));
		}
		return gain(0.0);
	};
	size_t wrong = 0;
	size_t first = 0;
	for (size_t i = 0; i < played.size(); ++i)
		if (std::abs(played[i] - (reference[i] * static_cast<float>(expected(static_cast<int64_t>(i))))) > 1e-6f &&
			wrong++ == 0)
			first = i;
	INFO(wrong << " wrong samples, the first at frame " << first);
	CHECK(wrong == 0);
}
