// SPDX-License-Identifier: GPL-3.0-or-later
// Following incoming MIDI timecode (#197, reference manual pp. 1508-1509): the Sources page of the project
// synchronization setup locks playback to the quarter frames that come in at a MIDI input.
#include "engine/audio/syncinput.h"
#include "engine/audio/syncoutput.h"
#include "engine/engine.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	constexpr uint32_t g_block = 4096;

	// A timecode master, SyncGenerator, that plays MIDI timecode from its position, and a transport that follows it
	// through SyncFollower, both in blocks of 4096 frames at 48 kHz. What the master sends in a block reaches the
	// follower in the next, as the MIDI input queue delivers it.
	struct Chase
	{
		SyncGenerator generator;
		SyncFollower follower;
		FollowOptions options;
		gnubase::time::FrameRate rate = gnubase::time::g_fps25;
		gnubase::time::FrameRate masterRate = gnubase::time::g_fps25;
		double startTime = 3600.0;
		double masterStart = 3600.0;
		bool sending = true;
		int64_t master = 0; // the master's position
		bool playing = false;
		int64_t position = 0;
		int64_t block = 0;   // the device frame the next block starts at
		int64_t lastQf = -1; // the device frame the last quarter frame came in at
		gnubase::audio::MidiBuffer pending{1024};

		// One block: what the follower makes of the quarter frames that came in, as follow returns it. Afterwards
		// the cue side answers a published chase: it cues where the follower will move playback, well ahead, and
		// acknowledges it, as the cue thread and the offline render loop do (#2318).
		int64_t step()
		{
			for (const gnubase::audio::MidiMessage& message : pending)
				lastQf = block + message.offset;
			const int64_t to =
				follower.follow(pending, block, g_block, 0, playing, position, 48000.0, rate, startTime, options);
			if (to >= 0)
			{
				playing = true;
				position = to;
			}
			else if (to == SyncFollower::g_stop)
			{
				playing = false;
			}
			if (playing)
				position += g_block;
			pending.clear();
			if (sending)
			{
				std::vector<graph::TransportSegment> segment{{0, g_block, master}};
				graph::TransportBlock transport;
				transport.playing = true;
				transport.segments = segment.data();
				transport.segmentCount = 1;
				generator.process(transport, g_block, gnubase::time::TempoMap{120.0}, 48000.0, masterRate, masterStart,
					SyncOptions{});
				pending = generator.mtc();
				master += g_block;
			}
			block += g_block;
			const auto [target, sequence] = follower.cueTarget();
			if (sequence != 0)
				follower.acknowledgeCue(sequence, target, 8 * static_cast<int64_t>(g_block));
			return to;
		}

		// Steps until follow returns something but g_keep, at most count blocks; returns it.
		int64_t until(int count = 50)
		{
			for (int i = 0; i < count; ++i)
				if (const int64_t to = step(); to != SyncFollower::g_keep)
					return to;
			return SyncFollower::g_keep;
		}
	};

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}
}

TEST_CASE("the follower locks to MIDI timecode at the master's position after Lock Frames", "[unit]")
{
	Chase chase;
	SECTION("at every project frame rate")
	{
		const gnubase::time::FrameRate rate = GENERATE(gnubase::time::g_fps24PullDown, gnubase::time::g_fps25,
			gnubase::time::g_fps30PullDownDrop, gnubase::time::g_fps30, gnubase::time::g_fps60PullDown);
		chase.rate = rate;
		chase.masterRate = rate;
		CHECK(chase.step() == SyncFollower::g_keep); // nothing came in yet
		// The first full timecode (2 frames) is enough: playback starts where the master is. until() moves the master,
		// so it runs before the check reads it: the operands of == are unsequenced.
		const int64_t to = chase.until(3);
		CHECK(to == chase.master - g_block);
		CHECK(chase.follower.locked());
		for (int i = 0; i < 20; ++i)
			CHECK(chase.step() == SyncFollower::g_keep);
		CHECK(chase.position == chase.master);
	}
	SECTION("more Lock Frames wait for more timecode")
	{
		chase.options.lockFrames = 6; // 24 quarter frames, a 480 frames each
		// The lock is decided one block after the 24th quarter frame, and chased in the block after its cue.
		CHECK(chase.until() == 4 * g_block);
		CHECK(chase.block == 5 * g_block);
	}
	SECTION("timecode before the project's start time waits for it")
	{
		chase.masterStart = 3599.0; // a second before the slave's start
		const int64_t to = chase.until(30);
		CHECK(to >= 0);
		CHECK(to == chase.master - g_block - 48000);
		CHECK(chase.master - g_block >= 48000);
	}
}

