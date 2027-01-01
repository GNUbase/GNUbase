// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/arranger.h"
#include "engine/audio/transport.h"
#include "engine/audiofile/audiofile.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/document.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using gnubase::time::Samples;

namespace
{
	// Plays frames in blocks along a plan; every frame's position, -1 where the transport stood.
	std::vector<Samples> play(Transport& transport, const ArrangerPlan& plan, size_t frames, uint32_t blockSize)
	{
		std::vector<Samples> result;
		for (size_t done = 0; done < frames; done += blockSize)
		{
			const auto count = static_cast<uint32_t>(std::min<size_t>(blockSize, frames - done));
			const graph::TransportBlock& block = transport.advance(count, &plan);
			std::vector<Samples> part(count, -1);
			uint32_t expected = 0;
			for (size_t s = 0; s < block.segmentCount; ++s)
			{
				const graph::TransportSegment& segment = block.segments[s];
				REQUIRE(segment.offset == expected);
				REQUIRE(segment.frames > 0);
				for (uint32_t i = 0; i < segment.frames; ++i)
					part[segment.offset + i] = segment.position + i;
				expected += segment.frames;
			}
			result.insert(result.end(), part.begin(), part.end());
		}
		return result;
	}

	// The model: the ranges one after the other, then on from the end of the last one.
	std::vector<Samples> path(const std::vector<std::pair<Samples, Samples>>& ranges, size_t frames)
	{
		std::vector<Samples> result;
		for (const auto& [start, end] : ranges)
			for (Samples p = start; p < end && result.size() < frames; ++p)
				result.push_back(p);
		Samples p = ranges.back().second;
		while (result.size() < frames)
			result.push_back(p++);
		return result;
	}

	ArrangerPlan abPlan()
	{
		ArrangerPlan plan;
		plan.active = true;
		plan.generation = 1; // each edited copy below is a new plan with the next one
		plan.sections = {{1000, 1300, {}, 1}, {2000, 2100, {}, 2}, {3000, 3500, {}, 3}}; // A, B, C
		return plan;
	}
}

TEST_CASE("arranger playback plays the chain's steps and repeats at the exact sample, for any block size", "[unit]")
{
	const uint32_t blockSize = GENERATE(1u, 64u, 100u, 333u, 1024u);
	INFO("block size " << blockSize);
	ArrangerPlan plan = abPlan();
	plan.steps = {{1, 2, ArrangerRepeat::Normal}, {0, 1, ArrangerRepeat::Normal}, {2, 1, ArrangerRepeat::Normal}};
	Transport transport;
	REQUIRE(transport.locate(2050)); // in B, the first step: from there
	REQUIRE(transport.play());
	const std::vector<Samples> played = play(transport, plan, 1500, blockSize);
	CHECK(played == path({{2050, 2100}, {2000, 2100}, {1000, 1300}, {3000, 3500}}, 1500));
	const ArrangerState state = transport.arranger();
	CHECK(state.step == -1); // after the chain: on from the end of its last event
}

TEST_CASE("the transport says whether the chain still comes to the punch in (#3019)", "[unit]")
{
	ArrangerPlan plan = abPlan();
	Transport transport;
	TransportSettings settings;
	settings.lockPunchToLocators = false;
	settings.punchIn = true;
	const auto recordsAt = [&](Samples position, Samples punchIn, int32_t chosenStep = -1, int32_t chosenSection = -1)
	{
		settings.punchInPosition = punchIn;
		REQUIRE(transport.set(settings));
		REQUIRE(transport.locate(position));
		REQUIRE(transport.play());
		ArrangerState chosen;
		chosen.step = chosenStep;
		chosen.section = chosenSection;
		REQUIRE(transport.arrange(chosen, true, &plan));
		transport.advance(10, &plan);
		const bool result = transport.recordsOrWill();
		REQUIRE(transport.stop());
		transport.advance(10, &plan);
		return result;
	};
	plan.jump = ArrangerJump::End;
	plan.steps = {{1, 1}, {0, 2}}; // B, A twice, then on from A's end
	CHECK(recordsAt(2000, 2050));  // ahead in B
	CHECK(recordsAt(2060, 1100));  // in A
	CHECK(recordsAt(1200, 1100));  // in its second round
	CHECK(recordsAt(2060, 2050));  // after the chain
	CHECK(!recordsAt(2000, 900));
	CHECK(!recordsAt(500, 100)); // outside the chain it plays linearly
	CHECK(recordsAt(500, 700));

	plan.steps = {{1, 1}, {0, 2, ArrangerRepeat::Pause}}; // stops after A
	++plan.generation;
	CHECK(recordsAt(2060, 1100));
	CHECK(!recordsAt(2060, 2050));
	CHECK(!recordsAt(2060, 3100));
	plan.steps = {{1, 1, ArrangerRepeat::Forever}, {0, 1}};
	++plan.generation;
	CHECK(recordsAt(2060, 2050));
	CHECK(!recordsAt(2060, 1100));

	// A step or an event that was chosen.
	CHECK(recordsAt(2060, 1100, 1));
	CHECK(recordsAt(2060, 3100, -1, 2));
	CHECK(!recordsAt(2060, 1100, -1, 2)); // C loops
}

TEST_CASE("arranger mode without a chain or switched off plays linearly and cycles as usual", "[unit]")
{
	ArrangerPlan plan = abPlan();
	plan.active = false;
	plan.steps = {{1, 2, ArrangerRepeat::Normal}};
	Transport transport;
	TransportSettings settings;
	settings.left = 100;
	settings.right = 200;
	settings.cycle = true;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(150));
	REQUIRE(transport.play());
	CHECK(play(transport, plan, 100, 64) == path({{150, 200}, {100, 150}}, 100));
	plan.active = true; // arranger mode wins over the cycle, outside the chain too
	REQUIRE(transport.locate(150));
	CHECK(play(transport, plan, 100, 64) == path({{150, 250}}, 100));
}

TEST_CASE("stop after punch out stops a chain's playback with cycle on, as the cycle doesn't play there", "[unit]")
{
	const uint32_t blockSize = GENERATE(1u, 64u, 100u);
	const bool postRoll = GENERATE(false, true);
	ArrangerPlan plan = abPlan();
	plan.steps = {{0, 1, ArrangerRepeat::Normal}}; // A, 1000 to 1300
	Transport transport;
	TransportSettings settings;
	settings.left = 1100;
	settings.right = 1200;
	settings.cycle = true;
	settings.punchIn = true;
	settings.punchOut = true;
	settings.stopAfterPunchOut = true;
	settings.postRoll = postRoll;
	settings.postRollAmount = 50;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(1000));
	REQUIRE(transport.play());
	const Samples stop = postRoll ? 1250 : 1200;
	const std::vector<Samples> played = play(transport, plan, 300, blockSize);
	std::vector<Samples> expected = path({{1000, stop}}, static_cast<size_t>(stop - 1000));
	expected.resize(300, -1);
	CHECK(played == expected); // at the exact sample
	CHECK(transport.position() == stop);
	CHECK(transport.sync());
	CHECK_FALSE(transport.playing());
}

TEST_CASE("pause after repeats stops at the next step's start", "[unit]")
{
	ArrangerPlan plan = abPlan();
	plan.steps = {{0, 1, ArrangerRepeat::Pause}, {1, 1, ArrangerRepeat::Normal}};
	Transport transport;
	REQUIRE(transport.locate(1200));
	REQUIRE(transport.play());
	const std::vector<Samples> played = play(transport, plan, 300, 64);
	std::vector<Samples> expected = path({{1200, 1300}}, 100);
	expected.resize(300, -1);
	CHECK(played == expected);
	CHECK(transport.position() == 2000);
	CHECK(transport.arranger().step == 1);
	CHECK(transport.sync());
	CHECK_FALSE(transport.playing());

	REQUIRE(transport.play()); // on with the next step
	CHECK(play(transport, plan, 150, 64) == path({{2000, 2100}}, 150));
}

TEST_CASE("repeat forever loops a step until another one takes over at the next jump point", "[unit]")
{
	ArrangerPlan plan = abPlan();
	plan.jump = ArrangerJump::OneBeat;
	plan.sections[0].jumps = {1100, 1200, 1300}; // beats of A
	plan.steps = {{0, 1, ArrangerRepeat::Forever}, {2, 1, ArrangerRepeat::Normal}};
	Transport transport;
	REQUIRE(transport.locate(1000));
	REQUIRE(transport.play());
	CHECK(play(transport, plan, 750, 50) == path({{1000, 1300}, {1000, 1300}, {1000, 1150}}, 750));
	CHECK(transport.arranger().repeat == 2);

	// Chosen at 1150: the step takes over at the next beat, 1200.
	ArrangerState chosen;
	chosen.step = 1;
	REQUIRE(transport.arrange(chosen, true));
	CHECK(play(transport, plan, 200, 50) == path({{1150, 1200}, {3000, 3150}}, 200));
	CHECK(transport.arranger().step == 1);
}

TEST_CASE("a triggered event loops until another one is triggered", "[unit]")
{
	ArrangerPlan plan = abPlan();
	plan.jump = ArrangerJump::End;
	for (ArrangerSection& section : plan.sections)
		section.jumps = {section.end};
	plan.steps = {{0, 1, ArrangerRepeat::Normal}};
	Transport transport;
	REQUIRE(transport.locate(1000));
	REQUIRE(transport.play());
	ArrangerState trigger;
	trigger.section = 1;
	REQUIRE(transport.arrange(trigger, true));
	CHECK(play(transport, plan, 600, 100) == path({{1000, 1300}, {2000, 2100}, {2000, 2100}, {2000, 2100}}, 600));
	CHECK(transport.arranger().section == 1);
}

TEST_CASE("a new plan while playing: playback finds its step again", "[unit]")
{
	const uint32_t blockSize = GENERATE(1u, 64u, 100u);
	INFO("block size " << blockSize);
	ArrangerPlan plan = abPlan();
	plan.steps = {{1, 1, ArrangerRepeat::Normal}, {0, 1, ArrangerRepeat::Normal}, {2, 1, ArrangerRepeat::Normal}};
	Transport transport;
	REQUIRE(transport.locate(1100)); // in A, step 1 of B, A, C
	REQUIRE(transport.play());
	CHECK(play(transport, plan, 100, blockSize) == path({{1100, 1200}}, 100));
	CHECK(transport.arranger().step == 1);
	SECTION("a step removed before the one playing")
	{
		ArrangerPlan edited = plan;
		++edited.generation;
		edited.steps.erase(edited.steps.begin()); // A, C: A is step 0 now
		CHECK(play(transport, edited, 700, blockSize) == path({{1200, 1300}, {3000, 3500}}, 700));
	}
	SECTION("another chain with fewer steps")
	{
		ArrangerPlan other = plan;
		++other.generation;
		other.steps = {{0, 2, ArrangerRepeat::Normal}}; // A twice
		CHECK(play(transport, other, 50, blockSize) == path({{1200, 1250}}, 50));
		CHECK(transport.arranger().step == 0);
		CHECK(play(transport, other, 450, blockSize) == path({{1250, 1300}, {1000, 1300}}, 450));
	}
}

