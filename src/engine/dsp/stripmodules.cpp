// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/dsp/stripmodules.h"

#include <algorithm>
#include <cmath>

namespace gnubase::engine::dsp
{
	namespace
	{
		constexpr double g_highest = 20000.0; // Hz, where the saturation's high cut is off

		// The tube's working point: how far its curve is moved off its middle, which makes it lopsided.
		constexpr double g_bias = 0.35;

		double follow(double state, double target, double coefficient) noexcept
		{
			return target + ((state - target) * coefficient);
		}

		bool isOn(double value)
		{
			return clampParameter(value, 0.0, 1.0, true) != 0.0;
		}

		// 0 at 0 with a slope of 1, as tanh, but bent more on one side.
		double tube(double x) noexcept
		{
			const double middle = std::tanh(g_bias);
			return (std::tanh(x + g_bias) - middle) / (1.0 - (middle * middle));
		}
	}

	// ---- StripDetector ----

	void StripDetector::prepare(double sampleRate, uint32_t maxFrames)
	{
		m_sampleRate = sampleRate;
		m_samples.assign(static_cast<size_t>(g_maxChannels) * maxFrames, 0.0F);
		for (size_t c = 0; c < m_channels.size(); ++c)
			m_channels[c] = m_samples.data() + (c * maxFrames);
		m_listen.setTime(g_smoothingSeconds, sampleRate);
		update();
		reset();
	}

	void StripDetector::reset() noexcept
	{
		m_states.fill(BiquadState{});
		m_listen.finish();
		m_fresh = true;
	}