TEST_CASE("the follower stops after Drop Out Frames without timecode and waits Inhibit Restart before it locks again",
	"[unit]")
{
	Chase chase;
	chase.options.inhibitRestartMs = 500; // 24000 frames
	REQUIRE(chase.until() >= 0);
	chase.step();
	chase.sending = false;
	chase.generator.stop();
	const int64_t stopped = chase.until();
	CHECK(stopped == SyncFollower::g_stop);
	const int64_t at = chase.block - g_block; // where the stopping block started
	CHECK(at - chase.lastQf > 19200);         // 10 frames of 1920
	CHECK(at - g_block - chase.lastQf <= 19200);
	CHECK_FALSE(chase.playing);

	chase.sending = true;
	const int64_t restarted = chase.until();
	REQUIRE(restarted >= 0);
	CHECK(restarted == chase.master - g_block);
	CHECK(chase.block - g_block >= at + 24000); // the timecode before at + 24000 was ignored
}

TEST_CASE("the follower follows a jump of the timecode and a stop of the transport", "[unit]")
{
	Chase chase;
	REQUIRE(chase.until() >= 0);
	SECTION("a jump moves playback to the master's new position")
	{
		chase.step();
		chase.master = 480000; // the master locates 10 s on
		const int64_t to = chase.until(3);
		CHECK(to == chase.master - g_block);
		CHECK(chase.playing);
	}
	SECTION("a stop here locks again on the timecode that comes in")
	{
		chase.playing = false; // the user stopped playback
		CHECK(chase.step() == SyncFollower::g_keep);
		CHECK_FALSE(chase.follower.locked());
		const int64_t to = chase.until();
		CHECK(to == chase.master - g_block);
	}
	SECTION("Auto-Detect Frame Rate Changes stops playback when the frame count changes")
	{
		chase.options.detectRateChanges = GENERATE(true, false);
		chase.masterRate = gnubase::time::g_fps30;
		const int64_t to = chase.until(3);
		// Without it playback goes on: 30 fps timecode says the same time.
		CHECK(to == (chase.options.detectRateChanges ? SyncFollower::g_stop : SyncFollower::g_keep));
		CHECK(chase.playing == !chase.options.detectRateChanges);
	}
}

