// SPDX-License-Identifier: GPL-3.0-or-later
// Anticipative processing in the audio engine (#1866): the user setting audio.prefetch, which tracks' inserts run
// ahead of the device, and that what they play stays the same.
#include "engine/document/document.h"
#include "engine/document/stripparameters.h"
#include "engine/engine.h"
#include "engine/processors/testsynth.h"
#include "platform/midi/dummyport.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "engine/plugins/pluginmanager.h"
#include "pluginhost/testformat.h"
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using gnubase::test::ticks;

namespace
{
	constexpr int g_block = 128;
	constexpr int64_t g_clip = 240000;

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	ObjectId idOf(const Json& result, const char* kind)
	{
		return result.at(kind).at("id").get<ObjectId>();
	}

	const Json* graphNode(const Json& graph, const char* kind, ObjectId object)
	{
		for (const Json& node : graph.at("nodes"))
			if (node.at("kind") == kind && node.at("object") == object)
				return &node;
		return nullptr;
	}

	ObjectId mainOf(const Json& project)
	{
		for (const Json& bus : project.at("busses"))
			if (bus.at("mainMix").get<bool>())
				return bus.at("id").get<ObjectId>();
		return 0;
	}

	// Frame f is (f + 1) / 2^18 on both channels: the values are exact in float and say where they come from.
	float ramp(int64_t frame)
	{
		return static_cast<float>(frame + 1) / 262144.0f;
	}

	class Song
	{
	public:
		explicit Song(int outputChannels = 2, bool midiLoopback = false)
			: engine(gnubase::audio::makeBackends(), {}, midiBackends(midiLoopback))
		{
			gnubase::test::Audio audio;
			audio.channels = 2;
			audio.sampleRate = 48000;
			for (int64_t f = 0; f < g_clip; ++f)
				audio.samples.insert(audio.samples.end(), 2, ramp(f));
			const std::filesystem::path file = m_dir.path() / "ramp.wav";
			gnubase::test::writeWav(file, audio);
			run(client, "audio.setDevice",
				{{"blockSize", g_block}, {"inputChannels", 2}, {"outputChannels", outputChannels},
					{"captureSeconds", 10}});
			const ObjectId media = idOf(run(client, "media.add", {{"path", file.u8string()}}), "media");
			m_media = idOf(run(client, "clip.add", {{"media", media}}), "clip");
		}

		// An audio track that plays length frames of the ramp from offset at each position.
		std::pair<ObjectId, ObjectId> addTrack(const std::vector<int64_t>& positions, int64_t offset, int64_t length)
		{
			const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
			const ObjectId track = idOf(added, "track");
			for (const int64_t position : positions)
				run(client, "audioEvent.add",
					{{"track", track}, {"clip", m_media}, {"position", position}, {"offset", offset},
						{"length", length}});
			return {track, idOf(added, "channel")};
		}

		ObjectId insert(ObjectId channel, const char* plugin)
		{
			const ObjectId slot =
				idOf(run(client, "plugin.insert", {{"channel", channel}, {"plugin", plugin}}), "slot");
			gnubase::test::waitForPlugin(client, slot);
			return slot;
		}

		void automate(ObjectId track, const Json& target, const std::vector<std::pair<int64_t, double>>& points)
		{
			const ObjectId lane =
				idOf(run(client, "automationLane.add", {{"track", track}, {"target", target}}), "lane");
			Json list = Json::array();
			for (const auto& [position, value] : points)
				list.push_back({{"position", position}, {"value", value}});
			run(client, "automationPoint.add", {{"lane", lane}, {"points", list}});
		}

		void setLevel(const char* level) { run(client, "settings.set", {{"key", "audio.prefetch"}, {"value", level}}); }

		Json prefetch() { return run(client, "audio.get").at("prefetch"); }
		int64_t played() { return run(client, "audio.get").at("position").get<int64_t>(); }

		// Lets a running device play until it has played frames frames in all.
		void playUntil(int64_t frames)
		{
			while (played() < frames)
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}

		std::vector<float> captured(int64_t frames, int channel = 0)
		{
			return run(client, "audio.capture", {{"channel", channel}, {"start", 0}, {"frames", frames}})
				.at("samples")
				.get<std::vector<float>>();
		}

	private:
		gnubase::test::TempDir m_dir;
		ObjectId m_media = 0;

		static std::vector<std::unique_ptr<gnubase::midi::Backend>> midiBackends(bool loopback)
		{
			if (!loopback)
				return gnubase::midi::makeBackends();
			auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
			dummy->addLoopback("Synth");
			std::vector<std::unique_ptr<gnubase::midi::Backend>> backends;
			backends.push_back(std::move(dummy));
			return backends;
		}

	public:
		Engine engine;
		Client client{engine};
	};

	// The channels and output busses that run ahead in graph.get are as many as audio.get's prefetch.channels.
	void checkPrefetchCount(Client& client)
	{
		const Json graph = run(client, "graph.get");
		const int channels = run(client, "audio.get").at("prefetch").at("channels").get<int>();
		int ahead = 0;
		for (const Json& node : graph.at("nodes"))
		{
			const std::string kind = node.at("kind").get<std::string>();
			if ((kind == "channel" || kind == "outputBus") && node.at("live") == false)
				++ahead;
		}
		CHECK(ahead == channels);
	}

	// Tracks with inserts that remember what they got, automation of a fader and of a plugin, a send and an effect
	// channel; one track without inserts and one that is monitored.
	void arrange(Song& song)
	{
		const auto [first, firstChannel] = song.addTrack({0, 9000, 30000, 48000}, 5000, 8000);
		song.insert(firstChannel, "builtin:delay");
		const ObjectId gain = song.insert(firstChannel, "builtin:gainPan");
		song.automate(first, {{"type", "volume"}}, {{0, 0.0}, {960, -20.0}, {2000, -3.0}});
		song.automate(first, {{"type", "plugin"}, {"slot", gain}, {"parameter", 0}}, {{0, -6.0}, {1500, 3.0}});
		const auto [second, secondChannel] = song.addTrack({2000, 10000}, 0, 70000);
		song.insert(secondChannel, "builtin:eq");
		song.insert(secondChannel, "builtin:limiter");
		const ObjectId effect = idOf(run(song.client, "track.add", {{"type", "effect"}}), "channel");
		song.insert(effect, "builtin:delay");
		run(song.client, "channel.set",
			{{"channel", secondChannel},
				{"sends", {{{"send", 1}, {"destination", effect}, {"on", true}, {"level", -3.0}}}}});
		song.addTrack({0}, 100, 60000);
		const auto [live, liveChannel] = song.addTrack({500}, 0, 60000);
		song.insert(liveChannel, "builtin:delay");
		run(song.client, "channel.set", {{"channel", liveChannel}, {"monitor", true}});
	}

	// A track with an insert before and one after its fader, whose automation the source node plays.
	void addPostFader(Song& song)
	{
		const auto [track, channel] = song.addTrack({0}, 700, 90000);
		song.insert(channel, "builtin:delay");
		const ObjectId gain = song.insert(channel, "builtin:gainPan");
		run(song.client, "channel.set", {{"channel", channel}, {"preFaderSlots", 1}});
		song.automate(track, {{"type", "plugin"}, {"slot", gain}, {"parameter", 0}},
			{{0, -12.0}, {1500, 3.0}, {2500, -6.0}, {5000, 0.0}});
	}

	std::vector<float> render(const char* level, int threads, bool cycle)
	{
		Song song;
		arrange(song);
		addPostFader(song);
		song.setLevel(level);
		song.engine.waitForPrefetch(true);
		CHECK(song.prefetch().at("channels") == (std::string(level) == "off" ? 0 : 3));
		run(song.client, "audio.setProcessing", {{"threads", threads}});
		if (cycle)
			run(song.client, "transport.set", {{"left", 7000}, {"right", 33333}, {"cycle", true}});
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", 100000}});
		const Json status = run(song.client, "audio.get");
		CHECK(status.at("playbackDropouts") == 0);
		CHECK(status.at("prefetch").at("dropouts") == 0);
		return song.captured(100000);
	}

