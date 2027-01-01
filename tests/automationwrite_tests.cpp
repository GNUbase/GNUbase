// SPDX-License-Identifier: GPL-3.0-or-later
// Write enable of a whole track, which creates the lanes it writes on demand, and writing of channel.set's pre, eq and
// strip keys (#122, reference manual pp. 870-871).
#include "engine/document/document.h"
#include "engine/engine.h"
#include "platform/audio/device.h"
#include "platform/files.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	// Playback driven offline: the dummy device is set but not started, so audio.render advances playback by exactly
	// the frames given, on a linear audio track (its points in samples).
	struct Offline
	{
		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
		std::mutex mutex;
		std::vector<Json> announced; // automation.writing's writingLanes, in order
		std::vector<Json> deltas;    // and its writingDeltas
		Listener listener{engine, [this](const Event& event)
			{
				if (event.name == "automation.writing")
				{
					const std::scoped_lock lock(mutex);
					announced.push_back(event.data.at("writingLanes"));
					deltas.push_back(event.data.at("writingDeltas"));
				}
			}};

		Offline()
		{
			run(client, "audio.setDevice", {{"blockSize", 64}});
			const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
			track = added.at("id").get<ObjectId>();
			channel = added.at("channel").get<ObjectId>();
		}
		~Offline() { run(client, "transport.stop"); }

		void play(int64_t frames)
		{
			run(client, "transport.play");
			run(client, "audio.render", {{"frames", frames}});
		}

		Json lanes() { return run(client, "automationLane.list", {{"track", track}}).at("lanes"); }

		// The track's lane for a target, or null.
		Json lane(const Json& target)
		{
			for (const Json& each : lanes())
				if (each.at("target") == target)
					return each;
			return nullptr;
		}

		bool writing(const Json& lane)
		{
			const Json ids = run(client, "automation.get").at("writingLanes");
			return std::find(ids.begin(), ids.end(), lane.at("id")) != ids.end();
		}
	};

	Json volumeTarget()
	{
		return {{"type", "volume"}};
	}

	Json preGainTarget()
	{
		return {{"type", "strip"}, {"parameter", 0}};
	}

	Json band2GainTarget()
	{
		return {{"type", "strip"}, {"parameter", 24}};
	}

	Json compressorOnTarget()
	{
		return {{"type", "strip"}, {"parameter", 60}};
	}
}

TEST_CASE("a write-enabled track writes its parameters into lanes it creates on demand", "[unit]")
{
	Offline offline;
	CHECK(run(offline.client, "project.get").at("tracks").at(0).at("writeAutomation") == false);

	SECTION("without it, a change while playing creates no lane")
	{
		offline.play(4800);
		run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -6.0}});
		CHECK(offline.lanes().empty());
	}

	SECTION("with it, channel.set and parameter.set write into new lanes that read")
	{
		CHECK(run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", true}})
				  .at("track")
				  .at("writeAutomation") == true);
		run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -3.0}}); // stopped: nothing
		CHECK(offline.lanes().empty());
		offline.play(4800);
		run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -6.0}});
		run(offline.client, "parameter.set",
			{{"channel", offline.channel}, {"target", preGainTarget()}, {"value", 4.0}});
		const Json volume = offline.lane(volumeTarget());
		const Json gain = offline.lane(preGainTarget());
		REQUIRE(volume != nullptr);
		REQUIRE(gain != nullptr);
		CHECK(volume.at("read") == true);
		CHECK(volume.at("write") == false);     // the track's write enable writes it, not its own
		CHECK(volume.at("points").size() == 2); // the first one is the value from before the write (#2990)
		CHECK(volume.at("points").at(1).at("position") == 4800);
		CHECK(volume.at("points").at(1).at("value") == -6.0);
		CHECK(gain.at("points").at(1).at("value") == 4.0);
		CHECK(offline.writing(volume));
		CHECK(offline.writing(gain));
		{
			// automation.writing announces each change of the lanes that write, for the W buttons.
			const std::scoped_lock lock(offline.mutex);
			CHECK(offline.announced ==
				std::vector<Json>{Json::array({volume.at("id")}), Json::array({volume.at("id"), gain.at("id")})});
		}

		SECTION("turning it off punches the passes out")
		{
			run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", false}});
			CHECK(!offline.writing(volume));
			CHECK(!offline.writing(gain));
			{
				const std::scoped_lock lock(offline.mutex);
				CHECK(offline.announced.back() == Json::array());
			}
			run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -9.0}});
			CHECK(offline.lane(volumeTarget()).at("points").back().at("value") != -9.0);
		}

		SECTION("undo takes the new lanes away with their points")
		{
			run(offline.client, "transport.stop");
			run(offline.client, "history.undo", {{"steps", 3}}); // the stop's punch out, parameter.set, channel.set
			CHECK(offline.lanes().empty());
		}
	}

	SECTION("it is saved with the project")
	{
		run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", true}});
		const gnubase::test::TempDir dir;
		const std::string path = (dir.path() / "write.dawproject").u8string();
		run(offline.client, "project.save", {{"path", path}});
		run(offline.client, "project.new");
		run(offline.client, "project.load", {{"path", path}});
		CHECK(run(offline.client, "project.get").at("tracks").at(0).at("writeAutomation") == true);
	}
}

