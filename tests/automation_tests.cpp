// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/automation.h"
#include "engine/audio/sequencer.h"
#include "engine/document/automationwrite.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/graph/events.h"
#include "engine/graph/graph.h"
#include "engine/midi/midivalues.h"
#include "engine/processors/builtin.h"
#include "engine/processors/testsynth.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
using gnubase::test::ticks;

namespace
{
	// The settings automation.get reports: followsEvents and virginTerritory as given, the default write mode
	// (latch) without trim, no fill option and no writing lane.
	Json expectedSettings(bool followsEvents, bool virginTerritory)
	{
		return {{"followsEvents", followsEvents}, {"virginTerritory", virginTerritory}, {"writeMode", "latch"},
			{"trim", false}, {"fillToPunch", false}, {"fillToStart", false}, {"fillToEnd", false}, {"fillLoop", false},
			{"fillGaps", false}, {"fillToPunchOnce", false}, {"fillToStartOnce", false}, {"fillToEndOnce", false},
			{"fillLoopOnce", false}, {"fillGapsOnce", false}, {"suspendRead", Json::array()},
			{"suspendWrite", Json::array()}, {"showDataOnTracks", true}, {"continueOnTransportJump", false},
			{"revealOnWrite", false}, {"lastTouchedParameter", "off"}, {"returnTime", 0.0}, {"reductionLevel", 50.0},
			{"spikeDetectionRange", 0.0}, {"freezeTrim", "manually"}, {"writingLanes", Json::array()},
			{"writingDeltas", Json::array()}};
	}

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	ObjectId idOf(const Json& result, const char* kind)
	{
		return result.at(kind).at("id").get<ObjectId>();
	}

	ObjectId channelOf(Client& client, ObjectId track)
	{
		const Json project = run(client, "project.get");
		ObjectId channel = 0;
		for (const Json& t : project.at("tracks"))
			if (t.at("id").get<ObjectId>() == track)
				channel = t.at("channel").get<ObjectId>();
		REQUIRE(channel != 0);
		return channel;
	}

	double gain(double decibels)
	{
		return std::pow(10.0, decibels / 20.0);
	}

	// A point of a volume curve, in samples and dB, as the tests write them.
	struct TestPoint
	{
		int64_t position = 0;
		double decibels = 0.0;
		const char* shape = "linear";
		double curve = 0.0;
	};

	// The gain a volume curve has at a position, worked out independently of the engine: ramps move the gain in a
	// straight line, curves bend it by (1 - e^(-kx)) / (1 - e^(-k)) with k = 6 * curve and play as straight pieces
	// between the curve's points every 64 frames from its start.
	double expectedGain(const std::vector<TestPoint>& points, int64_t position)
	{
		size_t next = 0;
		while (next < points.size() && points[next].position <= position)
			++next;
		if (next == 0)
			return gain(points.front().decibels);
		if (next == points.size())
			return gain(points.back().decibels);
		const TestPoint& from = points[next - 1];
		const TestPoint& to = points[next];
		const std::string shape = from.shape;
		const auto at = [&](int64_t p)
		{
			const double x = static_cast<double>(p - from.position) / static_cast<double>(to.position - from.position);
			const double k = 6.0 * from.curve;
			const double bent = shape == "curve" ? (1.0 - std::exp(-k * x)) / (1.0 - std::exp(-k)) : x;
			return gain(from.decibels) + ((gain(to.decibels) - gain(from.decibels)) * bent);
		};
		if (shape == "step")
			return gain(from.decibels);
		if (shape == "linear")
			return at(position);
		const int64_t start = from.position + ((position - from.position) / 64 * 64);
		const int64_t end = std::min(start + 64, to.position);
		return at(start) +
			((at(end) - at(start)) * static_cast<double>(position - start) / static_cast<double>(end - start));
	}

	// The loudest of samples from begin to end.
	float loudest(const std::vector<float>& samples, size_t begin, size_t end)
	{
		float result = 0.0F;
		for (size_t i = begin; i < end; ++i)
			result = std::max(result, std::abs(samples[i]));
		return result;
	}

	// An audio track that passes on the dummy device's input, a sine, so its output shows what its fader does.
	class Mixer
	{
	public:
		explicit Mixer(int blockSize)
		{
			run(client, "audio.setDevice",
				{{"blockSize", blockSize}, {"captureSeconds", 2},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
			track = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
			channel = channelOf(client, track);
			run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
		}

		ObjectId lane(const Json& target)
		{
			return idOf(run(client, "automationLane.add", {{"track", track}, {"target", target}}), "lane");
		}

		void add(ObjectId lane, const std::vector<TestPoint>& points)
		{
			Json list = Json::array();
			for (const TestPoint& point : points)
			{
				Json item = {{"position", ticks(point.position)}, {"value", point.decibels}, {"shape", point.shape}};
				if (point.curve != 0.0)
					item["curve"] = point.curve;
				list.push_back(item);
			}
			run(client, "automationPoint.add", {{"lane", lane}, {"points", list}});
		}

		std::vector<float> capture(int output, int64_t frames)
		{
			return run(client, "audio.capture", {{"channel", output}, {"start", 0}, {"frames", frames}})
				.at("samples")
				.get<std::vector<float>>();
		}

		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
	};

	// Checks every frame against the input times the curve's gain at the position played there (-1: stopped, then
	// the cursor's position is given as -2 - cursor).
	void checkGains(Mixer& mixer, const std::vector<TestPoint>& points, const std::vector<int64_t>& played)
	{
		Mixer reference(64); // the same input without automation
		const auto frames = static_cast<int64_t>(played.size());
		run(reference.client, "audio.render", {{"frames", frames}});
		const std::vector<float> input = reference.capture(0, frames);
		size_t wrong = 0;
		size_t first = 0;
		for (int channel = 0; channel < 2; ++channel)
		{
			const std::vector<float> output = mixer.capture(channel, frames);
			for (size_t i = 0; i < played.size(); ++i)
			{
				const int64_t position = played[i] >= 0 ? played[i] : -2 - played[i];
				const double expected = input[i] * expectedGain(points, position);
				if (std::abs(output[i] - expected) > 1e-6 && wrong++ == 0)
					first = i;
			}
		}
		INFO(wrong << " wrong samples, the first at frame " << first << " (position " << played[first] << ")");
		CHECK(wrong == 0);
	}

	std::vector<int64_t> positions(int64_t start, int64_t frames, int64_t left = 0, int64_t right = 0)
	{
		std::vector<int64_t> result;
		int64_t position = start;
		for (int64_t i = 0; i < frames; ++i)
		{
			result.push_back(position);
			const bool cycles = right > left && position < right;
			position = cycles && position + 1 == right ? left : position + 1;
		}
		return result;
	}

	gnubase::test::Audio stereo(Mixer& mixer, int64_t frames)
	{
		gnubase::test::Audio audio;
		audio.channels = 2;
		audio.sampleRate = 48000;
		const std::vector<float> left = mixer.capture(0, frames);
		const std::vector<float> right = mixer.capture(1, frames);
		for (size_t i = 0; i < left.size(); ++i)
		{
			audio.samples.push_back(left[i]);
			audio.samples.push_back(right[i]);
		}
		return audio;
	}
}

TEST_CASE("automation lanes hold points on tracks, with checks, events and undo", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
	const ObjectId instrument = idOf(run(client, "track.add", {{"type", "instrument"}}), "track");
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	run(client, "channel.set", {{"channel", channelOf(client, instrument)}, {"instrument", "testSynth"}});

	const Json added = run(client, "automationLane.add", {{"track", audio}, {"target", {{"type", "volume"}}}});
	const ObjectId volume = idOf(added, "lane");
	CHECK(added.at("lane").at("track") == audio);
	CHECK(added.at("lane").at("target") == Json{{"type", "volume"}});
	CHECK(added.at("lane").at("read") == true);
	CHECK(added.at("lane").at("points").empty());

	const Json points = run(client, "automationPoint.add",
		{{"lane", volume},
			{"points",
				{{{"position", 960}, {"value", -6.0}, {"shape", "curve"}, {"curve", 0.5}},
					{{"position", 0}, {"value", 0.0}, {"shape", "step"}}, {{"position", 1920}, {"value", 3.0}}}}})
							.at("points");
	REQUIRE(points.size() == 3);
	CHECK(points[0].at("shape") == "curve");
	CHECK(points[0].at("curve") == 0.5);
	CHECK(points[2].at("shape") == "linear"); // the default
	CHECK(!points[2].contains("curve"));

	const ObjectId pan = idOf(
		run(client, "automationLane.add", {{"track", audio}, {"target", {{"type", "pan"}}}, {"read", false}}), "lane");
	const ObjectId level = idOf(
		run(client, "automationLane.add",
			{{"track", instrument},
				{"target", {{"type", "instrument"}, {"parameter", gnubase::engine::processors::TestSynth::Level}}}}),
		"lane");
	const ObjectId modulation =
		idOf(run(client, "automationLane.add",
				 {{"track", midi}, {"target", {{"type", "controller"}, {"number", 1}, {"channel", 2}}}}),
			"lane");
	run(client, "automationLane.add", {{"track", instrument}, {"target", {{"type", "pitchBend"}}}});

	// Listed per track in track order, points by position.
	const Json lanes = run(client, "automationLane.list").at("lanes");
	REQUIRE(lanes.size() == 5);
	CHECK(lanes[0].at("id") == volume);
	CHECK(lanes[1].at("id") == pan);
	CHECK(lanes[1].at("read") == false);
	CHECK(lanes[2].at("id") == level);
	CHECK(lanes[4].at("id") == modulation);
	CHECK(lanes[4].at("target") == Json{{"type", "controller"}, {"number", 1}, {"channel", 2}});
	const Json& listed = lanes[0].at("points");
	REQUIRE(listed.size() == 3);
	CHECK(listed[0].at("position") == 0);
	CHECK(listed[1].at("position") == 960);
	CHECK(run(client, "automationLane.list", {{"track", midi}}).at("lanes").size() == 1);

	const ObjectId first = listed[0].at("id").get<ObjectId>();
	const Json changed = run(client, "automationPoint.set",
		{{"lane", volume}, {"points", {{{"id", first}, {"value", -144.0}, {"shape", "linear"}}}}})
							 .at("points");
	CHECK(changed[0].at("value") == -144.0);
	CHECK(changed[0].at("position") == 0);
	CHECK(run(client, "automationLane.set", {{"lane", pan}, {"read", true}}).at("lane").at("read") == true);
	run(client, "channel.set", {{"channel", channelOf(client, audio)}, {"volume", -10.0}, {"pan", 0.25}});

	// Undo and redo restore everything exactly.
	const Json before = run(client, "project.get");
	run(client, "automationPoint.remove", {{"lane", volume}, {"points", {first}}});
	run(client, "automationLane.remove", {{"lane", modulation}});
	run(client, "track.remove", {{"track", instrument}}); // removes its lanes
	CHECK(run(client, "automationLane.list").at("lanes").size() == 2);
	CHECK(run(client, "automationLane.list", {{"track", audio}}).at("lanes")[0].at("points").size() == 2);
	run(client, "history.undo", {{"steps", 3}});
	CHECK(run(client, "project.get") == before);
	run(client, "history.redo", {{"steps", 3}});
	run(client, "history.undo", {{"steps", 3}});
	CHECK(run(client, "project.get") == before);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Remove track");

	// Checks.
	const auto badLane = [&](ObjectId track, const Json& target)
	{ return reject(client, "automationLane.add", {{"track", track}, {"target", target}}); };
	CHECK_THAT(badLane(audio, {{"type", "volume"}}), ContainsSubstring("already has this automation lane"));
	CHECK_THAT(badLane(midi, {{"type", "pan"}}), ContainsSubstring("no volume or pan"));
	CHECK_THAT(
		badLane(audio, {{"type", "controller"}, {"number", 7}}), ContainsSubstring("MIDI and instrument tracks"));
	CHECK_THAT(badLane(midi, {{"type", "controller"}}), ContainsSubstring("target.number"));
	CHECK_THAT(badLane(midi, {{"type", "controller"}, {"number", 128}}), ContainsSubstring("target.number"));
	CHECK_THAT(badLane(midi, {{"type", "pitchBend"}, {"channel", 16}}), ContainsSubstring("target.channel"));
	CHECK_THAT(badLane(audio, {{"type", "volume"}, {"number", 1}}), ContainsSubstring("target.number"));
	CHECK_THAT(badLane(audio, {{"type", "instrument"}, {"parameter", 0}}), ContainsSubstring("instrument tracks"));
	CHECK_THAT(badLane(instrument, {{"type", "instrument"}, {"parameter", 99}}), ContainsSubstring("no parameter 99"));
	const ObjectId folder = idOf(run(client, "track.add", {{"type", "folder"}}), "track");
	CHECK_THAT(badLane(folder, {{"type", "volume"}}), ContainsSubstring("no channel"));

	const auto badPoint = [&](ObjectId lane, const Json& point)
	{ return reject(client, "automationPoint.add", {{"lane", lane}, {"points", {point}}}); };
	CHECK_THAT(badPoint(volume, {{"position", 0}, {"value", 7.0}}), ContainsSubstring("from -144 to 6"));
	CHECK_THAT(badPoint(pan, {{"position", 0}, {"value", -1.5}}), ContainsSubstring("from -1 to 1"));
	CHECK_THAT(badPoint(level, {{"position", 0}, {"value", 2.0}}), ContainsSubstring("from 0 to 1"));
	CHECK_THAT(badPoint(volume, {{"position", -1}, {"value", 0.0}}), ContainsSubstring("negative"));
	CHECK_THAT(badPoint(volume, {{"position", 0}, {"value", 0.0}, {"shape", "curve"}, {"curve", 2.0}}),
		ContainsSubstring("curve must be"));
	CHECK_THAT(reject(client, "automationPoint.set", {{"lane", volume}, {"points", {{{"id", 12345}}}}}),
		ContainsSubstring("no automation point 12345"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", channelOf(client, midi)}, {"volume", -3.0}}),
		ContainsSubstring("no volume or pan"));
	// The fader stops at the project's maximum volume.
	CHECK(run(client, "channel.set", {{"channel", channelOf(client, audio)}, {"volume", 6.5}})
			  .at("channel")
			  .at("volume") == 6.0);
}

TEST_CASE("the bend of a curve segment comes back from where its middle is", "[unit]")
{
	for (const double curve : {-1.0, -0.4, 0.0, 0.25, 1.0})
		CHECK(std::abs(automationCurveAt(automationBend(0.5, curve)) - curve) < 1e-9);
	// Past what a curve can bend to, the strongest bend that way.
	CHECK(automationCurveAt(1.5) == 1.0);
	CHECK(automationCurveAt(-0.5) == -1.0);
}

TEST_CASE("automation points are compiled to the project's samples, following the tempo map", "[unit]")
{
	Project project = newProject();
	project.tempo = gnubase::time::TempoMap({{0, 120.0, false}, {ticks(48000), 60.0, false}});
	const ObjectId track = project.newId();
	const ObjectId channel = project.newId();
	project.trackById[track] = {
		track, TrackType::Audio, "Audio", "", gnubase::time::TimeBase::Musical, 0, channel, {}, {}, {}};
	project.tracks.push_back(track);
	project.channels[channel] = {channel, track, ChannelFormat::Stereo, 0, 0, {}, -6.0, 0.5};
	AutomationLane volume;
	volume.id = project.newId();
	volume.track = track;
	const auto musical = [](int64_t value) { return gnubase::time::Position{gnubase::time::TimeBase::Musical, value}; };
	volume.points[project.newId()] = {0, musical(0), 0.0, AutomationShape::Linear, 0.0};
	volume.points[project.newId()] = {0, musical(ticks(48000) + ticks(24000)), -20.0, AutomationShape::Step, 0.0};
	volume.points[project.newId()] = {0, musical(ticks(24000)), -6.0, AutomationShape::Curve, -0.5};
	project.automation[volume.id] = volume;
	AutomationLane unread = volume;
	unread.id = project.newId();
	unread.target.type = AutomationTargetType::Pan;
	unread.read = false;
	project.automation[unread.id] = unread;
	AutomationLane empty;
	empty.id = project.newId();
	empty.track = track;
	empty.target.type = AutomationTargetType::Pan;
	project.automation[empty.id] = empty;

	const auto snapshot = compile(project, 1);
	const RenderChannel& render = snapshot->channels.at(0);
	CHECK(std::abs(render.volume - gain(-6.0)) < 1e-12);
	CHECK(render.pan == 0.5);
	REQUIRE(render.automation.size() == 1); // without the unread and the empty lane
	const std::vector<RenderAutomationPoint>& points = render.automation[0].points;
	REQUIRE(points.size() == 3);
	CHECK(points[0].position == 0);
	CHECK(points[1].position == 24000);
	CHECK(points[1].value == gain(-6.0)); // volume as a gain
	CHECK(points[1].shape == AutomationShape::Curve);
	CHECK(points[1].curve == -0.5);
	CHECK(points[2].position == 48000 + 48000); // half a second at 120 BPM takes a second at 60
}

TEST_CASE("automation points on linear tracks keep their time when the tempo changes", "[unit]")
{
	using gnubase::time::TimeBase;
	Project project = newProject();
	project.tempo = gnubase::time::TempoMap(100.0); // was 120 BPM when the points were made
	const auto add = [&project](TimeBase base, int64_t position)
	{
		const ObjectId track = project.newId();
		const ObjectId channel = project.newId();
		project.trackById[track] = {track, TrackType::Audio, "Audio", "", base, 0, channel, {}, {}, {}};
		project.tracks.push_back(track);
		project.channels[channel] = {channel, track, ChannelFormat::Stereo, 0, 0, {}, 0.0, 0.0};
		AutomationLane lane;
		lane.id = project.newId();
		lane.track = track;
		lane.points[project.newId()] = {0, {base, position}, -20.0, AutomationShape::Step, 0.0};
		project.automation[lane.id] = lane;
	};
	add(TimeBase::Linear, 480000);         // a dip at 10 s
	add(TimeBase::Musical, ticks(480000)); // a dip at beat 21, 10 s at 120 BPM

	const auto snapshot = compile(project, 1);
	CHECK(snapshot->channels.at(0).automation.at(0).points.at(0).position == 480000); // still at 10 s
	CHECK(snapshot->channels.at(1).automation.at(0).points.at(0).position == 576000); // 12 s at 100 BPM
}

TEST_CASE("automation points take positions in their track's time base and keep their time when it changes", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId track = idOf(run(client, "track.add", {{"type", "instrument"}, {"timeBase", "linear"}}), "track");
	const ObjectId lane =
		idOf(run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}}), "lane");
	run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 480000}, {"value", -20.0}}}}});
	const auto positionsOf = [&client]()
	{
		std::vector<int64_t> result;
		const Json lanes = run(client, "automationLane.list").at("lanes");
		for (const Json& point : lanes.at(0).at("points"))
			result.push_back(point.at("position").get<int64_t>());
		return result;
	};
	CHECK(positionsOf() == std::vector<int64_t>{480000}); // samples

	// Switching the time base keeps the time, and so does a new sample rate on a linear track.
	run(client, "track.set", {{"track", track}, {"timeBase", "musical"}});
	CHECK(positionsOf() == std::vector<int64_t>{ticks(480000)});
	run(client, "track.set", {{"track", track}, {"timeBase", "linear"}});
	CHECK(positionsOf() == std::vector<int64_t>{480000});
	run(client, "project.set", {{"sampleRate", 96000.0}});
	CHECK(positionsOf() == std::vector<int64_t>{960000});
	run(client, "project.set", {{"sampleRate", 48000.0}});

	// Saved in the track's time base.
	const Project loaded = projectFromJson(run(client, "project.get"));
	REQUIRE(loaded.automation.size() == 1);
	CHECK(loaded.automation.begin()->second.points.begin()->second.position ==
		gnubase::time::Position{gnubase::time::TimeBase::Linear, 480000});

	// Following a part in samples.
	run(client, "automation.set", {{"followsEvents", true}});
	const ObjectId part =
		idOf(run(client, "midiPart.add", {{"track", track}, {"position", 48000}, {"length", 48000}}), "part");
	run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 60000}, {"value", -6.0}}}}});
	run(client, "midiPart.set", {{"part", part}, {"position", 96000}});
	CHECK(positionsOf() == std::vector<int64_t>{108000, 480000});
	run(client, "automation.set", {{"followsEvents", false}});
}

TEST_CASE("the automation player turns curves into parameter and controller events at their samples", "[unit]")
{
	using Kind = PlayedLane::Kind;
	using Type = graph::ProcessEvent::Type;
	AutomationPlayer player;
	auto automation = std::make_unique<ChannelAutomation>();
	// The fader follows a straight ramp with one event; instrument parameters and controllers get the value of each
	// g_automationInterval frame at that frame.
	automation->lanes.push_back({{AutomationTargetType::Volume, 0, 0, 0, 0}, Kind::Fader, ChannelFader::Volume, 1.0,
		0.0, 2.0, {{100, 0.5, AutomationShape::Linear, 0.0}, {300, 1.5, AutomationShape::Step, 0.0}}});
	automation->lanes.push_back({{AutomationTargetType::Instrument, 2, 0, 0, 0}, Kind::Instrument, 2, 0.25, 0.0, 1.0,
		{{0, 0.0, AutomationShape::Linear, 0.0}, {128, 1.0, AutomationShape::Linear, 0.0}}});
	automation->lanes.push_back({{AutomationTargetType::Controller, 0, 7, 3, 0}, Kind::Midi, 0, 0.0, 0.0, 1.0,
		{{100, 0.0, AutomationShape::Linear, 0.0}, {300, 1.0, AutomationShape::Step, 0.0},
			{400, 0.0, AutomationShape::Step, 0.0}, {400, 0.5, AutomationShape::Step, 0.0}}});
	player.setAutomation(std::move(automation));

	graph::EventBuffer source(graph::g_maxEventsPerBlock);
	graph::EventBuffer fader(graph::g_maxEventsPerBlock);
	graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
	const graph::TransportSegment segment{0, 512, 0};
	player.play({true, 0, &segment, 1}, {}, {}, source, fader, plugins);

	// The fader: its value at the start and the ramp, which arrives at the value the curve then keeps.
	REQUIRE(fader.size() == 2);
	CHECK(fader[0].offset == 0);
	CHECK(fader[0].type == Type::Parameter);
	CHECK(fader[0].parameterValue == 0.5);
	CHECK(fader[0].ramp == 0);
	CHECK(fader[1].offset == 100);
	CHECK(fader[1].parameterValue == 1.5);
	CHECK(fader[1].ramp == 200);

	std::vector<graph::ProcessEvent> parameters;
	std::vector<graph::ProcessEvent> controllers;
	for (const graph::ProcessEvent& event : source)
		(event.type == Type::Parameter ? parameters : controllers).push_back(event);
	REQUIRE(parameters.size() == 3);
	for (const graph::ProcessEvent& event : parameters)
	{
		CHECK(event.ramp == 0);
		CHECK(event.parameter == 2);
	}
	CHECK(parameters[0].offset == 0);
	CHECK(parameters[0].parameterValue == 0.0);
	CHECK(parameters[1].offset == 64);
	CHECK(parameters[1].parameterValue == 0.5);
	CHECK(parameters[2].offset == 128);
	CHECK(parameters[2].parameterValue == 1.0);

	std::vector<uint32_t> offsets;
	for (const graph::ProcessEvent& event : controllers)
	{
		CHECK(event.type == Type::Controller);
		CHECK(event.key == 7);
		CHECK(event.channel == 3);
		offsets.push_back(event.offset);
	}
	CHECK(offsets == std::vector<uint32_t>{0, 164, 228, 292, 300, 400});
	CHECK(controllers[1].value == static_cast<uint32_t>(std::llround(0.32 * 4294967295.0)));
	CHECK(controllers[4].value == 0xFFFFFFFFU); // the end of the ramp, exactly
	CHECK(controllers[5].value == static_cast<uint32_t>(std::llround(0.5 * 4294967295.0))); // the last at 400

	// Going on: nothing more until the transport jumps.
	source.clear();
	fader.clear();
	const graph::TransportSegment on{0, 512, 512};
	player.play({true, 512, &on, 1}, {}, {}, source, fader, plugins);
	CHECK(source.empty());
	CHECK(fader.empty());
	const graph::TransportSegment jump{0, 64, 200};
	player.play({true, 200, &jump, 1}, {}, {}, source, fader, plugins);
	REQUIRE(fader.size() == 2);
	CHECK(fader[0].parameterValue == 1.0); // mid-ramp
	CHECK(fader[0].ramp == 0);
	CHECK(fader[1].ramp == 64);
	CHECK(std::abs(fader[1].parameterValue - 1.32) < 1e-12);

	// Stopped: the values at the cursor, once per cursor position.
	source.clear();
	fader.clear();
	player.play({false, 50, nullptr, 0}, {}, {}, source, fader, plugins);
	REQUIRE(fader.size() == 1);
	CHECK(fader[0].parameterValue == 0.5);
	fader.clear();
	source.clear();
	player.play({false, 50, nullptr, 0}, {}, {}, source, fader, plugins);
	CHECK(fader.empty());
	CHECK(source.empty());
}

TEST_CASE("late lanes play what the transport played their delay before", "[unit]")
{
	// The same automation and transport in time and late: the gain that the late events make is the other's, delay
	// frames later, across the start, a cycle jump, a stop and a locate, wherever the blocks fall.
	constexpr uint32_t delay = 150;
	constexpr uint32_t frames = 64;
	RenderChannel channel;
	channel.type = TrackType::Audio;
	channel.format = ChannelFormat::Stereo;
	channel.automation = {{{AutomationTargetType::Volume, 0, 0, 0, 0},
							  {{100, 0.25, AutomationShape::Linear, 0.0}, {420, 1.0, AutomationShape::Step, 0.0},
								  {500, 0.5, AutomationShape::Curve, 0.7}, {900, 0.0, AutomationShape::Step, 0.0}}},
		{{AutomationTargetType::Mute, 0, 0, 0, 0},
			{{0, 0.0, AutomationShape::Step, 0.0}, {230, 1.0, AutomationShape::Step, 0.0},
				{260, 0.0, AutomationShape::Step, 0.0}}}};
	struct Rendered
	{
		AutomationPlayer player;
		ChannelFader fader;
		std::vector<float> gain;
	};
	Rendered inTime;
	Rendered late;
	const auto play = [&](const graph::TransportBlock& transport)
	{
		for (Rendered* each : {&inTime, &late})
		{
			AutomationDelays delays;
			delays.frames = frames;
			delays.fader = each == &late ? delay : 0;
			graph::EventBuffer source(graph::g_maxEventsPerBlock);
			graph::EventBuffer events(graph::g_maxEventsPerBlock);
			graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
			each->player.play(transport, {}, {}, source, events, plugins, 0, nullptr, 0, false, delays);
			std::vector<float> left(frames, 1.0f);
			std::vector<float> right(frames, 1.0f);
			float* const audio[] = {left.data(), right.data()};
			graph::EventBuffer out;
			each->fader.process({audio, 2, frames, events, out, transport}, {});
			each->gain.insert(each->gain.end(), left.begin(), left.end());
		}
	};
	const auto runs = [&](int64_t from, int blocks)
	{
		for (int b = 0; b < blocks; ++b)
		{
			const graph::TransportSegment segment{0, frames, from + (int64_t{b} * frames)};
			play({true, segment.position, &segment, 1});
		}
	};
	const auto stands = [&](int64_t position, int blocks)
	{
		for (int b = 0; b < blocks; ++b)
			play({false, position, nullptr, 0});
	};
	for (Rendered* each : {&inTime, &late})
		each->player.setAutomation(channelAutomation(channel, 6.0));
	stands(130, 3);
	runs(130, 5); // up to 450
	const graph::TransportSegment lap[] = {{0, 20, 450}, {20, 44, 200}};
	play({true, 450, lap, 2});
	runs(244, 8); // up to 756
	stands(756, 1);
	stands(600, 5);
	runs(240, 1); // shorter than the delay
	stands(304, 6);

	const std::vector<float>& expected = inTime.gain;
	REQUIRE(late.gain.size() == expected.size());
	for (size_t f = 0; f < expected.size(); ++f)
	{
		// Before the first block the transport stood where that one began.
		const float value = f < delay ? expected.front() : expected[f - delay];
		if (std::abs(late.gain[f] - value) > 1e-6f)
			FAIL("frame " << f << ": " << late.gain[f] << " instead of " << value);
	}

	// A fader set by hand moves at once, and a delay that goes brings the lanes to where the transport is.
	channel.automation.clear();
	channel.volume = 0.125;
	late.player.setAutomation(channelAutomation(channel, 6.0));
	stands(304, 1);
	CHECK(late.gain[late.gain.size() - frames] == 0.125f);
}

TEST_CASE("a lane whose delay changes gets the value of its new position", "[unit]")
{
	RenderChannel channel;
	channel.type = TrackType::Audio;
	channel.format = ChannelFormat::Stereo;
	channel.automation = {{{AutomationTargetType::Volume, 0, 0, 0, 0},
		{{0, 0.25, AutomationShape::Step, 0.0}, {130, 1.0, AutomationShape::Step, 0.0}}}};
	AutomationPlayer player;
	player.setAutomation(channelAutomation(channel, 6.0));
	int64_t position = 0;
	const auto volumes = [&](uint32_t delay)
	{
		graph::EventBuffer source(graph::g_maxEventsPerBlock);
		graph::EventBuffer fader(graph::g_maxEventsPerBlock);
		graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
		AutomationDelays delays;
		delays.frames = 64;
		delays.fader = delay;
		const graph::TransportSegment segment{0, 64, position};
		player.play({true, position, &segment, 1}, {}, {}, source, fader, plugins, 0, nullptr, 0, false, delays);
		position += 64;
		std::vector<std::pair<uint32_t, double>> values;
		for (const graph::ProcessEvent& event : fader)
			if (event.parameter == ChannelFader::Volume)
				values.emplace_back(event.offset, event.parameterValue);
		return values;
	};
	using Values = std::vector<std::pair<uint32_t, double>>;
	CHECK(volumes(0) == Values{{0, 0.25}});
	CHECK(volumes(0).empty());
	CHECK(volumes(0) == Values{{2, 1.0}});
	CHECK(volumes(100) == Values{{0, 0.25}, {38, 1.0}}); // from 92 on
	CHECK(volumes(100).empty());
	CHECK(volumes(0) == Values{{0, 1.0}});
	CHECK(volumes(0).empty());
}

TEST_CASE("the automation player waits for the graph's MIDI destination before resending the patch", "[unit]")
{
	using Type = graph::ProcessEvent::Type;
	const bool playing = GENERATE(false, true);
	AutomationPlayer player;
	RenderChannel channel;
	channel.type = TrackType::Midi;
	channel.format = ChannelFormat::None;
	channel.program = 5;
	channel.bank = 300;
	channel.midiVolume = 90;
	channel.midiPan = 20;
	player.setAutomation(channelAutomation(channel, 6.0));
	graph::EventBuffer source(graph::g_maxEventsPerBlock);
	graph::EventBuffer fader(graph::g_maxEventsPerBlock);
	graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
	const int processor = 0;
	int64_t position = 0;
	const auto block = [&](ObjectId destination)
	{
		source.clear();
		fader.clear();
		const graph::TransportSegment segment{0, 64, position};
		player.play({playing, position, playing ? &segment : nullptr, playing ? size_t{1} : size_t{0}}, {&processor},
			{}, source, fader, plugins, 0, nullptr, destination);
		if (playing)
			position += 64;
	};
	block(11);
	REQUIRE(source.size() == 3);

	// New automation reaches the player before the graph with the new route: only its changed controller goes out.
	channel.midiVolume = 91;
	player.setAutomation(channelAutomation(channel, 6.0));
	block(11);
	REQUIRE(source.size() == 1);
	CHECK(source[0].type == Type::Controller);
	CHECK(source[0].key == 7);
	CHECK(source[0].value == midi::controllerFromMidi1(91));

	// The graph changes destination without a new processor or automation revision. The new instrument gets all three.
	block(22);
	REQUIRE(source.size() == 3);
	CHECK(source[0].type == Type::Program);
	CHECK(source[0].key == 5);
	CHECK(source[0].value == 300);
	CHECK(source[1].type == Type::Controller);
	CHECK(source[1].key == 7);
	CHECK(source[1].value == midi::controllerFromMidi1(91));
	CHECK(source[2].type == Type::Controller);
	CHECK(source[2].key == 10);
	block(22);
	CHECK(source.empty());
	block(11);
	CHECK(source.size() == 3);
}

TEST_CASE("a MIDI pan, program and bank changed and changed back while the track is soloed out or disabled send "
		  "nothing again",
	"[unit]")
{
	RenderChannel channel;
	channel.type = TrackType::Midi;
	channel.format = ChannelFormat::None;
	channel.midiVolume = 100;
	channel.midiPan = 50;
	channel.program = 5;
	channel.bank = 300;
	AutomationPlayer player;
	player.setAutomation(channelAutomation(channel, 6.0));
	graph::EventBuffer source(graph::g_maxEventsPerBlock);
	graph::EventBuffer fader(graph::g_maxEventsPerBlock);
	graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
	int64_t position = 0;
	const auto play = [&]
	{
		source.clear();
		fader.clear();
		const graph::TransportSegment segment{0, 64, position};
		player.play({true, position, &segment, 1}, {}, {}, source, fader, plugins);
		position += 64;
		return source.size();
	};
	CHECK(play() == 3);
	channel.silent = true;
	channel.quiet = true;
	channel.midiPan = 20;
	channel.program = 6;
	channel.bank = 2;
	player.setAutomation(channelAutomation(channel, 6.0));
	channel.midiPan = 50;
	channel.program = 5;
	channel.bank = 300;
	player.setAutomation(channelAutomation(channel, 6.0));
	channel.silent = false;
	channel.quiet = false;
	player.setAutomation(channelAutomation(channel, 6.0));
	CHECK(play() == 0);
}

TEST_CASE("a MIDI value changed, the track muted before a block played the change, and the value set back sends "
		  "nothing again once it is heard",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	RenderChannel channel;
	channel.type = TrackType::Midi;
	channel.format = ChannelFormat::None;
	channel.midiVolume = 100;
	channel.program = 5;
	AutomationPlayer player;
	player.setAutomation(channelAutomation(channel, 6.0));
	graph::EventBuffer source(graph::g_maxEventsPerBlock);
	graph::EventBuffer fader(graph::g_maxEventsPerBlock);
	graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
	int64_t position = 0;
	const auto play = [&]
	{
		source.clear();
		fader.clear();
		const graph::TransportSegment segment{0, 64, position};
		player.play({true, position, &segment, 1}, {}, {}, source, fader, plugins);
		position += 64;
	};
	play();
	CHECK(source.size() == 2);
	// A new MIDI volume and program, then muted by the button before (or after) a block plays them, set back while
	// muted, and unmuted: only what the instrument doesn't have goes out.
	const bool played = GENERATE(false, true);
	CAPTURE(played);
	channel.midiVolume = 90;
	channel.program = 6;
	player.setAutomation(channelAutomation(channel, 6.0));
	if (played)
	{
		play();
		CHECK(source.size() == 2);
	}
	channel.muted = true;
	channel.silent = true;
	player.setAutomation(channelAutomation(channel, 6.0));
	channel.midiVolume = 100;
	channel.program = 5;
	player.setAutomation(channelAutomation(channel, 6.0));
	channel.muted = false;
	channel.silent = false;
	player.setAutomation(channelAutomation(channel, 6.0));
	play();
	if (!played)
	{
		CHECK(source.empty());
		return;
	}
	REQUIRE(source.size() == 2);
	CHECK(source[0].type == Type::Program);
	CHECK(source[0].key == 5);
	CHECK(source[1].type == Type::Controller);
	CHECK(source[1].key == 7);
	CHECK(source[1].value == midi::controllerFromMidi1(100));
}

TEST_CASE("volume ramps, curves, steps and pan render as their golden file", "[integration]")
{
	Mixer mixer(128);
	const ObjectId volume = mixer.lane({{"type", "volume"}});
	mixer.add(volume,
		{{0, -24.0}, {12000, 0.0}, {24000, -12.0, "curve", 0.5}, {36000, 0.0, "step"}, {42000, -6.0, "step"},
			{42000, -18.0, "linear"}, {48000, 0.0}});
	const ObjectId pan = mixer.lane({{"type", "pan"}});
	run(mixer.client, "automationPoint.add",
		{{"lane", pan},
			{"points", {{{"position", 0}, {"value", -1.0}}, {{"position", ticks(48000)}, {"value", 1.0}}}}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 48000}});

	const gnubase::test::AudioDiff diff = gnubase::test::compareWithGolden(
		"automation-gain-ramps", stereo(mixer, 48000), 1e-5f); // sin() differs by platform
	INFO(diff.report);
	CHECK(diff.equal);
}

TEST_CASE("volume automation is sample-accurate for any block size", "[integration]")
{
	const int blockSize = GENERATE(1, 64, 100, 333);
	INFO("block size " << blockSize);
	Mixer mixer(blockSize);
	const std::vector<TestPoint> points = {{1000, -6.0, "step"}, {1025, -12.0, "linear"}, {2000, 0.0, "linear"},
		{2000, -20.0, "curve", -0.75}, {3000, -3.0, "step"}, {3500, -40.0, "linear"}, {4000, 6.0}};
	mixer.add(mixer.lane({{"type", "volume"}}), points);
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 4500}});
	checkGains(mixer, points, positions(0, 4500));
}

TEST_CASE("automation plays right after cycle jumps, locates mid-ramp and while stopped", "[integration]")
{
	const int blockSize = GENERATE(64, 100);
	INFO("block size " << blockSize);
	Mixer mixer(blockSize);
	const std::vector<TestPoint> points = {{0, -30.0}, {6000, 0.0, "curve", 0.25}, {9000, -9.0}};
	mixer.add(mixer.lane({{"type", "volume"}}), points);
	run(mixer.client, "transport.set", {{"left", 1000}, {"right", 4000}, {"cycle", true}});
	run(mixer.client, "transport.locate", {{"position", 500}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 7000}});
	run(mixer.client, "transport.set", {{"cycle", false}});
	run(mixer.client, "transport.locate", {{"position", 7525}}); // into the curve, while playing
	run(mixer.client, "audio.render", {{"frames", 1000}});
	run(mixer.client, "transport.stop");
	const auto cursor = run(mixer.client, "transport.get").at("position").get<int64_t>();
	run(mixer.client, "audio.render", {{"frames", 500}});
	run(mixer.client, "transport.locate", {{"position", 2500}}); // while stopped: the value at the cursor
	run(mixer.client, "audio.render", {{"frames", 500}});

	std::vector<int64_t> played = positions(500, 7000, 1000, 4000);
	for (const int64_t position : positions(7525, 1000))
		played.push_back(position);
	played.insert(played.end(), 500, -2 - cursor);
	played.insert(played.end(), 500, -2 - 2500);
	checkGains(mixer, points, played);
}

TEST_CASE("pan automation balances a stereo channel; read off plays the static values", "[integration]")
{
	Mixer mixer(64);
	run(mixer.client, "channel.set", {{"channel", mixer.channel}, {"volume", -6.0}, {"pan", -0.5}});
	const ObjectId pan = mixer.lane({{"type", "pan"}});
	run(mixer.client, "automationPoint.add",
		{{"lane", pan}, {"points", {{{"position", 0}, {"value", 0.5}, {"shape", "step"}}}}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 1000}});
	run(mixer.client, "automationLane.set", {{"lane", pan}, {"read", false}});
	run(mixer.client, "audio.render", {{"frames", 1000}});

	Mixer reference(64);
	run(reference.client, "audio.render", {{"frames", 2000}});
	const std::vector<float> input = reference.capture(0, 2000);
	const std::vector<float> left = mixer.capture(0, 2000);
	const std::vector<float> right = mixer.capture(1, 2000);
	size_t wrong = 0;
	for (size_t i = 0; i < 2000; ++i)
	{
		const double volume = gain(-6.0);
		const double expectedLeft = input[i] * volume * (i < 1000 ? 0.5 : 1.0);
		const double expectedRight = input[i] * volume * (i < 1000 ? 1.0 : 0.5);
		if (std::abs(left[i] - expectedLeft) > 1e-6 || std::abs(right[i] - expectedRight) > 1e-6)
			++wrong;
	}
	CHECK(wrong == 0);
}

TEST_CASE("instrument parameter automation reaches the built-in instrument", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const ObjectId track = idOf(run(client, "track.add", {{"type", "instrument"}}), "track");
	run(client, "channel.set", {{"channel", channelOf(client, track)}, {"instrument", "testSynth"}});
	const ObjectId part =
		idOf(run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", ticks(48000)}}), "part");
	run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", ticks(6000)}, {"pitch", 69}, {"velocity", 1.0}},
					{{"position", ticks(12000)}, {"length", ticks(6000)}, {"pitch", 69}, {"velocity", 1.0}}}}});
	const ObjectId lane =
		idOf(run(client, "automationLane.add",
				 {{"track", track}, {"target", {{"type", "instrument"}, {"parameter", processors::TestSynth::Level}}}}),
			"lane");
	// The test synth takes its level when a note starts: silent first, then loud.
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}, {"shape", "step"}},
					{{"position", ticks(9000)}, {"value", 0.5}, {"shape", "step"}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 18000}});
	const std::vector<float> output = run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 18000}})
										  .at("samples")
										  .get<std::vector<float>>();
	const auto peak = [&output](size_t begin, size_t end)
	{
		float result = 0.0f;
		for (size_t i = begin; i < end; ++i)
			result = std::max(result, std::abs(output[i]));
		return result;
	};
	CHECK(peak(0, 12000) == 0.0f);
	CHECK(peak(12000, 18000) > 0.4f);
}

TEST_CASE("a MIDI track automates the parameters of the instrument it plays", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const ObjectId synth = idOf(run(client, "track.add", {{"type", "instrument"}}), "track");
	run(client, "channel.set", {{"channel", channelOf(client, synth)}, {"instrument", "testSynth"}});
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	const Json level = {{"type", "instrument"}, {"parameter", processors::TestSynth::Level}};
	// Not routed to an instrument, it has none.
	CHECK_THAT(reject(client, "automationLane.add", {{"track", midi}, {"target", level}}),
		ContainsSubstring("routed to an instrument"));
	run(client, "channel.set", {{"channel", channelOf(client, midi)}, {"output", channelOf(client, synth)}});

	// Its targets have the instrument's parameters, grouped under the instrument's name, with their values.
	const auto targetOf = [&client, midi, &level]
	{
		Json found;
		const Json targets = run(client, "automationLane.targets", {{"track", midi}}).at("targets");
		for (const Json& target : targets)
			if (target.at("target") == level)
				found = target;
		return found;
	};
	REQUIRE(targetOf().is_object());
	CHECK(targetOf().at("group") == processors::findBuiltin("testSynth")->name);
	CHECK(targetOf().at("lane") == 0);

	const ObjectId part =
		idOf(run(client, "midiPart.add", {{"track", midi}, {"position", 0}, {"length", ticks(48000)}}), "part");
	run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", ticks(6000)}, {"pitch", 69}, {"velocity", 1.0}},
					{{"position", ticks(12000)}, {"length", ticks(6000)}, {"pitch", 69}, {"velocity", 1.0}}}}});
	const ObjectId lane = idOf(run(client, "automationLane.add", {{"track", midi}, {"target", level}}), "lane");
	CHECK(targetOf().at("lane") == lane);
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}, {"shape", "step"}},
					{{"position", ticks(9000)}, {"value", 0.5}, {"shape", "step"}}}}});

	// Saved and loaded with the project.
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "routed.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.load", {{"path", path}});
	REQUIRE(run(client, "automationLane.list").at("lanes").size() == 1);

	// The test synth takes its level when a note starts: silent first, then loud.
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 18000}});
	const std::vector<float> output = run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 18000}})
										  .at("samples")
										  .get<std::vector<float>>();
	const auto peak = [&output](size_t begin, size_t end)
	{
		float result = 0.0f;
		for (size_t i = begin; i < end; ++i)
			result = std::max(result, std::abs(output[i]));
		return result;
	};
	CHECK(peak(0, 12000) == 0.0f);
	CHECK(peak(12000, 18000) > 0.4f);
}

TEST_CASE("a MIDI track's instrument lanes play while it is heard and routed, the older first, the instrument track's "
		  "own lane before them",
	"[integration]")
{
	const gnubase::test::TempDir folder; // outlives the engine, which plays the freeze file
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "project.save", {{"path", (folder.path() / "routed.dawproject").u8string()}});
	const ObjectId synth = idOf(run(client, "track.add", {{"type", "instrument"}}), "track");
	const ObjectId synthChannel = channelOf(client, synth);
	run(client, "channel.set", {{"channel", synthChannel}, {"instrument", "testSynth"}});
	const Json level = {{"type", "instrument"}, {"parameter", processors::TestSynth::Level}};
	const auto addLane = [&client, &level](ObjectId track, double value)
	{
		const ObjectId lane = idOf(run(client, "automationLane.add", {{"track", track}, {"target", level}}), "lane");
		run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", value}}}}});
	};
	std::array<ObjectId, 2> midi{};
	for (ObjectId& track : midi)
	{
		track = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
		run(client, "channel.set", {{"channel", channelOf(client, track)}, {"output", synthChannel}});
	}
	addLane(midi[0], 0.25);
	addLane(midi[1], 0.5);
	// The value the instrument's level plays, or -1 for none: its static value, or no level at all.
	const auto played = [&engine, synth]
	{
		const AutomationTarget target{AutomationTargetType::Instrument, processors::TestSynth::Level, 0, 0, 0};
		for (const RenderChannel& channel : engine.renderSnapshots().acquire().channels)
			if (channel.track == synth)
			{
				const std::unique_ptr<ChannelAutomation> automation = channelAutomation(channel, 6.0);
				for (const PlayedLane& lane : automation->lanes)
					if (lane.target == target && !lane.points.empty())
						return lane.points.front().value;
			}
		return -1.0;
	};
	const auto set = [&client](ObjectId track, const char* key, bool on)
	{ run(client, "channel.set", {{"channel", channelOf(client, track)}, {key, on}}); };

	// Of two MIDI tracks' lanes of one parameter the older plays.
	CHECK(played() == 0.25);
	// A muted, soloed-out or disabled MIDI track's lane plays nothing; heard again, it plays.
	set(midi[0], "mute", true);
	CHECK(played() == 0.5);
	set(midi[1], "mute", true);
	CHECK(played() == -1.0);
	set(midi[0], "mute", false);
	set(midi[1], "mute", false);
	CHECK(played() == 0.25);
	set(midi[1], "solo", true);
	CHECK(played() == 0.5);
	set(midi[1], "solo", false);
	CHECK(played() == 0.25);
	run(client, "track.set", {{"track", midi[0]}, {"enabled", false}});
	CHECK(played() == 0.5);
	run(client, "track.set", {{"track", midi[0]}, {"enabled", true}});
	CHECK(played() == 0.25);

	// Routed elsewhere, its lane plays nothing; routed back, it plays again.
	run(client, "channel.set", {{"channel", channelOf(client, midi[0])}, {"output", 0}});
	CHECK(played() == 0.5);
	run(client, "channel.set", {{"channel", channelOf(client, midi[0])}, {"output", synthChannel}});
	CHECK(played() == 0.25);

	// To a frozen instrument track, neither plays.
	const ObjectId part =
		idOf(run(client, "midiPart.add", {{"track", synth}, {"position", 0}, {"length", ticks(4800)}}), "part");
	run(client, "note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", ticks(2400)}, {"pitch", 69}, {"velocity", 1.0}}}}});
	const Json job = run(client, "track.freeze", {{"tracks", {synth}}, {"tail", 0}});
	REQUIRE(gnubase::test::waitForJob(client, job.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(played() == -1.0);
	run(client, "track.unfreeze", {{"tracks", {synth}}});
	CHECK(played() == 0.25);

	// The instrument track's own lane of the parameter wins over theirs.
	addLane(synth, 0.75);
	CHECK(played() == 0.75);
}

TEST_CASE("a MIDI track's instrument lanes play nothing where its mute lane mutes it, a younger track's lane there",
	"[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const ObjectId synth = idOf(run(client, "track.add", {{"type", "instrument"}}), "track");
	const ObjectId synthChannel = channelOf(client, synth);
	run(client, "channel.set", {{"channel", synthChannel}, {"instrument", "testSynth"}});
	const Json level = {{"type", "instrument"}, {"parameter", processors::TestSynth::Level}};
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	run(client, "channel.set", {{"channel", channelOf(client, midi)}, {"output", synthChannel}});
	const ObjectId lane = idOf(run(client, "automationLane.add", {{"track", midi}, {"target", level}}), "lane");
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.9}, {"shape", "step"}},
					{{"position", ticks(12000)}, {"value", 0.8}, {"shape", "step"}}}}});
	const ObjectId mute =
		idOf(run(client, "automationLane.add", {{"track", midi}, {"target", {{"type", "mute"}}}}), "lane");
	run(client, "automationPoint.add",
		{{"lane", mute},
			{"points",
				{{{"position", 0}, {"value", 0.0}}, {{"position", ticks(6000)}, {"value", 1.0}},
					{{"position", ticks(12000)}, {"value", 0.0}}}}});

	// The level the instrument's channel plays at a position in samples: its lane's value there, or the
	// parameter's static value (0.25) where the lane plays nothing.
	const auto playedAt = [&engine, synth](int64_t at)
	{
		const AutomationTarget target{AutomationTargetType::Instrument, processors::TestSynth::Level, 0, 0, 0};
		for (const RenderChannel& channel : engine.renderSnapshots().acquire().channels)
			if (channel.track == synth)
			{
				const std::unique_ptr<ChannelAutomation> automation = channelAutomation(channel, 6.0);
				for (const PlayedLane& lane : automation->lanes)
					if (lane.target == target && !lane.points.empty())
					{
						if (at < lane.points.front().position)
							return lane.staticValue;
						return automationValue(lane.points, at);
					}
			}
		return -1.0;
	};

	// Outside the mute the lane plays; where the mute lane mutes the track, the instrument keeps its static value.
	CHECK(playedAt(3000) == 0.9);
	CHECK(playedAt(9000) == 0.25);
	CHECK(playedAt(15000) == 0.8);

	// A younger MIDI track's lane of the parameter takes over where the older one's track is muted, and the older
	// one plays again outside the mute.
	const ObjectId younger = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	run(client, "channel.set", {{"channel", channelOf(client, younger)}, {"output", synthChannel}});
	const ObjectId youngerLane =
		idOf(run(client, "automationLane.add", {{"track", younger}, {"target", level}}), "lane");
	run(client, "automationPoint.add",
		{{"lane", youngerLane}, {"points", {{{"position", 0}, {"value", 0.5}, {"shape", "step"}}}}});
	CHECK(playedAt(3000) == 0.9);
	CHECK(playedAt(9000) == 0.5);
	CHECK(playedAt(15000) == 0.8);

	// A mute lane that doesn't read leaves the lane playing over the whole range.
	run(client, "automationLane.set", {{"lane", mute}, {"read", false}});
	CHECK(playedAt(9000) == 0.9);
}

TEST_CASE("a routed instrument lane keeps all its points at a position: a terminator with its gap, a jump, virgin "
		  "territory",
	"[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "automation.set", {{"virginTerritory", true}});
	const ObjectId synth = idOf(run(client, "track.add", {{"type", "instrument"}}), "track");
	const ObjectId synthChannel = channelOf(client, synth);
	run(client, "channel.set", {{"channel", synthChannel}, {"instrument", "testSynth"}});
	const Json level = {{"type", "instrument"}, {"parameter", processors::TestSynth::Level}};
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	run(client, "channel.set", {{"channel", channelOf(client, midi)}, {"output", synthChannel}});
	const ObjectId lane = idOf(run(client, "automationLane.add", {{"track", midi}, {"target", level}}), "lane");
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}, {"shape", "linear"}},
					{{"position", ticks(4800)}, {"value", 1.0}, {"shape", "linear"}, {"terminator", true}},
					{{"position", ticks(9600)}, {"value", 0.2}}, {{"position", ticks(9600)}, {"value", 0.8}}}}});

	// The points the instrument's channel plays for the level parameter.
	const auto played = [&engine, synth]()
	{
		const AutomationTarget target{AutomationTargetType::Instrument, processors::TestSynth::Level, 0, 0, 0};
		for (const RenderChannel& channel : engine.renderSnapshots().acquire().channels)
			if (channel.track == synth)
			{
				const std::unique_ptr<ChannelAutomation> automation = channelAutomation(channel, 6.0);
				for (const PlayedLane& lane : automation->lanes)
					if (lane.target == target && !lane.points.empty())
						return lane.points;
			}
		return std::vector<RenderAutomationPoint>{};
	};
	const auto playedAt = [&played](int64_t at)
	{
		const std::vector<RenderAutomationPoint> points = played();
		if (points.empty() || at < points.front().position)
			return -1.0;
		return automationValue(points, at);
	};

	// The level parameter's static value is 0.25, which the virgin-territory gaps and the terminator's gap play.
	// Every point at a position survives, in the order added.
	CHECK(played() ==
		std::vector<RenderAutomationPoint>{{{0, 0.25, AutomationShape::Step, 0.0, false},
			{0, 0.0, AutomationShape::Linear, 0.0, false}, {4800, 1.0, AutomationShape::Linear, 0.0, false},
			{4800, 0.25, AutomationShape::Step, 0.0, false}, {9600, 0.2, AutomationShape::Linear, 0.0, false},
			{9600, 0.8, AutomationShape::Linear, 0.0, false}, {9600, 0.25, AutomationShape::Step, 0.0, false}}});
	// The ramp into the terminator heads for the terminator's value, not for the gap's static value.
	CHECK(playedAt(2400) == 0.5);
}

TEST_CASE("a routed instrument lane's ramp before a mute's start runs along its own curve", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const ObjectId synth = idOf(run(client, "track.add", {{"type", "instrument"}}), "track");
	const ObjectId synthChannel = channelOf(client, synth);
	run(client, "channel.set", {{"channel", synthChannel}, {"instrument", "testSynth"}});
	const Json level = {{"type", "instrument"}, {"parameter", processors::TestSynth::Level}};
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	run(client, "channel.set", {{"channel", channelOf(client, midi)}, {"output", synthChannel}});
	const ObjectId lane = idOf(run(client, "automationLane.add", {{"track", midi}, {"target", level}}), "lane");
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}, {"shape", "linear"}},
					{{"position", ticks(12000)}, {"value", 1.0}, {"shape", "linear"}}}}});
	const ObjectId mute =
		idOf(run(client, "automationLane.add", {{"track", midi}, {"target", {{"type", "mute"}}}}), "lane");
	run(client, "automationPoint.add",
		{{"lane", mute},
			{"points",
				{{{"position", 0}, {"value", 0.0}}, {{"position", ticks(6000)}, {"value", 1.0}},
					{{"position", ticks(12000)}, {"value", 0.0}}}}});

	// The value the instrument's channel plays at a position in samples.
	const auto playedAt = [&engine, synth](int64_t at)
	{
		const AutomationTarget target{AutomationTargetType::Instrument, processors::TestSynth::Level, 0, 0, 0};
		for (const RenderChannel& channel : engine.renderSnapshots().acquire().channels)
			if (channel.track == synth)
			{
				const std::unique_ptr<ChannelAutomation> automation = channelAutomation(channel, 6.0);
				for (const PlayedLane& lane : automation->lanes)
					if (lane.target == target && !lane.points.empty())
					{
						if (at < lane.points.front().position)
							return lane.staticValue;
						return automationValue(lane.points, at);
					}
			}
		return -1.0;
	};

	// Halfway before the mute's start the ramp is at 0.25 of its way to 0.5 there, not interpolating toward the
	// static value the gap at the mute's start plays.
	CHECK(playedAt(3000) == 0.25);
	// In the muted range the instrument keeps its static value, and after it the lane plays again.
	CHECK(playedAt(9000) == 0.25);
	CHECK(playedAt(15000) == 1.0);
}

TEST_CASE("a mute lane that starts with On mutes the track from the start", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const ObjectId synth = idOf(run(client, "track.add", {{"type", "instrument"}}), "track");
	const ObjectId synthChannel = channelOf(client, synth);
	run(client, "channel.set", {{"channel", synthChannel}, {"instrument", "testSynth"}});
	const Json level = {{"type", "instrument"}, {"parameter", processors::TestSynth::Level}};
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	run(client, "channel.set", {{"channel", channelOf(client, midi)}, {"output", synthChannel}});
	const ObjectId lane = idOf(run(client, "automationLane.add", {{"track", midi}, {"target", level}}), "lane");
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.9}, {"shape", "step"}}}}});
	// The mute lane's first point is On at 6000: before it the lane has that value, so the track is muted from the
	// start, and its instrument lane plays nothing there.
	const ObjectId mute =
		idOf(run(client, "automationLane.add", {{"track", midi}, {"target", {{"type", "mute"}}}}), "lane");
	run(client, "automationPoint.add",
		{{"lane", mute},
			{"points", {{{"position", ticks(6000)}, {"value", 1.0}}, {{"position", ticks(12000)}, {"value", 0.0}}}}});

	// The value the instrument's channel plays at a position in samples.
	const auto playedAt = [&engine, synth](int64_t at)
	{
		const AutomationTarget target{AutomationTargetType::Instrument, processors::TestSynth::Level, 0, 0, 0};
		for (const RenderChannel& channel : engine.renderSnapshots().acquire().channels)
			if (channel.track == synth)
			{
				const std::unique_ptr<ChannelAutomation> automation = channelAutomation(channel, 6.0);
				for (const PlayedLane& lane : automation->lanes)
					if (lane.target == target && !lane.points.empty())
					{
						if (at < lane.points.front().position)
							return lane.staticValue;
						return automationValue(lane.points, at);
					}
			}
		return -1.0;
	};

	// Before and inside the mute's On range the instrument keeps its static value (0.25); after it, the lane plays.
	CHECK(playedAt(3000) == 0.25);
	CHECK(playedAt(9000) == 0.25);
	CHECK(playedAt(15000) == 0.9);
}

TEST_CASE("automation follows moved events and parts when the setting is on", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId track = idOf(run(client, "track.add", {{"type", "instrument"}}), "track");
	const ObjectId part =
		idOf(run(client, "midiPart.add", {{"track", track}, {"position", 1000}, {"length", 1000}}), "part");
	const ObjectId lane =
		idOf(run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}}), "lane");
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 500}, {"value", -1.0}}, {{"position", 1000}, {"value", -2.0}},
					{{"position", 1999}, {"value", -3.0}}, {{"position", 2000}, {"value", -4.0}},
					{{"position", 5500}, {"value", -5.0}}}}});
	const auto positionsOf = [&]()
	{
		std::vector<std::pair<int64_t, double>> result;
		const Json lanes = run(client, "automationLane.list").at("lanes");
		for (const Json& point : lanes.at(0).at("points"))
			result.emplace_back(point.at("position").get<int64_t>(), point.at("value").get<double>());
		return result;
	};

	CHECK(run(client, "automation.get").at("followsEvents") == false);
	run(client, "midiPart.set", {{"part", part}, {"position", 3000}});
	CHECK(positionsOf() ==
		std::vector<std::pair<int64_t, double>>{{500, -1.0}, {1000, -2.0}, {1999, -3.0}, {2000, -4.0}, {5500, -5.0}});

	CHECK(run(client, "automation.set", {{"followsEvents", true}}).at("followsEvents") == true);
	run(client, "midiPart.set", {{"part", part}, {"position", 1000}}); // from 3000-4000: nothing to move
	run(client, "midiPart.set", {{"part", part}, {"position", 5000}}); // 1000-2000 to 5000-6000, over the point at 5500
	CHECK(positionsOf() ==
		std::vector<std::pair<int64_t, double>>{{500, -1.0}, {2000, -4.0}, {5000, -2.0}, {5999, -3.0}});
	run(client, "history.undo");
	CHECK(positionsOf().size() == 5);
	run(client, "automation.set", {{"followsEvents", false}});
}

namespace
{
	// An event the automation player sent, at its project position.
	struct PlayedEvent
	{
		int64_t position = 0;
		graph::ProcessEvent::Type type = graph::ProcessEvent::Type::Parameter;
		uint32_t parameter = 0;
		double value = 0.0; // parameterValue, or the MIDI value
		uint32_t ramp = 0;

		bool operator==(const PlayedEvent& other) const
		{
			return position == other.position && type == other.type && parameter == other.parameter &&
				value == other.value && ramp == other.ramp;
		}
	};

	// Plays frames from position 0 in blocks of blockSize and returns the events for the source.
	std::vector<PlayedEvent> playInBlocks(AutomationPlayer& player, int64_t frames, int64_t blockSize)
	{
		std::vector<PlayedEvent> result;
		graph::EventBuffer source(graph::g_maxEventsPerBlock);
		graph::EventBuffer fader(graph::g_maxEventsPerBlock);
		graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
		for (int64_t start = 0; start < frames; start += blockSize)
		{
			source.clear();
			fader.clear();
			const graph::TransportSegment segment{0, static_cast<uint32_t>(std::min(blockSize, frames - start)), start};
			player.play({true, start, &segment, 1}, {}, {}, source, fader, plugins);
			for (const graph::ProcessEvent& event : source)
				result.push_back({start + event.offset, event.type, event.parameter,
					event.type == graph::ProcessEvent::Type::Parameter ? event.parameterValue
																	   : static_cast<double>(event.value),
					event.ramp});
		}
		return result;
	}
}

TEST_CASE(
	"instrument parameters and MIDI controllers get their values at their own frames for any block size", "[unit]")
{
	using Kind = PlayedLane::Kind;
	using Type = graph::ProcessEvent::Type;
	const auto automation = []()
	{
		auto result = std::make_unique<ChannelAutomation>();
		result->lanes.push_back({{AutomationTargetType::Instrument, 1, 0, 0, 0}, Kind::Instrument, 1, 0.0, 0.0, 1.0,
			{{0, 0.0, AutomationShape::Linear, 0.0}, {1280, 1.0, AutomationShape::Curve, 0.5},
				{2000, 0.25, AutomationShape::Step, 0.0}}});
		result->lanes.push_back({{AutomationTargetType::Controller, 0, 1, 0, 0}, Kind::Midi, 0, 0.0, 0.0, 1.0,
			{{100, 0.0, AutomationShape::Linear, 0.0}, {1500, 1.0, AutomationShape::Curve, -0.5},
				{2500, 0.0, AutomationShape::Step, 0.0}}});
		return result;
	};
	AutomationPlayer whole;
	whole.setAutomation(automation());
	const std::vector<PlayedEvent> expected = playInBlocks(whole, 3000, 3000);

	// The instrument gets each step's value at that step, never one from further on.
	std::vector<PlayedEvent> ramp;
	for (const PlayedEvent& event : expected)
		if (event.type == Type::Parameter && event.position <= 1280)
			ramp.push_back(event);
	REQUIRE(ramp.size() == 21);
	for (size_t i = 0; i < ramp.size(); ++i)
	{
		CHECK(ramp[i].position == static_cast<int64_t>(i) * 64);
		CHECK(ramp[i].value == static_cast<double>(i) / 20.0);
		CHECK(ramp[i].ramp == 0);
	}

	const int blockSize = GENERATE(1, 64, 100, 333);
	INFO("block size " << blockSize);
	AutomationPlayer player;
	player.setAutomation(automation());
	CHECK(playInBlocks(player, 3000, blockSize) == expected);
}

TEST_CASE("a new source processor gets every automation value again", "[unit]")
{
	using Kind = PlayedLane::Kind;
	AutomationPlayer player;
	auto automation = std::make_unique<ChannelAutomation>();
	automation->instrument = "testSynth";
	automation->lanes.push_back(
		{{AutomationTargetType::Instrument, 0, 0, 0, 0}, Kind::Instrument, 0, 0.25, 0.0, 1.0, {}});
	player.setAutomation(std::move(automation));

	// The new automation reaches the audio thread while the old graph still plays, with the old instrument.
	const int oldInstrument = 0;
	const int newInstrument = 0;
	graph::EventBuffer source(graph::g_maxEventsPerBlock);
	graph::EventBuffer fader(graph::g_maxEventsPerBlock);
	graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
	const graph::TransportSegment first{0, 64, 0};
	player.play({true, 0, &first, 1}, {&oldInstrument}, {}, source, fader, plugins);
	CHECK(source.size() == 1);
	source.clear();
	const graph::TransportSegment second{0, 64, 64};
	player.play({true, 64, &second, 1}, {&oldInstrument}, {}, source, fader, plugins);
	CHECK(source.empty());

	// Then the graph with the new instrument: it gets the values at once.
	const graph::TransportSegment third{0, 64, 128};
	player.play({true, 128, &third, 1}, {&newInstrument}, {}, source, fader, plugins);
	REQUIRE(source.size() == 1);
	CHECK(source[0].offset == 0);
	CHECK(source[0].parameterValue == 0.25);
	source.clear();
	player.play({false, 192, nullptr, 0}, {&newInstrument}, {}, source, fader, plugins);
	source.clear();
	player.play({false, 192, nullptr, 0}, {&oldInstrument}, {}, source, fader, plugins); // stopped too
	CHECK(source.size() == 1);
}

TEST_CASE("a new send levels tap chases automation consumed by the old strip", "[unit][send-automation]")
{
	const TrackType type = GENERATE(TrackType::Instrument, TrackType::Group, TrackType::Effect);
	const auto control =
		GENERATE(AutomationTargetType::SendLevel, AutomationTargetType::SendOn, AutomationTargetType::SendPreFader);
	size_t index = 7;
	if (control == AutomationTargetType::SendOn)
		index += g_maxSends;
	if (control == AutomationTargetType::SendPreFader)
		index += 2 * g_maxSends;
	const bool playing = GENERATE(false, true);
	const bool inserts = GENERATE(false, true);
	CAPTURE(type, playing, inserts);
	constexpr uint32_t frames = 64;
	RenderChannel channel;
	channel.type = type;
	channel.format = ChannelFormat::Stereo;
	std::shared_ptr<graph::Processor> instrument;
	if (type == TrackType::Instrument)
	{
		channel.instrument = "testSynth";
		instrument = processors::createBuiltin(channel.instrument);
		instrument->prepareFor(48000.0, frames);
	}
	channel.sends.push_back({7, 0, 1.0f, false, -1, 1.0, true});
	auto state = std::make_shared<ChannelState>();
	const std::vector<const graph::Processor*> plugins(inserts ? g_maxSlots : 0, nullptr);
	std::vector<ObjectId> slots(plugins.size(), 1);
	for (size_t i = 0; i < slots.size(); ++i)
		slots[i] = i + 1;
	ChannelStrip oldStrip(state, instrument, {}, std::nullopt, false, StripPart::Source, false, plugins, slots);
	oldStrip.prepareFor(48000.0, frames);
	std::array<std::array<float, frames>, 2> samples{};
	float* const audio[] = {samples[0].data(), samples[1].data()};
	const graph::EventBuffer in(graph::g_maxEventsPerBlock);
	graph::EventBuffer out(graph::g_maxEventsPerBlock);
	int64_t position = 0;
	const auto process = [&](ChannelStrip& strip)
	{
		const graph::TransportSegment segment{0, frames, position};
		const graph::TransportBlock transport{playing, position, playing ? &segment : nullptr, playing ? 1U : 0U};
		out.clear();
		strip.process({audio, 2, frames, in, out, transport});
		if (playing)
			position += frames;
	};
	// First attachment starts at zero; a later Read enable or destination assignment can leave stale ramps.
	for (const double level : {0.0, 1.0})
	{
		state->sendLevels[index].set(level == 0.0 ? 1.0 : 0.0, 0);
		channel.automation = {{{control, 0, 8, 0, 0}, {{0, level, AutomationShape::Step, 0.0}}}};
		state->automation.setAutomation(channelAutomation(channel, 6.0));
		process(oldStrip); // new automation is already played, but this graph has nowhere to keep its send events
		auto levels = std::make_shared<PreFaderTap>(static_cast<int>(g_sendControls));
		ChannelStrip newStrip(state, instrument, {}, std::nullopt, false, StripPart::Source, false, plugins, slots);
		newStrip.tapSendLevels(levels);
		newStrip.prepareFor(48000.0, frames);
		process(newStrip); // same instrument (or no source), no start or locate, and no new curve points
		for (uint32_t frame = 0; frame < frames; ++frame)
		{
			const double expected = control != AutomationTargetType::SendLevel
				? (1.0 - level) + (((2.0 * level) - 1.0) * static_cast<double>(frame) / 240.0)
				: level;
			CHECK(levels->channel(static_cast<int>(index))[frame] == static_cast<float>(expected));
		}
	}
}

TEST_CASE("new send levels taps preserve an instrument's program and pointless controllers", "[unit][send-automation]")
{
	class InstrumentEvents : public graph::Processor
	{
	public:
		void process(const graph::ProcessContext& context) noexcept override
		{
			for (const graph::ProcessEvent& event : context.eventsIn)
				context.eventsOut.add(event);
		}
	};
	const auto control =
		GENERATE(AutomationTargetType::SendLevel, AutomationTargetType::SendOn, AutomationTargetType::SendPreFader);
	size_t index = 7;
	if (control == AutomationTargetType::SendOn)
		index += g_maxSends;
	if (control == AutomationTargetType::SendPreFader)
		index += 2 * g_maxSends;
	const bool playing = GENERATE(false, true);
	const bool initiallyTapped = GENERATE(false, true);
	const bool emptyBlock = GENERATE(false, true);
	CAPTURE(playing, initiallyTapped, emptyBlock);
	constexpr uint32_t frames = 64;
	RenderChannel channel;
	channel.type = TrackType::Instrument;
	channel.format = ChannelFormat::Stereo;
	channel.instrument = "testSynth";
	channel.program = 5;
	channel.bank = 300;
	channel.midiVolume = 90;
	channel.midiPan = 20;
	channel.sends.push_back({7, 0, 1.0f, false, -1, 1.0, true});
	channel.automation = {{{control, 0, 8, 0, 0}, {{0, 0.25, AutomationShape::Step, 0.0}}}};
	auto state = std::make_shared<ChannelState>();
	state->automation.setAutomation(channelAutomation(channel, 6.0));
	const auto instrument = std::make_shared<InstrumentEvents>();
	ChannelStrip first(state, instrument, {}, std::nullopt, false, StripPart::Source);
	if (initiallyTapped)
		first.tapSendLevels(std::make_shared<PreFaderTap>(static_cast<int>(g_sendControls)));
	first.prepareFor(48000.0, frames);
	std::array<std::array<float, frames>, 2> samples{};
	float* const audio[] = {samples[0].data(), samples[1].data()};
	const graph::EventBuffer in(graph::g_maxEventsPerBlock);
	graph::EventBuffer out(graph::g_maxEventsPerBlock);
	const graph::TransportSegment start{0, frames, 0};
	first.process({audio, 2, frames, in, out, {playing, 0, playing ? &start : nullptr, playing ? 1U : 0U}});
	const auto count = [&out](graph::ProcessEvent::Type type)
	{
		return std::count_if(
			out.begin(), out.end(), [type](const graph::ProcessEvent& event) { return event.type == type; });
	};
	REQUIRE(count(graph::ProcessEvent::Type::Program) == 1);
	REQUIRE(count(graph::ProcessEvent::Type::Controller) == 2);
	auto levels = std::make_shared<PreFaderTap>(static_cast<int>(g_sendControls));
	ChannelStrip second(state, instrument, {}, std::nullopt, false, StripPart::Source);
	second.tapSendLevels(levels);
	second.prepareFor(48000.0, frames);
	out.clear();
	const int64_t position = playing ? frames : 0;
	if (emptyBlock)
	{
		second.process({audio, 2, 0, in, out, {playing, position, nullptr, 0}});
		CHECK(count(graph::ProcessEvent::Type::Program) == 0);
		CHECK(count(graph::ProcessEvent::Type::Controller) == 0);
		out.clear();
	}
	const graph::TransportSegment next{0, frames, position};
	second.process({audio, 2, frames, in, out, {playing, position, playing ? &next : nullptr, playing ? 1U : 0U}});
	CHECK(count(graph::ProcessEvent::Type::Program) == 0);
	CHECK(count(graph::ProcessEvent::Type::Controller) == 0);
	for (uint32_t frame = 0; frame < frames; ++frame)
	{
		const double expected = control != AutomationTargetType::SendLevel && !initiallyTapped
			? 0.25 * static_cast<double>(frame) / 240.0
			: 0.25;
		CHECK(levels->channel(static_cast<int>(index))[frame] == static_cast<float>(expected));
	}
}

TEST_CASE("new send switch curves play on the already prepared strip", "[unit][send-switch-automation]")
{
	constexpr uint32_t frames = 300;
	RenderChannel channel;
	channel.type = TrackType::Group;
	channel.format = ChannelFormat::Stereo;
	channel.sends.push_back({0, 0, 0.0f, false, -1, 1.0, false});
	auto state = std::make_shared<ChannelState>();
	auto controls = std::make_shared<PreFaderTap>(static_cast<int>(g_sendControls));
	auto pre = std::make_shared<PreFaderTap>(2);
	auto post = std::make_shared<PreFaderTap>(2);
	pre->prepare(frames);
	post->prepare(frames);
	for (int c = 0; c < 2; ++c)
	{
		std::fill_n(pre->channel(c), frames, 2.0f);
		std::fill_n(post->channel(c), frames, 1.0f);
	}
	ChannelStrip source(state, nullptr, {}, std::nullopt, false, StripPart::Source);
	source.tapSendLevels(controls);
	source.prepareFor(48000.0, frames);
	SendStrip send(state, 0, 0, 0.0f, post, false);
	send.controls(pre, post, controls, true, false);
	send.prepareFor(48000.0, frames);
	std::array<std::array<float, frames>, 2> samples{};
	float* const audio[] = {samples[0].data(), samples[1].data()};
	const graph::EventBuffer in(graph::g_maxEventsPerBlock);
	graph::EventBuffer out(graph::g_maxEventsPerBlock);
	const graph::ProcessContext context{audio, 2, frames, in, out, {false, 0, nullptr, 0}};
	state->automation.setAutomation(channelAutomation(channel, 6.0));
	source.process(context);
	send.process(context);
	CHECK(samples[0][frames - 1] == 0.0f);
	channel.automation = {{{AutomationTargetType::SendOn, 0, 1, 0, 0}, {{0, 1.0, AutomationShape::Step, 0.0}}},
		{{AutomationTargetType::SendPreFader, 0, 1, 0, 0}, {{0, 1.0, AutomationShape::Step, 0.0}}}};
	state->automation.setAutomation(channelAutomation(channel, 6.0));
	out.clear();
	source.process(context); // no graph rebuild: the same taps were prepared before either lane existed
	send.process(context);
	for (uint32_t frame = 0; frame < frames; ++frame)
	{
		const float blend = std::min(1.0f, static_cast<float>(frame) / 240.0f);
		const float expected = (1.0f + blend) * blend;
		CHECK(std::abs(samples[0][frame] - expected) < 1e-6f);
		CHECK(std::abs(samples[1][frame] - expected) < 1e-6f);
	}
	// Clearing the destination fades what was audible, including its automated pre-fader position.
	channel.sends.clear();
	state->automation.setAutomation(channelAutomation(channel, 6.0));
	SendStrip fading(state, 0, 0, 0.0f, post, false);
	fading.controls(pre, post, controls, true, true);
	fading.prepareFor(48000.0, frames);
	out.clear();
	source.process(context);
	fading.process(context);
	CHECK(samples[0][0] > 1.9f);
	CHECK(samples[0][frames - 1] == 0.0f);
}

TEST_CASE("MIDI controller ramps send only changes and leave room for notes", "[unit]")
{
	using Kind = PlayedLane::Kind;
	using Type = graph::ProcessEvent::Type;
	constexpr uint32_t blockSize = 8192;

	// A slow ramp changes the MIDI 1.0 value twice in a block: three events, not one every 64 frames.
	{
		AutomationPlayer player;
		auto automation = std::make_unique<ChannelAutomation>();
		automation->lanes.push_back({{AutomationTargetType::Controller, 0, 7, 0, 0}, Kind::Midi, 0, 0.0, 0.0, 1.0,
			{{0, 0.0, AutomationShape::Linear, 0.0},
				{int64_t{blockSize} * 2, 5.0 / 128.0, AutomationShape::Step, 0.0}}});
		player.setAutomation(std::move(automation));
		const std::vector<PlayedEvent> events = playInBlocks(player, blockSize, blockSize);
		REQUIRE(events.size() == 3);
		CHECK(events[0].position == 0);
		CHECK(gnubase::engine::midi::controllerToMidi1(static_cast<uint32_t>(events[1].value)) == 1);
		CHECK(gnubase::engine::midi::controllerToMidi1(static_cast<uint32_t>(events[2].value)) == 2);
	}

	// Sixteen controllers ramping over the whole range in one block, and a sequencer's notes after them.
	auto state = std::make_shared<ChannelState>();
	auto automation = std::make_unique<ChannelAutomation>();
	for (uint8_t number = 0; number < 16; ++number)
		automation->lanes.push_back({{AutomationTargetType::Controller, 0, number, 0, 0}, Kind::Midi, 0, 0.0, 0.0, 1.0,
			{{0, 0.0, AutomationShape::Linear, 0.0}, {blockSize, 1.0, AutomationShape::Step, 0.0}}});
	state->automation.setAutomation(std::move(automation));
	auto sequencer = std::make_shared<MidiSequencer>();
	auto sequence = std::make_unique<MidiSequence>();
	for (int64_t i = 0; i < 200; ++i)
		sequence->notes.push_back({i * 40, (i * 40) + 20, static_cast<uint8_t>(i % 128), 30000, 1});
	sequencer->setSequence(std::move(sequence));
	ChannelStrip strip(state, sequencer);
	strip.prepareFor(48000.0, blockSize);
	const graph::EventBuffer in(graph::g_maxEventsPerBlock);
	graph::EventBuffer out(graph::g_maxEventsPerBlock);
	const graph::TransportSegment segment{0, blockSize, 0};
	const graph::TransportBlock transport{true, 0, &segment, 1};
	strip.process({nullptr, 0, blockSize, in, out, transport});

	size_t on = 0;
	size_t off = 0;
	size_t controllers = 0;
	for (const graph::ProcessEvent& event : out)
	{
		on += event.type == Type::NoteOn ? 1 : 0;
		off += event.type == Type::NoteOff ? 1 : 0;
		controllers += event.type == Type::Controller ? 1 : 0;
	}
	CHECK(on == 200);
	CHECK(off == 200);
	CHECK(controllers >= 16);
	CHECK(controllers <= (graph::g_maxEventsPerBlock / 2) + 16);
}

TEST_CASE("projects whose automation or channels have values out of range or not finite are refused", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	run(client, "automationPoint.add",
		{{"lane",
			 idOf(run(client, "automationLane.add", {{"track", audio}, {"target", {{"type", "volume"}}}}), "lane")},
			{"points", {{{"position", 0}, {"value", -6.0}, {"shape", "curve"}, {"curve", 0.5}}}}});
	run(client, "automationPoint.add",
		{{"lane",
			 idOf(run(client, "automationLane.add",
					  {{"track", midi}, {"target", {{"type", "controller"}, {"number", 7}, {"channel", 2}}}}),
				 "lane")},
			{"points", {{{"position", 0}, {"value", 0.5}}}}});
	const Json good = run(client, "project.get");
	CHECK(projectFromJson(good).automation.size() == 2);

	// Each change makes the file one that the commands couldn't have made.
	const auto refused = [&good](const std::function<void(Json&)>& change)
	{
		Json bad = good;
		change(bad);
		CHECK_THROWS_AS(projectFromJson(bad), std::invalid_argument);
	};
	const double nan = std::numeric_limits<double>::quiet_NaN();
	const double infinity = std::numeric_limits<double>::infinity();
	refused([](Json& p) { p["automation"][0]["points"][0]["curve"] = -200.0; }); // exp() would overflow
	refused([nan](Json& p) { p["automation"][0]["points"][0]["curve"] = nan; });
	refused([nan](Json& p) { p["automation"][0]["points"][0]["value"] = nan; });
	refused([infinity](Json& p) { p["automation"][0]["points"][0]["value"] = -infinity; });
	refused([](Json& p) { p["automation"][0]["points"][0]["position"] = -1; });
	refused([](Json& p) { p["automation"][0]["points"][0]["shape"] = "wobble"; });
	refused([](Json& p) { p["automation"][1]["points"][0]["value"] = 1.5; });
	refused([](Json& p) { p["automation"][0]["track"] = 9999; });
	refused([](Json& p) { p["automation"][0]["target"]["type"] = "brightness"; });
	refused([](Json& p) { p["automation"][1]["target"]["number"] = 300; });
	refused([](Json& p) { p["automation"][1]["target"]["channel"] = 16; });
	refused([nan](Json& p) { p["channels"][0]["volume"] = nan; });
	refused([nan](Json& p) { p["channels"][0]["pan"] = nan; });

	// Levels beyond the faders' range come to its end instead (#2956).
	Json loud = good;
	loud["automation"][0]["points"][0]["value"] = 7.0;
	loud["channels"][0]["volume"] = -1000.0;
	std::vector<std::string> warnings;
	const Json limited = toJson(projectFromJson(loud, &warnings));
	CHECK(limited.at("automation")[0].at("points")[0].at("value") == 6.0);
	CHECK(limited.at("channels")[0].at("volume") == -144.0);
	CHECK(warnings.size() == 2);

	// A lane whose track lacks the target is left out alone, with a warning (#2954): a MIDI track has no volume, nor an
	// audio track controllers.
	for (const auto& [lane, track] : {std::pair{0, midi}, std::pair{1, audio}})
	{
		Json bad = good;
		bad["automation"][lane]["track"] = track;
		std::vector<std::string> dropped;
		CHECK(projectFromJson(bad, &dropped).automation.size() == 1);
		REQUIRE(dropped.size() == 1);
		CHECK(dropped[0].find("was dropped") != std::string::npos);
	}
}

namespace
{
	Json insertPlugin(Client& client, ObjectId channel, const char* plugin)
	{
		return run(client, "plugin.insert", {{"channel", channel}, {"plugin", plugin}}).at("slot").at("id");
	}

	Json pluginTarget(const Json& slot, uint32_t parameter)
	{
		return {{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}};
	}

	std::vector<ObjectId> laneIds(Client& client)
	{
		std::vector<ObjectId> ids;
		const Json lanes = run(client, "automationLane.list").at("lanes");
		for (const Json& lane : lanes)
			ids.push_back(lane.at("id").get<ObjectId>());
		return ids;
	}
}

TEST_CASE("the automation player sends plugin parameters to their slots, and new plugins get every value", "[unit]")
{
	using Kind = PlayedLane::Kind;
	using Type = graph::ProcessEvent::Type;
	AutomationPlayer player;
	auto automation = std::make_unique<ChannelAutomation>();
	automation->lanes.push_back({{AutomationTargetType::Plugin, 3, 0, 0, 77}, Kind::Plugin, 3, 0.5, 0.0, 1.0,
		{{0, 0.0, AutomationShape::Step, 0.0}, {100, 1.0, AutomationShape::Step, 0.0}}});
	player.setAutomation(std::move(automation));

	graph::EventBuffer source(graph::g_maxEventsPerBlock);
	graph::EventBuffer fader(graph::g_maxEventsPerBlock);
	graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
	const int instrument = 0;
	const int plugin = 0;
	const int newPlugin = 0;
	const std::vector<ObjectId> slots{11, 12, 77};
	const graph::TransportSegment first{0, 200, 0};
	player.play({true, 0, &first, 1}, {&instrument, nullptr, nullptr, &plugin}, slots, source, fader, plugins);
	CHECK(source.empty());
	CHECK(fader.empty());
	// The value at the start, then the step at its sample, both keyed by the slot's index.
	REQUIRE(plugins.size() == 2);
	for (const graph::ProcessEvent& event : plugins)
	{
		CHECK(event.type == Type::Parameter);
		CHECK(event.parameter == 3);
		CHECK(event.key == 2);
	}
	CHECK(plugins[0].offset == 0);
	CHECK(plugins[0].parameterValue == 0.0);
	CHECK(plugins[1].offset == 100);
	CHECK(plugins[1].parameterValue == 1.0);

	plugins.clear();
	const graph::TransportSegment second{0, 64, 200};
	player.play({true, 200, &second, 1}, {&instrument, nullptr, nullptr, &plugin}, slots, source, fader, plugins);
	CHECK(plugins.empty());

	// The slot's plugin is made again (e.g. activated anew): it gets the value at once.
	const graph::TransportSegment third{0, 64, 264};
	player.play({true, 264, &third, 1}, {&instrument, nullptr, nullptr, &newPlugin}, slots, source, fader, plugins);
	REQUIRE(plugins.size() == 1);
	CHECK(plugins[0].offset == 0);
	CHECK(plugins[0].parameterValue == 1.0);
}

namespace
{
	// A plugin that keeps the values of parameter 0 that it gets.
	class ParameterRecorder : public graph::Processor
	{
	public:
		void process(const graph::ProcessContext& context) noexcept override
		{
			for (const graph::ProcessEvent& event : context.eventsIn)
				if (event.type == graph::ProcessEvent::Type::Parameter && event.parameter == 0)
					values.push_back(event.parameterValue);
		}

		std::vector<double> values;
	};
}

TEST_CASE("plugin automation reaches the slots by their ids while a program for another chain still plays", "[unit]")
{
	// A plugin C was inserted above A and B: the automation for [C, A, B] arrives before the program, whose strips
	// are still those for [A, B].
	const ObjectId a = 1;
	const ObjectId b = 2;
	const ObjectId c = 3;
	RenderChannel channel;
	for (const auto& [id, gain] : {std::pair{c, 3.0}, std::pair{a, -6.0}, std::pair{b, -12.0}})
	{
		RenderSlot slot;
		slot.id = id;
		slot.plugin = "builtin:gainPan";
		slot.parameters[0] = gain;
		channel.slots.push_back(slot);
	}
	auto state = std::make_shared<ChannelState>();
	state->automation.setAutomation(channelAutomation(channel, 6.0));

	auto pluginA = std::make_shared<ParameterRecorder>();
	auto pluginB = std::make_shared<ParameterRecorder>();
	ChannelStrip source(
		state, nullptr, {}, std::nullopt, false, StripPart::Source, {}, {pluginA.get(), pluginB.get()}, {a, b});
	SlotStrip slotA(state, pluginA, 0);
	SlotStrip slotB(state, pluginB, 1);
	for (graph::Processor* processor : std::initializer_list<graph::Processor*>{&source, &slotA, &slotB})
		processor->prepareFor(48000.0, 64);
	const graph::EventBuffer in(graph::g_maxEventsPerBlock);
	graph::EventBuffer out(graph::g_maxEventsPerBlock);
	const graph::TransportSegment segment{0, 64, 0};
	const graph::TransportBlock transport{true, 0, &segment, 1};
	for (graph::Processor* processor : std::initializer_list<graph::Processor*>{&source, &slotA, &slotB})
		processor->process({nullptr, 0, 64, in, out, transport});

	// Each plugin gets its own value, none of C's or the other one's.
	CHECK(pluginA->values == std::vector<double>{-6.0});
	CHECK(pluginB->values == std::vector<double>{-12.0});
}

TEST_CASE("plugin parameters in slots have automation lanes that go with the plugin", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId track = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
	const ObjectId other = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
	const ObjectId channel = channelOf(client, track);
	const Json gain = insertPlugin(client, channel, "builtin:gainPan");
	const Json eq = insertPlugin(client, channel, "builtin:eq");
	const Json elsewhere = insertPlugin(client, channelOf(client, other), "builtin:gainPan");

	const Json added = run(client, "automationLane.add", {{"track", track}, {"target", pluginTarget(gain, 0)}});
	CHECK(added.at("lane").at("target") == pluginTarget(gain, 0));
	const ObjectId lane = idOf(added, "lane");
	CHECK_THAT(reject(client, "automationLane.add", {{"track", track}, {"target", pluginTarget(elsewhere, 0)}}),
		ContainsSubstring("has no plugin slot"));
	CHECK_THAT(reject(client, "automationLane.add", {{"track", track}, {"target", pluginTarget(gain, 99)}}),
		ContainsSubstring("has no parameter 99"));
	CHECK_THAT(
		reject(client, "automationLane.add", {{"track", track}, {"target", {{"type", "plugin"}, {"parameter", 0}}}}),
		ContainsSubstring("target.slot"));
	CHECK_THAT(
		reject(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", -100.0}}}}}),
		ContainsSubstring("from -96 to 12"));
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "curve"}, {"curve", 0.5}}}}});

	// A stepped parameter has a step curve with whole values (reference manual p. 870).
	Json stepped;
	const Json parameters = run(client, "parameter.list", {{"channel", channel}}).at("parameters");
	for (const Json& parameter : parameters)
		if (stepped.is_null() && parameter.at("target").value("slot", Json()) == eq &&
			parameter.at("stepped") == true && parameter.at("maximum").get<double>() >= 1.0)
			stepped = parameter;
	REQUIRE(!stepped.is_null());
	const ObjectId steps =
		idOf(run(client, "automationLane.add", {{"track", track}, {"target", stepped.at("target")}}), "lane");
	const Json point =
		run(client, "automationPoint.add", {{"lane", steps}, {"points", {{{"position", 0}, {"value", 0.75}}}}})
			.at("points")
			.at(0);
	CHECK(point.at("shape") == "step");
	CHECK(point.at("value") == 1.0);
	const Json changed = run(client, "automationPoint.set",
		{{"lane", steps}, {"points", {{{"id", point.at("id")}, {"value", 0.25}, {"shape", "linear"}}}}})
							 .at("points")
							 .at(0);
	CHECK(changed.at("shape") == "step");
	CHECK(changed.at("value") == 0.0);

	// The lanes are saved and loaded with the project.
	const Project loaded = projectFromJson(run(client, "project.get"));
	CHECK(loaded.automation.at(lane).target.slot == gain.get<ObjectId>());

	// A copy of the track automates the copies of its plugins.
	const ObjectId copy = idOf(run(client, "track.duplicate", {{"track", track}}), "track");
	const Json copySlots = run(client, "plugin.list", {{"channel", channelOf(client, copy)}}).at("slots");
	const Json copyLanes = run(client, "automationLane.list", {{"track", copy}}).at("lanes");
	REQUIRE(copyLanes.size() == 2);
	CHECK(copyLanes.at(0).at("target") == pluginTarget(copySlots.at(0).at("id"), 0));
	CHECK(copyLanes.at(0).at("points").size() == 1);

	// Moving the plugin to another slot of the channel keeps its automation; to another channel, or removing it,
	// takes it away, as one undo step each.
	run(client, "plugin.move", {{"slot", gain}, {"index", 1}});
	CHECK(run(client, "automationLane.list", {{"track", track}}).at("lanes").size() == 2);
	const std::vector<ObjectId> before = laneIds(client);
	run(client, "plugin.move", {{"slot", gain}, {"channel", channelOf(client, other)}, {"index", 0}});
	CHECK(run(client, "automationLane.list", {{"track", track}}).at("lanes").size() == 1);
	run(client, "history.undo");
	CHECK(laneIds(client) == before);
	run(client, "plugin.remove", {{"slot", gain}});
	CHECK(run(client, "automationLane.list", {{"track", track}}).at("lanes").size() == 1);
	run(client, "history.undo");
	CHECK(laneIds(client) == before);
}

TEST_CASE("a plugin change marked DontRecord updates the document's value without writing automation", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	const ObjectId track = idOf(run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}), "track");
	const ObjectId channel = channelOf(client, track);
	const Json slot = insertPlugin(client, channel, "builtin:eq");
	gnubase::test::waitForPlugin(client, slot);
	constexpr uint32_t reported = 1234;
	run(client, "plugin.parameters",
		{{"slots",
			{{{"slot", slot},
				{"parameters",
					{{{"id", reported}, {"name", "Reported"}, {"module", ""}, {"unit", ""}, {"minimum", 0.0},
						{"maximum", 1.0}, {"default", 0.0}, {"stepCount", 0}, {"stepped", false}, {"automatable", true},
						{"hidden", false}, {"readOnly", false}, {"value", 0.25}}}}}}}});
	const Json target = pluginTarget(slot, reported);
	const ObjectId lane =
		idOf(run(client, "automationLane.add", {{"track", track}, {"target", target}, {"write", true}}), "lane");
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.25}, {"shape", "step"}}}}});
	run(client, "transport.play");
	const auto points = [&]
	{ return run(client, "automationLane.list", {{"track", track}}).at("lanes").at(0).at("points"); };
	const auto value = [&]
	{
		return run(client, "parameter.get", {{"channel", channel}, {"target", target}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	// A change the plugin marked DontRecord, e.g. a mapped controller or a value its processor reported: the
	// document's value follows the plugin, but no point is written.
	run(client, "automation.pluginChanges",
		{{"slot", slot}, {"parameter", reported},
			{"changes",
				{{{"kind", "value"}, {"value", 0.75}, {"position", 50}, {"playing", true}, {"record", false},
					{"locates", 0}}}}});
	CHECK(value() == 0.75);
	REQUIRE(points().size() == 1);
	CHECK(points().at(0).at("value") == 0.25);
	// A change the plugin made in its editor writes its point.
	run(client, "automation.pluginChanges",
		{{"slot", slot}, {"parameter", reported},
			{"changes", {{{"kind", "value"}, {"value", 0.5}, {"position", 100}, {"playing", true}, {"locates", 0}}}}});
	CHECK(value() == 0.5);
	const Json written = points();
	REQUIRE(written.size() == 2);
	CHECK(written.at(1).at("position") == 100);
	CHECK(written.at(1).at("value") == 0.5);
}

TEST_CASE("plugin parameter automation plays sample-accurately in its slot", "[integration]")
{
	const int blockSize = GENERATE(64, 100);
	INFO("block size " << blockSize);
	Mixer mixer(blockSize);
	const Json slot = insertPlugin(mixer.client, mixer.channel, "builtin:gainPan");
	gnubase::test::waitForPlugin(mixer.client, slot);
	const ObjectId lane = idOf(
		run(mixer.client, "automationLane.add", {{"track", mixer.track}, {"target", pluginTarget(slot, 0)}}), "lane");
	// Steps at their samples; a ramp as the value of every 64th frame from its start, since gainPan doesn't glide.
	mixer.add(lane, {{1000, -12.0, "step"}, {2000, -12.0, "linear"}, {3000, 0.0, "step"}, {3500, -6.0, "step"}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 4000}});
	// Without reading, the plugin returns to its static value.
	run(mixer.client, "automationLane.set", {{"lane", lane}, {"read", false}});
	run(mixer.client, "audio.render", {{"frames", 500}});

	const auto expected = [](int64_t position)
	{
		if (position >= 4000)
			return 1.0;
		double decibels = -12.0;
		if (position >= 3500)
		{
			decibels = -6.0;
		}
		else if (position >= 3000)
		{
			decibels = 0.0;
		}
		else if (position >= 2000)
		{
			const int64_t sinceRamp = (position - 2000) / 64 * 64;
			decibels = -12.0 + (12.0 * static_cast<double>(sinceRamp) / 1000.0);
		}
		return gain(decibels);
	};
	Mixer reference(64);
	run(reference.client, "audio.render", {{"frames", 4500}});
	const std::vector<float> input = reference.capture(0, 4500);
	size_t wrong = 0;
	size_t first = 0;
	for (int channel = 0; channel < 2; ++channel)
	{
		const std::vector<float> output = mixer.capture(channel, 4500);
		for (size_t i = 0; i < output.size(); ++i)
			if (std::abs(output[i] - (input[i] * expected(static_cast<int64_t>(i)))) > 1e-6 && wrong++ == 0)
				first = i;
	}
	INFO(wrong << " wrong samples, the first at frame " << first);
	CHECK(wrong == 0);
}

TEST_CASE("mute automation is a step curve that mutes from its sample and overrides the mute button", "[integration]")
{
	const int blockSize = GENERATE(64, 100);
	INFO("block size " << blockSize);
	Mixer mixer(blockSize);
	CHECK_THAT(reject(mixer.client, "automationLane.add",
				   {{"track", idOf(run(mixer.client, "track.add", {{"type", "vca"}}), "track")},
					   {"target", {{"type", "mute"}}}}),
		ContainsSubstring("VCA"));
	run(mixer.client, "channel.set", {{"channel", mixer.channel}, {"mute", true}});
	const ObjectId lane = mixer.lane({{"type", "mute"}});
	const Json points = run(mixer.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}}, {{"position", ticks(1000)}, {"value", 0.6}},
					{{"position", ticks(3000)}, {"value", 0.0}, {"shape", "linear"}}}}})
							.at("points");
	for (const Json& point : points)
		CHECK(point.at("shape") == "step");
	CHECK(points.at(1).at("value") == 1.0);
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 4000}});
	// Without reading, the mute button mutes again.
	run(mixer.client, "automationLane.set", {{"lane", lane}, {"read", false}});
	run(mixer.client, "audio.render", {{"frames", 1000}});

	// Mute glides over 5 ms (240 frames) from the point's sample on, so it doesn't click.
	const auto audible = [](int64_t position)
	{
		if (position < 1000)
			return 1.0;
		if (position < 3000)
			return std::max(0.0, 1.0 - (static_cast<double>(position - 1000) / 240.0));
		return std::min(1.0, static_cast<double>(position - 3000) / 240.0);
	};
	Mixer reference(64);
	run(reference.client, "audio.render", {{"frames", 5000}});
	const std::vector<float> input = reference.capture(0, 5000);
	size_t wrong = 0;
	size_t first = 0;
	for (int channel = 0; channel < 2; ++channel)
	{
		const std::vector<float> output = mixer.capture(channel, 5000);
		for (size_t i = 0; i < 4000; ++i)
			if (std::abs(output[i] - (input[i] * audible(static_cast<int64_t>(i)))) > 1e-6 && wrong++ == 0)
				first = i;
		CHECK(std::all_of(output.begin() + 4500, output.end(), [](float sample) { return sample == 0.0f; }));
	}
	INFO(wrong << " wrong samples, the first at frame " << first);
	CHECK(wrong == 0);
}

TEST_CASE("virgin territory is a project setting, and terminators end curves, with undo", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId track = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
	const ObjectId lane =
		idOf(run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}}), "lane");
	const Json points = run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", -6.0}, {"terminator", true}}, {{"position", 960}, {"value", 0.0}}}}})
							.at("points");
	CHECK(points[0].at("terminator") == true);
	CHECK(!points[1].contains("terminator")); // only on terminators
	const auto first = points[0].at("id").get<ObjectId>();
	const auto terminatorOf = [&]()
	{ return run(client, "automationLane.list").at("lanes")[0].at("points")[0].value("terminator", false); };
	run(client, "automationPoint.set", {{"lane", lane}, {"points", {{{"id", first}, {"terminator", false}}}}});
	CHECK(!terminatorOf());
	run(client, "history.undo");
	CHECK(terminatorOf());

	CHECK(run(client, "automation.get") == expectedSettings(false, false));
	const size_t steps = run(client, "history.get").at("steps").size();
	CHECK(run(client, "automation.set", {{"virginTerritory", true}}) == expectedSettings(false, true));
	CHECK(run(client, "history.get").at("steps").size() == steps); // a setting, not an undo step
	run(client, "history.undo");                                   // the points' addition
	CHECK(run(client, "automation.get").at("virginTerritory") == true);
	run(client, "history.redo");

	// Saved with the project, with the terminators; a new project starts with initial values.
	const Project saved = projectFromJson(run(client, "project.get"));
	CHECK(saved.virginTerritory);
	CHECK(saved.automation.at(lane).points.at(first).terminator);
	CHECK(toJson(saved).at("virginTerritory") == true);
	run(client, "project.new");
	CHECK(run(client, "automation.get").at("virginTerritory") == false);
}

TEST_CASE("only virgin territory changes the project, and a failed transaction takes the settings back", "[unit]")
{
	Engine engine;
	Client client(engine);
	const auto revision = [&client]() { return run(client, "project.revision"); };
	const Json start = revision();
	CHECK(start.at("modified") == false);

	// followsEvents is a user setting: the project stays as it is, also when virginTerritory is given unchanged.
	run(client, "automation.set", {{"followsEvents", true}});
	run(client, "automation.set", {{"followsEvents", false}, {"virginTerritory", false}});
	CHECK(revision() == start);

	// virginTerritory is the project's.
	run(client, "automation.set", {{"virginTerritory", true}});
	const Json changed = revision();
	CHECK(changed.at("revision").get<uint64_t>() > start.at("revision").get<uint64_t>());
	CHECK(changed.at("modified") == true);

	// A transaction that fails leaves both settings as they were.
	const std::string error = reject(client, "history.transaction",
		{{"description", "Settings"},
			{"commands",
				{{{"command", "automation.set"}, {"parameters", {{"followsEvents", true}, {"virginTerritory", false}}}},
					{{"command", "track.remove"}, {"parameters", {{"track", 12345}}}}}}});
	CHECK_THAT(error, ContainsSubstring("commands[1]"));
	CHECK(run(client, "automation.get") == expectedSettings(false, true));
	CHECK(revision() == changed);

	// One that succeeds keeps them.
	run(client, "history.transaction",
		{{"description", "Settings"},
			{"commands",
				{{{"command", "automation.set"},
					{"parameters", {{"followsEvents", true}, {"virginTerritory", false}}}}}}});
	CHECK(run(client, "automation.get") == expectedSettings(true, false));
	run(client, "automation.set", {{"followsEvents", false}});
}

TEST_CASE("in virgin territory and after terminators a lane plays its static value", "[unit]")
{
	using gnubase::time::TimeBase;
	Project project = newProject();
	const ObjectId track = project.newId();
	const ObjectId channel = project.newId();
	project.trackById[track] = {track, TrackType::Audio, "Audio", "", TimeBase::Linear, 0, channel, {}, {}, {}};
	project.tracks.push_back(track);
	project.channels[channel] = {channel, track, ChannelFormat::Stereo, 0, 0, {}, -20.0, 0.0};
	project.channels[channel].mute = true;
	const auto lane = [&](AutomationTargetType type, std::initializer_list<AutomationPoint> points)
	{
		AutomationLane added;
		added.id = project.newId();
		added.track = track;
		added.target.type = type;
		for (AutomationPoint point : points)
		{
			point.id = project.newId();
			added.points[point.id] = point;
		}
		project.automation[added.id] = added;
	};
	const auto at = [](int64_t samples) { return gnubase::time::Position{TimeBase::Linear, samples}; };
	lane(AutomationTargetType::Volume,
		{{0, at(1000), -6.0, AutomationShape::Linear, 0.0}, {0, at(2000), -12.0, AutomationShape::Linear, 0.0, true},
			{0, at(3000), 0.0, AutomationShape::Linear, 0.0}, {0, at(4000), -6.0, AutomationShape::Linear, 0.0}});
	lane(AutomationTargetType::Mute,
		{{0, at(1000), 0.0, AutomationShape::Step, 0.0}, {0, at(2000), 0.0, AutomationShape::Step, 0.0}});
	// A lane whose points all sit at one position (#717).
	lane(AutomationTargetType::Pan,
		{{0, at(5000), -0.5, AutomationShape::Linear, 0.0}, {0, at(5000), 0.5, AutomationShape::Linear, 0.0}});
	const auto valueAt = [&](AutomationTargetType type, int64_t position)
	{
		const std::unique_ptr<ChannelAutomation> automation =
			channelAutomation(compile(project, 1)->channels.at(0), 6.0);
		for (const PlayedLane& played : automation->lanes)
			if (played.target.type == type)
				return automationValue(played.points, position);
		FAIL("no lane");
		return 0.0;
	};
	const auto near = [](double a, double b) { return std::abs(a - b) < 1e-12; };

	SECTION("initial value")
	{
		// The curve covers the whole timeline, but for the gap after the terminator.
		CHECK(near(valueAt(AutomationTargetType::Volume, 0), gain(-6.0)));
		CHECK(near(valueAt(AutomationTargetType::Volume, 1500), (gain(-6.0) + gain(-12.0)) / 2.0));
		CHECK(near(valueAt(AutomationTargetType::Volume, 2000), gain(-20.0)));
		CHECK(near(valueAt(AutomationTargetType::Volume, 2999), gain(-20.0)));
		CHECK(near(valueAt(AutomationTargetType::Volume, 3000), gain(0.0)));
		CHECK(near(valueAt(AutomationTargetType::Volume, 9000), gain(-6.0)));
		CHECK(valueAt(AutomationTargetType::Mute, 0) == 0.0);
		CHECK(valueAt(AutomationTargetType::Mute, 9000) == 0.0);
		CHECK(valueAt(AutomationTargetType::Pan, 0) == -0.5);
		CHECK(valueAt(AutomationTargetType::Pan, 5000) == 0.5);
	}
	SECTION("virgin territory")
	{
		project.virginTerritory = true;
		// Before the first point and after the last one too; a mute lane's gaps have the mute button.
		CHECK(near(valueAt(AutomationTargetType::Volume, 0), gain(-20.0)));
		CHECK(near(valueAt(AutomationTargetType::Volume, 999), gain(-20.0)));
		CHECK(near(valueAt(AutomationTargetType::Volume, 1000), gain(-6.0)));
		CHECK(near(valueAt(AutomationTargetType::Volume, 2500), gain(-20.0)));
		CHECK(near(valueAt(AutomationTargetType::Volume, 3500), (gain(0.0) + gain(-6.0)) / 2.0));
		CHECK(near(valueAt(AutomationTargetType::Volume, 4000), gain(-20.0)));
		CHECK(near(valueAt(AutomationTargetType::Volume, 9000), gain(-20.0)));
		CHECK(valueAt(AutomationTargetType::Mute, 500) == 1.0);
		CHECK(valueAt(AutomationTargetType::Mute, 1500) == 0.0);
		CHECK(valueAt(AutomationTargetType::Mute, 2500) == 1.0);
		// Points at one position have no curve between them and the gaps around them: they never play, and the
		// parameter keeps its static value there too.
		project.channels[channel].pan = 0.25;
		for (const int64_t position : {0, 4999, 5000, 9000})
			CHECK(valueAt(AutomationTargetType::Pan, position) == 0.25);
	}
	SECTION("MIDI lanes' gaps")
	{
		// A controller lane without a static value of the channel sends nothing in its gaps, like a lane that doesn't
		// read: here before 100, from the terminator at 300 up to 400 and after 500. After a gap its value is sent
		// even where it is the gap point's.
		using Type = graph::ProcessEvent::Type;
		const auto gap = [](int64_t position)
		{ return RenderAutomationPoint{position, 0.0, AutomationShape::Step, 0.0, true}; };
		RenderChannel midi;
		midi.type = TrackType::Midi;
		midi.format = ChannelFormat::None;
		midi.automation = {{{AutomationTargetType::Controller, 0, 11, 0, 0},
			{gap(100), {100, 0.5, AutomationShape::Linear, 0.0}, {300, 1.0, AutomationShape::Step, 0.0}, gap(300),
				{400, 0.0, AutomationShape::Step, 0.0}, {500, 0.0, AutomationShape::Step, 0.0}, gap(500)}}};
		AutomationPlayer player;
		player.setAutomation(channelAutomation(midi, 6.0));
		std::vector<int64_t> sent;
		for (const PlayedEvent& event : playInBlocks(player, 1000, 1000))
		{
			CHECK(event.type == Type::Controller);
			sent.push_back(event.position);
		}
		CHECK(sent == std::vector<int64_t>{100, 164, 228, 292, 300, 400});

		// A first point of 0 after virgin territory, e.g. the sustain pedal up, is sent too.
		RenderChannel pedal = midi;
		pedal.automation[0].points = {gap(100), {100, 0.0, AutomationShape::Step, 0.0}};
		AutomationPlayer pedalPlayer;
		pedalPlayer.setAutomation(channelAutomation(pedal, 6.0));
		const std::vector<PlayedEvent> pedalEvents = playInBlocks(pedalPlayer, 1000, 1000);
		REQUIRE(pedalEvents.size() == 1);
		CHECK(pedalEvents[0].position == 100);
		CHECK(pedalEvents[0].value == 0);

		// A lone point between two gaps, as compile() makes it of a single point with virgin territory, is sent once,
		// like a terminator's value, and nothing after it.
		RenderChannel lone = midi;
		lone.automation[0].points = {gap(100), {100, 1.0, AutomationShape::Step, 0.0}, gap(100)};
		AutomationPlayer lonePlayer;
		lonePlayer.setAutomation(channelAutomation(lone, 6.0));
		const std::vector<PlayedEvent> loneEvents = playInBlocks(lonePlayer, 1000, 1000);
		REQUIRE(loneEvents.size() == 1);
		CHECK(loneEvents[0].position == 100);
		CHECK(loneEvents[0].value > 0.0);

		// Nor at a locate into a gap, or stopped in one.
		graph::EventBuffer source(graph::g_maxEventsPerBlock);
		graph::EventBuffer fader(graph::g_maxEventsPerBlock);
		graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
		const graph::TransportSegment intoGap{0, 50, 320};
		player.play({true, 320, &intoGap, 1}, {}, {}, source, fader, plugins);
		CHECK(source.empty());
		for (const int64_t position : {50, 350, 600})
		{
			player.play({false, position, nullptr, 0}, {}, {}, source, fader, plugins);
			CHECK(source.empty());
		}
		player.play({false, 450, nullptr, 0}, {}, {}, source, fader, plugins);
		REQUIRE(source.size() == 1);
		CHECK(source[0].value == 0);
	}
}

TEST_CASE("volume automation plays its static value in virgin territory and gaps", "[integration]")
{
	const int blockSize = GENERATE(64, 100);
	const bool virgin = GENERATE(false, true);
	INFO("block size " << blockSize << (virgin ? ", virgin territory" : ", initial value"));
	Mixer mixer(blockSize);
	run(mixer.client, "channel.set", {{"channel", mixer.channel}, {"volume", -20.0}});
	run(mixer.client, "automation.set", {{"virginTerritory", virgin}});
	const ObjectId lane = mixer.lane({{"type", "volume"}});
	run(mixer.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", ticks(1000)}, {"value", -6.0}},
					{{"position", ticks(2000)}, {"value", -12.0}, {"terminator", true}},
					{{"position", ticks(3000)}, {"value", 0.0}}, {{"position", ticks(4000)}, {"value", -6.0}}}}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 5000}});
	// The static value, -20 dB, from the terminator to the next point, and in virgin territory before the first point
	// and after the last one.
	std::vector<TestPoint> expected = {{1000, -6.0}, {2000, -12.0}, {2000, -20.0, "step"}, {3000, 0.0}, {4000, -6.0}};
	if (virgin)
	{
		expected.insert(expected.begin(), {1000, -20.0, "step"});
		expected.push_back({4000, -20.0, "step"});
	}
	checkGains(mixer, expected, positions(0, 5000));
}

namespace
{
	// The lane of a track with a target of this type: its id, its points as (position, value) pairs in the order
	// they play and which of them are terminators, by index; 0 and none if the track has no such lane.
	struct LanePoints
	{
		ObjectId id = 0;
		std::vector<std::pair<int64_t, double>> points;
		std::vector<size_t> terminators;
	};

	LanePoints lanePoints(Client& client, ObjectId track, const std::string& type)
	{
		LanePoints found;
		const Json lanes = run(client, "automationLane.list", {{"track", track}}).at("lanes");
		for (const Json& lane : lanes)
			if (lane.at("target").at("type") == type)
			{
				found.id = lane.at("id").get<ObjectId>();
				for (const Json& point : lane.at("points"))
				{
					if (point.value("terminator", false))
						found.terminators.push_back(found.points.size());
					found.points.emplace_back(point.at("position").get<int64_t>(), point.at("value").get<double>());
				}
			}
		return found;
	}

	std::vector<ObjectId> sortedIds(const Json& ids)
	{
		auto sorted = ids.get<std::vector<ObjectId>>();
		std::sort(sorted.begin(), sorted.end());
		return sorted;
	}
}

TEST_CASE("instrument automation pastes onto the same rack return and another return", "[unit]")
{
	const char* sourceType = GENERATE("rackInstrument", "instrument");
	Engine engine;
	Client client(engine);
	const auto add = [&](const char* type)
	{
		return idOf(
			run(client, "track.add", {{"type", type}, {"instrument", "testSynth"}, {"timeBase", "linear"}}), "track");
	};
	const ObjectId source = add(sourceType);
	const ObjectId other = add("rackInstrument");
	const ObjectId lane = idOf(
		run(client, "automationLane.add", {{"track", source}, {"target", {{"type", "instrument"}, {"parameter", 0}}}}),
		"lane");
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.2}}, {{"position", 24000}, {"value", 0.8}}}}});
	REQUIRE(run(client, "automation.copy", {{"lanes", {lane}}, {"start", 0}, {"end", 48000}}).at("lanes") == 1);
	const Json before = run(client, "project.get");
	CHECK(run(client, "automation.paste", {{"tracks", {source}}, {"start", 96000}, {"end", 144000}}).at("lanes") ==
		Json{lane});
	const LanePoints same = lanePoints(client, source, "instrument");
	CHECK(std::count(same.points.begin(), same.points.end(), std::pair<int64_t, double>{96000, 0.2}) == 1);
	CHECK(std::count(same.points.begin(), same.points.end(), std::pair<int64_t, double>{120000, 0.8}) == 1);
	const Json pasted = run(client, "automation.paste", {{"tracks", {other}}, {"start", 96000}, {"end", 144000}});
	const LanePoints second = lanePoints(client, other, "instrument");
	CHECK(second.id != 0);
	CHECK(pasted.at("lanes") == Json{second.id});
	CHECK(std::count(second.points.begin(), second.points.end(), std::pair<int64_t, double>{96000, 0.2}) == 1);
	CHECK(std::count(second.points.begin(), second.points.end(), std::pair<int64_t, double>{120000, 0.8}) == 1);
	const Json after = run(client, "project.get");
	run(client, "history.undo", {{"steps", 2}});
	CHECK(run(client, "project.get") == before);
	run(client, "history.redo", {{"steps", 2}});
	CHECK(run(client, "project.get") == after);
}

TEST_CASE("automation.copy and automation.paste copy automation between tracks with other parameters", "[unit]")
{
	using Points = std::vector<std::pair<int64_t, double>>;
	Engine engine;
	Client client(engine);
	const auto addTrack = [&](const char* type)
	{
		const ObjectId track = idOf(run(client, "track.add", {{"type", type}}), "track");
		run(client, "track.set", {{"track", track}, {"timeBase", "linear"}}); // points in samples
		return track;
	};
	const auto addLane = [&](ObjectId track, const Json& target, const Json& points)
	{
		const ObjectId id = idOf(run(client, "automationLane.add", {{"track", track}, {"target", target}}), "lane");
		run(client, "automationPoint.add", {{"lane", id}, {"points", points}});
		return id;
	};
	// The source tracks: an audio track with Gain and pan and Gate in its slots, and an instrument track.
	const ObjectId audio = addTrack("audio");
	const Json gainPan = insertPlugin(client, channelOf(client, audio), "builtin:gainPan");
	const Json gate = insertPlugin(client, channelOf(client, audio), "builtin:gate");
	const ObjectId volume = addLane(audio, {{"type", "volume"}},
		{{{"position", 0}, {"value", -6.0}}, {{"position", 48000}, {"value", 0.0}},
			{{"position", 96000}, {"value", -12.0}, {"shape", "step"}}});
	const ObjectId pan =
		addLane(audio, {{"type", "pan"}}, {{{"position", 0}, {"value", -1.0}}, {{"position", 96000}, {"value", 1.0}}});
	addLane(audio, pluginTarget(gainPan, 0), {{{"position", 0}, {"value", -10.0}}});
	addLane(audio, pluginTarget(gate, 0), {{{"position", 0}, {"value", -40.0}}});
	const ObjectId instrument = addTrack("instrument");
	run(client, "channel.set", {{"channel", channelOf(client, instrument)}, {"instrument", "testSynth"}});
	addLane(instrument, {{"type", "volume"}}, {{{"position", 0}, {"value", -3.0}}});
	addLane(instrument, {{"type", "instrument"}, {"parameter", gnubase::engine::processors::TestSynth::Level}},
		{{{"position", 0}, {"value", 0.5}}});
	addLane(instrument, {{"type", "controller"}, {"number", 1}}, {{{"position", 0}, {"value", 0.25}}});
	// The target tracks: an audio track with Gain and pan and Delay, a MIDI track and another audio track.
	const ObjectId target = addTrack("audio");
	const Json targetGainPan = insertPlugin(client, channelOf(client, target), "builtin:gainPan");
	insertPlugin(client, channelOf(client, target), "builtin:delay");
	addLane(target, {{"type", "volume"}}, {{{"position", 0}, {"value", -20.0}, {"shape", "step"}}});
	const ObjectId midi = addTrack("midi");
	const ObjectId other = addTrack("audio");

	// Copy Automation of Selected Tracks (Locator Range): the automation between the locators.
	run(client, "transport.set", {{"left", 0}, {"right", 96000}});
	CHECK(run(client, "automation.copy", {{"tracks", {audio, instrument}}}) == Json{{"lanes", 7}});
	// Pasted onto the selected tracks in order, between the locators: the parameters each track has get it, and it
	// replaces the automation there. A plugin's lane needs the same plugin in the slot at the same place (reference
	// manual p. 878): Gain and pan's goes onto the target's, Gate's not onto Delay. The MIDI track takes the
	// instrument track's controller, but not its volume or its instrument's parameter.
	run(client, "transport.set", {{"left", 192000}, {"right", 288000}});
	const size_t steps = run(client, "history.get").at("steps").size();
	const Json before = run(client, "project.get");
	const Json pasted = run(client, "automation.paste", {{"tracks", {target, midi}}}).at("lanes");
	CHECK(pasted.size() == 4);
	CHECK(run(client, "history.get").at("steps").size() == steps + 1);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Paste Automation");
	const LanePoints targetVolume = lanePoints(client, target, "volume");
	CHECK(targetVolume.points ==
		Points{{0, -20.0}, {192000, -20.0}, {192000, -6.0}, {240000, 0.0}, {288000, -12.0}, {288000, -20.0}});
	// The target had no pan lane: the static value still plays before and after the paste, in gaps that terminators
	// start (reference manual p. 879).
	const LanePoints targetPan = lanePoints(client, target, "pan");
	CHECK(targetPan.points == Points{{0, -1.0}, {192000, -1.0}, {288000, 1.0}, {288000, 1.0}});
	CHECK(targetPan.terminators == std::vector<size_t>{0, 3});
	const Json targetLanes = run(client, "automationLane.list", {{"track", target}}).at("lanes");
	REQUIRE(targetLanes.size() == 3);
	CHECK(targetLanes[2].at("target") == pluginTarget(targetGainPan, 0));
	CHECK(targetLanes[2].at("points")[0].at("value") == -10.0);
	const Json midiLanes = run(client, "automationLane.list", {{"track", midi}}).at("lanes");
	REQUIRE(midiLanes.size() == 1);
	CHECK(midiLanes[0].at("target").at("type") == "controller");
	CHECK(midiLanes[0].at("target").at("number") == 1);
	CHECK(sortedIds(pasted) ==
		sortedIds(Json{
			targetVolume.id, lanePoints(client, target, "pan").id, targetLanes[2].at("id"), midiLanes[0].at("id")}));
	// One undo step.
	run(client, "history.undo");
	CHECK(run(client, "project.get") == before);
	run(client, "history.redo");

	// A shorter range shortens the copy, at the curve's value there; in a longer one its last value holds up to the
	// right locator (reference manual p. 879).
	// Pasted at the start, no gap is needed before it.
	run(client, "automation.paste", {{"tracks", {other}}, {"start", 0}, {"end", 48000}});
	CHECK(lanePoints(client, other, "volume").points == Points{{0, -6.0}, {48000, 0.0}, {48000, 0.0}});
	CHECK(lanePoints(client, other, "volume").terminators == std::vector<size_t>{2});
	CHECK(lanePoints(client, other, "pan").points == Points{{0, -1.0}, {48000, 0.0}, {48000, 0.0}});
	// Into the gap after it: the gap goes on after the paste.
	run(client, "automation.paste", {{"tracks", {other}}, {"start", 400000}, {"end", 600000}});
	const LanePoints otherVolumeLane = lanePoints(client, other, "volume");
	CHECK(otherVolumeLane.points ==
		Points{{0, -6.0}, {48000, 0.0}, {48000, 0.0}, {400000, -6.0}, {448000, 0.0}, {496000, -12.0}, {600000, -12.0},
			{600000, 0.0}});
	CHECK(otherVolumeLane.terminators == std::vector<size_t>{2, 7});

	// Copy Automation of Selected Parameters: one parameter onto the selected lanes of the same parameter.
	CHECK(run(client, "automation.copy", {{"lanes", {pan}}, {"start", 0}, {"end", 96000}}) == Json{{"lanes", 1}});
	const ObjectId otherPan = lanePoints(client, other, "pan").id;
	const ObjectId otherVolume = lanePoints(client, other, "volume").id;
	const Json onto =
		run(client, "automation.paste", {{"lanes", {otherPan, otherVolume}}, {"start", 96000}, {"end", 192000}});
	CHECK(onto.at("lanes") == Json{otherPan});
	const Points otherPanPoints = lanePoints(client, other, "pan").points;
	REQUIRE(otherPanPoints.size() >= 6);
	CHECK(Points(otherPanPoints.begin(), otherPanPoints.begin() + 6) ==
		Points{{0, -1.0}, {48000, 0.0}, {48000, 0.0}, {96000, -1.0}, {192000, 1.0}, {192000, 0.0}});
	// One copied track goes onto every selected track; a track without the parameter takes nothing.
	CHECK(run(client, "automation.paste", {{"tracks", {midi, target}}, {"start", 0}, {"end", 96000}}).at("lanes") ==
		Json{lanePoints(client, target, "pan").id});

	// Copy Automation of All Tracks, pasted onto all tracks: each lane onto its own track, here later.
	run(client, "automation.copy", {{"start", 0}, {"end", 96000}});
	run(client, "automation.paste", {{"start", 960000}, {"end", 1056000}});
	const LanePoints source = lanePoints(client, audio, "volume");
	CHECK(source.id == volume);
	CHECK(std::count(source.points.begin(), source.points.end(), std::pair<int64_t, double>{1008000, 0.0}) == 1);

	// Checks.
	Engine fresh;
	Client empty(fresh);
	CHECK_THAT(reject(empty, "automation.paste", Json::object()), ContainsSubstring("nothing to paste"));
	CHECK_THAT(
		reject(client, "automation.paste", {{"tracks", {target}}, {"lanes", {pan}}}), ContainsSubstring("not both"));
	CHECK_THAT(reject(client, "automation.paste", {{"start", 100}, {"end", 100}}), ContainsSubstring("empty"));
	CHECK_THAT(reject(client, "automation.copy", {{"lanes", {12345}}}), ContainsSubstring("no automation lane 12345"));
	CHECK_THAT(reject(client, "automation.paste", {{"tracks", {12345}}}), ContainsSubstring("no track 12345"));
}

TEST_CASE("automation.paste onto parameters of tracks adds a lane only where it pastes", "[unit]")
{
	// The track list's Paste Automation of Selected Parameters onto automation tracks without lanes (#2018).
	Engine engine;
	Client client(engine);
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
	const ObjectId lane =
		idOf(run(client, "automationLane.add", {{"track", audio}, {"target", {{"type", "volume"}}}}), "lane");
	run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}}}}});
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	const ObjectId other = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
	const ObjectId pan =
		idOf(run(client, "automationLane.add", {{"track", other}, {"target", {{"type", "pan"}}}}), "lane");
	run(client, "transport.set", {{"left", 0}, {"right", 48000}});
	REQUIRE(run(client, "automation.copy", {{"lanes", {lane}}}).at("lanes") == 1);

	// A parameter the copy doesn't have, or a track without it, takes nothing: no lane, no undo step.
	const Json before = run(client, "project.get");
	const Json history = run(client, "history.get");
	const Json nothing = run(client, "automation.paste",
		{{"targets",
			{{{"track", other}, {"target", {{"type", "mute"}}}},
				{{"track", midi}, {"target", {{"type", "volume"}}}}}}});
	CHECK(nothing.at("lanes").empty());
	CHECK(run(client, "project.get") == before);
	CHECK(run(client, "history.get") == history);

	// One the copy has gets its lane, with lanes beside it, in one undo step.
	const Json pasted = run(client, "automation.paste",
		{{"targets", {{{"track", other}, {"target", {{"type", "volume"}}}}}}, {"lanes", {pan}}, {"start", 96000},
			{"end", 144000}});
	const Json lanes = run(client, "automationLane.list", {{"track", other}}).at("lanes");
	REQUIRE(lanes.size() == 2);
	CHECK(lanes[1].at("target").at("type") == "volume");
	CHECK(!lanes[1].at("points").empty());
	CHECK(pasted.at("lanes") == Json::array({lanes[1].at("id")}));
	CHECK(run(client, "history.get").at("steps").size() == history.at("steps").size() + 1);
	run(client, "history.undo");
	CHECK(run(client, "project.get") == before);

	// A controller or pitch bend target without a channel is channel 0, as automationLane.add takes it.
	const ObjectId controller =
		idOf(run(client, "automationLane.add", {{"track", midi}, {"target", {{"type", "controller"}, {"number", 7}}}}),
			"lane");
	const ObjectId bend =
		idOf(run(client, "automationLane.add", {{"track", midi}, {"target", {{"type", "pitchBend"}, {"channel", 0}}}}),
			"lane");
	for (const ObjectId id : {controller, bend})
		run(client, "automationPoint.add", {{"lane", id}, {"points", {{{"position", 0}, {"value", 0.25}}}}});
	REQUIRE(run(client, "automation.copy", {{"lanes", {controller, bend}}}).at("lanes") == 2);
	const ObjectId midiOther = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	CHECK(run(client, "automation.paste",
			  {{"targets",
				  {{{"track", midiOther}, {"target", {{"type", "controller"}, {"number", 7}}}},
					  {{"track", midiOther}, {"target", {{"type", "pitchBend"}}}}}}})
			  .at("lanes")
			  .size() == 2);
	CHECK(run(client, "automationLane.list", {{"track", midiOther}}).at("lanes").size() == 2);

	// A misspelled target is refused, as automationLane.add refuses it.
	CHECK_THAT(
		reject(client, "automation.paste", {{"targets", {{{"track", midiOther}, {"target", {{"type", "cc"}}}}}}}),
		ContainsSubstring("must be one of"));
	CHECK_THAT(reject(client, "automation.paste",
				   {{"targets", {{{"track", midiOther}, {"target", {{"type", "controller"}, {"cc", 7}}}}}}}),
		ContainsSubstring("is not allowed"));

	CHECK_THAT(reject(client, "automation.paste", {{"tracks", {other}}, {"targets", Json::array()}}),
		ContainsSubstring("not both"));
	CHECK_THAT(
		reject(client, "automation.paste", {{"targets", {{{"track", 12345}, {"target", {{"type", "volume"}}}}}}}),
		ContainsSubstring("no track 12345"));
}

TEST_CASE("automation.copy keeps the given tracks without automation in their order, and says what it copied", "[unit]")
{
	Engine engine;
	Client client(engine);
	std::mutex mutex;
	std::vector<Json> copied;
	const Listener listener(engine,
		[&](const Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "automation.copied")
				copied.push_back(event.data);
		});
	std::vector<ObjectId> tracks;
	for (int i = 0; i < 4; ++i)
	{
		tracks.push_back(idOf(run(client, "track.add", {{"type", "audio"}}), "track"));
		run(client, "track.set", {{"track", tracks.back()}, {"timeBase", "linear"}});
	}
	const ObjectId lane =
		idOf(run(client, "automationLane.add", {{"track", tracks[1]}, {"target", {{"type", "volume"}}}}), "lane");
	run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}}}}});

	// The first selected track has no automation: the second's goes onto the second target, not onto both.
	CHECK(run(client, "automation.copy", {{"tracks", {tracks[0], tracks[1]}}, {"start", 0}, {"end", 48000}}) ==
		Json{{"lanes", 1}});
	run(client, "automation.paste", {{"tracks", {tracks[2], tracks[3]}}, {"start", 0}, {"end", 48000}});
	CHECK(lanePoints(client, tracks[2], "volume").points.empty());
	// The lane had no points: the static value plays again in the gap a terminator starts after the paste (reference
	// manual p. 879).
	const LanePoints pasted = lanePoints(client, tracks[3], "volume");
	REQUIRE(pasted.points.size() == 3);
	CHECK(pasted.points[0].first == 0);
	CHECK(pasted.points[1].first == 48000);
	CHECK(pasted.points[2].first == 48000);
	for (const auto& [at, value] : pasted.points)
		CHECK(std::abs(value + 6.0) < 1e-6);
	CHECK(pasted.terminators == std::vector<size_t>{2});

	// automation.copied says how many lanes the clipboard holds, also none.
	run(client, "automation.copy", {{"tracks", {tracks[0]}}, {"start", 0}, {"end", 48000}});
	const std::scoped_lock lock(mutex);
	CHECK(copied == std::vector<Json>{{{"lanes", 1}}, {{"lanes", 0}}});
}

TEST_CASE("automation.paste pastes VCA faders' volume, and a new project has nothing to paste", "[unit]")
{
	using Points = std::vector<std::pair<int64_t, double>>;
	Engine engine;
	Client client(engine);
	const auto addVca = [&]
	{
		const ObjectId track = idOf(run(client, "track.add", {{"type", "vca"}}), "track");
		run(client, "track.set", {{"track", track}, {"timeBase", "linear"}}); // points in samples
		return track;
	};
	const ObjectId vca = addVca();
	const ObjectId other = addVca();
	const ObjectId lane =
		idOf(run(client, "automationLane.add", {{"track", vca}, {"target", {{"type", "volume"}}}}), "lane");
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", -6.0}, {"shape", "step"}}, {{"position", 96000}, {"value", -12.0}}}}});

	// Copy Automation of All Tracks, pasted onto all tracks: the VCA fader's volume goes onto its own lane.
	run(client, "automation.copy", {{"start", 0}, {"end", 96000}});
	CHECK(run(client, "automation.paste", {{"start", 192000}, {"end", 288000}}).at("lanes") == Json{lane});
	CHECK(lanePoints(client, vca, "volume").points ==
		Points{{0, -6.0}, {96000, -12.0}, {192000, -12.0}, {192000, -6.0}, {288000, -12.0}, {288000, -12.0}});
	// And onto another VCA track, whose fader's static volume plays again after it.
	const Json pasted = run(client, "automation.paste", {{"tracks", {other}}, {"start", 0}, {"end", 96000}});
	const LanePoints otherVolume = lanePoints(client, other, "volume");
	CHECK(pasted.at("lanes") == Json{otherVolume.id});
	CHECK(otherVolume.points == Points{{0, -6.0}, {96000, -12.0}, {96000, -12.0}});
	CHECK(otherVolume.terminators == std::vector<size_t>{2});

	// The clipboard holds this project's track ids, which a new project hands out again.
	run(client, "automation.copy", {{"start", 0}, {"end", 96000}});
	run(client, "project.new");
	addVca();
	CHECK_THAT(reject(client, "automation.paste", Json::object()), ContainsSubstring("nothing to paste"));
}

TEST_CASE("pre gain automation is sample-accurate, and the static gain plays again with reading off", "[integration]")
{
	const int blockSize = GENERATE(64, 100);
	INFO("block size " << blockSize);
	Mixer mixer(blockSize);
	run(mixer.client, "channel.set", {{"channel", mixer.channel}, {"pre", {{"gain", 3.0}}}});
	const Json target = {{"type", "strip"}, {"parameter", 0}};
	const ObjectId lane = mixer.lane(target);
	// Like the fader's volume, the pre gain glides along ramps in a straight line of its linear gain.
	const std::vector<TestPoint> points = {
		{1000, -12.0, "step"}, {2000, -12.0, "linear"}, {3000, 6.0, "step"}, {3500, -6.0, "step"}};
	mixer.add(lane, points);
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 4000}});
	run(mixer.client, "automationLane.set", {{"lane", lane}, {"read", false}});
	run(mixer.client, "audio.render", {{"frames", 500}});

	Mixer reference(64);
	run(reference.client, "audio.render", {{"frames", 4500}});
	const std::vector<float> input = reference.capture(0, 4500);
	size_t wrong = 0;
	size_t first = 0;
	for (int channel = 0; channel < 2; ++channel)
	{
		const std::vector<float> output = mixer.capture(channel, 4500);
		for (size_t i = 0; i < output.size(); ++i)
		{
			const auto position = static_cast<int64_t>(i);
			const double expected = input[i] * (position < 4000 ? expectedGain(points, position) : gain(3.0));
			if (std::abs(output[i] - expected) > 1e-6 && wrong++ == 0)
				first = i;
		}
	}
	INFO(wrong << " wrong samples, the first at frame " << first);
	CHECK(wrong == 0);
}

TEST_CASE("a section switch's automation is a step curve that switches at its point's sample", "[integration]")
{
	const int blockSize = GENERATE(64, 100);
	INFO("block size " << blockSize);
	Mixer mixer(blockSize);
	const ObjectId lane = mixer.lane({{"type", "strip"}, {"parameter", 1}}); // the phase
	const Json points = run(mixer.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}, {"shape", "linear"}}, {{"position", ticks(1000)}, {"value", 0.6}}}}})
							.at("points");
	for (const Json& point : points)
		CHECK(point.at("shape") == "step");
	CHECK(points.at(1).at("value") == 1.0);
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 40000}});

	// Up to the point the audio passes unchanged; from its sample on the polarity glides through zero to inverted.
	Mixer reference(64);
	run(reference.client, "audio.render", {{"frames", 40000}});
	const std::vector<float> input = reference.capture(0, 40000);
	const std::vector<float> output = mixer.capture(0, 40000);
	CHECK(std::equal(input.begin(), input.begin() + 1000, output.begin()));
	CHECK(output[1000] != input[1000]);
	size_t wrong = 0;
	for (size_t i = 30000; i < output.size(); ++i)
		wrong += output[i] == -input[i] ? 0 : 1;
	CHECK(wrong == 0);
}

TEST_CASE("section parameters' automation lanes have their ranges and are saved with the project", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId track = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	const Json frequency = {{"type", "strip"}, {"parameter", 33}}; // EQ band 3's frequency
	const ObjectId lane = idOf(run(client, "automationLane.add", {{"track", track}, {"target", frequency}}), "lane");
	CHECK_THAT(reject(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 5.0}}}}}),
		ContainsSubstring("from 20 to 20000"));
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 200.0}}, {{"position", 960}, {"value", 4000.0}}}}});
	// The low cut's slope is a stepped choice, with a step curve.
	const ObjectId slope =
		idOf(run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "strip"}, {"parameter", 4}}}}),
			"lane");
	CHECK(run(client, "automationPoint.add", {{"lane", slope}, {"points", {{{"position", 0}, {"value", 3.4}}}}})
			  .at("points")
			  .at(0)
			  .at("value") == 3.0);
	CHECK_THAT(reject(client, "automationLane.add",
				   {{"track", track}, {"target", {{"type", "strip"}, {"parameter", 22}}}}), // band 2 is a bell
		ContainsSubstring("no parameter 22"));
	CHECK_THAT(reject(client, "automationLane.add", {{"track", track}, {"target", {{"type", "strip"}, {"slot", 1}}}}),
		ContainsSubstring("target.slot"));
	CHECK_THAT(
		reject(client, "automationLane.add", {{"track", midi}, {"target", frequency}}), ContainsSubstring("MIDI"));

	// Saved in GNUbase's entry of the project file and loaded again.
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "strip.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.new");
	run(client, "project.load", {{"path", path}});
	const ObjectId opened = run(client, "project.get").at("tracks").at(0).at("id").get<ObjectId>();
	const Json lanes = run(client, "automationLane.list", {{"track", opened}}).at("lanes");
	REQUIRE(lanes.size() == 2);
	CHECK(lanes.at(0).at("target") == frequency);
	CHECK(lanes.at(0).at("points").size() == 2);
	CHECK(lanes.at(0).at("points").at(1).at("value") == 4000.0);
	CHECK(lanes.at(1).at("target") == Json{{"type", "strip"}, {"parameter", 4}});
	CHECK(lanes.at(1).at("points").at(0).at("shape") == "step");

	// A copy of the track has them too.
	const ObjectId copy = idOf(run(client, "track.duplicate", {{"track", opened}}), "track");
	CHECK(run(client, "automationLane.list", {{"track", copy}}).at("lanes").size() == 2);
}

TEST_CASE("poly pressure lanes automate one pitch's pressure on MIDI and instrument tracks, and are saved", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	const Json pressure = {{"type", "polyPressure"}, {"number", 60}, {"channel", 2}}; // C3 on MIDI channel 3
	const ObjectId lane = idOf(run(client, "automationLane.add", {{"track", midi}, {"target", pressure}}), "lane");
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.25}}, {{"position", 960}, {"value", 1.0}}}}});
	CHECK_THAT(reject(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.5}}}}}),
		ContainsSubstring("from 0 to 1"));
	const auto badLane = [&](ObjectId track, const Json& target)
	{ return reject(client, "automationLane.add", {{"track", track}, {"target", target}}); };
	CHECK_THAT(badLane(audio, {{"type", "polyPressure"}, {"number", 60}}), ContainsSubstring("MIDI and instrument"));
	CHECK_THAT(badLane(midi, {{"type", "polyPressure"}}), ContainsSubstring("target.number"));
	CHECK_THAT(badLane(midi, {{"type", "polyPressure"}, {"number", 128}}), ContainsSubstring("target.number"));
	CHECK_THAT(badLane(midi, {{"type", "polyPressure"}, {"number", 60}, {"parameter", 1}}),
		ContainsSubstring("target.parameter"));

	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "pressure.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.new");
	run(client, "project.load", {{"path", path}});
	const Json lanes = run(client, "automationLane.list").at("lanes");
	REQUIRE(lanes.size() == 1);
	CHECK(lanes.at(0).at("target") == pressure);
	CHECK(lanes.at(0).at("points").size() == 2);
}

TEST_CASE("a lane of the limiter's switch plays it bypassed with its look-ahead, and limits once it turns it on",
	"[integration]")
{
	const int blockSize = GENERATE(64, 100);
	INFO("block size " << blockSize);
	Mixer mixer(blockSize);
	// The sine's peaks (0.5) are above the threshold (0.25); the limiter is off, so only its lane switches it.
	const double threshold = gain(-12.0);
	run(mixer.client, "channel.set",
		{{"channel", mixer.channel},
			{"strip", {{"limiter", {{"on", false}, {"threshold", -12.0}, {"release", 1.0}}}}}});
	const ObjectId lane = mixer.lane({{"type", "strip"}, {"parameter", 70}});
	mixer.add(lane, {{0, 0.0, "step"}, {2000, 1.0, "step"}, {6000, 0.0, "step"}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 12000}});

	Mixer reference(64);
	run(reference.client, "audio.render", {{"frames", 12000}});
	const std::vector<float> input = reference.capture(0, 12000);
	const size_t lookAhead = 48; // 1 ms at 48 kHz, the whole time
	for (int channel = 0; channel < 2; ++channel)
	{
		const std::vector<float> output = mixer.capture(channel, 12000);
		size_t wrong = 0;
		size_t flat = 0;
		size_t pinnedNext = 0; // one past the last sample pinned at the ceiling
		float before = 0.0F;
		float limited = 0.0F;
		for (size_t i = 0; i < output.size(); ++i)
		{
			const float delayed = i < lookAhead ? 0.0F : input[i - lookAhead];
			if (i < 2000)
			{
				// Off: the input delayed by the look-ahead, unclamped.
				wrong += output[i] == delayed ? 0 : 1;
				before = std::max(before, std::abs(output[i]));
			}
			else if (i < 6000)
			{
				wrong += std::abs(output[i]) <= threshold * (1.0 + 1e-6) ? 0 : 1;
				// Right after the switch a loud sample may only come out lowered by the gain, never hard-clipped:
				// a clamp whose gain is not ready pins the loud samples at the ceiling for a whole stretch, while
				// the limiting gain leaves at most the rare rounding error exactly on it (#881).
				if (i < 2000 + lookAhead && std::abs(delayed) > threshold &&
					std::abs(output[i]) == static_cast<float>(threshold))
				{
					flat += pinnedNext == i ? 1 : 0;
					pinnedNext = i + 1;
				}
				limited = std::max(limited, std::abs(output[i]));
			}
			else if (i >= 6000) // off again from its sample on: the delayed input, bit for bit, no gain is released
			{
				wrong += output[i] == delayed ? 0 : 1;
			}
		}
		INFO("channel " << channel);
		CHECK(wrong == 0);
		CHECK(flat == 0);
		CHECK(before > 0.49F);
		CHECK(limited > 0.9 * threshold);
	}
}

TEST_CASE("switching between the mute button and mute automation lets no audio through", "[integration]")
{
	const int blockSize = GENERATE(64, 512);
	INFO("block size " << blockSize);
	Mixer mixer(blockSize);
	run(mixer.client, "channel.set", {{"channel", mixer.channel}, {"mute", true}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 2048}});
	const ObjectId lane = mixer.lane({{"type", "mute"}});
	run(mixer.client, "audio.render", {{"frames", 2048}});
	// The lane's first point takes over from the button, and without points the button mutes again.
	const Json point =
		run(mixer.client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.0}}}}})
			.at("points")
			.at(0);
	run(mixer.client, "audio.render", {{"frames", 2048}});
	run(mixer.client, "automationPoint.remove", {{"lane", lane}, {"points", {point.at("id")}}});
	run(mixer.client, "audio.render", {{"frames", 2048}});
	// Reading off and on again.
	run(mixer.client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.0}}}}});
	run(mixer.client, "audio.render", {{"frames", 2048}});
	run(mixer.client, "automationLane.set", {{"lane", lane}, {"read", false}});
	run(mixer.client, "audio.render", {{"frames", 2048}});
	// Unmuted, it is heard: the input reaches the channel.
	run(mixer.client, "channel.set", {{"channel", mixer.channel}, {"mute", false}});
	run(mixer.client, "audio.render", {{"frames", 2048}});
	for (int channel = 0; channel < 2; ++channel)
	{
		INFO("channel " << channel);
		const std::vector<float> output = mixer.capture(channel, int64_t{7} * 2048);
		REQUIRE(output.size() == size_t{7} * 2048);
		CHECK(loudest(output, 0, size_t{6} * 2048) == 0.0F);
		CHECK(loudest(output, size_t{6} * 2048, output.size()) > 0.3F);
	}
}

TEST_CASE("switching between the mute button and mute automation on a channel another's solo silences lets no audio "
		  "through",
	"[integration]")
{
	const int blockSize = GENERATE(64, 512);
	INFO("block size " << blockSize);
	Mixer mixer(blockSize);
	// Another track, which doesn't monitor and so plays nothing, is soloed.
	const ObjectId soloist =
		channelOf(mixer.client, idOf(run(mixer.client, "track.add", {{"type", "audio"}}), "track"));
	run(mixer.client, "channel.set", {{"channel", soloist}, {"solo", true}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 2048}});
	// Muting and unmuting.
	run(mixer.client, "channel.set", {{"channel", mixer.channel}, {"mute", true}});
	run(mixer.client, "audio.render", {{"frames", 2048}});
	run(mixer.client, "channel.set", {{"channel", mixer.channel}, {"mute", false}});
	run(mixer.client, "audio.render", {{"frames", 2048}});
	// Adding and removing a mute lane's first point while the button is on.
	run(mixer.client, "channel.set", {{"channel", mixer.channel}, {"mute", true}});
	run(mixer.client, "audio.render", {{"frames", 2048}});
	const ObjectId lane = mixer.lane({{"type", "mute"}});
	const Json point =
		run(mixer.client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.0}}}}})
			.at("points")
			.at(0);
	run(mixer.client, "audio.render", {{"frames", 2048}});
	run(mixer.client, "automationPoint.remove", {{"lane", lane}, {"points", {point.at("id")}}});
	run(mixer.client, "audio.render", {{"frames", 2048}});
	// Neither muted nor soloed out, it is heard: the input reaches the channel.
	run(mixer.client, "channel.set", {{"channel", mixer.channel}, {"mute", false}});
	run(mixer.client, "channel.set", {{"channel", soloist}, {"solo", false}});
	run(mixer.client, "audio.render", {{"frames", 2048}});
	for (int channel = 0; channel < 2; ++channel)
	{
		INFO("channel " << channel);
		const std::vector<float> output = mixer.capture(channel, int64_t{7} * 2048);
		REQUIRE(output.size() == size_t{7} * 2048);
		CHECK(loudest(output, 0, size_t{6} * 2048) == 0.0F);
		CHECK(loudest(output, size_t{6} * 2048, output.size()) > 0.3F);
	}
}

TEST_CASE("points of mute and stepped parameters' lanes load from files as steps with whole values", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	const Json delay = insertPlugin(client, channelOf(client, audio), "builtin:delay");
	for (const auto& [track, target] : {std::pair{audio, Json{{"type", "mute"}}},
			 std::pair{midi, Json{{"type", "mute"}}}, std::pair{audio, pluginTarget(delay, 1)}, // Sync, a switch
			 std::pair{audio, Json{{"type", "strip"}, {"parameter", 4}}}, // the low cut's slope, a stepped choice
			 std::pair{audio, Json{{"type", "volume"}}}})
		run(client, "automationPoint.add",
			{{"lane", idOf(run(client, "automationLane.add", {{"track", track}, {"target", target}}), "lane")},
				{"points", {{{"position", 0}, {"value", 0.0}}, {{"position", 960}, {"value", 0.0}}}}});

	// A file with ramps and fractions there, as from a build before #621 or a changed file.
	Json file = run(client, "project.get");
	REQUIRE(file.at("automation").size() == 5);
	for (Json& lane : file.at("automation"))
		for (Json& point : lane.at("points"))
		{
			point["shape"] = "curve";
			point["curve"] = 0.5;
			point["value"] = lane.at("target").at("type") == "strip" ? 2.6 : 0.6;
		}
	const Project loaded = projectFromJson(file);
	size_t stepped = 0;
	for (const auto& [id, lane] : loaded.automation)
		for (const auto& [pointId, point] : lane.points)
		{
			INFO("lane " << id << " of type " << automationTargetTypeName(lane.target.type));
			if (lane.target.type == AutomationTargetType::Volume)
			{
				CHECK(point.shape == AutomationShape::Curve); // a ramp curve keeps its points
				CHECK(point.value == 0.6);
				continue;
			}
			CHECK(point.shape == AutomationShape::Step);
			CHECK(point.curve == 0.0);
			CHECK(point.value == (lane.target.type == AutomationTargetType::Strip ? 3.0 : 1.0));
			++stepped;
		}
	CHECK(stepped == 8);
}

TEST_CASE("a built-in plugin with a state keeps its state's values for parameters not set, across jumps", "[unit]")
{
	RenderChannel channel;
	RenderSlot slot;
	slot.id = 5;
	slot.plugin = "builtin:gainPan";
	slot.parameters[1] = 0.5; // the pan, set on top of the state
	std::vector<uint8_t> saved;
	for (const auto& [id, value] : {std::pair{uint32_t{0}, -12.0}, std::pair{uint32_t{1}, -1.0}})
	{
		const size_t at = saved.size();
		saved.resize(at + sizeof(id) + sizeof(value));
		std::memcpy(saved.data() + at, &id, sizeof(id));
		std::memcpy(saved.data() + at + sizeof(id), &value, sizeof(value));
	}
	slot.state = std::make_shared<const std::vector<uint8_t>>(saved);
	channel.slots.push_back(slot);
	// The pan's automation reads, the gain has none.
	RenderAutomationLane lane;
	lane.target = {AutomationTargetType::Plugin, 1, 0, 0, 5};
	lane.points = {{0, 0.0, AutomationShape::Step, 0.0}, {1000, 1.0, AutomationShape::Step, 0.0}};
	channel.automation.push_back(lane);

	std::unique_ptr<ChannelAutomation> automation = channelAutomation(channel, 6.0);
	const auto staticValue = [&automation](uint32_t parameter)
	{
		double value = -1000.0; // none
		for (const PlayedLane& played : automation->lanes)
			if (played.target == AutomationTarget{AutomationTargetType::Plugin, parameter, 0, 0, 5})
				value = played.staticValue;
		return value;
	};
	CHECK(staticValue(0) == -12.0); // the state's
	CHECK(staticValue(1) == 0.5);   // the value set
	auto state = std::make_shared<ChannelState>();
	state->automation.setAutomation(std::move(automation));

	auto plugin = std::make_shared<ParameterRecorder>();
	ChannelStrip source(state, nullptr, {}, std::nullopt, false, StripPart::Source, {}, {plugin.get()}, {5});
	SlotStrip strip(state, plugin, 0);
	source.prepareFor(48000.0, 64);
	strip.prepareFor(48000.0, 64);
	const graph::EventBuffer in(graph::g_maxEventsPerBlock);
	graph::EventBuffer out(graph::g_maxEventsPerBlock);
	const auto block = [&](const graph::TransportBlock& transport)
	{
		source.process({nullptr, 0, 64, in, out, transport});
		strip.process({nullptr, 0, 64, in, out, transport});
	};
	// Stopped, playing, a locate, a cycle jump in a block, stopped at another position.
	block({false, 0, nullptr, 0});
	const graph::TransportSegment start{0, 64, 0};
	block({true, 0, &start, 1});
	const graph::TransportSegment next{0, 64, 64};
	block({true, 64, &next, 1});
	const graph::TransportSegment located{0, 64, 5000};
	block({true, 5000, &located, 1});
	const std::array<graph::TransportSegment, 2> cycle{{{0, 32, 1968}, {32, 32, 0}}};
	block({true, 1968, cycle.data(), 2});
	block({false, 3000, nullptr, 0});
	REQUIRE(!plugin->values.empty());
	for (const double value : plugin->values)
		CHECK(value == -12.0);
}

namespace
{
	constexpr uint32_t g_midiBlock = 256;

	// A MIDI track's strip, playing from 0 in blocks of g_midiBlock frames, whose mute lane has steps to 1 (muted) or 0
	// at the samples given, with the other lanes given and the track's sequencer as source, if any.
	class MidiStrip
	{
	public:
		// silent: a soloed-out or disabled track's strip (RenderChannel::quiet).
		explicit MidiStrip(const std::vector<std::pair<int64_t, double>>& steps,
			const std::vector<RenderAutomationLane>& lanes = {}, std::shared_ptr<graph::Processor> source = nullptr,
			bool silent = false)
			: m_strip(m_state, std::move(source), {}, std::nullopt, silent)
		{
			m_channel.type = TrackType::Midi;
			m_channel.format = ChannelFormat::None;
			RenderAutomationLane lane;
			lane.target = {AutomationTargetType::Mute, 0, 0, 0, 0};
			for (const auto& [position, value] : steps)
				lane.points.push_back({position, value, AutomationShape::Step, 0.0});
			m_channel.automation.push_back(lane);
			m_channel.automation.insert(m_channel.automation.end(), lanes.begin(), lanes.end());
			m_state->automation.setAutomation(channelAutomation(m_channel, 6.0));
			m_strip.playsMidiTrack();
			m_strip.prepareFor(48000.0, g_midiBlock);
		}

		// The channel with the mute lane and the other lanes, as the strip plays it first.
		const RenderChannel& channel() const { return m_channel; }

		// Plays the channel's automation from the next block on.
		void setChannel(const RenderChannel& channel)
		{
			m_state->automation.setAutomation(channelAutomation(channel, 6.0));
		}

		// The next block plays from position, a jump.
		void locate(int64_t position) { m_position = position; }

		ChannelStrip& strip() { return m_strip; }

		// Plays the next block with events; returns what the strip lets through.
		const graph::EventBuffer& play(const std::vector<graph::ProcessEvent>& events)
		{
			graph::EventBuffer in(graph::g_maxEventsPerBlock);
			for (const graph::ProcessEvent& event : events)
				in.add(event);
			m_out.clear();
			const graph::TransportSegment segment{0, g_midiBlock, m_position};
			m_strip.process({nullptr, 0, g_midiBlock, in, m_out, {true, m_position, &segment, 1}});
			m_position += g_midiBlock;
			return m_out;
		}

		// Plays the next block with events while the transport stands at the position; returns what the strip lets
		// through.
		const graph::EventBuffer& playStopped(const std::vector<graph::ProcessEvent>& events)
		{
			graph::EventBuffer in(graph::g_maxEventsPerBlock);
			for (const graph::ProcessEvent& event : events)
				in.add(event);
			m_out.clear();
			m_strip.process({nullptr, 0, g_midiBlock, in, m_out, {false, m_position, nullptr, 0}});
			return m_out;
		}

	private:
		RenderChannel m_channel;
		std::shared_ptr<ChannelState> m_state = std::make_shared<ChannelState>();
		ChannelStrip m_strip;
		graph::EventBuffer m_out{graph::g_maxEventsPerBlock};
		int64_t m_position = 0;
	};

	graph::ProcessEvent midiEvent(
		graph::ProcessEvent::Type type, uint32_t offset, uint8_t channel, uint8_t key, uint32_t value = 0);

	// A controller's value in dropControllers.
	uint32_t droppedValue(size_t channel, size_t number)
	{
		return static_cast<uint32_t>((channel * 1000) + number);
	}

	// Plays two muted blocks: 1000 controllers on MIDI channels 0 to 7, then 100 on channel 8 and channel 0's first
	// again, now 7.
	void dropControllers(MidiStrip& strip)
	{
		using Type = graph::ProcessEvent::Type;
		std::vector<graph::ProcessEvent> events;
		for (size_t channel = 0; channel < 8; ++channel)
			for (size_t number = 0; number < 125; ++number)
				events.push_back(midiEvent(Type::Controller, 0, static_cast<uint8_t>(channel),
					static_cast<uint8_t>(number), droppedValue(channel, number)));
		CHECK(strip.play(events).empty());
		events.clear();
		for (size_t number = 0; number < 100; ++number)
			events.push_back(midiEvent(Type::Controller, 0, 8, static_cast<uint8_t>(number), droppedValue(8, number)));
		events.push_back(midiEvent(Type::Controller, 1, 0, 0, 7));
		CHECK(strip.play(events).empty());
	}

	// Checks that sent has dropControllers' controllers, without channel 8's controller 99 unless withLast, in the
	// order of their latest events, with their latest values: channel 0's first one last.
	void checkDropped(const std::vector<graph::ProcessEvent>& sent, bool withLast)
	{
		std::vector<std::pair<size_t, size_t>> expected; // channel and number
		for (size_t channel = 0; channel < 8; ++channel)
			for (size_t number = channel == 0 ? 1 : 0; number < 125; ++number)
				expected.emplace_back(channel, number);
		for (size_t number = 0; number < (withLast ? 100 : 99); ++number)
			expected.emplace_back(8, number);
		expected.emplace_back(0, 0);
		REQUIRE(sent.size() == expected.size());
		for (size_t i = 0; i < sent.size(); ++i)
		{
			const auto [channel, number] = expected[i];
			INFO("event " << i);
			CHECK(sent[i].type == graph::ProcessEvent::Type::Controller);
			CHECK(sent[i].channel == channel);
			CHECK(sent[i].key == number);
			CHECK(sent[i].value == (i + 1 == sent.size() ? 7 : droppedValue(channel, number)));
		}
	}

	graph::ProcessEvent midiEvent(
		graph::ProcessEvent::Type type, uint32_t offset, uint8_t channel, uint8_t key, uint32_t value)
	{
		graph::ProcessEvent event;
		event.type = type;
		event.offset = offset;
		event.channel = channel;
		event.key = key;
		event.value = value;
		event.velocity = type == graph::ProcessEvent::Type::NoteOn ? 40000 : 0;
		return event;
	}
}

TEST_CASE("a MIDI track's mute ends its notes and releases its pedals also in a full event buffer", "[unit]")
{
	using Type = graph::ProcessEvent::Type;
	MidiStrip strip({{0, 0.0}, {100, 1.0}});
	std::vector<graph::ProcessEvent> events{
		midiEvent(Type::NoteOn, 10, 3, 60), midiEvent(Type::Controller, 20, 3, 64, 0xFFFFFFFFU)};
	while (events.size() < graph::g_maxEventsPerBlock)
		events.push_back(midiEvent(Type::Controller, 50, 0, 1, static_cast<uint32_t>(events.size())));
	const graph::EventBuffer& out = strip.play(events);
	REQUIRE(out.size() == graph::g_maxEventsPerBlock);
	// They take the places of the last controllers.
	CHECK(out[out.size() - 3].type == Type::Controller);
	CHECK(out[out.size() - 3].key == 1);
	const graph::ProcessEvent& end = out[out.size() - 2];
	CHECK(end.type == Type::NoteOff);
	CHECK(end.offset == 100);
	CHECK(end.channel == 3);
	CHECK(end.key == 60);
	const graph::ProcessEvent& up = out[out.size() - 1];
	CHECK(up.type == Type::Controller);
	CHECK(up.offset == 100);
	CHECK(up.channel == 3);
	CHECK(up.key == 64);
	CHECK(up.value == 0);
}

TEST_CASE(
	"unmuting a MIDI track sends what its mute dropped in the order of the latest events, what doesn't fit in the "
	"next block",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// Muted from the start to 10 frames into the third block.
	MidiStrip strip({{0, 1.0}, {(2 * g_midiBlock) + 10, 0.0}});
	dropControllers(strip);

	// At the unmute's frame, in the order of their latest events, what fits with the block's controller after it;
	// the rest at the start of the next block, but channel 8's controller 99, which that controller replaced.
	std::vector<graph::ProcessEvent> sent;
	const graph::EventBuffer& unmuted = strip.play({midiEvent(Type::Controller, 20, 8, 99, 5)});
	REQUIRE(unmuted.size() == graph::g_maxEventsPerBlock);
	for (size_t i = 0; i + 1 < unmuted.size(); ++i)
	{
		CHECK(unmuted[i].offset == 10);
		sent.push_back(unmuted[i]);
	}
	const graph::ProcessEvent& replacing = unmuted[unmuted.size() - 1];
	CHECK(replacing.offset == 20);
	CHECK(replacing.key == 99);
	CHECK(replacing.value == 5);
	for (const graph::ProcessEvent& event : strip.play({}))
	{
		CHECK(event.offset == 0);
		sent.push_back(event);
	}
	checkDropped(sent, false);
	CHECK(strip.play({}).empty());
}

TEST_CASE(
	"a MIDI track muted again before it sent all that its mute dropped sends the rest once when it unmutes", "[unit]")
{
	// Muted from the start to 10 frames into the third block, again from 200 frames into it to the fifth block.
	MidiStrip strip({{0, 1.0}, {(2 * g_midiBlock) + 10, 0.0}, {(2 * g_midiBlock) + 200, 1.0}, {4 * g_midiBlock, 0.0}});
	dropControllers(strip);
	std::vector<graph::ProcessEvent> sent;
	for (const graph::ProcessEvent& event : strip.play({}))
	{
		CHECK(event.offset == 10);
		sent.push_back(event);
	}
	CHECK(sent.size() == graph::g_maxEventsPerBlock);
	CHECK(strip.play({}).empty());
	for (const graph::ProcessEvent& event : strip.play({}))
	{
		CHECK(event.offset == 0);
		sent.push_back(event);
	}
	checkDropped(sent, true);
	CHECK(strip.play({}).empty());
}

namespace
{
	// The type, offset, MIDI channel, key and value of each event in events that isn't a note.
	using MidiValues = std::vector<std::array<uint32_t, 5>>;

	MidiValues midiValuesOf(const graph::EventBuffer& events)
	{
		MidiValues values;
		for (const graph::ProcessEvent& event : events)
			if (event.type != graph::ProcessEvent::Type::NoteOn && event.type != graph::ProcessEvent::Type::NoteOff)
				values.push_back(
					{static_cast<uint32_t>(event.type), event.offset, event.channel, event.key, event.value});
		return values;
	}

	constexpr auto g_controller = static_cast<uint32_t>(graph::ProcessEvent::Type::Controller);
	constexpr auto g_program = static_cast<uint32_t>(graph::ProcessEvent::Type::Program);
}

TEST_CASE("a MIDI track's mute releases a pedal at any value, and unmuting sets it to that value again", "[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// Muted from 100 to 50 frames into the second block.
	MidiStrip strip({{0, 0.0}, {100, 1.0}, {g_midiBlock + 50, 0.0}});
	constexpr uint32_t half = 0x40000000U; // a continuous sustain pedal's half pedal
	CHECK(midiValuesOf(strip.play(
			  {midiEvent(Type::Controller, 10, 2, 64, half), midiEvent(Type::Controller, 20, 2, 66, 0xFFFFFFFFU)})) ==
		MidiValues{{g_controller, 10, 2, 64, half}, {g_controller, 20, 2, 66, 0xFFFFFFFFU},
			{g_controller, 100, 2, 64, 0}, {g_controller, 100, 2, 66, 0}});
	CHECK(midiValuesOf(strip.play({})) ==
		MidiValues{{g_controller, 50, 2, 64, half}, {g_controller, 50, 2, 66, 0xFFFFFFFFU}});
}

TEST_CASE("unmuting a MIDI track sends a bank select before a program change that came after it, also if a program "
		  "change came before it",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	MidiStrip strip({{0, 1.0}, {g_midiBlock + 10, 0.0}});
	CHECK(strip
			.play({midiEvent(Type::Program, 10, 0, 5, 0xFFFFFFFFU), midiEvent(Type::Controller, 20, 0, 0, 3),
				midiEvent(Type::Program, 30, 0, 6, 0xFFFFFFFFU)})
			.empty());
	CHECK(midiValuesOf(strip.play({})) == MidiValues{{g_controller, 10, 0, 0, 3}, {g_program, 10, 0, 6, 0xFFFFFFFFU}});
}

TEST_CASE("unmuting a MIDI track by its button after a move sends the channel's values before what its mute dropped",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	RenderChannel channel;
	channel.type = TrackType::Midi;
	channel.format = ChannelFormat::None;
	channel.program = 3;
	channel.midiVolume = 100;
	MidiStrip strip({});
	strip.setChannel(channel);
	CHECK(!strip.play({}).empty()); // the channel's values
	channel.muted = true;
	channel.silent = true;
	strip.setChannel(channel);
	CHECK(strip.play({}).empty());
	// After a move while muted, the part's program change and MIDI volume play into the mute.
	strip.locate(10000);
	CHECK(
		strip.play({midiEvent(Type::Program, 5, 0, 9, 0xFFFFFFFFU), midiEvent(Type::Controller, 6, 0, 7, 20)}).empty());
	channel.muted = false;
	channel.silent = false;
	strip.setChannel(channel);
	const MidiValues unmuted = midiValuesOf(strip.play({}));
	// The channel's program and MIDI volume go out again, then what the part left, which wins.
	REQUIRE(unmuted.size() > 2);
	CHECK(unmuted[unmuted.size() - 2] == std::array<uint32_t, 5>{g_program, 0, 0, 9, 0xFFFFFFFFU});
	CHECK(unmuted.back() == std::array<uint32_t, 5>{g_controller, 0, 0, 7, 20});
	const auto channelValue = [&unmuted](uint32_t type, uint32_t key)
	{
		return std::any_of(unmuted.begin(), unmuted.end() - 2,
			[type, key](const std::array<uint32_t, 5>& value) { return value[0] == type && value[3] == key; });
	};
	CHECK(channelValue(g_program, 3));
	CHECK(channelValue(g_controller, 7));
}

TEST_CASE(
	"a value that a MIDI track's mute takes the place of in a full event buffer goes out when it unmutes", "[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// Muted from the start to 10 frames into the second block, again from 100 frames into it to the fourth block.
	MidiStrip strip({{0, 1.0}, {g_midiBlock + 10, 0.0}, {g_midiBlock + 100, 1.0}, {3 * g_midiBlock, 0.0}});
	CHECK(strip.play({midiEvent(Type::Controller, 5, 0, 1, 77)}).empty());
	// Unmuting sends CC 1, and the block's events fill the buffer; the mute's note-off takes the last CC 2's place.
	std::vector<graph::ProcessEvent> events{midiEvent(Type::NoteOn, 20, 3, 60)};
	while (events.size() + 1 < graph::g_maxEventsPerBlock)
		events.push_back(midiEvent(Type::Controller, 50, 0, 2, static_cast<uint32_t>(events.size())));
	const uint32_t last = events.back().value;
	const graph::EventBuffer& full = strip.play(events);
	REQUIRE(full.size() == graph::g_maxEventsPerBlock);
	CHECK(full[0].type == Type::Controller);
	CHECK(full[0].key == 1);
	CHECK(full[0].value == 77);
	CHECK(full[full.size() - 1].type == Type::NoteOff);
	CHECK(full[full.size() - 2].value == last - 1);
	CHECK(strip.play({}).empty());
	CHECK(midiValuesOf(strip.play({})) == MidiValues{{g_controller, 0, 0, 2, last}});
}

TEST_CASE("values whose places a MIDI track's mute ends take in a full event buffer wait in their order, the latest "
		  "of a kind winning",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// Muted from 150 to 10 frames into the second block. Four notes sound at the mute, whose note-offs take the
	// places of the block's last four values: CC 1 at 10, a bank select, a program change, CC 1 at 90.
	MidiStrip strip({{0, 0.0}, {150, 1.0}, {g_midiBlock + 10, 0.0}});
	std::vector<graph::ProcessEvent> events;
	for (uint8_t pitch = 60; pitch < 64; ++pitch)
		events.push_back(midiEvent(Type::NoteOn, 5, 3, pitch));
	while (events.size() + 4 < graph::g_maxEventsPerBlock)
		events.push_back(midiEvent(Type::Controller, 50, 0, 2, 1));
	events.insert(events.end(),
		{midiEvent(Type::Controller, 100, 0, 1, 10), midiEvent(Type::Controller, 105, 0, 0, 3),
			midiEvent(Type::Program, 110, 0, 6, 0xFFFFFFFFU), midiEvent(Type::Controller, 120, 0, 1, 90)});
	const graph::EventBuffer& full = strip.play(events);
	REQUIRE(full.size() == graph::g_maxEventsPerBlock);
	for (size_t i = full.size() - 4; i < full.size(); ++i)
		CHECK(full[i].type == Type::NoteOff);
	CHECK(midiValuesOf(strip.play({})) ==
		MidiValues{{g_controller, 10, 0, 0, 3}, {g_program, 10, 0, 6, 0xFFFFFFFFU}, {g_controller, 10, 0, 1, 90}});
}

TEST_CASE("a MIDI track heard again sends what its mute kept in the block whose automation hears it, whichever graph "
		  "plays",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// The automation comes a block before the graph with the new strips: the strip of the graph from before is silent
	// where the track is heard again, the new one isn't where it is still soloed out.
	const bool silentStrip = GENERATE(false, true);
	CAPTURE(silentStrip);
	MidiStrip strip({}, {}, nullptr, silentStrip);
	RenderChannel channel = strip.channel();
	channel.muted = true;
	channel.silent = true;
	channel.quiet = true;
	strip.setChannel(channel);
	CHECK(strip.play({midiEvent(Type::Controller, 10, 0, 1, 5)}).empty());
	// Unmuted while still soloed out: it stays.
	channel.muted = false;
	strip.setChannel(channel);
	CHECK(strip.play({}).empty());
	channel.silent = false;
	channel.quiet = false;
	strip.setChannel(channel);
	CHECK(midiValuesOf(strip.play({})) == MidiValues{{g_controller, 0, 0, 1, 5}});
}

TEST_CASE("a MIDI track of another project on the channel doesn't get what the old one's mute kept", "[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// Muted from 100 to 50 frames into the second block; the pedal goes up at the mute, CC 1 plays into it.
	MidiStrip strip({{0, 0.0}, {100, 1.0}, {g_midiBlock + 50, 0.0}});
	strip.strip().playsProject(1);
	CHECK(midiValuesOf(strip.play(
			  {midiEvent(Type::Controller, 10, 0, 64, 0xFFFFFFFFU), midiEvent(Type::Controller, 150, 0, 1, 5)})) ==
		MidiValues{{g_controller, 10, 0, 64, 0xFFFFFFFFU}, {g_controller, 100, 0, 64, 0}});
	SECTION("the same project")
	{
		CHECK(midiValuesOf(strip.play({})) ==
			MidiValues{{g_controller, 50, 0, 64, 0xFFFFFFFFU}, {g_controller, 50, 0, 1, 5}});
	}
	SECTION("another project")
	{
		strip.strip().playsProject(2);
		CHECK(strip.play({}).empty());
	}
}

TEST_CASE("a MIDI track heard again after a move forgets what its mute kept of the kinds chased for it before it sends "
		  "the rest",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	RenderChannel channel;
	channel.type = TrackType::Midi;
	channel.format = ChannelFormat::None;
	channel.midiVolume = 100;
	MidiStrip strip({});
	auto chaser = std::make_shared<MidiSequencer>();
	MidiChase chase;
	chase.controllers = true;
	chaser->setChase(chase);
	std::vector<graph::ProcessEvent> kinds;
	for (const uint32_t kind : channelChaseKinds(channel))
		kinds.push_back(chaseKindEvent(kind));
	strip.strip().chasedWhenHeard(std::move(kinds), chaser);
	auto chased = std::make_shared<graph::EventBuffer>(graph::g_maxEventsPerBlock);
	strip.strip().chaseFrom(chased);
	strip.setChannel(channel);
	CHECK(!strip.play({}).empty());
	channel.muted = true;
	channel.silent = true;
	strip.setChannel(channel);
	CHECK(strip.play({}).empty());
	const bool moved = GENERATE(false, true);
	CAPTURE(moved);
	if (moved)
		strip.locate(10000);
	// Into the mute: CC 7, which the channel sends, CC 1, which the track's own chase has, and CC 2.
	CHECK(strip
			.play({midiEvent(Type::Controller, 5, 0, 7, 1), midiEvent(Type::Controller, 6, 0, 1, 2),
				midiEvent(Type::Controller, 7, 0, 2, 3)})
			.empty());
	channel.muted = false;
	channel.silent = false;
	strip.setChannel(channel);
	if (moved)
		chased->add(midiEvent(Type::Controller, 0, 0, 1, 9)); // where the track is heard again
	const MidiValues unmuted = midiValuesOf(strip.play({}));
	chased->clear();
	if (!moved)
	{
		// Not heard again: everything it kept, and nothing of the channel's.
		CHECK(
			unmuted == MidiValues{{g_controller, 0, 0, 7, 1}, {g_controller, 0, 0, 1, 2}, {g_controller, 0, 0, 2, 3}});
		return;
	}
	// The channel's MIDI volume, then CC 2; the chase sends CC 7 and CC 1 to the instrument, not the strip.
	REQUIRE(!unmuted.empty());
	CHECK(unmuted.back() == std::array<uint32_t, 5>{g_controller, 0, 0, 2, 3});
	CHECK(std::none_of(unmuted.begin(), unmuted.end(),
		[](const std::array<uint32_t, 5>& value) { return value[3] == 1 || (value[3] == 7 && value[4] == 1); }));
	CHECK(std::any_of(
		unmuted.begin(), unmuted.end(), [](const std::array<uint32_t, 5>& value) { return value[3] == 7; }));
}

TEST_CASE(
	"a MIDI track's mute keeps values of kinds that alternate more often than there are kinds, and unmuting sends "
	"each kind once in the order of the latest events",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// CC 3 once, then CC 1 and CC 2 in turns, count times over blocks of up to 1000 events: around the 2096 kinds the
	// mute keeps, and twice as many.
	const size_t count = GENERATE(size_t{2095}, size_t{2096}, size_t{2097}, size_t{4400});
	CAPTURE(count);
	constexpr size_t perBlock = 1000;
	const size_t muted = 1 + ((count + perBlock - 1) / perBlock); // blocks
	MidiStrip strip({{0, 1.0}, {(static_cast<int64_t>(muted) * g_midiBlock) + 10, 0.0}});
	CHECK(strip.play({midiEvent(Type::Controller, 0, 0, 3, 99)}).empty());
	for (size_t first = 0; first < count; first += perBlock)
	{
		std::vector<graph::ProcessEvent> events;
		for (size_t i = first; i < std::min(count, first + perBlock); ++i)
			events.push_back(midiEvent(Type::Controller, static_cast<uint32_t>((i - first) / 4), 0,
				static_cast<uint8_t>(i % 2 == 0 ? 1 : 2), static_cast<uint32_t>(i)));
		CHECK(strip.play(events).empty());
	}
	const auto last = static_cast<uint32_t>(count - 1);
	const uint32_t latest = last % 2 == 0 ? 1 : 2;
	CHECK(midiValuesOf(strip.play({})) ==
		MidiValues{{g_controller, 10, 0, 3, 99}, {g_controller, 10, 0, 3 - latest, last - 1},
			{g_controller, 10, 0, latest, last}});
	CHECK(strip.play({}).empty());
}

TEST_CASE("what unmuting a MIDI track sends at the start of the next block goes before a new value of its controller "
		  "lane there",
	"[unit]")
{
	// The track's CC 0 lane steps to its highest value at the start of the fourth block, where the rest of what the
	// mute dropped goes out: CC 0, its latest kind, among it.
	RenderAutomationLane lane;
	lane.target = {AutomationTargetType::Controller, 0, 0, 0, 0};
	lane.points = {{0, 0.0, AutomationShape::Step, 0.0}, {int64_t{3} * g_midiBlock, 1.0, AutomationShape::Step, 0.0}};
	MidiStrip strip({{0, 1.0}, {(2 * g_midiBlock) + 10, 0.0}}, {lane});
	dropControllers(strip);
	CHECK(strip.play({}).size() == graph::g_maxEventsPerBlock);
	const MidiValues rest = midiValuesOf(strip.play({}));
	REQUIRE(rest.size() > 2);
	CHECK(rest[rest.size() - 2] == std::array<uint32_t, 5>{g_controller, 0, 0, 0, 7});
	CHECK(rest.back() == std::array<uint32_t, 5>{g_controller, 0, 0, 0, 0xFFFFFFFFU});
}

namespace
{
	// A MIDI track's source that passes on what it receives but CC 7, as a MIDI insert that filters it would.
	class WithoutVolume : public graph::Processor
	{
	public:
		void process(const graph::ProcessContext& context) noexcept override
		{
			for (const graph::ProcessEvent& event : context.eventsIn)
				if (event.type != graph::ProcessEvent::Type::Controller || event.key != 7)
					context.eventsOut.add(event);
		}
	};
}

TEST_CASE("unmuting a MIDI track sends what its mute kept after the channel's values that its source passes on, also "
		  "where its source leaves one out, and before the track's own events at that sample",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	RenderChannel channel;
	channel.type = TrackType::Midi;
	channel.format = ChannelFormat::None;
	channel.program = 3;
	channel.midiVolume = 100;
	channel.midiPan = 64;
	MidiStrip strip({}, {}, std::make_shared<WithoutVolume>());
	strip.setChannel(channel);
	CHECK(!strip.play({}).empty());
	channel.muted = true;
	channel.silent = true;
	strip.setChannel(channel);
	CHECK(strip.play({}).empty());
	// After a move while muted, a pan plays into the mute.
	strip.locate(10000);
	CHECK(strip.play({midiEvent(Type::Controller, 5, 0, 10, 20)}).empty());
	channel.muted = false;
	channel.silent = false;
	strip.setChannel(channel);
	// The channel's program and pan go out again, without the MIDI volume, then the pan the track left, which wins,
	// then the track's MIDI input at that sample, which the source passes on before the channel's values.
	const MidiValues unmuted = midiValuesOf(strip.play({midiEvent(Type::Controller, 0, 0, 11, 33)}));
	REQUIRE(unmuted.size() == 4);
	CHECK(unmuted[0][0] == g_program);
	CHECK(unmuted[0][3] == 3);
	CHECK(unmuted[1][0] == g_controller);
	CHECK(unmuted[1][3] == 10);
	CHECK(unmuted[1][4] != 20);
	CHECK(unmuted[2] == std::array<uint32_t, 5>{g_controller, 0, 0, 10, 20});
	CHECK(unmuted[3] == std::array<uint32_t, 5>{g_controller, 0, 0, 11, 33});
}

namespace
{
	// The values of a MIDI channel's controller in values, in their order.
	std::vector<uint32_t> controllerValues(const MidiValues& values, uint8_t channel, uint8_t number)
	{
		std::vector<uint32_t> found;
		for (const std::array<uint32_t, 5>& value : values)
			if (value[0] == g_controller && value[2] == channel && value[3] == number)
				found.push_back(value[4]);
		return found;
	}

	uint32_t midiValueOf(double value)
	{
		return static_cast<uint32_t>(std::llround(value * 4294967295.0));
	}
}

TEST_CASE("a MIDI lane's point at the first sample of a block that sends the values again is its new value, which goes "
		  "out after what the mute kept",
	"[unit]")
{
	// The mute lane unmutes at the start of the third block, where the CC 7 lane steps from 0.5, which played into the
	// mute, to its highest value. New automation in that block (a MIDI pan) sends the lanes' values again there.
	RenderAutomationLane lane;
	lane.target = {AutomationTargetType::Controller, 0, 7, 0, 0};
	lane.points = {{0, 0.0, AutomationShape::Step, 0.0}, {100, 0.5, AutomationShape::Step, 0.0},
		{int64_t{2} * g_midiBlock, 1.0, AutomationShape::Step, 0.0}};
	MidiStrip strip({{0, 1.0}, {2 * g_midiBlock, 0.0}}, {lane});
	CHECK(strip.play({}).empty());
	CHECK(strip.play({}).empty());
	RenderChannel channel = strip.channel();
	channel.midiPan = 64;
	strip.setChannel(channel);
	CHECK(controllerValues(midiValuesOf(strip.play({})), 0, 7) == std::vector<uint32_t>{0x80000000U, 0xFFFFFFFFU});
}

TEST_CASE(
	"a MIDI volume or program set in the block where a mute lane unmutes goes out after what the mute kept", "[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// The mute keeps the track's CC 7 and program, or the channel's own older ones, set while the lane mutes.
	const bool own = GENERATE(false, true);
	CAPTURE(own);
	MidiStrip strip({{0, 1.0}, {2 * g_midiBlock, 0.0}});
	RenderChannel channel = strip.channel();
	channel.midiVolume = 100;
	channel.program = 3;
	strip.setChannel(channel);
	if (own)
	{
		CHECK(strip.play({midiEvent(Type::Controller, 5, 0, 7, 20), midiEvent(Type::Program, 6, 0, 9, 0xFFFFFFFFU)})
				.empty());
	}
	else
	{
		CHECK(strip.play({}).empty());
		channel.midiVolume = 80;
		channel.program = 4;
		strip.setChannel(channel);
	}
	CHECK(strip.play({}).empty());
	channel.midiVolume = 90;
	channel.program = 5;
	strip.setChannel(channel);
	const MidiValues unmuted = midiValuesOf(strip.play({}));
	const uint32_t kept = own ? 20 : midi::controllerFromMidi1(80);
	CHECK(controllerValues(unmuted, 0, 7) == std::vector<uint32_t>{kept, midi::controllerFromMidi1(90)});
	std::vector<uint32_t> programs;
	for (const std::array<uint32_t, 5>& value : unmuted)
		if (value[0] == g_program)
			programs.push_back(value[3]);
	CHECK(programs == std::vector<uint32_t>{own ? 9U : 4U, 5U});
}

TEST_CASE("a program set in the block where a mute lane unmutes goes out after what the mute kept, before the MIDI "
		  "volume it brings along",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	MidiStrip strip({{0, 1.0}, {2 * g_midiBlock, 0.0}});
	RenderChannel channel = strip.channel();
	channel.midiVolume = 100;
	channel.program = 3;
	strip.setChannel(channel);
	CHECK(
		strip.play({midiEvent(Type::Controller, 5, 0, 7, 20), midiEvent(Type::Program, 6, 0, 9, 0xFFFFFFFFU)}).empty());
	CHECK(strip.play({}).empty());
	channel.program = 5;
	strip.setChannel(channel);
	CHECK(midiValuesOf(strip.play({})) ==
		MidiValues{{g_controller, 0, 0, 7, 20}, {g_program, 0, 0, 9, 0xFFFFFFFFU},
			{g_program, 0, 0, 5, static_cast<uint32_t>(g_noBank)},
			{g_controller, 0, 0, 7, midi::controllerFromMidi1(100)}});
}

TEST_CASE(
	"a ramp's step of a MIDI lane at the sample where the track unmutes goes out after what the mute kept", "[unit]")
{
	// The CC 7 lane ramps from 0 to 1 over four blocks; the mute keeps its step at 256 and unmutes at its step at 320.
	RenderAutomationLane lane;
	lane.target = {AutomationTargetType::Controller, 0, 7, 0, 0};
	lane.points = {{0, 0.0, AutomationShape::Linear, 0.0}, {int64_t{4} * g_midiBlock, 1.0, AutomationShape::Step, 0.0}};
	MidiStrip strip({{0, 1.0}, {g_midiBlock + 64, 0.0}}, {lane});
	CHECK(strip.play({}).empty());
	std::vector<uint32_t> atUnmute;
	for (const std::array<uint32_t, 5>& value : midiValuesOf(strip.play({})))
		if (value[1] == 64)
			atUnmute.push_back(value[4]);
	CHECK(atUnmute == std::vector<uint32_t>{midiValueOf(0.25), midiValueOf(0.3125)});
}

TEST_CASE("what a MIDI track's mute kept fills a block whose values sent again went out before the track's own event "
		  "at that sample",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// Heard again after a move while its button muted it: the channel's program, MIDI volume and pan go out again,
	// after the track's MIDI input at that sample, and what the mute kept fills the rest of the block.
	RenderChannel channel;
	channel.type = TrackType::Midi;
	channel.format = ChannelFormat::None;
	channel.program = 3;
	channel.midiVolume = 100;
	channel.midiPan = 64;
	MidiStrip strip({});
	strip.setChannel(channel);
	CHECK(!strip.play({}).empty());
	channel.muted = true;
	channel.silent = true;
	strip.setChannel(channel);
	CHECK(strip.play({}).empty());
	strip.locate(10000);
	dropControllers(strip);
	channel.muted = false;
	channel.silent = false;
	strip.setChannel(channel);
	const graph::EventBuffer& unmuted = strip.play({midiEvent(Type::Controller, 0, 15, 1, 5)});
	CHECK(unmuted.size() == graph::g_maxEventsPerBlock);
	REQUIRE(unmuted.size() > 4);
	CHECK(unmuted[0].type == Type::Program);
	CHECK(unmuted[unmuted.size() - 1].channel == 15);
}

namespace
{
	// A MIDI track's source that adds events of its own: it passes on what it receives, then adds own, once, as a
	// sequencer adds its parts' events and, if the track isn't routed to an instrument, its chase.
	class AddingSource : public graph::Processor
	{
	public:
		void process(const graph::ProcessContext& context) noexcept override
		{
			for (const graph::ProcessEvent& event : context.eventsIn)
				context.eventsOut.add(event);
			context.eventsOut.nextSource();
			for (const graph::ProcessEvent& event : own)
				context.eventsOut.add(event);
			own.clear();
		}

		std::vector<graph::ProcessEvent> own;
	};
}

TEST_CASE("what a MIDI track's mute kept that didn't fit goes out at the start of the next block before the track's "
		  "own events there and after the values sent again there",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// A CC 20 lane on MIDI channel 16, whose value new automation in the fourth block sends again; the track's own CC
	// 99 on channel 9 there too, a kind that waits.
	RenderAutomationLane lane;
	lane.target = {AutomationTargetType::Controller, 0, 20, 15, 0};
	lane.points = {{0, 0.5, AutomationShape::Step, 0.0}};
	auto source = std::make_shared<AddingSource>();
	MidiStrip strip({{0, 1.0}, {(2 * g_midiBlock) + 10, 0.0}}, {lane}, source);
	dropControllers(strip);
	CHECK(strip.play({}).size() == graph::g_maxEventsPerBlock);
	const bool again = GENERATE(false, true);
	CAPTURE(again);
	if (again)
	{
		RenderChannel channel = strip.channel();
		channel.instrument = "another";
		strip.setChannel(channel);
	}
	source->own = {midiEvent(Type::Controller, 0, 8, 99, 5)};
	const MidiValues rest = midiValuesOf(strip.play({}));
	REQUIRE(rest.size() > 3);
	for (const std::array<uint32_t, 5>& value : rest)
		CHECK(value[1] == 0);
	if (again)
		CHECK(rest.front() == std::array<uint32_t, 5>{g_controller, 0, 15, 20, 0x80000000U});
	CHECK(rest[rest.size() - 2] == std::array<uint32_t, 5>{g_controller, 0, 0, 0, 7});
	CHECK(rest.back() == std::array<uint32_t, 5>{g_controller, 0, 8, 99, 5});
	CHECK(controllerValues(rest, 8, 99) == std::vector<uint32_t>{droppedValue(8, 99), 5});
}

TEST_CASE(
	"a MIDI track muted at the start of a block where what its mute kept still waits keeps it for unmuting", "[unit]")
{
	// Muted from the start to 10 frames into the third block, again from the start of the fourth to 20 frames into
	// the fifth.
	MidiStrip strip({{0, 1.0}, {(2 * g_midiBlock) + 10, 0.0}, {3 * g_midiBlock, 1.0}, {(4 * g_midiBlock) + 20, 0.0}});
	dropControllers(strip);
	std::vector<graph::ProcessEvent> sent;
	for (const graph::ProcessEvent& event : strip.play({}))
		sent.push_back(event);
	CHECK(sent.size() == graph::g_maxEventsPerBlock);
	CHECK(strip.play({}).empty());
	for (const graph::ProcessEvent& event : strip.play({}))
	{
		CHECK(event.offset == 20);
		sent.push_back(event);
	}
	checkDropped(sent, true);
}

TEST_CASE("a MIDI track's pedal release in a full event buffer takes the place of a value, which waits for unmuting",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// Muted from 100 to 10 frames into the second block; the sustain pedal is down.
	MidiStrip strip({{0, 0.0}, {100, 1.0}, {g_midiBlock + 10, 0.0}});
	std::vector<graph::ProcessEvent> events{midiEvent(Type::Controller, 5, 3, 64, 0xFFFFFFFFU)};
	while (events.size() < graph::g_maxEventsPerBlock)
		events.push_back(midiEvent(Type::Controller, 50, 0, 2, static_cast<uint32_t>(events.size())));
	const uint32_t last = events.back().value;
	const graph::EventBuffer& full = strip.play(events);
	REQUIRE(full.size() == graph::g_maxEventsPerBlock);
	CHECK(full[full.size() - 2].value == last - 1);
	CHECK(midiValuesOf(full).back() == std::array<uint32_t, 5>{g_controller, 100, 3, 64, 0});
	CHECK(midiValuesOf(strip.play({})) ==
		MidiValues{{g_controller, 10, 0, 2, last}, {g_controller, 10, 3, 64, 0xFFFFFFFFU}});
}

TEST_CASE("a MIDI track's mute in a full event buffer displaces a pedal press, which unmuting sends again", "[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// Muted from 100 to 10 frames into the second block. A note sounds and the block's last value presses the sustain
	// pedal: the note-off and the pedal's release take the places of the press and the last CC 2.
	MidiStrip strip({{0, 0.0}, {100, 1.0}, {g_midiBlock + 10, 0.0}});
	std::vector<graph::ProcessEvent> events{midiEvent(Type::NoteOn, 5, 3, 60)};
	while (events.size() + 1 < graph::g_maxEventsPerBlock)
		events.push_back(midiEvent(Type::Controller, 50, 0, 2, static_cast<uint32_t>(events.size())));
	const uint32_t last = events.back().value;
	events.push_back(midiEvent(Type::Controller, 90, 3, 64, 0xFFFFFFFFU));
	const graph::EventBuffer& full = strip.play(events);
	REQUIRE(full.size() == graph::g_maxEventsPerBlock);
	CHECK(full[full.size() - 3].value == last - 1);
	CHECK(full[full.size() - 2].type == Type::NoteOff);
	CHECK(midiValuesOf(full).back() == std::array<uint32_t, 5>{g_controller, 100, 3, 64, 0});
	CHECK(midiValuesOf(strip.play({})) ==
		MidiValues{{g_controller, 10, 0, 2, last}, {g_controller, 10, 3, 64, 0xFFFFFFFFU}});
}

TEST_CASE("a value that unmuting a MIDI track sent waits again where a mute in the same block takes its place in a "
		  "full event buffer",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// Muted from the start to 10 frames into the second block, from 200 frames into it to the fourth block. The mute
	// keeps a sustain pedal and CC 1, which unmuting sends; the block's own events, note-offs, fill the buffer, and the
	// pedal's release at the second mute takes CC 1's place.
	MidiStrip strip({{0, 1.0}, {g_midiBlock + 10, 0.0}, {g_midiBlock + 200, 1.0}, {3 * g_midiBlock, 0.0}});
	CHECK(strip.play({midiEvent(Type::Controller, 5, 0, 64, 0xFFFFFFFFU), midiEvent(Type::Controller, 6, 0, 1, 77)})
			.empty());
	std::vector<graph::ProcessEvent> offs;
	for (size_t i = 0; i + 2 < graph::g_maxEventsPerBlock; ++i)
		offs.push_back(
			midiEvent(Type::NoteOff, 20, static_cast<uint8_t>(5 + (i / 128)), static_cast<uint8_t>(i % 128)));
	const MidiValues full = midiValuesOf(strip.play(offs));
	CHECK(full == MidiValues{{g_controller, 10, 0, 64, 0xFFFFFFFFU}, {g_controller, 200, 0, 64, 0}});
	CHECK(strip.play({}).empty());
	CHECK(
		midiValuesOf(strip.play({})) == MidiValues{{g_controller, 0, 0, 1, 77}, {g_controller, 0, 0, 64, 0xFFFFFFFFU}});
}

TEST_CASE(
	"a MIDI track soloed out or disabled when playback moved forgets what its mute kept of its whole chase", "[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// Its parts weren't in the sequence: its own chase has every kind, CC 1 and CC 2 too.
	RenderChannel channel;
	channel.type = TrackType::Midi;
	channel.format = ChannelFormat::None;
	channel.midiVolume = 100;
	MidiStrip strip({});
	auto chaser = std::make_shared<MidiSequencer>();
	MidiChase chase;
	chase.controllers = true;
	chaser->setChase(chase);
	std::vector<graph::ProcessEvent> kinds;
	for (const uint32_t kind : channelChaseKinds(channel))
		kinds.push_back(chaseKindEvent(kind));
	strip.strip().chasedWhenHeard(std::move(kinds), chaser);
	auto chased = std::make_shared<graph::EventBuffer>(graph::g_maxEventsPerBlock);
	strip.strip().chaseFrom(chased);
	strip.setChannel(channel);
	CHECK(!strip.play({}).empty());
	channel.muted = true;
	channel.silent = true;
	channel.quiet = true;
	strip.setChannel(channel);
	CHECK(strip.play({}).empty());
	strip.locate(10000);
	// The track's MIDI input into the mute.
	CHECK(strip
			.play({midiEvent(Type::Controller, 5, 0, 7, 1), midiEvent(Type::Controller, 6, 0, 1, 2),
				midiEvent(Type::Controller, 7, 0, 2, 3)})
			.empty());
	channel.muted = false;
	channel.silent = false;
	channel.quiet = false;
	strip.setChannel(channel);
	for (const uint8_t number : {uint8_t{7}, uint8_t{1}, uint8_t{2}})
		chased->add(midiEvent(Type::Controller, 0, 0, number, 9));
	const MidiValues unmuted = midiValuesOf(strip.play({}));
	chased->clear();
	CHECK(unmuted == MidiValues{{g_controller, 0, 0, 7, midi::controllerFromMidi1(100)}});
}

TEST_CASE("a MIDI track that isn't routed to an instrument, heard again, forgets what its mute kept of the kinds its "
		  "sequencer chases into its events",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	RenderChannel channel;
	channel.type = TrackType::Midi;
	channel.format = ChannelFormat::None;
	channel.midiVolume = 100;
	// Without chasing controllers, nothing is chased, and what the mute kept of CC 7 wins over the channel's.
	const bool chasing = GENERATE(true, false);
	CAPTURE(chasing);
	auto source = std::make_shared<AddingSource>();
	MidiStrip strip({}, {}, source);
	auto chaser = std::make_shared<MidiSequencer>();
	MidiChase chase;
	chase.controllers = chasing;
	chaser->setChase(chase);
	std::vector<graph::ProcessEvent> kinds;
	for (const uint32_t kind : channelChaseKinds(channel))
		kinds.push_back(chaseKindEvent(kind));
	strip.strip().chasedWhenHeard(std::move(kinds), chaser);
	strip.setChannel(channel);
	CHECK(!strip.play({}).empty());
	channel.muted = true;
	channel.silent = true;
	channel.quiet = true;
	strip.setChannel(channel);
	CHECK(strip.play({}).empty());
	strip.locate(10000);
	// The track's MIDI input into the mute: CC 7, which the channel sends, CC 1, which the chase sends, and CC 2.
	CHECK(strip
			.play({midiEvent(Type::Controller, 5, 0, 7, 1), midiEvent(Type::Controller, 6, 0, 1, 2),
				midiEvent(Type::Controller, 7, 0, 2, 3)})
			.empty());
	channel.muted = false;
	channel.silent = false;
	channel.quiet = false;
	strip.setChannel(channel);
	const std::array<uint32_t, 5> volume{g_controller, 0, 0, 7, midi::controllerFromMidi1(100)};
	if (!chasing)
	{
		CHECK(midiValuesOf(strip.play({})) ==
			MidiValues{volume, {g_controller, 0, 0, 7, 1}, {g_controller, 0, 0, 1, 2}, {g_controller, 0, 0, 2, 3}});
		return;
	}
	source->own = {midiEvent(Type::Controller, 0, 0, 7, 50), midiEvent(Type::Controller, 0, 0, 1, 9)};
	// The channel's MIDI volume, CC 2, which only the mute kept, then the chase.
	CHECK(midiValuesOf(strip.play({})) ==
		MidiValues{volume, {g_controller, 0, 0, 2, 3}, {g_controller, 0, 0, 7, 50}, {g_controller, 0, 0, 1, 9}});
}

TEST_CASE("a MIDI track of another project on the channel releases the pedals the old one held down", "[unit]")
{
	using Type = graph::ProcessEvent::Type;
	MidiStrip strip({});
	strip.strip().playsProject(1);
	constexpr uint32_t half = 0x40000000U;
	CHECK(midiValuesOf(strip.play(
			  {midiEvent(Type::Controller, 10, 0, 64, 0xFFFFFFFFU), midiEvent(Type::Controller, 20, 2, 69, half)})) ==
		MidiValues{{g_controller, 10, 0, 64, 0xFFFFFFFFU}, {g_controller, 20, 2, 69, half}});
	SECTION("the same project")
	{
		CHECK(strip.play({midiEvent(Type::Controller, 0, 0, 1, 5)}).size() == 1);
	}
	SECTION("another project")
	{
		// Before the new track's own events, also a pedal at the block's start.
		strip.strip().playsProject(2);
		CHECK(midiValuesOf(strip.play({midiEvent(Type::Controller, 0, 0, 64, 0xFFFFFFFFU)})) ==
			MidiValues{
				{g_controller, 0, 0, 64, 0}, {g_controller, 0, 2, 69, 0}, {g_controller, 0, 0, 64, 0xFFFFFFFFU}});
		CHECK(strip.play({}).empty());
	}
	SECTION("another project in a full block")
	{
		// The releases take the places of the block's last two values, before its note-off: they wait, and the later
		// one goes out in the next block.
		strip.strip().playsProject(2);
		std::vector<graph::ProcessEvent> events;
		while (events.size() + 1 < graph::g_maxEventsPerBlock)
			events.push_back(midiEvent(Type::Controller, 10, 0, 2, static_cast<uint32_t>(events.size())));
		const uint32_t last = events.back().value;
		events.push_back(midiEvent(Type::NoteOff, 20, 1, 60));
		const graph::EventBuffer& full = strip.play(events);
		REQUIRE(full.size() == graph::g_maxEventsPerBlock);
		CHECK(full[full.size() - 2].value == last - 2);
		CHECK(midiValuesOf(strip.play({})) == MidiValues{{g_controller, 0, 0, 2, last}});
	}
	SECTION("another project in a full block that presses a pedal and releases it")
	{
		// The releases take the places of the block's last CC 2 and of a press of the sustain pedal, which the new
		// track releases after it in the block: the release replaces the press, which doesn't go out in the next block.
		strip.strip().playsProject(2);
		std::vector<graph::ProcessEvent> events;
		while (events.size() + 2 < graph::g_maxEventsPerBlock)
			events.push_back(midiEvent(Type::Controller, 10, 0, 2, static_cast<uint32_t>(events.size())));
		const uint32_t last = events.back().value;
		events.push_back(midiEvent(Type::Controller, 15, 3, 64, 0xFFFFFFFFU));
		events.push_back(midiEvent(Type::Controller, 20, 3, 64, 0));
		const graph::EventBuffer& full = strip.play(events);
		REQUIRE(full.size() == graph::g_maxEventsPerBlock);
		CHECK(midiValuesOf(full).back() == std::array<uint32_t, 5>{g_controller, 20, 3, 64, 0});
		CHECK(midiValuesOf(strip.play({})) == MidiValues{{g_controller, 0, 0, 2, last}});
	}
}

TEST_CASE("the values a MIDI track's mute keeps wait as a list in the order of their latest events", "[unit]")
{
	using Type = graph::ProcessEvent::Type;
	DroppedMidi dropped;
	const auto sendAll = [&dropped](size_t room)
	{
		MidiValues sent;
		dropped.send(7,
			[&sent, &room](const graph::ProcessEvent& event)
			{
				if (room == 0)
					return false;
				--room;
				sent.push_back(
					{static_cast<uint32_t>(event.type), event.offset, event.channel, event.key, event.value});
				return true;
			});
		return sent;
	};
	CHECK(!dropped.waiting());
	dropped.drop(midiEvent(Type::NoteOn, 0, 0, 60)); // not kept
	CHECK(!dropped.waiting());
	for (uint8_t number = 1; number <= 5; ++number)
		dropped.drop(midiEvent(Type::Controller, 0, 0, number, number));
	// The first, a middle and the last one forgotten; CC 2 dropped again moves to the end.
	for (const uint8_t number : {uint8_t{1}, uint8_t{3}, uint8_t{5}})
		dropped.forget(midiEvent(Type::Controller, 0, 0, number));
	dropped.drop(midiEvent(Type::Controller, 0, 0, 2, 20));
	dropped.drop(midiEvent(Type::Program, 0, 1, 7, 2));
	dropped.drop(midiEvent(Type::PitchBend, 0, 2, 0, 1234));
	dropped.drop(midiEvent(Type::ChannelPressure, 0, 15, 0, 99));
	// A send that stops halfway leaves the rest waiting, in their order.
	CHECK(sendAll(2) == MidiValues{{g_controller, 7, 0, 4, 4}, {g_controller, 7, 0, 2, 20}});
	CHECK(dropped.waiting());
	CHECK(sendAll(10) ==
		MidiValues{{g_program, 7, 1, 7, 2}, {static_cast<uint32_t>(Type::PitchBend), 7, 2, 0, 1234},
			{static_cast<uint32_t>(Type::ChannelPressure), 7, 15, 0, 99}});
	CHECK(!dropped.waiting());
	CHECK(sendAll(10).empty());
	// Cleared, nothing waits; what is dropped after it waits alone.
	dropped.drop(midiEvent(Type::Controller, 0, 0, 9, 1));
	dropped.drop(midiEvent(Type::Controller, 0, 0, 10, 2));
	dropped.clear();
	CHECK(!dropped.waiting());
	dropped.drop(midiEvent(Type::Controller, 0, 0, 10, 3));
	CHECK(sendAll(10) == MidiValues{{g_controller, 7, 0, 10, 3}});
}

TEST_CASE(
	"a MIDI lane whose new points change its value where a mute lane unmutes at a block's first sample sends that "
	"value after what the mute kept",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// The mute lane unmutes at the start of the third block. The CC 7 lane steps to 0.5 at 100, and the track's own CC
	// 7 at 300, later, plays into the mute. In the third block, new points either change the lane's value there, only
	// add a point after it, or are those of a lane that the channel didn't have before.
	enum class Edit : uint8_t
	{
		Change,
		AddAfter,
		NewLane
	};
	const Edit change = GENERATE(Edit::Change, Edit::AddAfter, Edit::NewLane);
	CAPTURE(static_cast<int>(change));
	RenderAutomationLane lane;
	lane.target = {AutomationTargetType::Controller, 0, 7, 0, 0};
	lane.points = {{0, 0.0, AutomationShape::Step, 0.0}, {100, 0.5, AutomationShape::Step, 0.0}};
	MidiStrip strip({{0, 1.0}, {2 * g_midiBlock, 0.0}},
		change == Edit::NewLane ? std::vector<RenderAutomationLane>{} : std::vector<RenderAutomationLane>{lane});
	CHECK(strip.play({}).empty());
	CHECK(strip.play({midiEvent(Type::Controller, 300 - g_midiBlock, 0, 7, 20)}).empty());
	RenderChannel channel = strip.channel();
	if (change == Edit::NewLane)
		channel.automation.push_back(lane);
	std::vector<RenderAutomationPoint>& points = channel.automation.back().points;
	if (change == Edit::Change)
		points[1].value = 0.75;
	else if (change == Edit::AddAfter)
		points.push_back({5000, 1.0, AutomationShape::Step, 0.0});
	strip.setChannel(channel);
	// The lane's new value goes out after the track's CC 7 and wins; a value it had before goes out again before it.
	std::vector<uint32_t> expected{midiValueOf(0.5), 20};
	if (change == Edit::Change)
		expected = {20, midiValueOf(0.75)};
	else if (change == Edit::NewLane)
		expected = {20, midiValueOf(0.5)};
	CHECK(controllerValues(midiValuesOf(strip.play({})), 0, 7) == expected);
}

TEST_CASE("a ramp's step of a MIDI lane at the first sample of a block that sends the values again, where a mute lane "
		  "unmutes, goes out after what the mute kept",
	"[unit]")
{
	// The CC 7 lane ramps from 0 to 1 over four blocks; the mute keeps its step at 448, and unmutes at the start of the
	// third block, at its step at 512, where new automation (another instrument) sends the values again.
	RenderAutomationLane lane;
	lane.target = {AutomationTargetType::Controller, 0, 7, 0, 0};
	lane.points = {{0, 0.0, AutomationShape::Linear, 0.0}, {int64_t{4} * g_midiBlock, 1.0, AutomationShape::Step, 0.0}};
	MidiStrip strip({{0, 1.0}, {2 * g_midiBlock, 0.0}}, {lane});
	CHECK(strip.play({}).empty());
	CHECK(strip.play({}).empty());
	RenderChannel channel = strip.channel();
	channel.instrument = "another";
	strip.setChannel(channel);
	std::vector<uint32_t> atUnmute;
	for (const std::array<uint32_t, 5>& value : midiValuesOf(strip.play({})))
		if (value[1] == 0 && value[0] == g_controller && value[3] == 7)
			atUnmute.push_back(value[4]);
	CHECK(atUnmute == std::vector<uint32_t>{midiValueOf(0.4375), midiValueOf(0.5)});
}

TEST_CASE("unmuting a MIDI track while the transport stands sends what its mute kept before a MIDI volume set with it",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	RenderChannel channel;
	channel.type = TrackType::Midi;
	channel.format = ChannelFormat::None;
	channel.midiVolume = 100;
	MidiStrip strip({});
	strip.setChannel(channel);
	CHECK(!strip.playStopped({}).empty());
	channel.muted = true;
	channel.silent = true;
	strip.setChannel(channel);
	CHECK(strip.playStopped({}).empty());
	CHECK(strip.playStopped({midiEvent(Type::Controller, 5, 0, 7, 20)}).empty()); // the MIDI input into the mute
	// One change: unmuted with a new MIDI volume, which is later than what the mute kept.
	channel.muted = false;
	channel.silent = false;
	channel.midiVolume = 90;
	strip.setChannel(channel);
	CHECK(controllerValues(midiValuesOf(strip.playStopped({})), 0, 7) ==
		std::vector<uint32_t>{20, midi::controllerFromMidi1(90)});
}

TEST_CASE(
	"a MIDI automation lane that a program set where a mute lane unmutes brings along goes out after what the mute "
	"kept",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// A CC 1 lane at 0.5 from the start; the track's CC 1 plays into the mute, which unmutes at the third block.
	RenderAutomationLane lane;
	lane.target = {AutomationTargetType::Controller, 0, 1, 0, 0};
	lane.points = {{0, 0.5, AutomationShape::Step, 0.0}};
	MidiStrip strip({{0, 1.0}, {2 * g_midiBlock, 0.0}}, {lane});
	CHECK(strip.play({}).empty());
	CHECK(strip.play({midiEvent(Type::Controller, 5, 0, 1, 20)}).empty());
	RenderChannel channel = strip.channel();
	channel.program = 5;
	strip.setChannel(channel);
	const MidiValues unmuted = midiValuesOf(strip.play({}));
	CHECK(controllerValues(unmuted, 0, 1) == std::vector<uint32_t>{20, midiValueOf(0.5)});
	REQUIRE(!unmuted.empty());
	CHECK(unmuted.back() == std::array<uint32_t, 5>{g_controller, 0, 0, 1, midiValueOf(0.5)});
}

TEST_CASE("a MIDI track whose mute lane mutes where playback jumps to releases the pedals it had down before the jump "
		  "without keeping them",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// The mute lane mutes from 1000 to 2000; the sustain pedal goes down at 10, before it. Playback goes on into the
	// mute, jumps into it, or stops and is located into it while the transport stands.
	enum class Into : uint8_t
	{
		PlayingOn,
		Jump,
		LocateStopped
	};
	const Into into = GENERATE(Into::PlayingOn, Into::Jump, Into::LocateStopped);
	CAPTURE(static_cast<int>(into));
	const bool jump = into != Into::PlayingOn;
	MidiStrip strip({{0, 0.0}, {1000, 1.0}, {2000, 0.0}});
	CHECK(midiValuesOf(strip.play({midiEvent(Type::Controller, 10, 0, 64, 0xFFFFFFFFU)})) ==
		MidiValues{{g_controller, 10, 0, 64, 0xFFFFFFFFU}});
	if (into == Into::LocateStopped)
	{
		CHECK(strip.playStopped({}).empty()); // stopped where playback ended
		strip.locate(int64_t{4} * g_midiBlock);
		// The locate's mute releases the pedal while the transport stands.
		CHECK(midiValuesOf(strip.playStopped({})) == MidiValues{{g_controller, 0, 0, 64, 0}});
		// Unmuted there while it still stands (starting playback would be a jump of its own): the pedal isn't
		// pressed again, as at a jump.
		RenderChannel channel = strip.channel();
		std::vector<RenderAutomationPoint>& mute = channel.automation.front().points;
		mute.insert(mute.begin() + 2, {int64_t{4} * g_midiBlock, 0.0, AutomationShape::Step, 0.0});
		strip.setChannel(channel);
		CHECK(strip.playStopped({}).empty());
		return;
	}
	if (jump)
		strip.locate(int64_t{4} * g_midiBlock);
	else
		for (int block = 1; block < 4; ++block)
			strip.play({});
	// The block from 1024: the jump's mute releases the pedal at its start; playing on, the mute at 1000 did.
	CHECK(midiValuesOf(strip.play({})) == (jump ? MidiValues{{g_controller, 0, 0, 64, 0}} : MidiValues{}));
	CHECK(strip.play({}).empty());
	CHECK(strip.play({}).empty());
	// Unmuting at 2000 presses the pedal again only where the mute released it while playing on: at the jump, the
	// chase sets what is down where playback lands.
	CHECK(midiValuesOf(strip.play({})) ==
		(jump ? MidiValues{} : MidiValues{{g_controller, 2000 - (7 * g_midiBlock), 0, 64, 0xFFFFFFFFU}}));
}

TEST_CASE("automation that changes only whether a MIDI or instrument track is soloed out or disabled sends no value "
		  "again",
	"[unit]")
{
	const TrackType type = GENERATE(TrackType::Midi, TrackType::Instrument);
	CAPTURE(static_cast<int>(type));
	RenderChannel channel;
	channel.type = type;
	channel.format = type == TrackType::Midi ? ChannelFormat::None : ChannelFormat::Stereo;
	channel.midiVolume = 100;
	channel.muted = true;
	channel.silent = type == TrackType::Midi;
	AutomationPlayer player;
	graph::EventBuffer source(graph::g_maxEventsPerBlock);
	graph::EventBuffer fader(graph::g_maxEventsPerBlock);
	graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
	int64_t position = 0;
	// Plays a block; returns how many events the automation sent.
	const auto play = [&]
	{
		source.clear();
		fader.clear();
		const graph::TransportSegment at{0, 64, position};
		player.play({true, position, &at, 1}, {}, {}, source, fader, plugins);
		position += 64;
		return source.size() + fader.size();
	};
	player.setAutomation(channelAutomation(channel, 6.0));
	CHECK(play() > 0);
	CHECK(play() == 0);
	// Soloed out and back: the mute and the other values aren't sent again.
	channel.quiet = true;
	channel.silent = true;
	player.setAutomation(channelAutomation(channel, 6.0));
	CHECK(player.latest().quiet);
	CHECK(play() == 0);
	channel.quiet = false;
	channel.silent = type == TrackType::Midi;
	player.setAutomation(channelAutomation(channel, 6.0));
	CHECK(play() == 0);
	// Playback ran while it was soloed out: the instrument track is chased now; the MIDI track, which its button still
	// mutes, once it is heard.
	CHECK(player.heardNow() == (type == TrackType::Midi ? HeardAgain::No : HeardAgain::Quiet));
}

TEST_CASE(
	"a MIDI track heard again after a jump while only its button muted it is chased as muted, not soloed out", "[unit]")
{
	RenderChannel channel;
	channel.type = TrackType::Midi;
	channel.format = ChannelFormat::None;
	channel.midiVolume = 100;
	AutomationPlayer player;
	graph::EventBuffer source(graph::g_maxEventsPerBlock);
	graph::EventBuffer fader(graph::g_maxEventsPerBlock);
	graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
	int64_t position = 0;
	const auto play = [&](int64_t frames, bool jump)
	{
		source.clear();
		fader.clear();
		const int64_t at = jump ? position + 1000 : position;
		const graph::TransportSegment segment{0, static_cast<uint32_t>(frames), at};
		player.play({true, at, &segment, 1}, {}, {}, source, fader, plugins);
		position = at + frames;
	};
	// Soloed out at a move: heard again, it is chased in full.
	channel.quiet = true;
	channel.silent = true;
	player.setAutomation(channelAutomation(channel, 6.0));
	play(64, false);
	channel.quiet = false;
	channel.muted = true;
	channel.silent = true;
	player.setAutomation(channelAutomation(channel, 6.0));
	// A jump while only its button mutes it, then heard again: only its channel's kinds are chased.
	play(64, true);
	channel.muted = false;
	channel.silent = false;
	player.setAutomation(channelAutomation(channel, 6.0));
	play(64, false);
	CHECK(player.heardNow() == HeardAgain::Muted);
}

TEST_CASE(
	"a MIDI track's mute button reaches its instrument's chase with the automation that its strip plays", "[unit]")
{
	const TrackType type = GENERATE(TrackType::Midi, TrackType::Instrument);
	CAPTURE(type);
	RenderChannel channel;
	channel.type = type;
	channel.format = type == TrackType::Midi ? ChannelFormat::None : ChannelFormat::Stereo;
	AutomationPlayer player;
	const std::shared_ptr<const std::atomic<bool>> buttonMuted = player.buttonMuted();
	REQUIRE(buttonMuted);
	graph::EventBuffer source(graph::g_maxEventsPerBlock);
	graph::EventBuffer fader(graph::g_maxEventsPerBlock);
	graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
	const auto play = [&](bool playing)
	{
		const graph::TransportSegment segment{0, 64, 0};
		player.play({playing, 0, &segment, playing ? size_t{1} : size_t{0}}, {}, {}, source, fader, plugins);
	};
	player.setAutomation(channelAutomation(channel, 6.0));
	play(true);
	CHECK(!buttonMuted->load());

	// Set while no block played: the flag changes in the block that plays the automation, not before.
	channel.muted = true;
	channel.silent = true;
	player.setAutomation(channelAutomation(channel, 6.0));
	CHECK(!buttonMuted->load());
	play(true);
	CHECK(buttonMuted->load() == (type == TrackType::Midi)); // an instrument track's instrument chases itself
	// Soloed out as well, also while stopped.
	channel.quiet = true;
	player.setAutomation(channelAutomation(channel, 6.0));
	play(false);
	CHECK(buttonMuted->load() == (type == TrackType::Midi));

	// Unmuted, as also where a mute lane takes over from the button (RenderChannel::muted is off while one plays).
	channel.muted = false;
	channel.quiet = false;
	channel.silent = false;
	player.setAutomation(channelAutomation(channel, 6.0));
	CHECK(buttonMuted->load() == (type == TrackType::Midi));
	play(false);
	CHECK(!buttonMuted->load());
}

TEST_CASE("a MIDI track heard again after a move forgets what its mute kept of its channel's pitch bend lane and of a "
		  "controller lane on another MIDI channel",
	"[unit]")
{
	using Type = graph::ProcessEvent::Type;
	// The channel's lanes: pitch bend on MIDI channel 3 and CC 20 on channel 5. The mute keeps the track's pitch bend
	// there, its CC 20 and its CC 21 on channel 5, which no lane sends.
	RenderChannel channel;
	channel.type = TrackType::Midi;
	channel.format = ChannelFormat::None;
	RenderAutomationLane bend;
	bend.target = {AutomationTargetType::PitchBend, 0, 0, 2, 0};
	bend.points = {{0, 0.5, AutomationShape::Step, 0.0}};
	RenderAutomationLane controller;
	controller.target = {AutomationTargetType::Controller, 0, 20, 4, 0};
	controller.points = {{0, 0.25, AutomationShape::Step, 0.0}};
	channel.automation = {bend, controller};
	MidiStrip strip({});
	auto chaser = std::make_shared<MidiSequencer>();
	MidiChase chase;
	chase.controllers = true;
	chase.pitchBend = true;
	chaser->setChase(chase);
	std::vector<graph::ProcessEvent> kinds;
	for (const uint32_t kind : channelChaseKinds(channel))
		kinds.push_back(chaseKindEvent(kind));
	CHECK(kinds.size() == 2);
	strip.strip().chasedWhenHeard(std::move(kinds), chaser);
	strip.setChannel(channel);
	CHECK(!strip.play({}).empty());
	channel.muted = true;
	channel.silent = true;
	strip.setChannel(channel);
	CHECK(strip.play({}).empty());
	strip.locate(10000);
	CHECK(strip
			.play({midiEvent(Type::PitchBend, 5, 2, 0, 1234), midiEvent(Type::Controller, 6, 4, 20, 2),
				midiEvent(Type::Controller, 7, 4, 21, 3)})
			.empty());
	channel.muted = false;
	channel.silent = false;
	strip.setChannel(channel);
	// The lanes' values, which the chase follows, then CC 21 alone of what the mute kept.
	CHECK(midiValuesOf(strip.play({})) ==
		MidiValues{{static_cast<uint32_t>(Type::PitchBend), 0, 2, 0, midiValueOf(0.5)},
			{g_controller, 0, 4, 20, midiValueOf(0.25)}, {g_controller, 0, 4, 21, 3}});
}

namespace
{
	// The automation panel's Settings page (reference manual pp. 893-894): the settings automation.get returns and
	// automation.set changes, all of them the user's, not the project's, like followsEvents.
	Json panelDefaults()
	{
		return {{"followsEvents", false}, {"virginTerritory", false}, {"writeMode", "latch"}, {"trim", false},
			{"fillToPunch", false}, {"fillToStart", false}, {"fillToEnd", false}, {"fillLoop", false},
			{"fillGaps", false}, {"fillToPunchOnce", false}, {"fillToStartOnce", false}, {"fillToEndOnce", false},
			{"fillLoopOnce", false}, {"fillGapsOnce", false}, {"suspendRead", Json::array()},
			{"suspendWrite", Json::array()}, {"showDataOnTracks", true}, {"continueOnTransportJump", false},
			{"revealOnWrite", false}, {"lastTouchedParameter", "off"}, {"returnTime", 0.0}, {"reductionLevel", 50.0},
			{"spikeDetectionRange", 0.0}, {"freezeTrim", "manually"}, {"writingLanes", Json::array()},
			{"writingDeltas", Json::array()}};
	}

	ObjectId linearAudioTrack(Client& client)
	{
		const ObjectId track = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
		run(client, "track.set", {{"track", track}, {"timeBase", "linear"}});
		return track;
	}

	ObjectId volumeLane(Client& client, ObjectId track, std::initializer_list<std::pair<int64_t, double>> points)
	{
		const ObjectId lane =
			idOf(run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}}), "lane");
		Json list = Json::array();
		for (const auto& [position, value] : points)
			list.push_back({{"position", position}, {"value", value}});
		run(client, "automationPoint.add", {{"lane", lane}, {"points", std::move(list)}});
		return lane;
	}
}

TEST_CASE("the automation panel's settings ride on automation.get and automation.set", "[unit]")
{
	Engine engine;
	Client client(engine);
	CHECK(run(client, "automation.get") == panelDefaults());

	// Every one of them changes, and comes back in automation.get and in automation.set's result.
	const Json set = run(client, "automation.set",
		{{"showDataOnTracks", false}, {"continueOnTransportJump", true}, {"revealOnWrite", true},
			{"lastTouchedParameter", "atTop"}, {"returnTime", 0.5}, {"reductionLevel", 80.0},
			{"spikeDetectionRange", 120.0}, {"freezeTrim", "onPassEnd"}});
	CHECK(set.at("showDataOnTracks") == false);
	CHECK(set.at("continueOnTransportJump") == true);
	CHECK(set.at("revealOnWrite") == true);
	CHECK(set.at("lastTouchedParameter") == "atTop");
	CHECK(set.at("returnTime") == 0.5);
	CHECK(set.at("reductionLevel") == 80.0);
	CHECK(set.at("spikeDetectionRange") == 120.0);
	CHECK(set.at("freezeTrim") == "onPassEnd");
	CHECK(run(client, "automation.get") == set);

	// Each one on its own, leaving the others.
	CHECK(run(client, "automation.set", {{"lastTouchedParameter", "nextAutomationTrack"}}).at("lastTouchedParameter") ==
		"nextAutomationTrack");
	CHECK(run(client, "automation.get").at("reductionLevel") == 80.0);

	// Out of range, of the enum or of the type: refused, and the settings stay as they were.
	CHECK_THAT(reject(client, "automation.set", {{"returnTime", -0.1}}), ContainsSubstring("returnTime"));
	CHECK_THAT(reject(client, "automation.set", {{"returnTime", 11.0}}), ContainsSubstring("returnTime"));
	CHECK_THAT(reject(client, "automation.set", {{"reductionLevel", 101.0}}), ContainsSubstring("reductionLevel"));
	CHECK_THAT(reject(client, "automation.set", {{"reductionLevel", -1.0}}), ContainsSubstring("reductionLevel"));
	CHECK_THAT(
		reject(client, "automation.set", {{"spikeDetectionRange", 201.0}}), ContainsSubstring("spikeDetectionRange"));
	CHECK_THAT(reject(client, "automation.set", {{"lastTouchedParameter", "somewhere"}}),
		ContainsSubstring("lastTouchedParameter"));
	CHECK_THAT(reject(client, "automation.set", {{"freezeTrim", "auto"}}), ContainsSubstring("freezeTrim"));
	CHECK_THAT(reject(client, "automation.set", {{"showDataOnTracks", "yes"}}), ContainsSubstring("showDataOnTracks"));
	CHECK(run(client, "automation.get").at("lastTouchedParameter") == "nextAutomationTrack");
	CHECK(run(client, "automation.get").at("reductionLevel") == 80.0);

	// They are settings, not undo steps, and the project's (reference manual p. 893): a change modifies it, and the
	// same values again don't.
	const Json revision = run(client, "project.revision");
	const size_t steps = run(client, "history.get").at("steps").size();
	const Json changed = {{"returnTime", 1.0}, {"reductionLevel", 0.0}, {"freezeTrim", "onLeavingTrimMode"},
		{"lastTouchedParameter", "off"}, {"showDataOnTracks", true}, {"continueOnTransportJump", false},
		{"revealOnWrite", false}, {"spikeDetectionRange", 200.0}};
	run(client, "automation.set", changed);
	CHECK(run(client, "history.get").at("steps").size() == steps);
	const Json modified = run(client, "project.revision");
	CHECK(modified.at("revision").get<uint64_t>() > revision.at("revision").get<uint64_t>());
	CHECK(modified.at("modified") == true);
	run(client, "automation.set", changed);
	CHECK(run(client, "project.revision") == modified);

	// Saved with the project, and read back from it; a new project starts with the defaults, and one saved before
	// they were the project's has them too.
	const Json saved = toJson(projectFromJson(run(client, "project.get")));
	CHECK(saved.at("automationSettings").at("freezeTrim") == "onLeavingTrimMode");
	CHECK(saved.at("automationSettings").at("spikeDetectionRange") == 200.0);
	run(client, "project.new");
	CHECK(run(client, "automation.get") == panelDefaults());
	const Project loaded = projectFromJson(saved);
	CHECK(loaded.automationSettings.returnTime == 1.0);
	CHECK(loaded.automationSettings.lastTouchedParameter == "off");
	CHECK(!loaded.automationSettings.continueOnTransportJump);
	Json older = saved;
	older.erase("automationSettings");
	CHECK(projectFromJson(older).automationSettings.reductionLevel == 50.0);
	// Values out of range or unknown in a file fall back to the defaults.
	older["automationSettings"] = {{"reductionLevel", 300.0}, {"freezeTrim", "sometimes"}, {"showDataOnTracks", 1}};
	const AutomationSettings fallback = projectFromJson(older).automationSettings;
	CHECK(fallback.reductionLevel == 50.0);
	CHECK(fallback.freezeTrim == "manually");
	CHECK(fallback.showDataOnTracks);
	run(client, "automation.set", changed);

	// A transaction that fails leaves them as they were.
	const std::string error = reject(client, "history.transaction",
		{{"description", "Settings"},
			{"commands",
				{{{"command", "automation.set"}, {"parameters", {{"returnTime", 2.0}}}},
					{{"command", "track.remove"}, {"parameters", {{"track", 12345}}}}}}});
	CHECK_THAT(error, ContainsSubstring("commands[1]"));
	CHECK(run(client, "automation.get").at("returnTime") == 1.0);
	run(client, "automation.set", {{"returnTime", 0.0}});
}

TEST_CASE("parameter.set records the last touched parameters, most recent first", "[unit]")
{
	Engine engine;
	Client client(engine);
	std::vector<Event> heard;
	std::mutex mutex;
	const Listener listener(engine,
		[&](const Event& event)
		{
			const std::scoped_lock lock(mutex);
			heard.push_back(event);
		});

	const ObjectId track = linearAudioTrack(client);
	const ObjectId channel = channelOf(client, track);
	CHECK(run(client, "automation.touched").at("touched").empty());

	run(client, "parameter.set", {{"channel", channel}, {"target", {{"type", "volume"}}}, {"value", -6.0}});
	run(client, "parameter.set", {{"channel", channel}, {"target", {{"type", "pan"}}}, {"value", 0.5}});
	// The same parameter again moves to the front, not a second entry.
	run(client, "parameter.set", {{"channel", channel}, {"target", {{"type", "volume"}}}, {"value", -3.0}});

	const Json touched = run(client, "automation.touched").at("touched");
	REQUIRE(touched.size() == 2);
	CHECK(touched.at(0).at("track") == track);
	CHECK(touched.at(0).at("channel") == channel);
	CHECK(touched.at(0).at("target") == Json{{"type", "volume"}});
	CHECK(touched.at(1).at("target") == Json{{"type", "pan"}});

	// Every parameter.set brought the list along in its automation.touched event.
	{
		const std::scoped_lock lock(mutex);
		size_t events = 0;
		for (const Event& event : heard)
			if (event.name == "automation.touched")
			{
				++events;
				CHECK(event.data.at("touched").size() >= 1);
			}
		CHECK(events == 3);
	}

	// A MIDI remote control's set, which has no release, says so in the event.
	{
		const std::scoped_lock lock(mutex);
		heard.clear();
	}
	run(client, "parameter.set",
		{{"channel", channel}, {"target", {{"type", "pan"}}}, {"value", 0.5}, {"held", false}});
	{
		const std::scoped_lock lock(mutex);
		const auto event = std::find_if(
			heard.begin(), heard.end(), [](const Event& each) { return each.name == "automation.touched"; });
		REQUIRE(event != heard.end());
		CHECK(event->data.value("held", true) == false);
	}

	// At most sixteen, the last one set first: the channel strip's parameters give more than that.
	const Json parameters = run(client, "parameter.list", {{"channel", channel}}).at("parameters");
	REQUIRE(parameters.size() > 16);
	for (const Json& parameter : parameters)
		run(client, "parameter.set",
			{{"channel", channel}, {"target", parameter.at("target")}, {"value", parameter.at("default")}});
	const Json capped = run(client, "automation.touched").at("touched");
	CHECK(capped.size() == 16);
	CHECK(capped.at(0).at("target") == parameters.back().at("target"));

	// A new project starts with none.
	run(client, "project.new");
	CHECK(run(client, "automation.touched").at("touched").empty());
}

TEST_CASE("automation.delete removes lanes of tracks or cuts the automation out of a range, one undo step", "[unit]")
{
	Engine engine;
	Client client(engine);
	std::vector<Event> heard;
	std::mutex mutex;
	const Listener listener(engine,
		[&](const Event& event)
		{
			const std::scoped_lock lock(mutex);
			heard.push_back(event);
		});

	const ObjectId first = linearAudioTrack(client);
	const ObjectId second = linearAudioTrack(client);
	volumeLane(client, first, {{0, -6.0}, {1000, -12.0}, {2000, 0.0}});
	volumeLane(client, second, {{500, -3.0}, {1500, -9.0}});
	const auto pointsOf = [&](ObjectId track)
	{
		std::vector<int64_t> positions;
		const Json listed = run(client, "automationLane.list", {{"track", track}});
		for (const Json& lane : listed.at("lanes"))
			for (const Json& point : lane.at("points"))
				positions.push_back(point.at("position").get<int64_t>());
		return positions;
	};
	CHECK(pointsOf(first) == std::vector<int64_t>{0, 1000, 2000});
	CHECK(pointsOf(second) == std::vector<int64_t>{500, 1500});
	const size_t steps = run(client, "history.get").at("steps").size();

	// In a range, on every track: the automation in it is cut out as range.delete cuts it, with points holding the
	// curve's values at the range's edges; the lanes stay.
	run(client, "automation.delete", {{"start", 600}, {"end", 2000}});
	CHECK(pointsOf(first) == std::vector<int64_t>{0, 600, 2000});
	CHECK(pointsOf(second) == std::vector<int64_t>{500, 600, 2000});
	CHECK(run(client, "history.get").at("steps").size() == steps + 1); // one undo step
	{
		const std::scoped_lock lock(mutex);
		size_t changed = 0;
		for (const Event& event : heard)
			if (event.name == "automationLane.changed")
				++changed;
		CHECK(changed == 2);
	}
	run(client, "history.undo");
	CHECK(pointsOf(first) == std::vector<int64_t>{0, 1000, 2000});
	CHECK(pointsOf(second) == std::vector<int64_t>{500, 1500});
	run(client, "history.redo");
	CHECK(pointsOf(first) == std::vector<int64_t>{0, 600, 2000});

	// Of the selected tracks only.
	run(client, "automation.delete", {{"tracks", Json::array({first})}, {"start", 0}, {"end", 100000}});
	CHECK(pointsOf(first) == std::vector<int64_t>{0, 100000}); // the values at the range's edges
	CHECK(pointsOf(second) == std::vector<int64_t>{500, 600, 2000});
	CHECK(run(client, "automationLane.list", {{"track", first}}).at("lanes").size() == 1); // the lane stays
	run(client, "history.undo");

	// Whole lanes: of the given tracks, or of every track without them.
	run(client, "automation.delete", {{"tracks", Json::array({first})}});
	CHECK(run(client, "automationLane.list", {{"track", first}}).at("lanes").empty());
	CHECK(run(client, "automationLane.list", {{"track", second}}).at("lanes").size() == 1);
	{
		const std::scoped_lock lock(mutex);
		bool laneRemoved = false;
		for (const Event& event : heard)
			if (event.name == "automationLane.removed")
				laneRemoved = true;
		CHECK(laneRemoved);
	}
	run(client, "history.undo");
	CHECK(run(client, "automationLane.list", {{"track", first}}).at("lanes").size() == 1);
	run(client, "automation.delete");
	CHECK(run(client, "automationLane.list").at("lanes").empty());
	run(client, "history.undo");
	CHECK(run(client, "automationLane.list").at("lanes").size() == 2);

	// Checks.
	CHECK_THAT(reject(client, "automation.delete", {{"tracks", Json::array({12345})}}), ContainsSubstring("no track"));
	CHECK_THAT(reject(client, "automation.delete", {{"start", -1}, {"end", 10}}), ContainsSubstring("range"));
	CHECK_THAT(reject(client, "automation.delete", {{"start", 100}, {"end", 50}}), ContainsSubstring("range"));
	// A range that deletes nothing changes nothing and leaves no undo step.
	const size_t before = run(client, "history.get").at("steps").size();
	run(client, "automation.delete", {{"start", 900000}, {"end", 900001}});
	CHECK(run(client, "history.get").at("steps").size() == before);
}

TEST_CASE("automation.delete in a range holds the curve's values at the edges, and with virgin territory makes a gap",
	"[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId track = linearAudioTrack(client);
	const ObjectId lane =
		idOf(run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "pan"}}}}), "lane");
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -1.0}}, {{"position", 4000}, {"value", 1.0}}}}});
	const auto pointsOf = [&]
	{
		std::vector<std::tuple<int64_t, double, bool>> points;
		const Json listed = run(client, "automationLane.list", {{"track", track}});
		for (const Json& each : listed.at("lanes"))
			for (const Json& point : each.at("points"))
				points.emplace_back(point.at("position").get<int64_t>(), point.at("value").get<double>(),
					point.value("terminator", false));
		return points;
	};
	CHECK(pointsOf() == std::vector<std::tuple<int64_t, double, bool>>{{0, -1.0, false}, {4000, 1.0, false}});

	// A ramp across the range: the values at both edges stay what the curve had there, and outside the range the
	// curve is as it was.
	run(client, "automation.delete", {{"start", 1000}, {"end", 3000}});
	CHECK(pointsOf() ==
		std::vector<std::tuple<int64_t, double, bool>>{
			{0, -1.0, false}, {1000, -0.5, false}, {3000, 0.5, false}, {4000, 1.0, false}});
	run(client, "history.undo");
	CHECK(pointsOf() == std::vector<std::tuple<int64_t, double, bool>>{{0, -1.0, false}, {4000, 1.0, false}});

	// With virgin territory the range becomes a gap: the point at its start is a terminator.
	run(client, "automation.set", {{"virginTerritory", true}});
	run(client, "automation.delete", {{"start", 1000}, {"end", 3000}});
	CHECK(pointsOf() ==
		std::vector<std::tuple<int64_t, double, bool>>{
			{0, -1.0, false}, {1000, -0.5, true}, {3000, 0.5, false}, {4000, 1.0, false}});
}

TEST_CASE("automation.delete takes lanes instead of tracks", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId track = linearAudioTrack(client);
	std::vector<ObjectId> lanes;
	for (const char* target : {"pan", "volume"})
	{
		lanes.push_back(
			idOf(run(client, "automationLane.add", {{"track", track}, {"target", {{"type", target}}}}), "lane"));
		run(client, "automationPoint.add",
			{{"lane", lanes.back()},
				{"points", {{{"position", 0}, {"value", -1.0}}, {{"position", 4000}, {"value", 1.0}}}}});
	}
	const auto counts = [&]
	{
		std::vector<size_t> points;
		const Json listed = run(client, "automationLane.list", {{"track", track}});
		for (const Json& lane : listed.at("lanes"))
			points.push_back(lane.at("points").size());
		return points;
	};
	run(client, "automation.delete", {{"lanes", {lanes[0]}}, {"start", 1000}, {"end", 3000}});
	CHECK(counts() == std::vector<size_t>{4, 2});
	run(client, "automation.delete", {{"lanes", {lanes[0]}}});
	CHECK(counts() == std::vector<size_t>{2});
	CHECK_THAT(reject(client, "automation.delete", {{"lanes", {lanes[0]}}}), ContainsSubstring("no automation lane"));
	CHECK_THAT(reject(client, "automation.delete", {{"lanes", {lanes[1]}}, {"tracks", {track}}}),
		ContainsSubstring("tracks or lanes"));
}

namespace
{
	// A lane's points as the tests read them back: position, value, shape and curve, in the lane's order.
	struct ReadPoint
	{
		int64_t position = 0;
		double value = 0.0;
		std::string shape;
		double curve = 0.0;
	};

	std::vector<ReadPoint> pointsOf(Client& client, ObjectId track, const Json& target)
	{
		std::vector<ReadPoint> points;
		const Json lanes = run(client, "automationLane.list", {{"track", track}}).at("lanes");
		for (const Json& lane : lanes)
			if (lane.at("target") == target)
				for (const Json& point : lane.at("points"))
					points.push_back({point.at("position").get<int64_t>(), point.at("value").get<double>(),
						point.at("shape").get<std::string>(), point.value("curve", 0.0)});
		return points;
	}

	const ReadPoint* pointAt(const std::vector<ReadPoint>& points, int64_t position)
	{
		for (const ReadPoint& point : points)
			if (point.position == position)
				return &point;
		return nullptr;
	}

	// The last of the points at a position: the one that shapes the segment after it, as a lane plays them in the
	// order of their ids.
	const ReadPoint* lastPointAt(const std::vector<ReadPoint>& points, int64_t position)
	{
		const ReadPoint* found = nullptr;
		for (const ReadPoint& point : points)
			if (point.position == position)
				found = &point;
		return found;
	}

	// The gain a lane whose values are decibels (volume, a send's level, the strip's pre gain) plays at a position,
	// worked out independently of the engine: the gain moves in a straight line between linear points and along the
	// bend of a curve segment, (1 - e^(-kx)) / (1 - e^(-k)) with k = 6 * curve, in straight pieces every 64 frames
	// from the segment's start.
	double playedGain(const std::vector<ReadPoint>& points, int64_t position)
	{
		size_t next = 0;
		while (next < points.size() && points[next].position <= position)
			++next;
		if (next == 0)
			return gain(points.front().value);
		if (next == points.size())
			return gain(points.back().value);
		const ReadPoint& from = points[next - 1];
		const ReadPoint& to = points[next];
		const auto at = [&](int64_t p)
		{
			const double x = static_cast<double>(p - from.position) / static_cast<double>(to.position - from.position);
			const double k = 6.0 * from.curve;
			const double bent = std::abs(k) < 1e-9 ? x : (1.0 - std::exp(-k * x)) / (1.0 - std::exp(-k));
			return gain(from.value) + ((gain(to.value) - gain(from.value)) * bent);
		};
		if (from.shape == "step")
			return gain(from.value);
		if (from.shape == "linear")
			return at(position);
		const int64_t start = from.position + ((position - from.position) / 64 * 64);
		const int64_t end = std::min(start + 64, to.position);
		return at(start) +
			((at(end) - at(start)) * static_cast<double>(position - start) / static_cast<double>(end - start));
	}

	// The decibels the lane plays at a position.
	double playedDb(const std::vector<ReadPoint>& points, int64_t position)
	{
		return 20.0 * std::log10(playedGain(points, position));
	}

	// The played curve at every position from 0 to the last point's, outside a range, its edges included.
	std::vector<std::pair<int64_t, double>> playedOutside(
		const std::vector<ReadPoint>& points, int64_t from, int64_t to, int64_t step)
	{
		std::vector<std::pair<int64_t, double>> played;
		for (int64_t at = 0; at <= points.back().position; at += step)
			if (at <= from || at >= to)
				played.emplace_back(at, playedDb(points, at));
		return played;
	}

	// A linear audio track with a send to an effect track, and a lane of the given target with the given points on it.
	ObjectId trackWithLane(Client& client, const Json& target, const Json& points)
	{
		const ObjectId track = linearAudioTrack(client);
		const ObjectId fx = idOf(run(client, "track.add", {{"type", "effect"}, {"name", "FX"}}), "track");
		run(client, "channel.set",
			{{"channel", channelOf(client, track)},
				{"sends", {{{"send", 1}, {"destination", channelOf(client, fx)}, {"level", 0.0}}}}});
		const ObjectId lane = idOf(run(client, "automationLane.add", {{"track", track}, {"target", target}}), "lane");
		run(client, "automationPoint.add", {{"lane", lane}, {"points", points}});
		return track;
	}
}

TEST_CASE("range edits put the played value at the edges of send level and pre gain lanes", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json sendLevel = {{"type", "sendLevel"}, {"number", 1}};
	const Json preGain = {{"type", "strip"}, {"parameter", 0}};
	const ObjectId sendTrack =
		trackWithLane(client, sendLevel, {{{"position", 0}, {"value", -60.0}}, {{"position", 4000}, {"value", 0.0}}});
	const ObjectId gainTrack =
		trackWithLane(client, preGain, {{{"position", 0}, {"value", -24.0}}, {{"position", 4000}, {"value", 6.0}}});

	const auto send = [&] { return pointsOf(client, sendTrack, sendLevel); };
	const auto pre = [&] { return pointsOf(client, gainTrack, preGain); };
	// The played curves outside the range [2000, 3000], before the edit.
	const auto sendBefore = playedOutside(send(), 2000, 3000, 137);
	const auto preBefore = playedOutside(pre(), 2000, 3000, 137);

	run(client, "automation.delete", {{"start", 2000}, {"end", 3000}});

	// The points at the edges hold what the curve plays there: halfway a ramp from -60 dB to 0 dB the gain is
	// (10^-3 + 1) / 2, about -6 dB, not -30 dB (#3065).
	const double send2000 = 20.0 * std::log10((gain(-60.0) + gain(0.0)) / 2.0);
	const double send3000 = 20.0 * std::log10((gain(-60.0) + (0.75 * (gain(0.0) - gain(-60.0)))));
	const double pre2000 = 20.0 * std::log10((gain(-24.0) + gain(6.0)) / 2.0);
	const double pre3000 = 20.0 * std::log10((gain(-24.0) + (0.75 * (gain(6.0) - gain(-24.0)))));
	REQUIRE(pointAt(send(), 2000) != nullptr);
	REQUIRE(pointAt(send(), 3000) != nullptr);
	REQUIRE(pointAt(pre(), 2000) != nullptr);
	REQUIRE(pointAt(pre(), 3000) != nullptr);
	CHECK(pointAt(send(), 2000)->value == Approx(send2000).margin(1e-9));
	CHECK(pointAt(send(), 3000)->value == Approx(send3000).margin(1e-9));
	CHECK(pointAt(pre(), 2000)->value == Approx(pre2000).margin(1e-9));
	CHECK(pointAt(pre(), 3000)->value == Approx(pre3000).margin(1e-9));
	// And the curve outside the range plays as it did.
	for (const auto& [at, db] : sendBefore)
		CHECK(playedDb(send(), at) == Approx(db).margin(1e-9));
	for (const auto& [at, db] : preBefore)
		CHECK(playedDb(pre(), at) == Approx(db).margin(1e-9));

	run(client, "history.undo");
	CHECK(send().size() == 2);
	CHECK(pre().size() == 2);
}

TEST_CASE("range edits keep bent segments outside the range as they played, on both sides", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json volume = {{"type", "volume"}};
	const ObjectId track = trackWithLane(client, volume,
		{{{"position", 0}, {"value", -60.0}, {"shape", "curve"}, {"curve", 0.5}},
			{{"position", 4000}, {"value", 0.0}}});
	const auto points = [&] { return pointsOf(client, track, volume); };
	const auto original = points();
	const auto beforeAt = [&](int64_t at) { return playedDb(original, at); };
	// The played curve outside [1024, 3072], both edges on multiples of 64, so that the curve's 64-frame pieces
	// align before and after the edit.
	const auto before = playedOutside(original, 1024, 3072, 64);

	run(client, "automation.delete", {{"start", 1024}, {"end", 3072}});

	// The bend of the segment before the range goes on over what remains of it, and the one after the range too:
	// the part from a to b of a segment is the same bend with curve * (b - a) (#3065).
	REQUIRE(pointAt(points(), 0) != nullptr);
	CHECK(pointAt(points(), 0)->curve == Approx(0.5 * 1024.0 / 4000.0).margin(1e-12));
	REQUIRE(pointAt(points(), 3072) != nullptr);
	CHECK(pointAt(points(), 3072)->curve == Approx(0.5 * (4000.0 - 3072.0) / 4000.0).margin(1e-12));
	for (const auto& [at, db] : before)
		CHECK(playedDb(points(), at) == Approx(db).margin(1e-9));

	run(client, "history.undo");

	// Delete Time closes the gap: what comes after the range moves back with its events, the bent segment after the
	// range keeping its bend over its new place.
	run(client, "range.delete", {{"start", 1024}, {"end", 3072}, {"time", true}});
	REQUIRE(pointAt(points(), 0) != nullptr);
	CHECK(pointAt(points(), 0)->curve == Approx(0.5 * 1024.0 / 4000.0).margin(1e-12));
	REQUIRE(lastPointAt(points(), 1024) != nullptr); // the point at the joint, after the one the value holds with
	CHECK(lastPointAt(points(), 1024)->curve == Approx(0.5 * (4000.0 - 3072.0) / 4000.0).margin(1e-12));
	REQUIRE(pointAt(points(), 1952) != nullptr); // the point at 4000 moved back by the range's length
	for (int64_t at = 0; at < 1024; at += 64)
		CHECK(playedDb(points(), at) == Approx(beforeAt(at)).margin(1e-9));
	for (int64_t at = 1024; at <= 1952; at += 64)
		CHECK(playedDb(points(), at) == Approx(beforeAt(at + 2048)).margin(1e-9));
}

TEST_CASE("copies and pastes of send level automation keep the curve outside the pasted range as it played", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json sendLevel = {{"type", "sendLevel"}, {"number", 1}};
	const ObjectId track = trackWithLane(client, sendLevel,
		{{{"position", 0}, {"value", -60.0}, {"shape", "curve"}, {"curve", 0.5}},
			{{"position", 4000}, {"value", 0.0}}});
	const auto points = [&] { return pointsOf(client, track, sendLevel); };
	const auto original = points();
	const auto beforeAt = [&](int64_t at) { return playedDb(original, at); };

	run(client, "automation.copy", {{"tracks", {track}}, {"start", 2048}, {"end", 3072}});
	run(client, "automation.paste", {{"tracks", {track}}, {"start", 1024}, {"end", 2048}});

	// Outside the pasted range [1024, 2048] the curve plays as it did, on both sides, with the values at the edges
	// the gain plays there.
	REQUIRE(pointAt(points(), 1024) != nullptr);
	CHECK(pointAt(points(), 1024)->value == Approx(beforeAt(1024)).margin(1e-9));
	CHECK(playedDb(points(), 2048) == Approx(beforeAt(2048)).margin(1e-9)); // the last point at the edge plays
	for (int64_t at = 0; at < 1024; at += 64)
		CHECK(playedDb(points(), at) == Approx(beforeAt(at)).margin(1e-9));
	for (int64_t at = 2048; at <= 4000; at += 64)
		CHECK(playedDb(points(), at) == Approx(beforeAt(at)).margin(1e-9));
	// And the pasted range itself plays what played where it was copied from: the bent segment the copy cuts keeps
	// its bend over the part of it in the copy (#3065). The point at the right edge plays the curve outside again.
	for (int64_t at = 1024; at < 2048; at += 64)
		CHECK(playedDb(points(), at) == Approx(beforeAt(at + 1024)).margin(1e-9));
}

TEST_CASE("a moved range keeps its bent segment as it played, out of a longer one", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json volume = {{"type", "volume"}};
	const ObjectId track = trackWithLane(client, volume,
		{{{"position", 0}, {"value", -60.0}, {"shape", "curve"}, {"curve", 0.5}},
			{{"position", 4000}, {"value", 0.0}}});
	const auto points = [&] { return pointsOf(client, track, volume); };
	const auto original = points();
	const auto beforeAt = [&](int64_t at) { return playedDb(original, at); };

	// Move the range [1024, 3072] out of the bent segment to 4096, by 3072.
	run(client, "range.move", {{"start", 1024}, {"end", 3072}, {"tracks", {track}}, {"position", 4096}});

	// The moved range plays what played in it where it was. The point at the right edge plays the curve outside again.
	for (int64_t at = 4096; at < 6144; at += 64)
		CHECK(playedDb(points(), at) == Approx(beforeAt(at - 3072)).margin(1e-9));
	// And the curve outside it, where it was, plays as it did, on both sides.
	for (int64_t at = 0; at <= 1024; at += 64)
		CHECK(playedDb(points(), at) == Approx(beforeAt(at)).margin(1e-9));
	for (int64_t at = 3072; at <= 4000; at += 64)
		CHECK(playedDb(points(), at) == Approx(beforeAt(at)).margin(1e-9));
}

TEST_CASE("inserting silence keeps the bent segments outside it as they played", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json volume = {{"type", "volume"}};
	const ObjectId track = trackWithLane(client, volume,
		{{{"position", 0}, {"value", -60.0}, {"shape", "curve"}, {"curve", 0.5}},
			{{"position", 4000}, {"value", 0.0}}});
	const auto points = [&] { return pointsOf(client, track, volume); };
	const auto original = points();
	const auto beforeAt = [&](int64_t at) { return playedDb(original, at); };

	run(client, "range.insertSilence", {{"start", 1024}, {"end", 3008}, {"tracks", {track}}});

	// The silence of 1984 samples from 1024: the segments before and after it keep their bends, the one after it
	// moving later with its points.
	REQUIRE(pointAt(points(), 0) != nullptr);
	CHECK(pointAt(points(), 0)->curve == Approx(0.5 * 1024.0 / 4000.0).margin(1e-12));
	REQUIRE(pointAt(points(), 3008) != nullptr);
	CHECK(pointAt(points(), 3008)->curve == Approx(0.5 * (4000.0 - 1024.0) / 4000.0).margin(1e-12));
	REQUIRE(pointAt(points(), 5984) != nullptr); // the point at 4000 moved later by the silence's length
	CHECK(pointAt(points(), 5984)->value == Approx(0.0).margin(1e-12));
	for (int64_t at = 0; at < 1024; at += 64)
		CHECK(playedDb(points(), at) == Approx(beforeAt(at)).margin(1e-9));
	for (int64_t at = 3008; at <= 5984; at += 64)
		CHECK(playedDb(points(), at) == Approx(beforeAt(at - 1984)).margin(1e-9));
}

TEST_CASE("channel.set records the fader's, pan's and mute button's parameters as last touched", "[unit]")
{
	Engine engine;
	Client client(engine);
	std::vector<Event> heard;
	std::mutex mutex;
	const Listener listener(engine,
		[&](const Event& event)
		{
			const std::scoped_lock lock(mutex);
			heard.push_back(event);
		});
	const auto announced = [&]
	{
		const std::scoped_lock lock(mutex);
		return std::count_if(
			heard.begin(), heard.end(), [](const Event& event) { return event.name == "automation.touched"; });
	};
	const ObjectId track = linearAudioTrack(client);
	const ObjectId channel = channelOf(client, track);
	CHECK(run(client, "automation.touched").at("touched").empty());
	const auto before = announced();

	// As the mixer's fader, pan knob and mute button send them.
	run(client, "channel.set", {{"channel", channel}, {"volume", -20.0}});
	run(client, "channel.set", {{"channel", channel}, {"pan", 0.5}});
	run(client, "channel.set", {{"channel", channel}, {"mute", true}});
	const Json touched = run(client, "automation.touched").at("touched");
	REQUIRE(touched.size() == 3);
	CHECK(touched.at(0).at("target") == Json{{"type", "mute"}});
	CHECK(touched.at(1).at("target") == Json{{"type", "pan"}});
	CHECK(touched.at(2).at("target") == Json{{"type", "volume"}});
	CHECK(touched.at(0).at("track") == track);
	CHECK(touched.at(0).at("channel") == channel);
	// Each call announced the list, also one that touches the last touched parameter again (QC Learn Mode, p. 1009).
	CHECK(announced() == before + 3);
	run(client, "channel.set", {{"channel", channel}, {"mute", false}});
	CHECK(announced() == before + 4);

	// A key that automates nothing touches nothing.
	run(client, "channel.set", {{"channel", channel}, {"solo", true}});
	CHECK(run(client, "automation.touched").at("touched").size() == 3);
	CHECK(announced() == before + 4);
}

TEST_CASE("channel.set records the section parameters it changes as last touched", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId track = linearAudioTrack(client);
	const ObjectId channel = channelOf(client, track);
	CHECK(run(client, "automation.touched").at("touched").empty());

	// The pre section's gain, an equalizer band's gain and the compressor's threshold.
	run(client, "channel.set",
		{{"channel", channel}, {"pre", {{"gain", 4.0}}}, {"eq", {{"bands", {{{"band", 2}, {"gain", -3.0}}}}}},
			{"strip", {{"compressor", {{"threshold", -25.0}}}}}});
	const Json touched = run(client, "automation.touched").at("touched");
	auto target = [](uint32_t parameter) { return Json{{"type", "strip"}, {"parameter", parameter}}; };
	auto has = [&touched](const Json& wanted)
	{
		return std::any_of(
			touched.begin(), touched.end(), [&wanted](const Json& each) { return each.at("target") == wanted; });
	};
	REQUIRE(touched.size() == 3);
	CHECK(has(target(0)));  // PreGain
	CHECK(has(target(24))); // Band 2 gain
	CHECK(has(target(61))); // Compressor threshold
	CHECK(touched.at(0).at("track") == track);
	CHECK(touched.at(0).at("channel") == channel);

	// Setting a section to what it already has touches nothing.
	std::vector<Event> heard;
	std::mutex mutex;
	const Listener listener(engine,
		[&](const Event& event)
		{
			const std::scoped_lock lock(mutex);
			heard.push_back(event);
		});
	run(client, "channel.set", {{"channel", channel}, {"pre", {{"gain", 4.0}}}});
	{
		const std::scoped_lock lock(mutex);
		CHECK(std::none_of(
			heard.begin(), heard.end(), [](const Event& event) { return event.name == "automation.touched"; }));
	}
	CHECK(run(client, "automation.touched").at("touched") == touched);
}

namespace
{
	// Waits until the transport has played past a position; false after test::g_waitTimeout.
	bool waitPast(Client& client, int64_t past)
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (run(client, "transport.get").at("position").get<int64_t>() <= past)
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return true;
	}

	// A point of a lane as automationLane.list gives it.
	struct Written
	{
		int64_t position = 0;
		double value = 0.0;
		std::string shape;
		bool terminator = false;
	};

	std::vector<Written> writtenPoints(Client& client, ObjectId track, ObjectId lane)
	{
		std::vector<Written> points;
		const Json listed = run(client, "automationLane.list", {{"track", track}});
		for (const Json& each : listed.at("lanes"))
			if (each.at("id").get<ObjectId>() == lane)
				for (const Json& point : each.at("points"))
					points.push_back({point.at("position").get<int64_t>(), point.at("value").get<double>(),
						point.at("shape").get<std::string>(), point.value("terminator", false)});
		return points;
	}

	bool writing(Client& client, ObjectId lane)
	{
		const Json writingLanes = run(client, "automation.get").at("writingLanes");
		return std::any_of(
			writingLanes.begin(), writingLanes.end(), [lane](const Json& id) { return id.get<ObjectId>() == lane; });
	}

	// A write pass in progress: the dummy device running, an audio track with a write-enabled volume lane, playing.
	struct WritePass
	{
		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
		ObjectId lane = 0;

		WritePass()
		{
			run(client, "audio.setDevice", {{"blockSize", 64}});
			track = idOf(
				run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}), "track"); // points in samples
			channel = channelOf(client, track);
			run(client, "channel.set", {{"channel", channel}, {"volume", -12.0}});
			lane = idOf(run(client, "automationLane.add",
							{{"track", track}, {"target", {{"type", "volume"}}}, {"write", true}}),
				"lane");
			run(client, "audio.start");
			run(client, "transport.play");
		}
		~WritePass() { run(client, "transport.stop"); }

		void write(double decibels) { run(client, "channel.set", {{"channel", channel}, {"volume", decibels}}); }

		int64_t cursor() { return run(client, "transport.get").at("position").get<int64_t>(); }

		void writeAfter(int64_t samples, double decibels)
		{
			REQUIRE(waitPast(client, cursor() + samples));
			write(decibels);
		}

		std::vector<double> values()
		{
			std::vector<double> values;
			for (const Written& point : writtenPoints(client, track, lane))
				values.push_back(point.value);
			return values;
		}

		void previousCurve()
		{
			run(client, "automationPoint.add",
				{{"lane", lane},
					{"points",
						{{{"position", 0}, {"value", -6.0}, {"shape", "step"}},
							{{"position", 96000}, {"value", -18.0}}}}});
		}
	};

	// A write pass in progress, driven offline: the dummy device is set but not started, so audio.render advances
	// playback by exactly the frames given and every command lands at a known position, with no wall clock
	// (as the arranger render tests do).
	struct OfflinePass
	{
		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
		ObjectId lane = 0;

		OfflinePass()
		{
			run(client, "audio.setDevice", {{"blockSize", 64}});
			track = idOf(
				run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}), "track"); // points in samples
			channel = channelOf(client, track);
			run(client, "channel.set", {{"channel", channel}, {"volume", -12.0}});
			lane = idOf(run(client, "automationLane.add",
							{{"track", track}, {"target", {{"type", "volume"}}}, {"write", true}}),
				"lane");
			run(client, "transport.play"); // the device is not started: audio.render advances playback
		}
		~OfflinePass() { run(client, "transport.stop"); }

		void render(int64_t frames) { run(client, "audio.render", {{"frames", frames}}); }

		void write(double decibels) { run(client, "channel.set", {{"channel", channel}, {"volume", decibels}}); }

		void release() { run(client, "channel.set", {{"channel", channel}, {"released", true}}); }

		int64_t cursor() { return run(client, "transport.get").at("position").get<int64_t>(); }

		void previousCurve()
		{
			run(client, "automationPoint.add",
				{{"lane", lane},
					{"points",
						{{{"position", 0}, {"value", -6.0}, {"shape", "step"}},
							{{"position", 96000}, {"value", -18.0}}}}});
		}
	};

	// An arranger chain played offline: a linear arranger track (its events' positions in samples) with two
	// events A 0..aEnd and B bStart..bEnd, and an audio track with a write-enabled volume lane. The dummy device
	// is set but not started, so audio.render advances playback by exactly the frames given and every command
	// lands at a known position, with no wall clock (as the arranger render tests do).
	struct OfflineArranger
	{
		Engine engine;
		Client client{engine};
		ObjectId track = 0; // the audio track with the lane
		ObjectId channel = 0;
		ObjectId lane = 0;

		OfflineArranger(int64_t aEnd, int64_t bStart, int64_t bEnd, const std::string& jumpMode)
		{
			run(client, "audio.setDevice", {{"blockSize", 64}});
			run(client, "track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
			track = idOf(run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}), "track");
			channel = channelOf(client, track);
			run(client, "channel.set", {{"channel", channel}, {"volume", -12.0}});
			lane = idOf(run(client, "automationLane.add",
							{{"track", track}, {"target", {{"type", "volume"}}}, {"write", true}}),
				"lane");
			const ObjectId a = idOf(run(client, "arranger.add", {{"position", 0}, {"end", aEnd}}), "event");
			const ObjectId b = idOf(run(client, "arranger.add", {{"position", bStart}, {"end", bEnd}}), "event");
			run(client, "arranger.setChain", {{"steps", {{{"event", a}}, {{"event", b}}}}});
			run(client, "arranger.setMode", {{"mode", true}, {"jumpMode", jumpMode}});
			run(client, "transport.play"); // arranger mode, from the cursor at 0: the chain's first step
		}
		~OfflineArranger() { run(client, "transport.stop"); }

		void render(int64_t frames) { run(client, "audio.render", {{"frames", frames}}); }

		void write(double decibels) { run(client, "channel.set", {{"channel", channel}, {"volume", decibels}}); }

		void release() { run(client, "channel.set", {{"channel", channel}, {"released", true}}); }

		int64_t cursor() { return run(client, "transport.get").at("position").get<int64_t>(); }

		uint64_t arrangerJumps() { return run(client, "transport.get").at("arrangerJumps").get<uint64_t>(); }
	};
}

TEST_CASE("a fader writes and releases at the position of its delayed audio", "[integration]")
{
	OfflinePass pass;
	pass.previousCurve();
	run(pass.client, "automation.set", {{"writeMode", "touch"}});
	run(pass.client, "channel.set",
		{{"channel", pass.channel}, {"strip", {{"limiter", {{"on", true}, {"threshold", 0.0}}}}}});
	constexpr int64_t delay = 48; // the limiter's 1 ms look-ahead at 48 kHz
	pass.render(1024);
	const int64_t movedAt = pass.cursor();
	pass.write(-3.0);
	pass.render(512);
	const int64_t releasedAt = pass.cursor();
	pass.release();
	const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
	REQUIRE(points.size() == 4);
	CHECK(points[1].position == movedAt - delay);
	CHECK(points[1].value == -3.0);
	CHECK(points[2].position == releasedAt - delay);
	CHECK(points[2].value == -6.0);
}

TEST_CASE("a fader waits for the audio of a locate or cycle jump before writing again", "[integration]")
{
	const bool cycle = GENERATE(false, true);
	const bool continues = GENERATE(false, true);
	const bool retouch = GENERATE(false, true);
	CAPTURE(cycle, continues, retouch);
	OfflinePass pass;
	pass.previousCurve();
	run(pass.client, "automation.set", {{"writeMode", "touch"}, {"continueOnTransportJump", continues}});
	const ObjectId slot =
		idOf(run(pass.client, "plugin.insert", {{"channel", pass.channel}, {"plugin", "builtin:limiter"}}), "slot");
	gnubase::test::waitForPlugin(pass.client, slot);
	constexpr int64_t left = 512;
	constexpr int64_t jumpFrom = 2048;
	const int64_t target = cycle ? left : 4096;
	if (cycle)
		run(pass.client, "transport.set", {{"left", left}, {"right", jumpFrom}, {"cycle", true}});
	pass.render(1024);
	pass.write(-3.0);
	pass.render(jumpFrom - pass.cursor());
	if (!cycle)
		run(pass.client, "transport.locate", {{"position", target}});
	pass.render(16);
	REQUIRE(pass.cursor() == target + 16);

	if (!continues || retouch)
		pass.write(-9.0);
	CHECK(!writing(pass.client, pass.lane));
	const auto punched = writtenPoints(pass.client, pass.track, pass.lane);
	REQUIRE(punched.size() == 4);
	CHECK(punched[2].position == jumpFrom);
	CHECK(punched[2].value == -3.0);
	if (!continues && retouch)
	{
		pass.release();
		pass.write(-15.0); // a new touch while the previous position's audio is still at the fader
		CHECK(!writing(pass.client, pass.lane));
	}
	pass.render(64);
	if (!continues && !retouch)
	{
		pass.write(-15.0);
		CHECK(!writing(pass.client, pass.lane));
		CHECK(writtenPoints(pass.client, pass.track, pass.lane).size() == punched.size());
		return;
	}
	CHECK(writing(pass.client, pass.lane)); // no extra move is needed to start the pass
	const auto resumed = writtenPoints(pass.client, pass.track, pass.lane);
	const double continued = retouch ? -9.0 : -3.0;
	const double expected = continues ? continued : -15.0;
	CHECK(std::any_of(resumed.begin(), resumed.end(),
		[&](const Written& point) { return point.position == target && point.value == expected; }));
}

TEST_CASE("ending a waiting fader touch leaves the previous curve in place", "[integration]")
{
	OfflinePass pass;
	pass.previousCurve();
	run(pass.client, "automation.set", {{"writeMode", "touch"}, {"continueOnTransportJump", true}});
	const ObjectId slot =
		idOf(run(pass.client, "plugin.insert", {{"channel", pass.channel}, {"plugin", "builtin:limiter"}}), "slot");
	gnubase::test::waitForPlugin(pass.client, slot);
	const auto release = [&]
	{ run(pass.client, "automation.release", {{"controls", {{{"channel", pass.channel}, {"volume", true}}}}}); };
	SECTION("the drag is released during the next cycle's wait")
	{
		run(pass.client, "transport.set", {{"left", 512}, {"right", 2048}, {"cycle", true}});
		pass.render(1024);
		pass.write(-3.0);
		pass.render(1040);
		REQUIRE(pass.cursor() == 528);
		release();
	}
	SECTION("one command changes and releases the fader as playback starts")
	{
		pass.render(16);
		run(pass.client, "channel.set", {{"channel", pass.channel}, {"volume", -3.0}, {"released", true}});
	}
	SECTION("an explicit punch out during the wait")
	{
		pass.render(16);
		pass.write(-3.0);
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
	}
	REQUIRE(!writing(pass.client, pass.lane));
	const auto before = writtenPoints(pass.client, pass.track, pass.lane);
	REQUIRE(before.size() >= 2);
	pass.render(256);
	run(pass.client, "automation.syncLaps");
	CHECK(!writing(pass.client, pass.lane));
	const auto after = writtenPoints(pass.client, pass.track, pass.lane);
	REQUIRE(after.size() == before.size());
	for (size_t i = 0; i < before.size(); ++i)
	{
		CHECK(after[i].position == before[i].position);
		CHECK(after[i].value == before[i].value);
	}
	CHECK(after.front().value == -6.0);
	CHECK(after.back().value == -18.0);
}

TEST_CASE("letting go of a cue send leaves the fader held beside it writing", "[integration]")
{
	OfflinePass pass;
	run(pass.client, "cue.add", {{"format", "stereo"}, {"ports", {"Cue L", "Cue R"}}});
	const ObjectId cue =
		idOf(run(pass.client, "automationLane.add",
				 {{"track", pass.track}, {"target", {{"type", "cueSendLevel"}, {"number", 1}}}, {"write", true}}),
			"lane");
	run(pass.client, "automation.set", {{"writeMode", "touch"}});
	pass.render(64);
	// Two controls of the channel are held: the fader and a cue send's level.
	pass.write(-3.0);
	run(pass.client, "channel.set", {{"channel", pass.channel}, {"cueSends", {{{"cue", 1}, {"level", -9.0}}}}});
	REQUIRE(writing(pass.client, pass.lane));
	REQUIRE(writing(pass.client, cue));
	// A click on the cue send's On names no level: no lane is let go, and the fader's pass goes on.
	run(pass.client, "channel.set",
		{{"channel", pass.channel}, {"cueSends", {{{"cue", 1}, {"on", true}}}}, {"released", true}});
	CHECK(writing(pass.client, cue));
	CHECK(writing(pass.client, pass.lane));
	// The cue send's drag ends: its level is let go, and only its lane with it.
	run(pass.client, "channel.set",
		{{"channel", pass.channel}, {"cueSends", {{{"cue", 1}, {"level", -12.0}}}}, {"released", true}});
	CHECK(!writing(pass.client, cue));
	CHECK(writing(pass.client, pass.lane));
	// The fader's pass goes on writing, which it doesn't when every lane of the channel was let go.
	pass.render(64);
	pass.write(-6.0);
	const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
	REQUIRE(!points.empty());
	CHECK(points.back().value == -6.0);
	CHECK(points.back().position >= 64);
}

TEST_CASE("releasing a fader that waits after a locate restores automation playback", "[integration]")
{
	const auto capture = [](bool gesture)
	{
		Mixer mixer(64);
		Client& client = mixer.client;
		const auto lane = mixer.lane({{"type", "volume"}});
		// The first touch holds its value through the locate's origin. The curve has a point beyond that pass.
		mixer.add(lane, {{0, -18.0, "step"}, {3000, -18.0, "step"}});
		run(client, "automationLane.set", {{"lane", lane}, {"write", true}});
		run(client, "automation.set", {{"writeMode", "touch"}, {"continueOnTransportJump", false}});
		run(client, "channel.set",
			{{"channel", mixer.channel}, {"strip", {{"limiter", {{"on", true}, {"threshold", 0.0}}}}}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 1024}});
		if (gesture)
			run(client, "channel.set", {{"channel", mixer.channel}, {"volume", -3.0}});
		run(client, "audio.render", {{"frames", 1024}});
		run(client, "transport.locate", {{"position", 4096}});
		run(client, "audio.render", {{"frames", 16}});
		if (gesture)
		{
			run(client, "channel.set", {{"channel", mixer.channel}, {"volume", 0.0}});
			run(client, "automation.release", {{"controls", {{{"channel", mixer.channel}, {"volume", true}}}}});
		}
		run(client, "audio.render", {{"frames", 1024}});
		return mixer.capture(0, 3088);
	};
	const auto expected = capture(false);
	const auto released = capture(true);
	REQUIRE(loudest(expected, 2560, 3088) > 0.01F);
	CHECK(loudest(released, 2560, 3088) == Catch::Approx(loudest(expected, 2560, 3088)).margin(1.e-6));
}

TEST_CASE("a live fader waiting for delayed audio follows its VCA fader", "[integration]")
{
	const bool automated = GENERATE(false, true);
	CAPTURE(automated);
	const auto capture = [automated](bool vca)
	{
		Mixer mixer(64);
		Client& client = mixer.client;
		const auto lane = mixer.lane({{"type", "volume"}});
		const double trim = vca ? 0.0 : -10.0;
		run(client, "channel.set", {{"channel", mixer.channel}, {"volume", -12.0 + trim}});
		mixer.add(lane, {{0, -6.0 + trim, "step"}});
		run(client, "automationLane.set", {{"lane", lane}, {"write", true}});
		run(client, "automation.set", {{"writeMode", "touch"}, {"continueOnTransportJump", false}});
		if (vca)
		{
			const Json added = run(client, "track.add", {{"type", "vca"}});
			const ObjectId fader = idOf(added, "channel");
			run(client, "channel.set", {{"channel", fader}, {"volume", automated ? -20.0 : -10.0}});
			run(client, "linkGroup.add", {{"channels", {mixer.channel}}, {"vca", fader}});
			if (automated)
			{
				const auto vcaLane = idOf(run(client, "automationLane.add",
											  {{"track", idOf(added, "track")}, {"target", {{"type", "volume"}}}}),
					"lane");
				run(client, "automationPoint.add",
					{{"lane", vcaLane}, {"points", {{{"position", 0}, {"value", -10.0}}}}});
			}
		}
		run(client, "channel.set",
			{{"channel", mixer.channel}, {"strip", {{"limiter", {{"on", true}, {"threshold", 0.0}}}}}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 2048}});
		run(client, "transport.locate", {{"position", 4096}});
		run(client, "audio.render", {{"frames", 16}});
		run(client, "channel.set", {{"channel", mixer.channel}, {"volume", trim}});
		CHECK(!writing(client, lane));
		run(client, "audio.render", {{"frames", 32}});
		return mixer.capture(0, 2096);
	};
	const auto expected = capture(false);
	const auto actual = capture(true);
	REQUIRE(loudest(expected, 2064, 2096) > 0.01F);
	CHECK(loudest(actual, 2064, 2096) == Catch::Approx(loudest(expected, 2064, 2096)).margin(1.e-6));
}

TEST_CASE("automation write passes record parameter gestures per write mode", "[integration]")
{
	SECTION("touch returns to the previously set value at the punch out")
	{
		WritePass pass;
		pass.previousCurve();
		run(pass.client, "automation.set", {{"writeMode", "touch"}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		CHECK(writing(pass.client, pass.lane));
		REQUIRE(waitPast(pass.client, 9600));
		pass.write(0.0);
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 5);
		CHECK(points[0].position == 0);
		CHECK(points[0].value == -6.0);
		CHECK(points[0].shape == "step");
		CHECK(points[1].position >= 4800);
		CHECK(points[1].value == -3.0);
		CHECK(points[1].shape == "linear");
		CHECK(points[2].position > points[1].position);
		CHECK(points[2].value == 0.0);
		CHECK(points[3].position > points[2].position);
		CHECK(points[3].value == -6.0);   // the previously set value: the step from 0 holds it until 96000
		CHECK(points[3].shape == "step"); // as the previous curve goes on from there, not a ramp to -18
		CHECK(!points[3].terminator);
		CHECK(points[4].position == 96000); // the point past the punch out comes back
		CHECK(points[4].value == -18.0);
		CHECK(!writing(pass.client, pass.lane));
	}

	SECTION("latch keeps the last value until the punch out")
	{
		WritePass pass; // the default write mode is latch
		pass.previousCurve();
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		pass.write(0.0);
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 5);
		CHECK(points[1].value == -3.0);
		CHECK(points[2].value == 0.0);
		CHECK(points[3].position > points[2].position);
		CHECK(points[3].value == 0.0); // the last value, kept
		CHECK(points[3].shape == "step");
		CHECK(!points[3].terminator);
		CHECK(points[4].position == 96000);
		CHECK(points[4].value == -18.0);
	}

	SECTION("crossover punches out when the value crosses the previous curve")
	{
		WritePass pass;
		pass.previousCurve();
		run(pass.client, "automation.set", {{"writeMode", "crossover"}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0); // above the previous curve, which the step from 0 holds at -6
		REQUIRE(waitPast(pass.client, 9600));
		pass.write(-12.0); // crosses it: the pass ends here
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 4);
		CHECK(points[1].value == -3.0);
		CHECK(points[2].value == -12.0);
		CHECK(points[2].shape == "step"); // punched out: the last value is kept
		CHECK(!points[2].terminator);
		CHECK(points[3].position == 96000);
		CHECK(!writing(pass.client, pass.lane));
	}

	SECTION("crossover does not punch out at the first write, only when a later write crosses the old curve")
	{
		WritePass pass;
		pass.previousCurve(); // -6 from 0 on, -18 from 96000
		run(pass.client, "automation.set", {{"writeMode", "crossover"}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-9.0); // below the previous curve: the first write of a pass never punches out
		CHECK(writing(pass.client, pass.lane));
		REQUIRE(waitPast(pass.client, 9600));
		pass.write(-3.0); // crosses the previous curve: the pass ends here
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 4);
		CHECK(points[0].position == 0);
		CHECK(points[0].value == -6.0);
		CHECK(points[1].value == -9.0);
		CHECK(points[2].value == -3.0);
		CHECK(points[2].shape == "step"); // punched out: the last value is kept
		CHECK(points[3].position == 96000);
		CHECK(!writing(pass.client, pass.lane));
	}

	SECTION("a mute lane always latches, whatever the write mode (p. 887)")
	{
		WritePass pass;
		const ObjectId mute = idOf(run(pass.client, "automationLane.add",
									   {{"track", pass.track}, {"target", {{"type", "mute"}}}, {"write", true}}),
			"lane");
		run(pass.client, "automation.set", {{"writeMode", "touch"}});
		REQUIRE(waitPast(pass.client, 4800));
		run(pass.client, "channel.set", {{"channel", pass.channel}, {"mute", true}});
		CHECK(writing(pass.client, mute));
		REQUIRE(waitPast(pass.client, pass.cursor() + 1200));
		run(pass.client, "automation.punchOut", {{"lane", mute}});
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, mute);
		REQUIRE(points.size() == 3);
		CHECK(points[0].value == 0.0); // before the mute, from the project's start (#2990)
		CHECK(points[1].value == 1.0); // the mute: a stepped lane
		CHECK(points[1].shape == "step");
		CHECK(points[2].value == 1.0); // latched: the value is kept, not returned
		CHECK(points[2].shape == "step");
		CHECK(!points[2].terminator);
		CHECK(!writing(pass.client, mute));
	}

	SECTION("a lane without write enabled records nothing")
	{
		WritePass pass;
		run(pass.client, "automationLane.set", {{"lane", pass.lane}, {"write", false}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		CHECK(writtenPoints(pass.client, pass.track, pass.lane).empty());
		CHECK(!writing(pass.client, pass.lane));
	}

	SECTION("turning write off punches a running pass out, and nothing is written after")
	{
		WritePass pass;
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, pass.cursor() + 1200));
		pass.write(0.0);
		run(pass.client, "automationLane.set", {{"lane", pass.lane}, {"write", false}});
		std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() >= 3);
		CHECK(points[1].value == -3.0); // after the value before the write
		bool kept = false;              // the latch end point at the cursor: the last value, kept as a step
		for (const Written& point : points)
			if (point.value == 0.0 && point.shape == "step")
				kept = true;
		CHECK(kept);
		CHECK(!writing(pass.client, pass.lane));
		REQUIRE(waitPast(pass.client, 14400));
		pass.write(-24.0);
		CHECK(writtenPoints(pass.client, pass.track, pass.lane).size() == points.size()); // write is off: nothing more
	}

	SECTION("a suspended lane's writing punches out of a running pass")
	{
		WritePass pass;
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		run(pass.client, "automationLane.set", {{"lane", pass.lane}, {"suspendWrite", true}});
		std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() >= 2);
		CHECK(points[1].value == -3.0); // after the value before the write
		bool kept = false;              // the latch end point at the cursor: the last value, kept as a step
		for (const Written& point : points)
			if (point.value == -3.0 && point.shape == "step")
				kept = true;
		CHECK(kept);
		REQUIRE(waitPast(pass.client, 9600));
		pass.write(-24.0);
		CHECK(writtenPoints(pass.client, pass.track, pass.lane).size() == points.size()); // suspended: nothing more
	}
}

TEST_CASE("stopping playback punches a running write pass out", "[integration]")
{
	WritePass pass;
	pass.previousCurve();
	REQUIRE(waitPast(pass.client, 4800));
	pass.write(-3.0);
	CHECK(writing(pass.client, pass.lane));
	run(pass.client, "transport.stop");
	const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
	REQUIRE(points.size() >= 3);
	CHECK(points[0].position == 0);
	CHECK(points[0].value == -6.0);
	CHECK(points[1].value == -3.0);         // the written point
	CHECK(points.back().position == 96000); // the point past the pass comes back
	CHECK(points.back().value == -18.0);
	bool kept = false; // the latch end point where playback stopped: the last value, kept as a step
	for (size_t i = 1; i + 1 < points.size(); ++i)
		if (points[i].value == -3.0 && points[i].shape == "step")
			kept = true;
	CHECK(kept);
	CHECK(!writing(pass.client, pass.lane));
}

TEST_CASE("a write pass that ends in a gap ends with a terminator point", "[integration]")
{
	SECTION("latch, with virgin territory")
	{
		WritePass pass;
		run(pass.client, "automation.set", {{"virginTerritory", true}});
		run(pass.client, "automationPoint.add",
			{{"lane", pass.lane}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 3);
		CHECK(points[0].position == 0);
		CHECK(points[1].value == -3.0);
		CHECK(points[2].value == -3.0);
		CHECK(points[2].shape == "step");
		CHECK(points[2].terminator); // past the lane's only previous point is a gap with virgin territory
	}

	SECTION("touch, with virgin territory, ends in a gap too")
	{
		WritePass pass;
		run(pass.client, "automation.set", {{"virginTerritory", true}, {"writeMode", "touch"}});
		run(pass.client, "automationPoint.add",
			{{"lane", pass.lane}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 3);
		CHECK(points[2].value == -3.0);
		CHECK(points[2].terminator);
	}

	SECTION("without virgin territory the last value holds past the punch out")
	{
		WritePass pass;
		run(pass.client, "automationPoint.add",
			{{"lane", pass.lane}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 3);
		CHECK(points[2].value == -3.0);
		CHECK(!points[2].terminator);
	}
}

TEST_CASE("the fill options write the found value across their sections at the punch out", "[integration]")
{
	SECTION("to punch")
	{
		WritePass pass;
		pass.previousCurve();
		run(pass.client, "automation.set", {{"writeMode", "touch"}, {"fillToPunch", true}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		pass.write(0.0);
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 4);
		CHECK(points[0].position == 0);
		CHECK(points[0].value == -6.0);
		CHECK(points[1].value == 0.0); // the found value from the punch in, the moved-to values deleted
		CHECK(points[1].shape == "step");
		CHECK(points[2].value == -6.0);   // the touch return at the punch out
		CHECK(points[2].shape == "step"); // as the previous curve goes on from there
		CHECK(points[3].position == 96000);
		CHECK(points[3].value == -18.0);
	}

	SECTION("to start")
	{
		WritePass pass;
		pass.previousCurve();
		run(pass.client, "automation.set", {{"writeMode", "touch"}, {"fillToStart", true}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		pass.write(0.0);
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 3);
		CHECK(points[0].position == 0);
		CHECK(points[0].value == 0.0); // the found value from the start of the project
		CHECK(points[0].shape == "step");
		CHECK(points[1].value == -6.0); // the touch return at the punch out
		CHECK(points[2].position == 96000);
	}

	SECTION("to end")
	{
		WritePass pass;
		pass.previousCurve();
		run(pass.client, "automation.set", {{"fillToEnd", true}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 4);
		CHECK(points[0].position == 0);
		CHECK(points[1].value == -3.0);
		CHECK(points[2].value == -3.0);
		CHECK(!points[2].terminator);                   // the fill writes past the punch out, so no gap there
		CHECK(points[3].position > points[2].position); // at the end of the longest project
		CHECK(points[3].value == -3.0);
		CHECK(points[3].shape == "step");
		// The fill to end overwrites the section from the punch out to the end: no old point stands past it.
		for (const Written& point : points)
			CHECK(point.position != 96000);
	}

	SECTION("to end in touch mode holds the found value from the punch out on (p. 891)")
	{
		WritePass pass;
		pass.previousCurve();
		run(pass.client, "automation.set", {{"writeMode", "touch"}, {"fillToEnd", true}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 4);
		CHECK(points[0].position == 0);
		CHECK(points[0].value == -6.0);
		CHECK(points[1].value == -3.0);
		CHECK(points[2].position > points[1].position);
		CHECK(points[2].value == -3.0); // the found value at the punch out, not the touch return
		CHECK(points[2].shape == "step");
		CHECK(!points[2].terminator);
		CHECK(points[3].position > points[2].position); // at the end of the longest project
		CHECK(points[3].value == -3.0);
		CHECK(points[3].shape == "step");
		for (const Written& point : points)
			CHECK(point.position != 96000);
	}

	SECTION("loop fills between the locators")
	{
		WritePass pass;
		pass.previousCurve();
		run(pass.client, "transport.set", {{"left", 4800}, {"right", 19200}});
		run(pass.client, "automation.set", {{"fillLoop", true}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		pass.write(0.0);
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		bool atLeft = false;
		bool atRight = false;
		for (const Written& point : points)
		{
			if (point.position == 4800)
			{
				atLeft = true;
				CHECK(point.value == 0.0);
				CHECK(point.shape == "step");
			}
			if (point.position == 19200)
			{
				atRight = true;
				CHECK(point.value == 0.0);
			}
		}
		CHECK(atLeft);
		CHECK(atRight);
	}

	SECTION("gaps fills the gaps between the lane's points with the last value")
	{
		WritePass pass;
		run(pass.client, "automation.set", {{"virginTerritory", true}, {"fillGaps", true}});
		run(pass.client, "automationPoint.add",
			{{"lane", pass.lane},
				{"points",
					{{{"position", 0}, {"value", -6.0}, {"shape", "step"}, {"terminator", true}},
						{{"position", 96000}, {"value", -18.0}}}}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 4);
		CHECK(points[0].position == 0);
		CHECK(points[0].value == -3.0); // the gap at 0 filled with the last value found
		CHECK(!points[0].terminator);
		CHECK(points[1].value == -3.0);
		CHECK(points[3].position == 96000);
	}
}

namespace
{
	// Waits until the transport's cursor is at from or later and before to; false after test::g_waitTimeout.
	bool waitIn(Client& client, int64_t from, int64_t to)
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		for (;;)
		{
			const auto position = run(client, "transport.get").at("position").get<int64_t>();
			if (position >= from && position < to)
				return true;
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
	}

	// Waits until cycle playback has jumped since transport.get's laps were laps; false after test::g_waitTimeout.
	bool waitLap(Client& client, uint64_t laps)
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (run(client, "transport.get").at("laps").get<uint64_t>() == laps)
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return true;
	}

	// The first point of a lane with this value, or nullptr.
	const Written* pointWith(const std::vector<Written>& points, double value)
	{
		const auto found =
			std::find_if(points.begin(), points.end(), [value](const Written& point) { return point.value == value; });
		return found == points.end() ? nullptr : &*found;
	}
}

TEST_CASE("a locate, forward and rewind punch a running write pass out (p. 885)", "[integration]")
{
	SECTION("a locate punches out where playback was, and the lane writes again once the control is released")
	{
		WritePass pass;
		pass.previousCurve();
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		run(pass.client, "transport.locate", {{"position", 0}});
		CHECK(!writing(pass.client, pass.lane));
		std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 4);
		CHECK(points[0].position == 0);
		CHECK(points[0].value == -6.0);
		CHECK(points[1].value == -3.0);
		CHECK(points[2].position > 9600); // where playback was, not where it went
		CHECK(points[2].value == -3.0);   // latched
		CHECK(points[2].shape == "step");
		CHECK(points[3].position == 96000);
		pass.write(-12.0); // the control is still held: writing waits for its release
		CHECK(!writing(pass.client, pass.lane));
		CHECK(writtenPoints(pass.client, pass.track, pass.lane).size() == points.size());
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}}); // released
		pass.write(-12.0);
		CHECK(writing(pass.client, pass.lane));
		CHECK(pointWith(writtenPoints(pass.client, pass.track, pass.lane), -12.0) != nullptr);
	}

	SECTION("with continueOnTransportJump a locate ends the pass where playback was and writing goes on")
	{
		WritePass pass;
		pass.previousCurve();
		run(pass.client, "automation.set", {{"writeMode", "touch"}, {"continueOnTransportJump", true}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		run(pass.client, "transport.locate", {{"position", 0}});
		std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 4);
		CHECK(points[2].position > 9600);
		CHECK(points[2].value == -3.0); // the control is still held: no return to the previous value
		CHECK(points[2].shape == "step");
		pass.write(-12.0); // a new pass at the new position
		CHECK(writing(pass.client, pass.lane));
		CHECK(pointWith(writtenPoints(pass.client, pass.track, pass.lane), -12.0) != nullptr);
	}

	SECTION("rewind punches out per the write mode, also with continueOnTransportJump")
	{
		WritePass pass;
		pass.previousCurve();
		run(pass.client, "automation.set", {{"writeMode", "touch"}, {"continueOnTransportJump", true}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		run(pass.client, "transport.locate", {{"by", -0.1}});
		CHECK(!writing(pass.client, pass.lane));
		std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 4);
		CHECK(points[2].position > 9600);
		CHECK(points[2].value == -6.0);   // touch: back to the previously set value
		CHECK(points[2].shape == "step"); // as the previous curve goes on
	}
}

TEST_CASE(
	"the cursor reaching the right locator in cycle mode punches a write pass out there (p. 885)", "[integration]")
{
	const bool continues = GENERATE(false, true);
	CAPTURE(continues);
	// Playback advanced offline by audio.render: a write in the new lap at position 0 would replace the value from
	// before the first write, and with the wall clock it could land there.
	OfflinePass pass;
	run(pass.client, "automation.set", {{"continueOnTransportJump", continues}});
	run(pass.client, "transport.set", {{"left", 0}, {"right", 144000}, {"cycle", true}});
	pass.render(84000);
	pass.write(-3.0);
	pass.render(78000); // the cycle jumped back
	REQUIRE(pass.cursor() == 18000);
	pass.write(-12.0);
	if (!continues)
	{
		// Punched out at the right locator; the control is still held, so the lane doesn't write yet.
		CHECK(!writing(pass.client, pass.lane));
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 3); // the first one is the value from before the write (#2990)
		CHECK(points[1].position == 84000);
		CHECK(points[1].value == -3.0);
		CHECK(points[2].position == 144000);
		CHECK(points[2].value == -3.0);
		CHECK(points[2].shape == "step");
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}}); // released
		pass.write(-12.0);
	}
	CHECK(writing(pass.client, pass.lane)); // a new pass in the new lap
	pass.render(36000);
	run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
	const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
	REQUIRE(points.size() == 5);
	CHECK(points[0].value == -12.0); // before the first write, from the project's start
	CHECK(points[0].position == 0);
	CHECK(points[1].position == 18000);
	CHECK(points[1].value == -12.0);
	CHECK(points[2].position == 54000);
	CHECK(points[2].value == -12.0); // the new pass's punch out, which brings the first lap's points back
	CHECK(points[3].position == 84000);
	CHECK(points[3].value == -3.0);
	CHECK(points[4].position == 144000);
	CHECK(points[4].value == -3.0);
}

TEST_CASE("a pass punches out at the right locator once the cycle jumped, wherever the cursor is in the next lap",
	"[integration]")
{
	WritePass pass;
	pass.previousCurve();
	run(pass.client, "transport.set", {{"left", 0}, {"right", 48000}, {"cycle", true}});
	REQUIRE(waitIn(pass.client, 6000, 18000));
	const auto laps = run(pass.client, "transport.get").at("laps").get<uint64_t>();
	pass.write(-3.0);
	REQUIRE(waitLap(pass.client, laps));
	REQUIRE(waitIn(pass.client, 30000, 46000)); // the next lap, past the written point

	SECTION("a stop there")
	{
		run(pass.client, "transport.stop");
	}
	SECTION("a write there, which doesn't join the old pass: the control is still held")
	{
		pass.write(-12.0);
		CHECK(!writing(pass.client, pass.lane));
	}

	CHECK(!writing(pass.client, pass.lane));
	const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
	REQUIRE(points.size() == 4);
	CHECK(points[0].value == -6.0);
	CHECK(points[1].position >= 6000);
	CHECK(points[1].value == -3.0);
	CHECK(points[2].position == 48000); // the right locator, not where playback was
	CHECK(points[2].value == -3.0);     // latched
	CHECK(points[3].position == 96000); // the previous curve from the right locator on
	CHECK(points[3].value == -18.0);
}

namespace
{
	// Waits until no write pass runs on the lane, without a command that writes or stops; false after
	// test::g_waitTimeout.
	bool waitNotWriting(Client& client, ObjectId lane)
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (writing(client, lane))
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return true;
	}
}

TEST_CASE(
	"the engine ends a pass at a cycle lap without a next write, and tells the W buttons (#2461)", "[integration]")
{
	WritePass pass;
	pass.previousCurve();
	run(pass.client, "transport.set", {{"left", 0}, {"right", 48000}, {"cycle", true}});
	REQUIRE(waitIn(pass.client, 6000, 18000));
	const auto laps = run(pass.client, "transport.get").at("laps").get<uint64_t>();
	pass.write(-3.0);
	CHECK(writing(pass.client, pass.lane));
	REQUIRE(waitLap(pass.client, laps));
	// Only the cue thread's command can end it: nothing writes, locates or stops.
	REQUIRE(waitNotWriting(pass.client, pass.lane));
	const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
	REQUIRE(points.size() == 4);
	CHECK(points[1].value == -3.0);
	CHECK(points[2].position == 48000); // the right locator, not where playback is by now
	CHECK(points[2].value == -3.0);
	CHECK(points[3].position == 96000);
	pass.write(-12.0); // the control is still held: the lane stays blocked until it is released
	CHECK(!writing(pass.client, pass.lane));
}

TEST_CASE("a stop with return to start punches out where playback was (p. 885)", "[integration]")
{
	WritePass pass;
	pass.previousCurve();
	run(pass.client, "transport.set", {{"returnToStart", true}});
	REQUIRE(waitPast(pass.client, 4800));
	pass.write(-3.0);
	REQUIRE(waitPast(pass.client, 9600));
	run(pass.client, "transport.stop");
	REQUIRE(waitIn(pass.client, 0, 1)); // returned to the start once the audio thread applied the stop
	const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
	REQUIRE(points.size() == 4);
	CHECK(points[1].value == -3.0);
	CHECK(points[2].position > 9600); // where playback was, not the start
	CHECK(points[2].value == -3.0);
	CHECK(points[3].position == 96000);
}

TEST_CASE(
	"a released control lifts the block a jump left, without punching a running pass out (p. 894)", "[integration]")
{
	// Playback is driven offline: audio.render advances it by exactly the frames given, so every command lands
	// at a known position, with no wall clock.
	SECTION("latch: the release lets a lane a locate punched out write again")
	{
		OfflinePass pass; // the default write mode is latch
		pass.previousCurve();
		pass.render(4800);
		pass.write(-3.0);
		CHECK(writing(pass.client, pass.lane));
		pass.render(4800); // the cursor at 9600
		run(pass.client, "transport.locate", {{"position", 0}});
		CHECK(pass.cursor() == 0);
		CHECK(!writing(pass.client, pass.lane));
		const std::vector<Written> punched = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(punched.size() == 4);
		CHECK(punched[1].position == 4800);
		CHECK(punched[1].value == -3.0);
		CHECK(punched[2].position == 9600); // punched out where playback was, not where it went
		CHECK(punched[2].value == -3.0);    // kept: the control is held, latch keeps the last value
		CHECK(punched[2].shape == "step");
		CHECK(punched[3].position == 96000);
		pass.write(-12.0); // the control is still held: the lane writes nothing
		CHECK(!writing(pass.client, pass.lane));
		// The control released (the mouse button up): the block goes, and the release punches nothing out.
		pass.release();
		CHECK(!writing(pass.client, pass.lane));
		CHECK(writtenPoints(pass.client, pass.track, pass.lane).size() == 4);
		pass.write(-9.0); // touched again after the jump
		CHECK(writing(pass.client, pass.lane));
		const std::vector<Written> written = writtenPoints(pass.client, pass.track, pass.lane);
		const Written* again = pointWith(written, -9.0);
		REQUIRE(again != nullptr);
		CHECK(again->position == 0); // the new pass at the locate's target
	}

	SECTION("latch: a release doesn't punch a running pass out")
	{
		OfflinePass pass;
		pass.render(4800);
		pass.write(-3.0);
		pass.render(4800); // the cursor at 9600
		pass.release();
		CHECK(writing(pass.client, pass.lane)); // the pass goes on in latch mode
		pass.render(4800);                      // the cursor at 14400
		pass.write(0.0);
		CHECK(writing(pass.client, pass.lane));
		const std::vector<Written> written = writtenPoints(pass.client, pass.track, pass.lane);
		const Written* held = pointWith(written, 0.0);
		REQUIRE(held != nullptr);
		CHECK(held->position == 14400);
	}

	SECTION("cross-over: a release doesn't punch a running pass out either")
	{
		OfflinePass pass;
		run(pass.client, "automation.set", {{"writeMode", "crossover"}});
		pass.render(4800);
		pass.write(-3.0);
		pass.render(4800); // the cursor at 9600
		run(pass.client, "channel.set", {{"channel", pass.channel}, {"volume", -3.0}, {"released", true}});
		CHECK(writing(pass.client, pass.lane));
		pass.render(4800); // the cursor at 14400
		pass.write(0.0);
		CHECK(pointWith(writtenPoints(pass.client, pass.track, pass.lane), 0.0) != nullptr);
	}

	SECTION("touch: the release is the punch out")
	{
		OfflinePass pass;
		pass.previousCurve();
		run(pass.client, "automation.set", {{"writeMode", "touch"}});
		pass.render(4800);
		pass.write(-3.0);
		pass.render(4800); // the cursor at 9600
		pass.release();
		CHECK(!writing(pass.client, pass.lane));
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 4);
		CHECK(points[1].position == 4800);
		CHECK(points[1].value == -3.0);
		CHECK(points[2].position == 9600); // the punch out where the control was released
		CHECK(points[2].value == -6.0);    // back to the previously set value
		CHECK(points[2].shape == "step");
		CHECK(points[3].position == 96000);
	}

	SECTION("parameter.set released lifts the block of the parameter's lane")
	{
		OfflinePass pass;
		const ObjectId gain =
			idOf(run(pass.client, "automationLane.add",
					 {{"track", pass.track}, {"target", {{"type", "strip"}, {"parameter", 0}}}, {"write", true}}),
				"lane");
		pass.render(4800);
		run(pass.client, "parameter.set",
			{{"channel", pass.channel}, {"target", {{"type", "strip"}, {"parameter", 0}}}, {"value", 6.0}});
		CHECK(writing(pass.client, gain));
		pass.render(4800); // the cursor at 9600
		run(pass.client, "transport.locate", {{"position", 0}});
		CHECK(!writing(pass.client, gain));
		run(pass.client, "parameter.set",
			{{"channel", pass.channel}, {"target", {{"type", "strip"}, {"parameter", 0}}}, {"released", true}});
		run(pass.client, "parameter.set",
			{{"channel", pass.channel}, {"target", {{"type", "strip"}, {"parameter", 0}}}, {"value", 3.0}});
		CHECK(writing(pass.client, gain));
		CHECK(pointWith(writtenPoints(pass.client, pass.track, gain), 3.0) != nullptr);
	}

	SECTION("the cycle's jump: released in one lap, touched again in the next writes there")
	{
		OfflinePass pass;
		pass.previousCurve();
		run(pass.client, "transport.set", {{"left", 0}, {"right", 24000}, {"cycle", true}});
		pass.render(6000); // the cursor at 6000, lap 0
		pass.write(-3.0);
		CHECK(writing(pass.client, pass.lane));
		pass.render(20000); // past the right locator: the cycle jumped, the cursor at 2000 of the next lap
		CHECK(pass.cursor() == 2000);
		CHECK(run(pass.client, "transport.get").at("laps").get<uint64_t>() == 1);
		pass.write(-12.0); // the write finds the lap: punched out at the right locator, blocked
		CHECK(!writing(pass.client, pass.lane));
		const std::vector<Written> punched = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(punched.size() == 4);
		CHECK(punched[1].position == 6000);
		CHECK(punched[1].value == -3.0);
		CHECK(punched[2].position == 24000); // the right locator
		CHECK(punched[2].value == -3.0);
		CHECK(punched[2].shape == "step");
		pass.release();
		pass.write(-9.0); // touched again in the new lap
		CHECK(writing(pass.client, pass.lane));
		const std::vector<Written> written = writtenPoints(pass.client, pass.track, pass.lane);
		const Written* again = pointWith(written, -9.0);
		REQUIRE(again != nullptr);
		CHECK(again->position == 2000);
	}
}

TEST_CASE("a control released before a jump doesn't block the lane's next touch (p. 894)", "[integration]")
{
	const std::string mode = GENERATE(std::string("latch"), std::string("crossover"));
	CAPTURE(mode);
	OfflinePass pass; // playback advanced offline by audio.render: every command lands at a known position
	pass.previousCurve();
	run(pass.client, "automation.set", {{"writeMode", mode}});
	pass.render(4800);
	pass.write(-3.0);
	pass.render(4800); // the cursor at 9600
	// The control released while the pass runs: in latch and cross-over mode that doesn't punch the pass out,
	// it only says the control is no longer held.
	pass.release();
	CHECK(writing(pass.client, pass.lane));

	SECTION("a locate after the release punches out where playback was, and the next touch writes")
	{
		run(pass.client, "transport.locate", {{"position", 0}});
		CHECK(!writing(pass.client, pass.lane));
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		REQUIRE(points.size() == 4);
		CHECK(points[1].position == 4800);
		CHECK(points[1].value == -3.0);
		CHECK(points[2].position == 9600); // where playback was, not where it went
		CHECK(points[2].value == -3.0);    // kept: latch and cross-over keep the last value
		CHECK(points[3].position == 96000);
		pass.write(-12.0); // touched again after the jump: the control was released before it
		CHECK(writing(pass.client, pass.lane));
		const std::vector<Written> written = writtenPoints(pass.client, pass.track, pass.lane);
		const Written* again = pointWith(written, -12.0);
		REQUIRE(again != nullptr);
		CHECK(again->position == 0);
	}

	SECTION(
		"the cycle's jump after the release punches out at the right locator, and the next touch in the new lap writes")
	{
		run(pass.client, "transport.set", {{"left", 0}, {"right", 24000}, {"cycle", true}});
		pass.render(20000); // past the right locator: the cycle jumped, the cursor at 5600 of the next lap
		CHECK(pass.cursor() == 5600);
		CHECK(run(pass.client, "transport.get").at("laps").get<uint64_t>() == 1);
		pass.write(-12.0); // the write finds the lap: punched out at the right locator, not blocked
		CHECK(writing(pass.client, pass.lane)); // the control was released before the jump: the new lap writes
		const std::vector<Written> written = writtenPoints(pass.client, pass.track, pass.lane);
		const Written* again = pointWith(written, -12.0);
		REQUIRE(again != nullptr);
		CHECK(again->position == 5600);
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
		const Written* atRight = nullptr;
		for (const Written& point : points)
			if (point.position == 24000)
				atRight = &point;
		REQUIRE(atRight != nullptr); // the first lap's pass punched out at the right locator
		CHECK(atRight->value == -3.0);
	}
}

TEST_CASE("an arranger jump while playing is a transport jump for a write pass (p. 894)", "[integration]")
{
	const bool continues = GENERATE(false, true);
	CAPTURE(continues);
	// Two arranger events with a gap between them: A 0..9600, B 19200..28800 samples (the arranger track is
	// linear: positions in samples). Playback is driven offline by audio.render, so every command lands at a
	// known position. The first point of the lane is the value from before the first write (#2990).
	OfflineArranger song(9600, 19200, 28800, "none");
	run(song.client, "automation.set", {{"continueOnTransportJump", continues}});

	SECTION("arranger.goToStep while playing punches the pass out where playback was")
	{
		song.render(2400);
		song.write(-3.0);
		CHECK(writing(song.client, song.lane));
		song.render(1200); // the cursor at 3600, in the first event
		CHECK(song.cursor() == 3600);
		run(song.client, "arranger.goToStep", {{"step", 1}}); // jump mode none: at once to the second step
		CHECK(song.cursor() == 19200);
		CHECK(!writing(song.client, song.lane)); // punched out at the jump
		const std::vector<Written> points = writtenPoints(song.client, song.track, song.lane);
		REQUIRE(points.size() == 3);
		CHECK(points[1].position == 2400); // the write in the first event
		CHECK(points[1].value == -3.0);
		CHECK(points[2].position == 3600); // where playback was, not where the step went
		CHECK(points[2].value == -3.0);    // kept: the control is held, latch keeps the last value
		CHECK(points[2].shape == "step");
		song.render(2000); // the cursor at 21200, in the second event
		CHECK(song.cursor() == 21200);
		song.write(-15.0);
		if (!continues)
		{
			CHECK(!writing(song.client, song.lane)); // the control is held across the jump: blocked
			CHECK(writtenPoints(song.client, song.track, song.lane).size() == 3);
			song.release();
			song.write(-9.0);
			CHECK(writing(song.client, song.lane));
			const std::vector<Written> written = writtenPoints(song.client, song.track, song.lane);
			const Written* again = pointWith(written, -9.0);
			REQUIRE(again != nullptr);
			CHECK(again->position == 21200);
		}
		else
		{
			CHECK(writing(song.client, song.lane)); // writing goes on at the new position
			const std::vector<Written> written = writtenPoints(song.client, song.track, song.lane);
			const Written* on = pointWith(written, -15.0);
			REQUIRE(on != nullptr);
			CHECK(on->position == 21200);
		}
	}

	SECTION("the chain's own turn to the next step punches the pass out where playback was")
	{
		song.render(2400);
		song.write(-3.0);
		CHECK(writing(song.client, song.lane));
		song.render(8000); // the first event ended at 9600: the chain turned, the cursor at 20000
		CHECK(song.cursor() == 20000);
		CHECK(song.arrangerJumps() == 1);
		song.write(-12.0); // the next touch finds the turn
		const std::vector<Written> points = writtenPoints(song.client, song.track, song.lane);
		if (!continues)
		{
			CHECK(!writing(song.client, song.lane)); // punched out at the turn, blocked: the control is held
			REQUIRE(points.size() == 3);
			CHECK(points[1].position == 2400);
			CHECK(points[1].value == -3.0);
			CHECK(points[2].position == 9600); // where playback was: the event's end the chain turned at
			CHECK(points[2].value == -3.0);
		}
		else
		{
			CHECK(writing(song.client, song.lane)); // a new pass where playback went
			REQUIRE(points.size() == 4);
			CHECK(points[1].value == -3.0);
			CHECK(points[2].position == 9600);
			CHECK(points[2].value == -3.0); // kept: the control is held
			CHECK(points[3].position == 20000);
			CHECK(points[3].value == -12.0);
		}
	}
}

TEST_CASE(
	"automation.syncLaps ends a pass after the chain's own arranger turn without a next write (#2461)", "[integration]")
{
	// A 0..9600, B 19200..28800: the chain turns at 9600 and playback goes on at 19200.
	OfflineArranger song(9600, 19200, 28800, "none");
	song.render(2400);
	song.write(-3.0);
	CHECK(writing(song.client, song.lane));
	song.render(8000); // the turn: the cursor at 20000
	CHECK(song.arrangerJumps() == 1);
	CHECK(writing(song.client, song.lane)); // nobody told the engine yet
	run(song.client, "automation.syncLaps");
	CHECK(!writing(song.client, song.lane));
	const std::vector<Written> points = writtenPoints(song.client, song.track, song.lane);
	REQUIRE(points.size() == 3);
	CHECK(points[2].position == 9600); // where playback was: the event's end the chain turned at
	CHECK(points[2].value == -3.0);
	// The control is held: the lane stays blocked until it is released.
	song.write(-12.0);
	CHECK(!writing(song.client, song.lane));
	CHECK(writtenPoints(song.client, song.track, song.lane).size() == 3);
	song.release();
	song.write(-9.0);
	CHECK(writing(song.client, song.lane));
}

TEST_CASE("a chain turn that doesn't move playback is no transport jump for a write pass (p. 894)", "[integration]")
{
	const bool continues = GENERATE(false, true);
	CAPTURE(continues);
	// Two directly adjacent arranger events: A 0..9600, B 9600..19200 samples (the arranger track is linear:
	// positions in samples). The chain turns at 9600 and ends at 19200, both without moving playback. Playback
	// is driven offline by audio.render, so every command lands at a known position.
	OfflineArranger song(9600, 9600, 19200, "none");
	run(song.client, "automation.set", {{"continueOnTransportJump", continues}});

	song.render(2400);
	song.write(-3.0);
	CHECK(writing(song.client, song.lane));
	song.render(8000); // across the border at 9600: the cursor at 10400, in the second event
	CHECK(song.cursor() == 10400);
	CHECK(song.arrangerJumps() == 0); // the turn at 9600 didn't move playback: no jump
	song.write(-12.0);
	CHECK(writing(song.client, song.lane)); // the same pass keeps writing: the border is no jump
	song.render(10000);                     // past the chain's end at 19200: the cursor at 20400
	CHECK(song.cursor() == 20400);
	CHECK(song.arrangerJumps() == 0); // the chain's end is no jump either
	song.write(-9.0);
	CHECK(writing(song.client, song.lane));
	const std::vector<Written> points = writtenPoints(song.client, song.track, song.lane); // [0]: before the write
	REQUIRE(points.size() == 4);
	CHECK(points[1].position == 2400);
	CHECK(points[1].value == -3.0);
	CHECK(points[2].position == 10400); // in the second event, where playback went on without a jump
	CHECK(points[2].value == -12.0);
	CHECK(points[3].position == 20400); // past the chain's end
	CHECK(points[3].value == -9.0);
}

TEST_CASE(
	"a queued arranger jump punches a write pass out at the jump point, not at the click (p. 894)", "[integration]")
{
	const bool continues = GENERATE(false, true);
	CAPTURE(continues);
	// Two arranger events with a gap between them: A 0..9600, B 19200..28800 samples (the arranger track is
	// linear: positions in samples). With the jump mode end, a step chosen while playing waits for the end of
	// the event playing: the jump point at 9600. Playback is driven offline by audio.render, so every command
	// lands at a known position.
	OfflineArranger song(9600, 19200, 28800, "end");
	run(song.client, "automation.set", {{"continueOnTransportJump", continues}});
	song.render(2400);
	song.write(-3.0);
	CHECK(writing(song.client, song.lane));
	run(song.client, "arranger.goToStep", {{"step", 1}}); // queued: at the end of the event playing, not at the click
	CHECK(song.cursor() == 2400);                         // no jump yet
	CHECK(writing(song.client, song.lane));               // no punch out at the click
	song.render(4800);                                    // the cursor at 7200, still before the jump point at 9600
	CHECK(song.cursor() == 7200);
	song.write(-6.0);
	CHECK(writing(song.client, song.lane)); // the pass keeps writing until the jump point
	const std::vector<Written> written = writtenPoints(song.client, song.track, song.lane);
	const Written* until = pointWith(written, -6.0);
	REQUIRE(until != nullptr);
	CHECK(until->position == 7200);
	song.render(4800); // the jump point at 9600 passed: the chain turned, the cursor at 21600
	CHECK(song.cursor() == 21600);
	CHECK(song.arrangerJumps() == 1);
	song.write(-12.0); // the next touch finds the turn
	const std::vector<Written> points = writtenPoints(song.client, song.track, song.lane); // [0]: before the write
	if (!continues)
	{
		CHECK(!writing(song.client, song.lane)); // punched out at the jump point, blocked: the control is held
		REQUIRE(points.size() == 4);
		CHECK(points[1].position == 2400);
		CHECK(points[1].value == -3.0);
		CHECK(points[2].position == 7200);
		CHECK(points[2].value == -6.0);    // written before the jump point
		CHECK(points[3].position == 9600); // the jump point the chain turned at
		CHECK(points[3].value == -6.0);
		CHECK(points[3].shape == "step");
	}
	else
	{
		CHECK(writing(song.client, song.lane)); // a new pass where playback went
		REQUIRE(points.size() == 5);
		CHECK(points[1].value == -3.0);
		CHECK(points[2].value == -6.0);
		CHECK(points[3].position == 9600);
		CHECK(points[3].value == -6.0); // kept: the control is held
		CHECK(points[4].position == 21600);
		CHECK(points[4].value == -12.0);
	}
}

TEST_CASE("punching out applies spike detection in milliseconds (p. 894)", "[integration][realtime]")
{
	// A wall-clock deadline: the first -20 is only a spike if the writes around it land within 200 ms.
	WritePass pass;
	run(pass.client, "automation.set", {{"spikeDetectionRange", 200}}); // 9600 samples at 48 kHz
	pass.writeAfter(4800, -3.0);
	pass.writeAfter(128, -20.0); // its neighbours a few blocks apart: a spike
	pass.writeAfter(128, -3.0);
	pass.writeAfter(7200, -20.0); // its neighbours more than 14400 samples apart: kept
	pass.writeAfter(7200, -3.0);
	REQUIRE(waitPast(pass.client, pass.cursor() + 1200));
	run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
	// The fader's value before the pass, from the project's start; the last one latches at the punch out.
	CHECK(pass.values() == std::vector<double>{-12.0, -3.0, -3.0, -20.0, -3.0, -3.0});
}

TEST_CASE("punching out applies reduction by the parameter's range (p. 894)", "[integration]")
{
	// 100 % removes a point within 0.15 dB of the line, 50 % keeps one 0.1 dB off it.
	const int level = GENERATE(50, 100);
	CAPTURE(level);
	WritePass pass;
	run(pass.client, "automation.set", {{"reductionLevel", level}});
	pass.writeAfter(4800, -3.0);
	pass.writeAfter(1200, -3.1);
	pass.writeAfter(1200, -3.0);
	REQUIRE(waitPast(pass.client, pass.cursor() + 1200));
	run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
	CHECK(pass.values() ==
		(level == 100 ? std::vector<double>{-12.0, -3.0, -3.0, -3.0}
					  : std::vector<double>{-12.0, -3.0, -3.1, -3.0, -3.0})); // -12: before the pass
}

TEST_CASE("in touch mode the parameter returns to the previous value over the return time (p. 894)", "[integration]")
{
	WritePass pass;
	pass.previousCurve();
	run(pass.client, "automation.set", {{"writeMode", "touch"}, {"returnTime", 0.1}});
	REQUIRE(waitPast(pass.client, 4800));
	pass.write(-3.0);
	REQUIRE(waitPast(pass.client, 9600));
	run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
	const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
	REQUIRE(points.size() == 5);
	CHECK(points[1].value == -3.0);
	CHECK(points[2].position > 9600); // the punch out: the value released
	CHECK(points[2].value == -3.0);
	CHECK(points[2].shape == "linear");
	CHECK(points[3].position == points[2].position + 4800); // 0.1 s later, back at the previous curve
	CHECK(points[3].value == -6.0);
	CHECK(points[3].shape == "step"); // as the previous curve goes on from there
	CHECK(points[4].position == 96000);
}

TEST_CASE("punching out leaves out the points a pass repeated", "[integration]")
{
	WritePass pass;
	pass.previousCurve();
	REQUIRE(waitPast(pass.client, 4800));
	pass.write(-3.0);
	REQUIRE(waitPast(pass.client, 9600));
	pass.write(-3.0);
	REQUIRE(waitPast(pass.client, 14400));
	pass.write(-3.0);
	REQUIRE(waitPast(pass.client, 19200));
	run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
	const std::vector<Written> points = writtenPoints(pass.client, pass.track, pass.lane);
	REQUIRE(points.size() == 5); // the second -3 is gone
	CHECK(points[1].value == -3.0);
	CHECK(points[2].position > 14400);
	CHECK(points[2].value == -3.0);
	CHECK(points[3].value == -3.0);
	CHECK(points[3].shape == "step");
}

TEST_CASE("parameter.set writes the parameters of write-enabled lanes, the channel strip's too", "[integration]")
{
	WritePass pass;
	const ObjectId gain =
		idOf(run(pass.client, "automationLane.add",
				 {{"track", pass.track}, {"target", {{"type", "strip"}, {"parameter", 0}}}, // pre gain
					 {"write", true}}),
			"lane");
	REQUIRE(waitPast(pass.client, 4800));
	run(pass.client, "parameter.set",
		{{"channel", pass.channel}, {"target", {{"type", "strip"}, {"parameter", 0}}}, {"value", 6.0}});
	run(pass.client, "parameter.set", {{"channel", pass.channel}, {"target", {{"type", "volume"}}}, {"value", -3.0}});
	CHECK(writing(pass.client, gain));
	CHECK(writing(pass.client, pass.lane));
	REQUIRE(waitPast(pass.client, pass.cursor() + 1200));
	run(pass.client, "automation.punchOut", {{"track", pass.track}});
	const std::vector<Written> gains = writtenPoints(pass.client, pass.track, gain);
	REQUIRE(gains.size() == 3);
	CHECK(gains[0].value == 0.0); // before the write, from the project's start (#2990)
	CHECK(gains[0].position == 0);
	CHECK(gains[1].value == 6.0);
	CHECK(gains[2].value == 6.0); // latched
	CHECK(gains[2].shape == "step");
	REQUIRE(writtenPoints(pass.client, pass.track, pass.lane).size() == 3);
	CHECK(writtenPoints(pass.client, pass.track, pass.lane)[1].value == -3.0);
}

namespace
{
	std::vector<AutomationPoint> passPoints(std::initializer_list<std::pair<int64_t, double>> values)
	{
		std::vector<AutomationPoint> points;
		for (const auto& [position, value] : values)
		{
			AutomationPoint point;
			point.position = {gnubase::time::TimeBase::Linear, position};
			point.value = value;
			points.push_back(point);
		}
		return points;
	}

	std::vector<std::pair<int64_t, double>> valuesOf(const std::vector<AutomationPoint>& points)
	{
		std::vector<std::pair<int64_t, double>> values;
		values.reserve(points.size());
		for (const AutomationPoint& point : points)
			values.emplace_back(point.position.value, point.value);
		return values;
	}
}

TEST_CASE("reduction keeps the points a pass's curve needs within its tolerance (p. 894)", "[unit]")
{
	std::vector<AutomationPoint> points = passPoints({{0, 0.0}, {10, 1.0}, {20, 2.001}, {30, 3.0}, {40, 0.0}});
	reducePoints(points, 0.0, false);
	CHECK(points.size() == 5); // nothing lies exactly on a line between its neighbours
	reducePoints(points, 0.01, false);
	CHECK(valuesOf(points) == std::vector<std::pair<int64_t, double>>{{0, 0.0}, {30, 3.0}, {40, 0.0}});

	std::vector<AutomationPoint> repeated = passPoints({{0, -3.0}, {10, -3.0}, {20, -3.0}, {30, 0.0}});
	reducePoints(repeated, 0.0, false);
	CHECK(valuesOf(repeated) == std::vector<std::pair<int64_t, double>>{{0, -3.0}, {20, -3.0}, {30, 0.0}});

	std::vector<AutomationPoint> steps = passPoints({{0, 0.0}, {10, 1.0}, {20, 1.0}, {30, 0.0}, {40, 0.0}});
	reducePoints(steps, 0.0, true);
	CHECK(valuesOf(steps) == std::vector<std::pair<int64_t, double>>{{0, 0.0}, {10, 1.0}, {30, 0.0}, {40, 0.0}});
}

TEST_CASE("spike detection removes a sudden change and back within its range (p. 894)", "[unit]")
{
	std::vector<AutomationPoint> points =
		passPoints({{0, 0.0}, {100, 0.0}, {150, 6.0}, {200, 0.0}, {1000, 0.0}, {1100, 6.0}, {1600, 0.0}});
	removeSpikes(points, 200);
	CHECK(valuesOf(points) ==
		std::vector<std::pair<int64_t, double>>{
			{0, 0.0}, {100, 0.0}, {200, 0.0}, {1000, 0.0}, {1100, 6.0}, {1600, 0.0}});
	removeSpikes(points, 0); // off
	CHECK(points.size() == 6);
}

TEST_CASE(
	"Suspend Read of a parameter group stops its lanes playing, saved with the project (pp. 892-893)", "[integration]")
{
	Mixer mixer(64);
	run(mixer.client, "channel.set", {{"channel", mixer.channel}, {"volume", -6.0}});
	const ObjectId lane = mixer.lane({{"type", "volume"}});
	mixer.add(lane, {{0, -60.0, "step"}});
	// The groups come back sorted by name, whatever the order given; an unknown one is refused.
	CHECK(run(mixer.client, "automation.set", {{"suspendRead", {"mute", "volume"}}}).at("suspendRead") ==
		Json{"mute", "volume"});
	reject(mixer.client, "automation.set", {{"suspendRead", {"loudness"}}});

	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 2000}});
	Mixer reference(64);
	run(reference.client, "channel.set", {{"channel", reference.channel}, {"volume", -6.0}});
	run(reference.client, "audio.render", {{"frames", 2000}});
	CHECK(mixer.capture(0, 2000) == reference.capture(0, 2000));

	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "suspended.dawproject").u8string();
	run(mixer.client, "project.save", {{"path", path}});
	run(mixer.client, "project.new");
	CHECK(run(mixer.client, "automation.get").at("suspendRead") == Json::array());
	run(mixer.client, "project.load", {{"path", path}});
	CHECK(run(mixer.client, "automation.get").at("suspendRead") == Json{"mute", "volume"});

	// Reading again plays the curve.
	run(mixer.client, "automation.set", {{"suspendRead", Json::array()}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 2000}});
	const std::vector<float> played =
		run(mixer.client, "audio.capture", {{"channel", 0}, {"start", 2000}, {"frames", 2000}})
			.at("samples")
			.get<std::vector<float>>(); // the second render's frames
	CHECK(std::all_of(played.begin(), played.end(), [](float sample) { return std::abs(sample) <= 1e-3f; })); // -60 dB
}

TEST_CASE("a suspended lane does not read, and the lane flags round-trip through the project file", "[integration]")
{
	Mixer mixer(64);
	run(mixer.client, "channel.set", {{"channel", mixer.channel}, {"volume", -6.0}});
	const ObjectId lane = mixer.lane({{"type", "volume"}});
	mixer.add(lane, {{0, -60.0, "step"}});
	run(mixer.client, "automationLane.set",
		{{"lane", lane}, {"suspendRead", true}, {"write", true}, {"suspendWrite", true}});
	const Json listed = run(mixer.client, "automationLane.list", {{"track", mixer.track}}).at("lanes")[0];
	CHECK(listed.at("suspendRead") == true);
	CHECK(listed.at("write") == true);
	CHECK(listed.at("suspendWrite") == true);

	// While suspended, the curve doesn't play: what renders is the static value, as without the lane.
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 2000}});
	Mixer reference(64);
	run(reference.client, "channel.set", {{"channel", reference.channel}, {"volume", -6.0}});
	run(reference.client, "audio.render", {{"frames", 2000}});
	const std::vector<float> suspended = mixer.capture(0, 2000);
	const std::vector<float> staticValue = reference.capture(0, 2000);
	REQUIRE(suspended.size() == staticValue.size());
	for (size_t i = 0; i < suspended.size(); ++i)
		CHECK(suspended[i] == staticValue[i]);

	// The flags are saved with the project and come back.
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "suspended.dawproject").u8string();
	run(mixer.client, "project.save", {{"path", path}});
	run(mixer.client, "project.load", {{"path", path}});
	const Json reloaded = run(mixer.client, "automationLane.list", {{"track", mixer.track}}).at("lanes")[0];
	CHECK(reloaded.at("read") == true);
	CHECK(reloaded.at("suspendRead") == true);
	CHECK(reloaded.at("write") == true);
	CHECK(reloaded.at("suspendWrite") == true);
	CHECK(reloaded.at("points").size() == 1);

	// Reading again plays the curve.
	run(mixer.client, "automationLane.set", {{"lane", reloaded.at("id").get<ObjectId>()}, {"suspendRead", false}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 2000}});
	const std::vector<float> played =
		run(mixer.client, "audio.capture", {{"channel", 0}, {"start", 2000}, {"frames", 2000}})
			.at("samples")
			.get<std::vector<float>>(); // the second render's frames
	bool silent = true;
	for (const float sample : played)
		if (std::abs(sample) > 1e-3f) // the curve at -60 dB plays
			silent = false;
	CHECK(silent);
}
