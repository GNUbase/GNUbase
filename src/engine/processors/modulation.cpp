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

		float DelayLine::readLinear(double delay) const noexcept
		{
			const size_t length = buffer.size();
			if (length < 2)
				return 0.0f;
			const double clamped = std::clamp(delay, 2.0, static_cast<double>(length - 2));
			const double whole = std::floor(clamped);
			const auto fraction = static_cast<float>(clamped - whole);
			const auto at = [this, length](size_t samples) -> double
			{
				const size_t offset = samples % length;
				return buffer[write >= offset ? write - offset : write + length - offset];
			};
			const auto back = static_cast<size_t>(whole);
			const double y0 = at(back);
			if (fraction == 0.0f)
				return static_cast<float>(y0);
			const double y1 = at(back + 1);
			return static_cast<float>(y0 + ((y1 - y0) * fraction));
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
		double ringWaveform(int waveform, double phase) noexcept
		{
			const double p = phase - std::floor(phase);
			switch (waveform)
			{
			case 0:
				return p < 0.5 ? 1.0 : -1.0;
			case 1:
				return std::sin(2.0 * dsp::g_pi * p);
			case 2:
				return (2.0 * p) - 1.0;
			default:
				return p < 0.5 ? ((4.0 * p) - 1.0) : (3.0 - (4.0 * p));
			}
		}

		double voicePan(int voice, int voices) noexcept
		{
			if (voices <= 1)
				return 0.0;
			return -1.0 + ((2.0 * static_cast<double>(voice)) / static_cast<double>(voices - 1));
		}
	}

	RotarySpeaker::RotarySpeaker()
	{
		update();
	}

	void RotarySpeaker::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_length = static_cast<size_t>(std::ceil(0.03 * sampleRate)) + 4;
		for (detail::DelayLine& line : m_lines)
			line.allocate(m_length);
		m_overdriveSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_crossoverCoefSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_hornAmpSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_hornFreqSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_bassAmpSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_bassLevelSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_micPhaseSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_micAngleSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_micDistanceSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_outputSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_mixSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		update();
		reset();
	}

	double RotarySpeaker::hornTarget() const noexcept
	{
		if (m_speedMode == 1)
			return (m_speedMod / 100.0) * m_hornFast;
		if (m_speed == 0)
			return 0.0;
		return m_speed == 2 ? m_hornFast : m_hornSlow;
	}

	double RotarySpeaker::bassTarget() const noexcept
	{
		if (m_speedMode == 1)
			return (m_speedMod / 100.0) * m_bassFast;
		if (m_speed == 0)
			return 0.0;
		return m_speed == 2 ? m_bassFast : m_bassSlow;
	}

	void RotarySpeaker::reset() noexcept
	{
		if (m_length == 0)
			return;
		for (detail::DelayLine& line : m_lines)
			line.clear();
		for (std::array<double, 2>& state : m_lowState)
			state = {};
		for (std::array<double, 2>& state : m_highState)
			state = {};
		m_hornPhase = 0.0;
		m_bassPhase = 0.0;
		m_fresh = true;
		update();
		m_hornSpeed = hornTarget();
		m_bassSpeed = bassTarget();
		m_overdriveSm.finish();
		m_crossoverCoefSm.finish();
		m_hornAmpSm.finish();
		m_hornFreqSm.finish();
		m_bassAmpSm.finish();
		m_bassLevelSm.finish();
		m_micPhaseSm.finish();
		m_micAngleSm.finish();
		m_micDistanceSm.finish();
		m_outputSm.finish();
		m_mixSm.finish();
	}

	void RotarySpeaker::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Speed:
			m_speed = static_cast<int>(dsp::clampParameter(value, 0.0, 2.0, true));
			break;
		case SpeedMod:
			m_speedMod = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case SpeedMode:
			m_speedMode = static_cast<int>(dsp::clampParameter(value, 0.0, 1.0, true));
			break;
		case Overdrive:
			m_overdrive = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Crossover:
			m_crossover = dsp::clampParameter(value, 200.0, 3000.0);
			break;
		case HornSlow:
			m_hornSlow = dsp::clampParameter(value, 0.1, 5.0);
			break;
		case HornFast:
			m_hornFast = dsp::clampParameter(value, 1.0, 15.0);
			break;
		case HornAccel:
			m_hornAccel = dsp::clampParameter(value, 0.01, 2.0);
			break;
		case HornAmp:
			m_hornAmp = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case HornFreq:
			m_hornFreq = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case BassSlow:
			m_bassSlow = dsp::clampParameter(value, 0.1, 5.0);
			break;
		case BassFast:
			m_bassFast = dsp::clampParameter(value, 1.0, 15.0);
			break;
		case BassAccel:
			m_bassAccel = dsp::clampParameter(value, 0.01, 2.0);
			break;
		case BassAmp:
			m_bassAmp = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case BassLevel:
			m_bassLevelDb = dsp::clampParameter(value, -24.0, 24.0);
			break;
		case MicPhase:
			m_micPhase = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case MicAngle:
			m_micAngle = dsp::clampParameter(value, 0.0, 180.0);
			break;
		case MicDistance:
			m_micDistance = dsp::clampParameter(value, 0.0, 48.0);
			break;
		case Output:
			m_outputDb = dsp::clampParameter(value, -24.0, 24.0);
			break;
		case Mix:
			m_mix = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		default:
			return;
		}
		update();
	}

	void RotarySpeaker::update() noexcept
	{
		const bool glide = !m_fresh;
		m_overdriveSm.set(m_overdrive / 100.0, glide);
		const double nyquist = 0.45 * m_sampleRate;
		const double cutoff = std::clamp(m_crossover, 20.0, nyquist);
		m_crossoverCoefSm.set(std::exp(-2.0 * dsp::g_pi * cutoff / m_sampleRate), glide);
		m_hornAmpSm.set(m_hornAmp / 100.0, glide);
		m_hornFreqSm.set(m_hornFreq / 100.0, glide);
		m_bassAmpSm.set(m_bassAmp / 100.0, glide);
		m_bassLevelSm.set(dsp::dbToGain(m_bassLevelDb), glide);
		m_micPhaseSm.set(m_micPhase / 100.0, glide);
		m_micAngleSm.set(m_micAngle, glide);
		m_micDistanceSm.set(m_micDistance, glide);
		m_outputSm.set(dsp::dbToGain(m_outputDb), glide);
		m_mixSm.set(m_mix, glide);
		m_hornAccelCoef = dsp::smoothingCoefficient(std::max(m_hornAccel, 0.001), m_sampleRate);
		m_bassAccelCoef = dsp::smoothingCoefficient(std::max(m_bassAccel, 0.001), m_sampleRate);
		m_tail.store(static_cast<uint32_t>(std::min<size_t>(m_length, static_cast<size_t>(0xFFFFFFFFu))),
			std::memory_order_relaxed);
	}

	void RotarySpeaker::process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept
	{
		if (m_length == 0 || audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, 2);
		const bool fresh = m_fresh;
		m_fresh = m_fresh && begin == end;
		if (fresh)
		{
			m_hornSpeed = hornTarget();
			m_bassSpeed = bassTarget();
		}
		const auto hornMaximum = static_cast<double>(m_length - 3);
		for (uint32_t i = begin; i < end; ++i)
		{
			const double hornTargetHz = hornTarget();
			const double bassTargetHz = bassTarget();
			m_hornSpeed = hornTargetHz + ((m_hornSpeed - hornTargetHz) * m_hornAccelCoef);
			m_bassSpeed = bassTargetHz + ((m_bassSpeed - bassTargetHz) * m_bassAccelCoef);
			m_hornPhase += m_hornSpeed / m_sampleRate;
			m_hornPhase -= std::floor(m_hornPhase);
			m_bassPhase += m_bassSpeed / m_sampleRate;
			m_bassPhase -= std::floor(m_bassPhase);
			const double overdrive = m_overdriveSm.next();
			const double crossover = m_crossoverCoefSm.next();
			const double hornAmp = m_hornAmpSm.next();
			const double hornFreq = m_hornFreqSm.next();
			const double bassAmp = m_bassAmpSm.next();
			const double bassLevel = m_bassLevelSm.next();
			const double micPhase = m_micPhaseSm.next();
			const double micAngle = m_micAngleSm.next();
			const double micDistance = m_micDistanceSm.next();
			const double output = m_outputSm.next();
			const double mix = m_mixSm.next();
			const double dry = 1.0 - mix;
			const double stereo = micAngle / 180.0;
			const double micOffset = 0.25 * stereo * (0.5 + (0.5 * micPhase));
			const double baseSeconds = micDistance * 0.0254 / 343.0;
			const double depthSeconds = 0.0015 * hornFreq;
			const double drive = 1.0 + (9.0 * overdrive);
			const double tanhDrive = std::tanh(drive);
			for (int c = 0; c < count; ++c)
			{
				const double x = audio[c][i];
				const double shaped = std::tanh(x * drive) / tanhDrive;
				const double driven = x + ((shaped - x) * overdrive);
				const auto stateIndex = static_cast<size_t>(c);
				double& first = m_lowState[stateIndex][0];
				double& second = m_lowState[stateIndex][1];
				first = driven + ((first - driven) * crossover);
				second = first + ((second - first) * crossover);
				const double low = second;
				double& firstHigh = m_highState[stateIndex][0];
				double& secondHigh = m_highState[stateIndex][1];
				firstHigh = driven + ((firstHigh - driven) * crossover);
				const double highOne = driven - firstHigh;
				secondHigh = highOne + ((secondHigh - highOne) * crossover);
				const double high = highOne - secondHigh;
				double offset = 0.0;
				if (count == 2)
					offset = c == 0 ? -micOffset : micOffset;
				double hornPhase = m_hornPhase + offset;
				hornPhase -= std::floor(hornPhase);
				const double hornGain = 1.0 - (hornAmp * 0.5 * (1.0 - std::cos(2.0 * dsp::g_pi * hornPhase)));
				const double delaySeconds = baseSeconds + (depthSeconds * std::sin(2.0 * dsp::g_pi * hornPhase));
				const double delayFrames = std::clamp(delaySeconds * m_sampleRate, 2.0, hornMaximum);
				detail::DelayLine& line = m_lines[static_cast<size_t>(c)];
				const double hornSample = line.read(delayFrames);
				line.push(static_cast<float>(high));
				double bassPhase = m_bassPhase + (0.75 * offset);
				bassPhase -= std::floor(bassPhase);
				const double bassGain = 1.0 - (bassAmp * 0.5 * (1.0 - std::cos(2.0 * dsp::g_pi * bassPhase)));
				const double wet = (low * bassGain * bassLevel) + (hornSample * hornGain);
				audio[c][i] = static_cast<float>(((dry * x) + (mix * wet)) * output);
			}
		}
	}

	RingModulator::RingModulator()
	{
		update();
	}

	void RingModulator::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_lfoAmountSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_envAmountSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_frequencySm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_rollOffSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_lfoSpeedSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_lfoEnvAmountSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_mixSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_outputSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		for (detail::JumpSmoother& smoother : m_jump)
			smoother.prepare(sampleRate);
		update();
		reset();
	}

	void RingModulator::reset() noexcept
	{
		m_envelope = {};
		m_lockedEnvelope = 0.0;
		m_lfoPhase = 0.0;
		m_oscPhase = {};
		m_rollState = {};
		for (detail::JumpSmoother& smoother : m_jump)
			smoother.reset();
		m_jumpPending = false;
		m_fresh = true;
		update();
		m_lfoAmountSm.finish();
		m_envAmountSm.finish();
		m_frequencySm.finish();
		m_rollOffSm.finish();
		m_lfoSpeedSm.finish();
		m_lfoEnvAmountSm.finish();
		m_mixSm.finish();
		m_outputSm.finish();
	}

	void RingModulator::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Waveform:
			m_waveform = static_cast<int>(dsp::clampParameter(value, 0.0, 3.0, true));
			m_jumpPending = true;
			break;
		case LfoAmount:
			m_lfoAmount = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case EnvAmount:
			m_envAmount = dsp::clampParameter(value, -100.0, 100.0);
			break;
		case Frequency:
			m_frequency = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case RollOff:
			m_rollOff = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Range:
			m_range = static_cast<int>(dsp::clampParameter(value, 0.0, 2.0, true));
			m_jumpPending = true;
			break;
		case LfoWaveform:
			m_lfoWaveform = static_cast<int>(dsp::clampParameter(value, 0.0, 3.0, true));
			m_jumpPending = true;
			break;
		case LfoSpeed:
			m_lfoSpeed = dsp::clampParameter(value, 0.01, 20.0);
			break;
		case LfoEnvAmount:
			m_lfoEnvAmount = dsp::clampParameter(value, -100.0, 100.0);
			break;
		case Invert:
			m_invert = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			m_jumpPending = true;
			break;
		case Attack:
			m_attackMs = dsp::clampParameter(value, 0.1, 1000.0);
			break;
		case Decay:
			m_decayMs = dsp::clampParameter(value, 1.0, 2000.0);
			break;
		case Lock:
			m_lock = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			break;
		case Mix:
			m_mix = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Output:
			m_outputDb = dsp::clampParameter(value, -24.0, 24.0);
			break;
		default:
			return;
		}
		update();
	}

	void RingModulator::update() noexcept
	{
		const bool glide = !m_fresh;
		m_lfoAmountSm.set(m_lfoAmount / 100.0, glide);
		m_envAmountSm.set(m_envAmount / 100.0, glide);
		m_frequencySm.set(m_frequency, glide);
		m_rollOffSm.set(m_rollOff / 100.0, glide);
		m_lfoSpeedSm.set(m_lfoSpeed, glide);
		m_lfoEnvAmountSm.set(m_lfoEnvAmount / 100.0, glide);
		m_mixSm.set(m_mix, glide);
		m_outputSm.set(dsp::dbToGain(m_outputDb), glide);
		m_attackCoef = dsp::smoothingCoefficient(std::max(m_attackMs, 0.1) * 0.001, m_sampleRate);
		m_decayCoef = dsp::smoothingCoefficient(std::max(m_decayMs, 1.0) * 0.001, m_sampleRate);
	}

	void RingModulator::process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept
	{
		if (audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, 2);
		m_fresh = m_fresh && begin == end;
		constexpr std::array<double, 3> rangeBase = {55.0, 220.0, 880.0};
		for (uint32_t i = begin; i < end; ++i)
		{
			const bool jump = m_jumpPending;
			m_jumpPending = false;
			const double lfoAmount = m_lfoAmountSm.next();
			const double envAmount = m_envAmountSm.next();
			const double frequencyPercent = m_frequencySm.next() / 100.0;
			const double rollOff = m_rollOffSm.next();
			const double lfoSpeed = m_lfoSpeedSm.next();
			const double lfoEnvAmount = m_lfoEnvAmountSm.next();
			const double mix = m_mixSm.next();
			const double output = m_outputSm.next();
			std::array<double, 2> env{};
			if (m_lock)
			{
				double peak = 0.0;
				for (int c = 0; c < count; ++c)
					peak = std::max(peak, std::abs(static_cast<double>(audio[c][i])));
				const double coefficient = peak > m_lockedEnvelope ? m_attackCoef : m_decayCoef;
				m_lockedEnvelope = peak + ((m_lockedEnvelope - peak) * coefficient);
				env[0] = m_lockedEnvelope;
				env[1] = m_lockedEnvelope;
			}
			else
			{
				for (int c = 0; c < count; ++c)
				{
					const double peak = std::abs(static_cast<double>(audio[c][i]));
					double& value = m_envelope[static_cast<size_t>(c)];
					const double coefficient = peak > value ? m_attackCoef : m_decayCoef;
					value = peak + ((value - peak) * coefficient);
					env[static_cast<size_t>(c)] = value;
				}
			}
			double speedEnvelope = env[0];
			if (count > 1)
				speedEnvelope = std::max(speedEnvelope, env[1]);
			const double speed = lfoSpeed * std::exp2(lfoEnvAmount * speedEnvelope * 2.0);
			m_lfoPhase += speed / m_sampleRate;
			m_lfoPhase -= std::floor(m_lfoPhase);
			const double lfo = ringWaveform(m_lfoWaveform, m_lfoPhase);
			const double baseFrequency =
				rangeBase[static_cast<size_t>(m_range)] * std::exp2((frequencyPercent - 0.5) * 4.0);
			const double cutoff = std::clamp(20000.0 * std::exp2(-7.5 * rollOff), 20.0, 0.45 * m_sampleRate);
			const double alpha = std::clamp(rollOff * std::exp(-2.0 * dsp::g_pi * cutoff / m_sampleRate), 0.0, 0.9999);
			const double nyquist = 0.45 * m_sampleRate;
			for (int c = 0; c < count; ++c)
			{
				const double channelLfo = (m_invert && c == 1) ? -lfo : lfo;
				double frequency = baseFrequency *
					std::exp2((envAmount * env[static_cast<size_t>(c)] * 2.0) + (lfoAmount * channelLfo));
				frequency = std::clamp(frequency, 0.01, nyquist);
				double& phase = m_oscPhase[static_cast<size_t>(c)];
				phase += frequency / m_sampleRate;
				phase -= std::floor(phase);
				const double raw = ringWaveform(m_waveform, phase);
				double& rollState = m_rollState[static_cast<size_t>(c)];
				rollState = raw + ((rollState - raw) * alpha);
				const double osc = m_jump[static_cast<size_t>(c)].next(rollState, jump);
				const double x = audio[c][i];
				audio[c][i] = static_cast<float>(((x * (1.0 - mix)) + (mix * x * osc)) * output);
			}
		}
	}

	DetunedVoices::DetunedVoices()
	{
		update();
	}

	void DetunedVoices::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_length = static_cast<size_t>(std::ceil(0.12 * sampleRate)) + 4;
		for (detail::DelayLine& line : m_lines)
			line.allocate(m_length);
		m_detuneSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_delaySm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_humanizeDetuneSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_humanizeDelaySm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_mixSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_outputSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_normSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		for (dsp::Smoothed& smoother : m_detuneRelativeSm)
			smoother.setTime(dsp::g_smoothingSeconds, sampleRate);
		for (dsp::Smoothed& smoother : m_delayRelativeSm)
			smoother.setTime(dsp::g_smoothingSeconds, sampleRate);
		for (dsp::Smoothed& smoother : m_voiceSm)
			smoother.setTime(dsp::g_smoothingSeconds, sampleRate);
		for (dsp::Smoothed& smoother : m_panSm)
			smoother.setTime(dsp::g_smoothingSeconds, sampleRate);
		for (detail::JumpSmoother& smoother : m_modeJump)
			smoother.prepare(sampleRate);
		for (detail::JumpSmoother& smoother : m_humanizeDetuneJump)
			smoother.prepare(sampleRate);
		for (detail::JumpSmoother& smoother : m_humanizeDelayJump)
			smoother.prepare(sampleRate);
		update();
		reset();
	}

	void DetunedVoices::reset() noexcept
	{
		if (m_length == 0)
			return;
		for (detail::DelayLine& line : m_lines)
			line.clear();
		m_phase = {};
		m_wasDirect = {};
		for (detail::JumpSmoother& smoother : m_modeJump)
			smoother.reset();
		for (detail::JumpSmoother& smoother : m_humanizeDetuneJump)
			smoother.reset();
		for (detail::JumpSmoother& smoother : m_humanizeDelayJump)
			smoother.reset();
		m_detuneJumpPending = false;
		m_delayJumpPending = false;
		m_frame = 0;
		m_fresh = true;
		update();
		m_detuneSm.finish();
		m_delaySm.finish();
		m_humanizeDetuneSm.finish();
		m_humanizeDelaySm.finish();
		m_mixSm.finish();
		m_outputSm.finish();
		m_normSm.finish();
		for (dsp::Smoothed& smoother : m_detuneRelativeSm)
			smoother.finish();
		for (dsp::Smoothed& smoother : m_delayRelativeSm)
			smoother.finish();
		for (dsp::Smoothed& smoother : m_voiceSm)
			smoother.finish();
		for (dsp::Smoothed& smoother : m_panSm)
			smoother.finish();
	}

	void DetunedVoices::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Voices:
			m_voices = static_cast<int>(dsp::clampParameter(value, 1.0, 4.0, true));
			break;
		case Detune1:
			m_detuneRelative[0] = dsp::clampParameter(value, -100.0, 100.0);
			break;
		case Detune2:
			m_detuneRelative[1] = dsp::clampParameter(value, -100.0, 100.0);
			break;
		case Detune3:
			m_detuneRelative[2] = dsp::clampParameter(value, -100.0, 100.0);
			break;
		case Detune4:
			m_detuneRelative[3] = dsp::clampParameter(value, -100.0, 100.0);
			break;
		case Delay1:
			m_delayRelative[0] = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Delay2:
			m_delayRelative[1] = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Delay3:
			m_delayRelative[2] = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Delay4:
			m_delayRelative[3] = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Detune:
			m_detune = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Natural:
			m_natural = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			break;
		case HumanizeDetune:
			m_humanizeDetune = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case StaticDetune:
			m_staticDetune = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			m_detuneJumpPending = true;
			break;
		case Mix:
			m_mix = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Spatial:
			m_spatial = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Output:
			m_outputDb = dsp::clampParameter(value, -24.0, 24.0);
			break;
		case Delay:
			m_delay = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case HumanizeDelay:
			m_humanizeDelay = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case StaticDelay:
			m_staticDelay = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			m_delayJumpPending = true;
			break;
		default:
			return;
		}
		update();
	}

	void DetunedVoices::update() noexcept
	{
		const bool glide = !m_fresh;
		m_detuneSm.set(m_detune, glide);
		m_delaySm.set(m_delay, glide);
		m_humanizeDetuneSm.set(m_humanizeDetune / 100.0, glide);
		m_humanizeDelaySm.set(m_humanizeDelay / 100.0, glide);
		m_mixSm.set(m_mix, glide);
		m_outputSm.set(dsp::dbToGain(m_outputDb), glide);
		m_normSm.set(1.0 / std::sqrt(static_cast<double>(std::max(m_voices, 1))), glide);
		for (int v = 0; v < 4; ++v)
		{
			const auto index = static_cast<size_t>(v);
			m_detuneRelativeSm[index].set(m_detuneRelative[index] / 100.0, glide);
			m_delayRelativeSm[index].set(m_delayRelative[index] / 100.0, glide);
			m_voiceSm[index].set(v < m_voices ? 1.0 : 0.0, glide);
			m_panSm[index].set(voicePan(v, m_voices) * (m_spatial / 100.0), glide);
		}
		const double window = 0.02 * m_sampleRate;
		const size_t longest = std::min(m_length, static_cast<size_t>(std::ceil((0.045 * m_sampleRate) + window)) + 4);
		m_tail.store(static_cast<uint32_t>(longest), std::memory_order_relaxed);
	}

	void DetunedVoices::process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept
	{
		if (m_length == 0 || audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, 2);
		m_fresh = m_fresh && begin == end;
		const double window = std::max(1.0, 0.02 * m_sampleRate);
		const double pi = dsp::g_pi;
		for (uint32_t i = begin; i < end; ++i)
		{
			const double detune = m_detuneSm.next() / 100.0;
			const double overallDelay = m_delaySm.next() / 100.0;
			const double humanizeDetune = m_humanizeDetuneSm.next();
			const double humanizeDelay = m_humanizeDelaySm.next();
			const double mix = m_mixSm.next() / 100.0;
			const double norm = m_normSm.next();
			const double output = m_outputSm.next();
			const double time = static_cast<double>(m_frame) / m_sampleRate;
			const bool detuneJump = m_detuneJumpPending;
			const bool delayJump = m_delayJumpPending;
			m_detuneJumpPending = false;
			m_delayJumpPending = false;
			std::array<double, 4> delayA{};
			std::array<double, 4> delayB{};
			std::array<double, 4> baseDelays{};
			std::array<double, 4> weightA{};
			std::array<double, 4> weightB{};
			std::array<double, 4> directMix{};
			std::array<double, 4> voiceGain{};
			std::array<std::array<double, 2>, 4> panGain{};
			for (int v = 0; v < 4; ++v)
			{
				const auto index = static_cast<size_t>(v);
				voiceGain[index] = m_voiceSm[index].next();
				double relativeDetune = m_detuneRelativeSm[index].next();
				const double humanizeDetuneTarget = (!m_staticDetune && humanizeDetune > 0.0)
					? humanizeDetune * 0.5 * std::sin(2.0 * pi * ((0.17 * (v + 1) * time) + (0.13 * v)))
					: 0.0;
				relativeDetune += m_humanizeDetuneJump[index].next(humanizeDetuneTarget, detuneJump);
				relativeDetune = std::clamp(relativeDetune, -1.0, 1.0);
				double relativeDelay = m_delayRelativeSm[index].next();
				const double humanizeDelayTarget = (!m_staticDelay && humanizeDelay > 0.0)
					? humanizeDelay * 0.5 * std::sin(2.0 * pi * ((0.11 * (v + 1) * time) + (0.07 * v)))
					: 0.0;
				const double humanizeShift = m_humanizeDelayJump[index].next(humanizeDelayTarget, delayJump);
				relativeDelay *= std::max(0.0, 1.0 + humanizeShift);
				const double delayMs = overallDelay * 40.0 * relativeDelay;
				const double baseDelay = std::max(0.0, delayMs * 0.001 * m_sampleRate);
				baseDelays[index] = baseDelay;
				const double cents = detune * relativeDetune * 100.0;
				const double ratio = std::exp2(cents / 1200.0);
				const bool directMode = std::abs(ratio - 1.0) < 1e-7;
				const bool switched = m_wasDirect[index] != directMode;
				m_wasDirect[index] = directMode;
				directMix[index] = m_modeJump[index].next(directMode ? 1.0 : 0.0, switched);
				const double u = m_phase[index] - std::floor(m_phase[index]);
				const double neg = u <= 0.0 ? 0.0 : 1.0 - u;
				delayA[index] = baseDelay + (neg * window);
				const double u2 = m_phase[index] + 0.5;
				const double frac2 = u2 - std::floor(u2);
				const double neg2 = frac2 <= 0.0 ? 0.0 : 1.0 - frac2;
				delayB[index] = baseDelay + (neg2 * window);
				weightA[index] = std::sin(pi * u);
				weightB[index] = std::abs(std::cos(pi * u));
				if (!directMode)
				{
					m_phase[index] += (ratio - 1.0) / window;
					m_phase[index] -= std::floor(m_phase[index]);
				}
				const double pan = m_panSm[index].next();
				if (count == 2)
				{
					const double angle = (pan + 1.0) * pi * 0.25;
					panGain[index][0] = 1.4142135623730951 * std::cos(angle);
					panGain[index][1] = 1.4142135623730951 * std::sin(angle);
				}
				else
				{
					panGain[index][0] = 1.0;
					panGain[index][1] = 1.0;
				}
			}
			for (int c = 0; c < count; ++c)
			{
				detail::DelayLine& line = m_lines[static_cast<size_t>(c)];
				double wet = 0.0;
				for (int v = 0; v < 4; ++v)
				{
					const auto index = static_cast<size_t>(v);
					if (voiceGain[index] <= 0.0)
						continue;
					double voice = 0.0;
					if (directMix[index] >= 1.0)
					{
						voice = m_natural ? line.read(baseDelays[index]) : line.readLinear(baseDelays[index]);
					}
					else
					{
						const double first = m_natural ? line.read(delayA[index]) : line.readLinear(delayA[index]);
						const double second = m_natural ? line.read(delayB[index]) : line.readLinear(delayB[index]);
						const double twoTap = (weightA[index] * first) + (weightB[index] * second);
						if (directMix[index] <= 0.0)
						{
							voice = twoTap;
						}
						else
						{
							const double directSample =
								m_natural ? line.read(baseDelays[index]) : line.readLinear(baseDelays[index]);
							voice = (directMix[index] * directSample) + ((1.0 - directMix[index]) * twoTap);
						}
					}
					wet += voice * voiceGain[index] * panGain[index][static_cast<size_t>(c)];
				}
				line.push(audio[c][i]);
				wet *= norm;
				const double x = audio[c][i];
				audio[c][i] = static_cast<float>(((x * (1.0 - mix)) + (mix * wet)) * output);
			}
			++m_frame;
		}
	}

	FrequencyShifter::FrequencyShifter()
	{
		update();
	}

	void FrequencyShifter::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		for (int lag = 0; lag < g_taps; ++lag)
		{
			const int m = lag - g_center;
			double value = 0.0;
			if (m != 0 && (std::abs(m) % 2) == 1)
				value = 2.0 / (dsp::g_pi * static_cast<double>(m));
			const double window =
				0.54 - (0.46 * std::cos(2.0 * dsp::g_pi * static_cast<double>(lag) / static_cast<double>(g_taps - 1)));
			m_hilbert[static_cast<size_t>(lag)] = value * window;
		}
		m_shiftSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_feedbackSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_mixSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		update();
		reset();
	}

	void FrequencyShifter::reset() noexcept
	{
		for (std::array<double, g_history>& history : m_history)
			history.fill(0.0);
		m_write = 0;
		m_feedbackState = {};
		m_phase = 0.0;
		m_fresh = true;
		update();
		m_shiftSm.finish();
		m_feedbackSm.finish();
		m_mixSm.finish();
	}

	void FrequencyShifter::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Shift:
			m_shift = dsp::clampParameter(value, -5000.0, 5000.0);
			break;
		case Feedback:
			m_feedback = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Mix:
			m_mix = dsp::clampParameter(value, 0.0, 100.0);
			break;
		default:
			return;
		}
		update();
	}

	void FrequencyShifter::update() noexcept
	{
		const bool glide = !m_fresh;
		m_shiftSm.set(m_shift, glide);
		const double feedback = std::clamp(m_feedback / 100.0, 0.0, 0.95);
		m_feedbackSm.set(feedback, glide);
		m_mixSm.set(m_mix / 100.0, glide);
		const uint32_t tail = detail::tailFrames(feedback, static_cast<double>(g_taps));
		m_tail.store(std::max(static_cast<uint32_t>(g_center), tail), std::memory_order_relaxed);
	}

	void FrequencyShifter::process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept
	{
		if (audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, 2);
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			const double shift = m_shiftSm.next();
			const double feedback = m_feedbackSm.next();
			const double mix = m_mixSm.next();
			m_phase += shift / m_sampleRate;
			m_phase -= std::floor(m_phase);
			const double cosine = std::cos(2.0 * dsp::g_pi * m_phase);
			const double sine = std::sin(2.0 * dsp::g_pi * m_phase);
			for (int c = 0; c < count; ++c)
			{
				const auto index = static_cast<size_t>(c);
				std::array<double, g_history>& history = m_history[index];
				const double x = audio[c][i];
				const double input = x + (feedback * m_feedbackState[index]);
				history[m_write] = input;
				double quadrature = 0.0;
				size_t at = m_write;
				for (int lag = 0; lag < g_taps; ++lag)
				{
					quadrature += m_hilbert[static_cast<size_t>(lag)] * history[at];
					at = at == 0 ? g_history - 1 : at - 1;
				}
				const size_t realIndex = (m_write + g_history - static_cast<size_t>(g_center)) % g_history;
				const double real = history[realIndex];
				const double wet = (real * cosine) - (quadrature * sine);
				m_feedbackState[index] = dsp::flushDenormal(wet);
				audio[c][i] = static_cast<float>((real * (1.0 - mix)) + (wet * mix));
			}
			m_write = (m_write + 1) % g_history;
		}
	}

	MetallicComb::MetallicComb()
	{
		update();
	}

	void MetallicComb::prepare(double sampleRate, uint32_t /*maxFrames*/)
	{
		m_sampleRate = sampleRate;
		m_length = static_cast<size_t>(std::ceil(0.15 * sampleRate)) + 4;
		for (detail::DelayLine& line : m_lines)
			line.allocate(m_length);
		m_lfo.prepare(sampleRate);
		m_mixSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_feedbackSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_sharpnessSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_toneLogSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_outputSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_modulationSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_monoSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		for (detail::JumpSmoother& smoother : m_delayJump)
			smoother.prepare(sampleRate);
		update();
		reset();
	}

	void MetallicComb::reset() noexcept
	{
		if (m_length == 0)
			return;
		for (detail::DelayLine& line : m_lines)
			line.clear();
		for (dsp::BiquadState& state : m_state)
			state = {};
		m_lfo.reset();
		for (detail::JumpSmoother& smoother : m_delayJump)
			smoother.reset();
		m_jumpPending = false;
		m_frame = 0;
		m_fresh = true;
		update();
		m_mixSm.finish();
		m_feedbackSm.finish();
		m_sharpnessSm.finish();
		m_toneLogSm.finish();
		m_outputSm.finish();
		m_modulationSm.finish();
		m_monoSm.finish();
		const double tone = std::exp2(m_toneLogSm.value());
		const double modulation = m_modulationSm.value();
		const double lfo = detail::lfoValue(0, 0.0, 0.0, 1);
		const double frequency = std::clamp(tone * std::exp2(modulation * lfo), 20.0, 0.15 * m_sampleRate);
		const double q = 0.5 + (11.5 * m_sharpnessSm.value());
		m_design.snap(designFilter(frequency, q));
		m_designFrequency = frequency;
		m_designQ = q;
	}

	void MetallicComb::setParameter(uint32_t id, double value) noexcept
	{
		switch (id)
		{
		case Mix:
			m_mix = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Modulation:
			m_modulation = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			m_jumpPending = true;
			break;
		case Speed:
			m_speed = dsp::clampParameter(value, 0.01, 20.0);
			break;
		case Sync:
			m_sync = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			m_jumpPending = true;
			break;
		case Note:
			m_note = static_cast<int>(dsp::clampParameter(value, 0.0, 15.0, true));
			m_jumpPending = true;
			break;
		case Mono:
			m_mono = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			break;
		case Feedback:
			m_feedback = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Sharpness:
			m_sharpness = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case Tone:
			m_tone = dsp::clampParameter(value, 20.0, 5000.0);
			break;
		case Output:
			m_outputDb = dsp::clampParameter(value, -24.0, 24.0);
			break;
		default:
			return;
		}
		update();
	}

	void MetallicComb::setTransport(const graph::TransportBlock& transport) noexcept
	{
		m_lfo.setTransport(transport);
	}

	void MetallicComb::update() noexcept
	{
		m_lfo.setRate(m_speed, m_sync, m_note);
		const bool glide = !m_fresh;
		m_mixSm.set(m_mix / 100.0, glide);
		const double feedback = std::clamp(m_feedback / 100.0, 0.0, 0.95);
		m_feedbackSm.set(feedback, glide);
		m_sharpnessSm.set(m_sharpness / 100.0, glide);
		m_toneLogSm.set(std::log2(m_tone), glide);
		m_outputSm.set(dsp::dbToGain(m_outputDb), glide);
		m_modulationSm.set(m_modulation ? 1.0 : 0.0, glide);
		m_monoSm.set(m_mono ? 1.0 : 0.0, glide);
		const double longest =
			std::min(m_sampleRate * 2.0 / std::max(m_tone, 20.0), static_cast<double>(m_length > 3 ? m_length - 3 : 1));
		m_tail.store(detail::tailFrames(feedback, longest), std::memory_order_relaxed);
	}

	std::array<dsp::Biquad, 1> MetallicComb::designFilter(double frequency, double q) const noexcept
	{
		return {dsp::Biquad::bandPass(m_sampleRate, frequency, q)};
	}

	void MetallicComb::process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept
	{
		if (m_length == 0 || audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, 2);
		const bool fresh = m_fresh;
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			const uint64_t frame = m_frame + (i - begin);
			const bool snap = fresh && frame == 0;
			const double cycles = m_lfo.next(i);
			const bool jump = m_lfo.jumped || m_jumpPending;
			m_jumpPending = false;
			const double mix = m_mixSm.next();
			const double feedback = m_feedbackSm.next();
			const double sharpness = m_sharpnessSm.next();
			const double logTone = m_toneLogSm.next();
			const double output = m_outputSm.next();
			const double modulation = m_modulationSm.next();
			const double mono = m_monoSm.next();
			const double tone = std::exp2(logTone);
			const double lfo = detail::lfoValue(0, cycles, 0.0, 1);
			const double sweptTone = tone * std::exp2(modulation * lfo);
			const double frequency = std::clamp(sweptTone, 20.0, 0.15 * m_sampleRate);
			const double rawFrames = std::clamp(m_sampleRate / frequency, 2.0, static_cast<double>(m_length - 3));
			const double q = 0.5 + (11.5 * sharpness);
			if ((frequency != m_designFrequency || q != m_designQ) && (snap || frame % detail::g_designInterval == 0))
			{
				m_design.start(designFilter(frequency, q), snap ? 0.0 : static_cast<double>(detail::g_designInterval));
				m_designFrequency = frequency;
				m_designQ = q;
			}
			const std::array<dsp::Biquad, 1> coefficients = m_design.coefficients();
			const double effectGain = std::sqrt(std::max(0.0, 1.0 - (feedback * feedback)));
			std::array<double, 2> out{};
			for (int c = 0; c < count; ++c)
			{
				const auto index = static_cast<size_t>(c);
				const double x = audio[c][i];
				const double frames = m_delayJump[index].next(rawFrames, jump);
				detail::DelayLine& line = m_lines[index];
				const double delayed = line.read(frames);
				const double passed = m_state[index].process(coefficients[0], delayed);
				m_state[index].flush();
				const double comb = x + (feedback * passed);
				line.push(static_cast<float>(dsp::flushDenormal(comb)));
				const double wet = comb * effectGain;
				out[index] = (x * (1.0 - mix)) + (mix * wet);
			}
			if (count == 2 && mono > 0.0)
			{
				const double mid = 0.5 * (out[0] + out[1]);
				out[0] += (mid - out[0]) * mono;
				out[1] += (mid - out[1]) * mono;
			}
			for (int c = 0; c < count; ++c)
				audio[c][i] = static_cast<float>(out[static_cast<size_t>(c)] * output);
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

	std::vector<ParameterInfo> rotarySpeakerParameters()
	{
		using E = RotarySpeaker;
		return {choice(E::Speed, "Speed", {"Stop", "Slow", "Fast"}, 1.0),
			number(E::SpeedMod, "Speed mod", 0.0, 100.0, 0.0, "%"),
			choice(E::SpeedMode, "Speed mode", {"Selector", "Modulation"}, 0.0),
			number(E::Overdrive, "Overdrive", 0.0, 100.0, 15.0, "%"),
			number(E::Crossover, "Crossover", 200.0, 3000.0, 800.0, "Hz"),
			number(E::HornSlow, "Horn slow", 0.1, 5.0, 0.8, "Hz"),
			number(E::HornFast, "Horn fast", 1.0, 15.0, 6.5, "Hz"),
			number(E::HornAccel, "Horn acceleration", 0.01, 2.0, 0.5, "s"),
			number(E::HornAmp, "Horn amp mod", 0.0, 100.0, 50.0, "%"),
			number(E::HornFreq, "Horn freq mod", 0.0, 100.0, 50.0, "%"),
			number(E::BassSlow, "Bass slow", 0.1, 5.0, 0.7, "Hz"),
			number(E::BassFast, "Bass fast", 1.0, 15.0, 5.5, "Hz"),
			number(E::BassAccel, "Bass acceleration", 0.01, 2.0, 0.4, "s"),
			number(E::BassAmp, "Bass amp mod", 0.0, 100.0, 40.0, "%"),
			number(E::BassLevel, "Bass level", -24.0, 24.0, 0.0, "dB"),
			number(E::MicPhase, "Mic phase", 0.0, 100.0, 50.0, "%"),
			number(E::MicAngle, "Mic angle", 0.0, 180.0, 120.0, "°"),
			number(E::MicDistance, "Mic distance", 0.0, 48.0, 12.0, "in"),
			number(E::Output, "Output", -24.0, 24.0, 0.0, "dB"), number(E::Mix, "Mix", 0.0, 100.0, 100.0, "%")};
	}

	std::vector<ParameterInfo> ringModulatorParameters()
	{
		using E = RingModulator;
		return {choice(E::Waveform, "Waveform", {"Square", "Sine", "Saw", "Triangle"}, 1.0),
			number(E::LfoAmount, "LFO amount", 0.0, 100.0, 0.0, "%"),
			number(E::EnvAmount, "Env. amount", -100.0, 100.0, 0.0, "%"),
			number(E::Frequency, "Frequency", 0.0, 100.0, 50.0, "%"),
			number(E::RollOff, "Roll-off", 0.0, 100.0, 0.0, "%"),
			choice(E::Range, "Range", {"Low", "Mid", "High"}, 1.0),
			choice(E::LfoWaveform, "LFO waveform", {"Square", "Sine", "Saw", "Triangle"}, 1.0),
			number(E::LfoSpeed, "LFO speed", 0.01, 20.0, 1.0, "Hz"),
			number(E::LfoEnvAmount, "LFO env. amount", -100.0, 100.0, 0.0, "%"), onOff(E::Invert, "Invert", false),
			number(E::Attack, "Attack", 0.1, 1000.0, 5.0, "ms"), number(E::Decay, "Decay", 1.0, 2000.0, 100.0, "ms"),
			onOff(E::Lock, "Lock R>L", true), number(E::Mix, "Mix", 0.0, 100.0, 100.0, "%"),
			number(E::Output, "Output", -24.0, 24.0, 0.0, "dB")};
	}

	std::vector<ParameterInfo> detunedVoicesParameters()
	{
		using E = DetunedVoices;
		return {whole(E::Voices, "Voices", 1.0, 4.0, 2.0), number(E::Detune1, "Detune 1", -100.0, 100.0, 20.0, "%"),
			number(E::Detune2, "Detune 2", -100.0, 100.0, -20.0, "%"),
			number(E::Detune3, "Detune 3", -100.0, 100.0, 35.0, "%"),
			number(E::Detune4, "Detune 4", -100.0, 100.0, -35.0, "%"),
			number(E::Delay1, "Delay 1", 0.0, 100.0, 20.0, "%"), number(E::Delay2, "Delay 2", 0.0, 100.0, 50.0, "%"),
			number(E::Delay3, "Delay 3", 0.0, 100.0, 75.0, "%"), number(E::Delay4, "Delay 4", 0.0, 100.0, 100.0, "%"),
			number(E::Detune, "Detune", 0.0, 100.0, 30.0, "%"), onOff(E::Natural, "Natural", false),
			number(E::HumanizeDetune, "Humanize detune", 0.0, 100.0, 0.0, "%"),
			onOff(E::StaticDetune, "Static detune", true), number(E::Mix, "Mix", 0.0, 100.0, 50.0, "%"),
			number(E::Spatial, "Spatial", 0.0, 100.0, 50.0, "%"), number(E::Output, "Output", -24.0, 24.0, 0.0, "dB"),
			number(E::Delay, "Delay", 0.0, 100.0, 30.0, "%"),
			number(E::HumanizeDelay, "Humanize delay", 0.0, 100.0, 0.0, "%"),
			onOff(E::StaticDelay, "Static delay", true)};
	}

	std::vector<ParameterInfo> frequencyShifterParameters()
	{
		using E = FrequencyShifter;
		return {number(E::Shift, "Shift", -5000.0, 5000.0, 100.0, "Hz"),
			number(E::Feedback, "Feedback", 0.0, 100.0, 0.0, "%"), number(E::Mix, "Mix", 0.0, 100.0, 100.0, "%")};
	}

	std::vector<ParameterInfo> metallicCombParameters()
	{
		using E = MetallicComb;
		return {number(E::Mix, "Mix", 0.0, 100.0, 50.0, "%"), onOff(E::Modulation, "Modulation", true),
			number(E::Speed, "Speed", 0.01, 20.0, 0.5, "Hz"), onOff(E::Sync, "Sync", false), noteParameter(E::Note),
			onOff(E::Mono, "Mono", false), number(E::Feedback, "Feedback", 0.0, 100.0, 50.0, "%"),
			number(E::Sharpness, "Sharpness", 0.0, 100.0, 50.0, "%"),
			number(E::Tone, "Tone", 20.0, 5000.0, 440.0, "Hz"), number(E::Output, "Output", -24.0, 24.0, 0.0, "dB")};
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
		using Ro = RotarySpeaker;
		using Ri = RingModulator;
		using De = DetunedVoices;
		using Fr = FrequencyShifter;
		using Me = MetallicComb;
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
		static const std::vector<ProgramInfo> rotarySpeaker = {
			{"Slow rotary", {{Ro::Speed, 1.0}, {Ro::Overdrive, 15.0}, {Ro::Mix, 100.0}}},
			{"Fast rotary", {{Ro::Speed, 2.0}, {Ro::Overdrive, 20.0}, {Ro::HornFast, 7.5}, {Ro::BassFast, 6.5}}},
			{"Overdriven", {{Ro::Speed, 1.0}, {Ro::Overdrive, 65.0}, {Ro::HornAmp, 70.0}, {Ro::Mix, 100.0}}}};
		static const std::vector<ProgramInfo> ringModulator = {
			{"Bell", {{Ri::Waveform, 1.0}, {Ri::Frequency, 50.0}, {Ri::Mix, 100.0}}},
			{"Metallic", {{Ri::Waveform, 0.0}, {Ri::Frequency, 60.0}, {Ri::RollOff, 30.0}, {Ri::Mix, 100.0}}},
			{"Tremolo ring",
				{{Ri::Waveform, 1.0}, {Ri::LfoAmount, 40.0}, {Ri::LfoSpeed, 4.0}, {Ri::LfoWaveform, 1.0},
					{Ri::Mix, 100.0}}}};
		static const std::vector<ProgramInfo> detunedVoices = {
			{"Classic", {{De::Voices, 2.0}, {De::Detune, 30.0}, {De::Mix, 50.0}}},
			{"Wide", {{De::Voices, 4.0}, {De::Detune, 40.0}, {De::Spatial, 100.0}, {De::Mix, 60.0}}},
			{"Subtle", {{De::Voices, 2.0}, {De::Detune, 15.0}, {De::Mix, 30.0}}}};
		static const std::vector<ProgramInfo> frequencyShifter = {
			{"Gentle shift", {{Fr::Shift, 50.0}, {Fr::Feedback, 0.0}, {Fr::Mix, 100.0}}},
			{"Metallic", {{Fr::Shift, 400.0}, {Fr::Feedback, 60.0}, {Fr::Mix, 100.0}}},
			{"Slow detune", {{Fr::Shift, 5.0}, {Fr::Feedback, 20.0}, {Fr::Mix, 100.0}}}};
		static const std::vector<ProgramInfo> metallicComb = {
			{"Metal sweep", {{Me::Feedback, 60.0}, {Me::Sharpness, 60.0}, {Me::Tone, 800.0}, {Me::Mix, 50.0}}},
			{"Resonant bell", {{Me::Feedback, 70.0}, {Me::Sharpness, 85.0}, {Me::Tone, 1200.0}, {Me::Mix, 100.0}}},
			{"Static comb", {{Me::Modulation, 0.0}, {Me::Tone, 300.0}, {Me::Feedback, 50.0}, {Me::Mix, 60.0}}}};
		if (id == "rotarySpeaker")
			return &rotarySpeaker;
		if (id == "ringModulator")
			return &ringModulator;
		if (id == "detunedVoices")
			return &detunedVoices;
		if (id == "frequencyShifter")
			return &frequencyShifter;
		if (id == "metallicComb")
			return &metallicComb;
		if (id == "autoPan")
			return &autoPan;
		return nullptr;
	}
}