TEST_CASE("enabling a track's Write Automation turns reading on for its lanes in the same undo step", "[unit]")
{
	Offline offline;
	const ObjectId volume = run(
		offline.client, "automationLane.add", {{"track", offline.track}, {"target", volumeTarget()}, {"read", false}})
								.at("lane")
								.at("id")
								.get<ObjectId>();
	const ObjectId pan = run(offline.client, "automationLane.add",
		{{"track", offline.track}, {"target", {{"type", "pan"}}}, {"read", false}})
							 .at("lane")
							 .at("id")
							 .get<ObjectId>();
	CHECK(offline.lane(volumeTarget()).at("read") == false);
	CHECK(offline.lane({{"type", "pan"}}).at("read") == false);
	run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", true}});
	CHECK(offline.lane(volumeTarget()).at("read") == true);
	CHECK(offline.lane({{"type", "pan"}}).at("read") == true);
	run(offline.client, "history.undo");
	CHECK(run(offline.client, "project.get").at("tracks").at(0).at("writeAutomation") == false);
	CHECK(offline.lane(volumeTarget()).at("read") == false);
	CHECK(offline.lane({{"type", "pan"}}).at("read") == false);
	CHECK(volume != 0);
	CHECK(pan != 0);
}

TEST_CASE("enabling a track's Write Automation passes reading on to linked tracks' lanes", "[unit]")
{
	Offline offline;
	const Json added = run(offline.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const ObjectId otherTrack = added.at("id").get<ObjectId>();
	const ObjectId otherChannel = added.at("channel").get<ObjectId>();
	const ObjectId group = run(offline.client, "linkGroup.add", {{"channels", {offline.channel, otherChannel}}})
							   .at("group")
							   .at("id")
							   .get<ObjectId>();
	run(offline.client, "linkGroup.set", {{"group", group}, {"automation", true}});
	const ObjectId lane = run(
		offline.client, "automationLane.add", {{"track", offline.track}, {"target", volumeTarget()}, {"read", false}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	const ObjectId otherLane =
		run(offline.client, "automationLane.add", {{"track", otherTrack}, {"target", volumeTarget()}, {"read", false}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	const auto readOf = [&offline](ObjectId id)
	{
		const Json listed = run(offline.client, "automationLane.list");
		for (const Json& lane : listed.at("lanes"))
			if (lane.at("id") == id)
				return lane.at("read").get<bool>();
		return false;
	};
	CHECK(readOf(lane) == false);
	CHECK(readOf(otherLane) == false);
	run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", true}});
	CHECK(readOf(lane) == true);
	CHECK(readOf(otherLane) == true);
	run(offline.client, "history.undo");
	CHECK(readOf(lane) == false);
	CHECK(readOf(otherLane) == false);
}

TEST_CASE("channel.set's pre, eq and strip keys write the section parameters they change", "[unit]")
{
	Offline offline;
	const ObjectId lane = run(offline.client, "automationLane.add",
		{{"track", offline.track}, {"target", band2GainTarget()}, {"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	offline.play(4800);
	run(offline.client, "channel.set",
		{{"channel", offline.channel}, {"eq", {{"bands", {{{"band", 2}, {"gain", 5.0}}}}}}});
	CHECK(offline.lane(band2GainTarget()).at("points").at(1).at("value") == 5.0); // after the value before it (#2990)
	CHECK(offline.writing(Json{{"id", lane}}));
	// A lane that doesn't write, and parameters that didn't change, get nothing.
	run(offline.client, "automationLane.add", {{"track", offline.track}, {"target", preGainTarget()}});
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"pre", {{"gain", 2.0}}}});
	CHECK(offline.lane(preGainTarget()).at("points").empty());
	CHECK(offline.lane(compressorOnTarget()) == nullptr);

	// With the track write-enabled, a changed switch gets a lane with a step.
	run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", true}});
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"strip", {{"compressor", {{"on", true}}}}}});
	const Json compressor = offline.lane(compressorOnTarget());
	REQUIRE(compressor != nullptr);
	CHECK(compressor.at("points").at(1).at("value") == 1.0);
	CHECK(compressor.at("points").at(1).at("shape") == "step");
	CHECK(offline.lane(band2GainTarget()).at("points").size() == 2); // unchanged, not written again

	// released lets go of the section's lanes: in touch mode that is the punch out.
	run(offline.client, "automation.set", {{"writeMode", "touch"}});
	run(offline.client, "audio.render", {{"frames", 4800}});
	run(offline.client, "channel.set",
		{{"channel", offline.channel}, {"eq", {{"bands", {{{"band", 2}, {"gain", 6.0}}}}}}, {"released", true}});
	CHECK(!offline.writing(Json{{"id", lane}}));
	CHECK(offline.writing(compressor)); // the strip key's lanes still write
}

TEST_CASE("a lane removed while it writes takes its write pass with it", "[unit]")
{
	Offline offline;
	run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", true}});
	offline.play(4800);
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -6.0}});
	const Json volume = offline.lane(volumeTarget());
	REQUIRE(volume != nullptr);
	REQUIRE(offline.writing(volume));

	SECTION("automationLane.remove")
	{
		run(offline.client, "automationLane.remove", {{"lane", volume.at("id")}});
	}
	SECTION("track.remove")
	{
		run(offline.client, "track.remove", {{"track", offline.track}});
	}
	CHECK(run(offline.client, "automation.get").at("writingLanes").empty());
	{
		const std::scoped_lock lock(offline.mutex);
		CHECK(offline.announced.back() == Json::array());
	}
	run(offline.client, "transport.stop"); // nothing left to punch out
}

