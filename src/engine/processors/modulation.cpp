// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/processors/modulation.h"

#include "engine/dsp/delay.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <utility>

namespace gnubase::engine::processors::modulation
{
	namespace detail
	{
		void DelayLine::allocate(size_t length)
		{
			buffer.assign(length, 0.0f);
			write = 0;
		}

		void DelayLine::clear() noexcept
		{
			std::fill(buffer.begin(), buffer.end(), 0.0f);
			write = 0;
		}

		float DelayLine::read(double delay) const noexcept
		{
			const size_t length = buffer.size();
			if (length < 4)
				return 0.0f;
			const double clamped = std::clamp(delay, 2.0, static_cast<double>(length - 2));
			const double whole = std::floor(clamped);
			const auto fraction = static_cast<float>(clamped - whole);
			const auto back = static_cast<size_t>(whole);
			const auto at = [this, length](size_t samples) -> double
			{
				const size_t offset = samples % length;
				return buffer[write >= offset ? write - offset : write + length - offset];
			};
			const double y0 = at(back);
			if (fraction == 0.0f)
				return static_cast<float>(y0);
			const double ym1 = at(back - 1);
			const double y1 = at(back + 1);
			const double y2 = at(back + 2);
			const double t = fraction;
			const double a = (-0.5 * ym1) + (1.5 * y0) - (1.5 * y1) + (0.5 * y2);
			const double b = ym1 - (2.5 * y0) + (2.0 * y1) - (0.5 * y2);
			const double c = (-0.5 * ym1) + (0.5 * y1);
			const double value = (((((a * t) + b) * t) + c) * t) + y0;
			return static_cast<float>(value);
		}

		void DelayLine::push(float sample) noexcept
		{
			buffer[write] = sample;
			write = write + 1 == buffer.size() ? 0 : write + 1;
		}

		void JumpSmoother::prepare(double rate) noexcept
		{
			coefficient = dsp::smoothingCoefficient(dsp::g_smoothingSeconds, rate);
		}

		void JumpSmoother::reset() noexcept
		{
			offset = 0.0;
			last = 0.0;
			started = false;
		}

		double JumpSmoother::next(double target, bool jump) noexcept
		{
			if (!started)
			{
				started = true;
				last = target;
				offset = 0.0;
				return target;
			}
			if (jump)
				offset = last - target;
			const double value = target + offset;
			offset *= coefficient;
			if (std::abs(offset) < 1e-12)
				offset = 0.0;
			last = value;
			return value;
		}

		void Lfo::prepare(double rate) noexcept
		{
			sampleRate = rate;
		}

		void Lfo::reset() noexcept
		{
			cycles = 0.0;
			lastPosition = 0;
			hadPosition = false;
			started = false;
			jumped = false;
		}

		void Lfo::setRate(double hz, bool useSync, int noteValue) noexcept
		{
			rateHz = hz;
			sync = useSync;
			note = noteValue;
		}

		void Lfo::setFactor(int factorValue) noexcept
		{
			factor = std::max(factorValue, 1);
		}

		void Lfo::setTransport(const graph::TransportBlock& transport) noexcept
		{
			position = transport.position;
			playing = transport.playing;
			tempo = transport.tempo > 0.0 ? transport.tempo : 120.0;
			segments = transport.segments;
			segmentCount = transport.segmentCount;
			tempoMap = transport.tempoMap;
		}

		namespace
		{
			double noteQuarters(int noteValue, int factorValue) noexcept
			{
				const auto& values = dsp::Delay::noteValues();
				const int index = std::clamp(noteValue, 0, static_cast<int>(values.size()) - 1);
				return values[static_cast<size_t>(index)].quarters * static_cast<double>(std::max(factorValue, 1));
			}

			double quartersAt(
				const gnubase::time::TempoMap* tempoMap, int64_t pos, double sampleRate, double tempo) noexcept
			{
				if (tempoMap != nullptr)
					return tempoMap->toTicksExact(static_cast<double>(pos) / sampleRate) /
						static_cast<double>(gnubase::time::g_ticksPerQuarter);
				return static_cast<double>(pos) / sampleRate * tempo / 60.0;
			}
		}

		double Lfo::periodSeconds() const noexcept
		{
			if (sync)
			{
				double bpm = tempo;
				if (tempoMap != nullptr && hadPosition)
					bpm = tempoMap->bpmAt(tempoMap->toTicks(lastPosition, sampleRate));
				return noteQuarters(note, factor) * 60.0 / std::max(bpm, 1e-6);
			}
			return 1.0 / std::max(rateHz, 1e-6);
		}

		double Lfo::squareEdge() const noexcept
		{
			return std::clamp(0.002 / std::max(periodSeconds(), 1e-6), 0.0, 0.25);
		}

		double Lfo::next(uint32_t offset) noexcept
		{
			jumped = false;
			if (!playing)
			{
				hadPosition = false;
				const double period =
					std::max(sync ? noteQuarters(note, factor) * 60.0 / std::max(tempo, 1e-6) * sampleRate
								  : sampleRate / std::max(rateHz, 1e-6),
						1.0);
				const double current = cycles;
				cycles += 1.0 / period;
				started = true;
				return current;
			}
			int64_t pos = position + static_cast<int64_t>(offset);
			for (size_t s = 0; s < segmentCount; ++s)
			{
				const graph::TransportSegment& segment = segments[s];
				if (offset < segment.offset + segment.frames)
				{
					pos = segment.position + static_cast<int64_t>(offset) - static_cast<int64_t>(segment.offset);
					break;
				}
			}
			const bool discontinuity = hadPosition && pos != lastPosition + 1;
			double value = 0.0;
			if (sync)
			{
				if ((!hadPosition && started) || discontinuity)
					jumped = true;
				value = quartersAt(tempoMap, pos, sampleRate, tempo) / noteQuarters(note, factor);
				cycles = value;
			}
			else
			{
				if (!hadPosition || discontinuity)
				{
					if (started)
						jumped = true;
					cycles = static_cast<double>(pos) / sampleRate * rateHz;
				}
				value = cycles;
				cycles += rateHz / sampleRate;
			}
			lastPosition = pos;
			hadPosition = true;
			started = true;
			return value;
		}

		uint32_t tailFrames(double feedback, double longestFrames) noexcept
		{
			constexpr auto endless = std::numeric_limits<uint32_t>::max();
			const double magnitude = std::abs(feedback);
			if (magnitude >= 1.0)
				return endless;
			double repeats = 1.0;
			if (magnitude > 0.0)
				repeats += std::ceil(std::log(std::pow(10.0, -90.0 / 20.0)) / std::log(magnitude));
			return static_cast<uint32_t>(std::clamp(repeats * longestFrames, 1.0, static_cast<double>(endless - 1)));
		}

		namespace
		{
			double randomBipolar(uint64_t seed, int64_t index) noexcept
			{
				uint64_t x = (seed * 0x9E3779B97F4A7C15ULL) ^ (static_cast<uint64_t>(index) * 0xBF58476D1CE4E5B9ULL);
				x = (x ^ (x >> 30U)) * 0xBF58476D1CE4E5B9ULL;
				x = (x ^ (x >> 27U)) * 0x94D049BB133111EBULL;
				x ^= x >> 31U;
				return (static_cast<double>(x >> 11U) / 4503599627370496.0) - 1.0;
			}
		}

