// SPDX-License-Identifier: GPL-3.0-or-later
// Cut, Copy and Paste of automation points and copies of them (#2876, docs/features/automation-tracks.md) through the
// engine's commands automationPoint.copy, .cut, .paste and .duplicate.
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
using gnubase::test::ticks;

namespace
{
	using Point = std::pair<int64_t, double>;
	using Points = std::vector<Point>;

	struct Clipboard
	{
		Json run(const std::string& command, Json parameters = Json::object())
		{
			const Result result = client.call(command, std::move(parameters));
			INFO(command << " failed: " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string reject(const std::string& command, Json parameters)
		{
			const Json before = run("project.get");
			const Json history = run("history.get");
			const Result result = client.call(command, std::move(parameters));
			INFO(command << " succeeded: " << result.value.dump());
			REQUIRE(!result.ok());
			CHECK(run("project.get") == before); // a refused command leaves nothing behind
			CHECK(run("history.get") == history);
			return result.error;
		}

		ObjectId addTrack(const char* type = "audio", const char* timeBase = "linear")
		{
			const auto track = run("track.add", {{"type", type}}).at("track").at("id").get<ObjectId>();
			run("track.set", {{"track", track}, {"timeBase", timeBase}});
			return track;
		}

		ObjectId channelOf(ObjectId track)
		{
			const Json project = run("project.get");
			const Json& tracks = project.at("tracks");
			const auto found = std::find_if(
				tracks.begin(), tracks.end(), [track](const Json& each) { return each.at("id") == track; });
			REQUIRE(found != tracks.end());
			return found->at("channel").get<ObjectId>();
		}

		ObjectId addLane(ObjectId track, const Json& target, const std::vector<Json>& points = {})
		{
			const auto lane =
				run("automationLane.add", {{"track", track}, {"target", target}}).at("lane").at("id").get<ObjectId>();
			if (!points.empty())
				run("automationPoint.add", {{"lane", lane}, {"points", points}});
			return lane;
		}

		Json lane(ObjectId id)
		{
			const Json project = run("project.get");
			const Json& lanes = project.at("automation");
			const auto found =
				std::find_if(lanes.begin(), lanes.end(), [id](const Json& each) { return each.at("id") == id; });
			REQUIRE(found != lanes.end());
			return *found;
		}

		Points points(ObjectId id, const char* which = "points")
		{
			Points list;
			const Json found = lane(id).value(which, Json::array());
			for (const Json& point : found)
				list.emplace_back(point.at("position").get<int64_t>(), point.at("value").get<double>());
			return list;
		}

		// The ids of the lane's points from the first to the last, as places in its curve.
		Json ids(ObjectId id, size_t first, size_t last)
		{
			const Json found = lane(id).at("points");
			Json list = Json::array();
			for (size_t i = first; i <= last; ++i)
				list.push_back(found.at(i).at("id"));
			return list;
		}

		// Copies points of one lane, those given or all.
		Json copy(ObjectId lane, const Json& points = Json())
		{
			Json item = {{"lane", lane}};
			if (!points.is_null())
				item["points"] = points;
			return run("automationPoint.copy", {{"lanes", Json::array({item})}});
		}

		size_t steps() { return run("history.get").at("steps").size(); }

		Engine engine;
		Client client{engine};
	};

	Json volumeTarget()
	{
		return {{"type", "volume"}};
	}

	Json panTarget()
	{
		return {{"type", "pan"}};
	}

	Json point(int64_t position, double value, const char* shape = "linear")
	{
		return {{"position", position}, {"value", value}, {"shape", shape}};
	}

	Json lanes(const std::vector<Json>& items)
	{
		return {{"lanes", items}};
	}
}

TEST_CASE("copied automation points paste at the project cursor in place of the points in their range", "[unit]")
{
	Clipboard f;
	const ObjectId track = f.addTrack();
	Json bent = point(1000, -5.0, "curve");
	bent["curve"] = 0.5;
	Json end = point(2000, -3.0);
	end["terminator"] = true;
	const ObjectId volume = f.addLane(track, volumeTarget(),
		{point(0, -6.0), bent, point(2000, -4.0, "step"), end, point(5000, -9.0), point(5500, -10.0),
			point(6000, -11.0), point(9000, -12.0)});

	const Json before = f.run("project.get");
	const Json history = f.run("history.get");
	CHECK(
		f.copy(volume, f.ids(volume, 1, 3)) == Json{{"lanes", 1}, {"points", 3}, {"stepped", false}, {"trim", false}});
	CHECK(f.run("project.get") == before);
	CHECK(f.run("history.get") == history);

	// At the cursor, one undo step. The points on both edges of the pasted range go too.
	f.run("transport.locate", {{"position", 5000}});
	const Json pasted = f.run("automationPoint.paste");
	CHECK(f.steps() == history.at("steps").size() + 1);
	CHECK(f.run("history.get").at("steps").back().at("action") == "Paste automation points");
	const Points once = {
		{0, -6.0}, {1000, -5.0}, {2000, -4.0}, {2000, -3.0}, {5000, -5.0}, {6000, -4.0}, {6000, -3.0}, {9000, -12.0}};
	CHECK(f.points(volume) == once);
	CHECK(pasted.at("lanes").size() == 1);
	CHECK(pasted.at("lanes").at(0).at("lane") == volume);
	CHECK(pasted.at("lanes").at(0).at("points") == f.ids(volume, 4, 6));
	// They keep their shapes, bends and terminators, and the jump its order.
	const Json points = f.lane(volume).at("points");
	CHECK(points.at(4).at("shape") == "curve");
	CHECK(points.at(4).at("curve") == 0.5);
	CHECK(points.at(5).at("shape") == "step");
	CHECK(points.at(6).at("terminator") == true);
	f.run("history.undo");
	CHECK(f.run("project.get") == before);
	f.run("history.redo");
	CHECK(f.lane(volume).at("points") == points);

	// Again elsewhere: a point just outside the range stays.
	f.run("automationPoint.paste", {{"position", 6001}});
	Points twice(once.begin(), once.begin() + 7);
	twice.insert(twice.end(), {{6001, -5.0}, {7001, -4.0}, {7001, -3.0}, {9000, -12.0}});
	CHECK(f.points(volume) == twice);
}

TEST_CASE("cutting automation points removes and copies them in one undo step, of several lanes too", "[unit]")
{
	Clipboard f;
	const ObjectId track = f.addTrack();
	const ObjectId volume = f.addLane(track, volumeTarget(), {point(0, -6.0), point(1000, -5.0), point(2000, -4.0)});
	const ObjectId pan = f.addLane(track, panTarget(), {point(1500, -1.0), point(3000, 1.0)});
	const Json before = f.run("project.get");
	std::mutex mutex;
	std::vector<Json> copied;
	const Listener listener(f.engine,
		[&](const Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "automationPoint.copied")
				copied.push_back(event.data);
		});
	const size_t steps = f.steps();
	const Json result = f.run("automationPoint.cut",
		lanes({{{"lane", volume}, {"points", f.ids(volume, 1, 1)}}, {{"lane", pan}}})); // of pan every point
	CHECK(result == Json{{"lanes", 2}, {"points", 3}, {"stepped", false}, {"trim", false}});
	{
		const std::scoped_lock lock(mutex);
		CHECK(copied == std::vector<Json>{result});
	}
	CHECK(f.steps() == steps + 1);
	CHECK(f.points(volume) == Points{{0, -6.0}, {2000, -4.0}});
	CHECK(f.points(pan).empty());
	f.run("history.undo");
	CHECK(f.run("project.get") == before);
	f.run("history.redo");

