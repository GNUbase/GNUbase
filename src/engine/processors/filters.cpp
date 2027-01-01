// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/processors/filters.h"

#include "engine/dsp/delay.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <string>
#include <utility>

namespace gnubase::engine::processors::filters
{
	namespace
	{
		constexpr double g_baseAutoCutoff = 100.0;        // Hz, the lowest cutoff of the auto filter in Auto mode
		constexpr double g_gateThreshold = 0.00316227766; // -50 dB: below it the auto filter's gate mutes
		constexpr double g_envelopeFloorDb = -48.0;       // the envelope level that maps to 0; 0 dBFS maps to 1
		constexpr double g_envelopeSnap = 1e-9;           // an envelope this close to its target has settled
		constexpr double g_dualSplit = 5.0; // position units on each side of zero where the dual filter crossfades
		constexpr double g_log2Octaves = 9.965784284662087; // log2(20 kHz / 20 Hz)
		constexpr double g_butterworth2 = 0.7071067811865476;
		constexpr double g_butterworth3 = 1.0;
		constexpr double g_butterworth4Low = 0.5411961001461970;
		constexpr double g_butterworth4High = 1.3065629648763766;

		// A 2-pole filter of the auto filter's and the step filter's types: 0 low pass, 1 band pass, 2 high pass.
		dsp::Biquad singleFilter(int type, double sampleRate, double cutoff, double q) noexcept
		{
			switch (type)
			{
			case 1:
				return dsp::Biquad::bandPass(sampleRate, cutoff, q);
			case 2:
				return dsp::Biquad::highPass(sampleRate, cutoff, q);
			default:
				return dsp::Biquad::lowPass(sampleRate, cutoff, q);
			}
		}

		struct MorphDesign
		{
			std::array<dsp::Biquad, 2> sections{};
		};

		// A morph filter's side: the first filter's choices 0 to 3 are low passes of 6, 12, 18 and 24 dB/oct and 4
		// and 5 band passes of 6 and 12 dB/oct on each side of the band; the second's are high passes and band
		// rejections. Unused sections stay pass-throughs.
		MorphDesign morphDesign(int choice, bool second, double sampleRate, double frequency, double qScale) noexcept
		{
			MorphDesign design;
			const auto clampQ = [qScale](double q) { return std::min(q * qScale, 15.0); };
			if (!second)
			{
				switch (choice)
				{
				case 0:
					design.sections[0] = dsp::Biquad::lowPass1(sampleRate, frequency);
					break;
				case 1:
					design.sections[0] = dsp::Biquad::lowPass(sampleRate, frequency, clampQ(g_butterworth2));
					break;
				case 2:
					design.sections[0] = dsp::Biquad::lowPass1(sampleRate, frequency);
					design.sections[1] = dsp::Biquad::lowPass(sampleRate, frequency, clampQ(g_butterworth3));
					break;
				case 3:
					design.sections[0] = dsp::Biquad::lowPass(sampleRate, frequency, clampQ(g_butterworth4Low));
					design.sections[1] = dsp::Biquad::lowPass(sampleRate, frequency, clampQ(g_butterworth4High));
					break;
				case 4:
					design.sections[0] = dsp::Biquad::bandPass(sampleRate, frequency, clampQ(0.7));
					break;
				default:
					design.sections[0] = dsp::Biquad::bandPass(sampleRate, frequency, clampQ(0.7));
					design.sections[1] = dsp::Biquad::bandPass(sampleRate, frequency, clampQ(0.7));
					break;
				}
				return design;
			}
			switch (choice)
			{
			case 0:
				design.sections[0] = dsp::Biquad::highPass1(sampleRate, frequency);
				break;
			case 1:
				design.sections[0] = dsp::Biquad::highPass(sampleRate, frequency, clampQ(g_butterworth2));
				break;
			case 2:
				design.sections[0] = dsp::Biquad::highPass1(sampleRate, frequency);
				design.sections[1] = dsp::Biquad::highPass(sampleRate, frequency, clampQ(g_butterworth3));
				break;
			case 3:
				design.sections[0] = dsp::Biquad::highPass(sampleRate, frequency, clampQ(g_butterworth4Low));
				design.sections[1] = dsp::Biquad::highPass(sampleRate, frequency, clampQ(g_butterworth4High));
				break;
			case 4:
				design.sections[0] = dsp::Biquad::bandReject(sampleRate, frequency, clampQ(0.7));
				break;
			default:
				design.sections[0] = dsp::Biquad::bandReject(sampleRate, frequency, clampQ(0.7));
				design.sections[1] = dsp::Biquad::bandReject(sampleRate, frequency, clampQ(0.7));
				break;
			}
			return design;
		}

		double envelopeLevel(double envelope) noexcept
		{
			return std::clamp((dsp::gainToDb(envelope) - g_envelopeFloorDb) / -g_envelopeFloorDb, 0.0, 1.0);
		}

		double randomBipolar(uint64_t seed, int64_t index) noexcept
		{
			uint64_t x = (seed * 0x9E3779B97F4A7C15ULL) ^ (static_cast<uint64_t>(index) * 0xBF58476D1CE4E5B9ULL);
			x = (x ^ (x >> 30U)) * 0xBF58476D1CE4E5B9ULL;
			x = (x ^ (x >> 27U)) * 0x94D049BB133111EBULL;
			x ^= x >> 31U;
			return (static_cast<double>(x >> 11U) / 4503599627370496.0) - 1.0;
		}
	}

	AutoFilter::AutoFilter()
	{
		update();
	}