	// An instrument track playing testSynth notes at positions, length samples long, with inserts and automation.
	std::pair<ObjectId, ObjectId> addInstrument(
		Song& song, const std::vector<std::pair<int64_t, int64_t>>& notes, int firstPitch, bool inserts)
	{
		const Json added = run(
			song.client, "track.add", {{"type", "instrument"}, {"timeBase", "linear"}, {"instrument", "testSynth"}});
		const ObjectId track = idOf(added, "track");
		const ObjectId channel = idOf(added, "channel");
		if (inserts)
		{
			song.insert(channel, "builtin:delay");
			const ObjectId gain = song.insert(channel, "builtin:gainPan");
			song.automate(
				track, {{"type", "plugin"}, {"slot", gain}, {"parameter", 0}}, {{0, -6.0}, {1500, 3.0}, {2500, -12.0}});
		}
		song.automate(track, {{"type", "volume"}}, {{0, 0.0}, {960, -20.0}, {2000, -3.0}});
		const ObjectId lane = idOf(
			run(song.client, "automationLane.add",
				{{"track", track}, {"target", {{"type", "instrument"}, {"parameter", processors::TestSynth::Level}}}}),
			"lane");
		run(song.client, "automationPoint.add",
			{{"lane", lane},
				{"points",
					{{{"position", 0}, {"value", 0.2}, {"shape", "step"}},
						{{"position", 6000}, {"value", 0.5}, {"shape", "step"}},
						{{"position", 18000}, {"value", 0.3}, {"shape", "step"}}}}});
		const ObjectId part =
			idOf(run(song.client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 100000}}), "part");
		Json list = Json::array();
		for (size_t i = 0; i < notes.size(); ++i)
			list.push_back({{"position", ticks(notes[i].first)}, {"length", ticks(notes[i].second)},
				{"pitch", firstPitch + static_cast<int>(i)}, {"velocity", 0.8}});
		run(song.client, "note.add", {{"part", part}, {"notes", list}});
		return {track, channel};
	}

	std::vector<float> renderInstruments(const char* level, int threads, bool cycle)
	{
		Song song;
		addInstrument(song, {{0, 6000}, {12000, 6000}, {26000, 4000}, {44000, 12000}, {70000, 8000}}, 60, true);
		addInstrument(song, {{3000, 4000}, {16000, 8000}, {38000, 6000}, {60000, 10000}}, 67, false);
		song.setLevel(level);
		song.engine.waitForPrefetch(true);
		CHECK(song.prefetch().at("channels") == (std::string(level) == "off" ? 0 : 2));
		run(song.client, "audio.setProcessing", {{"threads", threads}});
		if (cycle)
			run(song.client, "transport.set", {{"left", 7000}, {"right", 33333}, {"cycle", true}});
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", 100000}});
		const Json status = run(song.client, "audio.get");
		CHECK(status.at("playbackDropouts") == 0);
		CHECK(status.at("prefetch").at("dropouts") == 0);
		return song.captured(100000);
	}
}

TEST_CASE("inserts that run ahead leave the output bit-identical, for any level and number of threads", "[integration]")
{
	const bool cycle = GENERATE(false, true);
	const std::vector<float> reference = render("off", 1, cycle);
	REQUIRE(std::any_of(reference.begin(), reference.end(), [](float sample) { return sample != 0.0f; }));
	const auto [level, threads] = GENERATE(std::pair("low", 1), std::pair("extra", 1), std::pair("extra", 4));
	CAPTURE(cycle, level, threads);
	CHECK(render(level, threads, cycle) == reference);
}

TEST_CASE("instrument tracks that run ahead leave the output bit-identical, for any level and number of threads",
	"[integration]")
{
	const bool cycle = GENERATE(false, true);
	const std::vector<float> reference = renderInstruments("off", 1, cycle);
	REQUIRE(std::any_of(reference.begin(), reference.end(), [](float sample) { return sample != 0.0f; }));
	const auto [level, threads] = GENERATE(std::pair("low", 1), std::pair("extra", 1), std::pair("extra", 4));
	CAPTURE(cycle, level, threads);
	CHECK(renderInstruments(level, threads, cycle) == reference);
}

namespace
{
	std::vector<float> renderGroups(const char* level, int threads, int64_t right)
	{
		Song song;
		// A track into a group with inserts, a track sending into an effect channel with inserts, and another track
		// into the main output bus with an insert.
		const auto [routed, routedChannel] = song.addTrack({0, 9000, 30000, 48000}, 5000, 8000);
		song.insert(routedChannel, "builtin:delay");
		const ObjectId group = idOf(run(song.client, "track.add", {{"type", "group"}}), "channel");
		song.insert(group, "builtin:eq");
		run(song.client, "channel.set", {{"channel", routedChannel}, {"output", group}});
		const auto [synth, synthChannel] = addInstrument(song, {{0, 6000}, {12000, 6000}, {30000, 8000}}, 60, true);
		(void)synth;
		run(song.client, "channel.set", {{"channel", synthChannel}, {"output", group}});
		const auto [sending, sendingChannel] = song.addTrack({2000, 10000}, 0, 70000);
		song.insert(sendingChannel, "builtin:limiter");
		const ObjectId effect = idOf(run(song.client, "track.add", {{"type", "effect"}}), "channel");
		song.insert(effect, "builtin:delay");
		run(song.client, "channel.set",
			{{"channel", sendingChannel},
				{"sends", {{{"send", 1}, {"destination", effect}, {"on", true}, {"level", -3.0}}}}});
		song.insert(song.addTrack({0}, 100, 60000).second, "builtin:gainPan");
		const Json project = run(song.client, "project.get");
		ObjectId main = 0;
		for (const Json& bus : project.at("busses"))
			if (bus.at("mainMix").get<bool>())
				main = bus.at("id").get<ObjectId>();
		REQUIRE(main != 0);
		song.insert(main, "builtin:gainPan");
		song.setLevel(level);
		song.engine.waitForPrefetch(true);
		CHECK(song.prefetch().at("channels") == (std::string(level) == "off" ? 0 : 7));
		run(song.client, "audio.setProcessing", {{"threads", threads}});
		if (right > 0)
			run(song.client, "transport.set", {{"left", 7000}, {"right", right}, {"cycle", true}});
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", 100000}});
		const Json status = run(song.client, "audio.get");
		CHECK(status.at("playbackDropouts") == 0);
		CHECK(status.at("prefetch").at("dropouts") == 0);
		return song.captured(100000);
	}
}

TEST_CASE("groups, effect channels and busses that run ahead leave the output bit-identical, for any level and threads",
	"[integration]")
{
	// The cycle's right locator: none, a long cycle, and one shorter than Extra's lead of 8192 frames (#3209).
	const auto right = GENERATE(int64_t{0}, int64_t{33333}, int64_t{12000});
	const std::vector<float> reference = renderGroups("off", 1, right);
	REQUIRE(std::any_of(reference.begin(), reference.end(), [](float sample) { return sample != 0.0f; }));
	const auto [level, threads] = GENERATE(std::pair("low", 1), std::pair("extra", 1), std::pair("extra", 4));
	CAPTURE(right, level, threads);
	CHECK(renderGroups(level, threads, right) == reference);
}

namespace
{
	// Renders frames of a track with an insert and a compressor into a group with an insert, and returns the meters
	// of the track's channel and the group's.
	Json renderMeters(const char* level, int64_t frames)
	{
		Song song;
		const auto [track, channel] = song.addTrack({0}, 0, 200000);
		song.insert(channel, "builtin:gainPan");
		run(song.client, "channel.set",
			{{"channel", channel}, {"strip", {{"compressor", {{"on", true}, {"threshold", -40.0}}}}}});
		const ObjectId group = idOf(run(song.client, "track.add", {{"type", "group"}}), "channel");
		song.insert(group, "builtin:eq");
		run(song.client, "channel.set", {{"channel", channel}, {"output", group}});
		song.setLevel(level);
		song.engine.waitForPrefetch(true);
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", frames}});
		return run(song.client, "meter.get", {{"channels", {channel, group}}});
	}
}

TEST_CASE("meters measure what plays rather than what runs ahead", "[integration]")
{
	const Json reference = renderMeters("off", 30080);
	const Json& strip = reference.at("channels").at(0);
	REQUIRE(!strip.at("peak").at(0).is_null());
	CHECK(strip.at("peak").at(0).get<double>() > -40.0);
	REQUIRE(!strip.at("gainReduction").at("compressor").is_null());
	CHECK(strip.at("gainReduction").at("compressor").get<double>() > 0.0);
	const Json ahead = renderMeters("extra", 30080);
	CHECK(ahead.at("channels") == reference.at("channels"));
}

TEST_CASE(
	"groups, effect channels and busses stay in the device's block while live input reaches them", "[integration]")
{
	Song song;
	const auto [track, channel] = song.addTrack({0}, 0, 48000);
	song.insert(channel, "builtin:gainPan");
	const ObjectId group = idOf(run(song.client, "track.add", {{"type", "group"}}), "channel");
	song.insert(group, "builtin:eq");
	run(song.client, "channel.set", {{"channel", channel}, {"output", group}});
	song.setLevel("normal");
	CHECK(song.prefetch().at("channels") == 2); // the track and its group
	const auto [live, liveChannel] = song.addTrack({0}, 100, 48000);
	song.insert(liveChannel, "builtin:delay");
	const ObjectId effect = idOf(run(song.client, "track.add", {{"type", "effect"}}), "channel");
	song.insert(effect, "builtin:delay");
	const auto sendTo = [&](ObjectId from, bool on)
	{
		run(song.client, "channel.set",
			{{"channel", from}, {"sends", {{{"send", 1}, {"destination", effect}, {"on", on}, {"level", 0.0}}}}});
	};
	sendTo(channel, true);
	CHECK(song.prefetch().at("channels") == 4); // the effect channel reads the track's send
	sendTo(liveChannel, true);
	CHECK(song.prefetch().at("channels") == 4);
	run(song.client, "channel.set", {{"channel", liveChannel}, {"monitor", true}});
	CHECK(song.prefetch().at("channels") == 2); // the effect stays live: the monitored track sends into it
	run(song.client, "channel.set", {{"channel", liveChannel}, {"monitor", false}});
	CHECK(song.prefetch().at("channels") == 4); // the live track runs ahead too now
	sendTo(liveChannel, false);
	CHECK(song.prefetch().at("channels") == 4);
	// A monitored track into a group keeps the group live.
	const ObjectId group2 = idOf(run(song.client, "track.add", {{"type", "group"}}), "channel");
	song.insert(group2, "builtin:eq");
	run(song.client, "channel.set", {{"channel", liveChannel}, {"output", group2}});
	sendTo(liveChannel, false);
	CHECK(song.prefetch().at("channels") == 5);
	run(song.client, "channel.set", {{"channel", liveChannel}, {"monitor", true}});
	CHECK(song.prefetch().at("channels") == 2); // the monitored track and its group stay live
	run(song.client, "channel.set", {{"channel", liveChannel}, {"monitor", false}});
	CHECK(song.prefetch().at("channels") == 5);
	// The main output bus stays live while a live track plays into it, and runs ahead once none does.
	const Json project = run(song.client, "project.get");
	ObjectId main = 0;
	for (const Json& bus : project.at("busses"))
		if (bus.at("mainMix").get<bool>())
			main = bus.at("id").get<ObjectId>();
	REQUIRE(main != 0);
	song.insert(main, "builtin:gainPan");
	CHECK(song.prefetch().at("channels") == 6);
	run(song.client, "channel.set", {{"channel", liveChannel}, {"monitor", true}});
	CHECK(song.prefetch().at("channels") == 2);
	run(song.client, "channel.set", {{"channel", liveChannel}, {"monitor", false}});
	CHECK(song.prefetch().at("channels") == 6);
}

