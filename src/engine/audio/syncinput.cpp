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
		m_nibbles = {};
		m_piece = -1;
		m_run = 0;
		m_known = false;
		m_jumped = false;
		m_quarter = 0;
		m_code = -1;
		m_last = 0;
		m_ignoreUntil = 0;
		m_block = 0;
		m_locked = false;
		m_lockedCode = -1;
		m_target = 0;
		m_pending = false;
		m_publish = 0;
		m_horizon = 0;
		m_pendingSequence = 0;
		m_ack = CueAck{};
		publish(0, 0);
		CueAck ack;
		while (m_cueAck.tryPop(ack)) // the audio thread is the queue's consumer; answers from before are stale
		{
		}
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

	void SyncFollower::clearPending() noexcept
	{
		if (m_pending)
		{
			m_pending = false;
			publish(m_target, 0);
		}
	}

	time::Samples SyncFollower::follow(const audio::MidiBuffer& timecode, int64_t blockStart, uint32_t frames,
		uint32_t latency, bool playing, time::Samples position, double sampleRate, time::FrameRate projectRate,
		double startTime, const FollowOptions& options, bool arranging) noexcept
	{
		if (blockStart < m_block) // a newly opened device counts its frames from 0 again
			reset();
		m_block = blockStart;
		CueAck ack;
		while (m_cueAck.tryPop(ack))
			m_ack = ack;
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
		// Where the timecode is at this block's first frame: from the quarter frames that came in, or one block on
		// from the last block's, as the timecode runs at the audio clock's speed. A jump of more than a frame from
		// where it would be is a locate of the master.
		const time::Samples predicted = m_target + frames;
		if (!m_known || !received)
		{
			m_target = predicted;
			if (!m_known)
			{
				clearPending();
				return g_keep;
			}
		}
		else
		{
			m_target =
				std::llround(((static_cast<double>(m_quarter) / quartersPerSecond(rate)) - startTime) * sampleRate) +
				(frames - offset) + latency;
			if (m_locked && static_cast<double>(std::llabs(m_target - predicted)) > 4.0 * perQuarter)
				m_jumped = true;
		}
		// Lock, or while locked a jump of the timecode or a drift of more than a frame, moves playback to it.
		time::Samples to = g_keep;
		if (!m_locked)
		{
			if (m_run >= int64_t{4} * options.lockFrames && m_target >= 0)
				to = m_target;
		}
		else if (arranging ? m_jumped : static_cast<double>(std::llabs(m_target - position)) > 4.0 * perQuarter)
		{
			to = m_target;
		}
		if (!arranging || !m_locked)
			m_jumped = false; // only a jump of the timecode while locked and arranging waits for its move
		if (to == g_keep)
		{
			clearPending();
			return g_keep;
		}
		if (to < 0) // the timecode went before the project's start time: a stop, which needs no cue
		{
			clearPending();
			return to;
		}
		// A start or a move doesn't happen where the audio tracks' disk streams aren't cued yet: publish where the
		// timecode will be far enough ahead to cover the cue — about half a second, a whole number of blocks — and
		// keep that target fixed while the cue is pending. Once the cue side has cued there and answered, move
		// playback to it in the block where the timecode reaches it, so that the block plays from a voice waiting
		// there, not silence (#2318). If the answer comes after the timecode has passed the published target, publish
		// a new one further ahead, with a horizon that grows at each late answer (a cue side that is always slower
		// than the last horizon would never be answered in time), capped at the cue's two-second window. If the
		// timecode jumps back, away from the published target, publish at the new place. Until then the transport
		// goes on as it is.
		const time::Samples baseHorizon =
			((std::llround(sampleRate / 2.0) + frames - 1) / frames) * static_cast<time::Samples>(frames);
		const time::Samples maxHorizon =
			((std::llround(2.0 * sampleRate) + frames - 1) / frames) * static_cast<time::Samples>(frames);
		if (!m_pending)
		{
			m_pending = true;
			m_horizon = baseHorizon;
			m_publish = std::min(to + m_horizon, time::g_maxPosition);
			m_pendingSequence = ++m_sequence;
			publish(m_publish, m_pendingSequence);
		}
		const bool cued = m_ack.sequence >= m_pendingSequence && m_ack.position == m_publish;
		if (cued && to >= m_publish && to - m_publish <= frames)
		{
			m_pending = false;
			m_horizon = 0; // following locks: the next pending chase starts at the base horizon again
			m_jumped = false;
			publish(to, 0);
			if (!m_locked)
			{
				m_locked = true;
				m_lockedCode = m_code;
			}
			return m_publish;
		}
		if (to >= m_publish) // the answer came too late, or the timecode jumped past the target: publish further ahead
		{
			m_horizon = std::min(2 * m_horizon, maxHorizon);
			m_publish = std::min(to + m_horizon, time::g_maxPosition);
			m_pendingSequence = ++m_sequence;
			publish(m_publish, m_pendingSequence);
		}
		else if (m_publish - to > m_horizon) // the timecode jumped back, away from the published target
		{
			m_publish = std::min(to + m_horizon, time::g_maxPosition);
			m_pendingSequence = ++m_sequence;
			publish(m_publish, m_pendingSequence);
		}
		return g_keep;
	}
}