TEST_CASE("sync.set follows MIDI timecode that comes in at a MIDI input and stops when it drops out", "[integration]")
{
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Tape");
	backend.addLoopback("Other");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Engine engine(gnubase::audio::makeBackends(), {}, std::move(midi));
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", g_block}, {"inputChannels", 0}});

	const Json sources = run(client, "sync.get").at("sources");
	CHECK(sources ==
		Json{{"externalSync", false}, {"timecode", "internal"}, {"mtcInput", "all"}, {"lockFrames", 2},
			{"dropOutFrames", 10}, {"inhibitRestart", 0}, {"detectFrameRateChanges", false}});
	CHECK_THAT(client.call("sync.set", {{"sources", {{"lockFrames", 1}}}}).error, ContainsSubstring("lockFrames"));
	const Json set = run(client, "sync.set",
		{{"sources", {{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Tape"}}}});
	CHECK(set.at("sources").at("lockFrames") == 2);
	CHECK(gnubase::test::waitForEvent(client, "sync.changed") == set);
	run(client, "audio.render", {{"frames", 64}}); // the settings reach the audio thread

	// 00:00:10:00 and 00:00:10:02 at 25 fps, long ago: at the next block's first frame.
	const std::unique_ptr<gnubase::midi::Output> tape = backend.openOutput("Tape");
	const std::unique_ptr<gnubase::midi::Output> other = backend.openOutput("Other");
	const auto sendTimecode = [](gnubase::midi::Output& output)
	{
		const gnubase::HostTime past = gnubase::hostTime() - 1000000000;
		for (const int data : {0x00, 0x10, 0x2A, 0x30, 0x40, 0x50, 0x60, 0x72, 0x02})
		{
			gnubase::audio::MidiMessage message;
			message.size = 2;
			message.bytes = {0xF1, static_cast<uint8_t>(data), 0};
			output.send(message, past);
		}
	};
	sendTimecode(*other); // not the chosen input: ignored
	run(client, "audio.render", {{"frames", g_block}});
	CHECK(run(client, "transport.get").at("playing") == false);

	sendTimecode(*tape);
	run(client, "audio.render",
		{{"frames", 2 * g_block}}); // the first block publishes the lock, the second cues and chases
	Json transport = run(client, "transport.get");
	CHECK(transport.at("playing") == true);
	// The last quarter frame was 10.08 s, a block before the block that started there, which played.
	CHECK(transport.at("position") == 483840 + (3 * g_block));
	run(client, "audio.render", {{"frames", 3 * g_block}}); // 12288 frames without timecode: within 10 frames
	CHECK(run(client, "transport.get").at("playing") == true);
	run(client, "audio.render", {{"frames", g_block}});
	transport = run(client, "transport.get");
	CHECK(transport.at("playing") == false);
	CHECK(transport.at("position") == 483840 + (6 * g_block)); // four blocks played from the lock, then it stopped

	// A newly opened device counts its frames from 0 again: the follower locks as before.
	run(client, "audio.setDevice", {{"blockSize", g_block}, {"inputChannels", 0}});
	run(client, "audio.render", {{"frames", 64}});
	sendTimecode(*tape);
	run(client, "audio.render", {{"frames", 2 * g_block}});
	CHECK(run(client, "transport.get").at("playing") == true);

	// mtcInput all, the default: timecode at any MIDI input.
	run(client, "transport.stop");
	run(client, "sync.set", {{"sources", {{"mtcInput", "all"}}}});
	run(client, "audio.render", {{"frames", g_block}});
	sendTimecode(*other);
	run(client, "audio.render", {{"frames", 2 * g_block}});
	CHECK(run(client, "transport.get").at("playing") == true);
}

TEST_CASE(
	"an audio track plays through a lock and a jump of the master without silence or dropouts (#2318)", "[integration]")
{
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Tape");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Engine engine(gnubase::audio::makeBackends(), {}, std::move(midi));
	Client client(engine);
	constexpr uint32_t block = 512;
	run(client, "audio.setDevice", {{"blockSize", block}, {"inputChannels", 0}, {"captureSeconds", 1}});

	// A ramp file: every frame's sample is (frame + 1) / 65536, so the output can be checked frame by frame.
	const gnubase::test::TempDir dir;
	gnubase::test::Audio file;
	file.channels = 1;
	file.sampleRate = 48000;
	constexpr int64_t fileFrames = int64_t{30} * 48000;
	for (int64_t f = 0; f < fileFrames; ++f)
		file.samples.push_back(static_cast<float>(f + 1) / 65536.0f);
	const std::filesystem::path wav = dir.path() / "ramp.wav";
	gnubase::test::writeWav(wav, file);
	const Json track =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}}).at("track");
	const Json media = run(client, "media.add", {{"path", wav.u8string()}}).at("media");
	const Json clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip");
	run(client, "audioEvent.add",
		{{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 0}, {"offset", 0}, {"length", fileFrames}});
	run(client, "sync.set",
		{{"sources",
			{{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Tape"}, {"dropOutFrames", 100}}}});
	run(client, "audio.render", {{"frames", 64}}); // the settings reach the audio thread

	const std::unique_ptr<gnubase::midi::Output> tape = backend.openOutput("Tape");
	const auto sendTimecode = [&tape](int seconds)
	{
		const gnubase::HostTime past = gnubase::hostTime() - 1000000000;
		for (const int data : {0x00, 0x10, 0x20 | (seconds & 0xF), 0x30 | (seconds >> 4), 0x40, 0x50, 0x60, 0x72, 0x02})
		{
			gnubase::audio::MidiMessage message;
			message.size = 2;
			message.bytes = {0xF1, static_cast<uint8_t>(data), 0};
			tape->send(message, past);
		}
	};
	const auto ramp = [](int64_t frame) { return static_cast<float>(frame + 1) / 65536.0f; };

	// Renders one block at a time and records where each of its frames played (-1 while stopped).
	std::vector<int64_t> played;
	const auto renderBlock = [&]
	{
		run(client, "audio.render", {{"frames", block}});
		const Json status = run(client, "transport.get");
		const bool playing = status.at("playing").get<bool>();
		const int64_t position = status.at("position").get<int64_t>();
		for (int64_t i = 0; i < block; ++i)
			played.push_back(playing ? position - block + i : -1);
	};

	for (int i = 0; i < 2; ++i)
		renderBlock(); // stopped: no timecode yet
	sendTimecode(10);
	for (int i = 0; i < 4; ++i)
		renderBlock(); // the lock: one block publishes it, the next cues there and chases
	sendTimecode(20);
	for (int i = 0; i < 4; ++i)
		renderBlock(); // the jump: one block publishes it, the next cues there and chases

	// Every frame that played is the ramp at its position, and none of them is silent; the frames before the lock
	// are silent, as the transport stood. No dropouts anywhere. The capture starts after the 64 frames the first
	// render processed, which the played list doesn't cover.
	const std::vector<float> output =
		run(client, "audio.capture", {{"channel", 0}, {"start", 64}, {"frames", static_cast<int64_t>(played.size())}})
			.at("samples")
			.get<std::vector<float>>();
	REQUIRE(output.size() == played.size());
	size_t wrong = 0;
	size_t first = 0;
	size_t silent = 0;
	for (size_t i = 0; i < played.size(); ++i)
	{
		const float expected = played[i] < 0 ? 0.0f : ramp(played[i]);
		if (output[i] != expected && wrong++ == 0)
			first = i;
		if (played[i] >= 0 && output[i] == 0.0f)
			++silent;
	}
	INFO(wrong << " wrong frames, the first at frame " << first << " (position " << played[first]
			   << "): " << output[first] << " instead of " << (played[first] < 0 ? 0.0f : ramp(played[first])));
	CHECK(wrong == 0);
	CHECK(silent == 0);
	CHECK(run(client, "audio.get").at("playbackDropouts") == 0);
}