TEST_CASE("a project reset ends the announced write passes", "[unit]")
{
	Offline offline;
	run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", true}});
	offline.play(4800);
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -6.0}});
	const Json volume = offline.lane(volumeTarget());
	REQUIRE(volume != nullptr);
	REQUIRE(offline.writing(volume));
	run(offline.client, "project.new");
	CHECK(run(offline.client, "automation.get").at("writingLanes").empty());
	// The new project's lane can have the old one's id: its pass is announced all the same.
	const Json added = run(offline.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	offline.track = added.at("id").get<ObjectId>();
	offline.channel = added.at("channel").get<ObjectId>();
	run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", true}});
	offline.play(4800);
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -6.0}});
	const Json lane = offline.lane(volumeTarget());
	REQUIRE(lane != nullptr);
	const std::scoped_lock lock(offline.mutex);
	CHECK(offline.announced.back() == Json::array({lane.at("id")}));
}

TEST_CASE("channel.set's section keys released without lanes don't release the channel's other controls", "[unit]")
{
	Offline offline;
	run(offline.client, "automation.set", {{"writeMode", "touch"}});
	run(offline.client, "automationLane.add", {{"track", offline.track}, {"target", volumeTarget()}, {"write", true}});
	offline.play(4800);
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -6.0}});
	const Json volume = offline.lane(volumeTarget());
	REQUIRE(offline.writing(volume));
	const std::pair<const char*, Json> sections[] = {{"pre", {{"gain", 2.0}}},
		{"eq", {{"bands", {{{"band", 2}, {"gain", 5.0}}}}}}, {"strip", {{"compressor", {{"on", true}}}}}};
	for (const auto& [key, value] : sections)
	{
		Json parameters = {{"channel", offline.channel}, {"released", true}};
		parameters[key] = value;
		run(offline.client, "channel.set", parameters);
		INFO(key);
		CHECK(offline.writing(volume)); // the held fader's touch pass goes on
	}
}

TEST_CASE("a write pass reports how far its value is from the previous curve (p. 872)", "[unit]")
{
	Offline offline;
	const ObjectId lane = run(
		offline.client, "automationLane.add", {{"track", offline.track}, {"target", volumeTarget()}, {"write", true}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(offline.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});
	CHECK(run(offline.client, "automation.get").at("writingDeltas") == Json::array());

	SECTION("the deviation of each value written from the curve there")
	{
		offline.play(4800);
		run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -3.0}});
		const Json first = Json::array({{{"lane", lane}, {"delta", 3.0}}});
		CHECK(run(offline.client, "automation.get").at("writingDeltas") == first);
		run(offline.client, "audio.render", {{"frames", 4800}});
		run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -9.0}});
		const Json second = Json::array({{{"lane", lane}, {"delta", -3.0}}});
		CHECK(run(offline.client, "automation.get").at("writingDeltas") == second);
		{
			// The event announces each change of the delta, not only of the lanes that write.
			const std::scoped_lock lock(offline.mutex);
			CHECK(offline.deltas == std::vector<Json>{first, second});
			CHECK(offline.announced.size() == 2);
		}
		run(offline.client, "transport.stop");
		CHECK(run(offline.client, "automation.get").at("writingDeltas") == Json::array());
		const std::scoped_lock lock(offline.mutex);
		CHECK(offline.deltas.back() == Json::array());
	}

	SECTION("a lane without a previous curve there has none")
	{
		run(offline.client, "automationPoint.remove",
			{{"lane", lane},
				{"points",
					{run(offline.client, "automationLane.list", {{"track", offline.track}})
							.at("lanes")
							.at(0)
							.at("points")
							.at(0)
							.at("id")}}});
		offline.play(4800);
		run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -3.0}});
		CHECK(offline.writing(offline.lane(volumeTarget())));
		CHECK(run(offline.client, "automation.get").at("writingDeltas") == Json::array());
	}

	SECTION("in trim mode from the curve with its trim curve")
	{
		run(offline.client, "track.set", {{"track", offline.track}, {"trimAutomation", true}});
		run(offline.client, "automation.set", {{"trim", true}});
		offline.play(4800);
		run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -4.0}});
		CHECK(run(offline.client, "automation.get").at("writingDeltas") ==
			Json::array({{{"lane", lane}, {"delta", 2.0}}}));
	}
}

