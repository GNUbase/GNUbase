// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/dsp/chains.h"

#include <algorithm>
#include <cmath>

namespace gnubase::engine::dsp
{
	namespace
	{
		// -120 dB: quieter than this, the transient shaper hears silence.
		constexpr double g_quietest = 1e-6;

		double follow(double state, double target, double coefficient) noexcept
		{
			return target + ((state - target) * coefficient);
		}

		bool isOn(double value)
		{
			return clampParameter(value, 0.0, 1.0, true) != 0.0;
		}

		// The parameters of the chains' compressors and equalizers, in the order both chains have them.
		constexpr std::array<uint32_t, 5> g_compressorParameters = {
			Compressor::Threshold, Compressor::Ratio, Compressor::Attack, Compressor::Release, Compressor::Makeup};
		constexpr std::array<uint32_t, 7> g_equalizerParameters = {Equalizer::parameter(1, Equalizer::Frequency),
			Equalizer::parameter(1, Equalizer::Gain), Equalizer::parameter(2, Equalizer::Frequency),
			Equalizer::parameter(2, Equalizer::Gain), Equalizer::parameter(2, Equalizer::Q),
			Equalizer::parameter(4, Equalizer::Frequency), Equalizer::parameter(4, Equalizer::Gain)};

		void setCompressor(
			Compressor& compressor, double threshold, double ratio, double attack, double release) noexcept
		{
			compressor.setParameter(Compressor::Threshold, threshold);
			compressor.setParameter(Compressor::Ratio, ratio);
			compressor.setParameter(Compressor::Attack, attack);
			compressor.setParameter(Compressor::Release, release);
		}
	}

	// ---- TransientShaper ----

