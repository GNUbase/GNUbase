// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/hosttime.h"
#include "platform/midi/queueclock.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <random>
#include <vector>

using gnubase::HostTime;
using gnubase::midi::QueueClock;

namespace
{
	constexpr HostTime g_us = 1000;
	constexpr HostTime g_ms = 1000000;
	constexpr HostTime g_second = 1000000000;
	constexpr HostTime g_start = 5000 * g_second; // the host time at which the queue started

	// A clock whose queue is off by some time from the one started at g_start.
	void readAt(QueueClock& clock, HostTime now, HostTime off = 0)
	{
		clock.read(now - g_us, now - g_start + off, now + g_us);
	}
}

TEST_CASE("messages due at the same time get the same queue time, whenever they are sent", "[unit]")
{
	QueueClock clock;
	readAt(clock, g_start);
	const HostTime due = g_start + (20 * g_ms);
	const HostTime first = clock.schedule(due, g_start);
	CHECK(first == 20 * g_ms);
	for (HostTime now = g_start; now < due; now += 100 * g_us)
	{
		// The readings jitter, and one thread lost the processor in the middle of it.
		clock.read(now - g_us, now - g_start + (((now / g_us) % 300) * g_us), now);
		clock.read(now - (10 * g_ms), now - g_start - (9 * g_ms), now);
		CHECK(clock.schedule(due, now) == first);
	}
}

TEST_CASE("a message due before one sent earlier keeps its own time", "[unit]")
{
	QueueClock clock;
	readAt(clock, g_start);
	const HostTime far = clock.schedule(g_start + (60 * g_second), g_start);
	const HostTime near = clock.schedule(g_start + (5 * g_ms), g_start);
	CHECK(far == 60 * g_second);
	CHECK(near == 5 * g_ms);
	CHECK(clock.schedule(g_start + (60 * g_second), g_start + g_ms) == far);
}

TEST_CASE("late messages stay behind what was due before them and ahead of what is due after them", "[unit]")
{
	QueueClock clock;
	readAt(clock, g_start);
	// With nothing in the queue they have a time that has passed, so they leave at once.
	CHECK(clock.schedule(g_start - g_ms, g_start) == 0);

	const HostTime queued = clock.schedule(g_start + g_ms, g_start);
	// The queue's timer may not have come to that message yet: the same time puts a late one right behind it.
	const HostTime now = g_start + g_ms + (10 * g_us);
	CHECK(clock.schedule(g_start - g_ms, now) == queued);
	CHECK(clock.schedule(now, now) == queued);

	// With a message in the queue that is due later, a late one gets the time of now: ahead of that one, and behind
	// what was due until now.
	const HostTime later = clock.schedule(g_start + (9 * g_ms), now);
	const HostTime late = clock.schedule(g_start, now + g_us);
	CHECK(late >= queued);
	CHECK(late <= now + g_us - g_start);
	CHECK(late < later);
	CHECK(clock.schedule(now + (2 * g_us), now + g_us) >= late);
}

TEST_CASE("the queue clock follows drift once the messages scheduled before it are due", "[unit]")
{
	for (const HostTime off : {-3 * g_ms, 3 * g_ms})
	{
		INFO("off by " << off);
		QueueClock clock;
		readAt(clock, g_start);
		const HostTime due = g_start + (20 * g_ms);
		const HostTime first = clock.schedule(due, g_start);
		readAt(clock, g_start + g_ms, off);
		CHECK(clock.schedule(due, g_start + g_ms) == first);
		CHECK(clock.schedule(due - g_ms, g_start + g_ms) == first - g_ms);
		// Right after the last one the times don't go back, further on they follow the queue's clock.
		CHECK(clock.schedule(due + g_us, g_start + g_ms) >= first);
		CHECK(clock.schedule(due + (10 * g_ms), g_start + g_ms) == first + (10 * g_ms) + off);
		// Another correction waits as long as messages may still come for both parts of the mapping.
		readAt(clock, g_start + (2 * g_ms), 2 * off);
		CHECK(clock.schedule(due, g_start + (2 * g_ms)) == first);
		CHECK(clock.schedule(due + (10 * g_ms), g_start + (2 * g_ms)) == first + (10 * g_ms) + off);
		readAt(clock, due + g_ms, 2 * off);
		CHECK(clock.schedule(due + (30 * g_ms), due + g_ms) == first + (30 * g_ms) + (2 * off));
	}
}

TEST_CASE("a restarted queue starts the mapping over", "[unit]")
{
	QueueClock clock;
	readAt(clock, g_start);
	const HostTime now = g_start + (100 * g_second);
	readAt(clock, now);
	clock.schedule(now + (50 * g_ms), now);
	clock.read(now, 0, now + g_us); // the queue's time is back at 0, and what it held is gone
	CHECK(clock.schedule(now - g_ms, now + g_us) == 0);
	CHECK(std::abs(clock.schedule(now + (10 * g_ms), now + g_us) - (10 * g_ms)) <= g_us);
}

// Any mix of due times and drift: what the queue still holds and what is sent later come out in the order of their due
// times, and in the order they were sent where those are the same.
TEST_CASE("no reading of the queue's clock swaps messages", "[unit]")
{
	struct Sent
	{
		HostTime due; // the time it was sent, for a late one
		HostTime time;
	};
	for (const uint32_t seed : {1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U})
	{
		INFO("seed " << seed);
		std::mt19937 random(seed); // NOLINT(bugprone-random-generator-seed): the same numbers in every run
		const auto below = [&random](HostTime limit)
		{ return static_cast<HostTime>(random() % static_cast<uint32_t>(limit)); };
		QueueClock clock;
		HostTime now = g_start;
		HostTime off = 0;
		readAt(clock, now);
		std::vector<Sent> held;
		size_t swapped = 0;
		size_t wrong = 0;
		for (int i = 0; i < 5000; ++i)
		{
			now += below(400 * g_us);
			if (below(20) == 0)
				off += below(8 * g_ms) - (4 * g_ms);
			clock.read(now - below(50 * g_us), now - g_start + off, now);
			// Mostly on a coarse grid, so that many are due at the same time; some are late.
			HostTime due = (((now / g_ms) + below(12)) * g_ms) - (2 * g_ms);
			if (below(100) == 0)
				due += 40 * g_ms;
			const HostTime time = clock.schedule(due, now);
			due = std::max(due, now);
			held.erase(std::remove_if(
						   held.begin(), held.end(), [now](const Sent& sent) { return sent.due < now - (20 * g_ms); }),
				held.end());
			for (const Sent& sent : held)
				if (sent.due <= due ? time < sent.time : time > sent.time)
					++swapped;
			// No further from its place than the clock has moved while messages were in the queue.
			if (due > now && std::abs(time - (due - g_start + off)) > 60 * g_ms)
				++wrong;
			held.push_back({due, time});
		}
		CHECK(swapped == 0);
		CHECK(wrong == 0);
	}
}
