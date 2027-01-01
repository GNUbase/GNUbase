// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/transport.h"
#include "engine/audio/transportjumps.h"
#include "engine/engine.h"
#include "engine/graph/graph.h"
#include "engine/processors/builtin.h"
#include "engine/time/tempomap.h"
#include "testutils/heldcuethread.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using gnubase::time::g_ticksPerQuarter;
using gnubase::time::Samples;
using graph::TransportBlock;

namespace
{
	// The project position of every frame of a block; -1 while stopped.
	std::vector<Samples> positions(const TransportBlock& block, uint32_t frames)
	{
		std::vector<Samples> result(frames, -1);
		uint32_t expected = 0;
		for (size_t s = 0; s < block.segmentCount; ++s)
		{
			const graph::TransportSegment& segment = block.segments[s];
			REQUIRE(segment.offset == expected); // segments cover the block in order
			REQUIRE(segment.frames > 0);
			for (uint32_t i = 0; i < segment.frames; ++i)
				result[segment.offset + i] = segment.position + i;
			expected += segment.frames;
		}
		REQUIRE((block.playing ? expected == frames : block.segmentCount == 0));
		return result;
	}

	// The reference model: one sample at a time, the cycle jumps from the right to the left locator.
	std::vector<Samples> model(const TransportSettings& settings, Samples start, size_t frames)
	{
		std::vector<Samples> result;
		Samples position = start;
		for (size_t i = 0; i < frames; ++i)
		{
			result.push_back(position);
			const bool cycles = settings.cycle && settings.right != settings.left && position < settings.right;
			position = cycles && position + 1 == settings.right ? settings.left : position + 1;
		}
		result.push_back(position); // where the next block starts
		return result;
	}

	// Plays frames in blocks and returns every frame's position, then the position after the last block.
	std::vector<Samples> play(Transport& transport, size_t frames, uint32_t blockSize)
	{
		std::vector<Samples> result;
		for (size_t done = 0; done < frames; done += blockSize)
		{
			const auto block = static_cast<uint32_t>(std::min<size_t>(blockSize, frames - done));
			const std::vector<Samples> part = positions(transport.advance(block), block);
			result.insert(result.end(), part.begin(), part.end());
		}
		result.push_back(transport.position());
		return result;
	}

	TransportSettings cycle(Samples left, Samples right)
	{
		TransportSettings settings;
		settings.left = left;
		settings.right = right;
		settings.cycle = true;
		return settings;
	}

	// Plays frames in blocks and returns the positions of the frames that recorded, in the order they played.
	std::vector<Samples> recordedPositions(Transport& transport, size_t frames, uint32_t blockSize)
	{
		std::vector<Samples> result;
		for (size_t done = 0; done < frames; done += blockSize)
		{
			const auto count = static_cast<uint32_t>(std::min<size_t>(blockSize, frames - done));
			const TransportBlock& block = transport.advance(count);
			bool any = false;
			for (size_t s = 0; s < block.segmentCount; ++s)
			{
				const graph::TransportSegment& segment = block.segments[s];
				any = any || segment.recording;
				if (segment.recording)
					for (uint32_t i = 0; i < segment.frames; ++i)
						result.push_back(segment.position + i);
			}
			REQUIRE(block.recording == any);
		}
		return result;
	}

	std::vector<Samples> range(Samples from, Samples to)
	{
		std::vector<Samples> result;
		for (Samples p = from; p < to; ++p)
			result.push_back(p);
		return result;
	}

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}
}

TEST_CASE("a stopped transport has no segments and stays at the cursor", "[unit]")
{
	Transport transport;
	REQUIRE(transport.locate(1234));
	const TransportBlock& block = transport.advance(64);
	CHECK(!block.playing);
	CHECK(block.segmentCount == 0);
	CHECK(block.position == 1234);
	CHECK(transport.position() == 1234);
	CHECK(!transport.playing());
}

TEST_CASE("the jumps that the sequencer, a channel's automation and a MIDI track's mute find", "[unit]")
{
	TransportJumps jumps;
	const auto segment = [](uint32_t offset, uint32_t frames, int64_t position)
	{
		graph::TransportSegment played;
		played.offset = offset;
		played.frames = frames;
		played.position = position;
		return played;
	};
	// Before any block the cursor isn't known: the automation counts that as a move, the others don't.
	SECTION("stopped first")
	{
		TransportJumps automation;
		CHECK(automation.stopped(100, true));
		CHECK(!jumps.stopped(100));
		CHECK(!jumps.stopped(100));
		CHECK(jumps.stopped(200)); // a locate while stopped
		CHECK(!jumps.playing());
		CHECK(jumps.plays(segment(0, 64, 200))); // a start where the cursor is
	}
	SECTION("playing first")
	{
		CHECK(jumps.plays(segment(0, 64, 0)));
	}
	CHECK(jumps.playing());
	CHECK(jumps.plays(segment(0, 64, 1000))); // a locate while playing
	CHECK(!jumps.plays(segment(0, 64, 1064)));
	// A cycle jump within a block, back to the left locator, then on from there.
	CHECK(!jumps.plays(segment(0, 16, 1128)));
	CHECK(jumps.plays(segment(16, 48, 500)));
	CHECK(!jumps.plays(segment(0, 64, 548)));
	// A locate while playing, also to a position before the project's start.
	CHECK(jumps.plays(segment(0, 64, -65)));
	CHECK(!jumps.plays(segment(0, 64, -1)));
	// A stop isn't a move: the cursor stays where playback ended, until a locate.
	CHECK(!jumps.stopped(63));
	CHECK(!jumps.playing());
	CHECK(!jumps.stopped(63));
	CHECK(jumps.stopped(-1));
	// A stop that moves the cursor elsewhere at once (return to start on stop) is a move.
	CHECK(jumps.plays(segment(0, 64, 0)));
	CHECK(jumps.stopped(0));
	// A stop right after a segment that ends before the project's start is a stop at the cursor, not a move.
	CHECK(jumps.plays(segment(0, 64, -129)));
	CHECK(jumps.playing());
	CHECK(!jumps.stopped(-65));
	CHECK(!jumps.playing());
	// A locate while stopped from a negative cursor is a move.
	CHECK(jumps.stopped(500));
}

TEST_CASE("the cursor shows a waiting locate until the audio thread applies it", "[unit]")
{
	Transport transport;
	REQUIRE(transport.locate(1234));
	CHECK(transport.position() == 1234); // no block has applied it yet
	REQUIRE(transport.locate(500));
	CHECK(transport.position() == 500); // the last one counts
	REQUIRE(transport.play());
	transport.advance(64);
	CHECK(transport.position() == 564); // applied: playback goes on from there
	transport.advance(64);
	CHECK(transport.position() == 628);
	REQUIRE(transport.locate(10));
	CHECK(transport.position() == 10);
	transport.advance(64);
	CHECK(transport.position() == 74);
}

TEST_CASE("the cursor can be read on another thread while the command thread locates", "[unit]")
{
	// The cue thread reads the cursor every few milliseconds while a device runs. Each read is a cursor the transport
	// had: one of the locates, never older than the one read before it.
	constexpr Samples locates = 20000;
	Transport transport;
	std::atomic<bool> done{false};
	std::atomic<bool> consistent{true};
	std::thread audio(
		[&]
		{
			while (!done)
				transport.update();
		});
	std::thread cue(
		[&]
		{
			Samples last = 0;
			while (!done)
			{
				const Samples position = transport.position();
				if (position < last || position > locates)
					consistent = false;
				last = position;
			}
		});
	for (Samples position = 1; position <= locates; ++position)
		while (!transport.locate(position)) // the request queue is full until the audio thread catches up
			std::this_thread::yield();
	done = true;
	audio.join();
	cue.join();
	CHECK(consistent);
	transport.update();
	CHECK(transport.position() == locates);
}

TEST_CASE("playback advances the cursor one block at a time", "[unit]")
{
	Transport transport;
	REQUIRE(transport.locate(100));
	REQUIRE(transport.play());
	const TransportBlock& block = transport.advance(64);
	CHECK(block.playing);
	CHECK(block.position == 100);
	REQUIRE(block.segmentCount == 1);
	CHECK(block.segments[0].offset == 0);
	CHECK(block.segments[0].frames == 64);
	CHECK(block.segments[0].position == 100);
	CHECK(transport.position() == 164);
	CHECK(transport.playing());
}

TEST_CASE("cycle playback jumps from the right to the left locator at the exact sample", "[unit]")
{
	Transport transport;
	REQUIRE(transport.set(cycle(100, 200)));
	REQUIRE(transport.locate(150));
	REQUIRE(transport.play());
	const TransportBlock& block = transport.advance(100);
	REQUIRE(block.segmentCount == 2);
	CHECK(block.segments[0].offset == 0);
	CHECK(block.segments[0].frames == 50);
	CHECK(block.segments[0].position == 150);
	CHECK(block.segments[1].offset == 50);
	CHECK(block.segments[1].frames == 50);
	CHECK(block.segments[1].position == 100);
	CHECK(transport.position() == 150);
}

TEST_CASE("a cycle shorter than a block repeats within the block", "[unit]")
{
	Transport transport;
	REQUIRE(transport.set(cycle(10, 13)));
	REQUIRE(transport.locate(10));
	REQUIRE(transport.play());
	CHECK(positions(transport.advance(10), 10) == std::vector<Samples>{10, 11, 12, 10, 11, 12, 10, 11, 12, 10});
	CHECK(transport.position() == 11);

	// A cycle of one sample: every frame is the left locator.
	REQUIRE(transport.set(cycle(5, 6)));
	REQUIRE(transport.locate(5));
	CHECK(positions(transport.advance(8), 8) == std::vector<Samples>(8, 5));
}

TEST_CASE("with the right locator before the left one, cycle playback skips the range", "[unit]")
{
	Transport transport;
	REQUIRE(transport.set(cycle(200, 100)));
	REQUIRE(transport.locate(50));
	REQUIRE(transport.play());
	const TransportBlock& block = transport.advance(100);
	REQUIRE(block.segmentCount == 2);
	CHECK(block.segments[0].frames == 50);
	CHECK(block.segments[1].position == 200);
	CHECK(transport.position() == 250);
}

TEST_CASE("playback after the right locator plays on, and without cycle it ignores the locators", "[unit]")
{
	Transport transport;
	REQUIRE(transport.set(cycle(100, 200)));
	REQUIRE(transport.locate(300));
	REQUIRE(transport.play());
	CHECK(transport.advance(100).segmentCount == 1);
	CHECK(transport.position() == 400);

	TransportSettings off = cycle(100, 200);
	off.cycle = false;
	REQUIRE(transport.set(off));
	REQUIRE(transport.locate(150));
	CHECK(transport.advance(100).segmentCount == 1);
	CHECK(transport.position() == 250);

	// Equal locators make no cycle.
	REQUIRE(transport.set(cycle(100, 100)));
	REQUIRE(transport.locate(50));
	CHECK(transport.advance(100).segmentCount == 1);
}

TEST_CASE("cycle playback matches the sample-by-sample model for any block size", "[unit]")
{
	const uint32_t blockSize = GENERATE(1u, 7u, 64u, 100u, 333u, 4096u);
	const TransportSettings settings = GENERATE(cycle(1000, 1777), cycle(0, 1), cycle(500, 300), cycle(64, 128));
	const Samples start = GENERATE(Samples{0}, Samples{999}, Samples{1776}, Samples{2000});
	INFO("block " << blockSize << ", locators " << settings.left << " to " << settings.right << ", from " << start);

	Transport transport;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(start));
	REQUIRE(transport.play());
	CHECK(play(transport, 10000, blockSize) == model(settings, start, 10000));
}

TEST_CASE("start from cycle start begins playback at the left locator", "[unit]")
{
	Transport transport;
	TransportSettings settings;
	settings.left = 480;
	settings.right = 960;
	settings.startMode = StartMode::CycleStart;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(5000));
	REQUIRE(transport.play());
	CHECK(transport.advance(10).position == 480);
	CHECK(transport.position() == 490);
}