	void TransientShaper::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_rise = smoothingCoefficient(0.0002, sampleRate);
		m_slowRise = smoothingCoefficient(m_length / 1000.0, sampleRate);
		m_fall = smoothingCoefficient(0.06, sampleRate);
		m_slowFall = smoothingCoefficient(0.3, sampleRate);
		m_attack.setTime(g_smoothingSeconds, sampleRate);
		m_sustain.setTime(g_smoothingSeconds, sampleRate);
		m_output.setTime(g_smoothingSeconds, sampleRate);
		reset();
	}

	void TransientShaper::reset() noexcept
	{
		m_level = 0.0;
		m_slowStart = 0.0;
		m_slowEnd = 0.0;
		m_attack.finish();
		m_sustain.finish();
		m_output.finish();
		m_fresh = true;
	}

	void TransientShaper::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Attack:
			m_attack.set(clampParameter(value, -200.0, 200.0) / 100.0, !m_fresh);
			break;
		case Sustain:
			m_sustain.set(clampParameter(value, -200.0, 200.0) / 100.0, !m_fresh);
			break;
		case Length:
			m_length = clampParameter(value, 5.0, 200.0);
			m_slowRise = smoothingCoefficient(m_length / 1000.0, m_sampleRate);
			break;
		case Output:
			m_output.set(clampParameter(value, -24.0, 24.0), !m_fresh);
			break;
		default:
			break;
		}
	}

	void TransientShaper::process(float* const* audio, int channels, uint32_t begin, uint32_t end,
		uint32_t /*measureFrom*/, const float* const* sideChain, int sideChainChannels) noexcept
	{
		const int count = std::min(channels, g_maxChannels);
		const bool hasSideChain = sideChain != nullptr && sideChainChannels > 0;
		const int detected = hasSideChain ? std::min(sideChainChannels, g_maxChannels) : count;
		const float* const* detector = hasSideChain ? sideChain : audio;
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			double peak = 0.0;
			for (int c = 0; c < detected; ++c)
				peak = std::max(peak, static_cast<double>(std::abs(detector[c][i])));
			m_level = flushDenormal(follow(m_level, peak, peak > m_level ? m_rise : m_fall));
			m_slowStart = std::min(m_level, follow(m_slowStart, m_level, m_slowRise));
			m_slowEnd = std::max(m_level, flushDenormal(follow(m_slowEnd, m_level, m_slowFall)));

			const double level = std::max(m_level, g_quietest);
			const double starting = std::min(gainToDb(level / std::max(m_slowStart, g_quietest)), g_range);
			const double ringing = std::min(gainToDb(std::max(m_slowEnd, g_quietest) / level), g_range);
			const auto gain = static_cast<float>(
				dbToGain((starting * m_attack.next()) + (ringing * m_sustain.next()) + m_output.next()));
			for (int c = 0; c < count; ++c)
				audio[c][i] = flushDenormal(audio[c][i] * gain);
		}
	}

	// ---- Saturator ----

	void Saturator::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_drive.setTime(g_smoothingSeconds, sampleRate);
		reset();
	}

	void Saturator::reset() noexcept
	{
		m_drive.finish();
		m_fresh = true;
	}

	void Saturator::setParameter(uint32_t id, double value) noexcept
	{
		if (id == Drive)
			m_drive.set(clampParameter(value, 0.0, 24.0), !m_fresh);
	}

	void Saturator::process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept
	{
		const int count = std::min(channels, g_maxChannels);
		m_fresh = m_fresh && begin == end;
		double drive = m_drive.value();
		double gain = dbToGain(drive);
		double makeup = dbToGain(-drive / 2.0);
		for (uint32_t i = begin; i < end; ++i)
		{
			if (const double next = m_drive.next(); next != drive)
			{
				drive = next;
				gain = dbToGain(drive);
				makeup = dbToGain(-drive / 2.0);
			}
			for (int c = 0; c < count; ++c)
				audio[c][i] = flushDenormal(static_cast<float>(std::tanh(audio[c][i] * gain) * makeup));
		}
	}

	// ---- DeEsser ----

	DeEsser::DeEsser() : m_octaves(std::log2(6000.0), 1e-9)
	{
		setCompressor(m_compressor, -30.0, 4.0, 1.0, 60.0);
	}

	void DeEsser::prepare(double sampleRate, uint32_t maxFrames)
	{
		m_sampleRate = sampleRate;
		m_octaves.setTime(g_smoothingSeconds, sampleRate);
		m_compressor.prepare(sampleRate, maxFrames);
		reset();
	}

	void DeEsser::design() noexcept
	{
		m_highPass = Biquad::highPass(m_sampleRate, std::exp2(m_octaves.value()), std::sqrt(0.5));
	}

	void DeEsser::reset() noexcept
	{
		m_highStates.fill(BiquadState{});
		m_shelfStates.fill(BiquadState{});
		m_octaves.finish();
		design();
		m_shelf = Biquad{};
		m_compressor.reset();
		m_frame = 0;
		m_fresh = true;
	}

	void DeEsser::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Frequency:
			m_octaves.set(std::log2(clampParameter(value, 1000.0, 16000.0)), !m_fresh);
			design();
			break;
		case Threshold:
			m_compressor.setParameter(Compressor::Threshold, value);
			break;
		case Ratio:
			m_compressor.setParameter(Compressor::Ratio, value);
			break;
		default:
			break;
		}
	}

	void DeEsser::process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept
	{
		const int count = std::min(channels, g_maxChannels);
		m_fresh = m_fresh && begin == end;
		std::array<float, g_maxChannels> high{};
		std::array<float*, g_maxChannels> band{};
		for (size_t c = 0; c < band.size(); ++c)
			band[c] = &high[c];
		for (uint32_t i = begin; i < end; ++i, ++m_frame)
		{
			if (!m_octaves.settled())
			{
				m_octaves.next();
				design();
			}
			for (int c = 0; c < count; ++c)
			{
				BiquadState& state = m_highStates[static_cast<size_t>(c)];
				high[static_cast<size_t>(c)] = static_cast<float>(state.process(m_highPass, audio[c][i]));
				state.flush();
			}
			m_compressor.process(band.data(), count, 0, 1);
			if (m_frame % g_designInterval == 0)
				m_shelf = Biquad::highShelf(
					m_sampleRate, std::exp2(m_octaves.value()), std::sqrt(0.5), m_compressor.gainReduction());
			for (int c = 0; c < count; ++c)
			{
				BiquadState& state = m_shelfStates[static_cast<size_t>(c)];
				audio[c][i] = flushDenormal(static_cast<float>(state.process(m_shelf, audio[c][i])));
				state.flush();
			}
		}
	}

	// ---- Chain ----

	void Chain::prepareChain(double sampleRate, uint32_t maxFrames)
	{
		m_maxFrames = maxFrames;
		m_buffer.assign(static_cast<size_t>(g_maxChannels) * maxFrames, 0.0f);
		for (size_t c = 0; c < m_scratch.size(); ++c)
			m_scratch[c] = m_buffer.data() + (c * maxFrames);
		m_output.setTime(g_smoothingSeconds, sampleRate);
	}

	void Chain::setOutput(double db) noexcept
	{
		m_output.set(dbToGain(clampParameter(db, -24.0, 24.0)), glides());
	}

	// ---- DrumChain ----

	DrumChain::DrumChain()
	{
		setCompressor(m_compressor.core, -18.0, 3.0, 15.0, 120.0);
		m_saturation.core.setParameter(Saturator::Drive, 3.0);
		setCompressor(m_parallel.core, -36.0, 10.0, 1.0, 80.0);
		m_parallel.core.setParameter(Compressor::Makeup, 12.0);
		m_parallel.setLevel(0.2, false);
	}

	void DrumChain::prepare(double sampleRate, uint32_t maxFrames)
	{
		prepareChain(sampleRate, maxFrames);
		m_input.assign(static_cast<size_t>(g_maxChannels) * maxFrames, 0.0f);
		m_mix.setTime(g_smoothingSeconds, sampleRate);
		m_transient.prepare(sampleRate, maxFrames);
		m_compressor.prepare(sampleRate, maxFrames);
		m_saturation.prepare(sampleRate, maxFrames);
		m_eq.prepare(sampleRate, maxFrames);
		m_parallel.prepare(sampleRate, maxFrames);
		reset();
	}

	void DrumChain::reset() noexcept
	{
		m_transient.reset();
		m_compressor.reset();
		m_saturation.reset();
		m_eq.reset();
		m_parallel.reset();
		m_mix.finish();
		resetChain();
	}

	void DrumChain::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Mix:
			m_mix.set(clampParameter(value, 0.0, 100.0) / 100.0, glides());
			break;
		case Output:
			setOutput(value);
			break;
		case TransientOn:
			m_transient.setOn(isOn(value), glides());
			break;
		case TransientAttack:
			m_transient.core.setParameter(TransientShaper::Attack, value);
			break;
		case TransientSustain:
			m_transient.core.setParameter(TransientShaper::Sustain, value);
			break;
		case CompressorOn:
			m_compressor.setOn(isOn(value), glides());
			break;
		case SaturationOn:
			m_saturation.setOn(isOn(value), glides());
			break;
		case SaturationDrive:
			m_saturation.core.setParameter(Saturator::Drive, value);
			break;
		case EqOn:
			m_eq.setOn(isOn(value), glides());
			break;
		case ParallelOn:
			m_parallel.setOn(isOn(value), glides());
			break;
		case ParallelMix:
			m_parallel.setLevel(clampParameter(value, 0.0, 100.0) / 100.0, glides());
			break;
		default:
			if (id >= CompressorThreshold && id <= CompressorMakeup)
				m_compressor.core.setParameter(g_compressorParameters[id - CompressorThreshold], value);
			else if (id >= LowFrequency && id <= HighGain)
				m_eq.core.setParameter(g_equalizerParameters[id - LowFrequency], value);
			else if (id >= ParallelThreshold && id <= ParallelMakeup)
				m_parallel.core.setParameter(g_compressorParameters[id - ParallelThreshold], value);
			break;
		}
	}

	void DrumChain::process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept
	{
		run(audio, channels, begin, end,
			[this](float* const* piece, int count, uint32_t frames)
			{
				const bool blend = !m_mix.settled() || m_mix.value() != 1.0;
				const auto input = [this](int c) { return m_input.data() + (static_cast<size_t>(c) * maxFrames()); };
				if (blend)
					for (int c = 0; c < count; ++c)
						std::copy(piece[c], piece[c] + frames, input(c));
				m_transient.insert(piece, scratch(), count, frames);
				m_compressor.insert(piece, scratch(), count, frames);
				m_saturation.insert(piece, scratch(), count, frames);
				m_eq.insert(piece, scratch(), count, frames);
				m_parallel.insert(piece, scratch(), count, frames);
				if (!blend)
					return;
				for (uint32_t i = 0; i < frames; ++i)
				{
					const double mix = m_mix.next();
					if (mix == 1.0)
						continue;
					for (int c = 0; c < count; ++c)
					{
						const double dry = input(c)[i];
						piece[c][i] = flushDenormal(static_cast<float>(dry + ((piece[c][i] - dry) * mix)));
					}
				}
			});
	}

	// ---- VoiceChain ----

	VoiceChain::VoiceChain()
	{
		m_lowCut.core.setParameter(Equalizer::parameter(0, Equalizer::On), 1.0);
		m_lowCut.core.setParameter(Equalizer::parameter(0, Equalizer::Frequency), 80.0);
		setCompressor(m_compressor.core, -22.0, 3.0, 8.0, 120.0);
		m_saturation.core.setParameter(Saturator::Drive, 2.0);
		// The sends take only what the delay and the reverb make.
		m_delay.core.setParameter(Delay::Mix, 100.0);
		m_reverb.core.setParameter(Reverb::Mix, 100.0);
		m_delay.core.setParameter(Delay::Time, 120.0);
		m_delay.core.setParameter(Delay::Feedback, 15.0);
		m_reverb.core.setParameter(Reverb::Decay, 1.2);
		m_reverb.core.setParameter(Reverb::Predelay, 20.0);
		m_delay.setLevel(dbToGain(-24.0), false);
		m_reverb.setLevel(dbToGain(-20.0), false);
		updateTail();
	}

	void VoiceChain::prepare(double sampleRate, uint32_t maxFrames)
	{
		prepareChain(sampleRate, maxFrames);
		m_lowCut.prepare(sampleRate, maxFrames);
		m_deEsser.prepare(sampleRate, maxFrames);
		m_compressor.prepare(sampleRate, maxFrames);
		m_eq.prepare(sampleRate, maxFrames);
		m_saturation.prepare(sampleRate, maxFrames);
		m_delay.prepare(sampleRate, maxFrames);
		m_reverb.prepare(sampleRate, maxFrames);
		updateTail();
		reset();
	}

	void VoiceChain::reset() noexcept
	{
		m_lowCut.reset();
		m_deEsser.reset();
		m_compressor.reset();
		m_eq.reset();
		m_saturation.reset();
		m_delay.reset();
		m_reverb.reset();
		resetChain();
	}

	void VoiceChain::updateTail() noexcept
	{
		m_tail.store((m_delay.on() ? m_delay.core.tail() : 0) + (m_reverb.on() ? m_reverb.core.tail() : 0),
			std::memory_order_relaxed);
	}

	void VoiceChain::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Output:
			setOutput(value);
			break;
		case LowCutOn:
			m_lowCut.setOn(isOn(value), glides());
			break;
		case LowCutFrequency:
			m_lowCut.core.setParameter(Equalizer::parameter(0, Equalizer::Frequency), value);
			break;
		case DeEsserOn:
			m_deEsser.setOn(isOn(value), glides());
			break;
		case DeEsserFrequency:
			m_deEsser.core.setParameter(DeEsser::Frequency, value);
			break;
		case DeEsserThreshold:
			m_deEsser.core.setParameter(DeEsser::Threshold, value);
			break;
		case DeEsserRatio:
			m_deEsser.core.setParameter(DeEsser::Ratio, value);
			break;
		case CompressorOn:
			m_compressor.setOn(isOn(value), glides());
			break;
		case EqOn:
			m_eq.setOn(isOn(value), glides());
			break;
		case SaturationOn:
			m_saturation.setOn(isOn(value), glides());
			break;
		case SaturationDrive:
			m_saturation.core.setParameter(Saturator::Drive, value);
			break;
		case DelayOn:
			m_delay.setOn(isOn(value), glides());
			updateTail();
			break;
		case DelayTime:
			m_delay.core.setParameter(Delay::Time, clampParameter(value, 1.0, 1000.0));
			updateTail();
			break;
		case DelayFeedback:
			m_delay.core.setParameter(Delay::Feedback, clampParameter(value, 0.0, 90.0)); // never endless
			updateTail();
			break;
		case DelayLevel:
			m_delay.setLevel(dbToGain(clampParameter(value, -60.0, 0.0)), glides());
			break;
		case ReverbOn:
			m_reverb.setOn(isOn(value), glides());
			updateTail();
			break;
		case ReverbDecay:
			m_reverb.core.setParameter(Reverb::Decay, clampParameter(value, 0.1, 5.0));
			updateTail();
			break;
		case ReverbPredelay:
			m_reverb.core.setParameter(Reverb::Predelay, value);
			updateTail();
			break;
		case ReverbLevel:
			m_reverb.setLevel(dbToGain(clampParameter(value, -60.0, 0.0)), glides());
			break;
		default:
			if (id >= CompressorThreshold && id <= CompressorMakeup)
				m_compressor.core.setParameter(g_compressorParameters[id - CompressorThreshold], value);
			else if (id >= LowFrequency && id <= HighGain)
				m_eq.core.setParameter(g_equalizerParameters[id - LowFrequency], value);
			break;
		}
	}

	void VoiceChain::process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept
	{
		run(audio, channels, begin, end,
			[this](float* const* piece, int count, uint32_t frames)
			{
				m_lowCut.insert(piece, scratch(), count, frames);
				m_deEsser.insert(piece, scratch(), count, frames);
				m_compressor.insert(piece, scratch(), count, frames);
				m_eq.insert(piece, scratch(), count, frames);
				m_saturation.insert(piece, scratch(), count, frames);
				m_delay.send(piece, scratch(), count, frames);
				m_reverb.send(piece, scratch(), count, frames);
			});
	}
}