	void AutoFilter::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_morphFrames = static_cast<uint32_t>(std::max(1L, std::lround(dsp::g_smoothingSeconds * sampleRate)));
		m_outputSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_resonanceSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_rangeSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_frequencyLogSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_mixSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		reset();
	}

	void AutoFilter::reset() noexcept
	{
		m_envelope = 0.0;
		m_gateGain = m_gate ? 0.0 : 1.0;
		for (dsp::BiquadState& state : m_state)
			state = {};
		m_frame = 0;
		m_discrete = false;
		m_fresh = true;
		update();
		m_outputSm.finish();
		m_resonanceSm.finish();
		m_rangeSm.finish();
		m_frequencyLogSm.finish();
		m_mixSm.finish();
		const double nyquist = 0.45 * m_sampleRate;
		const double cutoff =
			std::clamp(m_mode == 1 ? std::exp2(m_frequencyLogSm.value()) : g_baseAutoCutoff, 20.0, nyquist);
		const double q = g_butterworth2 + (7.292893218813452 * (m_resonanceSm.value() / 100.0));
		m_design.snap(designFilter(cutoff, q));
		m_designCutoff = cutoff;
		m_designQ = q;
		m_designType = m_type;
	}

	void AutoFilter::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case FilterType:
		{
			const int type = static_cast<int>(dsp::clampParameter(value, 0.0, 2.0, true));
			if (type != m_type)
			{
				m_type = type;
				if (!m_fresh)
					m_discrete = true;
			}
			break;
		}
		case Output:
			m_outputDb = dsp::clampParameter(value, -24.0, 24.0);
			break;
		case Resonance:
			m_resonance = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Mode:
		{
			const int mode = static_cast<int>(dsp::clampParameter(value, 0.0, 1.0, true));
			if (mode != m_mode)
			{
				m_mode = mode;
				if (!m_fresh)
					m_discrete = true;
			}
			break;
		}
		case Range:
			m_range = dsp::clampParameter(value, 0.0, 8.0);
			break;
		case Frequency:
			m_frequency = dsp::clampParameter(value, 20.0, 20000.0);
			break;
		case Mix:
			m_mix = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Attack:
			m_attackMs = dsp::clampParameter(value, 0.1, 500.0);
			break;
		case Gate:
			m_gate = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			break;
		case Release:
			m_releaseMs = dsp::clampParameter(value, 1.0, 5000.0);
			break;
		default:
			return;
		}
		update();
	}

	void AutoFilter::update() noexcept
	{
		const bool glide = !m_fresh;
		m_outputSm.set(dsp::dbToGain(m_outputDb), glide);
		m_resonanceSm.set(m_resonance, glide);
		m_rangeSm.set(m_range, glide);
		m_frequencyLogSm.set(std::log2(m_frequency), glide);
		m_mixSm.set(m_mix, glide);
		m_attackCoef = dsp::smoothingCoefficient(std::max(m_attackMs, 0.1) * 0.001, m_sampleRate);
		m_releaseCoef = dsp::smoothingCoefficient(std::max(m_releaseMs, 1.0) * 0.001, m_sampleRate);
		m_gateOpenCoef = dsp::smoothingCoefficient(0.002, m_sampleRate);
	}

	std::array<dsp::Biquad, 1> AutoFilter::designFilter(double cutoff, double q) const noexcept
	{
		return {singleFilter(m_type, m_sampleRate, cutoff, q)};
	}

	void AutoFilter::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t /*measureFrom*/,
		const float* const* sideChain, int sideChainChannels) noexcept
	{
		if (audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, dsp::g_maxChannels);
		const bool routed = sideChain != nullptr && sideChainChannels > 0;
		const int detected = routed ? std::min(sideChainChannels, dsp::g_maxChannels) : count;
		const float* const* const detector = routed ? sideChain : audio;
		const double nyquist = 0.45 * m_sampleRate;
		const bool fresh = m_fresh;
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			const uint64_t frame = m_frame + (i - begin);
			const bool snap = fresh && frame == 0;
			const double output = m_outputSm.next();
			const double resonance = m_resonanceSm.next();
			const double range = m_rangeSm.next();
			const double logFrequency = m_frequencyLogSm.next();
			const double mix = m_mixSm.next();
			double peak = 0.0;
			for (int c = 0; c < detected; ++c)
				peak = std::max(peak, std::abs(static_cast<double>(detector[c][i])));
			const double coefficient = peak > m_envelope ? m_attackCoef : m_releaseCoef;
			m_envelope = peak + ((m_envelope - peak) * coefficient);
			if (m_envelope < 1e-12)
				m_envelope = 0.0;
			else if (std::abs(m_envelope - peak) < g_envelopeSnap)
				m_envelope = peak;
			const double level = envelopeLevel(m_envelope);
			const double cutoffHz = std::clamp(
				m_mode == 1 ? std::exp2(logFrequency) : g_baseAutoCutoff * std::exp2(level * range), 20.0, nyquist);
			const double q = g_butterworth2 + (7.292893218813452 * (resonance / 100.0));
			const double gateTarget = (m_gate && m_envelope <= g_gateThreshold) ? 0.0 : 1.0;
			const double gateCoef = gateTarget > m_gateGain ? m_gateOpenCoef : m_releaseCoef;
			m_gateGain = gateTarget + ((m_gateGain - gateTarget) * gateCoef);
			if (m_gateGain < 1e-6 && gateTarget == 0.0)
				m_gateGain = 0.0;
			else if (std::abs(m_gateGain - gateTarget) < g_envelopeSnap)
				m_gateGain = gateTarget;
			const bool changed = cutoffHz != m_designCutoff || q != m_designQ || m_type != m_designType;
			if (m_discrete)
			{
				m_design.start(designFilter(cutoffHz, q), snap ? 0.0 : static_cast<double>(m_morphFrames));
				m_designCutoff = cutoffHz;
				m_designQ = q;
				m_designType = m_type;
				m_discrete = false;
			}
			else if (changed && !m_design.switching() && (snap || frame % detail::g_designInterval == 0))
			{
				m_design.start(designFilter(cutoffHz, q), snap ? 0.0 : static_cast<double>(detail::g_designInterval));
				m_designCutoff = cutoffHz;
				m_designQ = q;
				m_designType = m_type;
			}
			const std::array<dsp::Biquad, 1> coefficientSet = m_design.coefficients();
			const dsp::Biquad& filter = coefficientSet[0];
			const double gain = m_gateGain * output;
			for (int c = 0; c < count; ++c)
			{
				const double x = audio[c][i];
				const double wet = m_state[static_cast<size_t>(c)].process(filter, x);
				const double value = ((mix * wet) + ((1.0 - mix) * x)) * gain;
				audio[c][i] = static_cast<float>(value);
			}
			m_design.advance();
		}
		m_frame += end - begin;
	}

	DualFilter::DualFilter()
	{
		update();
	}

	void DualFilter::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_positionSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_resonanceSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		reset();
	}

	void DualFilter::reset() noexcept
	{
		for (dsp::BiquadState& state : m_lowState)
			state = {};
		for (dsp::BiquadState& state : m_highState)
			state = {};
		m_frame = 0;
		m_fresh = true;
		update();
		m_positionSm.finish();
		m_resonanceSm.finish();
		designAt(m_positionSm.value(), m_resonanceSm.value());
	}

	void DualFilter::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Position:
			m_position = dsp::clampParameter(value, -100.0, 100.0);
			break;
		case Resonance:
			m_resonance = dsp::clampParameter(value, 0.0, 100.0);
			break;
		default:
			return;
		}
		update();
	}

	void DualFilter::update() noexcept
	{
		const bool glide = !m_fresh;
		m_positionSm.set(m_position, glide);
		m_resonanceSm.set(m_resonance, glide);
	}

	void DualFilter::designAt(double position, double resonance) noexcept
	{
		const double nyquist = 0.45 * m_sampleRate;
		const double q = g_butterworth2 + (7.292893218813452 * (resonance / 100.0));
		const double p = position / 100.0;
		const double lowAmount = std::clamp(-p, 0.0, 1.0);
		const double highAmount = std::clamp(p, 0.0, 1.0);
		const double lowHz = std::clamp(20.0 * std::exp2((1.0 - lowAmount) * g_log2Octaves), 20.0, nyquist);
		const double highHz = std::clamp(20.0 * std::exp2(highAmount * g_log2Octaves), 20.0, nyquist);
		m_design.snap({dsp::Biquad::lowPass(m_sampleRate, lowHz, q), dsp::Biquad::highPass(m_sampleRate, highHz, q)});
		m_designLow = lowHz;
		m_designHigh = highHz;
		m_designQ = q;
	}

	void DualFilter::process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept
	{
		if (audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, dsp::g_maxChannels);
		const double nyquist = 0.45 * m_sampleRate;
		const bool fresh = m_fresh;
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			const uint64_t frame = m_frame + (i - begin);
			const bool snap = fresh && frame == 0;
			const double position = m_positionSm.next();
			const double resonance = m_resonanceSm.next();
			const double q = g_butterworth2 + (7.292893218813452 * (resonance / 100.0));
			const double p = position / 100.0;
			const double lowAmount = std::clamp(-p, 0.0, 1.0);
			const double highAmount = std::clamp(p, 0.0, 1.0);
			const double lowHz = std::clamp(20.0 * std::exp2((1.0 - lowAmount) * g_log2Octaves), 20.0, nyquist);
			const double highHz = std::clamp(20.0 * std::exp2(highAmount * g_log2Octaves), 20.0, nyquist);
			const bool changed = lowHz != m_designLow || highHz != m_designHigh || q != m_designQ;
			if (changed && !m_design.switching() && (snap || frame % detail::g_designInterval == 0))
			{
				const std::array<dsp::Biquad, 2> design = {
					dsp::Biquad::lowPass(m_sampleRate, lowHz, q), dsp::Biquad::highPass(m_sampleRate, highHz, q)};
				m_design.start(design, snap ? 0.0 : static_cast<double>(detail::g_designInterval));
				m_designLow = lowHz;
				m_designHigh = highHz;
				m_designQ = q;
			}
			const std::array<dsp::Biquad, 2> filters = m_design.coefficients();
			const double amount = std::clamp(std::abs(position) / g_dualSplit, 0.0, 1.0);
			const double weight = amount * amount * (3.0 - (2.0 * amount));
			for (int c = 0; c < count; ++c)
			{
				const auto channel = static_cast<size_t>(c);
				const double x = audio[c][i];
				const double lowOut = m_lowState[channel].process(filters[0], x);
				const double highOut = m_highState[channel].process(filters[1], x);
				const double filtered = position < 0.0 ? lowOut : highOut;
				audio[c][i] = static_cast<float>(((1.0 - weight) * x) + (weight * filtered));
			}
			m_design.advance();
		}
		m_frame += end - begin;
	}

	MorphFilter::MorphFilter()
	{
		update();
	}

	void MorphFilter::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_morphFrames = static_cast<uint32_t>(std::max(1L, std::lround(dsp::g_smoothingSeconds * sampleRate)));
		m_resonanceSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_frequencyLogSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_morphSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		reset();
	}

	void MorphFilter::reset() noexcept
	{
		for (auto& states : m_stateA)
			for (dsp::BiquadState& state : states)
				state = {};
		for (auto& states : m_stateB)
			for (dsp::BiquadState& state : states)
				state = {};
		m_frame = 0;
		m_discrete = false;
		m_fresh = true;
		update();
		m_resonanceSm.finish();
		m_frequencyLogSm.finish();
		m_morphSm.finish();
		const double frequency = std::clamp(std::exp2(m_frequencyLogSm.value()), 20.0, 0.45 * m_sampleRate);
		const double qScale = 1.0 + (4.0 * (m_resonanceSm.value() / 100.0));
		m_design.snap(designFilters(frequency, qScale));
		m_designFrequency = frequency;
		m_designQScale = qScale;
		m_designA = m_filterA;
		m_designB = m_filterB;
	}

	void MorphFilter::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case FilterA:
		{
			const int choice = static_cast<int>(dsp::clampParameter(value, 0.0, 5.0, true));
			if (choice != m_filterA)
			{
				m_filterA = choice;
				if (!m_fresh)
					m_discrete = true;
			}
			break;
		}
		case FilterB:
		{
			const int choice = static_cast<int>(dsp::clampParameter(value, 0.0, 5.0, true));
			if (choice != m_filterB)
			{
				m_filterB = choice;
				if (!m_fresh)
					m_discrete = true;
			}
			break;
		}
		case Resonance:
			m_resonance = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Frequency:
			m_frequency = dsp::clampParameter(value, 20.0, 20000.0);
			break;
		case Morph:
			m_morph = dsp::clampParameter(value, 0.0, 100.0);
			break;
		default:
			return;
		}
		update();
	}

	void MorphFilter::update() noexcept
	{
		const bool glide = !m_fresh;
		m_resonanceSm.set(m_resonance, glide);
		m_frequencyLogSm.set(std::log2(m_frequency), glide);
		m_morphSm.set(m_morph, glide);
	}

	std::array<dsp::Biquad, 4> MorphFilter::designFilters(double frequency, double qScale) const noexcept
	{
		const MorphDesign first = morphDesign(m_filterA, false, m_sampleRate, frequency, qScale);
		const MorphDesign second = morphDesign(m_filterB, true, m_sampleRate, frequency, qScale);
		return {first.sections[0], first.sections[1], second.sections[0], second.sections[1]};
	}

	void MorphFilter::process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept
	{
		if (audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, dsp::g_maxChannels);
		const double nyquist = 0.45 * m_sampleRate;
		const bool fresh = m_fresh;
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			const uint64_t frame = m_frame + (i - begin);
			const bool snap = fresh && frame == 0;
			const double resonance = m_resonanceSm.next();
			const double frequency = std::clamp(std::exp2(m_frequencyLogSm.next()), 20.0, nyquist);
			const double mix = m_morphSm.next() / 100.0;
			const double qScale = 1.0 + (4.0 * (resonance / 100.0));
			const bool changed = frequency != m_designFrequency || qScale != m_designQScale || m_filterA != m_designA ||
				m_filterB != m_designB;
			if (m_discrete)
			{
				m_design.start(designFilters(frequency, qScale), snap ? 0.0 : static_cast<double>(m_morphFrames));
				m_designFrequency = frequency;
				m_designQScale = qScale;
				m_designA = m_filterA;
				m_designB = m_filterB;
				m_discrete = false;
			}
			else if (changed && !m_design.switching() && (snap || frame % detail::g_designInterval == 0))
			{
				m_design.start(
					designFilters(frequency, qScale), snap ? 0.0 : static_cast<double>(detail::g_designInterval));
				m_designFrequency = frequency;
				m_designQScale = qScale;
				m_designA = m_filterA;
				m_designB = m_filterB;
			}
			const std::array<dsp::Biquad, 4> filters = m_design.coefficients();
			for (int c = 0; c < count; ++c)
			{
				const auto channel = static_cast<size_t>(c);
				const double x = audio[c][i];
				double a = x;
				double b = x;
				a = m_stateA[channel][0].process(filters[0], a);
				a = m_stateA[channel][1].process(filters[1], a);
				b = m_stateB[channel][0].process(filters[2], b);
				b = m_stateB[channel][1].process(filters[3], b);
				audio[c][i] = static_cast<float>(((1.0 - mix) * a) + (mix * b));
			}
			m_design.advance();
		}
		m_frame += end - begin;
	}

	Wah::Wah()
	{
		update();
	}

	void Wah::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_morphFrames = static_cast<uint32_t>(std::max(1L, std::lround(dsp::g_smoothingSeconds * sampleRate)));
		m_freqLowLog.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_freqHighLog.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_widthLowSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_widthHighSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_gainLowSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_gainHighSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_pedalSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_sideAttackCoef = dsp::smoothingCoefficient(0.002, sampleRate);
		m_sideReleaseCoef = dsp::smoothingCoefficient(0.1, sampleRate);
		reset();
	}

	void Wah::reset() noexcept
	{
		for (auto& states : m_state)
			for (dsp::BiquadState& state : states)
				state = {};
		m_sideEnvelope = 0.0;
		m_frame = 0;
		m_discrete = false;
		m_fresh = true;
		update();
		m_freqLowLog.finish();
		m_freqHighLog.finish();
		m_widthLowSm.finish();
		m_widthHighSm.finish();
		m_gainLowSm.finish();
		m_gainHighSm.finish();
		m_pedalSm.finish();
		const double t = std::clamp(m_pedalSm.value(), 0.0, 100.0) / 100.0;
		const double frequency =
			std::clamp(std::exp2(m_freqLowLog.value() + ((m_freqHighLog.value() - m_freqLowLog.value()) * t)), 20.0,
				0.45 * m_sampleRate);
		const double width = m_widthLowSm.value() + ((m_widthHighSm.value() - m_widthLowSm.value()) * t);
		const double q = 0.5 + (7.5 * (width / 100.0));
		m_design.snap(designFilter(frequency, q));
		m_designFrequency = frequency;
		m_designQ = q;
		m_designSlope = m_slope;
	}

	void Wah::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Pedal:
			m_pedal = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case FreqLow:
			m_freqLow = dsp::clampParameter(value, 20.0, 20000.0);
			break;
		case FreqHigh:
			m_freqHigh = dsp::clampParameter(value, 20.0, 20000.0);
			break;
		case WidthLow:
			m_widthLow = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case WidthHigh:
			m_widthHigh = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case GainLow:
			m_gainLow = dsp::clampParameter(value, -24.0, 24.0);
			break;
		case GainHigh:
			m_gainHigh = dsp::clampParameter(value, -24.0, 24.0);
			break;
		case Slope:
		{
			const int slope = static_cast<int>(dsp::clampParameter(value, 0.0, 1.0, true));
			if (slope != m_slope)
			{
				m_slope = slope;
				if (!m_fresh)
					m_discrete = true;
			}
			break;
		}
		default:
			return;
		}
		update();
	}

	void Wah::update() noexcept
	{
		const bool glide = !m_fresh;
		m_freqLowLog.set(std::log2(m_freqLow), glide);
		m_freqHighLog.set(std::log2(m_freqHigh), glide);
		m_widthLowSm.set(m_widthLow, glide);
		m_widthHighSm.set(m_widthHigh, glide);
		m_gainLowSm.set(m_gainLow, glide);
		m_gainHighSm.set(m_gainHigh, glide);
		m_pedalSm.set(m_pedal, glide);
	}

	std::array<dsp::Biquad, 2> Wah::designFilter(double frequency, double q) const noexcept
	{
		const dsp::Biquad band = dsp::Biquad::bandPass(m_sampleRate, frequency, q);
		return {band, m_slope == 1 ? band : dsp::Biquad{}};
	}

	void Wah::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t /*measureFrom*/,
		const float* const* sideChain, int sideChainChannels) noexcept
	{
		if (audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, dsp::g_maxChannels);
		const bool routed = sideChain != nullptr && sideChainChannels > 0;
		const int detected = routed ? std::min(sideChainChannels, dsp::g_maxChannels) : 0;
		const double nyquist = 0.45 * m_sampleRate;
		const bool fresh = m_fresh;
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			const uint64_t frame = m_frame + (i - begin);
			const bool snap = fresh && frame == 0;
			const double logLow = m_freqLowLog.next();
			const double logHigh = m_freqHighLog.next();
			const double widthLow = m_widthLowSm.next();
			const double widthHigh = m_widthHighSm.next();
			const double gainLow = m_gainLowSm.next();
			const double gainHigh = m_gainHighSm.next();
			if (routed)
			{
				double peak = 0.0;
				for (int c = 0; c < detected; ++c)
					peak = std::max(peak, std::abs(static_cast<double>(sideChain[c][i])));
				const double coefficient = peak > m_sideEnvelope ? m_sideAttackCoef : m_sideReleaseCoef;
				m_sideEnvelope = peak + ((m_sideEnvelope - peak) * coefficient);
				if (m_sideEnvelope < 1e-12)
					m_sideEnvelope = 0.0;
				else if (std::abs(m_sideEnvelope - peak) < g_envelopeSnap)
					m_sideEnvelope = peak;
				m_pedalSm.setTarget(envelopeLevel(m_sideEnvelope) * 100.0);
			}
			else
			{
				m_pedalSm.setTarget(m_pedal);
			}
			const double pedal = std::clamp(m_pedalSm.next(), 0.0, 100.0);
			const double t = pedal / 100.0;
			const double frequency = std::clamp(std::exp2(logLow + ((logHigh - logLow) * t)), 20.0, nyquist);
			const double width = widthLow + ((widthHigh - widthLow) * t);
			const double q = 0.5 + (7.5 * (width / 100.0));
			const double gain = dsp::dbToGain(gainLow + ((gainHigh - gainLow) * t));
			const bool changed = frequency != m_designFrequency || q != m_designQ || m_slope != m_designSlope;
			if (m_discrete)
			{
				m_design.start(designFilter(frequency, q), snap ? 0.0 : static_cast<double>(m_morphFrames));
				m_designFrequency = frequency;
				m_designQ = q;
				m_designSlope = m_slope;
				m_discrete = false;
			}
			else if (changed && !m_design.switching() && (snap || frame % detail::g_designInterval == 0))
			{
				m_design.start(designFilter(frequency, q), snap ? 0.0 : static_cast<double>(detail::g_designInterval));
				m_designFrequency = frequency;
				m_designQ = q;
				m_designSlope = m_slope;
			}
			const std::array<dsp::Biquad, 2> filters = m_design.coefficients();
			for (int c = 0; c < count; ++c)
			{
				const auto channel = static_cast<size_t>(c);
				double value = audio[c][i];
				value = m_state[channel][0].process(filters[0], value);
				value = m_state[channel][1].process(filters[1], value);
				audio[c][i] = static_cast<float>(value * gain);
			}
			m_design.advance();
		}
		m_frame += end - begin;
	}

	StepFilter::StepFilter()
	{
		for (auto& pattern : m_cutoffSteps)
			pattern.fill(0.5);
		for (auto& pattern : m_resonanceSteps)
			pattern.fill(0.5);
		update();
	}

	void StepFilter::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_morphFrames = static_cast<uint32_t>(std::max(1L, std::lround(dsp::g_smoothingSeconds * sampleRate)));
		m_lfo.prepare(sampleRate);
		m_mixSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_outputSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_hardClipSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_modernSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_cutoffLogSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_resonanceSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		reset();
	}

	void StepFilter::reset() noexcept
	{
		for (dsp::BiquadState& state : m_state)
			state = {};
		m_lfo.reset();
		m_randomCycle = 0;
		m_randomPattern = -1;
		m_randomCutoff = 0.0;
		m_randomResonance = 0.0;
		m_frame = 0;
		m_discrete = false;
		m_started = false;
		m_fresh = true;
		update();
		m_mixSm.finish();
		m_outputSm.finish();
		m_cutoffLogSm.finish();
		m_resonanceSm.finish();
		m_hardClipSm.finish();
		m_modernSm.finish();
		const double cutoff = std::clamp(std::exp2(m_cutoffLogSm.value()), 20.0, 0.45 * m_sampleRate);
		const double q = g_butterworth2 + (7.292893218813452 * (m_resonanceSm.value() / 100.0));
		m_design.snap(designFilter(cutoff, q));
		m_designCutoff = cutoff;
		m_designQ = q;
		m_designType = m_type;
	}

	void StepFilter::setParameter(uint32_t id, double value) noexcept
	{
		if (id >= g_cutoffStepBase && id < g_resonanceStepBase)
		{
			const uint32_t index = id - g_cutoffStepBase;
			m_cutoffSteps[index / 16][index % 16] = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			return;
		}
		if (id >= g_resonanceStepBase && id < g_parameterCount)
		{
			const uint32_t index = id - g_resonanceStepBase;
			m_resonanceSteps[index / 16][index % 16] = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			return;
		}
		switch (id)
		{
		case FilterType:
		{
			const int type = static_cast<int>(dsp::clampParameter(value, 0.0, 2.0, true));
			if (type != m_type)
			{
				m_type = type;
				if (!m_fresh)
					m_discrete = true;
			}
			break;
		}
		case FilterMode:
			m_mode = static_cast<int>(dsp::clampParameter(value, 0.0, 1.0, true));
			break;
		case Mix:
			m_mix = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case BaseCutoff:
			m_baseCutoff = dsp::clampParameter(value, 20.0, 20000.0);
			break;
		case CutoffRandom:
			m_cutoffRandom = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case BaseResonance:
			m_baseResonance = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case ResonanceRandom:
			m_resonanceRandom = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Rate:
			m_rate = static_cast<int>(dsp::clampParameter(value, 0.0, 15.0, true));
			break;
		case Sync:
			m_sync = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			break;
		case HardClip:
			m_hardClip = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Glide:
			m_glide = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Output:
			m_outputDb = dsp::clampParameter(value, -24.0, 24.0);
			break;
		case Pattern:
			m_pattern = static_cast<int>(dsp::clampParameter(value, 0.0, 7.0, true));
			break;
		case RateHz:
			m_rateHz = dsp::clampParameter(value, 0.01, 20.0);
			break;
		default:
			return;
		}
		update();
	}

	void StepFilter::setTransport(const graph::TransportBlock& transport) noexcept
	{
		m_lfo.setTransport(transport);
	}

	void StepFilter::update() noexcept
	{
		m_lfo.setRate(m_rateHz, m_sync, m_rate);
		m_lfo.setFactor(1);
		const bool glide = !m_fresh;
		m_mixSm.set(m_mix, glide);
		m_outputSm.set(dsp::dbToGain(m_outputDb), glide);
		m_hardClipSm.set(m_hardClip, glide);
		m_modernSm.set(m_mode == 1 ? 1.0 : 0.0, glide);
		const double glideSeconds = dsp::g_smoothingSeconds + ((m_glide / 100.0) * 0.18);
		m_cutoffLogSm.setTime(glideSeconds, m_sampleRate);
		m_resonanceSm.setTime(glideSeconds, m_sampleRate);
	}

	std::array<dsp::Biquad, 1> StepFilter::designFilter(double cutoff, double q) const noexcept
	{
		return {singleFilter(m_type, m_sampleRate, cutoff, q)};
	}

	void StepFilter::process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept
	{
		if (audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, dsp::g_maxChannels);
		const double nyquist = 0.45 * m_sampleRate;
		const bool fresh = m_fresh;
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			const uint64_t frame = m_frame + (i - begin);
			const bool snap = fresh && frame == 0;
			const double output = m_outputSm.next();
			const double mix = m_mixSm.next();
			const double modern = m_modernSm.next();
			const double hardClip = m_hardClipSm.next();
			const double cycles = m_lfo.next(i);
			const auto whole = static_cast<int64_t>(std::floor(cycles));
			const int step = static_cast<int>(((whole % 16) + 16) % 16);
			const int64_t patternCycle = whole >= 0 ? whole / 16 : -(((-whole) + 15) / 16);
			if (patternCycle != m_randomCycle || m_pattern != m_randomPattern)
			{
				m_randomCycle = patternCycle;
				m_randomPattern = m_pattern;
				m_randomCutoff = randomBipolar(3 + static_cast<uint64_t>(m_pattern), patternCycle);
				m_randomResonance = randomBipolar(19 + static_cast<uint64_t>(m_pattern), patternCycle);
			}
			const double cutoffStep = m_cutoffSteps[static_cast<size_t>(m_pattern)][static_cast<size_t>(step)];
			const double resonanceStep = m_resonanceSteps[static_cast<size_t>(m_pattern)][static_cast<size_t>(step)];
			const double cutoffLog = std::log2(dsp::clampParameter(m_baseCutoff, 20.0, 20000.0)) +
				((cutoffStep - 0.5) * 6.0) + (m_randomCutoff * (m_cutoffRandom / 100.0) * 3.0);
			const double resonance = std::clamp(m_baseResonance + ((resonanceStep - 0.5) * 100.0) +
					(m_randomResonance * (m_resonanceRandom / 100.0) * 50.0),
				0.0, 100.0);
			m_cutoffLogSm.setTarget(cutoffLog);
			m_resonanceSm.setTarget(resonance);
			if (!m_started)
			{
				m_cutoffLogSm.finish();
				m_resonanceSm.finish();
				m_started = true;
			}
			const double cutoff = std::clamp(std::exp2(m_cutoffLogSm.next()), 20.0, nyquist);
			const double res = std::clamp(m_resonanceSm.next(), 0.0, 100.0);
			const double q = g_butterworth2 + (7.292893218813452 * (res / 100.0));
			const double drive = 1.0 + ((hardClip / 100.0) * 9.0);
			const bool changed = cutoff != m_designCutoff || q != m_designQ || m_type != m_designType;
			if (m_discrete)
			{
				m_design.start(designFilter(cutoff, q), snap ? 0.0 : static_cast<double>(m_morphFrames));
				m_designCutoff = cutoff;
				m_designQ = q;
				m_designType = m_type;
				m_discrete = false;
			}
			else if (changed && !m_design.switching() && (snap || frame % detail::g_designInterval == 0))
			{
				m_design.start(designFilter(cutoff, q), snap ? 0.0 : static_cast<double>(detail::g_designInterval));
				m_designCutoff = cutoff;
				m_designQ = q;
				m_designType = m_type;
			}
			const std::array<dsp::Biquad, 1> coefficientSet = m_design.coefficients();
			const dsp::Biquad& filter = coefficientSet[0];
			for (int c = 0; c < count; ++c)
			{
				const double x = audio[c][i];
				double wet = m_state[static_cast<size_t>(c)].process(filter, x);
				const double clipped = std::clamp(wet * drive, -1.0, 1.0);
				wet += (clipped - wet) * modern;
				const double value = (mix * wet) + ((1.0 - mix) * x);
				audio[c][i] = static_cast<float>(value * output);
			}
			m_design.advance();
		}
		m_frame += end - begin;
	}

	SteepLowPass::SteepLowPass()
	{
		update();
	}

	void SteepLowPass::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_frequencyLogSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_resampleSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		update();
		reset();
	}

	void SteepLowPass::reset() noexcept
	{
		for (std::array<dsp::BiquadState, 8>& channel : m_state)
			for (dsp::BiquadState& state : channel)
				state = {};
		m_held = {};
		m_holdCounter = {};
		m_frame = 0;
		m_fresh = true;
		update();
		m_frequencyLogSm.finish();
		m_resampleSm.finish();
		const double nyquist = 0.45 * m_sampleRate;
		const double cutoff = std::clamp(std::exp2(m_frequencyLogSm.value()), 20.0, nyquist);
		m_design.snap(designFilter(cutoff));
		m_designCutoff = cutoff;
	}

	void SteepLowPass::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Frequency:
			m_frequency = dsp::clampParameter(value, 20.0, 20000.0);
			break;
		case Resample:
			m_resample = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			break;
		default:
			return;
		}
		update();
	}

	void SteepLowPass::update() noexcept
	{
		const bool glide = !m_fresh;
		m_frequencyLogSm.set(std::log2(std::clamp(m_frequency, 20.0, 20000.0)), glide);
		m_resampleSm.set(m_resample ? 1.0 : 0.0, glide);
	}

	std::array<dsp::Biquad, 8> SteepLowPass::designFilter(double cutoff) const noexcept
	{
		std::array<dsp::Biquad, 8> sections{};
		const double frequency = std::clamp(cutoff, 20.0, 0.45 * m_sampleRate);
		for (int k = 0; k < 8; ++k)
		{
			const double angle = (dsp::g_pi * static_cast<double>((2 * k) + 1)) / 32.0;
			const double q = 1.0 / (2.0 * std::cos(angle));
			sections[static_cast<size_t>(k)] = dsp::Biquad::lowPass(m_sampleRate, frequency, q);
		}
		return sections;
	}

	void SteepLowPass::process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept
	{
		if (audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, dsp::g_maxChannels);
		const double nyquist = 0.45 * m_sampleRate;
		const bool fresh = m_fresh;
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			const uint64_t frame = m_frame + (i - begin);
			const bool snap = fresh && frame == 0;
			const double logFrequency = m_frequencyLogSm.next();
			const double resample = m_resampleSm.next();
			const double cutoff = std::clamp(std::exp2(logFrequency), 20.0, nyquist);
			if (cutoff != m_designCutoff && (snap || frame % detail::g_designInterval == 0))
			{
				m_design.start(designFilter(cutoff), snap ? 0.0 : static_cast<double>(detail::g_designInterval));
				m_designCutoff = cutoff;
			}
			const std::array<dsp::Biquad, 8> coefficients = m_design.coefficients();
			const auto step = static_cast<uint32_t>(std::clamp(std::lround(m_sampleRate / (2.0 * cutoff)), 1L, 4096L));
			for (int c = 0; c < count; ++c)
			{
				const auto index = static_cast<size_t>(c);
				const double x = audio[c][i];
				if (m_holdCounter[index] == 0)
					m_held[index] = x;
				++m_holdCounter[index];
				if (m_holdCounter[index] >= step)
					m_holdCounter[index] = 0;
				double value = x + ((m_held[index] - x) * resample);
				for (size_t section = 0; section < 8; ++section)
					value = m_state[index][section].process(coefficients[section], value);
				audio[c][i] = static_cast<float>(value);
			}
			m_design.advance();
		}
		m_frame += end - begin;
	}

	namespace
	{
		ParameterInfo number(
			uint32_t id, std::string name, double minimum, double maximum, double defaultValue, std::string unit = {})
		{
			return {id, std::move(name), minimum, maximum, defaultValue, std::move(unit), false, 0, {}};
		}

		ParameterInfo choice(uint32_t id, std::string name, std::vector<std::string> options, double defaultValue)
		{
			const auto maximum = static_cast<double>(options.size() - 1);
			return {id, std::move(name), 0.0, maximum, defaultValue, {}, true,
				static_cast<uint32_t>(options.size() - 1), std::move(options)};
		}

		ParameterInfo onOff(uint32_t id, std::string name, bool on)
		{
			return choice(id, std::move(name), {"Off", "On"}, on ? 1.0 : 0.0);
		}

		std::vector<std::string> noteNames()
		{
			std::vector<std::string> names;
			for (const dsp::Delay::NoteValue& note : dsp::Delay::noteValues())
				names.emplace_back(note.name);
			return names;
		}
	}

	std::vector<ParameterInfo> autoFilterParameters()
	{
		using E = AutoFilter;
		return {choice(E::FilterType, "Filter type", {"Low pass", "Band pass", "High pass"}, 0.0),
			number(E::Output, "Output", -24.0, 24.0, 0.0, "dB"),
			number(E::Resonance, "Resonance", 0.0, 100.0, 50.0, "%"),
			choice(E::Mode, "Modulation", {"Auto", "Manual"}, 0.0), number(E::Range, "Range", 0.0, 8.0, 7.0, "oct"),
			number(E::Frequency, "Frequency", 20.0, 20000.0, 1000.0, "Hz"),
			number(E::Mix, "Mix", 0.0, 100.0, 100.0, "%"), number(E::Attack, "Attack", 0.1, 500.0, 10.0, "ms"),
			onOff(E::Gate, "Gate", false), number(E::Release, "Release", 1.0, 5000.0, 200.0, "ms")};
	}

	std::vector<ParameterInfo> dualFilterParameters()
	{
		using E = DualFilter;
		return {number(E::Position, "Position", -100.0, 100.0, 0.0),
			number(E::Resonance, "Resonance", 0.0, 100.0, 50.0, "%")};
	}

	std::vector<ParameterInfo> morphFilterParameters()
	{
		using E = MorphFilter;
		return {choice(E::FilterA, "Filter A",
					{"Low pass 6 dB/oct", "Low pass 12 dB/oct", "Low pass 18 dB/oct", "Low pass 24 dB/oct",
						"Band pass 6 dB/oct", "Band pass 12 dB/oct"},
					3.0),
			choice(E::FilterB, "Filter B",
				{"High pass 6 dB/oct", "High pass 12 dB/oct", "High pass 18 dB/oct", "High pass 24 dB/oct",
					"Band reject 6 dB/oct", "Band reject 12 dB/oct"},
				3.0),
			number(E::Resonance, "Resonance factor", 0.0, 100.0, 50.0, "%"),
			number(E::Frequency, "Frequency", 20.0, 20000.0, 1000.0, "Hz"),
			number(E::Morph, "Morph factor", 0.0, 100.0, 50.0, "%")};
	}

	std::vector<ParameterInfo> wahParameters()
	{
		using E = Wah;
		return {number(E::Pedal, "Pedal", 0.0, 100.0, 0.0, "%"),
			number(E::FreqLow, "Freq low", 20.0, 20000.0, 400.0, "Hz"),
			number(E::FreqHigh, "Freq high", 20.0, 20000.0, 2000.0, "Hz"),
			number(E::WidthLow, "Width low (resonance)", 0.0, 100.0, 50.0, "%"),
			number(E::WidthHigh, "Width high (resonance)", 0.0, 100.0, 50.0, "%"),
			number(E::GainLow, "Gain low", -24.0, 24.0, 0.0, "dB"),
			number(E::GainHigh, "Gain high", -24.0, 24.0, 0.0, "dB"),
			choice(E::Slope, "Filter slope", {"6 dB/oct", "12 dB/oct"}, 1.0)};
	}

	std::vector<ParameterInfo> stepFilterParameters()
	{
		using E = StepFilter;
		std::vector<ParameterInfo> parameters = {
			choice(E::FilterType, "Filter type", {"Low pass", "Band pass", "High pass"}, 0.0),
			choice(E::FilterMode, "Filter mode", {"Classic", "Modern"}, 0.0),
			number(E::Mix, "Mix", 0.0, 100.0, 100.0, "%"),
			number(E::BaseCutoff, "Base cutoff", 20.0, 20000.0, 1000.0, "Hz"),
			number(E::CutoffRandom, "Cutoff random", 0.0, 100.0, 0.0, "%"),
			number(E::BaseResonance, "Base resonance", 0.0, 100.0, 50.0, "%"),
			number(E::ResonanceRandom, "Resonance random", 0.0, 100.0, 0.0, "%"),
			number(E::RateHz, "Rate", 0.01, 20.0, 1.0, "Hz"), onOff(E::Sync, "Sync", true),
			choice(E::Rate, "Note", noteNames(), 4.0), number(E::HardClip, "Hard clip", 0.0, 100.0, 50.0, "%"),
			number(E::Glide, "Glide", 0.0, 100.0, 0.0, "%"), number(E::Output, "Output", -24.0, 24.0, 0.0, "dB"),
			choice(E::Pattern, "Pattern", {"1", "2", "3", "4", "5", "6", "7", "8"}, 0.0)};
		parameters.reserve(14 + (2 * 8 * 16));
		for (int pattern = 0; pattern < 8; ++pattern)
			for (int step = 0; step < 16; ++step)
				parameters.push_back(number(E::cutoffStep(pattern, step),
					"Pattern " + std::to_string(pattern + 1) + " cutoff step " + std::to_string(step + 1), 0.0, 100.0,
					50.0, "%"));
		for (int pattern = 0; pattern < 8; ++pattern)
			for (int step = 0; step < 16; ++step)
				parameters.push_back(number(E::resonanceStep(pattern, step),
					"Pattern " + std::to_string(pattern + 1) + " resonance step " + std::to_string(step + 1), 0.0,
					100.0, 50.0, "%"));
		return parameters;
	}

	std::vector<ParameterInfo> steepLowPassParameters()
	{
		using E = SteepLowPass;
		return {number(E::Frequency, "Frequency", 20.0, 20000.0, 1000.0, "Hz"), onOff(E::Resample, "Resample", false)};
	}

	const std::vector<ProgramInfo>* filterPrograms(const std::string& id)
	{
		using Au = AutoFilter;
		using Du = DualFilter;
		using Mo = MorphFilter;
		using Wa = Wah;
		using St = StepFilter;
		using Sl = SteepLowPass;
		static const std::vector<ProgramInfo> autoFilter = {
			{"Auto low pass",
				{{Au::FilterType, 0.0}, {Au::Mode, 0.0}, {Au::Resonance, 40.0}, {Au::Range, 7.0}, {Au::Mix, 100.0},
					{Au::Attack, 10.0}, {Au::Gate, 0.0}, {Au::Release, 200.0}, {Au::Output, 0.0}}},
			{"Manual low pass",
				{{Au::FilterType, 0.0}, {Au::Mode, 1.0}, {Au::Frequency, 800.0}, {Au::Resonance, 60.0},
					{Au::Mix, 100.0}, {Au::Output, 0.0}}},
			{"Auto band pass",
				{{Au::FilterType, 1.0}, {Au::Mode, 0.0}, {Au::Resonance, 50.0}, {Au::Range, 5.0}, {Au::Mix, 100.0},
					{Au::Attack, 5.0}, {Au::Release, 300.0}, {Au::Output, 0.0}}}};
		static const std::vector<ProgramInfo> dualFilter = {
			{"Low pass", {{Du::Position, -60.0}, {Du::Resonance, 50.0}}},
			{"High pass", {{Du::Position, 60.0}, {Du::Resonance, 50.0}}},
			{"Resonant low pass", {{Du::Position, -40.0}, {Du::Resonance, 80.0}}}};
		static const std::vector<ProgramInfo> morphFilter = {
			{"Low to high",
				{{Mo::FilterA, 3.0}, {Mo::FilterB, 3.0}, {Mo::Resonance, 50.0}, {Mo::Frequency, 800.0},
					{Mo::Morph, 50.0}}},
			{"Band sweep",
				{{Mo::FilterA, 5.0}, {Mo::FilterB, 5.0}, {Mo::Resonance, 60.0}, {Mo::Frequency, 1200.0},
					{Mo::Morph, 50.0}}},
			{"Wide morph",
				{{Mo::FilterA, 1.0}, {Mo::FilterB, 1.0}, {Mo::Resonance, 30.0}, {Mo::Frequency, 600.0},
					{Mo::Morph, 30.0}}}};
		static const std::vector<ProgramInfo> wah = {
			{"Classic",
				{{Wa::Pedal, 30.0}, {Wa::FreqLow, 400.0}, {Wa::FreqHigh, 2000.0}, {Wa::WidthLow, 50.0},
					{Wa::WidthHigh, 60.0}, {Wa::GainLow, 0.0}, {Wa::GainHigh, 0.0}, {Wa::Slope, 1.0}}},
			{"Auto",
				{{Wa::Pedal, 0.0}, {Wa::FreqLow, 300.0}, {Wa::FreqHigh, 2500.0}, {Wa::WidthLow, 60.0},
					{Wa::WidthHigh, 60.0}, {Wa::Slope, 1.0}}},
			{"Sweet",
				{{Wa::Pedal, 50.0}, {Wa::FreqLow, 500.0}, {Wa::FreqHigh, 1800.0}, {Wa::WidthLow, 70.0},
					{Wa::WidthHigh, 40.0}, {Wa::GainLow, 2.0}, {Wa::GainHigh, -2.0}, {Wa::Slope, 0.0}}}};
		static const std::vector<ProgramInfo> stepFilter = []
		{
			const auto make = [](const char* name, double baseCutoff, double baseResonance,
								  std::initializer_list<double> cutoffs, double glide, double mode, double hardClip)
			{
				ProgramInfo program{name,
					{{St::FilterType, 0.0}, {St::FilterMode, mode}, {St::Mix, 100.0}, {St::BaseCutoff, baseCutoff},
						{St::CutoffRandom, 0.0}, {St::BaseResonance, baseResonance}, {St::ResonanceRandom, 0.0},
						{St::RateHz, 1.0}, {St::Rate, 4.0}, {St::Sync, 1.0}, {St::HardClip, hardClip},
						{St::Glide, glide}, {St::Output, 0.0}, {St::Pattern, 0.0}}};
				int step = 0;
				for (const double cutoff : cutoffs)
					if (step < 16)
						program.values.emplace_back(St::cutoffStep(0, step++), cutoff);
				return program;
			};
			return std::vector<ProgramInfo>{
				make("Pulse", 800.0, 60.0,
					{95.0, 15.0, 95.0, 15.0, 95.0, 15.0, 95.0, 15.0, 95.0, 15.0, 95.0, 15.0, 95.0, 15.0, 95.0, 15.0},
					30.0, 0.0, 0.0),
				make("Ramp", 600.0, 50.0,
					{10.0, 25.0, 40.0, 55.0, 70.0, 85.0, 100.0, 85.0, 70.0, 55.0, 40.0, 25.0, 10.0, 25.0, 40.0, 55.0},
					50.0, 0.0, 0.0),
				make("Clip", 900.0, 70.0,
					{90.0, 90.0, 10.0, 10.0, 90.0, 90.0, 10.0, 10.0, 90.0, 90.0, 10.0, 10.0, 90.0, 90.0, 10.0, 10.0},
					0.0, 1.0, 80.0)};
		}();
		if (id == "autoFilter")
			return &autoFilter;
		if (id == "dualFilter")
			return &dualFilter;
		if (id == "morphFilter")
			return &morphFilter;
		if (id == "wah")
			return &wah;
		if (id == "stepFilter")
			return &stepFilter;
		static const std::vector<ProgramInfo> steepLowPass = {
			{"Deep", {{Sl::Frequency, 400.0}, {Sl::Resample, 0.0}}},
			{"Muffled", {{Sl::Frequency, 200.0}, {Sl::Resample, 0.0}}},
			{"Lo-fi", {{Sl::Frequency, 600.0}, {Sl::Resample, 1.0}}}};
		if (id == "steepLowPass")
			return &steepLowPass;
		return nullptr;
	}
}