TEST_CASE("return to start position on stop goes back to where playback started", "[unit]")
{
	Transport transport;
	REQUIRE(transport.locate(1000));
	REQUIRE(transport.play());
	transport.advance(500);
	REQUIRE(transport.stop());
	transport.update();
	CHECK(transport.position() == 1500); // off: the cursor stays where playback stopped

	TransportSettings settings;
	settings.returnToStart = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.play());
	transport.advance(500);
	REQUIRE(transport.stop());
	transport.update();
	CHECK(transport.position() == 1500);

	// Locating while playing moves the start position.
	REQUIRE(transport.play());
	transport.advance(100);
	REQUIRE(transport.locate(3000));
	transport.advance(100);
	REQUIRE(transport.stop());
	transport.update();
	CHECK(transport.position() == 3000);
	CHECK(!transport.playing());
}

TEST_CASE("punch in starts recording at the left locator, sample-exactly", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u, 257u);
	Transport transport;
	TransportSettings settings;
	settings.left = 1000;
	settings.right = 3000;
	settings.punchIn = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(500));
	REQUIRE(transport.play()); // playback alone records from the punch in position on
	CHECK(recordedPositions(transport, 3000, blockSize) == range(1000, 3500));
	CHECK(transport.sync());
	CHECK(transport.recording());
	CHECK(!transport.sync()); // nothing new

	// Started after the punch in position it doesn't record; neither does recording asked for before it.
	REQUIRE(transport.stop());
	REQUIRE(transport.locate(1500));
	REQUIRE(transport.play());
	CHECK(recordedPositions(transport, 1000, blockSize).empty());
	REQUIRE(transport.stop());
	REQUIRE(transport.locate(200));
	REQUIRE(transport.record(true));
	CHECK(recordedPositions(transport, 1000, blockSize) == range(1000, 1200));
}

TEST_CASE("punch out ends recording at the right locator and playback goes on", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u, 257u);
	Transport transport;
	TransportSettings settings;
	settings.left = 1000;
	settings.right = 3000;
	settings.punchOut = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(500));
	REQUIRE(transport.record(true)); // starts playback and recording at the cursor
	CHECK(transport.playing());
	CHECK(recordedPositions(transport, 4000, blockSize) == range(500, 3000));
	CHECK(transport.sync());
	CHECK(transport.playing());
	CHECK(!transport.recording());
	CHECK(transport.position() == 4500);
}

TEST_CASE("lock record ignores the automatic punch out at the right locator", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u, 257u);
	Transport transport;
	TransportSettings settings;
	settings.left = 1000;
	settings.right = 3000;
	settings.punchOut = true;
	settings.stopAfterPunchOut = true;
	settings.lockRecord = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(500));
	REQUIRE(transport.record(true));
	CHECK(recordedPositions(transport, 4000, blockSize) == range(500, 4500));
	CHECK(!transport.sync()); // still playing and recording
	CHECK(transport.recording());
	CHECK(transport.advance(blockSize).recording);
}

TEST_CASE("cycle recording with punch in and out records every lap, nothing before the left locator", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u, 257u);
	TransportSettings settings = cycle(1000, 2000);
	settings.punchIn = true;
	settings.punchOut = true;
	settings.stopAfterPunchOut = true; // a cycle plays on
	Transport transport;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(500));
	REQUIRE(transport.play());
	std::vector<Samples> expected = model(settings, 500, 3000);
	expected.pop_back();
	expected.erase(expected.begin(), expected.begin() + 500);
	CHECK(recordedPositions(transport, 3000, blockSize) == expected);
	CHECK(transport.advance(blockSize).playing);
}

TEST_CASE("the transport says whether a recording runs or is still to come (#3019)", "[unit]")
{
	constexpr uint32_t blockSize = 100;
	Transport transport;
	TransportSettings settings = cycle(1000, 5000);
	settings.lockPunchToLocators = false;
	settings.punchInPosition = 2000;
	settings.punchOutPosition = 3000;
	settings.punchIn = true;
	settings.punchOut = true;
	const auto recordsAt = [&](Samples position)
	{
		REQUIRE(transport.set(settings));
		REQUIRE(transport.locate(position));
		REQUIRE(transport.play());
		CHECK(transport.recordsOrWill() == settings.punchIn); // asked for, not applied yet
		transport.advance(blockSize);
		const bool result = transport.recordsOrWill();
		REQUIRE(transport.stop());
		CHECK(!transport.recordsOrWill());
		transport.advance(blockSize);
		CHECK(!transport.recordsOrWill());
		return result;
	};
	CHECK(!transport.recordsOrWill());

	// The cycle comes back to the punch in, also after the punch out; not from the right locator on.
	CHECK(recordsAt(500));
	CHECK(recordsAt(2500));
	CHECK(recordsAt(4000));
	CHECK(!recordsAt(5000));
	settings.punchInPosition = 500; // before the cycle
	CHECK(recordsAt(200));
	CHECK(!recordsAt(1000));
	settings.punchInPosition = 6000; // after it
	CHECK(!recordsAt(1000));
	CHECK(recordsAt(5500));

	// A cycle that skips the range from its right to its left locator.
	settings.left = 5000;
	settings.right = 1000;
	CHECK(recordsAt(500));
	settings.punchInPosition = 2000;
	CHECK(!recordsAt(500));
	CHECK(recordsAt(1500));

	settings.cycle = false;
	CHECK(recordsAt(500));
	CHECK(!recordsAt(2500));
	settings.punchIn = false;
	CHECK(!recordsAt(500));

	// Playback that stops before the punch in; one whose punch in is held.
	settings.punchIn = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(0));
	REQUIRE(transport.play(-1, 1500));
	transport.advance(blockSize);
	CHECK(!transport.recordsOrWill());
	REQUIRE(transport.stop());
	REQUIRE(transport.play());
	transport.advance(blockSize);
	CHECK(transport.recordsOrWill());
	transport.endRecording();
	CHECK(!transport.recordsOrWill());

	// Recording by hand, and waiting for the punch in.
	REQUIRE(transport.record(true));
	CHECK(transport.recordsOrWill());
	transport.advance(blockSize);
	CHECK(transport.recordsOrWill());
	REQUIRE(transport.locate(2200));
	REQUIRE(transport.record(true));
	transport.advance(blockSize);
	CHECK(transport.recordsOrWill());
	REQUIRE(transport.record(false));
	transport.advance(blockSize);
	CHECK(!transport.recordsOrWill());
}

TEST_CASE("punch points follow the locators while locked and stay apart when unlocked", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u, 257u);
	const bool locked = GENERATE(true, false);
	INFO((locked ? "locked" : "unlocked"));
	Transport transport;
	TransportSettings settings;
	settings.left = 1000;
	settings.right = 3000;
	settings.punchIn = true;
	settings.punchOut = true;
	if (!locked)
	{
		settings.lockPunchToLocators = false;
		settings.punchInPosition = 1200;
		settings.punchOutPosition = 2800;
	}
	REQUIRE(transport.set(settings));
	CHECK(transport.settings().lockPunchToLocators == locked);
	CHECK(transport.settings().punchInPoint() == (locked ? 1000 : 1200));
	CHECK(transport.settings().punchOutPoint() == (locked ? 3000 : 2800));

	// Moving the locators moves the punch points only while locked.
	settings.left = 1400;
	settings.right = 3200;
	REQUIRE(transport.set(settings));
	CHECK(transport.settings().punchInPoint() == (locked ? 1400 : 1200));
	CHECK(transport.settings().punchOutPoint() == (locked ? 3200 : 2800));
	if (!locked)
	{
		// Setting the punch positions moves only them.
		settings.punchInPosition = 1600;
		settings.punchOutPosition = 3000;
		REQUIRE(transport.set(settings));
		CHECK(transport.settings().punchInPoint() == 1600);
		CHECK(transport.settings().punchOutPoint() == 3000);
		CHECK(transport.settings().left == 1400);
		CHECK(transport.settings().right == 3200);
	}

	REQUIRE(transport.locate(500));
	REQUIRE(transport.play()); // playback alone records from the punch in position on
	std::vector<Samples> expected;
	const std::vector<Samples> played = model(transport.settings(), 500, 3500);
	const Samples in = transport.settings().punchInPoint();
	const Samples out = transport.settings().punchOutPoint();
	for (size_t i = 0; i < 3500; ++i)
		if (played[i] >= in && played[i] < out)
			expected.push_back(played[i]);
	CHECK(recordedPositions(transport, 3500, blockSize) == expected);
}

TEST_CASE("unlocked punch points work with cycle, pre-roll, post-roll and stop after punch out", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u, 257u);
	Transport transport;
	TransportSettings settings;
	settings.left = 5000;
	settings.right = 9000;
	settings.lockPunchToLocators = false;
	settings.punchInPosition = 2500;
	settings.punchOutPosition = 6000;
	settings.punchIn = true;
	settings.punchOut = true;
	settings.stopAfterPunchOut = true;
	settings.preRoll = true;
	settings.preRollAmount = 1000;
	settings.postRoll = true;
	settings.postRollAmount = 500;
	REQUIRE(transport.set(settings));

	// Recording from stop at 2000: the pre-roll starts playback at 1000, recording waits for the punch in at 2500,
	// punches out at 6000 and stops after the post-roll at 6500, away from the locators.
	REQUIRE(transport.locate(2000));
	REQUIRE(transport.record(true));
	Samples last = -1;
	std::vector<Samples> recorded;
	for (int block = 0; block < 200; ++block)
	{
		const TransportBlock& played = transport.advance(blockSize);
		if (!played.playing)
			break;
		for (size_t s = 0; s < played.segmentCount; ++s)
		{
			const graph::TransportSegment& segment = played.segments[s];
			last = segment.position + segment.frames - 1;
			if (segment.recording)
				for (uint32_t i = 0; i < segment.frames; ++i)
					recorded.push_back(segment.position + i);
		}
	}
	CHECK(recorded == range(2500, 6000));
	CHECK(last == 6499);
	CHECK(transport.position() == 6500);
	CHECK(transport.sync());
	CHECK(!transport.playing());
	CHECK(!transport.recording());

	// In a cycle the locators still loop, and each lap records between the punch positions.
	TransportSettings cycling;
	cycling.left = 1000;
	cycling.right = 2000;
	cycling.cycle = true;
	cycling.lockPunchToLocators = false;
	cycling.punchInPosition = 1300;
	cycling.punchOutPosition = 1700;
	cycling.punchIn = true;
	cycling.punchOut = true;
	cycling.stopAfterPunchOut = true;
	Transport loop;
	REQUIRE(loop.set(cycling));
	REQUIRE(loop.locate(500));
	REQUIRE(loop.play());
	std::vector<Samples> expected;
	const std::vector<Samples> played = model(cycling, 500, 3000);
	for (size_t i = 0; i < 3000; ++i)
		if (played[i] >= 1300 && played[i] < 1700)
			expected.push_back(played[i]);
	CHECK(recordedPositions(loop, 3000, blockSize) == expected);
	CHECK(loop.advance(blockSize).playing);
}

TEST_CASE("a record while playing in a cycle that skips the unlocked punch in starts at the left locator", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u, 257u);
	TransportSettings settings = cycle(3000, 1000); // playback jumps from 1000 to 3000
	settings.punchIn = true;
	settings.lockPunchToLocators = false;
	settings.punchInPosition = 2000;
	Transport transport;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(500));
	REQUIRE(transport.play());
	REQUIRE(transport.record(true));
	CHECK(recordedPositions(transport, 1000, blockSize) == range(3000, 3500));
}