TEST_CASE("automation.syncLaps punches out the passes a cycle lap ended, without a next write (#2461)", "[unit]")
{
	Offline offline;
	run(offline.client, "automationLane.add", {{"track", offline.track}, {"target", volumeTarget()}, {"write", true}});
	run(offline.client, "transport.set", {{"left", 0}, {"right", 24000}, {"cycle", true}});
	offline.play(6000);
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -3.0}});
	CHECK(offline.writing(offline.lane(volumeTarget())));
	const auto points = [&] { return offline.lane(volumeTarget()).at("points"); };

	SECTION("nothing ended: no undo step and no announcement")
	{
		const size_t announced = [&]
		{
			const std::scoped_lock lock(offline.mutex);
			return offline.announced.size();
		}();
		const Json before = run(offline.client, "history.get");
		run(offline.client, "automation.syncLaps");
		CHECK(run(offline.client, "history.get") == before);
		CHECK(offline.writing(offline.lane(volumeTarget())));
		const std::scoped_lock lock(offline.mutex);
		CHECK(offline.announced.size() == announced);
	}

	SECTION("a lap ends the pass at the right locator, and the lane is announced as no longer writing")
	{
		run(offline.client, "audio.render", {{"frames", 20000}}); // past the right locator: the cycle jumped
		CHECK(offline.writing(offline.lane(volumeTarget())));     // nobody told the engine yet
		run(offline.client, "automation.syncLaps");
		CHECK(run(offline.client, "history.get").at("steps").back().at("action") == "Punch out automation write");
		CHECK(!offline.writing(offline.lane(volumeTarget())));
		{
			const std::scoped_lock lock(offline.mutex);
			CHECK(offline.announced.back() == Json::array());
		}
		REQUIRE(points().size() == 3); // the first one is the value from before the write (#2990)
		CHECK(points().at(1).at("position") == 6000);
		CHECK(points().at(2).at("position") == 24000); // the right locator
		CHECK(points().at(2).at("value") == -3.0);
		// The control is still held: the lane writes nothing more until it is released.
		run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -12.0}});
		CHECK(!offline.writing(offline.lane(volumeTarget())));
		CHECK(points().size() == 3);
		run(offline.client, "channel.set", {{"channel", offline.channel}, {"released", true}});
		run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -12.0}});
		CHECK(offline.writing(offline.lane(volumeTarget())));
	}

	SECTION("with Continue Writing on Transport Jump the lane may write again at once")
	{
		run(offline.client, "automation.set", {{"continueOnTransportJump", true}});
		run(offline.client, "audio.render", {{"frames", 20000}});
		run(offline.client, "automation.syncLaps");
		CHECK(!offline.writing(offline.lane(volumeTarget())));
		run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -12.0}});
		CHECK(offline.writing(offline.lane(volumeTarget())));
	}
}

TEST_CASE("a first recorded change keeps the value from before it from the project's start", "[unit]")
{
	// Without virgin territory a lane's first point counts from the project's start (reference manual pp. 872, 881), so
	// the value before the first touch goes there (#2990).
	const std::string mode = GENERATE("touch", "latch", "crossover");
	const bool parameter = GENERATE(false, true);
	CAPTURE(mode, parameter);
	struct Change
	{
		Json target;
		Json channelSet;
		double before;
		double after;
		bool isSwitch;
	};
	const auto send = [](Json change)
	{
		change["send"] = 2;
		return Json{{"sends", Json::array({std::move(change)})}};
	};
	const Change changes[] = {{{{"type", "mute"}}, {{"mute", true}}, 0.0, 1.0, true},
		{{{"type", "sendOn"}, {"number", 2}}, send({{"on", true}}), 0.0, 1.0, true},
		{{{"type", "sendPreFader"}, {"number", 2}}, send({{"preFader", true}}), 0.0, 1.0, true},
		{{{"type", "sendLevel"}, {"number", 2}}, send({{"level", -9.0}}), -3.0, -9.0, false},
		{volumeTarget(), {{"volume", -6.0}}, -2.0, -6.0, false}, {{{"type", "pan"}}, {{"pan", 0.5}}, -0.25, 0.5, false},
		{band2GainTarget(), {{"eq", {{"bands", {{{"band", 2}, {"gain", 6.0}}}}}}}, 0.0, 6.0, false},
		{compressorOnTarget(), {{"strip", {{"compressor", {{"on", true}}}}}}, 0.0, 1.0, true}};
	Offline offline;
	const ObjectId effect =
		run(offline.client, "track.add", {{"type", "effect"}}).at("channel").at("id").get<ObjectId>();
	Json setup = send({{"destination", effect}, {"level", -3.0}});
	setup["channel"] = offline.channel;
	setup["volume"] = -2.0;
	setup["pan"] = -0.25;
	run(offline.client, "channel.set", setup);
	run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", true}});
	run(offline.client, "automation.set", {{"writeMode", mode}});
	offline.play(4800);
	for (const Change& change : changes)
	{
		Json command = parameter ? Json{{"target", change.target}, {"value", change.after}} : change.channelSet;
		command["channel"] = offline.channel;
		command["released"] = true;
		run(offline.client, parameter ? "parameter.set" : "channel.set", command);
	}
	run(offline.client, "audio.render", {{"frames", 4800}});
	run(offline.client, "transport.stop");
	for (const Change& change : changes)
	{
		INFO(change.target.dump());
		const Json lane = offline.lane(change.target);
		REQUIRE(lane != nullptr);
		const Json& points = lane.at("points");
		REQUIRE(points.size() >= 2);
		CHECK(points.at(0).at("position") == 0);
		CHECK(points.at(0).at("value") == change.before);
		CHECK(points.at(0).at("shape") == "step");
		// Releasing the control in touch mode returns to the value before (p. 886), but switches always latch (p. 887).
		CHECK(points.at(1).at("position") == 4800);
		CHECK(points.back().at("value") == (mode == "touch" && !change.isSwitch ? change.before : change.after));
	}
}

TEST_CASE("a first pass from the project's start or with virgin territory gets no point before it", "[unit]")
{
	Offline offline;
	run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", true}});
	const bool virgin = GENERATE(false, true);
	run(offline.client, "automation.set", {{"virginTerritory", virgin}});
	offline.play(virgin ? 4800 : 0);
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"mute", true}});
	const Json points = offline.lane({{"type", "mute"}}).at("points");
	REQUIRE(points.size() == 1);
	CHECK(points.at(0).at("value") == 1.0);
}