TEST_CASE("a new plan at the old plan's address is still a new plan: the transport goes by its generation", "[unit]")
{
	const uint32_t blockSize = GENERATE(1u, 64u, 100u);
	INFO("block size " << blockSize);
	// One object for both plans, as when the allocator hands the old plan's memory to the next one (#1479).
	ArrangerPlan plan = abPlan();
	plan.steps = {{1, 1, ArrangerRepeat::Normal}, {0, 1, ArrangerRepeat::Normal}, {2, 1, ArrangerRepeat::Normal}};
	Transport transport;
	REQUIRE(transport.locate(1100)); // in A, step 1 of B, A, C
	REQUIRE(transport.play());
	CHECK(play(transport, plan, 100, blockSize) == path({{1100, 1200}}, 100));
	plan.steps.erase(plan.steps.begin()); // A, C: A is step 0 now
	++plan.generation;
	CHECK(play(transport, plan, 700, blockSize) == path({{1200, 1300}, {3000, 3500}}, 700));
	CHECK(transport.arranger().step == -1);
}

TEST_CASE("arranger mode switched on while playing enters the chain where playback is", "[unit]")
{
	const uint32_t blockSize = GENERATE(1u, 64u, 100u);
	INFO("block size " << blockSize);
	ArrangerPlan off = abPlan();
	off.active = false;
	off.steps = {{0, 1, ArrangerRepeat::Normal}, {2, 1, ArrangerRepeat::Normal}}; // A, C
	Transport transport;
	REQUIRE(transport.locate(1100)); // in A
	REQUIRE(transport.play());
	CHECK(play(transport, off, 2100, blockSize) == path({{1100, 3200}}, 2100)); // linear into C
	ArrangerPlan on = off;
	++on.generation;
	on.active = true;
	CHECK(play(transport, on, 400, blockSize) == path({{3200, 3600}}, 400)); // on in C, no jump back
	CHECK(transport.arranger().step == -1);                                  // past the chain
}

TEST_CASE("with a pre-roll playback enters the chain where it starts without it", "[unit]")
{
	const uint32_t blockSize = GENERATE(1u, 64u, 100u);
	INFO("block size " << blockSize);
	ArrangerPlan plan = abPlan();
	plan.steps = {{0, 1, ArrangerRepeat::Normal}, {2, 1, ArrangerRepeat::Normal}}; // A, C
	Transport transport;
	TransportSettings settings;
	settings.preRoll = true;
	settings.preRollAmount = 200;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(1000)); // where play puts playback from outside the chain: the first step's start
	REQUIRE(transport.play());
	CHECK(play(transport, plan, 1100, blockSize) == path({{800, 1300}, {3000, 3500}}, 1100));
}

TEST_CASE("a real plan change during the pre-roll keeps the chain playing", "[unit]")
{
	const uint32_t blockSize = GENERATE(1u, 64u, 100u);
	INFO("block size " << blockSize);
	ArrangerPlan plan = abPlan();
	plan.steps = {{0, 1, ArrangerRepeat::Normal}, {2, 1, ArrangerRepeat::Normal}}; // A, C
	Transport transport;
	TransportSettings settings;
	settings.preRoll = true;
	settings.preRollAmount = 200;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(1000)); // play starts at A (1000); the pre-roll plays from 800
	REQUIRE(transport.play());
	CHECK(play(transport, plan, 100, blockSize) == path({{800, 900}}, 100)); // in the pre-roll, before A
	// A chain edit that really changes the plan (A now repeats twice) while still in the pre-roll: playback enters at
	// the start without the pre-roll, so it keeps the chain at A instead of going linear from the pre-roll position.
	ArrangerPlan edited = plan;
	++edited.generation;
	edited.steps = {{0, 2, ArrangerRepeat::Normal}, {2, 1, ArrangerRepeat::Normal}}; // A twice, C
	CHECK(play(transport, edited, 700, blockSize) == path({{900, 1300}, {1000, 1300}}, 700));
	CHECK(transport.arranger().step == 1); // on to C
}

TEST_CASE("a chain edit while the chain plays back into the project keeps the step and its repeat", "[unit]")
{
	const uint32_t blockSize = GENERATE(1u, 64u, 100u);
	INFO("block size " << blockSize);
	ArrangerPlan plan = abPlan();
	plan.steps = {{2, 1, ArrangerRepeat::Normal}, {0, 2, ArrangerRepeat::Normal}}; // C, then A twice
	Transport transport;
	REQUIRE(transport.locate(3000)); // playback starts at C
	REQUIRE(transport.play());
	// C, then A: the chain jumps back to before the start, where the position stays while A plays.
	CHECK(play(transport, plan, 900, blockSize) == path({{3000, 3500}, {1000, 1300}, {1000, 1100}}, 900));
	CHECK(transport.arranger().step == 1);
	CHECK(transport.arranger().repeat == 1);
	// A real plan change while A plays (A gets one more repeat): the step playing and its repeat are kept, not
	// re-found at the start position, which lies in C.
	ArrangerPlan edited = plan;
	++edited.generation;
	edited.steps[1].repeats = 3;
	CHECK(play(transport, edited, 450, blockSize) == path({{1100, 1300}, {1000, 1250}}, 450));
	CHECK(transport.arranger().step == 1);
	CHECK(transport.arranger().repeat == 2);
}

TEST_CASE("a new plan finds the step and the event waiting again by what they play, not by their old index", "[unit]")
{
	const uint32_t blockSize = GENERATE(1u, 64u, 100u);
	INFO("block size " << blockSize);
	ArrangerPlan plan = abPlan();
	plan.jump = ArrangerJump::End;
	for (ArrangerSection& section : plan.sections)
		section.jumps = {section.end};
	plan.steps = {{0, 3, ArrangerRepeat::Normal}, {2, 1, ArrangerRepeat::Normal}}; // A three times, C

	SECTION("a step chosen while playing is found again after a step is inserted before it")
	{
		Transport transport;
		REQUIRE(transport.locate(1000));
		REQUIRE(transport.play());
		CHECK(play(transport, plan, 100, blockSize) == path({{1000, 1100}}, 100));
		ArrangerState chosen;
		chosen.step = 1; // C, waiting for A's end
		REQUIRE(transport.arrange(chosen, true, &plan));
		// A step is inserted before the one waiting, so its index moves from 1 to 2.
		ArrangerPlan edited = plan;
		++edited.generation;
		edited.steps.insert(edited.steps.begin(), {1, 1, ArrangerRepeat::Normal}); // B first: B, A, C
		CHECK(play(transport, edited, 250, blockSize) == path({{1100, 1300}, {3000, 3050}}, 250));
		CHECK(transport.arranger().step == 2); // C takes over, not the step now at the old index (A again)
	}
	SECTION("the step playing is found again by its event, keeping its repeat")
	{
		Transport transport;
		REQUIRE(transport.locate(1000));
		REQUIRE(transport.play());
		// A's three repeats, 100 samples into the third one.
		CHECK(play(transport, plan, 700, blockSize) == path({{1000, 1300}, {1000, 1300}, {1000, 1100}}, 700));
		CHECK(transport.arranger().step == 0);
		CHECK(transport.arranger().repeat == 2);
		// C moves before A: the step playing is found again at its new index, with the repeat it had.
		ArrangerPlan edited = plan;
		++edited.generation;
		edited.steps = {{2, 1, ArrangerRepeat::Normal}, {0, 3, ArrangerRepeat::Normal}}; // C, A three times
		CHECK(play(transport, edited, 150, blockSize) == path({{1100, 1250}}, 150));
		CHECK(transport.arranger().step == 1);
		CHECK(transport.arranger().repeat == 2);
		// The last repeat ends and playback goes on linearly, not back to A's start.
		CHECK(play(transport, edited, 250, blockSize) == path({{1250, 1500}}, 250));
		CHECK(transport.arranger().step == -1);
	}
	SECTION("a chain that uses one event in two steps goes on at the one playing")
	{
		ArrangerPlan twice = abPlan();
		twice.steps = {
			{0, 1, ArrangerRepeat::Normal}, {1, 1, ArrangerRepeat::Normal}, {0, 1, ArrangerRepeat::Normal}}; // A, B, A
		Transport transport;
		REQUIRE(transport.locate(2000)); // B
		REQUIRE(transport.play());
		CHECK(play(transport, twice, 200, blockSize) == path({{2000, 2100}, {1000, 1100}}, 200));
		CHECK(transport.arranger().step == 2); // the second A
		// B goes, so the second A moves from index 2 to 1: playback goes on at it, not at the first A.
		ArrangerPlan edited = twice;
		++edited.generation;
		edited.steps = {{0, 1, ArrangerRepeat::Normal}, {0, 1, ArrangerRepeat::Normal}}; // A, A
		CHECK(play(transport, edited, 100, blockSize) == path({{1100, 1200}}, 100));
		CHECK(transport.arranger().step == 1);
	}
}

TEST_CASE("the transport publishes the generation of the plan its arranger state walks", "[unit]")
{
	ArrangerPlan plan = abPlan();
	plan.generation = 7;
	plan.steps = {{0, 1, ArrangerRepeat::Normal}};
	Transport transport;
	REQUIRE(transport.locate(1000));
	REQUIRE(transport.play());
	CHECK(play(transport, plan, 10, 10) == path({{1000, 1010}}, 10));
	CHECK(transport.arrangerAndGeneration().second == 7);
	CHECK(transport.arrangerAndGeneration().first == transport.arranger());
	ArrangerPlan other = plan;
	other.generation = 8;
	other.steps = {{0, 2, ArrangerRepeat::Normal}};
	CHECK(play(transport, other, 10, 10) == path({{1010, 1020}}, 10));
	CHECK(transport.arrangerAndGeneration().second == 8);
}

TEST_CASE("a plan change whose generation wraps the packed field still finds the step playing", "[unit]")
{
	ArrangerPlan plan = abPlan();
	plan.generation = 5;
	plan.steps = {{0, 2, ArrangerRepeat::Normal}}; // A twice
	Transport transport;
	REQUIRE(transport.locate(1000));
	REQUIRE(transport.play());
	CHECK(play(transport, plan, 100, 100) == path({{1000, 1100}}, 100));
	// A whole wrap of the packed generation further: the published key comes back around to the old plan's, but the
	// transport remaps by the events its state plays, never by a plan it no longer holds or by that number (#885).
	ArrangerPlan edited = plan;
	edited.generation = plan.generation + g_arrangerGenerations;
	edited.steps = {{2, 1, ArrangerRepeat::Normal}, {0, 2, ArrangerRepeat::Normal}}; // C, then A twice
	CHECK(play(transport, edited, 50, 50) == path({{1100, 1150}}, 50));
	CHECK(transport.arranger().step == 1); // A moved from 0 to 1
	CHECK(transport.arranger().repeat == 0);
}

TEST_CASE("a cue walks the plan of the published generation, and skips when neither kept plan is it", "[unit]")
{
	ArrangerPlan older = abPlan();
	older.generation = 5;
	ArrangerPlan newer = older;
	newer.generation = 6;
	const uint64_t published = 5 % g_arrangerGenerations;
	CHECK(planOfGeneration(&newer, &older, published) == &older);
	CHECK(planOfGeneration(&newer, &older, 6 % g_arrangerGenerations) == &newer);
	CHECK(planOfGeneration(&newer, &older, 4 % g_arrangerGenerations) == nullptr); // skip rather than guess
	CHECK(planOfGeneration(&newer, nullptr, published) == nullptr);
	// A generation a whole wrap away shares the key: unreachable, as a wrap takes more plan changes inside one audio
	// block than a machine builds (#885).
	ArrangerPlan wrapped = older;
	wrapped.generation = older.generation + g_arrangerGenerations;
	CHECK(planOfGeneration(&wrapped, nullptr, published) == &wrapped);
}