TEST_CASE("audio.get tells the prefetch level, its latency and how many tracks run ahead", "[integration]")
{
	Song song;
	const std::pair<ObjectId, ObjectId> added = song.addTrack({0}, 0, 48000);
	const ObjectId track = added.first;
	const ObjectId channel = added.second;
	const ObjectId effect = idOf(run(song.client, "track.add", {{"type", "effect"}}), "channel");
	Json status = song.prefetch();
	CHECK(status.at("level") == "off"); // by default
	CHECK(status.at("latency") == 0);
	CHECK(status.at("latencies") == Json{{"low", 1024}, {"normal", 2048}, {"high", 4096}, {"extra", 8192}});

	song.setLevel("extra");
	status = song.prefetch();
	CHECK(status.at("level") == "extra");
	CHECK(status.at("latency") == 8192);
	CHECK(status.at("channels") == 0); // nothing to gain without inserts
	const ObjectId slot = song.insert(channel, "builtin:eq");
	CHECK(song.prefetch().at("channels") == 1);

	const auto liveWith = [&](const char* flag)
	{
		run(song.client, "channel.set", {{"channel", channel}, {flag, true}});
		CHECK(song.prefetch().at("channels") == 0);
		run(song.client, "channel.set", {{"channel", channel}, {flag, false}});
		CHECK(song.prefetch().at("channels") == 1);
	};
	liveWith("monitor");
	liveWith("recordEnable");
	// The clips are lined up with the group that plays into the track.
	const ObjectId group = idOf(run(song.client, "track.add", {{"type", "group"}}), "channel");
	run(song.client, "channel.set", {{"channel", channel}, {"input", group}});
	CHECK(song.prefetch().at("channels") == 0);
	run(song.client, "channel.set", {{"channel", channel}, {"input", 0}});
	CHECK(song.prefetch().at("channels") == 1);

	// Its send may play, but not from a curve, which the send reads from the track's source node.
	run(song.client, "channel.set",
		{{"channel", channel}, {"sends", {{{"send", 1}, {"destination", effect}, {"on", true}, {"level", 0.0}}}}});
	CHECK(song.prefetch().at("channels") == 1);
	song.automate(track, {{"type", "sendLevel"}, {"number", 1}}, {{0, -6.0}});
	CHECK(song.prefetch().at("channels") == 0);
	run(song.client, "history.undo");
	run(song.client, "history.undo");
	CHECK(song.prefetch().at("channels") == 1);

	run(song.client, "settings.set", {{"key", "meter.position"}, {"value", "input"}});
	CHECK(song.prefetch().at("channels") == 0);
	run(song.client, "settings.reset", {{"key", "meter.position"}});
	CHECK(song.prefetch().at("channels") == 1);

	// An insert after the fader takes its events from the track's source node.
	const ObjectId post = song.insert(channel, "builtin:gainPan");
	CHECK(song.prefetch().at("channels") == 1);
	run(song.client, "channel.set", {{"channel", channel}, {"preFaderSlots", 1}});
	CHECK(song.prefetch().at("channels") == 0);
	run(song.client, "plugin.remove", {{"slot", post}});
	CHECK(song.prefetch().at("channels") == 1);

	song.setLevel("off");
	status = song.prefetch();
	CHECK(status.at("latency") == 0);
	CHECK(status.at("channels") == 0);
	song.setLevel("low");
	CHECK(song.prefetch().at("channels") == 1);

	run(song.client, "plugin.remove", {{"slot", slot}});
	CHECK(song.prefetch().at("channels") == 0);
	CHECK(!song.client.call("settings.set", {{"key", "audio.prefetch"}, {"value", "huge"}}).ok());
}

TEST_CASE("graph.get tells which nodes run ahead and why a node stays in the device's block", "[integration]")
{
	Song song;
	const ObjectId audioChannel = song.addTrack({0}, 0, 48000).second;
	const ObjectId audioSlot = song.insert(audioChannel, "builtin:gainPan");
	const ObjectId group = idOf(run(song.client, "track.add", {{"type", "group"}}), "channel");
	const ObjectId groupSlot = song.insert(group, "builtin:eq");
	run(song.client, "channel.set", {{"channel", audioChannel}, {"output", group}});
	const ObjectId effect = idOf(run(song.client, "track.add", {{"type", "effect"}}), "channel");
	const ObjectId effectSlot = song.insert(effect, "builtin:delay");
	const Json instrument =
		run(song.client, "track.add", {{"type", "instrument"}, {"timeBase", "linear"}, {"instrument", "testSynth"}});
	const ObjectId instrumentChannel = idOf(instrument, "channel");
	const ObjectId instrumentSlot = song.insert(instrumentChannel, "builtin:gainPan");
	const Json project = run(song.client, "project.get");
	ObjectId main = 0;
	for (const Json& bus : project.at("busses"))
		if (bus.at("mainMix").get<bool>())
			main = bus.at("id").get<ObjectId>();
	REQUIRE(main != 0);
	const ObjectId busSlot = song.insert(main, "builtin:gainPan");
	song.setLevel("normal");
	CHECK(song.prefetch().at("channels") == 5); // audio track, group, effect channel, instrument track, output bus
	Json graph = run(song.client, "graph.get");
	const auto ahead = [&graph](const char* kind, ObjectId object)
	{
		const Json* node = graphNode(graph, kind, object);
		REQUIRE(node != nullptr);
		CHECK(node->at("live") == false);
		CHECK(node->at("reason").is_null());
	};
	ahead("channel", audioChannel);
	ahead("channelSource", audioChannel);
	ahead("pluginSlot", audioSlot);
	ahead("channel", group);
	ahead("pluginSlot", groupSlot);
	ahead("channel", effect);
	ahead("pluginSlot", effectSlot);
	ahead("channel", instrumentChannel);
	ahead("channelSource", instrumentChannel);
	ahead("pluginSlot", instrumentSlot);
	ahead("outputBus", main);
	ahead("busSource", main);
	ahead("pluginSlot", busSlot);

	const Json* input = nullptr;
	for (const Json& node : graph.at("nodes"))
		if (node.at("kind") == "inputBus")
		{
			input = &node;
			break;
		}
	REQUIRE(input != nullptr);
	CHECK(input->at("live") == true);
	CHECK(input->at("reason") == "inputBus");

	// A monitored track and what sums it stay in the device's block.
	run(song.client, "channel.set", {{"channel", audioChannel}, {"monitor", true}});
	graph = run(song.client, "graph.get");
	const auto liveWith = [&graph](const char* kind, ObjectId object, const char* reason)
	{
		const Json* node = graphNode(graph, kind, object);
		REQUIRE(node != nullptr);
		CHECK(node->at("live") == true);
		CHECK(node->at("reason") == reason);
	};
	liveWith("channel", audioChannel, "monitor");
	liveWith("channelSource", audioChannel, "monitor");
	liveWith("pluginSlot", audioSlot, "monitor");
	liveWith("channel", group, "downstream");
	liveWith("outputBus", main, "downstream");
	run(song.client, "channel.set", {{"channel", audioChannel}, {"monitor", false}});
	graph = run(song.client, "graph.get");
	CHECK(graphNode(graph, "channel", audioChannel)->at("live") == false);
	CHECK(graphNode(graph, "channel", group)->at("live") == false);
	CHECK(graphNode(graph, "outputBus", main)->at("live") == false);
}