	void StripDetector::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case On:
			if (!m_on && m_listen.value() == 0.0) // it stood still
				m_states.fill(BiquadState{});
			m_on = isOn(value);
			break;
		case Type:
			m_type = static_cast<int>(clampParameter(value, 0.0, 2.0, true));
			break;
		case Frequency:
			m_frequency = clampParameter(value, 25.0, 20000.0);
			break;
		case Q:
			m_q = clampParameter(value, 0.1, 12.0);
			break;
		case Listen:
			m_listens = isOn(value);
			break;
		default:
			return;
		}
		update();
	}

	void StripDetector::update() noexcept
	{
		if (m_type == 0)
			m_filter = Biquad::lowPass(m_sampleRate, m_frequency, m_q);
		else if (m_type == 1)
			m_filter = Biquad::bandPass(m_sampleRate, m_frequency, m_q);
		else
			m_filter = Biquad::highPass(m_sampleRate, m_frequency, m_q);
		m_listen.set(m_on && m_listens ? 1.0 : 0.0, !m_fresh);
	}

	const float* const* StripDetector::filter(
		const float* const* signal, int channels, uint32_t begin, uint32_t end) noexcept
	{
		m_fresh = m_fresh && begin == end;
		if (!m_on && m_listen.value() == 0.0)
			return signal;
		for (int c = 0; c < std::min(channels, g_maxChannels); ++c)
		{
			BiquadState& state = m_states[static_cast<size_t>(c)];
			for (uint32_t i = begin; i < end; ++i)
			{
				m_channels[static_cast<size_t>(c)][i] = static_cast<float>(state.process(m_filter, signal[c][i]));
				state.flush();
			}
		}
		return m_on ? m_channels.data() : signal;
	}

	void StripDetector::listen(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept
	{
		if (m_listen.settled() && m_listen.value() == 0.0)
			return;
		for (uint32_t i = begin; i < end; ++i)
		{
			const auto amount = static_cast<float>(m_listen.next());
			for (int c = 0; c < std::min(channels, g_maxChannels); ++c)
				audio[c][i] += amount * (m_channels[static_cast<size_t>(c)][i] - audio[c][i]);
		}
	}

	// ---- DrivenCompressor ----

	DrivenCompressor::DrivenCompressor(double knee)
	{
		m_compressor.setParameter(Compressor::Knee, knee);
		m_compressor.setParameter(Compressor::Threshold, g_threshold);
	}

	void DrivenCompressor::prepare(double sampleRate, uint32_t maxFrames)
	{
		m_maxFrames = maxFrames;
		m_dry.assign(static_cast<size_t>(g_maxChannels) * maxFrames, 0.0F);
		m_compressor.prepare(sampleRate, maxFrames);
		for (Smoothed* value : {&m_input, &m_output, &m_drive, &m_character, &m_mix})
			value->setTime(g_smoothingSeconds, sampleRate);
		const auto pole = [sampleRate](double frequency)
		{ return smoothingCoefficient(1.0 / (2.0 * g_pi * frequency), sampleRate); };
		m_lowCoefficient = pole(200.0);
		m_highCoefficient = pole(3000.0);
		m_blockCoefficient = pole(5.0);
		reset();
	}

	void DrivenCompressor::reset() noexcept
	{
		m_compressor.reset();
		for (Smoothed* value : {&m_input, &m_output, &m_drive, &m_character, &m_mix})
			value->finish();
		m_tubes.fill(Tube{});
		m_fresh = true;
	}

	void DrivenCompressor::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Input:
			m_input.set(clampParameter(value, -24.0, 48.0), !m_fresh);
			// The detector takes the signal without the input gain, so the threshold moves the other way.
			m_compressor.setParameter(Compressor::Threshold, g_threshold - m_input.target());
			break;
		case Output:
			m_output.set(clampParameter(value, -48.0, 24.0), !m_fresh);
			break;
		case Ratio:
			m_compressor.setParameter(Compressor::Ratio, value);
			break;
		case Attack:
			m_compressor.setParameter(Compressor::Attack, value);
			break;
		case Release:
			m_compressor.setParameter(Compressor::Release, value);
			break;
		case AutoReleaseOn:
			m_compressor.setParameter(Compressor::AutoReleaseOn, value);
			break;
		case Punch:
			m_compressor.setParameter(Compressor::Punch, value);
			break;
		case Drive:
			m_drive.set(clampParameter(value, 0.0, 24.0), !m_fresh);
			break;
		case Character:
			m_character.set(clampParameter(value, 0.0, 100.0) / 100.0, !m_fresh);
			break;
		case Mix:
			m_mix.set(clampParameter(value, 0.0, 100.0) / 100.0, !m_fresh);
			break;
		default:
			break;
		}
	}

	double DrivenCompressor::bend(size_t channel, double x, double g, double gain, double character) noexcept
	{
		Tube& state = m_tubes[channel];
		state.low = flushDenormal(follow(state.low, x, m_lowCoefficient));
		state.belowHigh = flushDenormal(follow(state.belowHigh, x, m_highCoefficient));
		// What the curve adds to a value.
		const auto added = [g](double value) { return (tube(value * g) / g) - value; };
		const double overtones = added(x - (character * state.low)) + (character * added(x - state.belowHigh));
		state.blockOut = flushDenormal(overtones - state.blockIn + (m_blockCoefficient * state.blockOut));
		state.blockIn = overtones;
		return gain * (x + state.blockOut);
	}

	void DrivenCompressor::process(float* const* audio, int channels, uint32_t begin, uint32_t end,
		uint32_t measureFrom, const float* const* sideChain, int sideChainChannels) noexcept
	{
		const int count = std::min(channels, g_maxChannels);
		m_fresh = m_fresh && begin == end;
		const auto dry = [this](int c, uint32_t i) -> float&
		{ return m_dry[(static_cast<size_t>(c) * m_maxFrames) + i]; };
		for (int c = 0; c < count; ++c)
			std::copy(audio[c] + begin, audio[c] + end, &dry(c, begin));
		m_compressor.process(audio, channels, begin, end, measureFrom, sideChain, sideChainChannels);
		double input = dbToGain(m_input.value());
		double output = dbToGain(m_output.value());
		double drive = dbToGain(m_drive.value());
		double half = std::sqrt(drive);
		for (uint32_t i = begin; i < end; ++i)
		{
			if (!m_input.settled())
				input = dbToGain(m_input.next());
			if (!m_output.settled())
				output = dbToGain(m_output.next());
			if (!m_drive.settled())
			{
				drive = dbToGain(m_drive.next());
				half = std::sqrt(drive);
			}
			const double character = m_character.next();
			const double mix = m_mix.next();
			for (int c = 0; c < count; ++c)
			{
				double x = audio[c][i] * input;
				if (drive > 1.0)
					x = bend(static_cast<size_t>(c), x, drive - 1.0, half, character);
				else
					m_tubes[static_cast<size_t>(c)] = Tube{};
				const double before = dry(c, i);
				audio[c][i] = flushDenormal(static_cast<float>(before + (mix * ((x * output) - before))));
			}
		}
	}

	// ---- StripDeEsser ----

	void StripDeEsser::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_solo.setTime(g_smoothingSeconds, sampleRate);
		m_diff.setTime(g_smoothingSeconds, sampleRate);
		update();
		reset();
	}

	void StripDeEsser::reset() noexcept
	{
		m_highPassStates.fill(BiquadState{});
		m_lowPassStates.fill(BiquadState{});
		m_sideHighPassStates.fill(BiquadState{});
		m_sideLowPassStates.fill(BiquadState{});
		m_bellStates.fill(BiquadState{});
		m_bell = Biquad{};
		m_level = 0.0;
		m_reduction = 0.0;
		m_solo.finish();
		m_diff.finish();
		m_frame = 0;
		m_fresh = true;
	}

	void StripDeEsser::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Threshold:
			m_thresholdDb = clampParameter(value, -50.0, 0.0);
			return;
		case Reduction:
			m_share = clampParameter(value, 0.0, 100.0) / 100.0;
			return;
		case AutoThreshold:
			m_auto = isOn(value);
			return;
		case Solo:
			m_solo.set(isOn(value) ? 1.0 : 0.0, !m_fresh);
			return;
		case Diff:
			m_diff.set(isOn(value) ? 1.0 : 0.0, !m_fresh);
			return;
		case Release:
			m_releaseMs = clampParameter(value, 1.0, 1000.0);
			break;
		case Low:
			m_low = clampParameter(value, 100.0, 20000.0);
			break;
		case High:
			m_high = clampParameter(value, 100.0, 20000.0);
			break;
		default:
			return;
		}
		update();
	}

	void StripDeEsser::update() noexcept
	{
		m_attack = smoothingCoefficient(0.001, m_sampleRate);
		m_release = smoothingCoefficient(m_releaseMs / 1000.0, m_sampleRate);
		m_levelFall = smoothingCoefficient(0.3, m_sampleRate);
		// A band of a third of an octave at least, also with its edges the wrong way round.
		const double high = std::max(m_high, m_low * std::cbrt(2.0));
		m_center = std::sqrt(m_low * high);
		m_q = m_center / (high - m_low);
		// Both filters are Butterworth, and as far from the middle as each other.
		m_bandGain = 1.0 + ((m_low / high) * (m_low / high));
		m_highPass = Biquad::highPass(m_sampleRate, m_low, std::sqrt(0.5));
		m_lowPass = Biquad::lowPass(m_sampleRate, high, std::sqrt(0.5));
	}

	void StripDeEsser::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom,
		const float* const* sideChain, int sideChainChannels) noexcept
	{
		const int count = std::min(channels, g_maxChannels);
		const int detected = sideChain != nullptr ? std::min(sideChainChannels, g_maxChannels) : 0;
		m_fresh = m_fresh && begin == end;
		m_strongestReduction = 0.0;
		std::array<double, g_maxChannels> band{};
		for (uint32_t i = begin; i < end; ++i, ++m_frame)
		{
			double peak = 0.0;
			double bandPeak = 0.0;
			const auto detect = [&](double x, BiquadState& highPass, BiquadState& lowPass, bool heard)
			{
				const double inBand = lowPass.process(m_lowPass, highPass.process(m_highPass, x));
				highPass.flush();
				lowPass.flush();
				if (heard)
				{
					peak = std::max(peak, std::abs(x));
					bandPeak = std::max(bandPeak, std::abs(inBand));
				}
				return inBand;
			};
			for (size_t c = 0; c < static_cast<size_t>(count); ++c)
				band[c] = detect(audio[c][i], m_highPassStates[c], m_lowPassStates[c], detected == 0);
			for (size_t c = 0; c < static_cast<size_t>(detected); ++c)
				detect(sideChain[c][i], m_sideHighPassStates[c], m_sideLowPassStates[c], true);
			m_level = std::max(peak, flushDenormal(m_level * m_levelFall));
			const double level = gainToDb(m_level);
			const double threshold = m_auto ? level - g_autoDistance : m_thresholdDb;
			double target = 0.0;
			if (const double over = gainToDb(bandPeak * m_bandGain) - threshold;
				over > 0.0 && (!m_auto || level >= g_autoQuietest))
				target = std::max(-over * m_share, -g_most);
			m_reduction = flushDenormal(follow(m_reduction, target, target < m_reduction ? m_attack : m_release));
			if (i >= measureFrom)
				m_strongestReduction = std::min(m_strongestReduction, m_reduction);
			if (m_frame % g_designInterval == 0)
				m_bell = Biquad::peaking(m_sampleRate, m_center, m_q, m_reduction);
			const double solo = m_solo.next();
			const double diff = m_diff.next();
			for (int c = 0; c < count; ++c)
			{
				const auto channel = static_cast<size_t>(c);
				const double x = audio[c][i];
				double y = m_bellStates[channel].process(m_bell, x);
				m_bellStates[channel].flush();
				if (diff != 0.0)
					y += diff * (x - y - y);
				if (solo != 0.0)
					y += solo * (band[channel] - y);
				audio[c][i] = flushDenormal(static_cast<float>(y));
			}
		}
	}

	// ---- StripSaturation ----

	StripSaturation::StripSaturation()
	{
		for (int band = 0; band < Equalizer::g_bands; ++band)
			m_filters.setParameter(Equalizer::parameter(band, Equalizer::On), 0.0);
		m_filters.setParameter(Equalizer::parameter(1, Equalizer::Type), static_cast<double>(FilterType::LowShelf));
		m_filters.setParameter(Equalizer::parameter(1, Equalizer::Frequency), 100.0);
		m_filters.setParameter(Equalizer::parameter(1, Equalizer::Q), 0.71);
		m_filters.setParameter(Equalizer::parameter(1, Equalizer::Gain), 0.0);
		m_filters.setParameter(Equalizer::parameter(1, Equalizer::On), 1.0);
	}

	void StripSaturation::prepare(double sampleRate, uint32_t maxFrames)
	{
		for (Smoothed* value : {&m_drive, &m_gain, &m_tubeShare, &m_dualShare})
			value->setTime(g_smoothingSeconds, sampleRate);
		m_blockCoefficient = smoothingCoefficient(1.0 / (2.0 * g_pi * 5.0), sampleRate); // 5 Hz
		m_filters.prepare(sampleRate, maxFrames);
		reset();
	}

	void StripSaturation::reset() noexcept
	{
		for (Smoothed* value : {&m_drive, &m_gain, &m_tubeShare, &m_dualShare})
			value->finish();
		m_blockIn.fill(0.0);
		m_blockOut.fill(0.0);
		m_filters.reset();
		m_fresh = true;
	}

	void StripSaturation::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Tube:
			m_tube = isOn(value);
			break;
		case Drive:
			m_driveDb = clampParameter(value, 0.0, 24.0);
			break;
		case Low:
			m_filters.setParameter(Equalizer::parameter(1, Equalizer::Gain), clampParameter(value, -12.0, 12.0));
			return;
		case High:
		{
			const double frequency = clampParameter(value, 1000.0, g_highest);
			m_filters.setParameter(Equalizer::parameter(Equalizer::g_bands - 1, Equalizer::Frequency), frequency);
			m_filters.setParameter(
				Equalizer::parameter(Equalizer::g_bands - 1, Equalizer::On), frequency < g_highest ? 1.0 : 0.0);
			return;
		}
		case Dual:
			m_dual = isOn(value);
			break;
		case AutoGain:
			m_autoGain = isOn(value);
			break;
		case Output:
			m_outputDb = clampParameter(value, -24.0, 24.0);
			break;
		default:
			return;
		}
		update();
	}

	void StripSaturation::update() noexcept
	{
		m_drive.set(m_driveDb, !m_fresh);
		m_gain.set(m_outputDb - (m_autoGain && !m_tube ? m_driveDb / 2.0 : 0.0), !m_fresh);
		m_tubeShare.set(m_tube ? 1.0 : 0.0, !m_fresh);
		m_dualShare.set(m_dual ? 1.0 : 0.0, !m_fresh);
	}

	void StripSaturation::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom,
		const float* const* /*sideChain*/, int /*sideChainChannels*/) noexcept
	{
		const int count = std::min(channels, g_maxChannels);
		m_fresh = m_fresh && begin == end;
		double drive = dbToGain(m_drive.value());
		double half = std::sqrt(drive); // each of two machines' share of the drive
		double gain = dbToGain(m_gain.value());
		double highestIn = 0.0;
		double highestOut = 0.0;
		for (uint32_t i = begin; i < end; ++i)
		{
			if (!m_drive.settled())
			{
				drive = dbToGain(m_drive.next());
				half = std::sqrt(drive);
			}
			if (!m_gain.settled())
				gain = dbToGain(m_gain.next());
			const double tubeShare = m_tubeShare.next();
			const double dualShare = m_dualShare.next();
			for (int c = 0; c < count; ++c)
			{
				const auto channel = static_cast<size_t>(c);
				const double in = audio[c][i] * drive;
				double out = 0.0;
				if (tubeShare != 1.0)
				{
					if (dualShare != 1.0)
						out = std::tanh(in);
					if (dualShare != 0.0)
						out += dualShare * (std::tanh(half * std::tanh(audio[c][i] * half)) - out);
				}
				if (tubeShare != 0.0)
				{
					const double bent = tube(in);
					const double blocked = bent - m_blockIn[channel] + (m_blockCoefficient * m_blockOut[channel]);
					m_blockIn[channel] = bent;
					m_blockOut[channel] = flushDenormal(blocked);
					out += tubeShare * (blocked - out);
				}
				if (i >= measureFrom)
				{
					highestIn = std::max(highestIn, std::abs(in));
					highestOut = std::max(highestOut, std::abs(out));
				}
				audio[c][i] = flushDenormal(static_cast<float>(out * gain));
			}
		}
		m_filters.process(audio, count, begin, end);
		m_reduction = highestIn > 0.0 ? std::min(gainToDb(highestOut / highestIn), 0.0) : 0.0;
	}

	// ---- TapeMachine ----

	TapeMachine::TapeMachine()
	{
		for (int band = 0; band < Equalizer::g_bands; ++band)
			for (Equalizer* equalizer : {&m_band, &m_shelf})
				equalizer->setParameter(Equalizer::parameter(band, Equalizer::On), 0.0);
		constexpr int last = Equalizer::g_bands - 1;
		m_band.setParameter(Equalizer::parameter(0, Equalizer::Type), static_cast<double>(FilterType::LowCut));
		m_band.setParameter(Equalizer::parameter(last, Equalizer::Type), static_cast<double>(FilterType::HighCut));
		for (const int band : {0, last})
			m_band.setParameter(Equalizer::parameter(band, Equalizer::Q), 0.71);
		m_shelf.setParameter(Equalizer::parameter(1, Equalizer::Type), static_cast<double>(FilterType::HighShelf));
		m_shelf.setParameter(Equalizer::parameter(1, Equalizer::Frequency), 6000.0);
		m_shelf.setParameter(Equalizer::parameter(1, Equalizer::Q), 0.71);
		m_shelf.setParameter(Equalizer::parameter(1, Equalizer::Gain), 0.0);
	}

	void TapeMachine::prepare(double sampleRate, uint32_t maxFrames)
	{
		for (Smoothed* value : {&m_saturation, &m_solo, &m_output})
			value->setTime(g_smoothingSeconds, sampleRate);
		m_band.prepare(sampleRate, maxFrames);
		m_shelf.prepare(sampleRate, maxFrames);
		m_samples.assign(static_cast<size_t>(g_maxChannels) * maxFrames, 0.0f);
		for (size_t c = 0; c < m_channels.size(); ++c)
			m_channels[c] = m_samples.data() + (c * maxFrames);
		reset();
	}

	void TapeMachine::reset() noexcept
	{
		for (Smoothed* value : {&m_saturation, &m_solo, &m_output})
			value->finish();
		m_band.reset();
		m_shelf.reset();
		m_fresh = true;
	}

	void TapeMachine::setParameter(uint32_t id, double value) noexcept
	{
		const auto edge = [&](int band, double frequency, bool on)
		{
			m_band.setParameter(Equalizer::parameter(band, Equalizer::Frequency), frequency);
			m_band.setParameter(Equalizer::parameter(band, Equalizer::On), on ? 1.0 : 0.0);
		};
		switch (id)
		{
		case Saturation:
			m_saturation.set(clampParameter(value, 0.0, 100.0) / 100.0, !m_fresh);
			break;
		case Low:
			value = clampParameter(value, 20.0, g_highest);
			edge(0, value, value > 20.0);
			break;
		case High:
			value = clampParameter(value, 20.0, g_highest);
			edge(Equalizer::g_bands - 1, value, value < g_highest);
			break;
		case HighAdjust:
		case HighAdjustOn:
			if (id == HighAdjust)
				m_highAdjust = clampParameter(value, -12.0, 12.0);
			else
				m_highAdjustOn = isOn(value);
			m_shelf.setParameter(Equalizer::parameter(1, Equalizer::Gain), m_highAdjust);
			m_shelf.setParameter(
				Equalizer::parameter(1, Equalizer::On), m_highAdjustOn && m_highAdjust != 0.0 ? 1.0 : 0.0);
			break;
		case Solo:
			m_solo.set(isOn(value) ? 1.0 : 0.0, !m_fresh);
			break;
		case Output:
			m_output.set(clampParameter(value, -24.0, 24.0), !m_fresh);
			break;
		default:
			break;
		}
	}

	void TapeMachine::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom,
		const float* const* /*sideChain*/, int /*sideChainChannels*/) noexcept
	{
		constexpr double most = 4.0; // k at 100 %
		const int count = std::min(channels, g_maxChannels);
		m_fresh = m_fresh && begin == end;
		for (size_t c = 0; c < static_cast<size_t>(count); ++c)
			std::copy(audio[c] + begin, audio[c] + end, m_channels[c] + begin);
		m_band.process(m_channels.data(), count, begin, end);
		double highestIn = 0.0;
		double highestOut = 0.0;
		for (uint32_t i = begin; i < end; ++i)
		{
			const double k = most * m_saturation.next();
			const double gain = std::sqrt(1.0 + k);
			for (size_t c = 0; c < static_cast<size_t>(count); ++c)
			{
				const double in = m_channels[c][i];
				const double out = k > 1e-6 ? std::tanh(k * in) / k : in;
				if (i >= measureFrom)
				{
					highestIn = std::max(highestIn, std::abs(in));
					highestOut = std::max(highestOut, std::abs(out));
				}
				audio[c][i] -= m_channels[c][i]; // what is outside the band
				m_channels[c][i] = static_cast<float>(out * gain);
			}
		}
		m_shelf.process(m_channels.data(), count, begin, end);
		double output = dbToGain(m_output.value());
		for (uint32_t i = begin; i < end; ++i)
		{
			if (!m_output.settled())
				output = dbToGain(m_output.next());
			const double rest = 1.0 - m_solo.next();
			for (size_t c = 0; c < static_cast<size_t>(count); ++c)
				audio[c][i] = flushDenormal(static_cast<float>(((rest * audio[c][i]) + m_channels[c][i]) * output));
		}
		m_reduction = highestIn > 0.0 ? std::min(gainToDb(highestOut / highestIn), 0.0) : 0.0;
	}
}