TEST_CASE("a locate from a repeated step enters the step it lands in at its own first repeat", "[unit]")
{
	ArrangerPlan plan = abPlan();
	plan.steps = {{0, 4, ArrangerRepeat::Normal}, {1, 4, ArrangerRepeat::Normal}}; // A four times, B four times
	Transport transport;
	REQUIRE(transport.locate(1000));
	REQUIRE(transport.play());
	CHECK(play(transport, plan, 700, 100) == path({{1000, 1300}, {1000, 1300}, {1000, 1100}}, 700));
	CHECK(transport.arranger().repeat == 2); // A's third repeat
	REQUIRE(transport.locate(2050));         // into B
	CHECK(play(transport, plan, 100, 100) == path({{2050, 2100}, {2000, 2050}}, 100));
	CHECK(transport.arranger().step == 1);
	CHECK(transport.arranger().repeat == 1); // B's own second repeat, not the repeat A was in
}

TEST_CASE("a time along the chain falls in a step, a repeat and a position, and maps back (#1393)", "[unit]")
{
	ArrangerPlan plan = abPlan(); // A 300 long, B 100, C 500
	plan.steps = {{0, 1, ArrangerRepeat::Normal}, {0, 1, ArrangerRepeat::Normal}, {1, 2, ArrangerRepeat::Pause}};
	const auto place = [&plan](Samples time) { return arrangerAtChainTime(plan, time); };
	// The reference's example: the second A is the second 300 of the chain, not where the project's time is.
	CHECK(place(10).step == 0);
	CHECK(place(10).position == 1010);
	CHECK(place(310).step == 1);
	CHECK(place(310).repeat == 0);
	CHECK(place(310).position == 1010);
	CHECK(place(650).step == 2);
	CHECK(place(650).repeat == 0);
	CHECK(place(750).repeat == 1); // B's second repeat
	CHECK(place(750).position == 2050);
	CHECK(place(900).step == -1); // after the chain: on from the last event's end
	CHECK(place(900).position == 2200);
	CHECK(place(-5).position == 1000);
	// Back: the transport's own place along the chain.
	ArrangerState state;
	state.step = 1;
	CHECK(arrangerChainTime(plan, state, 1010) == 310);
	state.step = 2;
	state.repeat = 1;
	CHECK(arrangerChainTime(plan, state, 2050) == 750);
	state = ArrangerState();
	CHECK(arrangerChainTime(plan, state, 2200) == 900);
	state.section = 1; // a triggered event that loops is not on the chain
	CHECK(!arrangerChainTime(plan, state, 2050).has_value());
	// A step that repeats forever holds the rest of the time.
	plan.steps[1].mode = ArrangerRepeat::Forever;
	CHECK(place(1000).step == 1);
	CHECK(place(1000).repeat == 2);
	CHECK(place(1000).position == 1100);
	// Far into it, past the packed repeat field: the transport's own count maps back to the same time.
	const Samples far = 300 + (1500 * 300) + 40; // the first A, then 1500 of the second A's 300 and 40 more
	const ArrangerPlace deep = place(far);
	CHECK(deep.step == 1);
	CHECK(deep.repeat == 1500);
	state = ArrangerState();
	state.step = deep.step;
	state.repeat = deep.repeat;
	CHECK(arrangerChainTime(plan, state, deep.position) == far);
}

TEST_CASE(
	"a chase in arranger mode plays on in the step it names, not the first whose event holds the position", "[unit]")
{
	ArrangerPlan plan = abPlan();
	plan.steps = {{0, 1, ArrangerRepeat::Normal}, {0, 1, ArrangerRepeat::Normal}}; // A twice
	Transport transport;
	REQUIRE(transport.play());
	play(transport, plan, 10, 10);
	ArrangerState second;
	second.step = 1;
	transport.chase(1100, arrangerIdentity(plan, second), plan.generation);
	// The last step ends at 1300: on linearly from there, not back to 1000 for a second A that entering would find.
	CHECK(play(transport, plan, 400, 100) == path({{1100, 1300}}, 400));
	CHECK(transport.arranger().step == -1);
}

TEST_CASE("a stop or a cycle jump ends the pre-roll the transport remembers", "[unit]")
{
	ArrangerPlan plan = abPlan();
	plan.steps = {{0, 1, ArrangerRepeat::Normal}}; // A
	Transport transport;
	TransportSettings settings;
	settings.preRoll = true;
	settings.preRollAmount = 200;
	REQUIRE(transport.set(settings));
	REQUIRE(transport.locate(1000)); // play starts at A; the pre-roll plays from 800
	REQUIRE(transport.play());
	CHECK(play(transport, plan, 50, 50) == path({{800, 850}}, 50)); // in the pre-roll, before A

	SECTION("a stop during the pre-roll")
	{
		REQUIRE(transport.stop());
		// A chain edit while stopped: playback is no longer rolling in, so the new plan enters where the transport
		// stands, outside the chain, not at the start the pre-roll was for.
		ArrangerPlan edited = plan;
		++edited.generation;
		edited.steps = {{0, 2, ArrangerRepeat::Normal}};
		CHECK(play(transport, edited, 10, 10) == std::vector<Samples>(10, -1)); // stopped: nothing plays
		CHECK(transport.arranger().step == -1);
	}
	SECTION("a cycle jump during the pre-roll")
	{
		// Cycling with the plan off: the right locator comes before the start, so the jump lands in the pre-roll.
		ArrangerPlan off = plan;
		++off.generation;
		off.active = false;
		Transport cycling;
		TransportSettings cycleSettings;
		cycleSettings.cycle = true;
		cycleSettings.left = 500;
		cycleSettings.right = 1020;
		cycleSettings.preRoll = true;
		cycleSettings.preRollAmount = 50;
		REQUIRE(cycling.set(cycleSettings));
		REQUIRE(cycling.locate(1050)); // in A; the pre-roll plays from 1000
		REQUIRE(cycling.play());
		CHECK(play(cycling, off, 30, 30) == path({{1000, 1020}, {500, 510}}, 30));
		// Arranger mode switched on: playback enters where it is (500, outside the chain), not at the stale start.
		CHECK(play(cycling, plan, 10, 10) == path({{510, 520}}, 10));
		CHECK(cycling.arranger().step == -1);
	}
}

TEST_CASE("jump points for 4 bars, 2 bars, 1 bar and 1 beat from an event that starts in the middle of a bar", "[unit]")
{
	using gnubase::time::Position;
	using gnubase::time::TimeBase;
	Project project; // 120 BPM at 48 kHz: a quarter is 24000 samples
	project.signatures = gnubase::time::SignatureMap({{0, {4, 4}}, {2, {3, 4}}});
	const auto bar = [&project](int64_t b) { return project.signatures.barStart(b); };
	ArrangerEvent event;
	event.id = 1;
	event.position = {TimeBase::Musical, gnubase::time::g_ticksPerQuarter * 2}; // beat 3 of bar 1
	event.end = {TimeBase::Musical, bar(7)};
	project.arranger.events.push_back(event);
	project.arrangerMode = true;
	const auto points = [&project](ArrangerJump jump)
	{
		project.arrangerJump = jump;
		return arrangerPlan(project).sections.at(0).jumps;
	};
	// Bar lines: 96000, 192000 (3/4 from there), 264000, 336000, 408000, 480000; the event ends at 552000.
	CHECK(points(ArrangerJump::OneBar) == std::vector<Samples>{96000, 192000, 264000, 336000, 408000, 480000, 552000});
	CHECK(points(ArrangerJump::TwoBars) == std::vector<Samples>{96000, 264000, 408000, 552000});
	CHECK(points(ArrangerJump::FourBars) == std::vector<Samples>{96000, 408000, 552000});
	std::vector<Samples> beats;
	for (Samples at = 72000; at < 552000; at += 24000)
		beats.push_back(at);
	beats.push_back(552000);
	CHECK(points(ArrangerJump::OneBeat) == beats);
	CHECK(points(ArrangerJump::End) == std::vector<Samples>{552000});
	CHECK(points(ArrangerJump::None).empty());
}

TEST_CASE("arranger state survives packing", "[unit]")
{
	ArrangerState state;
	state.step = 3;
	state.repeat = 7;
	state.pendingSection = 2;
	state.entering = true;
	const auto [a, b] = pack(state, 105);
	CHECK(unpackArranger(a, b) == state);
	CHECK(unpackGeneration(a, b) == 105 % g_arrangerGenerations); // 105 puts a bit in the word's sign bit
	const auto [zeroA, zeroB] = pack(ArrangerState(), 0);
	CHECK(unpackArranger(zeroA, zeroB) == ArrangerState());
	CHECK(unpackGeneration(zeroA, zeroB) == 0);
	const auto [wrappedA, wrappedB] = pack(state, g_arrangerGenerations + 5); // the generation wraps
	CHECK(unpackArranger(wrappedA, wrappedB) == state);
	CHECK(unpackGeneration(wrappedA, wrappedB) == 5);
	const auto [wideA, wideB] = pack(state, g_arrangerGenerations - 1); // the widest generation the packing carries
	CHECK(unpackArranger(wideA, wideB) == state);
	CHECK(unpackGeneration(wideA, wideB) == g_arrangerGenerations - 1);
	ArrangerState clamped = state;
	clamped.repeat = 5000; // the packed repeat field tops out: a Forever loop's counter clamps there
	CHECK(unpackArranger(pack(clamped, 0).first, pack(clamped, 0).second).repeat == 1023);
}

namespace
{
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

	// The file name of a flatten result's project, without its folder.
	std::string fileName(const Json& project)
	{
		return std::filesystem::path(project.at("file").get<std::string>()).filename().u8string();
	}

	ObjectId idOf(const Json& result, const char* kind)
	{
		return result.at(kind).at("id").get<ObjectId>();
	}

	// Every sample different, exact in float: frame f is (f + 1) / 65536.
	float ramp(int64_t frame)
	{
		return static_cast<float>(frame + 1) / 65536.0f;
	}

	std::string writeRamp(const gnubase::test::TempDir& dir, int64_t frames, const std::string& name)
	{
		gnubase::test::Audio audio;
		audio.channels = 1;
		audio.sampleRate = 48000;
		for (int64_t f = 0; f < frames; ++f)
			audio.samples.push_back(ramp(f));
		const std::filesystem::path file = dir.path() / (name + ".wav");
		gnubase::test::writeWav(file, audio);
		return file.u8string();
	}