	// Each goes back onto its lane, as far from the earliest as it was.
	f.run("automationPoint.paste", {{"position", 5000}});
	CHECK(f.points(volume) == Points{{0, -6.0}, {2000, -4.0}, {5000, -5.0}});
	CHECK(f.points(pan) == Points{{5500, -1.0}, {7000, 1.0}});
	CHECK_THAT(f.reject("automationPoint.paste", {{"lane", pan}}), ContainsSubstring("several lanes"));
}

TEST_CASE("automation points paste onto other parameters in their range, and a step curve's only onto one", "[unit]")
{
	Clipboard f;
	const ObjectId track = f.addTrack();
	const ObjectId other = f.addTrack();
	const ObjectId pan = f.addLane(track, panTarget(), {point(0, -1.0), point(1000, 0.0), point(2000, 1.0)});
	const Json slot =
		f.run("plugin.insert", {{"channel", f.channelOf(other)}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	const Json targets = f.run("automationLane.targets", {{"track", other}}).at("targets");
	const auto info = std::find_if(targets.begin(), targets.end(), [](const Json& each)
		{ return each.at("target").at("type") == "plugin" && each.at("target").at("parameter") == 0; });
	REQUIRE(info != targets.end());
	const double minimum = info->at("minimum").get<double>();
	const double maximum = info->at("maximum").get<double>();
	REQUIRE(minimum < -1.0);

	// Onto a plugin's parameter, a value keeps its place between the minimum and the maximum.
	const ObjectId plugin = f.addLane(other, info->at("target"));
	f.copy(pan);
	f.run("automationPoint.paste", {{"lane", plugin}, {"position", 500}});
	const Points scaled = f.points(plugin);
	REQUIRE(scaled.size() == 3);
	CHECK(scaled[0] == Point{500, minimum});
	CHECK(scaled[1].second == Approx((minimum + maximum) / 2.0));
	CHECK(scaled[2] == Point{2500, maximum});

	// Decibels stay decibels, from a fader to a send and when the project's maximum volume changes.
	const ObjectId volume = f.addLane(track, volumeTarget(), {point(0, -20.0), point(1000, 6.0)});
	const ObjectId send = f.addLane(track, {{"type", "sendLevel"}, {"number", 1}});
	f.copy(volume);
	f.run("automationPoint.paste", {{"lane", send}, {"position", 0}});
	CHECK(f.points(send) == Points{{0, -20.0}, {1000, 6.0}});
	f.run("project.set", {{"maxVolume", 12.0}});
	f.run("automationPoint.paste", {{"position", 5000}});
	CHECK(f.points(volume) == Points{{0, -20.0}, {1000, 6.0}, {5000, -20.0}, {6000, 6.0}});

	// None goes past the maximum volume when it was lowered since, scaled values and changed copies neither.
	f.run("automationPoint.add", {{"lane", volume}, {"points", Json::array({point(9000, 11.0)})}});
	f.copy(volume, f.ids(volume, 4, 4));
	f.run("project.set", {{"maxVolume", 6.0}});
	f.run("automationPoint.paste", {{"position", 10000}});
	CHECK(f.points(volume).back() == Point{10000, 6.0});
	f.run("automationPoint.paste", {{"lane", send}, {"position", 10000}});
	CHECK(f.points(send).back() == Point{10000, 6.0});
	f.copy(pan, f.ids(pan, 2, 2));
	f.run("automationPoint.paste", {{"lane", volume}, {"position", 11000}});
	CHECK(f.points(volume).back() == Point{11000, 6.0});
	const Json louder = {{"id", f.ids(volume, 0, 0).at(0)}, {"value", 12.0}};
	CHECK_THAT(f.reject("automationPoint.duplicate", {{"lane", volume}, {"points", Json::array({louder})}}),
		ContainsSubstring("-144 to 6"));

	// On/off curves take each other's points and no ramp's, nor the other way round.
	const ObjectId mute = f.addLane(track, {{"type", "mute"}}, {point(0, 1.0, "step"), point(1000, 0.0, "step")});
	const ObjectId otherMute = f.addLane(other, {{"type", "mute"}});
	CHECK_THAT(
		f.reject("automationPoint.paste", {{"lane", mute}, {"position", 0}}), ContainsSubstring("has a step curve"));
	CHECK(f.copy(mute).at("stepped") == true);
	CHECK_THAT(
		f.reject("automationPoint.paste", {{"lane", pan}, {"position", 0}}), ContainsSubstring("has a ramp curve"));
	f.run("automationPoint.paste", {{"lane", otherMute}, {"position", 48000}});
	CHECK(f.points(otherMute) == Points{{48000, 1.0}, {49000, 0.0}});

	// The plugin gone, its lane goes with it: the points can't go back, but onto another lane.
	f.copy(plugin);
	f.run("plugin.remove", {{"slot", slot}});
	f.reject("automationPoint.paste", {{"position", 0}});
	f.run("automationPoint.paste", {{"lane", pan}, {"position", 10000}});
	CHECK(f.points(pan).back() == Point{12000, 1.0});
}

TEST_CASE("automation points keep their distances in the time base they were copied in", "[unit]")
{
	Clipboard f;
	const ObjectId musical = f.addTrack("audio", "musical");
	const ObjectId linear = f.addTrack();
	const ObjectId beats = f.addLane(musical, volumeTarget(), {point(0, -6.0), point(ticks(24000), -12.0)});
	const ObjectId time = f.addLane(linear, volumeTarget(), {point(0, -3.0), point(24000, -9.0)});

	// 120 BPM up to bar 3 (4 s), then 60: a quarter lasts half a second, then a whole one.
	f.run("project.set", {{"tempoTrackActive", true}});
	f.run("tempo.add", {{"position", 0}, {"bpm", 120.0}});
	f.run("tempo.add", {{"position", ticks(192000)}, {"bpm", 60.0}, {"ramp", false}});
	f.copy(beats);
	f.run("automationPoint.paste", {{"position", 192000}});
	CHECK(f.points(beats).at(2).first == ticks(192000));
	CHECK(f.points(beats).at(3).first == ticks(216000)); // a quarter
	f.run("automationPoint.paste", {{"lane", time}, {"position", 192000}});
	CHECK(f.points(time).at(2) == Point{192000, -6.0});
	CHECK(f.points(time).at(3) == Point{240000, -12.0}); // a second

	f.copy(time, f.ids(time, 0, 1));
	f.run("automationPoint.paste", {{"lane", beats}, {"position", 288000}});
	CHECK(f.points(beats).at(4).first == ticks(240000));
	CHECK(f.points(beats).at(5).first == ticks(252000)); // half a second: an eighth
}

TEST_CASE("automation points paste onto a bus, a target without a lane, and back onto a lane that is gone", "[unit]")
{
	Clipboard f;
	const Json busses = f.run("project.get").at("busses");
	const auto output =
		std::find_if(busses.begin(), busses.end(), [](const Json& each) { return each.at("direction") == "output"; });
	REQUIRE(output != busses.end());
	const auto bus = output->at("id").get<ObjectId>();
	const Json gain = {{"type", "strip"}, {"parameter", 0}};
	const ObjectId track = f.addTrack("audio", "musical");
	const ObjectId source = f.addLane(track, gain, {point(0, -6.0), point(ticks(24000), -12.0)});
	f.copy(source);

	// The lane comes in the paste's undo step, and only if it pastes.
	const Json before = f.run("project.get");
	const Json target = {{"bus", bus}, {"target", gain}};
	CHECK_THAT(f.reject("automationPoint.paste", {{"target", target}, {"position", (int64_t{1} << 48) - 1000}}),
		ContainsSubstring("longest project"));
	const Json pasted = f.run("automationPoint.paste", {{"target", target}, {"position", 24000}});
	const auto lane = pasted.at("lanes").at(0).at("lane").get<ObjectId>();
	CHECK(f.lane(lane).at("bus") == bus);
	CHECK(f.points(lane) == Points{{ticks(24000), -6.0}, {ticks(48000), -12.0}});
	f.run("automationPoint.paste", {{"target", target}, {"position", 96000}}); // onto the lane it has now
	CHECK(f.points(lane).size() == 4);
	f.run("history.undo", {{"steps", 2}});
	CHECK(f.run("project.get") == before);

	// Copied from the bus, whose lane an undo then takes away: the paste adds it again.
	f.run("history.redo");
	f.copy(lane);
	f.run("history.undo");
	CHECK(f.run("automationLane.list", {{"bus", bus}}).at("lanes").empty());
	f.run("automationPoint.paste", {{"position", 0}});
	const Json again = f.run("automationLane.list", {{"bus", bus}}).at("lanes");
	REQUIRE(again.size() == 1);
	CHECK(f.points(again.at(0).at("id").get<ObjectId>()) == Points{{0, -6.0}, {ticks(24000), -12.0}});

	// And from one of its direct routing switches (#108) onto another's, which had no lane.
	const auto route = [](int number) { return Json{{"type", "directRoute"}, {"number", number}}; };
	const auto first =
		f.run("automationLane.add", {{"bus", bus}, {"target", route(1)}}).at("lane").at("id").get<ObjectId>();
	f.run("automationPoint.add",
		{{"lane", first}, {"points", {point(0, 1.0, "step"), point(ticks(24000), 0.0, "step")}}});
	f.copy(first);
	const Json switched =
		f.run("automationPoint.paste", {{"target", {{"bus", bus}, {"target", route(2)}}}, {"position", 24000}});
	const auto second = switched.at("lanes").at(0).at("lane").get<ObjectId>();
	CHECK(f.lane(second).at("target") == route(2));
	CHECK(f.points(second) == Points{{ticks(24000), 1.0}, {ticks(48000), 0.0}});

	// Not onto a track that is gone.
	f.copy(source);
	f.run("track.remove", {{"track", track}});
	CHECK_THAT(f.reject("automationPoint.paste", {{"position", 0}}), ContainsSubstring("no track or bus"));
}

TEST_CASE("a trim curve's automation points go into a volume lane's trim curve", "[unit]")
{
	Clipboard f;
	const ObjectId track = f.addTrack();
	const ObjectId other = f.addTrack();
	const ObjectId volume = f.addLane(track, volumeTarget(), {point(0, -6.0)});
	const ObjectId otherVolume = f.addLane(other, volumeTarget(), {point(0, -7.0)});
	const ObjectId pan = f.addLane(track, panTarget());
	f.run("automationPoint.add",
		{{"lane", volume}, {"trim", true}, {"points", Json::array({point(0, 3.0), point(1000, -2.0)})}});
	CHECK(f.run("automationPoint.copy", lanes({{{"lane", volume}, {"trim", true}}})).at("trim") == true);
	f.run("automationPoint.paste", {{"position", 4000}});
	CHECK(f.points(volume, "trim") == Points{{0, 3.0}, {1000, -2.0}, {4000, 3.0}, {5000, -2.0}});
	f.run("automationPoint.paste", {{"lane", otherVolume}, {"position", 0}});
	CHECK(f.points(otherVolume, "trim") == Points{{0, 3.0}, {1000, -2.0}});
	CHECK(f.points(volume) == Points{{0, -6.0}});
	CHECK(f.points(otherVolume) == Points{{0, -7.0}});
	CHECK_THAT(
		f.reject("automationPoint.paste", {{"lane", pan}}), ContainsSubstring("only volume and cue send level lanes"));

	// With Trim on, Copy takes the trim curve's points without being told, and the lane's own go back to its own.
	f.run("automation.set", {{"trim", true}});
	CHECK(f.copy(volume).at("points") == 4);
	f.run("automationPoint.copy", lanes({{{"lane", volume}, {"trim", false}}}));
	f.run("automationPoint.paste", {{"position", 2000}});
	CHECK(f.points(volume) == Points{{0, -6.0}, {2000, -6.0}});
	CHECK(f.points(volume, "trim").size() == 4);
}

TEST_CASE("automation points that can't be copied or pasted are refused and change nothing", "[unit]")
{
	Clipboard f;
	const ObjectId track = f.addTrack();
	const ObjectId volume = f.addLane(track, volumeTarget(), {point(0, -6.0), point(1000, -5.0)});
	const ObjectId pan = f.addLane(track, panTarget());
	CHECK_THAT(f.reject("automationPoint.paste", {{"position", 0}}), ContainsSubstring("nothing to paste"));
	CHECK_THAT(f.reject("automationPoint.copy", lanes({{{"lane", pan}}})), ContainsSubstring("no automation points"));
	CHECK_THAT(f.reject("automationPoint.copy", lanes({{{"lane", pan}, {"trim", true}}})), ContainsSubstring("volume"));
	CHECK_THAT(f.reject("automationPoint.cut", lanes({{{"lane", volume}, {"points", {999999}}}})),
		ContainsSubstring("no automation point 999999"));
	CHECK_THAT(f.reject("automationPoint.cut", lanes({{{"lane", volume}}, {{"lane", volume}}})),
		ContainsSubstring("given twice"));
	f.copy(volume);
	f.reject("automationPoint.copy", lanes({{{"lane", pan}}})); // keeps what was copied

	constexpr int64_t longest = int64_t{1} << 48;
	CHECK_THAT(f.reject("automationPoint.paste", {{"position", longest - 999}}), ContainsSubstring("longest project"));
	CHECK_THAT(f.reject("automationPoint.paste", {{"position", longest + 1}}), ContainsSubstring("longest project"));
	CHECK_THAT(f.reject("automationPoint.paste", {{"position", -1}}), ContainsSubstring("negative"));
	const Json target = {{"track", track}, {"target", volumeTarget()}};
	CHECK_THAT(
		f.reject("automationPoint.paste", {{"lane", volume}, {"target", target}}), ContainsSubstring("not both"));
	CHECK_THAT(f.reject("automationPoint.paste", {{"target", {{"target", volumeTarget()}}}}),
		ContainsSubstring("either a track or a bus"));
	// The longest project's end is the furthest the last point goes, past everything else in the project.
	f.run("automationPoint.paste", {{"position", longest - 1000}});
	CHECK(f.points(volume).back() == Point{longest, -5.0});

	f.run("project.new");
	CHECK_THAT(f.reject("automationPoint.paste", {{"position", 0}}), ContainsSubstring("nothing to paste"));
}

TEST_CASE("the automation points' clipboard and the others leave each other alone", "[unit]")
{
	Clipboard f;
	const ObjectId track = f.addTrack();
	const ObjectId volume = f.addLane(track, volumeTarget(), {point(0, -6.0), point(1000, -5.0)});
	const ObjectId midi = f.addTrack("midi");
	f.run("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 1000}});
	f.run("range.copy", {{"start", 0}, {"end", 2000}, {"tracks", {midi}}});
	f.run("automation.copy", {{"start", 0}, {"end", 500}, {"lanes", {volume}}});
	f.copy(volume);
	f.run("range.paste", {{"position", 48000}});
	CHECK(f.run("project.get").at("midiParts").size() == 2);
	f.run("automationPoint.paste", {{"position", 3000}});
	CHECK(f.points(volume) == Points{{0, -6.0}, {1000, -5.0}, {3000, -6.0}, {4000, -5.0}});
	f.run("automation.paste", {{"start", 10000}, {"end", 10500}});
	CHECK(f.points(volume).back().first == 10500);
}

TEST_CASE("pasted automation points in an event's range follow the event with Automation Follows Events", "[unit]")
{
	Clipboard f;
	const ObjectId track = f.addTrack("midi");
	const ObjectId lane =
		f.addLane(track, {{"type", "controller"}, {"number", 1}}, {point(0, 0.25), point(1000, 0.75)});
	const Json part =
		f.run("midiPart.add", {{"track", track}, {"position", 48000}, {"length", 48000}}).at("part").at("id");
	f.run("automation.set", {{"followsEvents", true}});
	f.copy(lane);
	f.run("automationPoint.paste", {{"position", 50000}}); // moves neither the part nor other points
	CHECK(f.points(lane) == Points{{0, 0.25}, {1000, 0.75}, {50000, 0.25}, {51000, 0.75}});
	f.run("midiPart.set", {{"part", part}, {"position", 144000}});
	CHECK(f.points(lane) == Points{{0, 0.25}, {1000, 0.75}, {146000, 0.25}, {147000, 0.75}});
}

TEST_CASE("automationPoint.duplicate puts changed copies of points in place of those where they land", "[unit]")
{
	Clipboard f;
	const ObjectId track = f.addTrack();
	Json bent = point(1000, -90.0, "curve");
	bent["curve"] = -0.5;
	const ObjectId volume = f.addLane(
		track, volumeTarget(), {point(0, -6.0), point(1000, -5.0, "step"), bent, point(1800, -4.0), point(3000, -3.0)});
	const Json before = f.lane(volume);
	const Json ids = f.ids(volume, 0, 2);
	const size_t steps = f.steps();
	// Given in any order; the copies of a jump's points keep theirs, and the originals at 1000 go with the range.
	const Json changes = Json::array({{{"id", ids.at(2)}, {"position", 1900}}, {{"id", ids.at(0)}, {"position", 900}},
		{{"id", ids.at(1)}, {"position", 1900}, {"value", -1.0}}});
	const Json copies = f.run("automationPoint.duplicate", {{"lane", volume}, {"points", changes}}).at("points");
	CHECK(f.steps() == steps + 1);
	CHECK(f.points(volume) == Points{{0, -6.0}, {900, -6.0}, {1900, -1.0}, {1900, -90.0}, {3000, -3.0}});
	REQUIRE(copies.size() == 3);
	CHECK(copies.at(1).at("shape") == "step");
	CHECK(copies.at(2).at("curve") == -0.5);
	const Json after = f.lane(volume).at("points");
	for (size_t i = 0; i < 3; ++i)
		CHECK(copies.at(i) == after.at(i + 1));
	f.run("history.undo");
	CHECK(f.lane(volume) == before);

	CHECK_THAT(f.reject("automationPoint.duplicate", {{"lane", volume}, {"points", Json::array()}}),
		ContainsSubstring("at least one point"));
	const Json far = {{"id", ids.at(0)}, {"position", (int64_t{1} << 48) + 1}};
	CHECK_THAT(f.reject("automationPoint.duplicate", {{"lane", volume}, {"points", Json::array({far})}}),
		ContainsSubstring("longest project"));
	const Json unknown = {{"id", 999999}};
	CHECK_THAT(f.reject("automationPoint.duplicate", {{"lane", volume}, {"points", Json::array({unknown})}}),
		ContainsSubstring("no automation point"));
}

TEST_CASE("automationPoint.cut in a failed history.transaction leaves the points' clipboard as it was", "[unit]")
{
	Clipboard f;
	const ObjectId track = f.addTrack();
	const ObjectId volume = f.addLane(track, volumeTarget(), {point(0, -6.0), point(1000, -5.0), point(2000, -4.0)});
	f.copy(volume, f.ids(volume, 0, 0));
	std::atomic<int> copied = 0;
	const Listener listener(f.engine,
		[&](const Event& event)
		{
			if (event.name == "automationPoint.copied")
				++copied;
		});
	Json commands = Json::array();
	commands.push_back({{"command", "automationPoint.cut"}, {"parameters", lanes({{{"lane", volume}}})}});
	commands.push_back({{"command", "automationPoint.remove"}, {"parameters", {{"lane", 999999}, {"points", {1}}}}});
	CHECK_THAT(f.reject("history.transaction", {{"description", "Cut"}, {"commands", commands}}),
		ContainsSubstring("no automation lane"));
	CHECK(copied == 0); // so what listens keeps what was copied last too, as the display's Paste does
	f.run("automationPoint.paste", {{"position", 5000}});
	CHECK(f.points(volume) == Points{{0, -6.0}, {1000, -5.0}, {2000, -4.0}, {5000, -6.0}});
}

TEST_CASE("automationPoint.cut refused while its track is being rendered leaves the clipboard as it was", "[unit]")
{
	const gnubase::test::TempDir folder;
	Clipboard f;
	f.run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const ObjectId track =
		f.run("track.add", {{"type", "instrument"}, {"timeBase", "linear"}, {"instrument", "testSynth"}})
			.at("track")
			.at("id")
			.get<ObjectId>();
	const Json part = f.run("midiPart.add", {{"track", track}, {"position", 0}, {"length", 48000}}).at("part").at("id");
	f.run("note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", 480}, {"pitch", 60}, {"velocity", 0.8}}}}});
	const ObjectId volume = f.addLane(track, volumeTarget(), {point(0, -6.0), point(1000, -5.0), point(2000, -4.0)});
	f.run("project.save", {{"path", (folder.path() / "project.dawproject").u8string()}});
	f.copy(volume, f.ids(volume, 0, 0));
	const Json finished = gnubase::test::whileHeld(f.engine, f.client, "track.renderInPlace",
		{{"tracks", {track}}, {"processing", "completeSignalPath"}, {"tail", 0}},
		[&](uint64_t)
		{
			CHECK_THAT(
				f.reject("automationPoint.cut", lanes({{{"lane", volume}}})), ContainsSubstring("being rendered"));
		});
	INFO(finished.dump());
	REQUIRE(finished.at("state") == "done");
	f.run("automationPoint.paste", {{"position", 5000}});
	CHECK(f.points(volume) == Points{{0, -6.0}, {1000, -5.0}, {2000, -4.0}, {5000, -6.0}});
}