TEST_CASE("a locate while recording waits for the unlocked punch point", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u, 257u);
	Transport transport;
	TransportSettings settings;
	settings.left = 5000;
	settings.right = 9000;
	settings.lockPunchToLocators = false;
	settings.punchInPosition = 2500;
	settings.punchOutPosition = 6000;
	settings.punchIn = true;
	settings.punchOut = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(1000));
	REQUIRE(transport.record(true)); // waits for the punch in position
	transport.advance(blockSize);
	REQUIRE(transport.locate(1500)); // still before it
	CHECK(recordedPositions(transport, 1500, blockSize) == range(2500, 3000));
	REQUIRE(transport.stop());
	transport.update();

	// Moving the locator leaves the punch in alone; moving the punch position takes the waiting recording with it.
	REQUIRE(transport.locate(1000));
	REQUIRE(transport.record(true));
	transport.advance(blockSize);
	settings.left = 6000;
	REQUIRE(transport.set(settings));
	CHECK(recordedPositions(transport, 500, blockSize).empty());
	settings.punchInPosition = 4000;
	REQUIRE(transport.set(settings));
	CHECK(recordedPositions(transport, 5000, blockSize) == range(4000, 6000));
}

TEST_CASE("lock record ignores the automatic punch out at the unlocked punch point", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u, 257u);
	Transport transport;
	TransportSettings settings;
	settings.left = 1000;
	settings.right = 5000;
	settings.lockPunchToLocators = false;
	settings.punchInPosition = 1200;
	settings.punchOutPosition = 3000;
	settings.punchOut = true;
	settings.stopAfterPunchOut = true;
	settings.lockRecord = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(500));
	REQUIRE(transport.record(true));
	CHECK(recordedPositions(transport, 4000, blockSize) == range(500, 4500));
	CHECK(!transport.sync());
	CHECK(transport.recording());
	CHECK(transport.advance(blockSize).recording);
}

TEST_CASE("a count-in that the command thread restarts after it ended doesn't punch in", "[unit]")
{
	// The audio thread ended the count-in, but the command thread hasn't seen it yet (no update): a locate or a new
	// pre-roll sends the count-in again, which the playing transport ignores.
	Transport transport;
	TransportSettings settings;
	settings.preRoll = true;
	settings.preRollAmount = 1000;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(5000));
	graph::CountIn countIn;
	countIn.length = 600;
	REQUIRE(transport.record(true, countIn));
	CHECK(recordedPositions(transport, 800, 100).empty()); // the count-in, then the pre-roll from 4000
	CHECK(transport.countingIn());
	REQUIRE(transport.record(true, countIn));
	CHECK(recordedPositions(transport, 1000, 100) == range(5000, 5200)); // at the cursor, not in the pre-roll
	REQUIRE(transport.sync());
	CHECK(!transport.countingIn());
	CHECK(transport.recording());
}

TEST_CASE("where a recording started is known while other requests wait (#2893)", "[unit]")
{
	Transport transport;
	REQUIRE(transport.locate(5000));
	REQUIRE(transport.record(true));
	CHECK(transport.recordedFrom() == -1); // the audio thread starts it at its next block
	CHECK(recordedPositions(transport, 300, 100) == range(5000, 5300));
	CHECK(transport.recordedFrom() == 5000);
	TransportSettings settings;
	settings.metronome = true;
	REQUIRE(transport.set(settings));
	CHECK(transport.recordedFrom() == 5000);
	REQUIRE(transport.record(true)); // the recording goes on
	CHECK(transport.recordedFrom() == 5000);

	// Re-Record, and again before the audio thread has started it.
	REQUIRE(transport.stop(true));
	REQUIRE(transport.record(true, {}, 5000));
	CHECK(transport.recordedFrom() == 5000);
	CHECK(recordedPositions(transport, 200, 100) == range(5000, 5200));
	CHECK(transport.recordedFrom() == 5000);
}

TEST_CASE("a lost device ends recording, and the playback that goes on doesn't punch in again (#2952)", "[unit]")
{
	constexpr uint32_t blockSize = 64;
	Transport transport;
	TransportSettings settings = cycle(1000, 2000);
	settings.punchIn = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.record(true)); // waits for the left locator
	transport.advance(blockSize);
	REQUIRE(transport.sync() == false);
	CHECK(transport.recordWaits());
	transport.endRecording();
	CHECK(transport.sync());
	CHECK(!transport.recordWaits());
	CHECK(transport.playing());
	CHECK(recordedPositions(transport, 3000, blockSize).empty());

	// Recording again is the user's, and so is punch in switched on again.
	REQUIRE(transport.locate(1500));
	REQUIRE(transport.record(true));
	CHECK(recordedPositions(transport, 100, 100) == range(1500, 1600));
	REQUIRE(transport.sync() == false);
	transport.endRecording();
	CHECK(transport.sync());
	CHECK(!transport.recording());
	CHECK(recordedPositions(transport, 1000, blockSize).empty());
	settings.punchIn = false;
	REQUIRE(transport.set(settings));
	settings.punchIn = true;
	REQUIRE(transport.set(settings));
	CHECK(recordedPositions(transport, 600, 100) == range(1000, 1200));

	// So is playback that starts anew.
	transport.endRecording();
	REQUIRE(transport.stop());
	REQUIRE(transport.locate(900));
	REQUIRE(transport.play());
	CHECK(recordedPositions(transport, 200, 100) == range(1000, 1100));
	REQUIRE(transport.stop());

	// A count-in ends without playback.
	graph::CountIn countIn;
	countIn.length = 600;
	REQUIRE(transport.record(true, countIn));
	transport.advance(blockSize);
	transport.endRecording();
	CHECK(transport.sync());
	CHECK(!transport.countingIn());
	CHECK(!transport.playing());
	CHECK(recordedPositions(transport, 1000, blockSize).empty());
}

TEST_CASE("pre-roll starts playback before the cursor, and recording from stop at the cursor", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u, 257u);
	Transport transport;
	TransportSettings settings;
	settings.preRoll = true;
	settings.preRollAmount = 1000;
	settings.returnToStart = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(5000));
	CHECK(transport.startPosition() == 4000);
	REQUIRE(transport.record(true));
	CHECK(transport.advance(blockSize).position == 4000);
	transport.locate(5000);
	REQUIRE(transport.stop());
	transport.update();

	REQUIRE(transport.record(true));
	const std::vector<Samples> recorded = recordedPositions(transport, 2000, blockSize);
	CHECK(recorded == range(5000, 6000));
	REQUIRE(transport.stop());
	transport.update();
	CHECK(transport.position() == 5000); // returns to the cursor, not to where the pre-roll started

	// Not before the project start; without pre-roll playback starts at the cursor.
	REQUIRE(transport.locate(300));
	CHECK(transport.startPosition() == 0);
	REQUIRE(transport.play());
	CHECK(transport.advance(blockSize).position == 0);
	REQUIRE(transport.stop());
	settings.preRoll = false;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(300));
	REQUIRE(transport.play());
	CHECK(transport.advance(blockSize).position == 300);
}

TEST_CASE("stop after punch out stops playback at the right locator plus the post-roll", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u, 257u);
	const bool postRoll = GENERATE(false, true);
	Transport transport;
	TransportSettings settings;
	settings.left = 1000;
	settings.right = 2000;
	settings.punchIn = true;
	settings.punchOut = true;
	settings.stopAfterPunchOut = true;
	settings.postRoll = postRoll;
	settings.postRollAmount = 500;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.play());
	const Samples stop = postRoll ? 2500 : 2000;
	Samples last = -1; // the last frame played
	std::vector<Samples> recorded;
	for (int block = 0; block < 100; ++block)
	{
		const TransportBlock& played = transport.advance(blockSize);
		if (!played.playing)
			break;
		for (size_t s = 0; s < played.segmentCount; ++s)
		{
			const graph::TransportSegment& segment = played.segments[s];
			last = segment.position + segment.frames - 1;
			if (segment.recording)
				for (uint32_t i = 0; i < segment.frames; ++i)
					recorded.push_back(segment.position + i);
		}
	}
	CHECK(recorded == range(1000, 2000));
	CHECK(last == stop - 1); // at the exact sample (#583)
	CHECK(transport.position() == stop);
	CHECK(transport.sync());
	CHECK(!transport.playing());
	CHECK(!transport.recording());

	// Punching out by hand doesn't stop.
	REQUIRE(transport.locate(1500));
	REQUIRE(transport.record(true));
	transport.advance(blockSize);
	REQUIRE(transport.record(false));
	recordedPositions(transport, 2000, blockSize);
	CHECK(transport.playing());
}

TEST_CASE("a locate during the pre-roll moves the record start, and recording again cancels the stop", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u);
	Transport transport;
	TransportSettings settings;
	settings.preRoll = true;
	settings.preRollAmount = 1000;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(5000));
	REQUIRE(transport.record(true)); // plays from 4000, records from 5000
	transport.advance(blockSize);
	REQUIRE(transport.locate(8000)); // during the pre-roll: recording starts there
	CHECK(recordedPositions(transport, 500, blockSize) == range(8000, 8500));
	REQUIRE(transport.stop());

	// Recording again during the post-roll stops no more.
	settings.preRoll = false;
	settings.left = 1000;
	settings.right = 2000;
	settings.punchIn = true;
	settings.punchOut = true;
	settings.stopAfterPunchOut = true;
	settings.postRoll = true;
	settings.postRollAmount = 1000;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(0));
	REQUIRE(transport.play());
	recordedPositions(transport, 2200, blockSize); // punched out at 2000
	REQUIRE(transport.record(true));
	CHECK(recordedPositions(transport, 2000, blockSize).size() == 2000);
	CHECK(transport.advance(blockSize).playing);
}

TEST_CASE("a locate while recording waits for the punch in keeps waiting for it", "[unit]")
{
	const bool preRoll = GENERATE(false, true);
	Transport transport;
	TransportSettings settings;
	settings.left = 4800;
	settings.right = 9600;
	settings.punchIn = true;
	settings.preRoll = preRoll;
	settings.preRollAmount = 500;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(1000));
	REQUIRE(transport.record(true)); // waits for the left locator
	transport.advance(64);
	REQUIRE(transport.locate(2000)); // still before it
	CHECK(recordedPositions(transport, 3000, 64) == range(4800, 5000));
	REQUIRE(transport.stop());
	REQUIRE(transport.locate(1000));
	REQUIRE(transport.record(true));
	transport.advance(64);
	REQUIRE(transport.locate(6000)); // past it: recording starts there
	CHECK(recordedPositions(transport, 640, 64) == range(6000, 6640));
}

TEST_CASE("a locate past the punch in records there also after a record while playing", "[unit]")
{
	// Punch in at 48000, recording asked for while playing at 10000, then a locate to 60000 (#588).
	Transport transport;
	TransportSettings settings;
	settings.left = 48000;
	settings.right = 96000;
	settings.punchIn = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.play());
	CHECK(recordedPositions(transport, 10000, 64).empty());
	REQUIRE(transport.record(true)); // waits for the left locator
	CHECK(!transport.recording());
	REQUIRE(transport.locate(60000));
	CHECK(recordedPositions(transport, 640, 64) == range(60000, 60640));
	CHECK(transport.sync());
	CHECK(transport.recording());

	// Located back before it, it waits for it again.
	REQUIRE(transport.record(false));
	REQUIRE(transport.locate(1000));
	REQUIRE(transport.record(true));
	REQUIRE(transport.locate(2000));
	CHECK(recordedPositions(transport, 46640, 64) == range(48000, 48640));
}

TEST_CASE("external sync moving playback past the punch in records there", "[unit]")
{
	// Punch in at 48000, recording asked for while playing at 10000, then the timecode master jumps to 60000 (#197).
	Transport transport;
	TransportSettings settings;
	settings.left = 48000;
	settings.right = 96000;
	settings.punchIn = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.play());
	CHECK(recordedPositions(transport, 10000, 64).empty());
	REQUIRE(transport.record(true)); // waits for the left locator
	transport.advance(64);
	transport.chase(60000);
	CHECK(recordedPositions(transport, 640, 64) == range(60000, 60640));
}

TEST_CASE("a recording that waits for the punch in follows the left locator", "[unit]")
{
	// Punch in at 48000, recording asked for from stop or while playing at 10000, then the left locator moves to
	// 60000: the punch in records from there, not from where it was (#588, the reference manual, p. 337).
	const bool playing = GENERATE(false, true);
	INFO((playing ? "while playing" : "from stop"));
	Transport transport;
	TransportSettings settings;
	settings.left = 48000;
	settings.right = 96000;
	settings.punchIn = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(10000));
	if (playing)
		REQUIRE(transport.play());
	REQUIRE(transport.record(true)); // waits for the left locator
	transport.advance(64);
	settings.left = 60000;
	REQUIRE(transport.set(settings));
	CHECK(recordedPositions(transport, 50640 - 64, 64) == range(60000, 60640));
}