		double lfoValue(int waveform, double cycles, double offset, uint64_t seed, double edge) noexcept
		{
			const double total = cycles + offset;
			const double p = total - std::floor(total);
			const auto cycle = static_cast<int64_t>(std::floor(total));
			switch (static_cast<Waveform>(waveform))
			{
			case Waveform::Sine:
				return std::sin(2.0 * dsp::g_pi * p);
			case Waveform::Triangle:
			{
				const double x = p + 0.25 - std::floor(p + 0.25);
				return 1.0 - (4.0 * std::abs(x - 0.5));
			}
			case Waveform::Square:
			{
				if (edge <= 0.0)
					return p < 0.5 ? 1.0 : -1.0;
				const double width = std::min(edge, 0.5);
				const double half = 0.5 * width;
				if (p < half)
					return -1.0 + (2.0 * ((p + half) / width));
				if (p < 0.5 - half)
					return 1.0;
				if (p < 0.5 + half)
					return 1.0 - (2.0 * ((p - (0.5 - half)) / width));
				if (p < 1.0 - half)
					return -1.0;
				return -1.0 + (2.0 * ((p - (1.0 - half)) / width));
			}
			case Waveform::RandomOneShot:
			case Waveform::RandomContinuous:
			{
				const bool oneShot = waveform == static_cast<int>(Waveform::RandomOneShot);
				const int64_t which = oneShot ? static_cast<int64_t>(0) : cycle;
				const double x = p * 8.0;
				const auto segment = static_cast<int64_t>(std::floor(x));
				const double fraction = x - static_cast<double>(segment);
				const int64_t nextSegment = oneShot && segment == 7 ? 0 : segment + 1;
				const double a = randomBipolar(seed, (which * 8) + segment);
				const double b = randomBipolar(seed, (which * 8) + nextSegment);
				return a + ((b - a) * fraction);
			}
			}
			return 0.0;
		}

		void SideChain::prepare(double sampleRate) noexcept
		{
			attack = dsp::smoothingCoefficient(0.001, sampleRate);
			release = dsp::smoothingCoefficient(0.05, sampleRate);
			rise = 1.0 - dsp::smoothingCoefficient(0.005, sampleRate);
			fall = 1.0 - dsp::smoothingCoefficient(0.1, sampleRate);
			smooth = 1.0 - dsp::smoothingCoefficient(0.015, sampleRate);
		}

		void SideChain::reset() noexcept
		{
			envelope.fill(0.0);
			smoothed.fill(0.0);
			blend.fill(0.0);
		}

		void SideChain::setThreshold(double db) noexcept
		{
			threshold = dsp::dbToGain(db);
		}

		double SideChain::next(const float* const* sideChain, int sideChainChannels, int channel, bool routed,
			uint32_t frame, double& level) noexcept
		{
			const size_t index = channel >= 0 && static_cast<size_t>(channel) < envelope.size()
				? static_cast<size_t>(channel)
				: envelope.size() - 1;
			double peak = 0.0;
			if (routed && sideChain != nullptr && sideChainChannels > 0)
			{
				const int source = std::min(std::max(channel, 0), sideChainChannels - 1);
				peak = std::abs(sideChain[source][frame]);
			}
			double& env = envelope[index];
			const double coefficient = peak > env ? attack : release;
			env = peak + ((env - peak) * coefficient);
			const bool active = env > threshold;
			double& mix = blend[index];
			mix += ((active ? 1.0 : 0.0) - mix) * (active ? rise : fall);
			double& smoothLevel = smoothed[index];
			smoothLevel += (env - smoothLevel) * smooth;
			level = std::clamp(smoothLevel, 0.0, 1.0);
			return mix;
		}

		void WetFilter::prepare(double rate) noexcept
		{
			sampleRate = rate;
			lowOctaves.setTime(dsp::g_smoothingSeconds, rate);
			highOctaves.setTime(dsp::g_smoothingSeconds, rate);
			frame = 0;
			for (dsp::BiquadState& state : lowState)
				state = {};
			for (dsp::BiquadState& state : highState)
				state = {};
		}

		void WetFilter::setFrequencies(double lowHz, double highHz, bool glide) noexcept
		{
			const double nyquist = 0.45 * sampleRate;
			const double low = std::clamp(lowHz, 20.0, nyquist);
			const double high = std::clamp(highHz, 20.0, nyquist);
			lowOctaves.set(std::log2(low), glide);
			highOctaves.set(std::log2(high), glide);
			if (!glide)
			{
				lowOctaves.finish();
				highOctaves.finish();
				design();
			}
		}

		void WetFilter::reset() noexcept
		{
			for (dsp::BiquadState& state : lowState)
				state = {};
			for (dsp::BiquadState& state : highState)
				state = {};
			frame = 0;
			lowOctaves.finish();
			highOctaves.finish();
			design();
		}

		void WetFilter::design() noexcept
		{
			const double nyquist = 0.45 * sampleRate;
			const double low = std::clamp(std::exp2(lowOctaves.value()), 20.0, nyquist);
			const double high = std::clamp(std::exp2(highOctaves.value()), 20.0, nyquist);
			lowCut = dsp::Biquad::highPass1(sampleRate, low);
			highCut = dsp::Biquad::lowPass1(sampleRate, high);
		}

		void WetFilter::advance() noexcept
		{
			if (!lowOctaves.settled() || !highOctaves.settled())
			{
				lowOctaves.next();
				highOctaves.next();
				if ((lowOctaves.settled() && highOctaves.settled()) || frame % 16 == 0)
					design();
			}
			++frame;
		}

		double WetFilter::process(int channel, double x) noexcept
		{
			const size_t index =
				static_cast<size_t>(channel) < lowState.size() ? static_cast<size_t>(channel) : lowState.size() - 1;
			const double cut = lowState[index].process(lowCut, x);
			return highState[index].process(highCut, cut);
		}
	}

	template <int Stages> ChorusCore<Stages>::ChorusCore()
	{
		if constexpr (Stages == 2)
		{
			m_delayMs = 15.0;
			m_rateHz = 0.4;
		}
		update();
	}

