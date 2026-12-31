// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/dsp/delay.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace gnubase::engine::dsp
{
	const std::array<Delay::NoteValue, 16>& Delay::noteValues()
	{
		static const std::array<NoteValue, 16> values = {{
			{"1/32T", 1.0 / 12.0},
			{"1/32", 0.125},
			{"1/32D", 0.1875},
			{"1/16T", 1.0 / 6.0},
			{"1/16", 0.25},
			{"1/16D", 0.375},
			{"1/8T", 1.0 / 3.0},
			{"1/8", 0.5},
			{"1/8D", 0.75},
			{"1/4T", 2.0 / 3.0},
			{"1/4", 1.0},
			{"1/4D", 1.5},
			{"1/2T", 4.0 / 3.0},
			{"1/2", 2.0},
			{"1/2D", 3.0},
			{"1/1", 4.0},
		}};
		return values;
	}

	namespace
	{
		// Linear up to 1, then a tanh curve with the same slope there that never reaches g_loopLimit.
		float saturate(float x) noexcept
		{
			const float magnitude = std::abs(x);
			if (magnitude <= 1.0f)
				return x;
			constexpr float headroom = Delay::g_loopLimit - 1.0f;
			const float above = headroom * std::tanh((magnitude - 1.0f) / headroom);
			return std::copysign(1.0f + above, x);
		}
	}

	void Delay::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_length = static_cast<size_t>(std::ceil(g_maxSeconds * sampleRate)) + 1;
		for (std::vector<float>& line : m_lines)
			line.assign(m_length, 0.0f);
		m_delay.setTime(g_glideSeconds, sampleRate);
		m_feedbackGain.setTime(g_smoothingSeconds, sampleRate);
		m_wet.setTime(g_smoothingSeconds, sampleRate);
		m_duckFall = 1.0 - smoothingCoefficient(g_duckFallSeconds, sampleRate);
		m_duckRise = 1.0 - smoothingCoefficient(g_duckRiseSeconds, sampleRate);
		update();
		reset();
	}

	void Delay::reset() noexcept
	{
		for (std::vector<float>& line : m_lines)
			std::fill_n(line.begin(), std::min(m_written, line.size()), 0.0f);
		m_write = 0;
		m_written = 0;
		m_delay.finish();
		m_feedbackGain.finish();
		m_wet.finish();
		m_duck = 1.0;
		m_fresh = true;
	}

	void Delay::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Time:
			m_timeMs = clampParameter(value, 1.0, g_maxSeconds * 1000.0);
			break;
		case Sync:
			m_sync = clampParameter(value, 0.0, 1.0, true) != 0.0;
			break;
		case Note:
			m_note = static_cast<int>(clampParameter(value, 0.0, static_cast<double>(noteValues().size() - 1), true));
			break;
		case Feedback:
			m_feedback = clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Mix:
			m_mix = clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case PingPong:
			m_pingPong = clampParameter(value, 0.0, 1.0, true) != 0.0;
			break;
		case Threshold:
			m_thresholdDb = clampParameter(value, -80.0, 0.0);
			break;
		default:
			return;
		}
		update();
	}

	void Delay::setTempo(double bpm) noexcept
	{
		if (bpm <= 0.0 || bpm == m_tempo)
			return;
		m_tempo = bpm;
		if (m_sync)
			update();
	}

	void Delay::update() noexcept
	{
		const double seconds =
			m_sync ? noteValues()[static_cast<size_t>(m_note)].quarters * 60.0 / m_tempo : m_timeMs / 1000.0;
		const double frames = std::round(std::min(seconds, g_maxSeconds) * m_sampleRate);
		const double longest = m_length > 1 ? static_cast<double>(m_length - 1) : 1.0;
		m_frames = static_cast<uint32_t>(std::clamp(frames, 1.0, longest));
		const bool glide = !m_fresh;
		m_delay.set(m_frames, glide);
		m_feedbackGain.set(m_feedback, glide);
		m_wet.set(m_mix, glide);
		m_threshold = dbToGain(m_thresholdDb);

		constexpr auto endless = std::numeric_limits<uint32_t>::max();
		uint32_t tail = endless;
		if (m_feedback < 1.0)
		{
			double repeats = 1.0;
			if (m_feedback > 0.0)
				repeats += std::ceil(std::log(std::pow(10.0, -90.0 / 20.0)) / std::log(m_feedback));
			tail = static_cast<uint32_t>(std::min(repeats * m_frames, static_cast<double>(endless - 1)));
		}
		m_tail.store(tail, std::memory_order_relaxed);
	}

	float Delay::read(const float* line, double delay) const noexcept
	{
		// 1 <= delay <= m_length - 1, and the sample at m_write is still the oldest one, so both taps are in the line.
		const double whole = std::floor(delay);
		const auto fraction = static_cast<float>(delay - whole);
		const auto back = static_cast<size_t>(whole);
		const size_t at = m_write >= back ? m_write - back : m_write + m_length - back;
		const float newer = line[at];
		if (fraction == 0.0f)
			return newer;
		const float older = line[at == 0 ? m_length - 1 : at - 1];
		return newer + (fraction * (older - newer));
	}

	void Delay::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t /*measureFrom*/,
		const float* const* sideChain, int sideChainChannels) noexcept
	{
		if (m_length == 0) // not prepared
			return;
		const int count = std::min(channels, 2);
		const bool routed = sideChain != nullptr && sideChainChannels > 0;
		float* const left = m_lines[0].data();
		float* const right = m_lines[1].data();
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			// The side-chain's peak decides whether the echoes are heard: above the threshold they are ducked away,
			// below it they come back over the release.
			float peak = 0.0f;
			if (routed)
				for (int c = 0; c < sideChainChannels; ++c)
					peak = std::max(peak, std::abs(sideChain[c][i]));
			const bool duck = routed && peak > static_cast<float>(m_threshold);
			m_duck += ((duck ? 0.0 : 1.0) - m_duck) * (duck ? m_duckFall : m_duckRise);
			const double delay = m_delay.next();
			const auto feedback = static_cast<float>(m_feedbackGain.next());
			const double mix = m_wet.next();
			const auto wet = static_cast<float>(mix * m_duck);
			const auto dry = static_cast<float>(1.0 - mix);
			if (m_pingPong && count == 2)
			{
				const float l = audio[0][i];
				const float r = audio[1][i];
				const float echoLeft = read(left, delay);
				const float echoRight = read(right, delay);
				left[m_write] = flushDenormal(saturate((0.5f * (l + r)) + (feedback * echoRight)));
				right[m_write] = flushDenormal(saturate(feedback * echoLeft));
				audio[0][i] = (dry * l) + (wet * echoLeft);
				audio[1][i] = (dry * r) + (wet * echoRight);
			}
			else
			{
				for (int c = 0; c < count; ++c)
				{
					float* const line = m_lines[static_cast<size_t>(c)].data();
					const float x = audio[c][i];
					const float echo = read(line, delay);
					line[m_write] = flushDenormal(saturate(x + (feedback * echo)));
					audio[c][i] = (dry * x) + (wet * echo);
				}
			}
			m_write = m_write + 1 == m_length ? 0 : m_write + 1;
		}
		m_written = std::min(m_written + (end - begin), m_length);
	}
}