TEST_CASE("recording from stop in a cycle with punch in starts at the punch in if the cycle never reaches the cursor",
	"[unit]")
{
	TransportSettings settings = cycle(1000, 2000);
	settings.punchIn = true;
	settings.preRoll = true;
	settings.preRollAmount = 1500;
	Transport transport;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(2200)); // the pre-roll starts at 700, before the cycle
	REQUIRE(transport.record(true));
	CHECK(!transport.recording());
	const std::vector<Samples> recorded = recordedPositions(transport, 1000, 64);
	REQUIRE(!recorded.empty());
	CHECK(recorded.front() == 1000);
	CHECK(transport.sync()); // the punch in, which the command thread takes over
	CHECK(transport.recording());
}

TEST_CASE("recording from stop in a cycle starts where the pre-roll starts if the cycle never reaches it", "[unit]")
{
	TransportSettings settings = cycle(1000, 2000);
	settings.preRoll = true;
	settings.preRollAmount = 500;
	Transport transport;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(2200)); // the pre-roll starts at 1700, in the cycle, which jumps back at 2000
	REQUIRE(transport.record(true));
	CHECK(transport.recording()); // the command thread expects what the audio thread does
	const std::vector<Samples> recorded = recordedPositions(transport, 1000, 64);
	REQUIRE(!recorded.empty());
	CHECK(recorded.front() == 1700);
	CHECK(!transport.sync());
}

TEST_CASE("the reply to recording from stop is exact where the pre-roll can't roll back", "[unit]")
{
	Transport transport;
	TransportSettings settings;
	settings.preRoll = true;
	settings.preRollAmount = 1000;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.record(true)); // at 0: nothing to roll back
	CHECK(transport.recording());
	transport.update();
	CHECK(!transport.sync());
	CHECK(transport.recording());
}

TEST_CASE("recording from stop in a skipped range with a pre-roll starts at the left locator", "[unit]")
{
	TransportSettings settings = cycle(2000, 1000); // skips from 1000 to 2000
	settings.preRoll = true;
	settings.preRollAmount = 1000;
	Transport transport;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(1500)); // the pre-roll starts at 500 and jumps over 1500
	REQUIRE(transport.record(true));
	CHECK(!transport.recording());
	const std::vector<Samples> recorded = recordedPositions(transport, 1000, 64);
	REQUIRE(!recorded.empty());
	CHECK(recorded.front() == 2000);
	CHECK(transport.sync());
	CHECK(transport.recording());
}

TEST_CASE("recording started by hand during the pre-roll doesn't start again later", "[unit]")
{
	TransportSettings settings = cycle(1000, 2000);
	settings.punchOut = true;
	settings.preRoll = true;
	settings.preRollAmount = 500;
	Transport transport;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(1200));
	REQUIRE(transport.record(true)); // plays from 700, waits for 1200
	transport.advance(64);
	REQUIRE(transport.record(true)); // records now, from 764
	// Punches out at 2000; the laps after it don't record, also not at the old record start.
	CHECK(recordedPositions(transport, 3000, 64) == range(764, 2000));
}

TEST_CASE("the transport clamps positions and locators to the largest position", "[unit]")
{
	Transport transport;
	TransportSettings settings;
	settings.left = -5;
	settings.right = g_maxPosition + 100;
	REQUIRE(transport.set(settings));
	CHECK(transport.settings().left == 0);
	CHECK(transport.settings().right == g_maxPosition);
	REQUIRE(transport.locate(g_maxPosition + 1));
	CHECK(transport.position() == g_maxPosition);
}

TEST_CASE("the command thread takes over what the audio thread changed only once no request waits", "[unit]")
{
	Transport transport;
	TransportSettings settings;
	settings.left = 100;
	settings.right = 1000;
	settings.punchIn = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.play());
	transport.advance(200);
	REQUIRE(transport.stop()); // waiting: the punch in is old news
	CHECK(!transport.sync());
	CHECK(!transport.playing());
	transport.advance(64);
	CHECK(!transport.sync()); // the audio thread stopped as asked
	CHECK(!transport.recording());
	const uint64_t changes = transport.changes();
	REQUIRE(transport.play());
	transport.advance(64);
	CHECK(transport.changes() != changes); // the cue thread sees that something happened
}

TEST_CASE("the position probe outputs each frame's project position, sample-exact across cycle jumps", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u, 257u);
	graph::GraphDesc desc;
	desc.nodes.push_back(
		{graph::NodeKind::Builtin, 0, ChannelFormat::Mono, processors::createBuiltin("positionProbe")});
	const graph::CompiledGraph compiled(desc, 48000.0, blockSize);

	const TransportSettings settings = cycle(2000, 2345);
	Transport transport;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(1900));

	std::vector<float> rendered;
	const auto render = [&](size_t frames)
	{
		for (size_t done = 0; done < frames; done += blockSize)
		{
			const auto block = static_cast<uint32_t>(std::min<size_t>(blockSize, frames - done));
			compiled.process(block, transport.advance(block));
			const float* samples = compiled.audio(0)[0];
			rendered.insert(rendered.end(), samples, samples + block);
		}
	};
	render(300); // stopped
	REQUIRE(transport.play());
	render(3000);

	std::vector<float> expected(300, -1.0f);
	const std::vector<Samples> playing = model(settings, 1900, 3000);
	for (size_t i = 0; i < 3000; ++i)
		expected.push_back(static_cast<float>(playing[i]));
	CHECK(rendered == expected);
}

TEST_CASE("transport commands play, stop, locate and set the locators", "[integration]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);

	Json state = run(client, "transport.get");
	CHECK(state ==
		Json{{"playing", false}, {"recording", false}, {"countingIn", false}, {"position", 0}, {"start", 0},
			{"left", 0}, {"right", 0}, {"cycle", false}, {"startMode", "cursor"}, {"returnToStart", false},
			{"punchIn", false}, {"punchOut", false}, {"lockPunchToLocators", true}, {"punchInPosition", 0},
			{"punchOutPosition", 0}, {"preRoll", false}, {"preRollAmount", 0}, {"postRoll", false},
			{"postRollAmount", 0}, {"metronome", false}, {"videoFollowsEditing", false},
			{"audioRecordMode", "keepHistory"}, {"midiRecordMode", "newParts"}, {"midiCycleRecordMode", "mix"},
			{"recordMode", "punchInOut"}, {"recordStart", "cursor"}, {"lockRecord", false}, {"recordWaiting", false},
			{"laps", 0}, {"locates", 0}, {"arrangerJumps", 0}, {"arrangerJumpFrom", -1},
			{"arranger", {{"step", -1}, {"repeat", 0}, {"event", 0}}}});

	state = run(client, "transport.set", {{"left", 48000}, {"right", 96000}, {"cycle", true}});
	CHECK(state.at("left") == 48000);
	CHECK(state.at("right") == 96000);
	CHECK(state.at("cycle") == true);
	state = run(client, "transport.set", {{"returnToStart", true}}); // the rest stays
	CHECK(state.at("left") == 48000);
	CHECK(state.at("returnToStart") == true);

	CHECK(run(client, "transport.locate", {{"position", 70000}}).at("position") == 70000);
	CHECK(run(client, "transport.locate", {{"target", "rightLocator"}}).at("position") == 96000);
	CHECK(run(client, "transport.locate", {{"target", "leftLocator"}}).at("position") == 48000);
	CHECK(run(client, "transport.locate", {{"target", "projectStart"}}).at("position") == 0);
	CHECK(run(client, "transport.locate", {{"target", "projectEnd"}}).at("position") == 0); // an empty project

	run(client, "transport.locate", {{"position", 1000}});
	state = run(client, "transport.set", {{"left", "cursor"}});
	CHECK(state.at("left") == 1000);
	state = run(client, "transport.exchangeLocators");
	CHECK(state.at("left") == 96000);
	CHECK(state.at("right") == 1000);

	CHECK(run(client, "transport.play").at("playing") == true);
	// Where playback started stays after it stops, until it starts again (tempo.tap).
	CHECK(run(client, "transport.get").at("start") == 1000);
	CHECK(run(client, "transport.toggle").at("playing") == false);
	CHECK(run(client, "transport.get").at("start") == 1000);
	CHECK(run(client, "transport.toggle").at("playing") == true);
	CHECK(run(client, "transport.stop").at("playing") == false);

	std::vector<std::string> names;
	while (const auto message = listener.poll())
		if (const auto* event = std::get_if<Event>(&*message))
			names.push_back(event->name);
	names.erase(std::remove(names.begin(), names.end(), "settings.changed"), names.end()); // of returnToStart
	CHECK(names.size() == 14);
	CHECK(std::all_of(names.begin(), names.end(), [](const std::string& name) { return name == "transport.changed"; }));

	CHECK_THAT(reject(client, "transport.locate", {{"position", -1}}), ContainsSubstring("position"));
	CHECK_THAT(reject(client, "transport.locate"), ContainsSubstring("position, by or target"));
	CHECK_THAT(reject(client, "transport.locate", {{"target", "nowhere"}}), ContainsSubstring("target"));
	CHECK_THAT(reject(client, "transport.set", {{"right", -5}}), ContainsSubstring("right"));
	CHECK_THAT(reject(client, "transport.set", {{"left", g_maxPosition + 1}}), ContainsSubstring("left"));
	CHECK_THAT(reject(client, "transport.locate", {{"position", g_maxPosition + 1}}), ContainsSubstring("position"));
	CHECK(run(client, "transport.locate", {{"by", 1e300}}).at("position") == g_maxPosition); // not past the end
	CHECK(run(client, "transport.locate", {{"position", g_maxPosition}}).at("position") == g_maxPosition);
	// by from the maximum, and huge amounts both ways, as MCP and Lua may send them (#457).
	CHECK(run(client, "transport.locate", {{"by", 1.0}}).at("position") == g_maxPosition);
	CHECK(run(client, "transport.locate", {{"by", 1e15}}).at("position") == g_maxPosition);
	CHECK(run(client, "transport.locate", {{"by", -1.0}}).at("position") == g_maxPosition - 48000);
	CHECK(run(client, "transport.locate", {{"by", -1e15}}).at("position") == 0);
	CHECK(run(client, "transport.locate", {{"by", -1e300}}).at("position") == 0);           // from the start: stays
	CHECK(run(client, "transport.locate", {{"by", 1e15}}).at("position") == g_maxPosition); // from the start
	CHECK(run(client, "transport.locate", {{"by", -1e300}}).at("position") == 0);           // from the end
	CHECK_THAT(reject(client, "transport.locate", {{"by", "far"}}), ContainsSubstring("by"));
	run(client, "transport.locate", {{"position", 0}});
	CHECK_THAT(reject(client, "transport.set", {{"left", "somewhere"}}), ContainsSubstring("left"));
	CHECK_THAT(reject(client, "transport.set", {{"startMode", "selection"}}), ContainsSubstring("startMode"));
	CHECK_THAT(reject(client, "transport.set", {{"preRollAmount", -1}}), ContainsSubstring("preRollAmount"));
	CHECK_THAT(reject(client, "transport.set", {{"postRollAmount", -1}}), ContainsSubstring("postRollAmount"));
}