TEST_CASE("a VCA track writes no mute lane, which automationLane.add refuses too (#2954)", "[unit]")
{
	Offline offline;
	const Json added = run(offline.client, "track.add", {{"type", "vca"}, {"timeBase", "linear"}}).at("track");
	offline.track = added.at("id").get<ObjectId>();
	offline.channel = added.at("channel").get<ObjectId>();
	CHECK(!offline.client.call("automationLane.add", {{"track", offline.track}, {"target", {{"type", "mute"}}}}).ok());
	run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", true}});
	offline.play(4800);
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"mute", true}});
	CHECK(offline.lanes().empty());
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -6.0}});
	run(offline.client, "transport.stop");
	CHECK(offline.lanes().size() == 1);

	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "vca.dawproject").u8string();
	const Json before = run(offline.client, "project.get");
	run(offline.client, "project.save", {{"path", path}});
	CHECK(run(offline.client, "project.load", {{"path", path}}).at("warnings").empty());
	CHECK(run(offline.client, "project.get") == before);
}

TEST_CASE("quickControl.set writes automation, touches its parameter and lets go of it as parameter.set does", "[unit]")
{
	Offline offline;
	Client& client = offline.client;
	// The slot's parameter is on the track itself, or on another track's channel (reference manual p. 1012).
	const bool elsewhere = GENERATE(false, true);
	const ObjectId track = elsewhere
		? run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<ObjectId>()
		: offline.track;
	Json assigned = volumeTarget();
	if (elsewhere)
		assigned["track"] = offline.track;
	run(client, "quickControl.assign", {{"track", track}, {"slot", 2}, {"target", assigned}});
	run(client, "automationLane.add", {{"track", offline.track}, {"target", volumeTarget()}, {"write", true}});
	run(client, "automation.set", {{"writeMode", "touch"}});
	const auto set = [&](Json parameters)
	{
		parameters["track"] = track;
		parameters["slot"] = 2;
		return run(client, "quickControl.set", parameters).at("parameter");
	};
	const auto points = [&] { return offline.lane(volumeTarget()).at("points"); };

	set({{"value", -3.0}}); // stopped: nothing to write
	CHECK(points().empty());
	const Json touched = run(client, "automation.touched").at("touched").at(0);
	CHECK(touched.at("track") == offline.track);
	CHECK(touched.at("target") == volumeTarget());

	offline.play(4800);
	set({{"value", -6.0}});
	CHECK(offline.writing(offline.lane(volumeTarget())));
	REQUIRE(!points().empty());
	CHECK(points().back().at("position") == 4800);
	CHECK(points().back().at("value") == -6.0);
	run(client, "audio.render", {{"frames", 4800}});

	SECTION("with a last value")
	{
		CHECK(set({{"value", -9.0}, {"released", true}}).at("value") == -9.0);
	}
	SECTION("without a value, which leaves the parameter as it is")
	{
		CHECK(set({{"released", true}}).at("value") == -6.0);
	}
	CHECK(!offline.writing(offline.lane(volumeTarget()))); // Touch mode punches out
	const Result refused = client.call("quickControl.set", {{"track", track}, {"slot", 2}});
	CHECK(!refused.ok());
}

TEST_CASE("the quick controls' remote control writes automation without holding its lane", "[unit]")
{
	Offline offline;
	Client& client = offline.client;
	run(client, "quickControl.assign", {{"track", offline.track}, {"slot", 0}, {"target", volumeTarget()}});
	run(client, "quickControl.setRemote",
		{{"controls",
			Json::array({Json{{"channel", 0}, {"controller", 7}}, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
				nullptr})}});
	run(client, "quickControl.remoteFocus", {{"track", offline.track}});
	run(client, "automationLane.add", {{"track", offline.track}, {"target", volumeTarget()}, {"write", true}});
	const auto turn = [&](int value)
	{ run(client, "quickControl.remoteInput", {{"events", {{{"channel", 0}, {"controller", 7}, {"value", value}}}}}); };
	run(client, "transport.set", {{"left", 0}, {"right", 24000}, {"cycle", true}});
	offline.play(4800);
	turn(127);
	CHECK(offline.writing(offline.lane(volumeTarget())));
	CHECK(offline.lane(volumeTarget()).at("points").back().at("value") == 6.0);
	run(client, "audio.render", {{"frames", 24000}});
	run(client, "automation.syncLaps");
	CHECK(!offline.writing(offline.lane(volumeTarget())));
	turn(0); // a MIDI control has no release, so the lap didn't block the lane
	CHECK(offline.writing(offline.lane(volumeTarget())));
}