	// A project with a linear arranger track and two events, A from 1000 to 1600 and B from 2000 to 2500.
	struct Song
	{
		// Positions and lengths are times scale.
		explicit Song(int blockSize = 64, int64_t scale = 1) : m_scale(scale)
		{
			run(client, "audio.setDevice", {{"blockSize", blockSize}, {"inputChannels", 0}, {"captureSeconds", 1}});
			run(client, "track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
			a = idOf(run(client, "arranger.add", {{"position", 1000 * scale}, {"end", 1600 * scale}}), "event");
			b = idOf(run(client, "arranger.add", {{"position", 2000 * scale}, {"end", 2500 * scale}}), "event");
		}

		// Audio events of a mono ramp on a stereo linear audio track: clip frame = position + offset.
		void addAudio(const gnubase::test::TempDir& dir, const std::string& name = "ramp")
		{
			const ObjectId track =
				idOf(run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}}), "track");
			audioTrack = track;
			const ObjectId media =
				idOf(run(client, "media.add", {{"path", writeRamp(dir, 20000 * m_scale, name)}}), "media");
			const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}}), "clip");
			for (const auto& [start, length, offset] :
				{std::tuple<int64_t, int64_t, int64_t>{900, 800, 0}, {1900, 800, 5000}, {2400, 1000, 9000}})
			{
				run(client, "audioEvent.add",
					{{"track", track}, {"clip", clip}, {"position", start * m_scale}, {"offset", offset * m_scale},
						{"length", length * m_scale}});
				events.emplace_back(start * m_scale, length * m_scale, offset * m_scale);
			}
		}

		float expected(int64_t position) const
		{
			float value = 0.0f;
			for (const auto& [start, length, offset] : events)
				if (position >= start && position < start + length)
					value = ramp(offset + (position - start));
			return value;
		}

		Engine engine;
		Client client{engine};
		ObjectId a = 0;
		ObjectId b = 0;
		ObjectId audioTrack = 0; // the last one added
		std::vector<std::tuple<int64_t, int64_t, int64_t>> events;

	private:
		int64_t m_scale = 1;
	};

	// Both output channels against the ramp at the positions played.
	void checkOutput(Song& song, const std::vector<int64_t>& played)
	{
		for (int channel = 0; channel < 2; ++channel)
		{
			const auto output =
				run(song.client, "audio.capture", {{"channel", channel}, {"start", 0}, {"frames", played.size()}})
					.at("samples")
					.get<std::vector<float>>();
			REQUIRE(output.size() == played.size());
			size_t wrong = 0;
			size_t first = 0;
			for (size_t i = 0; i < played.size(); ++i)
				if (output[i] != song.expected(played[i]) && wrong++ == 0)
					first = i;
			INFO("channel " << channel << ": " << wrong << " wrong frames, the first at frame " << first
							<< " (position " << played[first] << ")");
			CHECK(wrong == 0);
		}
		CHECK(run(song.client, "audio.get").at("playbackDropouts") == 0);
	}
}

TEST_CASE("arranger events and chains: names, steps, undo and the arranger track", "[integration]")
{
	Engine engine;
	Client client{engine};
	CHECK(run(client, "arranger.get").at("track") == 0);
	// The first event adds the arranger track with its first chain.
	const Json first = run(client, "arranger.add", {{"position", 0}, {"end", 1720320 * 4}});
	CHECK(first.at("event").at("name") == "A");
	Json arranger = run(client, "arranger.get");
	const auto track = arranger.at("track").get<ObjectId>();
	CHECK(track != 0);
	REQUIRE(arranger.at("chains").size() == 1);
	CHECK(arranger.at("chains")[0].at("name") == "Chain 1");
	CHECK(reject(client, "track.add", {{"type", "arranger"}}) == "a project has one arranger track at most");
	const ObjectId a = idOf(first, "event");
	const ObjectId b = idOf(run(client, "arranger.add", {{"position", 1720320 * 8}, {"end", 1720320 * 12}}), "event");
	CHECK(run(client, "arranger.get").at("events")[1].at("name") == "B");
	CHECK(reject(client, "arranger.add", {{"position", 100}, {"end", 100}}) ==
		"an arranger event ends at least one sample after its position");

	run(client, "arranger.set", {{"event", b}, {"name", "Chorus"}, {"position", 1720320 * 16}});
	arranger = run(client, "arranger.get");
	CHECK(arranger.at("events")[1].at("name") == "Chorus");
	CHECK(arranger.at("events")[1].at("end") == 1720320 * 20); // moved with its length

	run(client, "arranger.setChain",
		{{"steps", {{{"event", b}, {"repeats", 2}}, {{"event", a}, {"mode", "pauseAfterRepeats"}}}}});
	arranger = run(client, "arranger.get");
	const Json steps = arranger.at("chains")[0].at("steps");
	REQUIRE(steps.size() == 2);
	CHECK(steps[0].at("repeats") == 2);
	CHECK(steps[1].at("mode") == "pauseAfterRepeats");
	CHECK(reject(client, "arranger.setChain", {{"steps", {{{"event", 999}}}}}) == "no arranger event 999");

	// A duplicate becomes the active chain; the last chain stays.
	const ObjectId copy = idOf(run(client, "arranger.addChain", {{"duplicate", true}}), "chain");
	arranger = run(client, "arranger.get");
	CHECK(arranger.at("chain") == copy);
	CHECK(arranger.at("chains")[1].at("name") == "Chain 2");
	CHECK(arranger.at("chains")[1].at("steps") == steps);
	run(client, "arranger.removeChain");
	CHECK(run(client, "arranger.get").at("chains").size() == 1);
	CHECK(reject(client, "arranger.removeChain") == "the arranger track keeps its last chain");

	// Removing an event takes its steps out of the chains; undo brings both back.
	run(client, "arranger.remove", {{"events", {a}}});
	CHECK(run(client, "arranger.get").at("chains")[0].at("steps").size() == 1);
	run(client, "history.undo");
	CHECK(run(client, "arranger.get").at("chains")[0].at("steps") == steps);

	// Mode and jump mode are settings: no undo step.
	run(client, "arranger.setMode", {{"mode", true}, {"jumpMode", "1bar"}});
	run(client, "history.undo"); // the removal's undo was the last step: this undoes the chain's removal
	arranger = run(client, "arranger.get");
	CHECK(arranger.at("mode") == true);
	CHECK(arranger.at("jumpMode") == "1bar");
	CHECK(reject(client, "arranger.setMode", {{"jumpMode", "3bars"}}).find("jumpMode") != std::string::npos);

	// Removing the arranger track removes the events and chains.
	run(client, "track.remove", {{"track", track}});
	arranger = run(client, "arranger.get");
	CHECK(arranger.at("events").empty());
	CHECK(arranger.at("chains").empty());
}

TEST_CASE("arranger.setChain moves and copies steps and inserts events where they are dropped", "[integration]")
{
	// Reference manual pp. 409-410: steps are dragged up or down, with Alt copied, and events dropped into the chain.
	Engine engine;
	Client client{engine};
	const ObjectId a = idOf(run(client, "arranger.add", {{"position", 0}, {"end", 1000}}), "event");
	const ObjectId b = idOf(run(client, "arranger.add", {{"position", 1000}, {"end", 2000}}), "event");
	const ObjectId c = idOf(run(client, "arranger.add", {{"position", 2000}, {"end", 3000}}), "event");
	run(client, "arranger.setChain",
		{{"steps", {{{"event", a}, {"repeats", 2}}, {{"event", b}}, {{"event", c}, {"mode", "repeatForever"}}}}});
	const auto order = [&client]
	{
		std::vector<ObjectId> events;
		const Json arranger = run(client, "arranger.get");
		for (const Json& step : arranger.at("chains")[0].at("steps"))
			events.push_back(step.at("event").get<ObjectId>());
		return events;
	};
	const Json steps = run(client, "arranger.get").at("chains")[0].at("steps");

	// Moved: the steps keep their repeats and modes, in their order, before the step at to as the list was.
	run(client, "arranger.setChain", {{"moveSteps", {0}}, {"to", 3}});
	CHECK(order() == std::vector<ObjectId>{b, c, a});
	CHECK(run(client, "arranger.get").at("chains")[0].at("steps")[2] == steps[0]);
	run(client, "arranger.setChain", {{"moveSteps", {2, 0}}, {"to", 0}});
	CHECK(order() == std::vector<ObjectId>{b, a, c});
	run(client, "history.undo");
	run(client, "history.undo");
	CHECK(run(client, "arranger.get").at("chains")[0].at("steps") == steps);
	// Copied: the steps stay where they are too.
	run(client, "arranger.setChain", {{"moveSteps", {1, 2}}, {"to", 1}, {"copy", true}});
	CHECK(order() == std::vector<ObjectId>{a, b, c, b, c});
	// Events inserted, at the end without to.
	run(client, "arranger.setChain", {{"addEvents", {c, a}}, {"to", 0}});
	CHECK(order() == std::vector<ObjectId>{c, a, a, b, c, b, c});
	run(client, "arranger.setChain", {{"addEvents", {b}}});
	CHECK(order().back() == b);
	CHECK(run(client, "arranger.get").at("chains")[0].at("steps")[0].at("repeats") == 1);

	CHECK(reject(client, "arranger.setChain", {{"moveSteps", {9}}}) == "the chain has no step 9");
	CHECK(reject(client, "arranger.setChain", {{"addEvents", {a}}, {"to", 99}}) == "to must be 0 to 8");
	CHECK(reject(client, "arranger.setChain", {{"addEvents", {999}}}) == "no arranger event 999");
}

TEST_CASE("the arranger is saved with the project", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "Song.dawproject").u8string();
	Json saved;
	{
		Song song;
		run(song.client, "arranger.setChain", {{"steps", {{{"event", song.b}, {"repeats", 3}}, {{"event", song.a}}}}});
		run(song.client, "arranger.addChain", {{"name", "Short"}});
		run(song.client, "arranger.setMode", {{"mode", true}, {"jumpMode", "end"}});
		saved = run(song.client, "arranger.get");
		run(song.client, "project.save", {{"path", path}});
	}
	Engine engine;
	Client client{engine};
	run(client, "project.load", {{"path", path}});
	CHECK(run(client, "arranger.get") == saved);
}

TEST_CASE("chain playback render: arranger mode plays the chain's sections sample-exactly", "[integration]")
{
	const int blockSize = GENERATE(64, 333);
	INFO("block size " << blockSize);
	const gnubase::test::TempDir dir;
	Song song(blockSize);
	song.addAudio(dir);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.b}, {"repeats", 2}}, {{"event", song.a}}}}});
	run(song.client, "arranger.setMode", {{"mode", true}});

	// From the cursor at 0, outside the chain: playback starts at the chain's first step.
	run(song.client, "transport.play");
	CHECK(run(song.client, "transport.get").at("position") == 2000);
	run(song.client, "audio.render", {{"frames", 2600}});
	checkOutput(song, path({{2000, 2500}, {2000, 2500}, {1000, 1600}}, 2600));
	CHECK(run(song.client, "transport.get").at("arranger").at("step") == -1); // past the chain
}

TEST_CASE("an edit during the pre-roll keeps the chain playing", "[integration]")
{
	const gnubase::test::TempDir dir;
	Song song;
	song.addAudio(dir);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.b}}, {{"event", song.a}}}}});
	run(song.client, "arranger.setMode", {{"mode", true}});
	run(song.client, "transport.set", {{"preRoll", true}, {"preRollAmount", 300}});
	run(song.client, "transport.locate", {{"position", 2000}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 128}});                      // in the pre-roll, before B
	run(song.client, "arranger.set", {{"event", song.a}, {"name", "Verse"}}); // an edit that leaves the plan as it is
	run(song.client, "audio.render", {{"frames", 1300}});
	checkOutput(song, path({{1700, 2500}, {1000, 1600}}, 1428));
}

