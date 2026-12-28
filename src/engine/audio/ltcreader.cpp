// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/ltcreader.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace gnubase::engine
{
	namespace
	{
		constexpr float g_silence = 0.001F; // -60 dBFS: quieter than this is no timecode
		constexpr uint32_t g_syncWord = 0xBFFC;
		constexpr int g_frameBits = 80;
	}

	bool LtcReader::push(float sample, double sampleRate) noexcept
	{
		++m_since;
		// The peak falls by about two thirds in 20 ms, half a frame, so that it follows a fading tape.
		m_level = std::max(std::abs(sample), m_level * static_cast<float>(1.0 - (50.0 / sampleRate)));
		if (!(m_level >= g_silence)) // not a number either
		{
			reset();
			return false;
		}
		if (const bool positive = sample > 0.0F; positive != m_positive)
		{
			m_positive = positive;
			m_crossing = m_since;
		}
		// A transition counts once the signal is well in the other half of the wave, from where it crossed zero, so
		// noise around zero makes none.
		const float threshold = m_level * 0.25F;
		if (m_high ? sample >= -threshold : sample <= threshold)
			return false;
		m_high = !m_high;
		const int64_t interval = m_crossing;
		m_since -= m_crossing;
		m_crossing = 0;
		return edge(interval, sampleRate);
	}

	bool LtcReader::edge(int64_t interval, double sampleRate) noexcept
	{
		// A bit at 27 frames per second: at 24 it is 12% longer and at 30 10% shorter, so one length tells whole and
		// half bits apart at every frame rate, with room for a tape that runs fast or slow.
		const double whole = sampleRate / (27.0 * g_frameBits);
		const auto length = static_cast<double>(interval);
		if (length < 0.25 * whole || length > 1.5 * whole)
		{
			m_synced = false;
			m_half = false;
			return false;
		}
		m_length += interval;
		if (length < 0.75 * whole)
		{
			m_half = !m_half;
			return !m_half && bit(true, sampleRate);
		}
		if (m_half) // half a 1 and then a whole bit: the halves were paired wrongly, or one was lost
		{
			m_half = false;
			m_synced = false;
		}
		return bit(false, sampleRate);
	}

	bool LtcReader::bit(bool one, double sampleRate) noexcept
	{
		m_data = (m_data >> 1U) | (static_cast<uint64_t>(m_sync & 1U) << 63U);
		m_sync = (m_sync >> 1U) | (one ? 0x8000U : 0U);
		++m_bits;
		if (m_sync != g_syncWord)
			return false;
		const bool complete = m_synced && m_bits == g_frameBits && decode(sampleRate);
		m_synced = true;
		m_bits = 0;
		m_length = 0;
		return complete;
	}

	bool LtcReader::decode(double sampleRate) noexcept
	{
		const auto field = [this](unsigned from, unsigned bits)
		{ return static_cast<int>((m_data >> from) & ((1U << bits) - 1U)); };
		const auto number = [&field](unsigned units, unsigned tens, unsigned tensBits)
		{ return field(units, 4) + (10 * field(tens, tensBits)); };
		time::Timecode timecode;
		timecode.frames = number(0, 8, 2);
		timecode.seconds = number(16, 24, 3);
		timecode.minutes = number(32, 40, 3);
		timecode.hours = number(48, 56, 2);
		const double fps = sampleRate / static_cast<double>(m_length);
		int code = 3;
		if (field(10, 1) != 0)
			code = 2;
		else if (fps < 24.5)
			code = 0;
		else if (fps < 27.5)
			code = 1;
		constexpr std::array counts{24, 25, 30, 30};
		if (timecode.frames >= counts.at(static_cast<size_t>(code)) || timecode.seconds > 59 || timecode.minutes > 59 ||
			timecode.hours > 23)
			return false;
		m_timecode = timecode;
		m_code = code;
		return true;
	}
}