TEST_CASE("a one-shot fill option is off again once its pass ends (pp. 891-892)", "[unit]")
{
	Offline offline;
	const Json volume = run(offline.client, "automationLane.add",
		{{"track", offline.track}, {"target", volumeTarget()},
			{"write",
				true}}).at("lane");
	run(offline.client, "automationLane.add", {{"track", offline.track}, {"target", preGainTarget()}, {"write", true}});
	const auto settings = [&] { return run(offline.client, "automation.get"); };

	// Without the option on there is no one shot.
	CHECK(run(offline.client, "automation.set", {{"fillToEndOnce", true}}).at("fillToEndOnce") == false);
	run(offline.client, "automation.set", {{"fillToEnd", true}, {"fillToEndOnce", true}, {"fillToStart", true}});

	offline.play(4800);
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -6.0}});
	run(offline.client, "parameter.set", {{"channel", offline.channel}, {"target", preGainTarget()}, {"value", 4.0}});
	// One lane punches out while the other still writes: the pass goes on.
	run(offline.client, "automationLane.set", {{"lane", volume.at("id")}, {"write", false}});
	CHECK(settings().at("fillToEnd") == true);
	CHECK(settings().at("fillToEndOnce") == true);
	run(offline.client, "transport.stop");
	CHECK(settings().at("fillToEnd") == false);
	CHECK(settings().at("fillToEndOnce") == false);
	CHECK(settings().at("fillToStart") == true); // continuous fill stays on
	// The last lane's pass still filled to the end.
	CHECK(offline.lane(preGainTarget()).at("points").back().at("position").get<int64_t>() > 4800);

	// Switching an option off takes its one shot with it.
	run(offline.client, "automation.set", {{"fillLoop", true}, {"fillLoopOnce", true}});
	CHECK(run(offline.client, "automation.set", {{"fillLoop", false}}).at("fillLoopOnce") == false);
}

TEST_CASE("Suspend Write of a parameter group punches it out and keeps it out of passes (pp. 892-893)", "[unit]")
{
	Offline offline;
	run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", true}});
	offline.play(4800);
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -6.0}});
	CHECK(offline.writing(offline.lane(volumeTarget())));

	run(offline.client, "automation.set", {{"suspendWrite", {"volume", "mute"}}});
	CHECK(!offline.writing(offline.lane(volumeTarget())));
	const Json points = offline.lane(volumeTarget()).at("points");
	run(offline.client, "audio.render", {{"frames", 4800}});
	// Neither the lane there is nor one not there yet is written; other groups are.
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -12.0}, {"mute", true}});
	CHECK(offline.lane(volumeTarget()).at("points") == points);
	CHECK(offline.lane({{"type", "mute"}}) == nullptr);
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"pan", 0.5}});
	CHECK(offline.lane({{"type", "pan"}}) != nullptr);
}

TEST_CASE("the punch out of Suspend Write is an undo step (pp. 892-893)", "[unit]")
{
	Offline offline;
	const Json added =
		run(offline.client, "automationLane.add", {{"track", offline.track}, {"target", volumeTarget()}}).at("lane");
	run(offline.client, "automationPoint.add",
		{{"lane", added.at("id")},
			{"points", {{{"position", 0}, {"value", -3.0}}, {{"position", 2400}, {"value", -9.0}}}}});
	run(offline.client, "automation.set", {{"fillToStart", true}});
	run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", true}});
	offline.play(4800);
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -6.0}});
	run(offline.client, "audio.render", {{"frames", 4800}});
	const Json before = offline.lane(volumeTarget()).at("points");

	run(offline.client, "automation.set", {{"suspendWrite", {"volume"}}});
	CHECK(offline.lane(volumeTarget()).at("points") != before);
	{
		const std::scoped_lock lock(offline.mutex);
		CHECK(offline.announced.back() == Json::array());
	}
	run(offline.client, "history.undo");
	CHECK(offline.lane(volumeTarget()).at("points") == before);
	CHECK(run(offline.client, "automation.get").at("suspendWrite") == Json{"volume"}); // a setting stays
}

TEST_CASE("a jump with Continue Writing keeps a one-shot fill option on while a held lane writes on (p. 894)", "[unit]")
{
	// The lane with the lower id is the released one, then the held one: punch outs go by id.
	const bool releaseFirst = GENERATE(true, false);
	INFO("released lane first: " << releaseFirst);
	Offline offline;
	run(offline.client, "automation.set",
		{{"continueOnTransportJump", true}, {"fillToEnd", true}, {"fillToEndOnce", true}});
	run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", true}});
	offline.play(4800);
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -6.0}, {"released", releaseFirst}});
	run(offline.client, "parameter.set",
		{{"channel", offline.channel}, {"target", preGainTarget()}, {"value", 4.0}, {"released", !releaseFirst}});
	run(offline.client, "transport.locate", {{"position", 48000}});
	CHECK(run(offline.client, "automation.get").at("fillToEnd") == true);
	CHECK(run(offline.client, "automation.get").at("fillToEndOnce") == true);
}

TEST_CASE("automation targets belong to the panel's parameter groups (pp. 892-893)", "[unit]")
{
	using gnubase::engine::AutomationTarget;
	using Type = gnubase::engine::AutomationTargetType;
	const auto group = [](Type type, uint32_t parameter = 0)
	{ return std::string(gnubase::engine::automationGroup(AutomationTarget{type, parameter})); };
	CHECK(group(Type::Strip, 24) == "eq");
	CHECK(group(Type::Strip, 60) == "dynamics");
	CHECK(group(Type::Strip, 0) == "others"); // the pre section
	CHECK(group(Type::SendLevel) == "sends");
	CHECK(group(Type::SendOn) == "sends");
	CHECK(group(Type::Plugin) == "inserts");
	CHECK(group(Type::Instrument) == "others");
	CHECK(group(Type::Controller) == "others");
	CHECK(group(Type::DirectRoute) == "others");
}