TEST_CASE("automationPoint.cut with a range copies its points and cuts the curve out as automation.delete", "[unit]")
{
	Clipboard f;
	const ObjectId track = f.addTrack();
	const ObjectId pan =
		f.addLane(track, panTarget(), {point(0, 0.0), point(2000, 1.0), point(3000, 1.0), point(5000, 0.0)});
	const bool virgin = GENERATE(false, true);
	f.run("automation.set", {{"virginTerritory", virgin}});
	f.run("automation.delete", {{"lanes", {pan}}, {"start", 1000}, {"end", 4000}});
	const Points deleted = f.points(pan);
	CHECK(deleted == Points{{0, 0.0}, {1000, 0.5}, {4000, 0.5}, {5000, 0.0}});
	const auto gap = [&] { return f.lane(pan).at("points").at(1).value("terminator", false); };
	CHECK(gap() == virgin);
	f.run("history.undo");

	const size_t steps = f.run("history.get").at("position").get<size_t>();
	const Json range = {{"lane", pan}, {"points", f.ids(pan, 1, 2)}, {"start", 1000}, {"end", 4000}};
	CHECK(f.run("automationPoint.cut", lanes({range})).at("points") == 2);
	CHECK(f.points(pan) == deleted);
	CHECK(gap() == virgin);
	CHECK(f.run("history.get").at("position") == steps + 1);
	f.run("automationPoint.paste", {{"position", 8000}});
	CHECK(f.points(pan) == Points{{0, 0.0}, {1000, 0.5}, {4000, 0.5}, {5000, 0.0}, {8000, 1.0}, {9000, 1.0}});

	CHECK_THAT(f.reject("automationPoint.cut", lanes({{{"lane", pan}, {"start", 1000}}})),
		ContainsSubstring("both start and end"));
}

TEST_CASE("a locked track's automation points are cut, pasted and duplicated as they are added and removed", "[unit]")
{
	// Lock protects a track's events; its automation stays editable (docs/features/track-lock.md).
	Clipboard f;
	const ObjectId track = f.addTrack();
	const ObjectId volume = f.addLane(track, volumeTarget(), {point(0, -6.0), point(1000, -5.0)});
	f.run("track.set", {{"track", track}, {"lock", true}});
	f.run("automationPoint.add", {{"lane", volume}, {"points", {point(2000, -4.0)}}});
	f.run("automationPoint.remove", {{"lane", volume}, {"points", f.ids(volume, 0, 0)}});
	f.run("automationPoint.cut", lanes({{{"lane", volume}, {"points", f.ids(volume, 0, 0)}}}));
	CHECK(f.points(volume) == Points{{2000, -4.0}});
	f.run("automationPoint.paste", {{"position", 3000}});
	const Json copy = {{"id", f.ids(volume, 0, 0).at(0)}, {"position", 4000}};
	f.run("automationPoint.duplicate", {{"lane", volume}, {"points", Json::array({copy})}});
	CHECK(f.points(volume) == Points{{2000, -4.0}, {3000, -5.0}, {4000, -4.0}});
}