TEST_CASE("chain playback in real time renders the same as offline", "[integration][realtime]")
{
	const gnubase::test::TempDir dir;
	const auto build = [&dir](Song& song, const std::string& name)
	{
		song.addAudio(dir, name);
		run(song.client, "arranger.setChain",
			{{"steps", {{{"event", song.b}, {"repeats", 3}}, {{"event", song.a}, {"repeats", 2}}}}});
		run(song.client, "arranger.setMode", {{"mode", true}});
		run(song.client, "transport.play");
	};
	const auto capture = [](Song& song, int64_t count)
	{
		return run(song.client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", count}})
			.at("samples")
			.get<std::vector<float>>();
	};
	// Sections of a quarter to a third of a second, as short as a bar of fast music.
	constexpr int64_t scale = 25;
	constexpr int64_t frames = 2700 * scale;
	Song offline(256, scale);
	build(offline, "offline");
	run(offline.client, "audio.render", {{"frames", frames}});
	const std::vector<float> expected = capture(offline, frames);

	// What is checked here is the cue thread streaming ahead of the chain's repeats and jumps without the waits of an
	// offline render. On a busy machine that thread can be starved and leave a dropout, which says nothing about the
	// chain: such a run is played again, a few times at most. A cue that misses a jump every time still fails (#924).
	constexpr int attempts = 5;
	int64_t dropouts = 0;
	std::vector<float> actual;
	for (int attempt = 1; attempt <= attempts; ++attempt)
	{
		Song realtime(256, scale);
		build(realtime, "realtime" + std::to_string(attempt));
		run(realtime.client, "audio.start");
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (run(realtime.client, "audio.get").at("position").get<int64_t>() < frames &&
			std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		run(realtime.client, "audio.stop");
		dropouts = run(realtime.client, "audio.get").at("playbackDropouts").get<int64_t>();
		actual = capture(realtime, frames);
		if (dropouts == 0)
			break;
		WARN("attempt " << attempt << " of " << attempts << " had " << dropouts << " dropped frames, playing again");
	}
	CHECK(dropouts == 0);
	REQUIRE(actual.size() == expected.size());
	const auto difference = std::mismatch(actual.begin(), actual.end(), expected.begin());
	INFO("first difference at frame " << (difference.first - actual.begin()));
	CHECK(difference.first == actual.end());
}

TEST_CASE("a chain edit while playing renders the same in real time as offline", "[integration][realtime]")
{
	const gnubase::test::TempDir dir;
	const auto build = [&dir](Song& song, const std::string& name)
	{
		song.addAudio(dir, name);
		run(song.client, "arranger.setChain",
			{{"steps", {{{"event", song.b}}, {{"event", song.a}, {"repeats", 2}}}}}); // B, A A
		run(song.client, "arranger.setMode", {{"mode", true}});
		run(song.client, "transport.play"); // from the cursor at 0, outside the chain: at B
	};
	// The edit moves B from index 0 to 1 and puts A in front: while B plays, the cue thread sees the new generation
	// before the audio thread adopts it, and the chain goes on at B, found again by its event (#885).
	const auto edit = [](Song& song)
	{
		run(song.client, "arranger.setChain",
			{{"steps", {{{"event", song.a}}, {{"event", song.b}}, {{"event", song.a}, {"repeats", 2}}}}}); // A, B, A A
	};
	const auto capture = [](Song& song, int64_t count)
	{
		return run(song.client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", count}})
			.at("samples")
			.get<std::vector<float>>();
	};
	// Sections of a quarter to a third of a second, as short as a bar of fast music.
	constexpr int64_t scale = 25;
	constexpr int64_t b = 2000 * scale; // B's start, where playback begins
	constexpr int64_t frames = 12500 + 30000 + 2500;
	Song offline(256, scale);
	build(offline, "cue-offline");
	run(offline.client, "audio.render", {{"frames", 5000}}); // into B
	edit(offline);
	run(offline.client, "audio.render", {{"frames", frames - 5000}});
	const std::vector<float> expected = capture(offline, frames);

	// As in the chain playback test, a busy machine can starve the cue thread, or this thread so long that it misses
	// the stretch of B in which it must make the edit. Neither says anything about the chain: replay the edit with a
	// fresh song, at most five times; only a run with the edit in B and without dropouts is compared with the offline
	// render (#1893, #1900).
	constexpr int attempts = 5;
	// B ends at b + 12500: the window leaves its last 6500 frames, over a tenth of a second, for the edit to reach the
	// audio thread. An edit adopted only after B would play B again, which differs from the offline render.
	constexpr int64_t windowStart = b + 1000;
	constexpr int64_t windowEnd = b + 6000;
	bool edited = false;
	int64_t position = b; // the song's, where the last attempt ended
	int64_t dropouts = 0;
	std::vector<float> actual;
	for (int attempt = 1; attempt <= attempts; ++attempt)
	{
		Song realtime(256, scale);
		build(realtime, "cue-realtime" + std::to_string(attempt));
		run(realtime.client, "audio.start");
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		edited = false;
		position = b;
		while (std::chrono::steady_clock::now() < deadline)
		{
			// The song's position, not the device's: the edit must come while B plays.
			const Json transport = run(realtime.client, "transport.get");
			position = transport.at("position").get<int64_t>();
			if (!edited)
			{
				if (position >= windowStart && position < windowEnd)
				{
					edit(realtime); // while B plays
					// Still in the window once the edit is made, or the test was held up while making it.
					position = run(realtime.client, "transport.get").at("position").get<int64_t>();
					edited = position >= windowStart && position < windowEnd;
					if (!edited)
					{
						break;
					}
				}
				else if (position < b || position >= windowEnd)
				{
					break; // B played on past the window, or the chain already left it: this attempt can't edit
				}
			}
			const int64_t step = transport.at("arranger").at("step").get<int64_t>();
			if (edited && step == -1 &&
				position >= (1600 * scale) + 2500) // past the chain, where the offline render ends
				break;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		run(realtime.client, "audio.stop");
		dropouts = run(realtime.client, "audio.get").at("playbackDropouts").get<int64_t>();
		if (edited && dropouts == 0)
		{
			actual = capture(realtime, frames);
			break;
		}
		if (attempt == attempts)
			break;
		if (edited)
			WARN(
				"attempt " << attempt << " of " << attempts << " had " << dropouts << " dropped frames, playing again");
		else
			WARN("attempt " << attempt << " of " << attempts << " missed the edit window [" << windowStart << ", "
							<< windowEnd << ") at position " << position << " with " << dropouts
							<< " dropped frames, playing again");
	}
	INFO("the last attempt ended at position " << position << " with " << dropouts << " dropped frames");
	REQUIRE(edited);
	REQUIRE(dropouts == 0);
	REQUIRE(actual.size() == expected.size());
	const auto difference = std::mismatch(actual.begin(), actual.end(), expected.begin());
	INFO("first difference at frame " << (difference.first - actual.begin()));
	CHECK(difference.first == actual.end());
}

TEST_CASE("arranger.goToStep and arranger.trigger choose what plays, and transport.get shows it", "[integration]")
{
	const gnubase::test::TempDir dir;
	Song song(100);
	song.addAudio(dir);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.a}}, {{"event", song.b}, {"repeats", 2}}}}});
	CHECK(
		reject(song.client, "arranger.goToStep", {{"step", 0}}) == "arranger mode is off or the active chain is empty");
	run(song.client, "arranger.setMode", {{"mode", true}});

	// Stopped: at once, the cursor goes to the step's event.
	Json transport = run(song.client, "arranger.goToStep", {{"step", 1}, {"repeat", 1}});
	CHECK(transport.at("position") == 2000);
	CHECK(transport.at("arranger") == Json{{"step", 1}, {"repeat", 1}, {"event", song.b}});
	CHECK(reject(song.client, "arranger.goToStep", {{"step", 1}, {"repeat", 2}}) == "step 1 has 2 repeats");
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 700}}); // the last repeat of B, then on after the chain
	checkOutput(song, path({{2000, 2500}}, 700));

	// Playing with the jump mode end: a triggered event takes over at the end of the one playing, then loops.
	run(song.client, "transport.stop");
	run(song.client, "arranger.goToStep", {{"step", 0}});
	run(song.client, "arranger.setMode", {{"jumpMode", "end"}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 100}});
	run(song.client, "arranger.trigger", {{"event", song.b}});
	run(song.client, "audio.render", {{"frames", 1500}});
	const std::vector<int64_t> tail = path({{1000, 1600}, {2000, 2500}, {2000, 2500}}, 1600);
	std::vector<int64_t> played = path({{2000, 2500}}, 700);
	played.insert(played.end(), tail.begin(), tail.end());
	checkOutput(song, played);
	CHECK(run(song.client, "transport.get").at("arranger").at("event") == song.b);
}

TEST_CASE("arranger.trigger takes the arranger events by their number in timeline order too", "[integration]")
{
	// Key commands trigger arranger events (reference manual p. 411): Trigger Arranger Event 1 to 9 (ui/keycommands.h)
	// name them by their number, as the Arranger Events list orders them, not by an id that differs in every project.
	Song song;
	run(song.client, "arranger.set", {{"event", song.a}, {"position", 3000}, {"end", 3500}}); // A after B
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.a}}}}});
	run(song.client, "arranger.setMode", {{"mode", true}});
	CHECK(run(song.client, "arranger.trigger", {{"number", 1}}).at("arranger").at("event") == song.b);
	CHECK(run(song.client, "arranger.trigger", {{"number", 2}}).at("arranger").at("event") == song.a);
	CHECK(reject(song.client, "arranger.trigger", {{"number", 3}}) == "there is no arranger event 3");
	CHECK(reject(song.client, "arranger.trigger", {{"number", 0}}) == "there is no arranger event 0");
	CHECK(reject(song.client, "arranger.trigger", {{"number", 1}, {"event", song.a}}) == "give event or number");
}

TEST_CASE("flatten turns the chain into a linear project that plays the same, one undo step", "[integration]")
{
	const gnubase::test::TempDir dir;
	Song song;
	song.addAudio(dir);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.b}}, {{"event", song.a}, {"repeats", 2}}}}});
	const Json before = run(song.client, "project.get").at("audioEvents");
	CHECK(run(song.client, "arranger.flatten", {{"keepTrack", true}}) ==
		Json{{"start", 2000}, {"end", 3700}, {"projects", Json::array()}});
	const Json arranger = run(song.client, "arranger.get");
	REQUIRE(arranger.at("events").size() == 3);
	CHECK(arranger.at("events")[0].at("start") == 2000);
	CHECK(arranger.at("events")[1].at("start") == 2500);
	CHECK(arranger.at("events")[2].at("start") == 3100);
	CHECK(arranger.at("chains")[0].at("steps").size() == 3);

	// Played linearly from the start: what lies before the chain, then B and A twice, as the chain played them.
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 3700}});
	checkOutput(song, path({{0, 2000}, {2000, 2500}, {1000, 1600}, {1000, 1600}}, 3700));

	run(song.client, "transport.stop");
	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get").at("audioEvents") == before);
	run(song.client, "arranger.flatten");
	CHECK(run(song.client, "arranger.get").at("track") == 0); // without keepTrack the arranger track goes
}

