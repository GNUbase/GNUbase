// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/cuedchase.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace gnubase::engine
{
	void CuedChase::takeAnswers() noexcept
	{
		Answer answer;
		while (m_answers.tryPop(answer))
			m_answer = answer;
	}

	void CuedChase::clear() noexcept
	{
		if (m_pending)
		{
			m_pending = false;
			m_shared.store(0, 0);
		}
	}

	void CuedChase::reset() noexcept
	{
		clear();
		m_horizon = 0;
		takeAnswers(); // the audio thread is the queue's consumer; answers from before are stale
		m_answer = {};
	}

	void CuedChase::publish(time::Samples target) noexcept
	{
		m_target = std::min(target, time::g_maxPosition);
		m_pendingSequence = ++m_sequence;
		m_shared.store(m_target, m_pendingSequence);
	}

	time::Samples CuedChase::move(time::Samples to, uint32_t frames, double sampleRate) noexcept
	{
		const auto wholeBlocks = [frames](double samples) -> time::Samples
		{ return ((std::llround(samples) + frames - 1) / frames) * static_cast<time::Samples>(frames); };
		if (!m_pending)
		{
			m_pending = true;
			m_horizon = wholeBlocks(sampleRate / 2.0);
			publish(to + m_horizon);
		}
		const bool cued = m_answer.sequence >= m_pendingSequence && m_answer.position == m_target;
		if (cued && 2 * std::abs(to - m_target) <= static_cast<time::Samples>(frames)) // the block nearest to it
		{
			clear();
			return m_target;
		}
		if (to >= m_target) // the answer came too late, or the master jumped past the target: further ahead
		{
			m_horizon = std::min(2 * m_horizon, wholeBlocks(2.0 * sampleRate));
			publish(to + m_horizon);
		}
		else if (m_target - to > m_horizon) // the master jumped back, away from the target
		{
			publish(to + m_horizon);
		}
		return g_keep;
	}
}
