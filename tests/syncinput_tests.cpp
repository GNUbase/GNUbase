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
#include <deque>
#include <filesystem>
#include <memory>
#include <string>
#include <tuple>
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
		int64_t block = 0;         // the device frame the next block starts at
		int64_t lastQf = -1;       // the device frame the last quarter frame came in at
		uint32_t frames = g_block; // the block size, as on a device
		int cueDelay = 0;          // blocks the cue side waits before answering a publication
		gnubase::audio::MidiBuffer pending{1024};
		// Publications waiting for their answer: where, which sequence, and the block it was published in.
		std::deque<std::tuple<gnubase::time::Samples, uint64_t, int64_t>> unanswered;
		uint64_t pushedSequence = 0; // the last publication taken note of

		// One block: what the follower makes of the quarter frames that came in, as follow returns it. Afterwards
		// the cue side answers a published chase — after cueDelay blocks — as the cue thread and the offline render
		// loop do: it cues where the follower will move playback and acknowledges it (#2318).
		int64_t step()
		{
			for (const gnubase::audio::MidiMessage& message : pending)
				if (message.bytes[0] == 0xF1) // only a quarter frame counts towards the drop-out while locked
					lastQf = block + message.offset;
			const int64_t to =
				follower.follow(pending, block, frames, 0, playing, position, 48000.0, rate, startTime, options);
			if (to == SyncFollower::g_locate)
			{
				position = follower.locateTarget(); // the cursor goes there; playback stays stopped
			}
			else if (to >= 0)
			{
				playing = true;
				position = to;
			}
			else if (to == SyncFollower::g_stop)
			{
				playing = false;
			}
			if (playing)
				position += frames;
			pending.clear();
			if (sending)
			{
				std::vector<graph::TransportSegment> segment{{0, frames, master}};
				graph::TransportBlock transport;
				transport.playing = true;
				transport.segments = segment.data();
				transport.segmentCount = 1;
				generator.process(
					transport, frames, gnubase::time::TempoMap{120.0}, 48000.0, masterRate, masterStart, SyncOptions{});
				pending = generator.mtc();
				master += frames;
			}
			block += frames;
			const auto [target, sequence] = follower.chase().target();
			if (sequence != 0 && sequence != pushedSequence)
			{
				unanswered.emplace_back(target, sequence, block);
				pushedSequence = sequence;
			}
			while (!unanswered.empty() && block - std::get<2>(unanswered.front()) >= cueDelay)
			{
				follower.chase().acknowledge(std::get<1>(unanswered.front()), std::get<0>(unanswered.front()));
				unanswered.pop_front();
			}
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
		// The first full timecode (2 frames) is enough: playback starts where the master is, once the timecode has
		// reached the target the follower published for its cue (about half a second ahead). until() moves the
		// master, so it runs before the check reads it: the operands of == are unsequenced.
		const int64_t to = chase.until(10);
		CHECK(to == chase.master - g_block);
		CHECK(chase.follower.locked());
		for (int i = 0; i < 20; ++i)
			CHECK(chase.step() == SyncFollower::g_keep);
		CHECK(chase.position == chase.master);
	}
	SECTION("more Lock Frames wait for more timecode")
	{
		chase.options.lockFrames = 6; // 24 quarter frames, a 480 frames each
		// The lock is decided after the 24th quarter frame, published half a second ahead, and chased when the
		// timecode reaches that.
		CHECK(chase.until() == 9 * g_block);
		CHECK(chase.block == 10 * g_block);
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

TEST_CASE("MTC's full-frame SysEx positions a stopped follower without locking it", "[unit]")
{
	Chase chase;
	chase.sending = false;              // the master sends full frames only
	chase.options.dropOutFrames = 1000; // no drop out while the test goes on
	// A full frame of 01:00:10:00 at 25 fps (the frame count code 1 in the hours byte's bits 5-6); the harness's start
	// time is an hour on.
	const auto fullFrame = [](int seconds)
	{
		gnubase::audio::MidiMessage message;
		message.size = 10;
		message.bytes = {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x21, 0x00, static_cast<uint8_t>(seconds), 0x00, 0xF7};
		return message;
	};
	// While playback stands, a full frame moves the cursor to where the master is now — exactly 10.00 s at 48 kHz,
	// not a block further on, as running timecode would be — but doesn't lock: playback doesn't start.
	chase.pending.add(fullFrame(10));
	CHECK(chase.step() == SyncFollower::g_locate);
	CHECK(chase.position == 480000); // 10.00 s where the master stands, not 10.07
	CHECK_FALSE(chase.playing);
	CHECK_FALSE(chase.follower.locked());
	// Another equal one doesn't lock either: only quarter frames count towards the lock's run.
	chase.pending.add(fullFrame(10));
	CHECK(chase.step() == SyncFollower::g_locate);
	CHECK(chase.position == 480000);
	CHECK_FALSE(chase.playing);
	CHECK_FALSE(chase.follower.locked());
	// A full frame of another time moves the cursor there.
	chase.pending.add(fullFrame(20));
	CHECK(chase.step() == SyncFollower::g_locate);
	CHECK(chase.position == 960000); // 20.00 s
	CHECK_FALSE(chase.playing);
	// Quarter frames that follow lock the follower where they are: one whole timecode of them is the default Lock
	// Frames of 2, at the last quarter frame's position.
	const auto quarters = [](int seconds)
	{
		std::vector<gnubase::audio::MidiMessage> messages;
		// 01:00:ss:00 at 25 fps: the hours in pieces 6 and 7, the frame count code 1 in piece 7's bits 1-2
		for (const int data : {0x00, 0x10, 0x20 | (seconds & 0xF), 0x30 | (seconds >> 4), 0x40, 0x50, 0x61, 0x72})
		{
			gnubase::audio::MidiMessage message;
			message.size = 2;
			message.bytes = {0xF1, static_cast<uint8_t>(data), 0};
			messages.push_back(message);
		}
		return messages;
	};
	for (const gnubase::audio::MidiMessage& message : quarters(10))
		chase.pending.add(message);
	const int64_t to = chase.until();
	REQUIRE(to >= 0);
	CHECK(chase.follower.locked());
	CHECK(chase.playing);
	CHECK(to >= 483360);                         // 10.07 s: the last quarter frame of frame 250
	CHECK(to <= 483360 + 24000 + (2 * g_block)); // published about half a second ahead, a whole number of blocks
}

TEST_CASE("the follower locks where the cue is when the cue side answers many blocks late", "[unit]")
{
	Chase chase;
	chase.frames = 256;  // a device's block: 50 of them are 267 ms, within the half second the target lies ahead
	chase.cueDelay = 50; // the cue side answers 50 blocks after the publication
	CHECK(chase.step() == SyncFollower::g_keep); // nothing came in yet
	// Where the follower first publishes it will move playback: about half a second ahead of the timecode.
	int64_t published = 0;
	for (int i = 0; i < 30 && published == 0; ++i)
	{
		chase.step();
		const auto [target, sequence] = chase.follower.chase().target();
		if (sequence != 0)
			published = target;
	}
	REQUIRE(published != 0);
	// The answer comes 50 blocks after the publication; the timecode reaches the published target later still, and
	// the follower locks there, where the cue is.
	const int64_t to = chase.until(300);
	REQUIRE(to >= 0);
	CHECK(to == published);
	CHECK(chase.follower.locked());
}

TEST_CASE("the follower publishes again where a jump back takes the timecode while a target is pending", "[unit]")
{
	Chase chase;
	chase.frames = 256;             // a device's block: 94 of them are the half second the target lies ahead
	REQUIRE(chase.until(300) >= 0); // the initial lock
	chase.master = 1440000;         // the master jumps to 30 s on
	int64_t published = 0;
	uint64_t publishedSequence = 0;
	for (int i = 0; i < 40 && published == 0; ++i) // a full timecode frame takes ~15 blocks to come in
	{
		chase.step();
		const auto [target, sequence] = chase.follower.chase().target();
		if (sequence != 0)
		{
			published = target;
			publishedSequence = sequence;
		}
	}
	REQUIRE(published != 0);
	CHECK(published > chase.master);
	chase.master = 240000; // and back to 5 s on, away from the published target
	int64_t republished = 0;
	for (int i = 0; i < 40 && republished == 0; ++i)
	{
		chase.step();
		const auto [target, sequence] = chase.follower.chase().target();
		if (sequence != 0 && sequence != publishedSequence)
			republished = target;
	}
	REQUIRE(republished != 0);
	CHECK(republished < published); // published at the new place, not where it was
	CHECK(republished > 240000);
	// The follower moves playback within about the horizon — half a second, plus the timecode frame the jump back
	// takes to come in — of the jump back.
	const int64_t block = chase.frames;
	const int64_t horizon = (((48000 / 2) + block - 1) / block) * block;
	const int64_t quarter = 48000 / 100; // one quarter frame at 25 fps
	const int64_t to = chase.until(300);
	REQUIRE(to >= 0);
	CHECK(to == republished);
	CHECK(to >= 240000 - block);
	CHECK(to - 240000 <= horizon + (8 * quarter) + (8 * block));
	CHECK(chase.playing);
	CHECK(chase.follower.locked());
}

TEST_CASE(
	"the follower still locks at the published target when the cue side answers beyond the first horizon", "[unit]")
{
	Chase chase;
	chase.frames = 256;   // a device's block: the first horizon is 94 of them, 24064 frames
	chase.cueDelay = 100; // the cue side answers 100 blocks — 25600 frames — after the publication
	CHECK(chase.step() == SyncFollower::g_keep); // nothing came in yet
	// The first answer comes after the timecode has passed the first published target, so the follower publishes
	// further ahead; the timecode reaches that target while its answer is on time, and the follower locks there.
	int64_t published = 0;
	int64_t to = SyncFollower::g_keep;
	for (int i = 0; i < 500 && to == SyncFollower::g_keep; ++i)
	{
		to = chase.step();
		const auto [target, sequence] = chase.follower.chase().target();
		if (sequence != 0)
			published = target;
	}
	REQUIRE(to >= 0);
	CHECK(to == published);
	CHECK(chase.follower.locked());
}

TEST_CASE("the follower stops after Drop Out Frames without timecode and waits Inhibit Restart before it locks again",
	"[unit]")
{
	Chase chase;
	chase.options.inhibitRestartMs = 500; // 24000 frames
	REQUIRE(chase.until() >= 0);
	chase.step();
	chase.sending = false;
	chase.generator.stop(chase.master, 48000.0, chase.masterRate, chase.masterStart);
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

TEST_CASE("timecode that ends before the project's start time doesn't start playback", "[unit]")
{
	Chase chase;
	chase.masterStart = 3599.0; // a second before the slave's start
	for (int i = 0; i < 6; ++i) // half a second of timecode
		CHECK(chase.step() == SyncFollower::g_keep);
	chase.sending = false;
	CHECK(chase.until(50) == SyncFollower::g_keep);
	CHECK_FALSE(chase.playing);
	// Timecode that comes in again locks as before.
	chase.sending = true;
	const int64_t to = chase.until();
	CHECK(to == chase.master - g_block - 48000);
	CHECK(chase.follower.locked());
}

TEST_CASE("while locked, full frames alone neither move playback nor keep it going", "[unit]")
{
	Chase chase;
	REQUIRE(chase.until() >= 0); // the lock
	chase.step();                // one more block of quarter frames
	chase.sending = false;       // the master stands still: no quarter frames come in any more
	const int64_t lockedAt = chase.position;
	// The master winds back to its start and sends a full frame of it, then one after the other there. While locked,
	// full frames are ignored: playback doesn't jump to them, and they don't keep it alive.
	const auto fullFrame = [](int seconds)
	{
		gnubase::audio::MidiMessage message;
		message.size = 10;
		message.bytes = {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x21, 0x00, static_cast<uint8_t>(seconds), 0x00, 0xF7};
		return message;
	};
	int64_t stoppedAt = -1;
	for (int i = 0; i < 20; ++i)
	{
		chase.pending.add(fullFrame(0)); // 01:00:00:00 at 25 fps: the master's start, 0 s in this project
		const int64_t to = chase.step();
		if (to == SyncFollower::g_stop)
		{
			stoppedAt = chase.block - g_block; // where the stopping block started
			break;
		}
		CHECK(to == SyncFollower::g_keep); // no jump to the full frame
		CHECK(chase.playing);
		CHECK(chase.position == lockedAt + (static_cast<int64_t>(i + 1) * g_block)); // plays on where it was
	}
	REQUIRE(stoppedAt >= 0);
	CHECK_FALSE(chase.playing);
	// The drop-out counted from the last quarter frame, not from the full frames: Drop Out Frames 10, at 25 fps.
	CHECK(stoppedAt - chase.lastQf > 19200);
	CHECK(stoppedAt - g_block - chase.lastQf <= 19200);
}

TEST_CASE("the follower follows a jump of the timecode and a stop of the transport", "[unit]")
{
	Chase chase;
	REQUIRE(chase.until() >= 0);
	SECTION("a jump moves playback to the master's new position")
	{
		chase.step();
		chase.master = 480000;              // the master locates 10 s on
		const int64_t to = chase.until(50); // published half a second ahead, chased when the timecode reaches it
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
	SECTION("Auto-Detect Frame Rate Changes announces the change it stopped playback for")
	{
		chase.options.detectRateChanges = true;
		chase.masterRate = gnubase::time::g_fps30; // code 3, the locked 25 fps was code 1
		CHECK(chase.until(3) == SyncFollower::g_stop);
		CHECK(chase.follower.takeRateChange() == ((1 << 8) | 3));
		CHECK(chase.follower.takeRateChange() == -1); // taken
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
		Json{{"externalSync", false}, {"timecode", "internal"}, {"mtcInput", "all"}, {"ltcInput", ""},
			{"lockFrames", 2}, {"dropOutFrames", 10}, {"inhibitRestart", 0}, {"detectFrameRateChanges", false}});
	CHECK_THAT(client.call("sync.set", {{"sources", {{"lockFrames", 1}}}}).error, ContainsSubstring("lockFrames"));
	// The timecode sent once lasts through the half second that the start waits for its cue.
	const Json set = run(client, "sync.set",
		{{"sources",
			{{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Tape"}, {"dropOutFrames", 14}}}});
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
	// The follower publishes a target about half a second ahead, the render loop cues it and answers, and the
	// timecode reaches it six blocks later, where playback starts.
	run(client, "audio.render", {{"frames", 7 * g_block}});
	Json transport = run(client, "transport.get");
	CHECK(transport.at("playing") == true);
	// The last quarter frame was 10.08 s, a block before the block that started there, which played.
	CHECK(transport.at("position") == 483840 + (8 * g_block));
	CHECK(run(client, "sync.get").at("status") == Json{{"locked", true}, {"frameRate", "25"}});
	run(client, "audio.render", {{"frames", g_block}}); // the timecode dropped out: playback stops
	CHECK(run(client, "sync.get").at("status") == Json{{"locked", false}, {"frameRate", nullptr}});
	transport = run(client, "transport.get");
	CHECK(transport.at("playing") == false);
	CHECK(transport.at("position") == 483840 + (8 * g_block)); // it stopped where the lock had played to

	// A newly opened device counts its frames from 0 again: the follower locks as before.
	run(client, "audio.setDevice", {{"blockSize", g_block}, {"inputChannels", 0}});
	run(client, "audio.render", {{"frames", 64}});
	sendTimecode(*tape);
	run(client, "audio.render", {{"frames", 7 * g_block}});
	CHECK(run(client, "transport.get").at("playing") == true);

	// mtcInput all, the default: timecode at any MIDI input.
	run(client, "transport.stop");
	run(client, "sync.set", {{"sources", {{"mtcInput", "all"}}}});
	run(client, "audio.render", {{"frames", g_block}});
	sendTimecode(*other);
	run(client, "audio.render", {{"frames", 7 * g_block}});
	CHECK(run(client, "transport.get").at("playing") == true);
}

TEST_CASE("arranging to an external timecode: the timecode is a time along the chain (#1393)", "[integration]")
{
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Tape");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Engine engine(gnubase::audio::makeBackends(), {}, std::move(midi));
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", g_block}, {"inputChannels", 0}});

	// The reference's example (pp. 412-413): arranger events of a minute each, and the chain A-A-B-B-C-C.
	constexpr int64_t minute = int64_t{60} * 48000;
	run(client, "track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
	std::vector<Json> events;
	events.reserve(3);
	for (int64_t i = 0; i < 3; ++i)
		events.push_back(
			run(client, "arranger.add", {{"position", i * minute}, {"end", (i + 1) * minute}}).at("event").at("id"));
	Json steps = Json::array();
	for (const int event : {0, 0, 1, 1, 2, 2})
		steps.push_back({{"event", events.at(static_cast<size_t>(event))}});
	run(client, "arranger.setChain", {{"steps", steps}});
	run(client, "arranger.setMode", {{"mode", true}});
	// A ramp file at 10 s, inside A only: where the second A plays at 10 s, its audio is the ramp there, while a cue
	// that went to the project position 01:10 (inside B) would find silence (#2318).
	const gnubase::test::TempDir dir;
	gnubase::test::Audio file;
	file.channels = 1;
	file.sampleRate = 48000;
	constexpr int64_t clipStart = int64_t{10} * 48000;
	constexpr int64_t clipFrames = int64_t{2} * 48000;
	for (int64_t f = 0; f < clipFrames; ++f)
		file.samples.push_back(static_cast<float>(f + 1) / 65536.0f);
	const std::filesystem::path wav = dir.path() / "ramp.wav";
	gnubase::test::writeWav(wav, file);
	const Json audioTrack =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}}).at("track");
	const Json media = run(client, "media.add", {{"path", wav.u8string()}}).at("media");
	const Json clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip");
	run(client, "audioEvent.add",
		{{"track", audioTrack.at("id")}, {"clip", clip.at("id")}, {"position", clipStart}, {"offset", 0},
			{"length", clipFrames}});
	run(client, "sync.set",
		{{"sources",
			{{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Tape"}, {"dropOutFrames", 100},
				{"inhibitRestart", 0}}}});
	run(client, "audio.render", {{"frames", 64}}); // the settings reach the audio thread

	// Timecode at minutes:seconds:00:00 at 25 fps, two frames of it, long ago: at the next block's first frame.
	const std::unique_ptr<gnubase::midi::Output> tape = backend.openOutput("Tape");
	const auto sendTimecode = [&tape](int minutes, int seconds)
	{
		const gnubase::HostTime past = gnubase::hostTime() - 1000000000;
		for (const int data : {0x00, 0x10, 0x20 | (seconds & 0xF), 0x30 | (seconds >> 4), 0x40 | (minutes & 0xF),
				 0x50 | (minutes >> 4), 0x60, 0x72, 0x02})
		{
			gnubase::audio::MidiMessage message;
			message.size = 2;
			message.bytes = {0xF1, static_cast<uint8_t>(data), 0};
			tape->send(message, past);
		}
	};
	const auto where = [&client] { return run(client, "transport.get"); };
	const auto step = [&events](int index, int repeat, int event)
	{ return Json{{"step", index}, {"repeat", repeat}, {"event", events.at(static_cast<size_t>(event))}}; };

	// Renders one block and records where each of its frames played (-1 while stopped).
	std::vector<int64_t> played;
	const auto renderBlock = [&]
	{
		run(client, "audio.render", {{"frames", g_block}});
		const Json status = where();
		const bool playing = status.at("playing").get<bool>();
		const int64_t position = status.at("position").get<int64_t>();
		for (int64_t i = 0; i < g_block; ++i)
			played.push_back(playing ? position - g_block + i : -1);
	};

	// The master starts at 00:00:10:00 (the manual's step 9): the chain plays its first step at 10 s.
	sendTimecode(0, 10);
	for (int i = 0; i < 7; ++i)
		renderBlock();
	Json transport = where();
	REQUIRE(transport.at("playing") == true);
	CHECK(transport.at("position").get<int64_t>() > 10 * 48000);
	CHECK(transport.at("position").get<int64_t>() < 11 * 48000);
	CHECK(transport.at("arranger") == step(0, 0, 0));

	// It locates to 00:01:10:00 (step 10): a time along the chain, so the second A at 10 s, not B at 10 s, which is
	// where the project's own time 01:10 is.
	const size_t locateFrom = played.size();
	sendTimecode(1, 10);
	for (int i = 0; i < 7; ++i)
		renderBlock();
	transport = where();
	CHECK(transport.at("playing") == true);
	CHECK(transport.at("position").get<int64_t>() > 10 * 48000);
	CHECK(transport.at("position").get<int64_t>() < 11 * 48000);
	CHECK(transport.at("arranger") == step(1, 0, 0));

	// The cue for that chase landed on the second A: every frame played around it is the ramp at its position, and none
	// is silent. The 64 frames the first render processed come before the played list.
	const std::vector<float> output = run(client, "audio.capture",
		{{"channel", 0}, {"start", 64 + static_cast<int64_t>(locateFrom)},
			{"frames", static_cast<int64_t>(7 * g_block)}})
										  .at("samples")
										  .get<std::vector<float>>();
	REQUIRE(output.size() == 7 * g_block);
	size_t wrong = 0;
	size_t first = 0;
	size_t silent = 0;
	for (size_t i = 0; i < output.size(); ++i)
	{
		const int64_t position = played.at(locateFrom + i);
		const float expected = position < 0 ? 0.0f : static_cast<float>((position - clipStart) + 1) / 65536.0f;
		if (output[i] != expected && wrong++ == 0)
			first = i;
		if (position >= 0 && output[i] == 0.0f)
			++silent;
	}
	INFO(wrong << " wrong frames, the first at frame " << first << " (position " << played.at(locateFrom + first)
			   << "): " << output[first]);
	CHECK(wrong == 0);
	CHECK(silent == 0);
	CHECK(run(client, "audio.get").at("playbackDropouts") == 0);

	// The chain's own turn agrees with the timecode: 00:01:59:00 is the end of the second A, 00:02:00:00 B's start, so
	// playback goes on into B, where one that followed the project's time would jump to 02:00, the start of C.
	sendTimecode(1, 59);
	for (int i = 0; i < 7; ++i)
		renderBlock();
	transport = where();
	REQUIRE(transport.at("arranger") == step(1, 0, 0));
	CHECK(transport.at("position").get<int64_t>() > 59 * 48000);
	for (int i = 0; i < 6; ++i)
		renderBlock();
	transport = where();
	CHECK(transport.at("playing") == true);
	CHECK(transport.at("position").get<int64_t>() > minute); // B's event starts at the minute
	CHECK(transport.at("position").get<int64_t>() < minute + 48000);
	CHECK(transport.at("arranger") == step(2, 0, 1));

	// A locate to 00:04:30:00: 270 s along the chain, 30 s into the first C.
	sendTimecode(4, 30);
	for (int i = 0; i < 7; ++i)
		renderBlock();
	transport = where();
	CHECK(transport.at("playing") == true);
	CHECK(transport.at("position").get<int64_t>() > (2 * minute) + (minute / 2));
	CHECK(transport.at("position").get<int64_t>() < (2 * minute) + (minute / 2) + 48000);
	CHECK(transport.at("arranger") == step(4, 0, 2));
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
	constexpr uint32_t block = 2048;
	run(client, "audio.setDevice", {{"blockSize", block}, {"inputChannels", 0}, {"captureSeconds", 2}});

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
	for (int i = 0; i < 14; ++i)
		renderBlock(); // the lock: published half a second ahead, cued and answered, chased when the timecode reaches
					   // it
	sendTimecode(20);
	for (int i = 0; i < 14; ++i)
		renderBlock(); // the jump: the same, at the master's new position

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

TEST_CASE("sync.set follows MTC's full-frame SysEx that comes in at a MIDI input", "[integration]")
{
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Tape");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Engine engine(gnubase::audio::makeBackends(), {}, std::move(midi));
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", g_block}, {"inputChannels", 0}});
	run(client, "sync.set",
		{{"sources",
			{{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Tape"}, {"dropOutFrames", 100}}}});
	run(client, "audio.render", {{"frames", 64}}); // the settings reach the audio thread

	// 00:00:10:00 at 25 fps (the frame count code 1 in the hours byte's bits 5-6) as a full-frame SysEx, long ago: at
	// the next block's first frame.
	const std::unique_ptr<gnubase::midi::Output> tape = backend.openOutput("Tape");
	gnubase::audio::MidiMessage full;
	full.size = 10;
	full.bytes = {0xF0, 0x7F, 0x7F, 0x01, 0x01, 0x20, 0x00, 0x0A, 0x00, 0xF7};
	tape->send(full, gnubase::hostTime() - 1000000000);
	run(client, "audio.render", {{"frames", g_block}});
	// While playback stands, the full frame moves the cursor to where the master is — 10.00 s at 48 kHz — but doesn't
	// lock: playback doesn't start, as two equal full frames would with the lock's run.
	CHECK(run(client, "transport.get").at("playing") == false);
	CHECK(run(client, "sync.get").at("status") == Json{{"locked", false}, {"frameRate", nullptr}});
	const int64_t located = run(client, "transport.get").at("position").get<int64_t>();
	CHECK(located == 480000); // 10.00 s where the master stands: not 10.07 s, nor a block further on
	// Another equal full frame doesn't lock either.
	tape->send(full, gnubase::hostTime() - 1000000000);
	run(client, "audio.render", {{"frames", g_block}});
	CHECK(run(client, "transport.get").at("playing") == false);
	CHECK(run(client, "sync.get").at("status") == Json{{"locked", false}, {"frameRate", nullptr}});

	// Quarter frames that follow lock playback where they are: 00:00:10:00 as its eight pieces, long ago.
	const gnubase::HostTime past = gnubase::hostTime() - 1000000000;
	for (const int data : {0x00, 0x10, 0x2A, 0x30, 0x40, 0x50, 0x60, 0x72})
	{
		gnubase::audio::MidiMessage message;
		message.size = 2;
		message.bytes = {0xF1, static_cast<uint8_t>(data), 0};
		tape->send(message, past);
	}
	// The follower publishes a target about half a second ahead of the timecode, the render loop cues it and answers,
	// and playback starts where the timecode reaches the published target.
	run(client, "audio.render", {{"frames", 7 * g_block}});
	CHECK(run(client, "transport.get").at("playing") == true);
	CHECK(run(client, "sync.get").at("status") == Json{{"locked", true}, {"frameRate", "25"}});
	const int64_t position = run(client, "transport.get").at("position").get<int64_t>();
	CHECK(position >= 483360); // 10.07 s, the last quarter frame of frame 250
	// The published target is about half a second (a whole number of blocks) ahead of it, and playback started there.
	CHECK(position <= 483360 + 24576 + (4 * g_block));
}

TEST_CASE("Auto-Detect Frame Rate Changes announces the frame rate change with sync.frameRateChanged", "[integration]")
{
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Tape");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Engine engine(gnubase::audio::makeBackends(), {}, std::move(midi));
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", g_block}, {"inputChannels", 0}});
	run(client, "sync.set",
		{{"sources",
			{{"externalSync", true}, {"timecode", "mtc"}, {"mtcInput", "dummy/in/Tape"}, {"lockFrames", 2},
				{"dropOutFrames", 100}, {"detectFrameRateChanges", true}}}});
	run(client, "audio.render", {{"frames", 64}}); // the settings reach the audio thread

	// 00:00:10:00 at 25 fps (code 1), long ago: playback locks.
	const std::unique_ptr<gnubase::midi::Output> tape = backend.openOutput("Tape");
	const auto sendTimecode = [&tape](int code)
	{
		const gnubase::HostTime past = gnubase::hostTime() - 1000000000;
		const int hours = 0x70 | ((code << 1) & 0x06); // piece 7: the frame count in bits 1-2
		for (const int data : {0x00, 0x10, 0x2A, 0x30, 0x40, 0x50, 0x60, hours, 0x02})
		{
			gnubase::audio::MidiMessage message;
			message.size = 2;
			message.bytes = {0xF1, static_cast<uint8_t>(data), 0};
			tape->send(message, past);
		}
	};
	sendTimecode(1);
	run(client, "audio.render", {{"frames", 7 * g_block}});
	CHECK(run(client, "transport.get").at("playing") == true);
	CHECK(run(client, "sync.get").at("status") == Json{{"locked", true}, {"frameRate", "25"}});

	// The master changes to 30 fps (code 3): playback stops and the change is announced.
	sendTimecode(3);
	run(client, "audio.render", {{"frames", 2 * g_block}}); // the second block's poll announces the change
	CHECK(run(client, "transport.get").at("playing") == false);
	CHECK(run(client, "sync.get").at("status") == Json{{"locked", false}, {"frameRate", nullptr}});
	CHECK(gnubase::test::waitForEvent(client, "sync.frameRateChanged") == Json{{"from", "25"}, {"to", "30"}});
}