TEST_CASE(
	"flatten cuts notes at the sections' edges or with dontSplit leaves them out, and renames events", "[integration]")
{
	// Don't Split Events and Rename Arranger Events (reference manual p. 408). A MIDI part over bars 1 to 3, A over bar
	// 2 played twice, and three notes: one into A, one in it, one out of it.
	constexpr int64_t q = gnubase::time::g_ticksPerQuarter;
	Engine engine;
	Client client{engine};
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	const ObjectId part =
		idOf(run(client, "midiPart.add", {{"track", midi}, {"position", 0}, {"length", 12 * q}}), "part");
	run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 3 * q}, {"length", 2 * q}, {"pitch", 60}, {"velocity", 0.8}},
					{{"position", 5 * q}, {"length", q}, {"pitch", 62}, {"velocity", 0.8}},
					{{"position", 7 * q}, {"length", 2 * q}, {"pitch", 64}, {"velocity", 0.8}}}}});
	const ObjectId a = idOf(run(client, "arranger.add", {{"position", 4 * q}, {"end", 8 * q}}), "event");
	run(client, "arranger.setChain", {{"steps", {{{"event", a}, {"repeats", 2}}}}});
	// Every note as where it starts and its length in project ticks, and its pitch, in order.
	const auto notes = [&client]
	{
		std::vector<std::tuple<int64_t, int64_t, int>> found;
		const Json project = run(client, "project.get");
		for (const Json& each : project.at("midiParts"))
			for (const Json& note : each.at("notes"))
				found.emplace_back(each.at("position").get<int64_t>() + note.at("position").get<int64_t>(),
					note.at("length").get<int64_t>(), note.at("pitch").get<int>());
		std::sort(found.begin(), found.end());
		return found;
	};
	using Notes = std::vector<std::tuple<int64_t, int64_t, int>>;

	// By default the notes are cut at the edges: what lies before keeps the first note up to the chain's start.
	run(client, "arranger.flatten", {{"keepTrack", true}, {"renameEvents", true}});
	CHECK(notes() ==
		Notes{{3 * q, q, 60}, {4 * q, q, 60}, {5 * q, q, 62}, {7 * q, q, 64}, {8 * q, q, 60}, {9 * q, q, 62},
			{11 * q, q, 64}});
	const Json events = run(client, "arranger.get").at("events");
	REQUIRE(events.size() == 2);
	CHECK(events[0].at("name") == "A 1");
	CHECK(events[1].at("name") == "A 2");

	// Don't Split Events: only the note that starts and ends in A; the one before it stays whole.
	run(client, "history.undo");
	run(client, "arranger.flatten", {{"keepTrack", true}, {"dontSplit", true}});
	CHECK(notes() == Notes{{3 * q, 2 * q, 60}, {5 * q, q, 62}, {9 * q, q, 62}});
	CHECK(run(client, "arranger.get").at("events")[1].at("name") == "A");

	// Rename Arranger Events counts each event's repeats on its own: A, B, A become A 1, B 1, A 2.
	run(client, "history.undo");
	const ObjectId b = idOf(run(client, "arranger.add", {{"position", 8 * q}, {"end", 12 * q}}), "event");
	run(client, "arranger.setChain", {{"steps", {{{"event", a}}, {{"event", b}}, {{"event", a}}}}});
	run(client, "arranger.flatten", {{"keepTrack", true}, {"renameEvents", true}});
	const Json renamed = run(client, "arranger.get").at("events");
	REQUIRE(renamed.size() == 3);
	CHECK(renamed[0].at("name") == "A 1");
	CHECK(renamed[1].at("name") == "B 1");
	CHECK(renamed[2].at("name") == "A 2");
}

TEST_CASE("flatten makes an event's repeats shared copies, or with realCopies real ones", "[integration]")
{
	// Make Real Event Copies (reference manual p. 408): without it the parts an event's sections bring are shared
	// copies of those its first section brought, MIDI and audio parts alike; with it each is a part of its own.
	constexpr int64_t q = gnubase::time::g_ticksPerQuarter;
	Engine engine;
	Client client{engine};
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}), "track");
	const ObjectId part =
		idOf(run(client, "midiPart.add", {{"track", midi}, {"position", 4 * q}, {"length", 4 * q}}), "part");
	run(client, "note.add",
		{{"part", part}, {"notes", {{{"position", q}, {"length", q}, {"pitch", 60}, {"velocity", 0.8}}}}});
	const int64_t second = static_cast<int64_t>(run(client, "project.get").at("sampleRate").get<double>());
	// An audio part of an audio event in A, at 120 bpm.
	const gnubase::test::TempDir dir;
	const ObjectId media = idOf(run(client, "media.add", {{"path", writeRamp(dir, second, "ramp")}}), "media");
	const ObjectId clip = idOf(run(client, "clip.add", {{"media", media}}), "clip");
	const ObjectId event =
		idOf(run(client, "audioEvent.add",
				 {{"track", audio}, {"clip", clip}, {"position", 5 * second / 2}, {"length", second / 2}}),
			"event");
	run(client, "event.toPart", {{"events", {event}}});
	const ObjectId a = idOf(run(client, "arranger.add", {{"position", 4 * q}, {"end", 8 * q}}), "event");
	const ObjectId b = idOf(run(client, "arranger.add", {{"position", 8 * q}, {"end", 12 * q}}), "event");
	run(client, "arranger.setChain", {{"steps", {{{"event", a}, {"repeats", 2}}, {{"event", b}}, {{"event", a}}}}});
	// The shared group of each kind of part, in timeline order.
	const auto groups = [&client](const char* kind)
	{
		std::vector<std::pair<int64_t, ObjectId>> found;
		const Json project = run(client, "project.get");
		for (const Json& each : project.at(kind))
			found.emplace_back(each.at("position").get<int64_t>(), each.at("shared").get<ObjectId>());
		std::sort(found.begin(), found.end());
		std::vector<ObjectId> shared(found.size());
		std::transform(found.begin(), found.end(), shared.begin(), [](const auto& each) { return each.second; });
		return shared;
	};

	run(client, "arranger.flatten");
	const std::vector<ObjectId> parts = groups("midiParts");
	REQUIRE(parts.size() == 3); // A, A and A again: B has no part
	CHECK(parts[0] != 0);
	CHECK(parts[1] == parts[0]);
	CHECK(parts[2] == parts[0]);
	const Json project = run(client, "project.get");
	CHECK(project.at("midiParts")[0].at("notes") == project.at("midiParts")[1].at("notes")); // with the same ids
	const std::vector<ObjectId> audioParts = groups("audioParts");
	REQUIRE(audioParts.size() == 3);
	CHECK(audioParts[0] != 0);
	CHECK(audioParts[1] == audioParts[0]);
	CHECK(audioParts[0] != parts[0]);

	run(client, "history.undo");
	run(client, "arranger.flatten", {{"realCopies", true}});
	CHECK(groups("midiParts") == std::vector<ObjectId>{0, 0, 0});
	CHECK(groups("audioParts") == std::vector<ObjectId>{0, 0, 0});
}

TEST_CASE("flatten to new projects: source, destination and the naming options", "[integration]")
{
	// The flatten options' Source and Destination (reference manual pp. 408-409): source current, checked (chains) or
	// all, destination current (only with source current) or newProject, which saves a copy of the project flattened
	// per chain as a .dawproject file, named after the project, or with the naming options after the chain.
	const gnubase::test::TempDir dir;
	Song song;
	song.addAudio(dir);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.b}}, {{"event", song.a}, {"repeats", 2}}}}});
	const ObjectId shortChain = idOf(run(song.client, "arranger.addChain", {{"name", "Short"}}), "chain");
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.a}}}}});
	const ObjectId firstChain = run(song.client, "arranger.get").at("chains")[0].at("id").get<ObjectId>();
	run(song.client, "arranger.setMode", {{"chain", firstChain}}); // Chain 1 active again
	run(song.client, "project.save", {{"path", (dir.path() / "Song.dawproject").u8string()}});
	const Json before = run(song.client, "project.get").at("audioEvents");

	// What doesn't go together is refused.
	CHECK(reject(song.client, "arranger.flatten", {{"source", "all"}, {"destination", "current"}}) ==
		"Current Project as the destination goes with Current Chain as the source");
	CHECK(reject(song.client, "arranger.flatten", {{"source", "current"}, {"chains", {shortChain}}}) ==
		"chains goes with source checked");
	CHECK(reject(song.client, "arranger.flatten", {{"source", "all"}, {"chain", shortChain}}) ==
		"chain goes with source current");
	CHECK(reject(song.client, "arranger.flatten", {{"destination", "current"}, {"useChainName", true}}) ==
		"the new project options go with destination newProject: useChainName");
	CHECK(reject(song.client, "arranger.flatten", {{"source", "checked"}, {"destination", "newProject"}}) ==
		"no chains checked");
	CHECK(reject(song.client, "arranger.flatten",
			  {{"source", "checked"}, {"destination", "newProject"}, {"chains", {999}}}) == "no arranger chain 999");
	const ObjectId emptyChain = idOf(run(song.client, "arranger.addChain", {{"name", "Empty"}}), "chain");
	CHECK(reject(song.client, "arranger.flatten",
			  {{"source", "checked"}, {"destination", "newProject"}, {"chains", {emptyChain}}}) ==
		"the arranger chain is empty");
	run(song.client, "arranger.removeChain"); // removes the active Empty chain
	const Json historyBefore = run(song.client, "history.get");

	// Source current, destination new project, Use Chain Name: one new file next to the project, this project
	// unchanged, no undo step.
	const Json result = run(song.client, "arranger.flatten", {{"destination", "newProject"}, {"useChainName", true}});
	REQUIRE(result.at("projects").size() == 1);
	CHECK(fileName(result.at("projects")[0]) == "Chain 1.dawproject");
	CHECK(result.at("projects")[0].at("name") == "Chain 1");
	CHECK(result.at("projects")[0].at("chain") == firstChain);
	CHECK(result.at("start") == 2000);
	CHECK(result.at("end") == 3700);
	CHECK(std::filesystem::exists(result.at("projects")[0].at("file").get<std::string>()));
	CHECK(run(song.client, "project.get").at("audioEvents") == before);
	CHECK(run(song.client, "history.get") == historyBefore);
	CHECK(run(song.client, "arranger.get").at("chains").size() == 2);

	// The new project is the chain flattened: B, A, A from the chain's start on, the arranger track gone.
	{
		Engine engine;
		Client client{engine};
		run(client, "project.load", {{"path", result.at("projects")[0].at("file")}});
		CHECK(run(client, "arranger.get").at("track") == 0);
		CHECK(run(client, "project.get").at("name") == "Chain 1");
		CHECK(run(client, "project.get").at("media").size() == 1); // the media went in with the file
		std::vector<int64_t> positions;
		const Json loaded = run(client, "project.get");
		for (const Json& event : loaded.at("audioEvents"))
			positions.push_back(event.at("position").get<int64_t>());
		std::sort(positions.begin(), positions.end());
		CHECK(positions == std::vector<int64_t>{900, 1900, 2000, 2400, 2500, 3100});
	}

	// All chains, each into its own new project, Append Chain Name.
	const Json all = run(
		song.client, "arranger.flatten", {{"source", "all"}, {"destination", "newProject"}, {"appendChainName", true}});
	REQUIRE(all.at("projects").size() == 2);
	CHECK(fileName(all.at("projects")[0]) == "Song Chain 1.dawproject");
	CHECK(fileName(all.at("projects")[1]) == "Song Short.dawproject");
	CHECK(all.at("start") == 2000); // the first chain's range

	// Add Number: the new projects named after the old one with a number.
	const Json numbered =
		run(song.client, "arranger.flatten", {{"source", "all"}, {"destination", "newProject"}, {"addNumber", true}});
	REQUIRE(numbered.at("projects").size() == 2);
	CHECK(fileName(numbered.at("projects")[0]) == "Song 1.dawproject");
	CHECK(fileName(numbered.at("projects")[1]) == "Song 2.dawproject");

	// Without a naming option the project's own file has the plain name, so a number goes on.
	const Json plain = run(song.client, "arranger.flatten", {{"destination", "newProject"}});
	REQUIRE(plain.at("projects").size() == 1);
	CHECK(fileName(plain.at("projects")[0]) == "Song 3.dawproject");

	// Checked chains: only those, and the result says which chain each project flattened.
	const Json checked = run(song.client, "arranger.flatten",
		{{"source", "checked"}, {"chains", {shortChain}}, {"destination", "newProject"}, {"useChainName", true}});
	REQUIRE(checked.at("projects").size() == 1);
	CHECK(fileName(checked.at("projects")[0]) == "Short.dawproject");
	CHECK(checked.at("projects")[0].at("chain") == shortChain);
	CHECK(checked.at("start") == 1000); // the Short chain: A once
	CHECK(checked.at("end") == 1600);
}

