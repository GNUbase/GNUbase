// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/time/timecode.h"

#include <cstdint>

namespace gnubase::engine
{
	// Reads linear timecode (LTC, SMPTE 12M) from the samples of an audio input, forwards and near playing speed: 80
	// bits per frame in biphase mark code, a transition at each bit's start and one more in the middle of a 1. Audio
	// thread; it allocates nothing.
	class LtcReader
	{
	public:
		// The next sample. True where it completes a frame, whose timecode is then in timecode(). The first frame after
		// silence or an error only finds the beginning of the next one.
		bool push(float sample, double sampleRate) noexcept;

		const time::Timecode& timecode() const { return m_timecode; }
		// The frame count, as MIDI timecode numbers them (0 24, 1 25, 2 30 drop, 3 30). LTC only says whether it drops
		// frames, so the others come from how long the frame took: a 25 fps tape that runs over 2% slow counts as 24.
		int code() const { return m_code; }
		// How many samples before the last one pushed the frame ended.
		int64_t age() const { return m_since; }

		void reset() noexcept { *this = LtcReader(); }

	private:
		bool edge(int64_t interval, double sampleRate) noexcept;
		bool bit(bool one, double sampleRate) noexcept;
		bool decode(double sampleRate) noexcept;

		float m_level = 0.0F;    // the signal's peak, falling slowly
		bool m_high = false;     // the half of the wave the signal is in
		bool m_positive = false; // the last sample's sign
		int64_t m_since = 0;     // samples since the last transition
		int64_t m_crossing = 0;  // the samples of m_since at which the sign last changed
		bool m_half = false;     // the first half of a 1 has come in
		uint64_t m_data = 0;     // the last 80 bits: the frame's bits 0 to 63, bit 0 lowest ...
		uint32_t m_sync = 0;     // ... and its bits 64 to 79, the sync word
		bool m_synced = false;   // m_bits and m_length count from a sync word's end
		int m_bits = 0;
		int64_t m_length = 0; // in samples
		time::Timecode m_timecode;
		int m_code = -1;
	};
}