TEST_CASE("graph.get names what keeps a channel in the device's block", "[integration]")
{
	Song song;
	const auto [track, channel] = song.addTrack({0}, 0, 48000);
	const ObjectId slot = song.insert(channel, "builtin:gainPan");
	song.setLevel("normal");
	const auto value = [&song](const char* kind, ObjectId object, const char* key) -> Json
	{
		const Json graph = run(song.client, "graph.get");
		const Json* node = graphNode(graph, kind, object);
		REQUIRE(node != nullptr);
		return node->at(key);
	};
	CHECK(value("channel", channel, "live") == false);
	run(song.client, "channel.set", {{"channel", channel}, {"monitor", true}});
	CHECK(value("channel", channel, "reason") == "monitor");
	CHECK(value("channelSource", channel, "reason") == "monitor");
	CHECK(value("pluginSlot", slot, "reason") == "monitor");
	run(song.client, "channel.set", {{"channel", channel}, {"monitor", false}});
	CHECK(value("channel", channel, "live") == false);
	run(song.client, "channel.set", {{"channel", channel}, {"recordEnable", true}});
	CHECK(value("channel", channel, "reason") == "recordEnable");
	run(song.client, "channel.set", {{"channel", channel}, {"recordEnable", false}});

	// Automated sends.
	const ObjectId effect = idOf(run(song.client, "track.add", {{"type", "effect"}}), "channel");
	run(song.client, "channel.set",
		{{"channel", channel}, {"sends", {{{"send", 1}, {"destination", effect}, {"on", true}, {"level", 0.0}}}}});
	const ObjectId send = idOf(
		run(song.client, "automationLane.add", {{"track", track}, {"target", {{"type", "sendLevel"}, {"number", 1}}}}),
		"lane");
	run(song.client, "automationPoint.add", {{"lane", send}, {"points", {{{"position", 0}, {"value", -6.0}}}}});
	CHECK(value("channel", channel, "reason") == "automatedSend");
	run(song.client, "automationLane.remove", {{"lane", send}});
	CHECK(value("channel", channel, "live") == false);

	// Modulators.
	const ObjectId modulator = run(song.client, "modulator.add", {{"track", track}, {"type", "macro"}})
								   .at("modulator")
								   .at("id")
								   .get<ObjectId>();
	CHECK(value("channel", channel, "reason") == "modulator");
	run(song.client, "modulator.remove", {{"modulator", modulator}});
	CHECK(value("channel", channel, "live") == false);

	// A side-chain input into a plugin of another channel.
	const ObjectId targetChannel = song.addTrack({0}, 100, 48000).second;
	const ObjectId targetSlot = song.insert(targetChannel, "builtin:gainPan");
	run(song.client, "plugin.set", {{"slot", targetSlot}, {"sideChain", {{{"channel", channel}, {"level", 0.0}}}}});
	CHECK(value("channel", targetChannel, "reason") == "sideChainInput");
	CHECK(value("pluginSlot", targetSlot, "reason") == "sideChainInput");
	CHECK(value("channel", channel, "live") == false);
	run(song.client, "plugin.set", {{"slot", targetSlot}, {"sideChain", nullptr}});
	CHECK(value("channel", targetChannel, "live") == false);

	// An insert after the fader.
	const ObjectId postChannel = song.addTrack({0}, 200, 48000).second;
	song.insert(postChannel, "builtin:eq");
	const ObjectId post = song.insert(postChannel, "builtin:gainPan");
	CHECK(value("channel", postChannel, "live") == false);
	run(song.client, "channel.set", {{"channel", postChannel}, {"preFaderSlots", 1}});
	CHECK(value("channel", postChannel, "reason") == "postFaderInsert");
	CHECK(value("pluginSlot", post, "reason") == "postFaderInsert");

	// MIDI that another track routes into an instrument track.
	const Json instrument = run(song.client, "track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const ObjectId instrumentChannel = idOf(instrument, "channel");
	song.insert(instrumentChannel, "builtin:gainPan");
	CHECK(value("channel", instrumentChannel, "live") == false);
	const Json midi = run(song.client, "track.add", {{"type", "midi"}});
	run(song.client, "channel.set", {{"channel", idOf(midi, "channel")}, {"output", instrumentChannel}});
	CHECK(value("channel", instrumentChannel, "reason") == "midiRouted");
	CHECK(value("channelSource", instrumentChannel, "reason") == "midiRouted");

	// With prefetching off every node stays in the device's block for that reason.
	song.setLevel("off");
	CHECK(value("channel", channel, "reason") == "prefetchOff");
	CHECK(value("outputBus", mainOf(run(song.client, "project.get")), "reason") == "prefetchOff");
}

TEST_CASE("a channel or bus whose automation is in a write mode stays in the device's block", "[integration]")
{
	Song song;
	const auto [track, channel] = song.addTrack({0}, 0, 48000);
	const ObjectId slot = song.insert(channel, "builtin:gainPan");
	song.setLevel("normal");
	CHECK(song.prefetch().at("channels") == 1);
	Json graph = run(song.client, "graph.get");
	CHECK(graphNode(graph, "channel", channel)->at("live") == false);
	const ObjectId lane = idOf(
		run(song.client, "automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}, {"write", true}}),
		"lane");
	CHECK(song.prefetch().at("channels") == 0);
	graph = run(song.client, "graph.get");
	CHECK(graphNode(graph, "channel", channel)->at("live") == true);
	CHECK(graphNode(graph, "channel", channel)->at("reason") == "automationWrite");
	CHECK(graphNode(graph, "channelSource", channel)->at("reason") == "automationWrite");
	CHECK(graphNode(graph, "pluginSlot", slot)->at("reason") == "automationWrite");
	run(song.client, "automationLane.set", {{"lane", lane}, {"write", false}});
	CHECK(song.prefetch().at("channels") == 1);
	graph = run(song.client, "graph.get");
	CHECK(graphNode(graph, "channel", channel)->at("live") == false);
	CHECK(graphNode(graph, "channel", channel)->at("reason").is_null());

	run(song.client, "track.set", {{"track", track}, {"writeAutomation", true}});
	CHECK(song.prefetch().at("channels") == 0);
	graph = run(song.client, "graph.get");
	CHECK(graphNode(graph, "channel", channel)->at("reason") == "automationWrite");
	run(song.client, "track.set", {{"track", track}, {"writeAutomation", false}});
	CHECK(song.prefetch().at("channels") == 1);

	const ObjectId main = mainOf(run(song.client, "project.get"));
	REQUIRE(main != 0);
	song.insert(main, "builtin:gainPan");
	CHECK(song.prefetch().at("channels") == 2);
	run(song.client, "bus.set", {{"bus", main}, {"writeAutomation", true}});
	CHECK(song.prefetch().at("channels") == 1);
	graph = run(song.client, "graph.get");
	CHECK(graphNode(graph, "outputBus", main)->at("live") == true);
	CHECK(graphNode(graph, "outputBus", main)->at("reason") == "automationWrite");
	run(song.client, "bus.set", {{"bus", main}, {"writeAutomation", false}});
	CHECK(song.prefetch().at("channels") == 2);
	const ObjectId busLane =
		idOf(run(song.client, "automationLane.add", {{"bus", main}, {"target", {{"type", "volume"}}}, {"write", true}}),
			"lane");
	CHECK(song.prefetch().at("channels") == 1);
	graph = run(song.client, "graph.get");
	CHECK(graphNode(graph, "outputBus", main)->at("reason") == "automationWrite");
	run(song.client, "automationLane.remove", {{"lane", busLane}});
	CHECK(song.prefetch().at("channels") == 2);
}

TEST_CASE("graph.get reports a PFL listen node and what it keeps live", "[integration]")
{
	Song song(4);
	const ObjectId channel = song.addTrack({0}, 0, 48000).second;
	const ObjectId slot = song.insert(channel, "builtin:gainPan");
	const ObjectId main = mainOf(run(song.client, "project.get"));
	REQUIRE(main != 0);
	run(song.client, "controlRoom.addChannel", {{"type", "monitor"}, {"ports", {"Output 3", "Output 4"}}});
	run(song.client, "controlRoom.set", {{"enabled", true}, {"listenMode", "pfl"}});
	song.setLevel("normal");
	CHECK(song.prefetch().at("channels") == 1);
	checkPrefetchCount(song.client);
	run(song.client, "channel.set", {{"channel", channel}, {"listen", true}});
	CHECK(song.prefetch().at("channels") == 0);
	checkPrefetchCount(song.client);
	const Json graph = run(song.client, "graph.get");
	const auto liveWith = [&graph](const char* kind, ObjectId object, const char* reason)
	{
		const Json* node = graphNode(graph, kind, object);
		REQUIRE(node != nullptr);
		CHECK(node->at("live") == true);
		CHECK(node->at("reason") == reason);
	};
	liveWith("channel", channel, "listen");
	liveWith("channelSource", channel, "listen");
	liveWith("pluginSlot", slot, "listen");
	liveWith("outputBus", main, "downstream");
	// With AFL the listen node reads the channel's output by audio, which lets the channel run ahead again.
	run(song.client, "controlRoom.set", {{"listenMode", "afl"}});
	CHECK(song.prefetch().at("channels") == 1);
	checkPrefetchCount(song.client);
	const Json afl = run(song.client, "graph.get");
	CHECK(graphNode(afl, "channel", channel)->at("live") == false);
}

TEST_CASE("graph.get reports the MIDI click keeping the output bus live", "[integration]")
{
	Song song(2, true);
	const ObjectId main = mainOf(run(song.client, "project.get"));
	REQUIRE(main != 0);
	song.insert(main, "builtin:gainPan");
	song.setLevel("normal");
	CHECK(song.prefetch().at("channels") == 1);
	checkPrefetchCount(song.client);
	run(song.client, "metronome.set", {{"midi", {{"enabled", true}, {"port", "dummy/out/Synth"}, {"channel", 10}}}});
	CHECK(song.prefetch().at("channels") == 0);
	checkPrefetchCount(song.client);
	const Json graph = run(song.client, "graph.get");
	const Json* bus = graphNode(graph, "outputBus", main);
	REQUIRE(bus != nullptr);
	CHECK(bus->at("live") == true);
	CHECK(bus->at("reason") == "downstream");
	run(song.client, "metronome.set", {{"midi", {{"enabled", false}}}});
	CHECK(song.prefetch().at("channels") == 1);
	checkPrefetchCount(song.client);
	const Json back = run(song.client, "graph.get");
	CHECK(graphNode(back, "outputBus", main)->at("live") == false);
}

namespace
{
	// Plays a track with two inserts for 48000 frames, switching W on and off again while it plays.
	std::vector<float> renderWriteSwitch(const char* level, int threads)
	{
		Song song;
		const std::pair<ObjectId, ObjectId> added = song.addTrack({0}, 0, 200000);
		const ObjectId track = added.first;
		const ObjectId channel = added.second;
		song.insert(channel, "builtin:delay");
		song.insert(channel, "builtin:gainPan");
		song.setLevel(level);
		song.engine.waitForPrefetch(true);
		CHECK(song.prefetch().at("channels") == (std::string(level) == "off" ? 0 : 1));
		checkPrefetchCount(song.client);
		run(song.client, "audio.setProcessing", {{"threads", threads}});
		run(song.client, "transport.play");
		run(song.client, "audio.start");
		song.playUntil(12000);
		run(song.client, "track.set", {{"track", track}, {"writeAutomation", true}});
		CHECK(song.prefetch().at("channels") == 0);
		checkPrefetchCount(song.client);
		song.playUntil(24000);
		run(song.client, "track.set", {{"track", track}, {"writeAutomation", false}});
		CHECK(song.prefetch().at("channels") == (std::string(level) == "off" ? 0 : 1));
		checkPrefetchCount(song.client);
		song.playUntil(48000);
		run(song.client, "audio.stop");
		const Json status = run(song.client, "audio.get");
		CHECK(status.at("playbackDropouts") == 0);
		CHECK(status.at("prefetch").at("dropouts") == 0);
		return song.captured(48000);
	}
}

TEST_CASE("switching a write mode on and off while playback runs leaves the output bit-identical", "[integration]")
{
	const std::vector<float> reference = renderWriteSwitch("off", 1);
	REQUIRE(std::any_of(reference.begin(), reference.end(), [](float sample) { return sample != 0.0f; }));
	const int threads = GENERATE(1, 2, 4);
	CAPTURE(threads);
	CHECK(renderWriteSwitch("extra", threads) == reference);
}

#ifndef GNUBASE_NO_TEST_PLUGINS
namespace
{
	// The Value lane's points after test:touch turned its own Value in the block after a Turn set while W is on.
	Json renderPluginWrite(const char* level)
	{
		Song song;
		song.engine.setRenderPluginFactory(
			[](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& host)
			{ return gnubase::testformat::createTestPlugin(plugin, host); });
		gnubase::plugin::Descriptor descriptor;
		descriptor.id = "test:touch";
		descriptor.format = "test";
		descriptor.formatId = "org.gnubase.test.touch";
		descriptor.name = "GNUbase Test Touch";
		descriptor.vendor = "GNUbase";
		descriptor.features = {"audio-effect"};
		song.engine.pluginManager().noteLoaded({"test:touch", "", "GNUbase"}, descriptor);
		const std::pair<ObjectId, ObjectId> added = song.addTrack({0}, 0, 48000);
		const ObjectId track = added.first;
		const ObjectId channel = added.second;
		const ObjectId slot = song.insert(channel, "test:touch");
		const Json target = {{"type", "plugin"}, {"slot", slot}, {"parameter", 2}};
		const ObjectId lane =
			idOf(run(song.client, "automationLane.add", {{"track", track}, {"target", target}}), "lane");
		run(song.client, "track.set", {{"track", track}, {"writeAutomation", true}});
		song.setLevel(level);
		song.engine.waitForPrefetch(true);
		CHECK(song.prefetch().at("channels") == 0);
		checkPrefetchCount(song.client);
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", 128}});
		run(song.client, "parameter.set",
			{{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 5}}}, {"value", 0.8}});
		run(song.client, "audio.render", {{"frames", 128}});
		const Json listed = run(song.client, "automationLane.list", {{"track", track}});
		for (const Json& each : listed.at("lanes"))
			if (each.at("id") == lane)
				return each.at("points");
		return Json();
	}
}