TEST_CASE("Suspend Write keeps a bus's lanes out of passes too (pp. 892-893)", "[unit]")
{
	Offline offline;
	const ObjectId bus = run(offline.client, "bus.add", {{"direction", "output"}}).at("bus").at("id").get<ObjectId>();
	run(offline.client, "bus.set", {{"bus", bus}, {"writeAutomation", true}});
	const auto lanes = [&] { return run(offline.client, "automationLane.list", {{"bus", bus}}).at("lanes").size(); };
	offline.play(4800);

	run(offline.client, "automation.set", {{"suspendWrite", {"eq"}}});
	run(offline.client, "bus.set", {{"bus", bus}, {"eq", {{"bands", {{{"band", 2}, {"gain", 5.0}}}}}}});
	CHECK(lanes() == 0);
	run(offline.client, "automation.set", {{"suspendWrite", Json::array()}});
	run(offline.client, "bus.set", {{"bus", bus}, {"eq", {{"bands", {{{"band", 2}, {"gain", 6.0}}}}}}});
	CHECK(lanes() == 1);
}

TEST_CASE("automation.switchAll switches reading and writing on every track and bus in one undo step", "[unit]")
{
	Offline offline;
	const ObjectId folder = run(offline.client, "track.add", {{"type", "folder"}}).at("track").at("id").get<ObjectId>();
	const ObjectId bus = run(offline.client, "bus.add", {{"direction", "output"}}).at("bus").at("id").get<ObjectId>();
	const auto addLane = [&](const char* owner, ObjectId id, const Json& target, bool write)
	{
		run(offline.client, "automationLane.add", {{owner, id}, {"target", target}, {"read", false}, {"write", write}});
	};
	addLane("track", offline.track, volumeTarget(), true);
	addLane("bus", bus, band2GainTarget(), false);
	const auto lanes = [&](const char* flag)
	{
		std::vector<bool> found;
		const Json project = run(offline.client, "project.get");
		for (const Json& lane : project.at("automation")) // busses' lanes too
			found.push_back(lane.at(flag).get<bool>());
		return found;
	};
	// Whether every track with a channel and every bus has Write Automation, or none has.
	const auto writers = [&](bool on)
	{
		const Json project = run(offline.client, "project.get");
		for (const char* kind : {"tracks", "busses"})
			for (const Json& each : project.at(kind))
				if (each.at("id") != folder && each.at("writeAutomation") != on)
					return false;
		return true;
	};
	const auto steps = [&] { return run(offline.client, "history.get").at("position").get<int>(); };
	const int before = steps();

	// Read on every lane, those of busses too; writing stays as it is.
	Json changed = run(offline.client, "automation.switchAll", {{"read", true}});
	CHECK(lanes("read") == std::vector<bool>{true, true});
	CHECK(changed.at("lanes").size() == 2);
	CHECK(changed.at("tracks").empty());
	CHECK(changed.at("busses").empty());
	CHECK(writers(false));
	CHECK(steps() == before + 1);

	// What is as asked already makes no undo step.
	changed = run(offline.client, "automation.switchAll", {{"read", true}});
	CHECK(changed.at("lanes").empty());
	CHECK(steps() == before + 1);

	// Write on turns reading on with it (p. 871); a folder without a channel writes nothing.
	run(offline.client, "automation.switchAll", {{"read", false}});
	CHECK(lanes("read") == std::vector<bool>{false, false});
	changed = run(offline.client, "automation.switchAll", {{"write", true}});
	CHECK(writers(true));
	CHECK(lanes("read") == std::vector<bool>{true, true});
	CHECK(changed.at("tracks") == Json::array({offline.track}));

	// Write off takes the lanes' own write along and punches the running passes out.
	offline.play(4800);
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", 0.5}});
	REQUIRE(run(offline.client, "automation.get").at("writingLanes").size() == 1);
	run(offline.client, "automation.switchAll", {{"write", false}});
	CHECK(run(offline.client, "automation.get").at("writingLanes").empty());
	CHECK(writers(false));
	CHECK(lanes("write") == std::vector<bool>{false, false});
	CHECK(lanes("read") == std::vector<bool>{true, true});

	// One undo step takes it back for every track.
	run(offline.client, "history.undo");
	CHECK(writers(true));

	CHECK(!offline.client.call("automation.switchAll", Json::object()).ok());
}

TEST_CASE("automation.switchAll's toggle turns all off while anything reads or writes, else on", "[unit]")
{
	Offline offline;
	run(offline.client, "automationLane.add", {{"track", offline.track}, {"target", volumeTarget()}, {"read", false}});
	run(offline.client, "automationLane.add", {{"track", offline.track}, {"target", preGainTarget()}, {"read", true}});
	const ObjectId bus = run(offline.client, "bus.add", {{"direction", "output"}}).at("bus").at("id").get<ObjectId>();
	const auto toggle = [&](const char* what) { run(offline.client, "automation.switchAll", {{"toggle", what}}); };
	const auto reading = [&]
	{
		const Json lanes = offline.lanes();
		return std::count_if(lanes.begin(), lanes.end(), [](const Json& lane) { return lane.at("read") == true; });
	};
	const auto trackWrites = [&]
	{ return run(offline.client, "project.get").at("tracks").at(0).at("writeAutomation").get<bool>(); };
	toggle("read"); // one lane reads
	CHECK(reading() == 0);
	toggle("read");
	CHECK(reading() == 2);

	// Whatever writes, a track, a bus or a lane, all goes off.
	toggle("write");
	CHECK(trackWrites());
	toggle("write");
	CHECK(!trackWrites());
	run(offline.client, "bus.set", {{"bus", bus}, {"writeAutomation", true}});
	toggle("write");
	CHECK(!trackWrites());
	run(offline.client, "automationLane.set", {{"lane", offline.lane(volumeTarget()).at("id")}, {"write", true}});
	toggle("write");
	CHECK(!trackWrites());
	CHECK(offline.lane(volumeTarget()).at("write") == false);

	// While automation is being written, it punches out, and the tracks stay write-enabled (p. 872).
	toggle("write");
	offline.play(4800);
	run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", -6.0}});
	REQUIRE(offline.writing(offline.lane(volumeTarget())));
	toggle("write");
	CHECK(!offline.writing(offline.lane(volumeTarget())));
	CHECK(trackWrites());
	toggle("write");
	CHECK(!trackWrites());

	CHECK(!offline.client.call("automation.switchAll", {{"toggle", "read"}, {"write", true}}).ok());
	CHECK(!offline.client.call("automation.switchAll", {{"toggle", "trim"}}).ok());
}

