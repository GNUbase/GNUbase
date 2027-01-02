// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/dsp/dynamics.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace gnubase::engine::dsp
{
	namespace
	{
		// The highest square of the first channels at frame i.
		double peakSquare(const float* const* audio, int channels, uint32_t i) noexcept
		{
			double peak = 0.0;
			for (int c = 0; c < channels; ++c)
			{
				const double x = audio[c][i];
				peak = std::max(peak, x * x);
			}
			return peak;
		}

		// Moves state toward target with the coefficient.
		double follow(double state, double target, double coefficient) noexcept
		{
			return target + ((state - target) * coefficient);
		}

		bool isOn(double value)
		{
			return clampParameter(value, 0.0, 1.0, true) != 0.0;
		}

		constexpr double g_longestRelease = 0.5; // seconds: the automatic one of a sine
		constexpr double g_shortestRelease = 0.01;
		constexpr uint32_t g_releaseInterval = 16; // frames between two automatic releases
		constexpr double g_punchSeconds = 0.01;
		constexpr double g_recoverSeconds = 0.005;
	}

	// ---- AutoRelease ----

	void AutoRelease::prepare(double sampleRate) noexcept
	{
		m_sampleRate = sampleRate;
		m_average = smoothingCoefficient(0.2, sampleRate);
		reset();
	}

	void AutoRelease::reset() noexcept
	{
		m_peak = 0.0;
		m_mean = 0.0;
		m_release = smoothingCoefficient(g_longestRelease, m_sampleRate);
		m_frame = 0;
	}

	double AutoRelease::next(double square) noexcept
	{
		m_peak = flushDenormal(std::max(square, follow(m_peak, square, m_average)));
		m_mean = flushDenormal(follow(m_mean, square, m_average));
		// A sine's crest factor has the square 2; in silence after a sound both fall alike, so it stays.
		if (m_frame == 0 && m_mean > 0.0 && m_peak > 0.0)
		{
			const double seconds = g_longestRelease * 2.0 * m_mean / m_peak;
			m_release =
				smoothingCoefficient(std::max(std::min(seconds, g_longestRelease), g_shortestRelease), m_sampleRate);
		}
		m_frame = (m_frame + 1) % g_releaseInterval;
		return m_release;
	}

	// ---- Gate ----

	void Gate::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_autoRelease.prepare(sampleRate);
		update();
		reset();
	}

	void Gate::reset() noexcept
	{
		m_autoRelease.reset();
		m_gain = m_range;
		m_holding = 0;
	}

	void Gate::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Threshold:
			m_thresholdDb = clampParameter(value, -80.0, 0.0);
			break;
		case Range:
			m_rangeDb = clampParameter(value, -80.0, 0.0);
			break;
		case Attack:
			m_attackMs = clampParameter(value, 0.01, 100.0);
			break;
		case Hold:
			m_holdMs = clampParameter(value, 0.0, 2000.0);
			break;
		case Release:
			m_releaseMs = clampParameter(value, 1.0, 4000.0);
			break;
		case AutoReleaseOn:
			m_auto = isOn(value);
			break;
		default:
			return;
		}
		update();
	}

	void Gate::update() noexcept
	{
		m_threshold = dbToGain(m_thresholdDb);
		m_range = dbToGain(m_rangeDb);
		m_attack = smoothingCoefficient(m_attackMs / 1000.0, m_sampleRate);
		m_release = smoothingCoefficient(m_releaseMs / 1000.0, m_sampleRate);
		m_holdFrames = static_cast<uint64_t>(std::llround(m_holdMs / 1000.0 * m_sampleRate));
	}

	void Gate::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom,
		const float* const* sideChain, int sideChainChannels) noexcept
	{
		const int count = std::min(channels, g_maxChannels);
		const bool hasSideChain = sideChain != nullptr && sideChainChannels > 0;
		const int detectedChannels = hasSideChain ? std::min(sideChainChannels, g_maxChannels) : count;
		const float* const* detector = hasSideChain ? sideChain : audio;
		const double threshold = m_threshold * m_threshold;
		m_lowestGain = 1.0;
		for (uint32_t i = begin; i < end; ++i)
		{
			bool open = false;
			const double square = peakSquare(detector, detectedChannels, i);
			const double release = m_auto ? m_autoRelease.next(square) : m_release;
			if (square >= threshold)
			{
				open = true;
				m_holding = m_holdFrames;
			}
			else if (m_holding > 0)
			{
				open = true;
				--m_holding;
			}
			const double target = open ? 1.0 : m_range;
			m_gain = follow(m_gain, target, target > m_gain ? m_attack : release);
			if (i >= measureFrom)
				m_lowestGain = std::min(m_lowestGain, m_gain);
			const auto gain = static_cast<float>(m_gain);
			for (int c = 0; c < count; ++c)
				audio[c][i] = flushDenormal(audio[c][i] * gain);
		}
	}

	Gate::State Gate::state() const noexcept
	{
		const double opened = m_range < 1.0 ? (m_gain - m_range) / (1.0 - m_range) : 1.0;
		if (opened >= 0.99)
			return State::Open;
		return opened <= 0.01 ? State::Closed : State::Between;
	}

	// ---- Compressor ----

	double Compressor::curve(double inputDb, double thresholdDb, double ratio, double kneeDb)
	{
		const double over = inputDb - thresholdDb;
		if (2.0 * over < -kneeDb)
			return inputDb;
		if (kneeDb > 0.0 && 2.0 * std::abs(over) <= kneeDb)
		{
			const double into = over + (kneeDb / 2.0);
			return inputDb + (((1.0 / ratio) - 1.0) * into * into / (2.0 * kneeDb));
		}
		return thresholdDb + (over / ratio);
	}

	void Compressor::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_autoRelease.prepare(sampleRate);
		update();
		reset();
	}

	void Compressor::reset() noexcept
	{
		m_autoRelease.reset();
		m_meanSquare = 0.0;
		m_computed = 0.0;
		m_reduction = 0.0;
		m_holding = 0;
		m_makeup.finish();
		m_dryMix.finish();
		m_fresh = true;
	}

	void Compressor::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Threshold:
			m_thresholdDb = clampParameter(value, -80.0, 4.0);
			break;
		case Ratio:
			m_ratio = clampParameter(value, 1.0, 20.0);
			break;
		case Knee:
			m_kneeDb = clampParameter(value, 0.0, 24.0);
			break;
		case Attack:
			m_attackMs = clampParameter(value, 0.1, 100.0);
			break;
		case Release:
			m_releaseMs = clampParameter(value, 10.0, 2000.0);
			break;
		case Makeup:
			m_makeupDb = clampParameter(value, 0.0, 24.0);
			break;
		case Detection:
			m_detection = clampParameter(value, 0.0, 1.0, true) != 0.0 ? DetectionMode::Rms : DetectionMode::Peak;
			break;
		case AutoReleaseOn:
			m_auto = isOn(value);
			break;
		case AutoMakeup:
			m_autoMakeup = isOn(value);
			break;
		case Punch:
			m_punch = isOn(value);
			break;
		case Hold:
			m_holdMs = clampParameter(value, 0.0, 5000.0);
			break;
		case Analysis:
			m_analysis = clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case DryMix:
			m_dry = clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		default:
			return;
		}
		update();
	}

	void Compressor::update() noexcept
	{
		m_attack = smoothingCoefficient(m_attackMs / 1000.0, m_sampleRate);
		m_release = smoothingCoefficient(m_releaseMs / 1000.0, m_sampleRate);
		m_rmsCoefficient = smoothingCoefficient(0.01, m_sampleRate);
		m_makeup.setTime(g_smoothingSeconds, m_sampleRate);
		m_makeup.set(m_autoMakeup ? -curve(0.0, m_thresholdDb, m_ratio, m_kneeDb) / 2.0 : m_makeupDb, !m_fresh);
		m_punchCoefficient = smoothingCoefficient(g_punchSeconds, m_sampleRate);
		m_holdFrames = static_cast<uint64_t>(std::llround(m_holdMs / 1000.0 * m_sampleRate));
		m_dryMix.setTime(g_smoothingSeconds, m_sampleRate);
		m_dryMix.set(m_dry, !m_fresh);
	}

	void Compressor::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom,
		const float* const* sideChain, int sideChainChannels) noexcept
	{
		const int count = std::min(channels, g_maxChannels);
		const bool hasSideChain = sideChain != nullptr && sideChainChannels > 0;
		const int detectedChannels = hasSideChain ? std::min(sideChainChannels, g_maxChannels) : count;
		const float* const* detector = hasSideChain ? sideChain : audio;
		m_fresh = m_fresh && begin == end;
		m_strongestReduction = 0.0;
		for (uint32_t i = begin; i < end; ++i)
		{
			double square = peakSquare(detector, detectedChannels, i);
			const double release = m_auto ? m_autoRelease.next(square) : m_release;
			if (m_detection == DetectionMode::Rms)
			{
				m_meanSquare = flushDenormal(follow(m_meanSquare, square, m_rmsCoefficient));
				square = m_meanSquare;
			}
			else if (m_analysis != 0.0)
			{
				m_meanSquare = flushDenormal(follow(m_meanSquare, square, m_rmsCoefficient));
				square += m_analysis * (m_meanSquare - square);
			}
			const double levelDb = 10.0 * std::log10(std::max(square, 1e-30));
			const double target = curve(levelDb, m_thresholdDb, m_ratio, m_kneeDb) - levelDb;
			if (target < m_computed)
				m_holding = m_holdFrames;
			if (m_holding == 0 || target < m_computed)
				m_computed = flushDenormal(follow(m_computed, target, target < m_computed ? m_attack : release));
			else
				--m_holding;
			m_reduction =
				m_punch && m_computed < m_reduction ? follow(m_reduction, m_computed, m_punchCoefficient) : m_computed;
			if (i >= measureFrom)
				m_strongestReduction = std::min(m_strongestReduction, m_reduction);
			const auto gain = static_cast<float>(dbToGain(m_reduction + m_makeup.next()) + m_dryMix.next());
			for (int c = 0; c < count; ++c)
				audio[c][i] = flushDenormal(audio[c][i] * gain);
		}
	}

	// ---- Limiter ----

	void Limiter::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_autoRelease.prepare(sampleRate);
		m_lookahead = static_cast<uint32_t>(std::max(1L, std::lround(g_lookaheadSeconds * sampleRate)));
		m_window = m_lookahead + 1;
		m_delay.assign(static_cast<size_t>(g_maxChannels) * m_lookahead, 0.0f);
		m_delayedInput.assign(m_lookahead, 1.0f);
		m_average.assign(m_window, 1.0);
		m_minValues.assign(m_window, 1.0);
		m_minExpiry.assign(m_window, 0);
		update();
		reset();
	}

	void Limiter::reset() noexcept
	{
		std::fill(m_delay.begin(), m_delay.end(), 0.0f);
		std::fill(m_average.begin(), m_average.end(), 1.0);
		m_sum = static_cast<double>(m_window);
		m_input.finish();
		m_mix.finish();
		m_softClip.finish();
		m_recover.finish();
		m_autoRelease.reset();
		m_fresh = true;
		m_position = 0;
		m_minFront = 0;
		m_minSize = 0;
		m_frame = 0;
		m_released = 1.0;
		m_recovered = 1.0;
	}

	void Limiter::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Input:
			m_inputDb = clampParameter(value, -24.0, 24.0);
			break;
		case Ceiling:
			m_ceilingDb = clampParameter(value, -30.0, 0.0);
			break;
		case Release:
			m_releaseMs = clampParameter(value, 0.1, 1000.0);
			break;
		case Mix:
			m_mix.set(clampParameter(value, 0.0, 100.0) / 100.0, !m_fresh);
			break;
		case SoftClip:
			m_softClip.set(clampParameter(value, 0.0, 1.0, true), !m_fresh);
			break;
		case AutoReleaseOn:
			m_auto = isOn(value);
			break;
		case Recover:
			m_recover.set(clampParameter(value, 0.0, 100.0) / 100.0, !m_fresh);
			break;
		default:
			return;
		}
		update();
	}

	void Limiter::update() noexcept
	{
		for (Smoothed* value : {&m_input, &m_mix, &m_softClip, &m_recover})
			value->setTime(g_smoothingSeconds, m_sampleRate);
		m_input.set(dbToGain(m_inputDb), !m_fresh);
		m_ceiling = dbToGain(m_ceilingDb);
		m_release = smoothingCoefficient(m_releaseMs / 1000.0, m_sampleRate);
		m_fastRelease = smoothingCoefficient(std::min(m_releaseMs / 1000.0, g_recoverSeconds), m_sampleRate);
	}

	void Limiter::process(
		float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom) noexcept
	{
		if (m_lookahead == 0) // not prepared
			return;
		const int count = std::min(channels, g_maxChannels);
		const auto ceiling = static_cast<float>(m_ceiling);
		const uint32_t window = m_window;
		m_lowestGain = 1.0;
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			const auto input = static_cast<float>(m_input.next());
			const double mix = m_mix.next();
			const double soft = m_softClip.next();
			const double limit = m_ceiling * (1.0 + (soft / 2.0));
			// The gain this frame needs once it leaves the delay. The detector keeps running while bypassed, so the
			// gain is ready when the bypass ends and its first frames are lowered by the gain, not hard-clipped.
			double peak = 0.0;
			for (int c = 0; c < count; ++c)
				peak = std::max(peak, static_cast<double>(std::abs(audio[c][i] * input)));
			const double required = peak > limit ? limit / peak : 1.0;

			// The minimum over the last L + 1 frames. The candidates that leave the window go first, which makes room
			// for the new one: the window holds L + 1 frames, this one included.
			while (m_minSize > 0 && m_minExpiry[m_minFront] <= m_frame)
			{
				m_minFront = m_minFront + 1 == window ? 0 : m_minFront + 1;
				--m_minSize;
			}
			while (m_minSize > 0 && m_minValues[(m_minFront + m_minSize - 1) % window] >= required)
				--m_minSize;
			const uint32_t back = (m_minFront + m_minSize) % window;
			m_minValues[back] = required;
			m_minExpiry[back] = m_frame + window;
			++m_minSize;
			const double minimum = m_minValues[m_minFront];

			// Down at once, up with the release, of which a share is fast; then averaged over the window.
			const double release = m_auto ? m_autoRelease.next(peak * peak) : m_release;
			m_released = minimum < m_released ? minimum : follow(m_released, minimum, release);
			m_recovered = minimum < m_recovered ? minimum : follow(m_recovered, minimum, m_fastRelease);
			const double released = m_released + (m_recover.next() * (m_recovered - m_released));
			const auto slot = static_cast<uint32_t>(m_frame % window);
			m_sum += released - m_average[slot];
			m_average[slot] = released;
			if (slot == window - 1) // recompute now and then, so rounding errors don't add up
			{
				m_sum = 0.0;
				for (const double value : m_average)
					m_sum += value;
			}
			const auto gain = static_cast<float>(m_sum / window);
			m_gain = gain;
			if (i >= measureFrom)
				m_lowestGain = std::min(m_lowestGain, m_gain);

			// The gain that the leaving frame came in with: the input gain may have moved since.
			const float delayedInput = std::exchange(m_delayedInput[m_position], input);
			for (int c = 0; c < count; ++c)
			{
				float& delayed = m_delay[(static_cast<size_t>(c) * m_lookahead) + m_position];
				const float dry = delayed;
				float out = dry * delayedInput * gain;
				if (soft != 0.0)
				{
					const double x = out / m_ceiling;
					out = static_cast<float>(m_ceiling * (x - (soft * 4.0 / 27.0 * x * x * x)));
				}
				out = std::clamp(flushDenormal(out), -ceiling, ceiling);
				if (mix != 1.0)
					out = flushDenormal(static_cast<float>(dry + (mix * (out - dry))));
				delayed = audio[c][i];
				audio[c][i] = m_bypass ? flushDenormal(dry) : out;
			}
			m_position = m_position + 1 == m_lookahead ? 0 : m_position + 1;
			++m_frame;
		}
	}
}