TEST_CASE(
	"a plugin's own change while a write mode is on is recorded at the same position with and without prefetching",
	"[integration]")
{
	const Json reference = renderPluginWrite("off");
	REQUIRE(!reference.empty());
	CHECK(reference.back().at("value") == 0.8);
	CHECK(renderPluginWrite("extra") == reference);
}
#endif

TEST_CASE("instrument tracks run ahead unless live input, sends or their fader's settings reach them", "[integration]")
{
	Song song;
	const Json added = run(song.client, "track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const ObjectId channel = idOf(added, "channel");
	song.setLevel("normal");
	CHECK(song.prefetch().at("channels") == 1);
	const auto liveWith = [&](const char* flag)
	{
		run(song.client, "channel.set", {{"channel", channel}, {flag, true}});
		CHECK(song.prefetch().at("channels") == 0);
		run(song.client, "channel.set", {{"channel", channel}, {flag, false}});
		CHECK(song.prefetch().at("channels") == 1);
	};
	liveWith("monitor");
	liveWith("recordEnable");

	// A MIDI track that plays into the instrument reaches it in the device's block.
	const Json midi = run(song.client, "track.add", {{"type", "midi"}});
	const ObjectId midiTrack = idOf(midi, "track");
	const ObjectId midiChannel = idOf(midi, "channel");
	run(song.client, "channel.set", {{"channel", midiChannel}, {"output", channel}});
	CHECK(song.prefetch().at("channels") == 0);
	run(song.client, "track.remove", {{"track", midiTrack}});
	CHECK(song.prefetch().at("channels") == 1);

	// Pre-fader inserts travel with the instrument; an insert after the fader keeps the track live.
	const ObjectId slot = song.insert(channel, "builtin:gainPan");
	CHECK(song.prefetch().at("channels") == 1);
	run(song.client, "channel.set", {{"channel", channel}, {"preFaderSlots", 0}});
	CHECK(song.prefetch().at("channels") == 0);
	run(song.client, "channel.set", {{"channel", channel}, {"preFaderSlots", 1}});
	CHECK(song.prefetch().at("channels") == 1);
	run(song.client, "plugin.remove", {{"slot", slot}});
	CHECK(song.prefetch().at("channels") == 1); // the instrument itself still runs ahead
	song.setLevel("off");
	CHECK(song.prefetch().at("channels") == 0);
}

TEST_CASE("a track that plays an external instrument stays in the device's block", "[integration]")
{
	Song song;
	run(song.client, "externalInstrument.add", {{"name", "Synth"}});
	const Json added = run(song.client, "track.add", {{"type", "instrument"}});
	const ObjectId channel = idOf(added, "channel");
	run(song.client, "channel.set", {{"channel", channel}, {"instrument", "externalInstrument:Synth"}});
	song.setLevel("normal");
	CHECK(song.prefetch().at("channels") == 0);

	// A built-in instrument's track runs ahead at the same level.
	const Json synth = run(song.client, "track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	CHECK(song.prefetch().at("channels") == 1);
	run(song.client, "track.remove", {{"track", synth.at("track").at("id")}});
	CHECK(song.prefetch().at("channels") == 0);
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("a track's inserts stay in the device's block while one of their editors is open", "[integration]")
{
	Song song;
	song.engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& host)
		{ return gnubase::testformat::createTestPlugin(plugin, host); });
	gnubase::plugin::Descriptor descriptor;
	descriptor.id = "test:gain";
	descriptor.format = "test";
	descriptor.formatId = "org.gnubase.test.gain";
	descriptor.name = "GNUbase Test Gain";
	descriptor.vendor = "GNUbase";
	descriptor.features = {"audio-effect"};
	song.engine.pluginManager().noteLoaded({"test:gain", "", "GNUbase"}, descriptor);
	song.setLevel("normal");
	const ObjectId slot = song.insert(song.addTrack({0}, 0, 48000).second, "test:gain");
	CHECK(song.prefetch().at("channels") == 1);
	// The editor opens and closes on the plugins' thread; the next command makes the graph.
	const auto becomes = [&song](int channels)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (song.prefetch().at("channels") != channels && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		return song.prefetch().at("channels") == channels;
	};
	run(song.client, "plugin.openEditor", {{"slot", slot}, {"floating", true}});
	CHECK(becomes(0));
	run(song.client, "plugin.closeEditor", {{"slot", slot}});
	CHECK(becomes(1));
}
#endif

TEST_CASE("audio.performance and its history have the load of what runs ahead", "[integration]")
{
	Song song;
	addInstrument(song, {{0, 100000}}, 60, true);
	song.insert(song.addTrack({0}, 0, 200000).second, "builtin:delay");
	run(song.client, "audio.setProcessing", {{"threads", 1}});
	song.engine.waitForPrefetch(true);
	const auto performance = [&song] { return run(song.client, "audio.performance"); };
	const auto waitUntil = [](const auto& done)
	{
		const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
		while (!done() && std::chrono::steady_clock::now() < end)
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		REQUIRE(done());
	};
	const auto sliceWithLoad = [&song]
	{
		const Json history = run(song.client, "audio.performanceHistory");
		return std::any_of(history.at("slices").begin(), history.at("slices").end(),
			[](const Json& slice) { return slice.at("prefetchLoad").get<double>() > 0.0; });
	};
	run(song.client, "transport.set", {{"left", 0}, {"right", 100000}, {"cycle", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.start");
	waitUntil([&] { return performance().at("cycles") > 0; });
	const Json off = performance();
	CHECK(off.at("prefetchLoad") == 0.0);
	CHECK(off.at("prefetchThreads").empty());
	CHECK(off.at("prefetchDropouts") == 0);
	CHECK(!sliceWithLoad());

	song.setLevel("high");
	waitUntil([&] { return performance().at("prefetchLoad") > 0.0; });
	const Json on = performance();
	REQUIRE(on.at("prefetchThreads").size() == 1);
	CHECK(on.at("prefetchThreads").at(0) == on.at("prefetchLoad"));
	CHECK(on.at("prefetchDropouts") == 0);
	waitUntil(sliceWithLoad);

	// Without the setting the threads are gone, and their load with them.
	song.setLevel("off");
	waitUntil([&] { return performance().at("prefetchThreads").empty(); });
	CHECK(performance().at("prefetchLoad") == 0.0);
	run(song.client, "audio.stop");
}

TEST_CASE("edits, new levels and tracks that go live leave no gap while inserts run ahead", "[integration][realtime]")
{
	Song song;
	const auto [track, channel] = song.addTrack({0}, 0, 200000);
	const ObjectId slot = song.insert(channel, "builtin:gainPan");
	const ObjectId group = idOf(run(song.client, "track.add", {{"type", "group"}}), "channel");
	song.setLevel("high");
	song.engine.waitForPrefetch(true);
	run(song.client, "transport.play");
	run(song.client, "audio.start");
	song.playUntil(12000);
	run(song.client, "track.set", {{"track", track}, {"name", "Other"}}); // a new graph
	song.playUntil(20000);
	song.setLevel("extra");
	song.playUntil(36000);
	run(song.client, "channel.set", {{"channel", channel}, {"monitor", true}});
	song.playUntil(52000);
	run(song.client, "channel.set", {{"channel", channel}, {"monitor", false}});
	song.playUntil(64000);
	run(song.client, "channel.set", {{"channel", channel}, {"input", group}}); // its clips get a node of their own
	song.playUntil(80000);
	run(song.client, "channel.set", {{"channel", channel}, {"input", 0}});
	song.playUntil(92000);
	run(song.client, "plugin.remove", {{"slot", slot}}); // the last one: what ran ahead plays out all the same
	song.playUntil(108000);
	song.setLevel("off");
	song.playUntil(120000);
	run(song.client, "audio.stop");
	const Json status = run(song.client, "audio.get");
	CHECK(status.at("playbackDropouts") == 0);
	CHECK(status.at("prefetch").at("dropouts") == 0);
	const std::vector<float> samples = song.captured(120000);
	int64_t wrong = 0;
	for (size_t i = 0; i < samples.size(); ++i)
		wrong += samples[i] != ramp(static_cast<int64_t>(i)) ? 1 : 0;
	CHECK(wrong == 0);
}

TEST_CASE("a stop and a locate apply at once while inserts run ahead", "[integration][realtime]")
{
	Song song;
	const auto [track, channel] = song.addTrack({0}, 0, 200000);
	song.insert(channel, "builtin:gainPan");
	song.setLevel("extra");
	song.engine.waitForPrefetch(true);
	run(song.client, "transport.play");
	run(song.client, "audio.start");
	song.playUntil(20000);
	run(song.client, "transport.locate", {{"position", 100000}});
	song.playUntil(song.played() + 12000);
	run(song.client, "transport.stop");
	song.playUntil(song.played() + 12000);
	run(song.client, "audio.stop");
	CHECK(run(song.client, "audio.get").at("playbackDropouts") == 0);

	const std::vector<float> samples = song.captured(song.played());
	constexpr size_t fade = 240; // 5 ms
	size_t located = 0;
	while (located < samples.size() && samples[located] == ramp(static_cast<int64_t>(located)))
		++located;
	REQUIRE(located >= 20000);
	REQUIRE(located + fade < samples.size());
	// The new position starts under the fade, at its first frame.
	const auto from = static_cast<int64_t>(located);
	size_t stopped = located + fade;
	while (stopped < samples.size() && samples[stopped] == ramp(100000 + static_cast<int64_t>(stopped) - from))
		++stopped;
	CHECK(stopped >= located + 12000);
	REQUIRE(stopped + fade < samples.size());
	CHECK(std::all_of(samples.begin() + static_cast<std::ptrdiff_t>(stopped + fade), samples.end(),
		[](float sample) { return sample == 0.0f; }));
	for (size_t i = located; i < located + fade; ++i)
		CHECK(std::abs(samples[i] - samples[i - 1]) < 0.01f);
}

namespace
{
	// Events that play the same start of the clip one after the other, on a track with an insert and one without.
	void repeat(Song& song, int64_t length, int count)
	{
		std::vector<int64_t> positions(static_cast<size_t>(count));
		for (size_t i = 0; i < positions.size(); ++i)
			positions[i] = static_cast<int64_t>(i) * length;
		song.insert(song.addTrack(positions, 0, length).second, "builtin:gainPan");
		song.addTrack(positions, 0, length);
	}
}

TEST_CASE("events that repeat a clip and short cycles don't run out of voices ahead of the device", "[integration]")
{
	// Also events and a cycle shorter than a block.
	const auto [length, right] = GENERATE(std::pair<int64_t, int64_t>(4000, 0), std::pair<int64_t, int64_t>(1000, 0),
		std::pair<int64_t, int64_t>(100, 0), std::pair<int64_t, int64_t>(4000, 5000),
		std::pair<int64_t, int64_t>(60000, 5000), std::pair<int64_t, int64_t>(4000, 100));
	CAPTURE(length, right);
	// More than 16 events, the voices of a track.
	const int64_t frames = right > 0 ? std::min<int64_t>(60000, 40 * right) : 24 * length;
	const auto play = [length = length, right = right, frames](const char* level)
	{
		Song song;
		repeat(song, length, static_cast<int>(std::min<int64_t>(120000 / length, 40)));
		song.setLevel(level);
		song.engine.waitForPrefetch(true);
		if (right > 0)
			run(song.client, "transport.set", {{"left", 0}, {"right", right}, {"cycle", true}});
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", frames}});
		CHECK(run(song.client, "audio.get").at("playbackDropouts") == 0);
		return song.captured(frames);
	};
	const std::vector<float> reference = play("off");
	CHECK(reference[100] != 0.0f);
	CHECK(play("extra") == reference);
}

TEST_CASE("repeated events and short cycles play without a gap on a running device", "[integration][realtime]")
{
	const bool cycle = GENERATE(false, true);
	CAPTURE(cycle);
	Song song;
	repeat(song, 4000, 30);
	song.setLevel("extra");
	song.engine.waitForPrefetch(true);
	if (cycle)
		run(song.client, "transport.set", {{"left", 0}, {"right", 5000}, {"cycle", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.start");
	song.playUntil(100000);
	run(song.client, "audio.stop");
	CHECK(run(song.client, "audio.get").at("playbackDropouts") == 0);
	const std::vector<float> samples = song.captured(100000);
	int64_t wrong = 0;
	for (size_t i = 0; i < samples.size(); ++i)
	{
		const auto position = static_cast<int64_t>(i) % (cycle ? 5000 : 120000);
		wrong += samples[i] != 2.0f * ramp(position % 4000) ? 1 : 0;
	}
	CHECK(wrong == 0);
}

TEST_CASE("events soon after a new position play from their start while inserts run ahead", "[integration][realtime]")
{
	Song song;
	song.insert(song.addTrack({0}, 0, 40000).second, "builtin:gainPan");
	std::vector<int64_t> positions;
	for (int64_t i = 1; i <= 8; ++i)
		positions.push_back(i * 100000);
	song.insert(song.addTrack(positions, 70000, 20000).second, "builtin:gainPan");
	song.setLevel("extra");
	song.engine.waitForPrefetch(true);
	run(song.client, "transport.play");
	run(song.client, "audio.start");
	song.playUntil(6000);
	for (const int64_t position : positions)
	{
		run(song.client, "transport.locate", {{"position", position - 3000}});
		song.playUntil(song.played() + 8000);
	}
	run(song.client, "transport.stop");
	run(song.client, "transport.locate", {{"position", positions[0] - 3000}});
	run(song.client, "transport.play");
	song.playUntil(song.played() + 8000);
	run(song.client, "audio.stop");
	CHECK(run(song.client, "audio.get").at("playbackDropouts") == 0);
}

namespace
{
	std::pair<ObjectId, ObjectId> addSynth(Song& song)
	{
		const Json added = run(
			song.client, "track.add", {{"type", "instrument"}, {"timeBase", "linear"}, {"instrument", "testSynth"}});
		return {idOf(added, "track"), idOf(added, "channel")};
	}

	bool capturedBytes(const Json& captured, const std::vector<int>& bytes)
	{
		return std::any_of(captured.begin(), captured.end(),
			[&bytes](const Json& entry) { return entry.at("bytes").get<std::vector<int>>() == bytes; });
	}
}

TEST_CASE("MIDI injected into an instrument track that runs ahead plays while stopped and while playing",
	"[integration][realtime]")
{
	Song song;
	const auto [track, channel] = addSynth(song);
	(void)track;
	song.setLevel("extra");
	song.engine.waitForPrefetch(true);
	REQUIRE(song.prefetch().at("channels") == 1);
	run(song.client, "audio.start");
	run(song.client, "midi.capture", {{"start", true}});

	// While the transport stands.
	const int64_t stoppedAt = song.played();
	run(song.client, "midi.inject",
		{{"channel", channel},
			{"messages",
				{{{"position", stoppedAt + 200}, {"bytes", {0x90, 60, 100}}},
					{{"position", stoppedAt + 800}, {"bytes", {0x80, 60, 0}}}}}});
	song.playUntil(stoppedAt + 2000);
	Json captured = run(song.client, "midi.capture").at("captured");
	CHECK(capturedBytes(captured, {0x90, 60, 100}));
	CHECK(capturedBytes(captured, {0x80, 60, 0}));

	// While playback runs.
	run(song.client, "transport.play");
	song.playUntil(song.played() + 4000);
	run(song.client, "midi.capture", {{"start", true}});
	const int64_t playingAt = song.played();
	run(song.client, "midi.inject",
		{{"channel", channel},
			{"messages",
				{{{"position", playingAt + 100}, {"bytes", {0x91, 64, 90}}},
					{{"position", playingAt + 500}, {"bytes", {0x81, 64, 0}}}}}});
	song.playUntil(playingAt + 20000);
	captured = run(song.client, "midi.capture").at("captured");
	CHECK(capturedBytes(captured, {0x91, 64, 90}));
	CHECK(capturedBytes(captured, {0x81, 64, 0}));
	run(song.client, "transport.stop");
	run(song.client, "audio.stop");
	CHECK(run(song.client, "audio.get").at("prefetch").at("dropouts") == 0);
}

TEST_CASE("a key held through MIDI input is released when a monitored instrument track goes live to ahead",
	"[integration][realtime]")
{
	Song song;
	const auto [track, channel] = addSynth(song);
	(void)track;
	run(song.client, "channel.set", {{"channel", channel}, {"monitor", true}});
	song.setLevel("extra");
	song.engine.waitForPrefetch(true);
	REQUIRE(song.prefetch().at("channels") == 0); // monitored: live
	run(song.client, "audio.start");
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "midi.keyboard", {{"messages", {{{"bytes", {0x90, 60, 100}}}}}});
	song.playUntil(song.played() + 1000);
	Json captured = run(song.client, "midi.capture").at("captured");
	CHECK(capturedBytes(captured, {0x90, 60, 100}));
	// Monitor off: the track starts running ahead, and the key it held through MIDI input ends.
	run(song.client, "channel.set", {{"channel", channel}, {"monitor", false}});
	CHECK(song.prefetch().at("channels") == 1);
	song.playUntil(song.played() + 12000);
	captured = run(song.client, "midi.capture").at("captured");
	CHECK(capturedBytes(captured, {0x80, 60, 0}));
	run(song.client, "audio.stop");
	CHECK(run(song.client, "audio.get").at("prefetch").at("dropouts") == 0);
}

TEST_CASE("a stop with a sustain pedal down on an instrument track that runs ahead resets its MIDI state",
	"[integration][realtime]")
{
	Song song;
	const auto [track, channel] = addSynth(song);
	(void)channel;
	const ObjectId part =
		idOf(run(song.client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", ticks(100000)}}), "part");
	run(song.client, "note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", ticks(60000)}, {"pitch", 60}, {"velocity", 0.8}}}}});
	const ObjectId lane = idOf(run(song.client, "automationLane.add",
								   {{"track", track}, {"target", {{"type", "controller"}, {"number", 64}}}}),
		"lane");
	run(song.client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.0}}}}});
	run(song.client, "settings.set", {{"key", "midi.resetOnStop"}, {"value", true}});
	song.setLevel("extra");
	song.engine.waitForPrefetch(true);
	REQUIRE(song.prefetch().at("channels") == 1);
	run(song.client, "audio.start");
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	song.playUntil(12000);
	const Json played = run(song.client, "midi.capture").at("captured");
	CHECK(capturedBytes(played, {0xB0, 64, 127}));
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.stop");
	song.playUntil(song.played() + 12000);
	const Json stopped = run(song.client, "midi.capture").at("captured");
	CHECK((capturedBytes(stopped, {0xB0, 64, 0}) || capturedBytes(stopped, {0xB0, 121, 0})));
	run(song.client, "audio.stop");
	CHECK(run(song.client, "audio.get").at("prefetch").at("dropouts") == 0);
}