TEST_CASE("transport.set and transport.get expose the punch points and their lock", "[integration]")
{
	Engine engine;
	Client client(engine);
	Json state = run(client, "transport.set", {{"left", 1000}, {"right", 3000}});
	CHECK(state.at("lockPunchToLocators") == true);
	CHECK(state.at("punchInPosition") == 1000); // locked to the locators by default
	CHECK(state.at("punchOutPosition") == 3000);
	state = run(client, "transport.set", {{"left", 1400}});
	CHECK(state.at("punchInPosition") == 1400);

	// Unlocked: moving the locators leaves the punch positions alone, and setting them moves only the punch points.
	state = run(client, "transport.set", {{"lockPunchToLocators", false}});
	CHECK(state.at("lockPunchToLocators") == false);
	CHECK(state.at("punchInPosition") == 1400);
	CHECK(state.at("punchOutPosition") == 3000);
	state = run(client, "transport.set", {{"left", 2000}, {"right", 4000}});
	CHECK(state.at("punchInPosition") == 1400);
	CHECK(state.at("punchOutPosition") == 3000);
	state = run(client, "transport.set", {{"punchInPosition", 1600}, {"punchOutPosition", 2800}});
	CHECK(state.at("left") == 2000);
	CHECK(state.at("right") == 4000);
	CHECK(state.at("punchInPosition") == 1600);
	CHECK(state.at("punchOutPosition") == 2800);
	run(client, "transport.locate", {{"position", 900}});
	state = run(client, "transport.set", {{"punchInPosition", "cursor"}});
	CHECK(state.at("punchInPosition") == 900);
	CHECK(state.at("punchOutPosition") == 2800);

	state = run(client, "transport.set", {{"lockPunchToLocators", true}});
	CHECK(state.at("punchInPosition") == 2000);
	CHECK(state.at("punchOutPosition") == 4000);
	state = run(client, "transport.set", {{"punchInPosition", 100}, {"punchOutPosition", 200}}); // ignored
	CHECK(state.at("punchInPosition") == 2000);
	CHECK(state.at("punchOutPosition") == 4000);
	state = run(client, "transport.toggle", {{"setting", "lockPunchToLocators"}});
	CHECK(state.at("lockPunchToLocators") == false);
	CHECK(state.at("punchInPosition") == 2000);

	CHECK_THAT(reject(client, "transport.set", {{"punchInPosition", -1}}), ContainsSubstring("punchInPosition"));
	CHECK_THAT(reject(client, "transport.set", {{"punchOutPosition", g_maxPosition + 1}}),
		ContainsSubstring("punchOutPosition"));
	CHECK_THAT(
		reject(client, "transport.set", {{"punchInPosition", "somewhere"}}), ContainsSubstring("punchInPosition"));
	CHECK_THAT(
		reject(client, "transport.set", {{"lockPunchToLocators", "yes"}}), ContainsSubstring("lockPunchToLocators"));
}

TEST_CASE("the transport's position and amount schemas give their bounds", "[unit]")
{
	// For MCP clients and Lua, and the same bound as the handlers' (#592).
	const Engine engine;
	int found = 0;
	for (const CommandInfo& info : engine.commands())
		for (const auto& [command, property] : {std::pair{"transport.locate", "position"},
				 std::pair{"transport.set", "left"}, std::pair{"transport.set", "right"},
				 std::pair{"transport.set", "punchInPosition"}, std::pair{"transport.set", "punchOutPosition"}})
			if (info.name == command)
			{
				INFO(command << " " << property);
				const Json& schema = info.parameters.at("properties").at(property);
				CHECK(schema.at("minimum") == 0);
				CHECK(schema.at("maximum") == g_maxPosition);
				++found;
			}
	CHECK(found == 5);

	// The pre-roll and post-roll amounts: up to an hour at 768 kHz (#583).
	for (const CommandInfo& info : engine.commands())
		if (info.name == "transport.set")
			for (const char* property : {"preRollAmount", "postRollAmount"})
			{
				INFO(property);
				const Json& schema = info.parameters.at("properties").at(property);
				CHECK(schema.at("minimum") == 0);
				CHECK(schema.at("maximum") == Samples{3600} * 768000);
				++found;
			}
	CHECK(found == 7);
}

TEST_CASE("record starts playback and recording, punches in and out, and stop ends both", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "transport.set", {{"left", 48000}, {"startMode", "cycleStart"}});

	Json state = run(client, "transport.record");
	CHECK(state.at("playing") == true);
	CHECK(state.at("recording") == true);
	CHECK(state.at("position") == 48000);                         // from where playback starts
	state = run(client, "transport.record", {{"record", false}}); // punch out: playback goes on
	CHECK(state.at("playing") == true);
	CHECK(state.at("recording") == false);
	CHECK(run(client, "transport.record").at("recording") == true); // punch in while playing
	CHECK(run(client, "transport.get").at("recording") == true);
	state = run(client, "transport.stop");
	CHECK(state.at("playing") == false);
	CHECK(state.at("recording") == false);

	CHECK(run(client, "transport.record", {{"record", false}}).at("playing") == false); // stopped: nothing to end
	run(client, "transport.record");
	state = run(client, "transport.toggle");
	CHECK(state.at("playing") == false);
	CHECK(state.at("recording") == false);
}

TEST_CASE("lock record keeps a recording from stopping or punching out unless the stop is confirmed", "[integration]")
{
	Engine engine;
	Client client(engine);
	CHECK(run(client, "transport.set", {{"lockRecord", true}}).at("lockRecord") == true);

	// Playback that doesn't record stops as usual.
	run(client, "transport.play");
	CHECK(run(client, "transport.toggle").at("playing") == false);

	run(client, "transport.record");
	CHECK_THAT(reject(client, "transport.stop"), ContainsSubstring("locked"));
	CHECK_THAT(reject(client, "transport.toggle"), ContainsSubstring("locked"));
	CHECK_THAT(reject(client, "transport.toggle", {{"setting", "record"}}), ContainsSubstring("locked"));
	CHECK_THAT(reject(client, "transport.record", {{"record", false}}), ContainsSubstring("locked"));
	Json state = run(client, "transport.get");
	CHECK(state.at("playing") == true);
	CHECK(state.at("recording") == true);
	CHECK(run(client, "transport.toggle", {{"setting", "cycle"}}).at("recording") == true); // other switches work
	// The reasons say what was refused, so the UI can ask to confirm just that (#645).
	CHECK_THAT(reject(client, "transport.stop"), ContainsSubstring("stop it"));
	CHECK_THAT(reject(client, "transport.toggle", {{"setting", "record"}}), ContainsSubstring("punch out"));

	// A confirmed punch out ends the recording, and playback goes on (#645).
	state = run(client, "transport.record", {{"record", false}, {"confirmed", true}});
	CHECK(state.at("playing") == true);
	CHECK(state.at("recording") == false);
	run(client, "transport.record");
	state = run(client, "transport.toggle", {{"setting", "record"}, {"confirmed", true}});
	CHECK(state.at("playing") == true);
	CHECK(state.at("recording") == false);
	run(client, "transport.record");

	// A confirmed stop ends it; the lock stays for the next recording.
	state = run(client, "transport.stop", {{"confirmed", true}});
	CHECK(state.at("playing") == false);
	CHECK(state.at("recording") == false);
	CHECK(state.at("lockRecord") == true);

	// Unlocked, a recording stops as usual.
	run(client, "transport.record");
	run(client, "transport.set", {{"lockRecord", false}});
	CHECK(run(client, "transport.stop").at("playing") == false);
}

TEST_CASE("lock record refuses a stop just after the audio thread punched in on its own (#645)", "[integration]")
{
	// The cue thread, held, doesn't have the command thread take the punch in over: the stop sees only what the audio
	// thread did.
	Engine engine;
	Client client(engine);
	constexpr Samples block = 64;
	constexpr Samples left = 4800;
	run(client, "audio.setDevice", {{"blockSize", block}});
	run(client, "transport.set", {{"left", left}, {"right", 960000}, {"punchIn", true}, {"lockRecord", true}});
	gnubase::test::HeldCueThread held(engine);
	run(client, "audio.start");
	REQUIRE(held.waitUntilHeld());
	run(client, "transport.play");
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (run(client, "transport.get").at("position").get<Samples>() < left + (2 * block) &&
		std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	REQUIRE(std::chrono::steady_clock::now() < deadline);
	CHECK(run(client, "transport.get").at("recording") == false); // not taken over yet
	CHECK_THAT(reject(client, "transport.stop"), ContainsSubstring("locked"));
	CHECK_THAT(reject(client, "transport.toggle"), ContainsSubstring("locked"));
	CHECK(held.release());
	run(client, "transport.stop", {{"confirmed", true}});
	run(client, "audio.stop");
}

TEST_CASE("transport commands set the pre-roll and post-roll", "[integration]")
{
	Engine engine;
	Client client(engine);
	Json state = run(client, "transport.set",
		{{"preRoll", true}, {"preRollAmount", 4800}, {"postRoll", true}, {"postRollAmount", 9600}});
	CHECK(state.at("preRoll") == true);
	CHECK(state.at("preRollAmount") == 4800);
	CHECK(state.at("postRoll") == true);
	CHECK(state.at("postRollAmount") == 9600);
	CHECK(run(client, "transport.set", {{"postRoll", false}}).at("postRollAmount") == 9600); // the rest stays
	CHECK_THAT(reject(client, "transport.set", {{"preRollAmount", (3600LL * 768000) + 1}}),
		ContainsSubstring("preRollAmount"));
	CHECK(run(client, "transport.set", {{"postRollAmount", 3600LL * 768000}}).at("postRollAmount") == 3600LL * 768000);
	run(client, "transport.set", {{"postRollAmount", 9600}});

	// Playback rolls back from the cursor; recording with punch in before the left locator waits for it.
	run(client, "transport.set", {{"left", 48000}, {"right", 96000}, {"punchIn", true}});
	run(client, "transport.locate", {{"position", 10000}});
	state = run(client, "transport.record");
	CHECK(state.at("playing") == true);
	CHECK(state.at("recording") == false);
	CHECK(state.at("position") == 5200);
	run(client, "transport.stop");
	run(client, "transport.locate", {{"position", 60000}});
	CHECK(run(client, "transport.record").at("recording") == false); // after the punch in position: the pre-roll first
	run(client, "transport.stop");
	run(client, "transport.set", {{"preRoll", false}});
	CHECK(run(client, "transport.record").at("recording") == true); // from the cursor, after the punch in position
}

TEST_CASE("the transport announces punching in and out and stopping after the post-roll", "[integration]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	run(client, "settings.set", {{"key", "audio.stopAfterPunchOut"}, {"value", true}});
	run(client, "transport.set",
		{{"left", 1000}, {"right", 2000}, {"punchIn", true}, {"punchOut", true}, {"postRoll", true},
			{"postRollAmount", 500}});
	run(client, "transport.play");
	const auto states = [&listener]
	{
		std::vector<std::pair<bool, bool>> result; // playing, recording
		while (const auto message = listener.poll())
			if (const auto* event = std::get_if<Event>(&*message);
				event != nullptr && event->name == "transport.changed")
				result.emplace_back(event->data.at("playing").get<bool>(), event->data.at("recording").get<bool>());
		return result;
	};
	states(); // what the commands announced
	run(client, "audio.render", {{"frames", 1500}});
	CHECK(run(client, "transport.get").at("recording") == true);
	run(client, "audio.render", {{"frames", 900}});
	CHECK(run(client, "transport.get").at("recording") == false);
	CHECK(run(client, "transport.get").at("playing") == true); // the post-roll
	run(client, "audio.render", {{"frames", 128}});
	const Json state = run(client, "transport.get");
	CHECK(state.at("playing") == false);
	CHECK(state.at("position") == 2500);
	const std::vector<std::pair<bool, bool>> announced = states();
	REQUIRE(!announced.empty());
	CHECK(std::find(announced.begin(), announced.end(), std::pair{true, true}) != announced.end());
	CHECK(announced.back() == std::pair{false, false});
}

TEST_CASE("while the device runs, the engine announces punching in and stopping after the punch out", "[integration]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}}); // a block every 1.3 ms
	run(client, "settings.set", {{"key", "audio.stopAfterPunchOut"}, {"value", true}});
	run(client, "transport.set",
		{{"left", 24000}, {"right", 48000}, {"punchIn", true}, {"punchOut", true}, {"postRoll", true},
			{"postRollAmount", 24000}});
	run(client, "audio.start");
	run(client, "transport.play");
	// Waits up to 10 s for a transport.changed that matches; keeps the requests of all it sees.
	std::set<RequestId> announced;
	const auto waitFor = [&listener, &announced](bool playing, bool recording)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < deadline)
		{
			const std::optional<Message> message = listener.wait(std::chrono::milliseconds(50));
			const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
			if (event == nullptr || event->name != "transport.changed")
				continue;
			announced.insert(event->request);
			if (event->data.at("playing") == playing && event->data.at("recording") == recording)
				return true;
		}
		return false;
	};
	CHECK(waitFor(true, true));   // the punch in at 0.5 s
	CHECK(waitFor(true, false));  // the punch out at 1 s
	CHECK(waitFor(false, false)); // the stop after the post-roll at 1.5 s
	const Json state = run(client, "transport.get");
	CHECK(state.at("playing") == false);
	CHECK(state.at("position") == 72000);
	run(client, "audio.stop");

	// The engine's runs of transport.update that changed nothing stay out of the command log.
	int updates = 0;
	const Json log = run(client, "engine.commandLog").at("commands");
	for (const Json& entry : log)
		if (entry.at("command") == "transport.update")
		{
			++updates;
			CHECK(announced.count(entry.at("request").get<RequestId>()) == 1);
		}
	CHECK(updates == 3);
}