TEST_CASE("flatten to a new project leaves the open project as it is; opening the file is the UI's open path",
	"[integration]")
{
	// The engine command writes the new files and says what they are, but doesn't open one: with one open project,
	// replacing it asks about unsaved changes first, which is the UI's open path (ProjectFiles::unlessUnsaved), not
	// the engine's.
	const gnubase::test::TempDir dir;
	Song song;
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.b}}, {{"event", song.a}, {"repeats", 2}}}}});
	const std::string projectFile = (dir.path() / "Song.dawproject").u8string();
	run(song.client, "project.save", {{"path", projectFile}});
	const Json historyBefore = run(song.client, "history.get");
	const Json result = run(
		song.client, "arranger.flatten", {{"destination", "newProject"}, {"useChainName", true}, {"keepTrack", true}});
	REQUIRE(result.at("projects").size() == 1);
	const std::string file = result.at("projects")[0].at("file").get<std::string>();
	CHECK(std::filesystem::exists(file));
	// The open project stays as it is: its file, its chain, no undo step of this command.
	CHECK(run(song.client, "project.location").at("file") == projectFile);
	CHECK(run(song.client, "arranger.get").at("chains").size() == 1);
	CHECK(run(song.client, "history.get") == historyBefore);
	// The new file holds the chain flattened, with the arranger track kept.
	{
		Engine engine;
		Client client{engine};
		run(client, "project.load", {{"path", file}});
		CHECK(run(client, "project.get").at("name") == "Chain 1");
		const Json arranger = run(client, "arranger.get");
		CHECK(arranger.at("track") != 0); // Keep Arranger Track
		REQUIRE(arranger.at("events").size() == 3);
		CHECK(arranger.at("events")[0].at("start") == 2000);
		CHECK(arranger.at("events")[2].at("start") == 3100);
	}
}

TEST_CASE("flatten to a new project needs a folder when the project has no file", "[integration]")
{
	Engine engine;
	Client client{engine};
	const ObjectId a = idOf(run(client, "arranger.add", {{"position", 1000}, {"end", 1600}}), "event");
	run(client, "arranger.setChain", {{"steps", {{{"event", a}}}}});
	// No file and no settings folder: the folder has to be given.
	CHECK(reject(client, "arranger.flatten", {{"destination", "newProject"}}) ==
		"the project has no file yet: give folder for the new projects");
	const gnubase::test::TempDir dir;
	const Json result = run(client, "arranger.flatten",
		{{"destination", "newProject"}, {"folder", dir.path().u8string()}, {"useChainName", true}});
	REQUIRE(result.at("projects").size() == 1);
	CHECK(fileName(result.at("projects")[0]) == "Chain 1.dawproject"); // Use Chain Name: the chain is "Chain 1"
	CHECK(std::filesystem::exists(dir.path() / "Chain 1.dawproject"));
	CHECK(run(client, "arranger.get").at("chains").size() == 1); // this project keeps its chain
}

TEST_CASE("transport.play while playing ends a Repeat Forever loop", "[integration]")
{
	const gnubase::test::TempDir dir;
	Song song(100);
	song.addAudio(dir);
	run(song.client, "arranger.setChain",
		{{"steps", {{{"event", song.a}, {"mode", "repeatForever"}}, {{"event", song.b}}}}});
	run(song.client, "arranger.setMode", {{"mode", true}});
	run(song.client, "transport.locate", {{"position", 1000}}); // in A, the Forever step 0
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 700}}); // A (1000-1600) loops: repeat 1 at 1100
	CHECK(run(song.client, "transport.get").at("arranger").at("step") == 0);
	CHECK(run(song.client, "transport.get").at("arranger").at("repeat") == 1);

	// Play once again while it loops: the next step takes over (reference manual p. 407), at once with no jump mode.
	run(song.client, "transport.play");
	CHECK(run(song.client, "transport.get").at("arranger").at("step") == 1);
	CHECK(run(song.client, "transport.get").at("position") == 2000); // B's start

	// A Forever step that is the last one: Play goes on past the chain, linearly from where playback is.
	run(song.client, "transport.stop");
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.a}, {"mode", "repeatForever"}}}}});
	run(song.client, "transport.locate", {{"position", 1000}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 700}}); // A loops: repeat 1 at 1100
	CHECK(run(song.client, "transport.get").at("arranger").at("step") == 0);
	run(song.client, "transport.play"); // ends the loop: past the chain
	CHECK(run(song.client, "transport.get").at("arranger").at("step") == -1);
	run(song.client, "audio.render", {{"frames", 600}}); // linear from 1100, not looping back to 1000
	CHECK(run(song.client, "transport.get").at("position") == 1700);
}

TEST_CASE("transport.play keeps a triggered event that isn't in the chain", "[integration]")
{
	Song song(100);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.a}}}}}); // the chain has only A
	run(song.client, "arranger.setMode", {{"mode", true}});
	run(song.client, "transport.locate", {{"position", 2000}});
	run(song.client, "arranger.trigger", {{"event", song.b}}); // B loops, and isn't a step of the chain
	CHECK(run(song.client, "transport.get").at("arranger").at("event") == song.b);
	CHECK(run(song.client, "transport.get").at("arranger").at("step") == -1);
	// Play keeps the looping event instead of replacing it with the chain's first step.
	run(song.client, "transport.play");
	CHECK(run(song.client, "transport.get").at("arranger").at("event") == song.b);
	CHECK(run(song.client, "transport.get").at("arranger").at("step") == -1);
	CHECK(run(song.client, "transport.get").at("position") == 2000);
}

TEST_CASE("a step chosen while playing still takes over after a step is inserted before it", "[integration]")
{
	const gnubase::test::TempDir dir;
	Song song(100);
	song.addAudio(dir);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.a}}, {{"event", song.b}}}}}); // A, B
	run(song.client, "arranger.setMode", {{"mode", true}, {"jumpMode", "end"}});
	run(song.client, "transport.locate", {{"position", 1000}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 100}});  // in A, at 1100
	run(song.client, "arranger.goToStep", {{"step", 1}}); // B waits for the end of A
	// A step is inserted before the one waiting, so its index moves from 1 to 2.
	run(song.client, "arranger.setChain",
		{{"steps", {{{"event", song.a}}, {{"event", song.a}}, {{"event", song.b}}}}}); // A, A, B
	run(song.client, "audio.render", {{"frames", 900}});
	// A ends at 1600 and the chosen step takes over there, by its event: B plays, not the second A the old index
	// now names.
	checkOutput(song, path({{1000, 1600}, {2000, 2400}}, 1000));
	CHECK(run(song.client, "transport.get").at("arranger").at("step") == 2);
	CHECK(run(song.client, "transport.get").at("position") == 2400);
}

TEST_CASE("a cue between two plan generations keeps the chain playing", "[integration]")
{
	const gnubase::test::TempDir dir;
	Song song;
	song.addAudio(dir);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.b}}, {{"event", song.a}, {"repeats", 2}}}}});
	run(song.client, "arranger.setMode", {{"mode", true}});
	run(song.client, "transport.play");                  // from the cursor at 0, outside the chain: at B
	run(song.client, "audio.render", {{"frames", 300}}); // in B, at 2300
	// A real plan change between two rendered blocks: the next block's cue falls between the generations and walks
	// the plan the transport's state means, and the block adopts the new plan at the step it plays, by its event.
	run(song.client, "arranger.setChain",
		{{"steps", {{{"event", song.a}}, {{"event", song.b}}, {{"event", song.a}, {"repeats", 2}}}}}); // A, B, A A
	run(song.client, "audio.render", {{"frames", 900}});
	checkOutput(song, path({{2000, 2500}, {1000, 1600}, {1000, 1100}}, 1200));
	CHECK(run(song.client, "transport.get").at("arranger").at("step") == 2); // B moved from 0 to 1, A's repeats play
	CHECK(run(song.client, "transport.get").at("arranger").at("repeat") == 1);
	CHECK(run(song.client, "transport.get").at("position") == 1100);
}

TEST_CASE("chain edits without a block between them keep the step playing", "[integration]")
{
	const gnubase::test::TempDir dir;
	Song song;
	song.addAudio(dir);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.b}}, {{"event", song.a}, {"repeats", 2}}}}});
	run(song.client, "arranger.setMode", {{"mode", true}});
	run(song.client, "transport.play");                  // from the cursor at 0, outside the chain: at B
	run(song.client, "audio.render", {{"frames", 100}}); // in B, at 2100

	SECTION("two rebuilds back to back")
	{
		run(song.client, "arranger.setChain",
			{{"steps", {{{"event", song.a}, {"repeats", 2}}, {{"event", song.b}}}}}); // A A, B: B moves to 1
		run(song.client, "arranger.setChain",
			{{"steps", {{{"event", song.a}, {"repeats", 2}}, {{"event", song.b}}, {{"event", song.a}}}}});
		run(song.client, "audio.render", {{"frames", 100}}); // one block adopts the newest of them
		// B is found again by its event, not the A its old index names in the new chain.
		CHECK(run(song.client, "transport.get").at("arranger").at("step") == 1);
		CHECK(run(song.client, "transport.get").at("position") == 2200);
		run(song.client, "arranger.setChain",
			{{"steps", {{{"event", song.b}}, {{"event", song.a}, {"repeats", 2}}, {{"event", song.a}}}}});
		run(song.client, "audio.render", {{"frames", 100}});
		CHECK(run(song.client, "transport.get").at("arranger").at("step") == 0); // B moved back to 0
		CHECK(run(song.client, "transport.get").at("position") == 2300);
	}
	SECTION("129 plan changes with no block between them")
	{
		// More plans than the transport's published generation used to count, none of them played: the audio thread
		// remaps by its state's events, and the plan the state walks stays the cue state's previous one (#885).
		for (int i = 0; i < 129; ++i)
			run(song.client, "arranger.setChain",
				{{"steps", {{{"event", song.a}, {"repeats", 2 + (i % 2)}}, {{"event", song.b}}}}});
		run(song.client, "arranger.setChain",
			{{"steps", {{{"event", song.a}, {"repeats", 2}}, {{"event", song.b}}}}}); // A A, B at last
		run(song.client, "audio.render", {{"frames", 100}}); // the first block after all of them
		CHECK(run(song.client, "transport.get").at("arranger").at("step") == 1);
		CHECK(run(song.client, "transport.get").at("position") == 2200);
		run(song.client, "audio.render", {{"frames", 400}}); // B ends and playback goes on past the chain
		checkOutput(song, path({{2000, 2600}}, 600));
		CHECK(run(song.client, "transport.get").at("arranger").at("step") == -1);
	}
}