	template <int Stages> void ChorusCore<Stages>::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_length = static_cast<size_t>(std::ceil(detail::g_maxDelaySeconds * sampleRate)) + 2;
		for (std::array<detail::DelayLine, 2>& stage : m_lines)
			for (detail::DelayLine& line : stage)
				line.allocate(m_length);
		for (detail::Lfo& lfo : m_lfo)
			lfo.prepare(sampleRate);
		m_sideChain.prepare(sampleRate);
		m_filter.prepare(sampleRate);
		m_delaySm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_widthSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_spatialSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_mixSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		for (std::array<detail::JumpSmoother, 2>& stage : m_jump)
			for (detail::JumpSmoother& smoother : stage)
				smoother.prepare(sampleRate);
		update();
		reset();
	}

	template <int Stages> void ChorusCore<Stages>::reset() noexcept
	{
		if (m_length == 0)
			return;
		for (std::array<detail::DelayLine, 2>& stage : m_lines)
			for (detail::DelayLine& line : stage)
				line.clear();
		for (detail::Lfo& lfo : m_lfo)
			lfo.reset();
		for (std::array<detail::JumpSmoother, 2>& stage : m_jump)
			for (detail::JumpSmoother& smoother : stage)
				smoother.reset();
		m_jumpPending = false;
		m_sideChain.reset();
		m_filter.reset();
		m_delaySm.finish();
		m_widthSm.finish();
		m_spatialSm.finish();
		m_mixSm.finish();
		m_fresh = true;
	}

	template <int Stages> void ChorusCore<Stages>::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Delay:
			m_delayMs = dsp::clampParameter(value, 1.0, 100.0);
			break;
		case Width:
			m_width = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Spatial:
			m_spatial = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Mix:
			m_mix = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Rate:
			m_rateHz = dsp::clampParameter(value, 0.01, 20.0);
			break;
		case Sync:
			m_sync = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			m_jumpPending = true;
			break;
		case Note:
			m_note = static_cast<int>(dsp::clampParameter(value, 0.0, 15.0, true));
			m_jumpPending = true;
			break;
		case Waveform:
			m_waveform = static_cast<int>(dsp::clampParameter(value, 0.0, 1.0, true));
			m_jumpPending = true;
			break;
		case LoFilter:
			m_loHz = dsp::clampParameter(value, 20.0, 20000.0);
			break;
		case HiFilter:
			m_hiHz = dsp::clampParameter(value, 20.0, 20000.0);
			break;
		case Threshold:
			m_thresholdDb = dsp::clampParameter(value, -80.0, 0.0);
			break;
		default:
			return;
		}
		update();
	}

	template <int Stages> void ChorusCore<Stages>::setTransport(const graph::TransportBlock& transport) noexcept
	{
		for (detail::Lfo& lfo : m_lfo)
			lfo.setTransport(transport);
	}

	template <int Stages> void ChorusCore<Stages>::update() noexcept
	{
		for (detail::Lfo& lfo : m_lfo)
			lfo.setRate(m_rateHz, m_sync, m_note);
		m_sideChain.setThreshold(m_thresholdDb);
		const bool glide = !m_fresh;
		m_filter.setFrequencies(m_loHz, m_hiHz, glide);
		m_delaySm.set(m_delayMs, glide);
		m_widthSm.set(m_width, glide);
		m_spatialSm.set(m_spatial, glide);
		m_mixSm.set(m_mix, glide);
		m_tail.store(static_cast<uint32_t>(
						 std::min<size_t>(static_cast<size_t>(Stages) * m_length, static_cast<size_t>(0xFFFFFFFFu))),
			std::memory_order_relaxed);
	}

	template <int Stages> void ChorusCore<Stages>::process(float* const* audio, int channels, uint32_t begin,
		uint32_t end, uint32_t /*measureFrom*/, const float* const* sideChain, int sideChainChannels) noexcept
	{
		if (m_length == 0 || audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, 2);
		const bool routed = sideChain != nullptr && sideChainChannels > 0;
		m_fresh = m_fresh && begin == end;
		const auto maxFrames = static_cast<double>(m_length - 3);
		for (uint32_t i = begin; i < end; ++i)
		{
			std::array<double, static_cast<size_t>(Stages)> cycles{};
			bool lfoJump = false;
			for (size_t stage = 0; stage < cycles.size(); ++stage)
			{
				cycles[stage] = m_lfo[stage].next(i);
				lfoJump = lfoJump || m_lfo[stage].jumped;
			}
			const bool jump = lfoJump || m_jumpPending;
			m_jumpPending = false;
			m_filter.advance();
			const double delayMs = m_delaySm.next();
			const double width = m_widthSm.next();
			const double spatial = m_spatialSm.next();
			const double mix = m_mixSm.next();
			const double dry = 1.0 - mix;
			for (int c = 0; c < count; ++c)
			{
				double sideLevel = 0.0;
				const double blend = m_sideChain.next(sideChain, sideChainChannels, c, routed, i, sideLevel);
				const double spatialOffset = c == 1 ? spatial * 0.25 : 0.0;
				double signal = audio[c][i];
				for (size_t stage = 0; stage < static_cast<size_t>(Stages); ++stage)
				{
					const double lfo = detail::lfoValue(
						m_waveform, cycles[stage], spatialOffset + (0.5 * static_cast<double>(stage)), 1);
					double u = 0.5 + (0.5 * lfo);
					if (blend > 0.0)
						u = (u * (1.0 - blend)) + (sideLevel * blend);
					const double mod = (2.0 * u) - 1.0;
					const double swing = delayMs * 0.5 * width;
					const double raw = std::clamp((delayMs + (swing * mod)) * 0.001 * m_sampleRate, 1.0, maxFrames);
					const double frames =
						std::clamp(m_jump[stage][static_cast<size_t>(c)].next(raw, jump), 1.0, maxFrames);
					detail::DelayLine& line = m_lines[stage][static_cast<size_t>(c)];
					const double delayed = line.read(frames);
					line.push(static_cast<float>(signal));
					if (stage + 1 == static_cast<size_t>(Stages))
						signal = delayed;
					else
						signal = 0.5 * (signal + delayed);
				}
				const double filtered = m_filter.process(c, signal);
				audio[c][i] = static_cast<float>((dry * audio[c][i]) + (mix * filtered));
			}
		}
	}

	template class ChorusCore<1>;
	template class ChorusCore<2>;

	Flanger::Flanger()
	{
		update();
	}

	void Flanger::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_length = static_cast<size_t>(std::ceil(detail::g_maxDelaySeconds * sampleRate)) + 2;
		for (detail::DelayLine& line : m_lines)
			line.allocate(m_length);
		m_lfo.prepare(sampleRate);
		m_sideChain.prepare(sampleRate);
		m_filter.prepare(sampleRate);
		m_delaySm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_feedbackSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_manualSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_spatialSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_mixSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_loSweepSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_hiSweepSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		for (detail::JumpSmoother& smoother : m_jump)
			smoother.prepare(sampleRate);
		update();
		reset();
	}

	void Flanger::reset() noexcept
	{
		if (m_length == 0)
			return;
		for (detail::DelayLine& line : m_lines)
			line.clear();
		for (detail::JumpSmoother& smoother : m_jump)
			smoother.reset();
		m_jumpPending = false;
		m_lfo.reset();
		m_sideChain.reset();
		m_filter.reset();
		m_delaySm.finish();
		m_feedbackSm.finish();
		m_manualSm.finish();
		m_spatialSm.finish();
		m_mixSm.finish();
		m_loSweepSm.finish();
		m_hiSweepSm.finish();
		m_fresh = true;
	}

	void Flanger::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Delay:
			m_delayMs = dsp::clampParameter(value, 0.1, 20.0);
			break;
		case Feedback:
			m_feedback = dsp::clampParameter(value, -100.0, 100.0) / 100.0;
			break;
		case Mode:
			m_mode = static_cast<int>(dsp::clampParameter(value, 0.0, 1.0, true));
			m_jumpPending = true;
			break;
		case Rate:
			m_rateHz = dsp::clampParameter(value, 0.01, 20.0);
			break;
		case Sync:
			m_sync = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			m_jumpPending = true;
			break;
		case Note:
			m_note = static_cast<int>(dsp::clampParameter(value, 0.0, 15.0, true));
			m_jumpPending = true;
			break;
		case Manual:
			m_manual = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Spatial:
			m_spatial = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Mix:
			m_mix = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case LoRange:
			m_loRange = dsp::clampParameter(value, 20.0, 20000.0);
			break;
		case HiRange:
			m_hiRange = dsp::clampParameter(value, 20.0, 20000.0);
			break;
		case Waveform:
			m_waveform = static_cast<int>(dsp::clampParameter(value, 0.0, 1.0, true));
			m_jumpPending = true;
			break;
		case LoFilter:
			m_loHz = dsp::clampParameter(value, 20.0, 20000.0);
			break;
		case HiFilter:
			m_hiHz = dsp::clampParameter(value, 20.0, 20000.0);
			break;
		case Threshold:
			m_thresholdDb = dsp::clampParameter(value, -80.0, 0.0);
			break;
		default:
			return;
		}
		update();
	}

	void Flanger::setTransport(const graph::TransportBlock& transport) noexcept
	{
		m_lfo.setTransport(transport);
	}

	void Flanger::update() noexcept
	{
		m_lfo.setRate(m_rateHz, m_sync, m_note);
		m_sideChain.setThreshold(m_thresholdDb);
		const bool glide = !m_fresh;
		m_filter.setFrequencies(m_loHz, m_hiHz, glide);
		const double feedback = std::clamp(m_feedback, -0.95, 0.95);
		m_delaySm.set(m_delayMs, glide);
		m_feedbackSm.set(feedback, glide);
		m_manualSm.set(m_manual, glide);
		m_spatialSm.set(m_spatial, glide);
		m_mixSm.set(m_mix, glide);
		m_loSweepSm.set(1000.0 / (2.0 * m_loRange), glide);
		m_hiSweepSm.set(1000.0 / (2.0 * m_hiRange), glide);
		const double longestMs = m_delayMs + (1000.0 / (2.0 * std::max(m_loRange, 1.0)));
		// No std::clamp: MSVC 19.52 compiles it to an invalid memory access here in optimized builds (#3361).
		const double frames = std::min(std::round(longestMs * 0.001 * m_sampleRate), static_cast<double>(m_length));
		const double longest = std::max(frames, 1.0);
		m_tail.store(detail::tailFrames(feedback, longest), std::memory_order_relaxed);
	}

	void Flanger::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t /*measureFrom*/,
		const float* const* sideChain, int sideChainChannels) noexcept
	{
		if (m_length == 0 || audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, 2);
		const bool routed = sideChain != nullptr && sideChainChannels > 0;
		m_fresh = m_fresh && begin == end;
		const auto maxFrames = static_cast<double>(m_length - 3);
		for (uint32_t i = begin; i < end; ++i)
		{
			const double cycles = m_lfo.next(i);
			const bool jump = m_lfo.jumped || m_jumpPending;
			m_jumpPending = false;
			m_filter.advance();
			const double delayMs = m_delaySm.next();
			const double feedback = m_feedbackSm.next();
			const double manual = m_manualSm.next();
			const double spatial = m_spatialSm.next();
			const double mix = m_mixSm.next();
			const double loSweep = m_loSweepSm.next();
			const double hiSweep = m_hiSweepSm.next();
			const double dry = 1.0 - mix;
			const double effectGain = std::sqrt(std::max(0.0, 1.0 - (feedback * feedback)));
			for (int c = 0; c < count; ++c)
			{
				double sideLevel = 0.0;
				const double blend = m_sideChain.next(sideChain, sideChainChannels, c, routed, i, sideLevel);
				double mod = m_mode == 1 ? ((2.0 * manual) - 1.0)
										 : detail::lfoValue(m_waveform, cycles, c == 1 ? spatial * 0.25 : 0.0, 1);
				if (blend > 0.0)
					mod = (mod * (1.0 - blend)) + (((2.0 * sideLevel) - 1.0) * blend);
				const double sweep = loSweep + ((hiSweep - loSweep) * (0.5 + (0.5 * mod)));
				const double raw = std::clamp((delayMs + sweep) * 0.001 * m_sampleRate, 1.0, maxFrames);
				const double frames = std::clamp(m_jump[static_cast<size_t>(c)].next(raw, jump), 1.0, maxFrames);
				const float x = audio[c][i];
				detail::DelayLine& line = m_lines[static_cast<size_t>(c)];
				const double delayed = line.read(frames);
				line.push(dsp::flushDenormal(static_cast<float>(x + (feedback * delayed))));
				const double wet = m_filter.process(c, delayed) * effectGain;
				audio[c][i] = static_cast<float>((dry * x) + (mix * wet));
			}
		}
	}

	Phaser::Phaser()
	{
		update();
	}

	void Phaser::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_lfo.prepare(sampleRate);
		m_sideChain.prepare(sampleRate);
		m_filter.prepare(sampleRate);
		m_feedbackSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_widthSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_manualSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_spatialSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_mixSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		for (detail::JumpSmoother& smoother : m_jump)
			smoother.prepare(sampleRate);
		update();
		reset();
	}

	void Phaser::reset() noexcept
	{
		m_lfo.reset();
		m_sideChain.reset();
		m_filter.reset();
		for (auto& channel : m_state)
			channel.fill(0.0);
		m_feedbackState.fill(0.0);
		for (detail::JumpSmoother& smoother : m_jump)
			smoother.reset();
		m_jumpPending = false;
		m_feedbackSm.finish();
		m_widthSm.finish();
		m_manualSm.finish();
		m_spatialSm.finish();
		m_mixSm.finish();
		m_fresh = true;
	}

	void Phaser::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Feedback:
			m_feedback = dsp::clampParameter(value, -100.0, 100.0) / 100.0;
			break;
		case Width:
			m_width = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Mode:
			m_mode = static_cast<int>(dsp::clampParameter(value, 0.0, 1.0, true));
			m_jumpPending = true;
			break;
		case Rate:
			m_rateHz = dsp::clampParameter(value, 0.01, 20.0);
			break;
		case Sync:
			m_sync = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			m_jumpPending = true;
			break;
		case Note:
			m_note = static_cast<int>(dsp::clampParameter(value, 0.0, 15.0, true));
			m_jumpPending = true;
			break;
		case Manual:
			m_manual = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Spatial:
			m_spatial = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Mix:
			m_mix = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case LoFilter:
			m_loHz = dsp::clampParameter(value, 20.0, 20000.0);
			break;
		case HiFilter:
			m_hiHz = dsp::clampParameter(value, 20.0, 20000.0);
			break;
		case Threshold:
			m_thresholdDb = dsp::clampParameter(value, -80.0, 0.0);
			break;
		default:
			return;
		}
		update();
	}

	void Phaser::setTransport(const graph::TransportBlock& transport) noexcept
	{
		m_lfo.setTransport(transport);
	}

	void Phaser::update() noexcept
	{
		m_lfo.setRate(m_rateHz, m_sync, m_note);
		m_sideChain.setThreshold(m_thresholdDb);
		const bool glide = !m_fresh;
		m_filter.setFrequencies(m_loHz, m_hiHz, glide);
		const double feedback = std::clamp(m_feedback, -0.95, 0.95);
		m_feedbackSm.set(feedback, glide);
		m_widthSm.set(m_width, glide);
		m_manualSm.set(m_manual, glide);
		m_spatialSm.set(m_spatial, glide);
		m_mixSm.set(m_mix, glide);
		const double minHz = std::clamp(1000.0 * std::pow(2.0, -2.5 * m_width), 20.0, 0.45 * m_sampleRate);
		const double stageDelay = 1.0 / std::max(std::tan(dsp::g_pi * minHz / m_sampleRate), 1e-6);
		m_tail.store(detail::tailFrames(feedback, stageDelay * detail::g_apStages), std::memory_order_relaxed);
	}

	void Phaser::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t /*measureFrom*/,
		const float* const* sideChain, int sideChainChannels) noexcept
	{
		if (audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, 2);
		const bool routed = sideChain != nullptr && sideChainChannels > 0;
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			const double cycles = m_lfo.next(i);
			const bool jump = m_lfo.jumped || m_jumpPending;
			m_jumpPending = false;
			m_filter.advance();
			const double feedback = m_feedbackSm.next();
			const double width = m_widthSm.next();
			const double manual = m_manualSm.next();
			const double spatial = m_spatialSm.next();
			const double mix = m_mixSm.next();
			const double dry = 1.0 - mix;
			const double effectGain = std::sqrt(std::max(0.0, 1.0 - (feedback * feedback)));
			for (int c = 0; c < count; ++c)
			{
				double sideLevel = 0.0;
				const double blend = m_sideChain.next(sideChain, sideChainChannels, c, routed, i, sideLevel);
				double mod = m_mode == 1 ? ((2.0 * manual) - 1.0)
										 : detail::lfoValue(0, cycles, c == 1 ? spatial * 0.25 : 0.0, 1);
				if (blend > 0.0)
					mod = (mod * (1.0 - blend)) + (((2.0 * sideLevel) - 1.0) * blend);
				mod = m_jump[static_cast<size_t>(c)].next(mod, jump);
				const double frequency =
					std::clamp(1000.0 * std::pow(2.0, width * 2.5 * mod), 20.0, std::min(20000.0, 0.45 * m_sampleRate));
				const double k = std::tan(dsp::g_pi * frequency / m_sampleRate);
				const double a = (k - 1.0) / (k + 1.0);
				const float x = audio[c][i];
				double signal = x + (feedback * m_feedbackState[static_cast<size_t>(c)]);
				for (double& state : m_state[static_cast<size_t>(c)])
				{
					const double y = (a * signal) + state;
					state = dsp::flushDenormal(signal - (a * y));
					signal = y;
				}
				m_feedbackState[static_cast<size_t>(c)] = dsp::flushDenormal(signal);
				const double wet = m_filter.process(c, signal) * effectGain;
				audio[c][i] = static_cast<float>((dry * x) + (mix * wet));
			}
		}
	}

	Tremolo::Tremolo()
	{
		update();
	}

	void Tremolo::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_lfo.prepare(sampleRate);
		m_sideChain.prepare(sampleRate);
		m_depthSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_spatialSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_outputSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		for (detail::JumpSmoother& smoother : m_jump)
			smoother.prepare(sampleRate);
		update();
		reset();
	}

	void Tremolo::reset() noexcept
	{
		m_lfo.reset();
		m_sideChain.reset();
		for (detail::JumpSmoother& smoother : m_jump)
			smoother.reset();
		m_jumpPending = false;
		m_depthSm.finish();
		m_spatialSm.finish();
		m_outputSm.finish();
		m_fresh = true;
	}

	void Tremolo::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Rate:
			m_rateHz = dsp::clampParameter(value, 0.01, 20.0);
			break;
		case Sync:
			m_sync = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			m_jumpPending = true;
			break;
		case Note:
			m_note = static_cast<int>(dsp::clampParameter(value, 0.0, 15.0, true));
			m_jumpPending = true;
			break;
		case Depth:
			m_depth = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Spatial:
			m_spatial = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Output:
			m_outputDb = dsp::clampParameter(value, -24.0, 24.0);
			break;
		case Threshold:
			m_thresholdDb = dsp::clampParameter(value, -80.0, 0.0);
			break;
		default:
			return;
		}
		update();
	}

	void Tremolo::setTransport(const graph::TransportBlock& transport) noexcept
	{
		m_lfo.setTransport(transport);
	}

	void Tremolo::update() noexcept
	{
		m_lfo.setRate(m_rateHz, m_sync, m_note);
		m_sideChain.setThreshold(m_thresholdDb);
		const bool glide = !m_fresh;
		m_depthSm.set(m_depth, glide);
		m_spatialSm.set(m_spatial, glide);
		m_outputSm.set(dsp::dbToGain(m_outputDb), glide);
	}

	void Tremolo::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t /*measureFrom*/,
		const float* const* sideChain, int sideChainChannels) noexcept
	{
		if (audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, 2);
		const bool routed = sideChain != nullptr && sideChainChannels > 0;
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			const double cycles = m_lfo.next(i);
			const bool jump = m_lfo.jumped || m_jumpPending;
			m_jumpPending = false;
			const double depth = m_depthSm.next();
			const double spatial = m_spatialSm.next();
			const double output = m_outputSm.next();
			for (int c = 0; c < count; ++c)
			{
				double sideLevel = 0.0;
				const double blend = m_sideChain.next(sideChain, sideChainChannels, c, routed, i, sideLevel);
				double u = 0.5 + (0.5 * detail::lfoValue(0, cycles, c == 1 ? spatial * 0.5 : 0.0, 1));
				if (blend > 0.0)
					u = (u * (1.0 - blend)) + (sideLevel * blend);
				const double raw = (1.0 - (depth * (1.0 - u))) * output;
				const double gain = m_jump[static_cast<size_t>(c)].next(raw, jump);
				audio[c][i] = static_cast<float>(audio[c][i] * gain);
			}
		}
	}

	Chopper::Chopper()
	{
		update();
	}

	void Chopper::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_lfo.prepare(sampleRate);
		m_depthSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_mixSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		for (detail::JumpSmoother& smoother : m_jump)
			smoother.prepare(sampleRate);
		update();
		reset();
	}

	void Chopper::reset() noexcept
	{
		m_lfo.reset();
		for (detail::JumpSmoother& smoother : m_jump)
			smoother.reset();
		m_jumpPending = false;
		m_depthSm.finish();
		m_mixSm.finish();
		m_fresh = true;
	}

	void Chopper::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Waveform:
			m_waveform = static_cast<int>(dsp::clampParameter(value, 0.0, 2.0, true));
			m_jumpPending = true;
			break;
		case Depth:
			m_depth = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Sync:
			m_sync = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			m_jumpPending = true;
			break;
		case Speed:
			m_speedHz = dsp::clampParameter(value, 0.01, 20.0);
			break;
		case Note:
			m_note = static_cast<int>(dsp::clampParameter(value, 0.0, 15.0, true));
			m_jumpPending = true;
			break;
		case Mono:
			m_mono = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			m_jumpPending = true;
			break;
		case Mix:
			m_mix = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		default:
			return;
		}
		update();
	}

	void Chopper::setTransport(const graph::TransportBlock& transport) noexcept
	{
		m_lfo.setTransport(transport);
	}

	void Chopper::update() noexcept
	{
		m_lfo.setRate(m_speedHz, m_sync, m_note);
		const bool glide = !m_fresh;
		m_depthSm.set(m_depth, glide);
		m_mixSm.set(m_mix, glide);
	}

	void Chopper::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t /*measureFrom*/,
		const float* const* /*sideChain*/, int /*sideChainChannels*/) noexcept
	{
		if (audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, 2);
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			const double cycles = m_lfo.next(i);
			const bool jump = m_lfo.jumped || m_jumpPending;
			m_jumpPending = false;
			const double edge = m_waveform == static_cast<int>(detail::Waveform::Square) ? m_lfo.squareEdge() : 0.0;
			const double depth = m_depthSm.next();
			const double mix = m_mixSm.next();
			const double dry = 1.0 - mix;
			for (int c = 0; c < count; ++c)
			{
				const double offset = !m_mono && c == 1 ? 0.5 : 0.0;
				const double u = 0.5 + (0.5 * detail::lfoValue(m_waveform, cycles, offset, 1, edge));
				const double raw = 1.0 - (depth * (1.0 - u));
				const double gain = m_jump[static_cast<size_t>(c)].next(raw, jump);
				const float x = audio[c][i];
				audio[c][i] = static_cast<float>((dry * x) + (mix * (x * gain)));
			}
		}
	}

	Vibrato::Vibrato()
	{
		update();
	}

	void Vibrato::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_length = static_cast<size_t>(std::ceil(detail::g_maxDelaySeconds * sampleRate)) + 2;
		for (detail::DelayLine& line : m_lines)
			line.allocate(m_length);
		m_baseFrames = static_cast<uint32_t>(std::lround(0.01 * sampleRate));
		m_lfo.prepare(sampleRate);
		m_sideChain.prepare(sampleRate);
		m_depthSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_spatialSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		for (detail::JumpSmoother& smoother : m_jump)
			smoother.prepare(sampleRate);
		update();
		reset();
	}

	void Vibrato::reset() noexcept
	{
		if (m_length == 0)
			return;
		for (detail::DelayLine& line : m_lines)
			line.clear();
		m_lfo.reset();
		m_sideChain.reset();
		for (detail::JumpSmoother& smoother : m_jump)
			smoother.reset();
		m_jumpPending = false;
		m_depthSm.finish();
		m_spatialSm.finish();
		m_fresh = true;
	}

	void Vibrato::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Depth:
			m_depth = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Rate:
			m_rateHz = dsp::clampParameter(value, 0.01, 20.0);
			break;
		case Sync:
			m_sync = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			m_jumpPending = true;
			break;
		case Note:
			m_note = static_cast<int>(dsp::clampParameter(value, 0.0, 15.0, true));
			m_jumpPending = true;
			break;
		case Spatial:
			m_spatial = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Threshold:
			m_thresholdDb = dsp::clampParameter(value, -80.0, 0.0);
			break;
		default:
			return;
		}
		update();
	}

	void Vibrato::setTransport(const graph::TransportBlock& transport) noexcept
	{
		m_lfo.setTransport(transport);
	}

	void Vibrato::update() noexcept
	{
		m_lfo.setRate(m_rateHz, m_sync, m_note);
		m_sideChain.setThreshold(m_thresholdDb);
		const bool glide = !m_fresh;
		m_depthSm.set(m_depth, glide);
		m_spatialSm.set(m_spatial, glide);
		m_tail.store(static_cast<uint32_t>(std::min<size_t>(m_length, 0xFFFFFFFFu)), std::memory_order_relaxed);
	}

	void Vibrato::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t /*measureFrom*/,
		const float* const* sideChain, int sideChainChannels) noexcept
	{
		if (m_length == 0 || audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, static_cast<int>(m_lines.size()));
		const bool routed = sideChain != nullptr && sideChainChannels > 0;
		m_fresh = m_fresh && begin == end;
		const auto maxFrames = static_cast<double>(m_length - 3);
		for (uint32_t i = begin; i < end; ++i)
		{
			const double cycles = m_lfo.next(i);
			const bool jump = m_lfo.jumped || m_jumpPending;
			m_jumpPending = false;
			const double depth = m_depthSm.next();
			const double spatial = m_spatialSm.next();
			for (int c = 0; c < count; ++c)
			{
				const float x = audio[c][i];
				detail::DelayLine& line = m_lines[static_cast<size_t>(c)];
				if (c < 2)
				{
					double sideLevel = 0.0;
					const double blend = m_sideChain.next(sideChain, sideChainChannels, c, routed, i, sideLevel);
					double mod = detail::lfoValue(0, cycles, c == 1 ? spatial * 0.25 : 0.0, 1);
					if (blend > 0.0)
						mod = (mod * (1.0 - blend)) + (((2.0 * sideLevel) - 1.0) * blend);
					const double delayMs = std::clamp(10.0 + (depth * 2.0 * mod), 0.5, 49.0);
					const double raw = std::clamp(delayMs * 0.001 * m_sampleRate, 1.0, maxFrames);
					const double frames = std::clamp(m_jump[static_cast<size_t>(c)].next(raw, jump), 1.0, maxFrames);
					audio[c][i] = line.read(frames);
				}
				else
				{
					audio[c][i] = line.read(static_cast<double>(m_baseFrames));
				}
				line.push(x);
			}
		}
	}

	AutoPan::AutoPan()
	{
		update();
	}

	void AutoPan::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_lfo.prepare(sampleRate);
		m_sideChain.prepare(sampleRate);
		m_widthSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		for (detail::JumpSmoother& smoother : m_jump)
			smoother.prepare(sampleRate);
		update();
		reset();
	}

	void AutoPan::reset() noexcept
	{
		m_lfo.reset();
		m_sideChain.reset();
		for (detail::JumpSmoother& smoother : m_jump)
			smoother.reset();
		m_jumpPending = false;
		m_widthSm.finish();
		m_smoothed = 0.0;
		m_smoothedInit = false;
		m_fresh = true;
	}

	void AutoPan::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Waveform:
			m_waveform = static_cast<int>(dsp::clampParameter(value, 0.0, 4.0, true));
			m_jumpPending = true;
			break;
		case Phase:
			m_phase = dsp::clampParameter(value, 0.0, 360.0) / 360.0;
			m_jumpPending = true;
			break;
		case Factor:
			m_factor = static_cast<int>(dsp::clampParameter(value, 1.0, 16.0, true));
			m_jumpPending = true;
			break;
		case Rate:
			m_rateHz = dsp::clampParameter(value, 0.01, 20.0);
			break;
		case Sync:
			m_sync = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			m_jumpPending = true;
			break;
		case Note:
			m_note = static_cast<int>(dsp::clampParameter(value, 0.0, 15.0, true));
			m_jumpPending = true;
			break;
		case Link:
			m_link = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			m_jumpPending = true;
			break;
		case Width:
			m_width = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Smooth:
			m_smooth = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Threshold:
			m_thresholdDb = dsp::clampParameter(value, -80.0, 0.0);
			break;
		default:
			return;
		}
		update();
	}

	void AutoPan::setTransport(const graph::TransportBlock& transport) noexcept
	{
		m_lfo.setTransport(transport);
	}

	void AutoPan::update() noexcept
	{
		m_lfo.setRate(m_rateHz, m_sync, m_note);
		m_lfo.setFactor(m_factor);
		m_sideChain.setThreshold(m_thresholdDb);
		const bool glide = !m_fresh;
		m_widthSm.set(m_width, glide);
		const double time = m_smooth * 0.05;
		m_smoothCoefficient = time <= 0.0 ? 1.0 : 1.0 - std::exp(-1.0 / (time * m_sampleRate));
	}

	void AutoPan::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t /*measureFrom*/,
		const float* const* sideChain, int sideChainChannels) noexcept
	{
		if (audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, 2);
		const bool routed = sideChain != nullptr && sideChainChannels > 0;
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			const double cycles = m_lfo.next(i);
			const bool jump = m_lfo.jumped || m_jumpPending;
			m_jumpPending = false;
			const double edge = m_waveform == static_cast<int>(detail::Waveform::Square) ? m_lfo.squareEdge() : 0.0;
			const double width = m_widthSm.next();
			double u = 0.5 + (0.5 * detail::lfoValue(m_waveform, cycles, m_phase, 1, edge));
			if (!m_smoothedInit)
			{
				m_smoothed = u;
				m_smoothedInit = true;
			}
			else
			{
				m_smoothed += (u - m_smoothed) * m_smoothCoefficient;
			}
			u = m_smoothed;
			std::array<double, 2> scales{1.0, 1.0};
			for (int c = 0; c < count; ++c)
			{
				double sideLevel = 0.0;
				const double blend = m_sideChain.next(sideChain, sideChainChannels, c, routed, i, sideLevel);
				scales[static_cast<size_t>(c)] = blend > 0.0 ? (1.0 - blend) + (sideLevel * blend) : 1.0;
			}
			std::array<double, 2> gains{1.0, 1.0};
			if (m_link)
			{
				for (int c = 0; c < count; ++c)
					gains[static_cast<size_t>(c)] = 1.0 - (width * scales[static_cast<size_t>(c)] * (1.0 - u));
			}
			else if (channels >= 2 && count >= 2)
			{
				const double channelWidth = width * scales[0];
				const double pan = std::clamp(((2.0 * u) - 1.0) * channelWidth, -1.0, 1.0);
				gains[0] = pan > 0.0 ? 1.0 - pan : 1.0;
				gains[1] = pan < 0.0 ? 1.0 + pan : 1.0;
			}
			for (int c = 0; c < count; ++c)
			{
				const double gain = m_jump[static_cast<size_t>(c)].next(gains[static_cast<size_t>(c)], jump);
				audio[c][i] = static_cast<float>(audio[c][i] * gain);
			}
		}
	}

	namespace
	{
		ParameterInfo number(
			uint32_t id, std::string name, double minimum, double maximum, double defaultValue, std::string unit = {})
		{
			return {id, std::move(name), minimum, maximum, defaultValue, std::move(unit), false, 0, {}};
		}

		ParameterInfo whole(
			uint32_t id, std::string name, double minimum, double maximum, double defaultValue, std::string unit = {})
		{
			return {id, std::move(name), minimum, maximum, defaultValue, std::move(unit), true, 0, {}};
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

		ParameterInfo noteParameter(uint32_t id)
		{
			return choice(id, "Note", noteNames(), detail::g_defaultNote);
		}
	}

	std::vector<ParameterInfo> chorusParameters()
	{
		using E = Chorus;
		return {number(E::Delay, "Delay", 1.0, 100.0, 10.0, "ms"), number(E::Width, "Width", 0.0, 100.0, 50.0, "%"),
			number(E::Spatial, "Spatial", 0.0, 100.0, 50.0, "%"), number(E::Mix, "Mix", 0.0, 100.0, 50.0, "%"),
			number(E::Rate, "Rate", 0.01, 20.0, 0.5, "Hz"), onOff(E::Sync, "Sync", false), noteParameter(E::Note),
			choice(E::Waveform, "Waveform", {"Sine", "Triangle"}, 0.0),
			number(E::LoFilter, "Lo filter", 20.0, 20000.0, 20.0, "Hz"),
			number(E::HiFilter, "Hi filter", 20.0, 20000.0, 20000.0, "Hz"),
			number(E::Threshold, "Threshold", -80.0, 0.0, -40.0, "dB")};
	}

	std::vector<ParameterInfo> twoStageChorusParameters()
	{
		using E = TwoStageChorus;
		return {number(E::Delay, "Delay", 1.0, 100.0, 15.0, "ms"), number(E::Width, "Width", 0.0, 100.0, 50.0, "%"),
			number(E::Spatial, "Spatial", 0.0, 100.0, 50.0, "%"), number(E::Mix, "Mix", 0.0, 100.0, 50.0, "%"),
			number(E::Rate, "Rate", 0.01, 20.0, 0.4, "Hz"), onOff(E::Sync, "Sync", false), noteParameter(E::Note),
			choice(E::Waveform, "Waveform", {"Sine", "Triangle"}, 0.0),
			number(E::LoFilter, "Lo filter", 20.0, 20000.0, 20.0, "Hz"),
			number(E::HiFilter, "Hi filter", 20.0, 20000.0, 20000.0, "Hz"),
			number(E::Threshold, "Threshold", -80.0, 0.0, -40.0, "dB")};
	}

	std::vector<ParameterInfo> flangerParameters()
	{
		using E = Flanger;
		return {number(E::Delay, "Delay", 0.1, 20.0, 1.0, "ms"),
			number(E::Feedback, "Feedback", -100.0, 100.0, 50.0, "%"), choice(E::Mode, "Mode", {"LFO", "Manual"}, 0.0),
			number(E::Rate, "Rate", 0.01, 20.0, 0.2, "Hz"), onOff(E::Sync, "Sync", false), noteParameter(E::Note),
			number(E::Manual, "Manual", 0.0, 100.0, 0.0, "%"), number(E::Spatial, "Spatial", 0.0, 100.0, 50.0, "%"),
			number(E::Mix, "Mix", 0.0, 100.0, 50.0, "%"), number(E::LoRange, "Lo range", 20.0, 20000.0, 100.0, "Hz"),
			number(E::HiRange, "Hi range", 20.0, 20000.0, 8000.0, "Hz"),
			choice(E::Waveform, "Waveform", {"Sine", "Triangle"}, 0.0),
			number(E::LoFilter, "Lo filter", 20.0, 20000.0, 20.0, "Hz"),
			number(E::HiFilter, "Hi filter", 20.0, 20000.0, 20000.0, "Hz"),
			number(E::Threshold, "Threshold", -80.0, 0.0, -40.0, "dB")};
	}

	std::vector<ParameterInfo> phaserParameters()
	{
		using E = Phaser;
		return {number(E::Feedback, "Feedback", -100.0, 100.0, 50.0, "%"),
			number(E::Width, "Width", 0.0, 100.0, 50.0, "%"), choice(E::Mode, "Mode", {"LFO", "Manual"}, 0.0),
			number(E::Rate, "Rate", 0.01, 20.0, 0.5, "Hz"), onOff(E::Sync, "Sync", false), noteParameter(E::Note),
			number(E::Manual, "Manual", 0.0, 100.0, 0.0, "%"), number(E::Spatial, "Spatial", 0.0, 100.0, 50.0, "%"),
			number(E::Mix, "Mix", 0.0, 100.0, 50.0, "%"), number(E::LoFilter, "Lo filter", 20.0, 20000.0, 20.0, "Hz"),
			number(E::HiFilter, "Hi filter", 20.0, 20000.0, 20000.0, "Hz"),
			number(E::Threshold, "Threshold", -80.0, 0.0, -40.0, "dB")};
	}

	std::vector<ParameterInfo> tremoloParameters()
	{
		using E = Tremolo;
		return {number(E::Rate, "Rate", 0.01, 20.0, 5.0, "Hz"), onOff(E::Sync, "Sync", false), noteParameter(E::Note),
			number(E::Depth, "Depth", 0.0, 100.0, 50.0, "%"), number(E::Spatial, "Spatial", 0.0, 100.0, 0.0, "%"),
			number(E::Output, "Output", -24.0, 24.0, 0.0, "dB"),
			number(E::Threshold, "Threshold", -80.0, 0.0, -40.0, "dB")};
	}

	std::vector<ParameterInfo> chopperParameters()
	{
		using E = Chopper;
		return {choice(E::Waveform, "Waveform", {"Sine", "Triangle", "Square"}, 0.0),
			number(E::Depth, "Depth", 0.0, 100.0, 50.0, "%"), onOff(E::Sync, "Sync", false),
			number(E::Speed, "Speed", 0.01, 20.0, 5.0, "Hz"), noteParameter(E::Note), onOff(E::Mono, "Mono", false),
			number(E::Mix, "Mix", 0.0, 100.0, 50.0, "%")};
	}

	std::vector<ParameterInfo> vibratoParameters()
	{
		using E = Vibrato;
		return {number(E::Depth, "Depth", 0.0, 100.0, 50.0, "%"), number(E::Rate, "Rate", 0.01, 20.0, 5.0, "Hz"),
			onOff(E::Sync, "Sync", false), noteParameter(E::Note), number(E::Spatial, "Spatial", 0.0, 100.0, 0.0, "%"),
			number(E::Threshold, "Threshold", -80.0, 0.0, -40.0, "dB")};
	}

	std::vector<ParameterInfo> autoPanParameters()
	{
		using E = AutoPan;
		return {choice(E::Waveform, "Waveform", {"Sine", "Triangle", "Square", "Random one shot", "Random continuous"},
					0.0),
			number(E::Phase, "Phase", 0.0, 360.0, 0.0, "°"), whole(E::Factor, "Factor", 1.0, 16.0, 1.0),
			number(E::Rate, "Rate", 0.01, 20.0, 0.5, "Hz"), onOff(E::Sync, "Sync", false), noteParameter(E::Note),
			onOff(E::Link, "Link", false), number(E::Width, "Width", 0.0, 100.0, 50.0, "%"),
			number(E::Smooth, "Smooth", 0.0, 100.0, 0.0, "%"),
			number(E::Threshold, "Threshold", -80.0, 0.0, -40.0, "dB")};
	}

	const std::vector<ProgramInfo>* modulationPrograms(const std::string& id)
	{
		using Ch = Chorus;
		using St = TwoStageChorus;
		using Fl = Flanger;
		using Ph = Phaser;
		using Tr = Tremolo;
		using Co = Chopper;
		using Vi = Vibrato;
		using Au = AutoPan;
		static const std::vector<ProgramInfo> chorus = {
			{"Classic", {{Ch::Delay, 10.0}, {Ch::Width, 50.0}, {Ch::Spatial, 50.0}, {Ch::Mix, 50.0}, {Ch::Rate, 0.5}}},
			{"Slow sweep",
				{{Ch::Delay, 20.0}, {Ch::Width, 70.0}, {Ch::Spatial, 70.0}, {Ch::Mix, 50.0}, {Ch::Rate, 0.15}}},
			{"Fast shimmer",
				{{Ch::Delay, 5.0}, {Ch::Width, 40.0}, {Ch::Spatial, 80.0}, {Ch::Mix, 40.0}, {Ch::Rate, 2.0}}}};
		static const std::vector<ProgramInfo> twoStageChorus = {
			{"Classic", {{St::Delay, 15.0}, {St::Width, 50.0}, {St::Spatial, 50.0}, {St::Mix, 50.0}, {St::Rate, 0.4}}},
			{"Rich", {{St::Delay, 25.0}, {St::Width, 70.0}, {St::Spatial, 80.0}, {St::Mix, 60.0}, {St::Rate, 0.25}}}};
		static const std::vector<ProgramInfo> flanger = {
			{"Classic",
				{{Fl::Delay, 1.0}, {Fl::Feedback, 50.0}, {Fl::Rate, 0.3}, {Fl::Spatial, 50.0}, {Fl::Mix, 50.0}}},
			{"Jet",
				{{Fl::Delay, 0.5}, {Fl::Feedback, 80.0}, {Fl::Rate, 0.8}, {Fl::Spatial, 70.0}, {Fl::Mix, 60.0},
					{Fl::LoRange, 80.0}, {Fl::HiRange, 12000.0}}},
			{"Manual sweep", {{Fl::Mode, 1.0}, {Fl::Manual, 50.0}, {Fl::Feedback, 60.0}, {Fl::Mix, 50.0}}}};
		static const std::vector<ProgramInfo> phaser = {
			{"Classic",
				{{Ph::Feedback, 50.0}, {Ph::Width, 50.0}, {Ph::Rate, 0.5}, {Ph::Spatial, 50.0}, {Ph::Mix, 50.0}}},
			{"Deep", {{Ph::Feedback, 80.0}, {Ph::Width, 80.0}, {Ph::Rate, 0.25}, {Ph::Spatial, 70.0}, {Ph::Mix, 60.0}}},
			{"Slow", {{Ph::Feedback, 40.0}, {Ph::Width, 60.0}, {Ph::Rate, 0.1}, {Ph::Spatial, 50.0}, {Ph::Mix, 50.0}}}};
		static const std::vector<ProgramInfo> tremolo = {
			{"Classic", {{Tr::Rate, 5.0}, {Tr::Depth, 50.0}, {Tr::Spatial, 0.0}}},
			{"Slow", {{Tr::Rate, 2.0}, {Tr::Depth, 70.0}, {Tr::Spatial, 30.0}}},
			{"Fast", {{Tr::Rate, 8.0}, {Tr::Depth, 60.0}, {Tr::Spatial, 50.0}}}};
		static const std::vector<ProgramInfo> chopper = {
			{"Stutter", {{Co::Waveform, 2.0}, {Co::Depth, 100.0}, {Co::Speed, 8.0}, {Co::Mono, 1.0}, {Co::Mix, 100.0}}},
			{"Stereo chop",
				{{Co::Waveform, 2.0}, {Co::Depth, 80.0}, {Co::Speed, 4.0}, {Co::Mono, 0.0}, {Co::Mix, 80.0}}},
			{"Smooth", {{Co::Waveform, 0.0}, {Co::Depth, 50.0}, {Co::Speed, 4.0}, {Co::Mono, 0.0}, {Co::Mix, 50.0}}}};
		static const std::vector<ProgramInfo> vibrato = {
			{"Gentle", {{Vi::Depth, 20.0}, {Vi::Rate, 5.0}, {Vi::Spatial, 0.0}}},
			{"Deep", {{Vi::Depth, 60.0}, {Vi::Rate, 6.0}, {Vi::Spatial, 30.0}}},
			{"Slow", {{Vi::Depth, 40.0}, {Vi::Rate, 2.0}, {Vi::Spatial, 0.0}}}};
		static const std::vector<ProgramInfo> autoPan = {{"Sine", {{Au::Waveform, 0.0}}},
			{"Triangle", {{Au::Waveform, 1.0}}}, {"Square", {{Au::Waveform, 2.0}}},
			{"Random one shot", {{Au::Waveform, 3.0}}}, {"Random continuous", {{Au::Waveform, 4.0}}}};
		if (id == "chorus")
			return &chorus;
		if (id == "twoStageChorus")
			return &twoStageChorus;
		if (id == "flanger")
			return &flanger;
		if (id == "phaser")
			return &phaser;
		if (id == "tremolo")
			return &tremolo;
		if (id == "chopper")
			return &chopper;
		if (id == "vibrato")
			return &vibrato;
		if (id == "autoPan")
			return &autoPan;
		return nullptr;
	}
}