TEST_CASE("a punch in that the audio thread plays before the cue thread first runs is announced", "[integration]")
{
	// The cue thread, held back when it starts, reads the transport's changes only once the audio thread has punched
	// in: it must count from the changes before the device started, not from what it finds (#1886, #1889).
	Engine engine;
	Client client(engine);
	Client listener(engine);
	constexpr Samples block = 64;
	constexpr Samples left = 4800;
	run(client, "audio.setDevice", {{"blockSize", block}});
	run(client, "transport.set", {{"left", left}, {"right", 96000}, {"punchIn", true}});
	gnubase::test::HeldCueThread held(engine);
	run(client, "audio.start");
	REQUIRE(held.waitUntilHeld());
	run(client, "transport.play");
	// The block after the one that punched in has moved the cursor past this: the audio thread publishes the cursor
	// before its state in each block (Transport::advance), so the punch in has been published too.
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (run(client, "transport.get").at("position").get<Samples>() < left + (2 * block) &&
		std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	REQUIRE(std::chrono::steady_clock::now() < deadline);
	// Nothing has taken the punch in over yet, and the cue thread was held until the audio thread had made it.
	CHECK(run(client, "transport.get").at("recording") == false);
	CHECK(held.release());
	bool announced = false;
	const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (!announced && std::chrono::steady_clock::now() < until)
	{
		const std::optional<Message> message = listener.wait(std::chrono::milliseconds(50));
		const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
		announced = event != nullptr && event->name == "transport.changed" && event->data.at("playing") == true &&
			event->data.at("recording") == true;
	}
	CHECK(announced);
	CHECK(run(client, "transport.get").at("recording") == true);
	run(client, "audio.stop");
}

TEST_CASE("audio.stop takes over and announces a punch in the cue thread never got to (#583)", "[integration]")
{
	// Held until its hold lapses, which is after audio.stop has ended it, the cue thread never syncs the punch in.
	Engine engine;
	Client client(engine);
	Client listener(engine);
	constexpr Samples block = 64;
	constexpr Samples left = 4800;
	run(client, "audio.setDevice", {{"blockSize", block}});
	run(client, "transport.set", {{"left", left}, {"right", 960000}, {"punchIn", true}});
	gnubase::test::HeldCueThread held(engine, std::chrono::seconds(2));
	run(client, "audio.start");
	REQUIRE(held.waitUntilHeld());
	run(client, "transport.play");
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (run(client, "transport.get").at("position").get<Samples>() < left + (2 * block) &&
		std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	REQUIRE(std::chrono::steady_clock::now() < deadline);
	while (listener.poll())
	{
	}
	run(client, "audio.stop");
	CHECK(run(client, "transport.get").at("recording") == true);
	bool announced = false;
	while (const auto message = listener.poll())
		if (const auto* event = std::get_if<Event>(&*message); event != nullptr && event->name == "transport.changed")
			announced = announced || event->data.at("recording") == true;
	CHECK(announced);
}

TEST_CASE("a held cue thread is the first device start's, held once, and goes on after its hold", "[integration]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	run(client, "transport.set", {{"left", 4800}, {"right", 96000}, {"punchIn", true}});
	// Whether a cue thread runs: it announces the punch in at the left locator, 0.1 s in, as the audio thread plays it.
	const auto cueThreadRuns = [&client, &listener]
	{
		run(client, "transport.locate", {{"position", 0}});
		run(client, "transport.play");
		bool announced = false;
		const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (!announced && std::chrono::steady_clock::now() < until)
		{
			const std::optional<Message> message = listener.wait(std::chrono::milliseconds(50));
			const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
			announced = event != nullptr && event->name == "transport.changed" && event->data.at("recording") == true;
		}
		run(client, "transport.stop");
		return announced;
	};
	SECTION("only the first start's thread is held")
	{
		gnubase::test::HeldCueThread held(engine);
		// One per engine at a time: a second one is refused and leaves the first one's hook in place.
		CHECK_THROWS_AS(gnubase::test::HeldCueThread(engine), std::logic_error);
		run(client, "audio.start");
		REQUIRE(held.waitUntilHeld());
		CHECK(held.release());
		CHECK(cueThreadRuns());
		run(client, "audio.stop");
		run(client, "audio.start");
		CHECK(cueThreadRuns());
		run(client, "audio.stop");
		CHECK(!held.release()); // released already
	}
	SECTION("released before the device starts, it holds nothing")
	{
		gnubase::test::HeldCueThread held(engine);
		CHECK(!held.release());
		run(client, "audio.start");
		CHECK(cueThreadRuns());
		run(client, "audio.stop");
		CHECK(!held.waitUntilHeld(std::chrono::milliseconds(0)));
	}
	SECTION("a hold lapses")
	{
		gnubase::test::HeldCueThread held(engine, std::chrono::milliseconds(100));
		run(client, "audio.start");
		run(client, "audio.stop"); // waits for the cue thread, which goes on once its hold lapsed
		CHECK(!held.waitUntilHeld(std::chrono::milliseconds(0)));
		CHECK(!held.release());
	}
	// Once it went, another one may hold the engine's cue thread.
	gnubase::test::HeldCueThread next(engine);
	run(client, "audio.start");
	CHECK(next.waitUntilHeld());
	CHECK(next.release());
	run(client, "audio.stop");
}

TEST_CASE("toggle switches cycle, punch in and out, the metronome and recording", "[integration]")
{
	Engine engine;
	Client client(engine);
	for (const char* setting : {"cycle", "punchIn", "punchOut", "preRoll", "postRoll", "metronome"})
	{
		INFO(setting);
		CHECK(run(client, "transport.toggle", {{"setting", setting}}).at(setting) == true);
		CHECK(run(client, "transport.get").at(setting) == true);
		CHECK(run(client, "transport.set", {{setting, false}}).at(setting) == false);
		CHECK(run(client, "transport.toggle", {{"setting", setting}}).at(setting) == true);
		CHECK(run(client, "transport.toggle", {{"setting", setting}}).at(setting) == false);
	}
	CHECK(run(client, "transport.get").at("playing") == false); // none of them plays

	// Recording: on starts playback as transport.record does, off punches out and playback goes on.
	Json state = run(client, "transport.toggle", {{"setting", "record"}});
	CHECK(state.at("playing") == true);
	CHECK(state.at("recording") == true);
	state = run(client, "transport.toggle", {{"setting", "record"}});
	CHECK(state.at("playing") == true);
	CHECK(state.at("recording") == false);
	run(client, "transport.stop");
	CHECK_THAT(reject(client, "transport.toggle", {{"setting", "tempo"}}), ContainsSubstring("setting"));
}

TEST_CASE("toggling record during the pre-roll cancels the recording that waits (#583)", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	run(client, "transport.set", {{"preRoll", true}, {"preRollAmount", 4800}});
	run(client, "transport.locate", {{"position", 10000}});
	CHECK(run(client, "transport.record").at("recording") == false); // the pre-roll first
	run(client, "audio.render", {{"frames", 640}});
	Json state = run(client, "transport.toggle", {{"setting", "record"}});
	CHECK(state.at("playing") == true);
	CHECK(state.at("recording") == false);
	run(client, "audio.render", {{"frames", 9600}}); // past where recording would have started
	state = run(client, "transport.get");
	CHECK(state.at("playing") == true);
	CHECK(state.at("recording") == false);

	// Toggled again, it records at once, as while playing.
	CHECK(run(client, "transport.toggle", {{"setting", "record"}}).at("recording") == true);
	run(client, "transport.stop");

	// With punchIn on, the toggle cancels the waiting start, but playback still punches in at the left locator.
	run(client, "transport.set", {{"left", 10000}, {"right", 20000}, {"punchIn", true}});
	run(client, "transport.locate", {{"position", 10000}});
	CHECK(run(client, "transport.record").at("recording") == false); // pre-roll from 5200
	run(client, "audio.render", {{"frames", 640}});
	CHECK(run(client, "transport.toggle", {{"setting", "record"}}).at("recording") == false);
	run(client, "audio.render", {{"frames", 4160}}); // up to the left locator
	CHECK(run(client, "transport.get").at("recording") == false);
	run(client, "audio.render", {{"frames", 64}});
	state = run(client, "transport.get");
	CHECK(state.at("playing") == true);
	CHECK(state.at("recording") == true);
}

TEST_CASE("the transport reports a recording that waits for the pre-roll or the punch in (#2039)", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	CHECK(run(client, "transport.get").at("recordWaiting") == false);

	// From stop with the pre-roll on, until the pre-roll has played; the record toggle cancels the wait.
	run(client, "transport.set", {{"preRoll", true}, {"preRollAmount", 4800}});
	run(client, "transport.locate", {{"position", 10000}});
	Json state = run(client, "transport.record");
	CHECK(state.at("recording") == false);
	CHECK(state.at("recordWaiting") == true);
	run(client, "audio.render", {{"frames", 640}});
	CHECK(run(client, "transport.get").at("recordWaiting") == true);
	state = run(client, "transport.toggle", {{"setting", "record"}});
	CHECK(state.at("recordWaiting") == false);
	CHECK(state.at("playing") == true);
	run(client, "transport.stop");

	// Recorded again, it waits until the end of the pre-roll, then records.
	run(client, "transport.locate", {{"position", 10000}});
	CHECK(run(client, "transport.record").at("recordWaiting") == true);
	run(client, "audio.render", {{"frames", 4864}});
	state = run(client, "transport.get");
	CHECK(state.at("recording") == true);
	CHECK(state.at("recordWaiting") == false);
	CHECK(run(client, "transport.stop").at("recordWaiting") == false);

	// While playing before the left locator with punchIn on, until the punch in.
	run(client, "transport.set", {{"preRoll", false}, {"left", 10000}, {"right", 20000}, {"punchIn", true}});
	run(client, "transport.locate", {{"position", 0}});
	run(client, "transport.play");
	CHECK(run(client, "transport.record").at("recordWaiting") == true);
	run(client, "audio.render", {{"frames", 10048}});
	state = run(client, "transport.get");
	CHECK(state.at("recording") == true);
	CHECK(state.at("recordWaiting") == false);
}

TEST_CASE("locate by moves the cursor by seconds, not before the project start", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "transport.locate", {{"position", 96000}});
	CHECK(run(client, "transport.locate", {{"by", 1.0}}).at("position") == 144000); // 48 kHz
	CHECK(run(client, "transport.locate", {{"by", -0.5}}).at("position") == 120000);
	CHECK(run(client, "transport.locate", {{"by", -10.0}}).at("position") == 0);
	run(client, "project.set", {{"sampleRate", 44100.0}});
	CHECK(run(client, "transport.locate", {{"by", 2.0}}).at("position") == 88200);
}

TEST_CASE("project.set changes the project's first tempo and time signature, one undo step each", "[integration]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	run(client, "project.set", {{"tempo", 90.0}, {"signature", {{"numerator", 3}, {"denominator", 8}}}});
	Json project = run(client, "project.get");
	CHECK(project.at("tempo") == Json::array({{{"position", 0}, {"bpm", 90.0}, {"ramp", false}}}));
	CHECK(project.at("signatures") == Json::array({{{"bar", 0}, {"numerator", 3}, {"denominator", 8}}}));
	bool announced = false;
	while (const auto message = listener.poll())
		if (const auto* event = std::get_if<Event>(&*message))
			announced = announced || event->name == "project.changed";
	CHECK(announced);

	run(client, "history.undo");
	CHECK(run(client, "project.get").at("tempo").at(0).at("bpm") == 120.0);
	run(client, "history.redo");
	CHECK(run(client, "project.get").at("tempo").at(0).at("bpm") == 90.0);

	CHECK_THAT(reject(client, "project.set", {{"tempo", 0.5}}), ContainsSubstring("tempo"));
	CHECK_THAT(reject(client, "project.set", {{"tempo", 1000.0}}), ContainsSubstring("tempo"));
	CHECK_THAT(reject(client, "project.set", {{"signature", {{"numerator", 0}, {"denominator", 4}}}}),
		ContainsSubstring("signature"));
	CHECK_THAT(reject(client, "project.set", {{"signature", {{"numerator", 4}, {"denominator", 3}}}}),
		ContainsSubstring("signature"));
	CHECK(run(client, "project.get").at("signatures").at(0).at("numerator") == 3); // nothing changed
}

TEST_CASE("transport commands see a locate that the running device has not applied yet", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 8192}}); // a block every 170 ms
	run(client, "audio.start");
	CHECK(run(client, "transport.locate", {{"position", 70000}}).at("position") == 70000);
	CHECK(run(client, "transport.get").at("position") == 70000);
	CHECK(run(client, "transport.set", {{"left", "cursor"}}).at("left") == 70000);
	run(client, "transport.locate", {{"position", 1000}});
	CHECK(run(client, "transport.set", {{"right", "cursor"}}).at("right") == 1000);
	run(client, "audio.stop");
	CHECK(run(client, "transport.get").at("position") == 1000);
}