TEST_CASE("a short key press while a track that just went live plays out its ring keeps its note-on first",
	"[integration][realtime]")
{
	Song song;
	const auto [track, channel] = addSynth(song);
	(void)track;
	song.setLevel("extra");
	song.engine.waitForPrefetch(true);
	REQUIRE(song.prefetch().at("channels") == 1);
	run(song.client, "audio.start");
	run(song.client, "transport.play");
	song.playUntil(12000);
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "channel.set", {{"channel", channel}, {"monitor", true}}); // live: plays out its ring
	CHECK(song.prefetch().at("channels") == 0);
	const int64_t at = song.played();
	const int64_t block = g_block;
	run(song.client, "midi.inject",
		{{"channel", channel},
			{"messages",
				{{{"position", at + (8 * block) + 100}, {"bytes", {0x90, 60, 100}}},
					{{"position", at + (9 * block) + 10}, {"bytes", {0x80, 60, 0}}}}}});
	song.playUntil(song.played() + 16000);
	const Json captured = run(song.client, "midi.capture").at("captured");
	int aheadOn = -1;
	int aheadOff = -1;
	for (size_t i = 0; i < captured.size(); ++i)
	{
		const std::vector<int> bytes = captured[i].at("bytes").get<std::vector<int>>();
		if (bytes == std::vector<int>{0x90, 60, 100} && aheadOn < 0)
			aheadOn = static_cast<int>(i);
		if (bytes == std::vector<int>{0x80, 60, 0} && aheadOff < 0)
			aheadOff = static_cast<int>(i);
	}
	REQUIRE(aheadOn >= 0);
	REQUIRE(aheadOff >= 0);
	CHECK(aheadOn < aheadOff);
	run(song.client, "transport.stop");
	run(song.client, "audio.stop");
	CHECK(run(song.client, "audio.get").at("prefetch").at("dropouts") == 0);
}