TEST_CASE(
	"with the start mode cycleStart a left locator outside the chain starts at the chain's first step", "[integration]")
{
	const gnubase::test::TempDir dir;
	Song song(100);
	song.addAudio(dir);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.b}}, {{"event", song.a}}}}}); // B, A
	run(song.client, "arranger.setMode", {{"mode", true}});
	// The cursor is in A, but playback starts at the left locator (startMode cycleStart), which is outside the chain.
	run(song.client, "transport.set", {{"left", 3000}, {"startMode", "cycleStart"}});
	run(song.client, "transport.locate", {{"position", 1200}});
	run(song.client, "transport.play");
	CHECK(run(song.client, "transport.get").at("position") == 2000); // the chain's first step, not the left locator
	CHECK(run(song.client, "transport.get").at("arranger").at("step") == 0);
	run(song.client, "audio.render", {{"frames", 1200}});
	checkOutput(song, path({{2000, 2500}, {1000, 1600}, {1600, 1700}}, 1200));
}

TEST_CASE("with the start mode cycleStart a left locator inside the chain keeps the step holding it", "[integration]")
{
	const gnubase::test::TempDir dir;
	Song song(100);
	song.addAudio(dir);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.b}}, {{"event", song.a}}}}}); // B, then A
	run(song.client, "arranger.setMode", {{"mode", true}});
	// The cursor is in B, but playback starts at the left locator, which the step of A holds.
	run(song.client, "transport.set", {{"left", 1200}, {"startMode", "cycleStart"}});
	run(song.client, "transport.locate", {{"position", 2200}});
	run(song.client, "transport.play");
	CHECK(run(song.client, "transport.get").at("position") == 1200); // the left locator, not the cursor
	run(song.client, "audio.render", {{"frames", 200}});
	CHECK(run(song.client, "transport.get").at("arranger").at("step") == 1); // A's step plays
	CHECK(run(song.client, "transport.get").at("position") == 1400);
	run(song.client, "audio.render", {{"frames", 300}});
	checkOutput(song, path({{1200, 1600}, {1600, 1700}}, 500)); // A, then on after the chain
}

TEST_CASE("transport.get reports no arranger step while the plan doesn't play", "[integration]")
{
	Song song(100);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.a}}, {{"event", song.b}}}}});
	run(song.client, "arranger.setMode", {{"mode", true}});
	CHECK(run(song.client, "arranger.goToStep", {{"step", 1}}).at("arranger").at("step") == 1);
	run(song.client, "arranger.setMode", {{"mode", false}}); // arranger mode off: the step playing is stale
	Json arranger = run(song.client, "transport.get").at("arranger");
	CHECK(arranger.at("step") == -1);
	CHECK(arranger.at("event") == 0);
	// Arranger mode on with an empty chain plays nothing either.
	run(song.client, "arranger.setMode", {{"mode", true}});
	run(song.client, "arranger.setChain", {{"steps", Json::array()}});
	CHECK(run(song.client, "transport.get").at("arranger").at("step") == -1);
}

TEST_CASE("repeats loaded from a file are capped at 999 and raised to 1", "[integration]")
{
	Engine engine;
	Client client{engine};
	run(client, "track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
	const ObjectId a = idOf(run(client, "arranger.add", {{"position", 0}, {"end", 1000}}), "event");
	const ObjectId b = idOf(run(client, "arranger.add", {{"position", 1000}, {"end", 2000}}), "event");
	run(client, "arranger.setChain", {{"steps", {{{"event", a}, {"repeats", 2}}, {{"event", b}, {"repeats", 3}}}}});
	Json saved = run(client, "project.get");
	// A file from another application, with repeats outside the 1 to 999 arranger.setChain enforces.
	saved["arranger"]["chains"][0]["steps"][0]["repeats"] = 5000;
	saved["arranger"]["chains"][0]["steps"][1]["repeats"] = 0;
	const Project loaded = projectFromJson(saved);
	REQUIRE(loaded.arranger.chains.size() == 1);
	REQUIRE(loaded.arranger.chains[0].steps.size() == 2);
	CHECK(loaded.arranger.chains[0].steps[0].repeats == 999);
	CHECK(loaded.arranger.chains[0].steps[1].repeats == 1);
}

namespace
{
	// The result of a command that runs as a job.
	Json runJob(Client& client, const std::string& command, Json parameters)
	{
		const Json started = run(client, command, std::move(parameters));
		const Json job = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		INFO(command << ": " << job.dump());
		REQUIRE(job.at("state") == "done");
		return job.at("result");
	}

	// Interleaved stereo samples against the ramp at the positions they should have.
	void checkStereo(const Song& song, const std::vector<float>& samples, const std::vector<int64_t>& played)
	{
		std::vector<float> expected;
		for (const int64_t position : played)
			expected.insert(expected.end(), 2, song.expected(position));
		REQUIRE(samples.size() == expected.size());
		const auto wrong = std::mismatch(samples.begin(), samples.end(), expected.begin());
		INFO("the first wrong sample is " << (wrong.first - samples.begin()));
		CHECK(wrong.first == samples.end());
	}

	void checkFile(const Song& song, const Json& path, const std::vector<int64_t>& played)
	{
		const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path.get<std::string>());
		REQUIRE(reader->info().channels == 2);
		std::vector<float> samples(static_cast<size_t>(reader->info().frames) * 2);
		REQUIRE(reader->read(samples.data(), samples.size() / 2) == samples.size() / 2);
		checkStereo(song, samples, played);
	}
}

TEST_CASE("exports in arranger mode render the timeline range, not the chain (#2948)", "[integration]")
{
	const gnubase::test::TempDir dir;
	Song song;
	song.addAudio(dir);
	// The range has both events. The chain leaves out the one it starts in, or plays it twice.
	const bool outside = GENERATE(true, false);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", outside ? song.b : song.a}, {"repeats", 2}}}}});
	run(song.client, "arranger.setMode", {{"mode", true}});
	const Json busses = run(song.client, "project.get").at("busses");
	const auto main =
		std::find_if(busses.begin(), busses.end(), [](const Json& bus) { return bus.at("mainMix") == true; });
	REQUIRE(main != busses.end());
	const Json settings = {{"folder", dir.path().u8string()}, {"name", "range"}, {"start", 1000}, {"end", 2600},
		{"channels", {main->at("id")}}, {"sampleFormat", "float32"}};
	const std::vector<int64_t> timeline = path({{1000, 2600}}, 1600);
	checkFile(song, runJob(song.client, "mixdown.export", settings).at("files").at(0).at("path"), timeline);

	run(song.client, "mixdown.queueAdd", {{"settings", settings}});
	const Json queued = runJob(song.client, "mixdown.queueExport", Json::object());
	checkFile(song, queued.at("entries").at(0).at("files").at(0).at("path"), timeline);
}

TEST_CASE("a freeze and a render in place in arranger mode hold the timeline's audio (#2948)", "[integration]")
{
	const gnubase::test::TempDir dir;
	Song song;
	song.addAudio(dir);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.b}}, {{"event", song.a}, {"repeats", 2}}}}});
	run(song.client, "arranger.setMode", {{"mode", true}});
	const Json rendered = runJob(song.client, "track.renderInPlace", {{"tracks", {song.audioTrack}}});
	INFO(rendered.dump());
	const Json project = run(song.client, "project.get");
	const Json& media = project.at("media").back();
	REQUIRE(media.at("id") == rendered.at("media").at(0));
	checkFile(song, media.at("path"), path({{900, 3400}}, 2500));

	const Json frozen = runJob(song.client, "track.freeze", {{"tracks", {song.audioTrack}}});
	checkFile(song, frozen.at("tracks").at(0).at("frozen").at("path"), path({{0, 3400}}, 3400));
}

TEST_CASE("a quick export writes the active chain once, without a tail (#2948)", "[integration]")
{
	const gnubase::test::TempDir dir;
	Song song;
	song.addAudio(dir);
	// The repeats count, but the repeat modes don't: neither the pause nor the endless step ends the file's chain.
	run(song.client, "arranger.setChain",
		{{"steps",
			{{{"event", song.b}, {"repeats", 2}, {"mode", "pauseAfterRepeats"}},
				{{"event", song.a}, {"mode", "repeatForever"}}, {{"event", song.b}}}}});
	run(song.client, "arranger.setMode", {{"mode", true}});
	const Json request = {{"path", (dir.path() / "quick.wav").u8string()}};
	const Json chain = runJob(song.client, "mixdown.quickExport", request);
	CHECK(chain.at("frames") == 2100);
	checkFile(song, chain.at("path"), path({{2000, 2500}, {2000, 2500}, {1000, 1600}, {2000, 2500}}, 2100));

	run(song.client, "arranger.setMode", {{"mode", false}}); // every event again
	const Json all = runJob(song.client, "mixdown.quickExport", request);
	checkFile(song, all.at("path"), path({{900, 3400}}, 2500));
}

TEST_CASE(
	"the project preview in arranger mode plays the timeline, and playback the chain again (#2948)", "[integration]")
{
	const gnubase::test::TempDir dir;
	Song song;
	song.addAudio(dir);
	run(song.client, "arranger.setChain", {{"steps", {{{"event", song.b}, {"repeats", 2}}, {{"event", song.a}}}}});
	run(song.client, "arranger.setMode", {{"mode", true}});
	run(song.client, "project.setPreviewStart", {{"position", 2000}});
	run(song.client, "project.createPreview");
	const std::string file = (dir.path() / "song.dawproject").u8string();
	run(song.client, "project.save", {{"path", file}});
	const std::optional<DawProjectPreview> preview = readDawProjectPreview(file);
	REQUIRE(preview.has_value());
	if (preview.has_value())
		checkStereo(song, preview->samples, path({{2000, 3400}}, size_t{5} * 48000));

	run(song.client, "audio.reset");
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 1700}});
	checkOutput(song, path({{2000, 2500}, {2000, 2500}, {1000, 1600}}, 1700));
}