TEST_CASE("locating while the device runs and the cue thread reads the cursor", "[integration]")
{
	// The cue thread reads the cursor every 5 ms while the device runs: locating meanwhile must not race with it.
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 256}});
	run(client, "audio.start");
	for (const Samples position : {48000, 1000, 96000, 0, 12345})
	{
		run(client, "transport.locate", {{"position", position}});
		std::this_thread::sleep_for(std::chrono::milliseconds(20)); // longer than the cue interval
		CHECK(run(client, "transport.get").at("position") == position);
	}
	run(client, "transport.play");
	run(client, "transport.locate", {{"position", 500000}});
	std::this_thread::sleep_for(std::chrono::milliseconds(20));
	CHECK(run(client, "transport.get").at("position").get<Samples>() >= 500000);
	run(client, "transport.stop");
	run(client, "audio.stop");
}

TEST_CASE("go to project end locates to the end of the last event", "[integration]")
{
	Engine engine;
	Client client(engine);
	const Json track = run(client, "track.add", {{"type", "instrument"}});
	const Json part = run(client, "midiPart.add",
		{{"track", track.at("track").at("id")}, {"position", 0}, {"length", 8 * g_ticksPerQuarter}});
	run(client, "note.add",
		{{"part", part.at("part").at("id")},
			{"notes",
				{{{"position", g_ticksPerQuarter}, {"length", g_ticksPerQuarter}, {"pitch", 60}, {"velocity", 1.0}}}}});
	// At the default 120 BPM and 48 kHz a quarter note is 24000 samples; the note ends after two.
	CHECK(run(client, "transport.locate", {{"target", "projectEnd"}}).at("position") == 48000);

	// An audio event's length is in its media's frames: one second at 24 kHz is 48000 project samples.
	const Json media = run(client, "media.add",
		{{"path", "/audio/half-rate.wav"}, {"sampleRate", 24000.0}, {"channels", 1}, {"length", 24000}});
	const Json clip = run(client, "clip.add", {{"media", media.at("media").at("id")}});
	const Json audio = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	run(client, "audioEvent.add",
		{{"track", audio.at("track").at("id")}, {"clip", clip.at("clip").at("id")}, {"position", 12345}});
	CHECK(run(client, "transport.locate", {{"target", "projectEnd"}}).at("position") == 12345 + 48000);

	// One whose end in project samples is past the largest position, its media as long as media.add takes: the end
	// stops at the largest position (#596).
	const Json longest = run(client, "media.add",
		{{"path", "/audio/longest.wav"}, {"sampleRate", 24000.0}, {"channels", 1}, {"length", g_maxPosition}});
	const Json longClip = run(client, "clip.add", {{"media", longest.at("media").at("id")}});
	const Json other = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	run(client, "audioEvent.add",
		{{"track", other.at("track").at("id")}, {"clip", longClip.at("clip").at("id")}, {"position", 0}});
	CHECK(run(client, "transport.locate", {{"target", "projectEnd"}}).at("position") == g_maxPosition);

	// An event past the largest position: the cursor stops there, as do locators set to it.
	run(client, "audioEvent.add",
		{{"track", audio.at("track").at("id")}, {"clip", clip.at("clip").at("id")}, {"position", g_maxPosition}});
	CHECK(run(client, "transport.locate", {{"target", "projectEnd"}}).at("position") == g_maxPosition);
	CHECK(run(client, "transport.set", {{"right", "cursor"}}).at("right") == g_maxPosition);
}

TEST_CASE("the engine's transport plays the device's blocks sample-exactly, offline and in cycles", "[integration]")
{
	const int blockSize = GENERATE(1, 64, 100, 333);
	INFO("block size " << blockSize);
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", blockSize}, {"captureSeconds", 1}});
	run(client, "transport.set", {{"left", 1000}, {"right", 1500}, {"cycle", true}});
	run(client, "transport.locate", {{"position", 900}});
	run(client, "audio.render", {{"frames", 300}}); // stopped: the cursor stays
	CHECK(run(client, "transport.get").at("position") == 900);

	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 5000}});
	CHECK(run(client, "transport.get").at("position") == model(cycle(1000, 1500), 900, 5000).back());
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 100}});
	CHECK(run(client, "transport.get").at("position") == model(cycle(1000, 1500), 900, 5000).back());
}

TEST_CASE("selection start modes start playback at the selection or the left locator", "[integration]")
{
	Engine engine;
	Client client(engine);
	CHECK(run(client, "transport.get").at("startMode") == "cursor");

	// Start from Selection without a selection is refused and leaves the mode as it was.
	CHECK_THAT(reject(client, "transport.set", {{"startMode", "selection"}}), ContainsSubstring("startMode"));
	CHECK(run(client, "transport.get").at("startMode") == "cursor");

	// Start from Selection or Cycle Start without a selection starts at the left locator.
	run(client, "transport.set", {{"left", 12000}, {"right", 24000}, {"startMode", "selectionOrCycleStart"}});
	CHECK(run(client, "transport.get").at("startMode") == "selectionOrCycleStart");
	run(client, "transport.locate", {{"position", 6000}});
	CHECK(run(client, "transport.play").at("position") == 12000);
	run(client, "transport.stop");

	// With a selection both modes start at its start, less the pre-roll if it is on.
	CHECK(run(client, "transport.setSelection", {{"start", 48000}, {"end", 96000}, {"tracks", Json::array()}})
			  .at("start") == 48000);
	run(client, "transport.set", {{"startMode", "selection"}});
	CHECK(run(client, "transport.get").at("startMode") == "selection");
	run(client, "transport.locate", {{"position", 6000}});
	CHECK(run(client, "transport.play").at("position") == 48000);
	run(client, "transport.stop");
	run(client, "transport.set", {{"startMode", "selectionOrCycleStart"}});
	CHECK(run(client, "transport.play").at("position") == 48000);
	run(client, "transport.stop");
	run(client, "transport.set", {{"startMode", "selection"}, {"preRoll", true}, {"preRollAmount", 4800}});
	CHECK(run(client, "transport.play").at("position") == 43200);
	run(client, "transport.stop");
	run(client, "transport.set", {{"preRoll", false}});

	// With nothing selected again, Start from Selection is refused and the other mode falls back to the left locator.
	run(client, "transport.setSelection", {{"start", nullptr}, {"end", nullptr}, {"tracks", Json::array()}});
	CHECK_THAT(reject(client, "transport.set", {{"startMode", "selection"}}), ContainsSubstring("startMode"));
	CHECK(run(client, "transport.set", {{"startMode", "selectionOrCycleStart"}}).at("startMode") ==
		"selectionOrCycleStart");
	CHECK(run(client, "transport.play").at("position") == 12000);
	run(client, "transport.stop");

	// The selection must be ordered and its tracks valid.
	run(client, "transport.setSelection", {{"start", 1000}, {"end", 1000}});
	CHECK_THAT(reject(client, "transport.setSelection", {{"start", 2000}, {"end", 1000}}), ContainsSubstring("end"));
	CHECK_THAT(reject(client, "transport.setSelection", {{"start", 10}, {"end", 20}, {"tracks", {0}}}),
		ContainsSubstring("tracks"));
	CHECK_THAT(reject(client, "transport.setSelection", {{"start", 10}, {"end", nullptr}}),
		ContainsSubstring("start and end"));

	// It changes what Play Project Range plays, so it isn't a query: the command log shows which selection was set.
	const std::vector<CommandInfo> commands = engine.commands();
	CHECK(std::any_of(commands.begin(), commands.end(),
		[](const CommandInfo& info) { return info.name == "transport.setSelection" && !info.query; }));
	run(client, "transport.setSelection", {{"start", 7000}, {"end", 8000}, {"tracks", Json::array()}});
	const Json log = run(client, "engine.commandLog").at("commands");
	REQUIRE_FALSE(log.empty());
	CHECK(log.back().at("command") == "transport.setSelection");
	CHECK(log.back().at("parameters").at("start") == 7000);
}

TEST_CASE("transport.locate goes to the selection's start and end, and is refused without one", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "transport.locate", {{"position", 5000}});
	for (const char* target : {"selectionStart", "selectionEnd"})
		CHECK_THAT(reject(client, "transport.locate", {{"target", target}}), ContainsSubstring("no selection"));
	CHECK(run(client, "transport.get").at("position") == 5000);

	run(client, "transport.setSelection", {{"start", 48000}, {"end", 96000}, {"tracks", Json::array()}});
	CHECK(run(client, "transport.locate", {{"target", "selectionEnd"}}).at("position") == 96000);
	CHECK(run(client, "transport.locate", {{"target", "selectionStart"}}).at("position") == 48000);
}

TEST_CASE("transport.toggle switches Return to Start Position on Stop", "[integration]")
{
	Engine engine;
	Client client(engine);
	CHECK(run(client, "transport.toggle", {{"setting", "returnToStart"}}).at("returnToStart") == true);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	run(client, "transport.locate", {{"position", 1000}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 640}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 64}});
	CHECK(run(client, "transport.get").at("position") == 1000);
	CHECK(run(client, "transport.toggle", {{"setting", "returnToStart"}}).at("returnToStart") == false);
}

