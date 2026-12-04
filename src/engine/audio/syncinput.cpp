// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/syncinput.h"

#include <cmath>
#include <cstdlib>

namespace gnubase::engine
{
	namespace
	{
		// The frame rate of an MTC frame count (0 24, 1 25, 2 30 drop, 3 30): pulled down if the project's is.
		time::FrameRate rateOf(int code, time::FrameRate project) noexcept
		{
			int fps = 30;
			if (code == 0)
				fps = 24;
			else if (code == 1)
				fps = 25;
			const bool drop = code == 2;
			const int counted = project.framesPerSecond > 30 ? project.framesPerSecond / 2 : project.framesPerSecond;
			return {fps, project.pullDown && counted == fps && project.dropFrame == drop, drop};
		}

		double quartersPerSecond(time::FrameRate rate) noexcept
		{
			return rate.framesPerSecond * 4.0 * 1000.0 / (rate.pullDown ? 1001.0 : 1000.0);
		}
	}

	void SyncFollower::reset() noexcept
	{
		*this = SyncFollower{};
	}

	void SyncFollower::receive(uint8_t data, int64_t at, time::FrameRate projectRate) noexcept
	{
		const int piece = data >> 4;
		m_last = at;
		if (piece != (m_piece + 1) % 8)
		{
			// Out of order (a lost message, timecode running backwards): wait for the next piece 0.
			m_run = 0;
			m_known = false;
			m_piece = -1;
			if (piece != 0)
				return;
		}
		m_nibbles.at(static_cast<size_t>(piece)) = data & 0xF;
		m_piece = piece;
		++m_run;
		if (m_known)
			++m_quarter;
		if (piece != 7)
			return;
		const int code = (m_nibbles[7] >> 1) & 3;
		const time::FrameRate rate = rateOf(code, projectRate);
		time::Timecode timecode;
		timecode.frames = m_nibbles[0] | (m_nibbles[1] << 4);
		timecode.seconds = m_nibbles[2] | (m_nibbles[3] << 4);
		timecode.minutes = m_nibbles[4] | (m_nibbles[5] << 4);
		timecode.hours = m_nibbles[6] | ((m_nibbles[7] & 1) << 4);
		// The pieces carry the frame that piece 0 began; this is piece 7, a quarter frame before the next one.
		const int64_t quarter = (time::toFrameNumber(timecode, rate) * 4) + 7;
		if (m_known && (quarter != m_quarter || code != m_code))
			m_run = 8; // a jump or another frame count: the run starts with this timecode
		m_quarter = quarter;
		m_known = true;
		m_code = code;
	}

	time::Samples SyncFollower::follow(const audio::MidiBuffer& timecode, int64_t blockStart, uint32_t frames,
		uint32_t latency, bool playing, time::Samples position, double sampleRate, time::FrameRate projectRate,
		double startTime, const FollowOptions& options) noexcept
	{
		if (blockStart < m_block) // a newly opened device counts its frames from 0 again
			reset();
		m_block = blockStart;
		uint32_t offset = 0;
		bool received = false;
		for (const audio::MidiMessage& message : timecode)
		{
			if (message.bytes[0] != 0xF1 || message.size < 2 || blockStart + message.offset < m_ignoreUntil)
				continue;
			receive(message.bytes[1], blockStart + message.offset, projectRate);
			offset = message.offset;
			received = true;
		}
		const time::FrameRate rate = rateOf(m_code < 0 ? 1 : m_code, projectRate);
		const double perQuarter = sampleRate / quartersPerSecond(rate);
		const auto stop = [&]
		{
			const int64_t ignoreUntil = blockStart + std::llround(options.inhibitRestartMs * sampleRate / 1000.0);
			reset();
			m_ignoreUntil = ignoreUntil;
			m_block = blockStart;
		};
		if (m_locked)
		{
			if (!playing) // stopped here: the timecode has to lock again
			{
				stop();
				return g_keep;
			}
			if (static_cast<double>(blockStart - m_last) > options.dropOutFrames * 4.0 * perQuarter ||
				(options.detectRateChanges && m_code != m_lockedCode))
			{
				stop();
				return g_stop;
			}
		}
		if (!received || !m_known)
			return g_keep;
		const int64_t target =
			std::llround(((static_cast<double>(m_quarter) / quartersPerSecond(rate)) - startTime) * sampleRate) +
			(frames - offset) + latency;
		if (!m_locked)
		{
			if (m_run < int64_t{4} * options.lockFrames || target < 0)
				return g_keep;
			m_locked = true;
			m_lockedCode = m_code;
			return target;
		}
		// Locked: a jump of the timecode, or a drift of more than a frame, moves playback to it.
		return static_cast<double>(std::llabs(target - position)) > 4.0 * perQuarter ? target : g_keep;
	}
}