TEST_CASE("Write turned off for all tracks releases a lane that a jump blocked, as for one track (p. 894)", "[unit]")
{
	const bool all = GENERATE(false, true);
	INFO((all ? "all tracks" : "one track"));
	Offline offline;
	const auto enable = [&](bool on)
	{
		if (all)
			run(offline.client, "automation.switchAll", {{"write", on}});
		else
			run(offline.client, "track.set", {{"track", offline.track}, {"writeAutomation", on}});
	};
	const auto write = [&](double decibels)
	{ run(offline.client, "channel.set", {{"channel", offline.channel}, {"volume", decibels}}); };
	enable(true);
	offline.play(4800);
	write(-6.0);
	REQUIRE(offline.writing(offline.lane(volumeTarget())));
	run(offline.client, "transport.locate", {{"position", 0}});
	write(-7.0); // the control is still held: the lane writes nothing
	REQUIRE(!offline.writing(offline.lane(volumeTarget())));
	enable(false);
	enable(true);
	write(-8.0);
	CHECK(offline.writing(offline.lane(volumeTarget())));
}

TEST_CASE("automation.set saves only the setting it changed, leaving another GNUbase's choice alone", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine first(gnubase::audio::makeBackends(), dir.path());
	Engine second(gnubase::audio::makeBackends(), dir.path());
	Client firstClient(first);
	Client secondClient(second);
	run(firstClient, "automation.set", {{"writeMode", "touch"}});
	run(secondClient, "automation.set", {{"followsEvents", true}});
	Engine third(gnubase::audio::makeBackends(), dir.path());
	Client client(third);
	const Json settings = run(client, "automation.get");
	CHECK(settings.at("writeMode") == "touch");
	CHECK(settings.at("followsEvents") == true);

	// The second one's own write mode stays too when only its Automation Follows Events changes.
	CHECK(run(secondClient, "automation.get").at("writeMode") == "latch");
}

TEST_CASE("an automation write mode that couldn't be saved stays when the other setting is saved", "[unit][slow]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	{
		// Another process writes the settings, for longer than the engine waits for it.
		const gnubase::files::FileLock held(dir.path() / "settings.lock", std::chrono::milliseconds(0));
		run(client, "automation.set", {{"writeMode", "crossover"}});
	}
	REQUIRE(run(client, "settings.get", {{"key", "editing.automationWriteMode"}}).at("value") == "latch");
	run(client, "automation.set", {{"followsEvents", true}});
	CHECK(run(client, "automation.get").at("writeMode") == "crossover");
}

TEST_CASE("the automation write mode and Automation Follows Events survive a restart", "[unit]")
{
	const gnubase::test::TempDir dir;
	const auto settings = [](Client& client)
	{
		const Json got = run(client, "automation.get");
		return std::make_pair(got.at("writeMode").get<std::string>(), got.at("followsEvents").get<bool>());
	};
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		CHECK(settings(client) == std::make_pair(std::string("latch"), false));
		run(client, "automation.set", {{"writeMode", "touch"}, {"followsEvents", true}, {"trim", true}});
	}
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		CHECK(settings(client) == std::make_pair(std::string("touch"), true));
		CHECK(run(client, "automation.get").at("trim") == false); // not one of them

		// In a transaction too, and a failed one leaves both as they were.
		const auto transaction = [&](Json more)
		{
			Json commands = Json::array({{{"command", "automation.set"},
				{"parameters", {{"writeMode", "crossover"}, {"followsEvents", false}}}}});
			if (!more.is_null())
				commands.push_back(std::move(more));
			return client.call("history.transaction", {{"description", "Modes"}, {"commands", std::move(commands)}})
				.ok();
		};
		CHECK(!transaction({{"command", "track.remove"}, {"parameters", {{"track", 999999}}}}));
		CHECK(settings(client) == std::make_pair(std::string("touch"), true));
		CHECK(run(client, "settings.get", {{"key", "editing.automationWriteMode"}}).at("value") == "touch");
		CHECK(transaction(nullptr));
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	CHECK(settings(client) == std::make_pair(std::string("crossover"), false));

	// The settings and automation.set are the same values, whichever changes.
	std::mutex mutex;
	std::vector<Json> events;
	const Listener listener{engine, [&](const Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "automation.changed")
				events.push_back(event.data);
		}};
	run(client, "settings.set", {{"key", "editing.automationWriteMode"}, {"value", "latch"}});
	CHECK(settings(client) == std::make_pair(std::string("latch"), false));
	const std::scoped_lock lock(mutex);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("writeMode") == "latch");
}