TEST_CASE(
	"event.locateNext and event.locatePrevious go through the starts and ends of the tracks' events", "[integration]")
{
	Engine engine;
	Client client(engine);
	const auto addTrack = [&client](const char* type)
	{ return run(client, "track.add", {{"type", type}, {"timeBase", "linear"}}).at("track").at("id"); };
	const Json midi = addTrack("midi");
	const Json audio = addTrack("audio");
	const Json empty = addTrack("midi");
	const Json part =
		run(client, "midiPart.add", {{"track", midi}, {"position", 1000}, {"length", 2000}}).at("part").at("id");
	// An audio event of one second at 24 kHz, 48000 project samples long.
	const Json media = run(client, "media.add",
		{{"path", "/audio/half-rate.wav"}, {"sampleRate", 24000.0}, {"channels", 1}, {"length", 24000}});
	const Json clip = run(client, "clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id");
	const Json event =
		run(client, "audioEvent.add", {{"track", audio}, {"clip", clip}, {"position", 2000}}).at("event").at("id");
	const auto step = [&client](const char* command, const Json& tracks)
	{ return run(client, command, {{"tracks", tracks}}); };

	// Both tracks' events, each start and end; then none further, and the cursor stays.
	const Json both = {midi, audio};
	CHECK(step("event.locateNext", both) == Json{{"event", part}, {"position", 1000}});
	CHECK(run(client, "transport.get").at("position") == 1000);
	CHECK(step("event.locateNext", both) == Json{{"event", event}, {"position", 2000}});
	CHECK(step("event.locateNext", both) == Json{{"event", part}, {"position", 3000}});
	CHECK(step("event.locateNext", both) == Json{{"event", event}, {"position", 50000}});
	CHECK(step("event.locateNext", both) == Json{{"event", nullptr}, {"position", 50000}});
	CHECK(run(client, "transport.get").at("position") == 50000);

	// Only the tracks given.
	CHECK(step("event.locatePrevious", Json::array({midi})) == Json{{"event", part}, {"position", 3000}});
	CHECK(step("event.locatePrevious", Json::array({midi})) == Json{{"event", part}, {"position", 1000}});
	CHECK(step("event.locatePrevious", Json::array({midi})) == Json{{"event", nullptr}, {"position", 1000}});
	CHECK(step("event.locateNext", Json::array({empty})) == Json{{"event", nullptr}, {"position", 1000}});

	// An event that ends past the largest position: the cursor goes to that one.
	run(client, "audioEvent.add", {{"track", audio}, {"clip", clip}, {"position", g_maxPosition}});
	run(client, "transport.locate", {{"position", 60000}});
	CHECK(step("event.locateNext", Json::array({audio})).at("position") == g_maxPosition);
	CHECK(step("event.locateNext", Json::array({audio})).at("event").is_null());

	CHECK_THAT(reject(client, "event.locateNext", {{"tracks", Json::array()}}), ContainsSubstring("tracks"));
	CHECK_THAT(reject(client, "event.locatePrevious", {{"tracks", {999}}}), ContainsSubstring("999"));
}

TEST_CASE("Play Project Range plays from the selection and stops at its bounds", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	CHECK_THAT(reject(client, "transport.playProjectRange", {{"action", "selection"}}), ContainsSubstring("selection"));
	const Samples start = 144000;
	const Samples end = 192000;
	run(client, "transport.setSelection", {{"start", start}, {"end", end}, {"tracks", Json::array()}});

	const auto action = [&client](const char* name)
	{
		run(client, "transport.locate", {{"position", 0}});
		return run(client, "transport.playProjectRange", {{"action", name}});
	};

	// Play from Selection Start and Play from Selection End start at the bounds and play on.
	Json state = action("fromSelectionStart");
	CHECK(state.at("playing") == true);
	CHECK(state.at("position") == start);
	CHECK(state.at("start") == start);
	run(client, "audio.render", {{"frames", 640}});
	CHECK(run(client, "transport.get").at("position") == start + 640);
	run(client, "transport.stop");
	state = action("fromSelectionEnd");
	CHECK(state.at("playing") == true);
	CHECK(state.at("position") == end);
	run(client, "transport.stop");

	// Play until Selection Start and End start two seconds before the bound and stop there, at its exact sample.
	state = action("untilSelectionStart");
	CHECK(state.at("playing") == true);
	CHECK(state.at("position") == start - 96000);
	run(client, "audio.render", {{"frames", 100000}});
	state = run(client, "transport.get");
	CHECK(state.at("playing") == false);
	CHECK(state.at("position") == start);
	state = action("untilSelectionEnd");
	CHECK(state.at("playing") == true);
	CHECK(state.at("position") == end - 96000);
	run(client, "audio.render", {{"frames", 100000}});
	state = run(client, "transport.get");
	CHECK(state.at("playing") == false);
	CHECK(state.at("position") == end);

	// Play Selection starts at the selection's start and stops at its end.
	state = action("selection");
	CHECK(state.at("playing") == true);
	CHECK(state.at("position") == start);
	run(client, "audio.render", {{"frames", 60000}});
	state = run(client, "transport.get");
	CHECK(state.at("playing") == false);
	CHECK(state.at("position") == end);

	// Stopping at the selection's end plays through to it also with cycle on and over tempo changes.
	run(client, "transport.set", {{"left", 150000}, {"right", 160000}, {"cycle", true}});
	run(client, "project.set", {{"tempoTrackActive", true}});
	run(client, "tempo.add", {{"position", 0}, {"bpm", 60.0}, {"ramp", false}});
	run(client, "tempo.add", {{"position", 4 * g_ticksPerQuarter}, {"bpm", 180.0}, {"ramp", false}});
	state = action("selection");
	CHECK(state.at("playing") == true);
	CHECK(state.at("position") == start);
	run(client, "audio.render", {{"frames", 60000}});
	state = run(client, "transport.get");
	CHECK(state.at("playing") == false);
	CHECK(state.at("position") == end);
	CHECK(state.at("laps") == 0);

	// Loop Selection sets the locators to the selection, turns cycle on and loops from the selection's start.
	run(client, "transport.set", {{"left", 0}, {"right", 1000}, {"cycle", false}});
	state = action("loopSelection");
	CHECK(state.at("playing") == true);
	CHECK(state.at("cycle") == true);
	CHECK(state.at("left") == start);
	CHECK(state.at("right") == end);
	CHECK(state.at("position") == start);
	run(client, "audio.render", {{"frames", 60000}});
	state = run(client, "transport.get");
	CHECK(state.at("playing") == true);
	CHECK(state.at("position") == start + (60000 - (end - start)));
	CHECK(state.at("laps") == 1);
	run(client, "transport.stop");
}

TEST_CASE(
	"Play Selection Solo solos the selection's tracks during playback and restores the solo state", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json first = run(client, "track.add", {{"type", "midi"}});
	const Json second = run(client, "track.add", {{"type", "midi"}});
	const ObjectId firstTrack = first.at("track").at("id").get<ObjectId>();
	const ObjectId firstChannel = first.at("channel").at("id").get<ObjectId>();
	const ObjectId secondChannel = second.at("channel").at("id").get<ObjectId>();
	const auto solo = [&client](ObjectId channel)
	{
		const Json project = run(client, "project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id").get<ObjectId>() == channel)
				return each.at("solo").get<bool>();
		return false;
	};
	run(client, "channel.set", {{"channel", secondChannel}, {"solo", true}});
	const size_t steps = run(client, "history.get").at("steps").size();
	run(client, "transport.setSelection", {{"start", 4800}, {"end", 9600}, {"tracks", {firstTrack}}});

	Json state = run(client, "transport.playProjectRange", {{"action", "selectionSolo"}});
	CHECK(state.at("playing") == true);
	CHECK(state.at("position") == 4800);
	CHECK(solo(firstChannel) == true);
	CHECK(solo(secondChannel) == false);
	CHECK(run(client, "history.get").at("steps").size() == steps); // temporary, not an undo step
	run(client, "audio.render", {{"frames", 6000}});
	state = run(client, "transport.get");
	CHECK(state.at("playing") == false);
	CHECK(state.at("position") == 9600);
	CHECK(solo(firstChannel) == false);
	CHECK(solo(secondChannel) == true);
	CHECK(run(client, "history.get").at("steps").size() == steps);

	// Loop Selection Solo loops the selection with the selected tracks soloed, until stopped.
	state = run(client, "transport.playProjectRange", {{"action", "loopSelectionSolo"}});
	CHECK(state.at("playing") == true);
	CHECK(state.at("cycle") == true);
	CHECK(state.at("left") == 4800);
	CHECK(state.at("right") == 9600);
	CHECK(solo(firstChannel) == true);
	CHECK(solo(secondChannel) == false);
	run(client, "audio.render", {{"frames", 6000}});
	CHECK(run(client, "transport.get").at("laps") == 1);
	CHECK(solo(firstChannel) == true);
	run(client, "transport.stop");
	CHECK(solo(firstChannel) == false);
	CHECK(solo(secondChannel) == true);
}

TEST_CASE("Play and Loop Selection are refused, changing nothing, while the selection has no length", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json track = run(client, "track.add", {{"type", "midi"}}).at("track").at("id");
	run(client, "transport.set", {{"left", 1000}, {"right", 2000}, {"cycle", false}});
	run(client, "transport.setSelection", {{"start", 48000}, {"end", 48000}, {"tracks", {track}}});
	const Json before = run(client, "transport.get");
	const Json channels = run(client, "project.get").at("channels");
	for (const char* action : {"selection", "selectionSolo", "loopSelection", "loopSelectionSolo"})
	{
		INFO(action);
		CHECK_THAT(
			reject(client, "transport.playProjectRange", {{"action", action}}), ContainsSubstring("has no length"));
		CHECK(run(client, "transport.get") == before);
		CHECK(run(client, "project.get").at("channels") == channels);
	}
	// The others need only a position.
	CHECK(run(client, "transport.playProjectRange", {{"action", "fromSelectionStart"}}).at("start") == 48000);
	run(client, "transport.stop");
}

TEST_CASE("a play stop position stops at its exact sample and overrides cycle", "[unit]")
{
	Transport transport;
	REQUIRE(transport.set(cycle(100, 120)));
	REQUIRE(transport.locate(100));
	REQUIRE(transport.play(-1, 150));
	const TransportBlock& firstBlock = transport.advance(32);
	REQUIRE(firstBlock.segmentCount == 1);
	CHECK(firstBlock.segments[0].position == 100);
	CHECK(firstBlock.segments[0].frames == 32);
	const TransportBlock& secondBlock = transport.advance(32);
	REQUIRE(secondBlock.segmentCount == 1);
	CHECK(secondBlock.segments[0].position == 132);
	CHECK(secondBlock.segments[0].frames == 18);
	CHECK(transport.playingNow() == false);
	CHECK(transport.position() == 150);
	CHECK(transport.laps() == 0);
	CHECK(transport.advance(16).segmentCount == 0);
}

TEST_CASE("a locate during playback to a stop position cancels the stop", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u);
	Transport transport;
	REQUIRE(transport.locate(100));
	REQUIRE(transport.play(-1, 5000)); // Play Selection's stop at the selection's end
	REQUIRE(transport.advance(blockSize).playing);
	CHECK(transport.position() == 100 + blockSize);
	REQUIRE(transport.locate(20000)); // past the stop
	const TransportBlock& block = transport.advance(blockSize);
	CHECK(block.playing);
	REQUIRE(block.segmentCount == 1);
	CHECK(block.segments[0].position == 20000);
	CHECK(block.segments[0].frames == blockSize);
	CHECK(transport.playingNow());
	CHECK(transport.position() == 20000 + blockSize);
}

TEST_CASE("a locate during the post-roll after an automatic punch out cancels the stop", "[unit]")
{
	const uint32_t blockSize = GENERATE(32u, 100u);
	Transport transport;
	TransportSettings settings;
	settings.left = 1000;
	settings.right = 2000;
	settings.punchIn = true;
	settings.punchOut = true;
	settings.stopAfterPunchOut = true;
	settings.postRoll = true;
	settings.postRollAmount = 1000; // stops at 3000
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(0));
	REQUIRE(transport.play());
	recordedPositions(transport, 2200, blockSize); // punched out at 2000, in the post-roll
	CHECK(transport.position() == 2200);
	CHECK(transport.playingNow());
	REQUIRE(transport.locate(1500)); // back before the right locator
	const Samples frames = 3000;
	for (Samples done = 0; done < frames; done += blockSize)
	{
		const auto count = static_cast<uint32_t>(std::min<Samples>(blockSize, frames - done));
		const TransportBlock& block = transport.advance(count);
		REQUIRE(block.playing);
		REQUIRE(block.segmentCount == 1);
		CHECK(block.segments[0].position == 1500 + done);
		CHECK(block.segments[0].frames == count);
	}
	CHECK(transport.playingNow());
	CHECK(transport.position() == 1500 + frames);
}
