// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/hosttime.h"

#include <algorithm>

namespace gnubase::midi
{
	// Maps host time to the time of a driver's queue, which delivers its events in the order of their absolute times
	// and those of one time in the order they came (the ALSA sequencer's). The two clocks may drift apart, so the
	// mapping follows readings of the queue's clock, but never in a way that swaps messages: of two messages the queue
	// still holds, the one due later never gets the earlier time, and of two that are due at the same time, or late
	// both, the one sent later doesn't either. A message due before one sent earlier still leaves at its own time.
	//
	// So once messages are scheduled, the mapping stays as it is up to the latest due time among them, and a correction
	// counts from there on. Not thread-safe; doesn't allocate, lock or throw.
	class QueueClock
	{
	public:
		// How far the mapping may be off before a reading corrects it.
		static constexpr HostTime g_tolerance = 500000;
		// Further off than this isn't drift: the queue was restarted, which drops what it held.
		static constexpr HostTime g_restarted = 1000000000;

		// Takes a reading of the queue's clock, made between two host times. The first must come before schedule().
		void read(HostTime before, HostTime queueTime, HostTime after) noexcept
		{
			// The offset from host to queue time is between these two: a thread that lost the processor during the
			// reading finds them far apart, and corrects nothing for it.
			const HostTime lowest = queueTime - after;
			const HostTime highest = queueTime - before;
			const HostTime offset = lowest + ((highest - lowest) / 2);
			const HostTime off = std::max({lowest - m_later.offset, m_later.offset - highest, HostTime{0}});
			if (!m_started || off > g_restarted)
			{
				m_started = true;
				m_earlier = m_later = {offset, 0};
				m_bend = m_latestDue = before;
				m_latestTime = 0;
			}
			else if (off > g_tolerance)
			{
				if (m_latestDue > m_bend) // messages were scheduled with the later part
				{
					if (m_bend > after)
						return; // and may be with the earlier one: the next reading after the bend corrects it
					m_earlier = m_later;
					m_bend = m_latestDue;
				}
				m_later = {offset, m_earlier.map(m_bend)};
			}
		}

		// The queue time for a message sent now, which is not before the last reading. One that is late gets a time
		// that has passed, so that it leaves at once, unless the queue still holds one that is due later: then it gets
		// the time of now, which the queue may only reach with its timer's next tick.
		HostTime schedule(HostTime due, HostTime now) noexcept
		{
			if (due <= now)
				return m_latestDue <= now ? m_latestTime : map(now);
			const HostTime time = map(due);
			if (due >= m_latestDue)
			{
				m_latestDue = due;
				m_latestTime = time;
			}
			return time;
		}

	private:
		// A part of the mapping, which never goes below the time the part before it ends with, nor below 0.
		struct Part
		{
			HostTime offset = 0;
			HostTime floor = 0;

			HostTime map(HostTime host) const noexcept { return std::max(floor, host + offset); }
		};

		HostTime map(HostTime host) const noexcept { return (host <= m_bend ? m_earlier : m_later).map(host); }

		bool m_started = false;
		Part m_earlier; // up to m_bend
		Part m_later;
		HostTime m_bend = 0;
		HostTime m_latestDue = 0;  // of the messages scheduled ahead of their time
		HostTime m_latestTime = 0; // the queue time of that one, the latest given
	};
}