TEST_CASE("a locate with a sustain pedal down on an instrument track that runs ahead puts the pedal up",
	"[integration][realtime]")
{
	Song song;
	const auto [track, channel] = addSynth(song);
	(void)channel;
	const ObjectId part =
		idOf(run(song.client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", ticks(100000)}}), "part");
	run(song.client, "note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", ticks(60000)}, {"pitch", 60}, {"velocity", 0.8}}}}});
	run(song.client, "controller.add",
		{{"part", part},
			{"controllers",
				Json::array({Json{{"position", ticks(1000)}, {"number", 64}, {"value", 1.0}},
					Json{{"position", ticks(80000)}, {"number", 64}, {"value", 0.0}}})}});
	song.setLevel("extra");
	song.engine.waitForPrefetch(true);
	REQUIRE(song.prefetch().at("channels") == 1);
	run(song.client, "audio.start");
	run(song.client, "transport.play");
	song.playUntil(12000);
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.locate", {{"position", 100}});
	song.playUntil(song.played() + 12000);
	const Json captured = run(song.client, "midi.capture").at("captured");
	CHECK(capturedBytes(captured, {0xB0, 64, 0}));
	run(song.client, "transport.stop");
	run(song.client, "audio.stop");
	CHECK(run(song.client, "audio.get").at("prefetch").at("dropouts") == 0);
}

TEST_CASE("midi.capture returns the same events with and without prefetching for an instrument track",
	"[integration][realtime]")
{
	const auto captured = [](const char* level)
	{
		Song song;
		const auto [track, channel] = addInstrument(song, {{1000, 4000}, {10000, 4000}}, 60, true);
		(void)track;
		(void)channel;
		song.setLevel(level);
		song.engine.waitForPrefetch(true);
		if (std::string(level) != "off")
			CHECK(song.prefetch().at("channels") == 1);
		run(song.client, "midi.capture", {{"start", true}});
		run(song.client, "transport.play");
		run(song.client, "audio.start");
		song.playUntil(20000);
		run(song.client, "audio.stop");
		return run(song.client, "midi.capture").at("captured");
	};
	const Json reference = captured("off");
	REQUIRE(!reference.empty());
	CHECK(captured("extra") == reference);
}

