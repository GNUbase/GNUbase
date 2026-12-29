// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/syncinput.h"

#include <cmath>
#include <cstdlib>

namespace gnubase::engine
{
	namespace
	{
		double quartersPerSecond(time::FrameRate rate) noexcept
		{
			return rate.framesPerSecond * 4.0 * 1000.0 / (rate.pullDown ? 1001.0 : 1000.0);
		}

		// Whether the message is MTC's full-frame SysEx (F0 7F 7F 01 01 hr mn ss ff F7).
		bool isFullFrame(const audio::MidiMessage& message) noexcept
		{
			return message.size >= 10 && message.bytes[0] == 0xF0 && message.bytes[1] == 0x7F &&
				message.bytes[2] == 0x7F && message.bytes[3] == 0x01 && message.bytes[4] == 0x01 &&
				message.bytes[9] == 0xF7;
		}
	}

	time::FrameRate SyncFollower::rateOf(int code, time::FrameRate project) noexcept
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

	void SyncFollower::reset() noexcept
	{
		m_ltc.reset();
		m_nibbles = {};
		m_piece = -1;
		m_run = 0;
		m_known = false;
		m_quarter = 0;
		m_code = -1;
		m_last = 0;
		m_ignoreUntil = 0;
		m_block = 0;
		m_locked = false;
		m_lockedCode = -1;
		m_target = 0;
		m_chase.reset();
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

	void SyncFollower::receiveFrame(
		const time::Timecode& timecode, int code, int64_t at, time::FrameRate projectRate) noexcept
	{
		// Its end is where the next frame begins.
		const int64_t quarter = (time::toFrameNumber(timecode, rateOf(code, projectRate)) + 1) * 4;
		m_run = m_known && quarter == m_quarter + 4 && code == m_code ? m_run + 4 : 4;
		m_quarter = quarter;
		m_known = true;
		m_code = code;
		m_last = at;
	}

	time::Samples SyncFollower::followLtc(const float* samples, double deviceRate, int64_t blockStart, uint32_t frames,
		uint32_t inputLatency, uint32_t latency, bool playing, time::Samples position, double sampleRate,
		time::FrameRate projectRate, double startTime, const FollowOptions& options) noexcept
	{
		if (blockStart < m_block) // a newly opened device counts its frames from 0 again
			reset();
		m_block = blockStart;
		m_chase.takeAnswers();
		bool received = false;
		for (uint32_t i = 0; samples != nullptr && i < frames; ++i)
		{
			if (!m_ltc.push(samples[i], deviceRate))
				continue;
			const int64_t at = blockStart + i - m_ltc.age();
			if (at < m_ignoreUntil)
				continue;
			receiveFrame(m_ltc.timecode(), m_ltc.code(), at, projectRate);
			received = true;
		}
		return chaseTimecode(received, false, blockStart - m_last + inputLatency + latency, blockStart, frames, playing,
			position, sampleRate, projectRate, startTime, options);
	}

	time::Samples SyncFollower::follow(const audio::MidiBuffer& timecode, int64_t blockStart, uint32_t frames,
		uint32_t latency, bool playing, time::Samples position, double sampleRate, time::FrameRate projectRate,
		double startTime, const FollowOptions& options) noexcept
	{
		if (blockStart < m_block) // a newly opened device counts its frames from 0 again
			reset();
		m_block = blockStart;
		m_chase.takeAnswers();
		uint32_t offset = 0;
		bool received = false;
		bool quarters = false; // quarter frames came in this block
		bool full = false;     // a full frame came in this block
		for (const audio::MidiMessage& message : timecode)
		{
			const int64_t at = blockStart + message.offset;
			if (at < m_ignoreUntil)
				continue;
			if (message.bytes[0] == 0xF1 && message.size >= 2)
			{
				receive(message.bytes[1], at, projectRate);
				offset = message.offset;
				received = true;
				quarters = true;
			}
		}
		// MTC's full-frame SysEx (F0 7F 7F 01 01 hr mn ss ff F7), when no quarter frames came in the same block — they
		// carry the position then, and the full frame beside them would count it twice. A full frame says where the
		// master is now, so it ends the run — only quarter frames count towards the lock — and gives the position
		// without locking: while playback stands, it moves the cursor there. While locked it is ignored altogether:
		// only quarter frames move playback and keep it going, so a master that winds sends no full frames through,
		// and one that stops is left to the drop-out.
		if (!quarters && !m_locked)
		{
			for (const audio::MidiMessage& message : timecode)
			{
				if (!isFullFrame(message))
					continue;
				const int64_t at = blockStart + message.offset;
				if (at < m_ignoreUntil)
					continue;
				const uint8_t hours = message.bytes[5];
				const int code = (hours >> 5) & 3;
				time::Timecode whole;
				whole.hours = hours & 0x1F;
				whole.minutes = message.bytes[6];
				whole.seconds = message.bytes[7];
				whole.frames = message.bytes[8];
				// Where the master is now: the frame's first quarter frame, not the last one's of a timecode.
				const int64_t quarter = time::toFrameNumber(whole, rateOf(code, projectRate)) * 4;
				m_last = at;
				m_piece = 7;
				m_run = 0; // a full frame ends the run: only quarter frames count towards the lock
				m_quarter = quarter;
				m_known = true;
				m_code = code;
				offset = message.offset;
				received = true;
				full = true;
			}
		}
		return chaseTimecode(received, full, full ? 0 : int64_t{frames - offset} + latency, blockStart, frames, playing,
			position, sampleRate, projectRate, startTime, options);
	}

	time::Samples SyncFollower::chaseTimecode(bool received, bool full, int64_t ahead, int64_t blockStart,
		uint32_t frames, bool playing, time::Samples position, double sampleRate, time::FrameRate projectRate,
		double startTime, const FollowOptions& options) noexcept
	{
		const time::FrameRate rate = rateOf(m_code < 0 ? 1 : m_code, projectRate);
		const double perQuarter = sampleRate / quartersPerSecond(rate);
		const auto stop = [&]
		{
			const int64_t ignoreUntil = blockStart + std::llround(options.inhibitRestartMs * sampleRate / 1000.0);
			reset();
			m_ignoreUntil = ignoreUntil;
			m_block = blockStart;
		};
		const bool droppedOut = static_cast<double>(blockStart - m_last) > options.dropOutFrames * 4.0 * perQuarter;
		if (m_locked)
		{
			if (!playing) // stopped here: the timecode has to lock again
			{
				stop();
				return g_keep;
			}
			if (droppedOut || (options.detectRateChanges && m_code != m_lockedCode))
			{
				if (options.detectRateChanges && m_code != m_lockedCode)
					m_rateChange.store((m_lockedCode << 8) | m_code, std::memory_order_release);
				stop();
				return g_stop;
			}
		}
		else if (droppedOut) // it ended before playback started: it doesn't run on to a start any more
		{
			m_known = false;
			m_run = 0;
			m_piece = -1;
		}
		if (!m_known)
		{
			m_chase.clear();
			return g_keep;
		}
		// Where the timecode is at this block's first frame: from the timecode that came in, or one block on
		// from the last block's, as the timecode runs at the audio clock's speed. A full frame says where the master
		// is now, and one from a standing master doesn't run on while the block plays: its position alone is where
		// the cursor goes (g_locate).
		if (received)
			m_target =
				std::llround(((static_cast<double>(m_quarter) / quartersPerSecond(rate)) - startTime) * sampleRate) +
				ahead;
		else
			m_target += frames;
		// Lock, or while locked a jump of the timecode or a drift of more than a frame, moves playback to it. A full
		// frame while playback stands only moves the cursor: it doesn't lock.
		time::Samples to = g_keep;
		if (!m_locked)
		{
			if (m_run >= int64_t{4} * options.lockFrames && m_target >= 0)
				to = m_target;
			else if (full && !playing && m_target >= 0)
				return g_locate; // the cursor goes to the full frame's position, playback doesn't start
		}
		else if (static_cast<double>(std::llabs(m_target - position)) > 4.0 * perQuarter)
		{
			to = m_target;
		}
		if (to == g_keep)
		{
			m_chase.clear();
			return g_keep;
		}
		if (to < 0) // the timecode went before the project's start time: a stop, which needs no cue
		{
			m_chase.clear();
			return to;
		}
		to = m_chase.move(to, frames, sampleRate);
		if (to != g_keep && !m_locked)
		{
			m_locked = true;
			m_lockedCode = m_code;
		}
		return to;
	}
}