TEST_CASE(
	"MIDI inserts above the divider on an instrument track that runs ahead play injected input once", "[integration]")
{
	Song song;
	const auto [track, channel] = addSynth(song);
	(void)track;
	run(song.client, "channel.set",
		{{"channel", channel},
			{"midiInserts",
				{{"divider", 1},
					{"slots",
						Json::array({Json{
							{"effect", "transformer"}, {"parameters", {{"action", "Transpose"}, {"value", 12}}}}})}}}});
	song.setLevel("extra");
	song.engine.waitForPrefetch(true);
	REQUIRE(song.prefetch().at("channels") == 1);
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "midi.inject",
		{{"channel", channel},
			{"messages",
				{{{"position", 100}, {"bytes", {0x90, 60, 100}}}, {{"position", 600}, {"bytes", {0x80, 60, 0}}}}}});
	run(song.client, "audio.render", {{"frames", 1280}});
	const Json captured = run(song.client, "midi.capture").at("captured");
	CHECK(capturedBytes(captured, {0x90, 72, 100}));
	CHECK(capturedBytes(captured, {0x80, 72, 0}));
	int ons = 0;
	for (const Json& entry : captured)
		if (entry.at("bytes").at(0) == 0x90)
			++ons;
	CHECK(ons == 1);
}

TEST_CASE("a channel whose decoder follows the head stays in the device's block", "[integration]")
{
	Song song;
	const ObjectId bus =
		idOf(run(song.client, "bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}}), "bus");
	const Json added = run(song.client, "track.add", {{"type", "group"}, {"format", "1OA"}});
	const ObjectId track = idOf(added, "track");
	const ObjectId group = idOf(added, "channel");
	song.insert(group, "builtin:gainPan");
	run(song.client, "channel.set", {{"channel", group}, {"output", bus}});
	song.setLevel("normal");
	CHECK(song.prefetch().at("channels") == 1); // the group runs ahead

	run(song.client, "channel.set", {{"channel", group}, {"surround", {{"decoderHeadTracking", true}}}});
	CHECK(song.prefetch().at("channels") == 0); // head tracking is live input
	run(song.client, "channel.set", {{"channel", group}, {"surround", {{"decoderHeadTracking", false}}}});
	CHECK(song.prefetch().at("channels") == 1);

	const Json target = {{"type", "strip"}, {"parameter", StripParameter::DecoderHeadTracking}};
	song.automate(track, target, {{0, 0.0}});
	CHECK(song.prefetch().at("channels") == 1); // a lane that stays off keeps it ahead
	run(song.client, "history.undo");
	run(song.client, "history.undo");
	CHECK(song.prefetch().at("channels") == 1);
	song.automate(track, target, {{0, 1.0}});
	CHECK(song.prefetch().at("channels") == 0); // a lane that can turn it on keeps it live
	run(song.client, "history.undo");
	run(song.client, "history.undo");
	CHECK(song.prefetch().at("channels") == 1);
}

TEST_CASE(
	"a send that moves to another effect channel glides in both while its track runs ahead", "[integration][realtime]")
{
	Song song(4);
	const std::pair<ObjectId, ObjectId> added = song.addTrack({0}, 0, 200000);
	const ObjectId channel = added.second;
	song.insert(channel, "builtin:gainPan");
	run(song.client, "channel.set", {{"channel", channel}, {"output", 0}});
	const ObjectId effectA = idOf(run(song.client, "track.add", {{"type", "effect"}}), "channel");
	song.insert(effectA, "builtin:gainPan");
	const ObjectId effectB = idOf(run(song.client, "track.add", {{"type", "effect"}}), "channel");
	const ObjectId busA = idOf(run(song.client, "bus.add",
								   {{"direction", "output"}, {"name", "A"}, {"format", "stereo"},
									   {"ports", Json::array({"Output 1", "Output 2"})}}),
		"bus");
	const ObjectId busB = idOf(run(song.client, "bus.add",
								   {{"direction", "output"}, {"name", "B"}, {"format", "stereo"},
									   {"ports", Json::array({"Output 3", "Output 4"})}}),
		"bus");
	run(song.client, "channel.set", {{"channel", effectA}, {"output", busA}});
	run(song.client, "channel.set", {{"channel", effectB}, {"output", busB}});
	const auto sendTo = [&](ObjectId destination)
	{
		run(song.client, "channel.set",
			{{"channel", channel},
				{"sends", {{{"send", 1}, {"destination", destination}, {"on", true}, {"level", 0.0}}}}});
	};
	sendTo(effectA);
	song.setLevel("extra");
	CHECK(song.prefetch().at("channels") == 2);
	song.engine.waitForPrefetch(true);
	run(song.client, "transport.play");
	run(song.client, "audio.start");
	song.playUntil(12000);
	sendTo(effectB);
	song.playUntil(song.played() + 24000);
	run(song.client, "audio.stop");
	CHECK(run(song.client, "audio.get").at("playbackDropouts") == 0);
	CHECK(run(song.client, "audio.get").at("prefetch").at("dropouts") == 0);
	const int64_t frames = song.played();
	const std::vector<float> a = song.captured(frames, 0);
	const std::vector<float> b = song.captured(frames, 2);
	REQUIRE(a.size() == static_cast<size_t>(frames));
	REQUIRE(b.size() == static_cast<size_t>(frames));
	CHECK(a[8000] > 0.02f);   // A plays before the move
	CHECK(a.back() < 0.001f); // and glides out after it
	CHECK(b.back() > 0.05f);  // B glides in
	float stepA = 0.0f;
	float stepB = 0.0f;
	for (size_t i = 1; i < a.size(); ++i)
	{
		stepA = std::max(stepA, std::abs(a[i] - a[i - 1]));
		stepB = std::max(stepB, std::abs(b[i] - b[i - 1]));
	}
	CHECK(stepA < 0.005f);
	CHECK(stepB < 0.005f);
}

namespace
{
	// A track that runs ahead sends into the same side-chain input of another track's modulator twice, with different
	// levels, and the graph is rebuilt before it renders.
	std::vector<float> renderSideChainSends(const char* level)
	{
		Song song;
		const auto [sourceTrack, sourceChannel] = song.addTrack({0}, 60000, 120000);
		song.insert(sourceChannel, "builtin:gainPan");
		run(song.client, "channel.set", {{"channel", sourceChannel}, {"output", 0}});
		const auto [track, channel] = song.addTrack({0}, 80000, 120000);
		const ObjectId modulator = idOf(run(song.client, "modulator.add",
											{{"track", track}, {"type", "envelopeFollower"},
												{"parameters", {{"attack", 0.01}, {"release", 0.01}, {"gain", 1.0}}}}),
			"modulator");
		run(song.client, "modulator.set",
			{{"modulator", modulator},
				{"sideChain",
					{{{"channel", sourceChannel}, {"level", 0.0}}, {{"channel", sourceChannel}, {"level", -6.0}}}}});
		run(song.client, "channel.set", {{"channel", channel}, {"volume", -144.0}});
		run(song.client, "modulator.connect",
			{{"modulator", modulator}, {"target", {{"type", "volume"}}}, {"depth", 0.5}});
		song.setLevel(level);
		song.engine.waitForPrefetch(true);
		CHECK(song.prefetch().at("channels") == (std::string(level) == "off" ? 0 : 1));
		run(song.client, "track.set", {{"track", sourceTrack}, {"name", "Other"}}); // a new graph
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", 12000}});
		return song.captured(12000);
	}
}

TEST_CASE(
	"two side-chain sends of a track into one input stay separate across graphs while it runs ahead", "[integration]")
{
	const std::vector<float> reference = renderSideChainSends("off");
	REQUIRE(std::any_of(reference.begin(), reference.end(), [](float sample) { return sample != 0.0f; }));
	CHECK(renderSideChainSends("extra") == reference);
}

TEST_CASE("a group that goes live while it plays reads the other track ahead without a gap", "[integration][realtime]")
{
	Song song;
	const ObjectId firstChannel = song.addTrack({0}, 0, 200000).second;
	song.insert(firstChannel, "builtin:gainPan");
	const ObjectId secondChannel = song.addTrack({0}, 0, 200000).second;
	song.insert(secondChannel, "builtin:gainPan");
	const ObjectId group = idOf(run(song.client, "track.add", {{"type", "group"}}), "channel");
	song.insert(group, "builtin:gainPan");
	run(song.client, "channel.set", {{"channel", firstChannel}, {"output", group}});
	run(song.client, "channel.set", {{"channel", secondChannel}, {"output", group}});
	song.setLevel("high");
	CHECK(song.prefetch().at("channels") == 3); // both tracks and the group
	song.engine.waitForPrefetch(true);
	run(song.client, "transport.play");
	run(song.client, "audio.start");
	song.playUntil(12000);
	run(song.client, "channel.set", {{"channel", firstChannel}, {"monitor", true}});
	CHECK(song.prefetch().at("channels") == 1); // only the second track runs ahead: the group stays live
	song.playUntil(40000);
	run(song.client, "channel.set", {{"channel", firstChannel}, {"monitor", false}});
	song.playUntil(52000);
	run(song.client, "audio.stop");
	CHECK(run(song.client, "audio.get").at("playbackDropouts") == 0);
	CHECK(run(song.client, "audio.get").at("prefetch").at("dropouts") == 0);
	const std::vector<float> samples = song.captured(52000);
	REQUIRE(samples.size() == 52000);
	int64_t wrong = 0;
	for (size_t i = 0; i < samples.size(); ++i)
		wrong += samples[i] != 2.0f * ramp(static_cast<int64_t>(i)) ? 1 : 0;
	CHECK(wrong == 0);
}
