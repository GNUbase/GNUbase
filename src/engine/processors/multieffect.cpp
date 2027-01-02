// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/processors/multieffect.h"

#include "engine/dsp/delay.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::processors::multi
{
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

		dsp::Biquad filterDesign(int type, double sampleRate, double cutoff, double q) noexcept
		{
			switch (type)
			{
			case 1:
				return dsp::Biquad::highPass(sampleRate, cutoff, q);
			case 2:
				return dsp::Biquad::bandPass(sampleRate, cutoff, q);
			case 3:
				return dsp::Biquad::bandReject(sampleRate, cutoff, q);
			default:
				return dsp::Biquad::lowPass(sampleRate, cutoff, q);
			}
		}
	}

	MultiEffect::MultiEffect()
	{
		for (Module& module : m_modules)
			module.points.fill(0.5);
		update();
	}

	void MultiEffect::prepare(double sampleRate, uint32_t maxFrames)
	{
		m_sampleRate = sampleRate;
		m_lineLength = static_cast<size_t>(std::ceil(1.05 * sampleRate)) + 2;
		for (Module& module : m_modules)
		{
			for (detail::DelayLine& line : module.lines)
				line.allocate(m_lineLength);
			module.reverb.prepare(sampleRate, maxFrames);
			updateModule(module);
		}
		m_lfo.prepare(sampleRate);
		m_mixSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_outputSm.setTime(dsp::g_smoothingSeconds, sampleRate);
		update();
		reset();
	}

	void MultiEffect::reset() noexcept
	{
		for (Module& module : m_modules)
			resetModule(module);
		m_lfo.reset();
		m_envelope = 0.0;
		m_cyclePhase = 0.0;
		m_running = false;
		m_armed = true;
		m_fresh = true;
		update();
		m_mixSm.finish();
		m_outputSm.finish();
	}

	void MultiEffect::resetModule(Module& module) noexcept
	{
		for (detail::DelayLine& line : module.lines)
			line.clear();
		module.phase = 0.0;
		module.feedbackState.fill(0.0);
		module.reductionDb = 0.0;
		for (dsp::BiquadState& state : module.filterState)
			state = {};
		module.design = detail::DesignMorph<1>{};
		module.designStarted = false;
		module.frame = 0;
		module.curve = module.points[0];
		module.reverb.reset();
	}

	void MultiEffect::setParameter(uint32_t id, double value) noexcept
	{
		if (id < g_moduleBase)
		{
			switch (id)
			{
			case Mix:
				m_mix = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
				break;
			case Output:
				m_outputDb = dsp::clampParameter(value, -24.0, 24.0);
				break;
			case Trigger:
				m_trigger = static_cast<int>(dsp::clampParameter(value, 0.0, 1.0, true));
				m_running = false;
				m_armed = true;
				m_cyclePhase = 0.0;
				break;
			case SideChainMode:
				m_sideMode = static_cast<int>(dsp::clampParameter(value, 0.0, 1.0, true));
				m_running = false;
				m_armed = true;
				m_cyclePhase = 0.0;
				break;
			case Threshold:
				m_thresholdDb = dsp::clampParameter(value, -80.0, 0.0);
				break;
			case Attack:
				m_attackMs = dsp::clampParameter(value, 0.1, 500.0);
				break;
			case Release:
				m_releaseMs = dsp::clampParameter(value, 1.0, 5000.0);
				break;
			case Sync:
				m_sync = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
				break;
			case Rate:
				m_rateHz = dsp::clampParameter(value, 0.01, 20.0);
				break;
			case Note:
				m_note = static_cast<int>(dsp::clampParameter(value, 0.0, 15.0, true));
				break;
			default:
				return;
			}
			update();
			return;
		}
		const uint32_t offset = id - g_moduleBase;
		const auto slot = static_cast<size_t>(offset / g_moduleParameters);
		const auto parameter = static_cast<ModuleParameter>(offset % g_moduleParameters);
		if (slot >= m_modules.size())
			return;
		Module& module = m_modules[slot];
		switch (parameter)
		{
		case ModuleType:
		{
			const int type = static_cast<int>(dsp::clampParameter(value, 0.0, 8.0, true));
			if (type != module.type)
			{
				module.type = type;
				resetModule(module);
			}
			break;
		}
		case Bypass:
			module.bypass = dsp::clampParameter(value, 0.0, 1.0, true) != 0.0;
			break;
		case ModuleMix:
			module.mix = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			break;
		case Target:
			module.target = static_cast<int>(dsp::clampParameter(value, 0.0, 1.0, true));
			break;
		case Smooth:
			module.smoothMs = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case FilterType:
			module.filterType = static_cast<int>(dsp::clampParameter(value, 0.0, 3.0, true));
			module.designStarted = false;
			break;
		case FlangerFeedback:
			module.feedback = dsp::clampParameter(value, 0.0, 90.0) / 100.0;
			break;
		case CompressorThreshold:
			module.thresholdDb = dsp::clampParameter(value, -60.0, 0.0);
			break;
		case CompressorRatio:
			module.ratio = dsp::clampParameter(value, 1.0, 20.0);
			break;
		case CompressorAttack:
			module.attackMs = dsp::clampParameter(value, 0.1, 100.0);
			break;
		case CompressorRelease:
			module.releaseMs = dsp::clampParameter(value, 10.0, 1000.0);
			break;
		case CompressorMakeup:
			module.makeupDb = dsp::clampParameter(value, 0.0, 24.0);
			break;
		case ReverbPredelay:
			module.predelayMs = dsp::clampParameter(value, 0.0, 200.0);
			break;
		case ReverbDecay:
			module.decaySeconds = dsp::clampParameter(value, 0.1, 10.0);
			break;
		case ReverbSize:
			module.size = dsp::clampParameter(value, 0.0, 100.0);
			break;
		case ReverbDamping:
			module.damping = dsp::clampParameter(value, 0.0, 100.0);
			break;
		default:
			if (parameter >= Point1 && parameter <= Point8)
			{
				const auto index = static_cast<size_t>(parameter - Point1);
				module.points[index] = dsp::clampParameter(value, 0.0, 100.0) / 100.0;
			}
			else
			{
				return;
			}
			break;
		}
		updateModule(module);
		update();
	}

	void MultiEffect::setTransport(const graph::TransportBlock& transport) noexcept
	{
		m_lfo.setTransport(transport);
	}

	void MultiEffect::updateModule(Module& module) const noexcept
	{
		module.smoothCoef =
			module.smoothMs > 0.0 ? dsp::smoothingCoefficient(module.smoothMs / 1000.0, m_sampleRate) : 0.0;
		module.attackCoef = dsp::smoothingCoefficient(module.attackMs / 1000.0, m_sampleRate);
		module.releaseCoef = dsp::smoothingCoefficient(module.releaseMs / 1000.0, m_sampleRate);
		module.reverb.setParameter(dsp::Reverb::Size, module.size);
		module.reverb.setParameter(dsp::Reverb::Decay, module.decaySeconds);
		module.reverb.setParameter(dsp::Reverb::Damping, module.damping);
		module.reverb.setParameter(dsp::Reverb::Predelay, module.predelayMs);
		module.reverb.setParameter(dsp::Reverb::Mix, 100.0);
	}

	void MultiEffect::update() noexcept
	{
		m_lfo.setRate(m_rateHz, m_sync, m_note);
		m_lfo.setFactor(1);
		m_thresholdLinear = dsp::dbToGain(m_thresholdDb);
		m_attackCoef = dsp::smoothingCoefficient(m_attackMs / 1000.0, m_sampleRate);
		m_releaseCoef = dsp::smoothingCoefficient(m_releaseMs / 1000.0, m_sampleRate);
		const bool glide = !m_fresh;
		m_mixSm.set(m_mix, glide);
		m_outputSm.set(dsp::dbToGain(m_outputDb), glide);
		uint32_t tail = 0;
		for (const Module& module : m_modules)
		{
			if (module.type == Off || module.bypass)
				continue;
			uint32_t frames = 0;
			switch (module.type)
			{
			case Chorus:
				frames = static_cast<uint32_t>(std::lround(0.05 * m_sampleRate));
				break;
			case Flanger:
				frames = static_cast<uint32_t>(std::lround(0.02 * m_sampleRate));
				break;
			case Reverb:
				frames = module.reverb.tail();
				break;
			case Delay:
				frames = static_cast<uint32_t>(std::min<size_t>(m_lineLength, static_cast<size_t>(0xFFFFFFFFu)));
				break;
			default:
				break;
			}
			tail = std::max(tail, frames);
		}
		m_tail.store(tail, std::memory_order_relaxed);
	}

	double MultiEffect::evalCurve(const Module& module, double phase) noexcept
	{
		const double p = std::clamp(phase, 0.0, 1.0);
		const double x = p * static_cast<double>(g_curvePoints - 1);
		const int index = std::min(static_cast<int>(x), g_curvePoints - 2);
		const double fraction = x - static_cast<double>(index);
		const double a = module.points[static_cast<size_t>(index)];
		const double b = module.points[static_cast<size_t>(index) + 1];
		return a + ((b - a) * fraction);
	}

	void MultiEffect::applyModule(
		Module& module, float* const* audio, int count, uint32_t frame, double curve) const noexcept
	{
		const double dryMix = 1.0 - module.mix;
		switch (module.type)
		{
		case Volume:
		{
			const double gain = dsp::dbToGain(-60.0 + (60.0 * curve));
			for (int c = 0; c < count; ++c)
			{
				const double x = audio[c][frame];
				audio[c][frame] = static_cast<float>((dryMix * x) + (module.mix * x * gain));
			}
			break;
		}
		case Pan:
		{
			const double pan = -1.0 + (2.0 * curve);
			const double leftGain = pan <= 0.0 ? 1.0 : 1.0 - pan;
			const double rightGain = pan >= 0.0 ? 1.0 : 1.0 + pan;
			for (int c = 0; c < count; ++c)
			{
				const double gain = c == 1 ? rightGain : leftGain;
				const double x = audio[c][frame];
				audio[c][frame] = static_cast<float>((dryMix * x) + (module.mix * x * gain));
			}
			break;
		}
		case Filter:
		{
			double frequency = 1000.0;
			double q = 1.0;
			if (module.target == 0)
				frequency = 20.0 * std::pow(1000.0, curve);
			else
				q = 0.5 * std::pow(16.0, curve);
			frequency = std::clamp(frequency, 20.0, 0.45 * m_sampleRate);
			q = std::clamp(q, 0.3, 20.0);
			if (!module.designStarted || module.frame % detail::g_designInterval == 0)
			{
				const double frames = module.designStarted ? static_cast<double>(detail::g_designInterval) : 0.0;
				module.design.start({filterDesign(module.filterType, m_sampleRate, frequency, q)}, frames);
				module.designStarted = true;
			}
			const dsp::Biquad filter = module.design.coefficients()[0];
			for (int c = 0; c < count; ++c)
			{
				const auto index = static_cast<size_t>(c);
				const double x = audio[c][frame];
				const double wet = module.filterState[index].process(filter, x);
				audio[c][frame] = static_cast<float>((dryMix * x) + (module.mix * wet));
			}
			module.design.advance();
			++module.frame;
			break;
		}
		case Chorus:
		{
			const double rate = std::clamp(0.05 * std::pow(400.0, curve), 0.05, 20.0);
			module.phase += rate / m_sampleRate;
			if (module.phase >= 1.0)
				module.phase -= std::floor(module.phase);
			const double lfo = std::sin(2.0 * dsp::g_pi * module.phase);
			const auto delayFrames =
				std::clamp((10.0 + (5.0 * lfo)) * 0.001 * m_sampleRate, 2.0, static_cast<double>(m_lineLength - 3));
			for (int c = 0; c < count; ++c)
			{
				detail::DelayLine& line = module.lines[c];
				const double x = audio[c][frame];
				const double wet = line.read(delayFrames);
				line.push(static_cast<float>(x));
				audio[c][frame] = static_cast<float>((dryMix * x) + (module.mix * wet));
			}
			break;
		}
		case Flanger:
		{
			const double rate = std::clamp(0.05 * std::pow(400.0, curve), 0.05, 20.0);
			module.phase += rate / m_sampleRate;
			if (module.phase >= 1.0)
				module.phase -= std::floor(module.phase);
			const double lfo = std::sin(2.0 * dsp::g_pi * module.phase);
			const auto delayFrames = std::clamp(
				(1.0 + (1.0 * (0.5 + (0.5 * lfo)))) * 0.001 * m_sampleRate, 2.0, static_cast<double>(m_lineLength - 3));
			for (int c = 0; c < count; ++c)
			{
				detail::DelayLine& line = module.lines[c];
				const auto index = static_cast<size_t>(c);
				const double x = audio[c][frame];
				const double input = x + (module.feedback * module.feedbackState[index]);
				const double wet = std::clamp(static_cast<double>(line.read(delayFrames)), -8.0, 8.0);
				line.push(static_cast<float>(std::clamp(input, -8.0, 8.0)));
				module.feedbackState[index] = wet;
				audio[c][frame] = static_cast<float>((dryMix * x) + (module.mix * wet));
			}
			break;
		}
		case Compressor:
		{
			const double trigDb = -60.0 + (60.0 * curve);
			const double target = trigDb > module.thresholdDb
				? -((trigDb - module.thresholdDb) * (1.0 - (1.0 / std::max(module.ratio, 1.0))))
				: 0.0;
			const double coefficient = target < module.reductionDb ? module.attackCoef : module.releaseCoef;
			module.reductionDb = target + ((module.reductionDb - target) * coefficient);
			const double gain = dsp::dbToGain(module.reductionDb + module.makeupDb);
			for (int c = 0; c < count; ++c)
			{
				const double x = audio[c][frame];
				audio[c][frame] = static_cast<float>((dryMix * x) + (module.mix * x * gain));
			}
			break;
		}
		case Reverb:
		{
			float left = audio[0][frame];
			float right = count > 1 ? audio[1][frame] : left;
			float* const buffers[2] = {&left, &right};
			module.reverb.process(buffers, count, 0, 1);
			const double wetMix = std::clamp(module.mix * curve, 0.0, 1.0);
			const double dry = 1.0 - wetMix;
			audio[0][frame] = static_cast<float>((dry * audio[0][frame]) + (wetMix * left));
			if (count > 1)
				audio[1][frame] = static_cast<float>((dry * audio[1][frame]) + (wetMix * right));
			break;
		}
		case Delay:
		{
			const double timeMs = 10.0 * std::pow(100.0, curve);
			const auto delayFrames =
				std::clamp(timeMs * 0.001 * m_sampleRate, 2.0, static_cast<double>(m_lineLength - 3));
			for (int c = 0; c < count; ++c)
			{
				detail::DelayLine& line = module.lines[c];
				const double x = audio[c][frame];
				const double wet = line.read(delayFrames);
				line.push(static_cast<float>(x));
				audio[c][frame] = static_cast<float>((dryMix * x) + (module.mix * wet));
			}
			break;
		}
		default:
			break;
		}
	}

	void MultiEffect::process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t /*measureFrom*/,
		const float* const* sideChain, int sideChainChannels) noexcept
	{
		if (audio == nullptr || channels <= 0)
			return;
		const int count = std::min(channels, 2);
		const bool routed = sideChain != nullptr && sideChainChannels > 0;
		const int keyCount = routed ? std::min(sideChainChannels, dsp::g_maxChannels) : count;
		const float* const* key = routed ? sideChain : audio;
		m_fresh = m_fresh && begin == end;
		for (uint32_t i = begin; i < end; ++i)
		{
			double peak = 0.0;
			for (int c = 0; c < keyCount; ++c)
				peak = std::max(peak, std::abs(static_cast<double>(key[c][i])));
			const double coefficient = peak > m_envelope ? m_attackCoef : m_releaseCoef;
			m_envelope = peak + ((m_envelope - peak) * coefficient);
			const double envelope = std::clamp(m_envelope, 0.0, 1.0);
			const double cycles = m_lfo.next(i);
			double phase = cycles - std::floor(cycles);
			if (m_trigger == 1 && m_sideMode == 1)
			{
				const bool above = envelope > m_thresholdLinear;
				if (above && m_armed)
				{
					m_armed = false;
					m_running = true;
					m_cyclePhase = 0.0;
				}
				else if (!above)
				{
					m_armed = true;
				}
				if (m_running)
				{
					const double period = std::max(m_lfo.periodSeconds() * m_sampleRate, 1.0);
					m_cyclePhase += 1.0 / period;
					if (m_cyclePhase >= 1.0)
					{
						m_cyclePhase = 1.0;
						m_running = false;
					}
				}
				phase = m_cyclePhase;
			}
			std::array<double, 2> dry{};
			for (int c = 0; c < count; ++c)
				dry[static_cast<size_t>(c)] = audio[c][i];
			for (Module& module : m_modules)
			{
				double value = evalCurve(module, phase);
				if (m_trigger == 1 && m_sideMode == 0)
					value = value + envelope;
				value = std::clamp(value, 0.0, 1.0);
				module.curve = module.smoothCoef > 0.0 ? value + ((module.curve - value) * module.smoothCoef) : value;
				const double curve = std::clamp(module.curve, 0.0, 1.0);
				if (module.type == Off || module.bypass)
					continue;
				applyModule(module, audio, count, i, curve);
			}
			const double mix = m_mixSm.next();
			const double output = m_outputSm.next();
			for (int c = 0; c < count; ++c)
			{
				const double wet = audio[c][i];
				audio[c][i] = static_cast<float>(((dry[static_cast<size_t>(c)] * (1.0 - mix)) + (wet * mix)) * output);
			}
		}
	}

	std::vector<ParameterInfo> multiEffectParameters()
	{
		using E = MultiEffect;
		std::vector<ParameterInfo> parameters = {number(E::Mix, "Mix", 0.0, 100.0, 100.0, "%"),
			number(E::Output, "Output", -24.0, 24.0, 0.0, "dB"),
			choice(E::Trigger, "Trigger", {"Tempo", "Side-chain"}, 0.0),
			choice(E::SideChainMode, "Side-chain mode", {"Continuous", "1 Cycle"}, 0.0),
			number(E::Threshold, "Threshold", -80.0, 0.0, -40.0, "dB"),
			number(E::Attack, "Attack", 0.1, 500.0, 5.0, "ms"), number(E::Release, "Release", 1.0, 5000.0, 100.0, "ms"),
			onOff(E::Sync, "Sync", true), number(E::Rate, "Rate", 0.01, 20.0, 1.0, "Hz"),
			choice(E::Note, "Note", noteNames(), 10.0)};
		for (int slot = 0; slot < E::g_slots; ++slot)
		{
			const std::string prefix = "Module " + std::to_string(slot + 1) + " ";
			const auto id = [slot](E::ModuleParameter parameter) { return E::parameterId(slot, parameter); };
			parameters.push_back(choice(id(E::ModuleType), prefix + "type",
				{"Off", "Volume", "Pan", "Filter", "Chorus", "Flanger", "Compressor", "Reverb", "Delay"}, 0.0));
			parameters.push_back(onOff(id(E::Bypass), prefix + "bypass", false));
			parameters.push_back(number(id(E::ModuleMix), prefix + "mix", 0.0, 100.0, 100.0, "%"));
			parameters.push_back(choice(id(E::Target), prefix + "target", {"A", "B"}, 0.0));
			parameters.push_back(number(id(E::Smooth), prefix + "smooth", 0.0, 100.0, 0.0, "ms"));
			for (int point = 0; point < E::g_curvePoints; ++point)
				parameters.push_back(number(id(static_cast<E::ModuleParameter>(E::Point1 + point)),
					prefix + "curve point " + std::to_string(point + 1), 0.0, 100.0, 50.0, "%"));
			parameters.push_back(choice(
				id(E::FilterType), prefix + "filter type", {"Low pass", "High pass", "Band pass", "Notch"}, 0.0));
			parameters.push_back(number(id(E::FlangerFeedback), prefix + "feedback", 0.0, 90.0, 40.0, "%"));
			parameters.push_back(number(id(E::CompressorThreshold), prefix + "threshold", -60.0, 0.0, -20.0, "dB"));
			parameters.push_back(number(id(E::CompressorRatio), prefix + "ratio", 1.0, 20.0, 4.0));
			parameters.push_back(number(id(E::CompressorAttack), prefix + "attack", 0.1, 100.0, 10.0, "ms"));
			parameters.push_back(number(id(E::CompressorRelease), prefix + "release", 10.0, 1000.0, 100.0, "ms"));
			parameters.push_back(number(id(E::CompressorMakeup), prefix + "makeup", 0.0, 24.0, 0.0, "dB"));
			parameters.push_back(number(id(E::ReverbPredelay), prefix + "predelay", 0.0, 200.0, 20.0, "ms"));
			parameters.push_back(number(id(E::ReverbDecay), prefix + "decay", 0.1, 10.0, 2.0, "s"));
			parameters.push_back(number(id(E::ReverbSize), prefix + "size", 0.0, 100.0, 50.0, "%"));
			parameters.push_back(number(id(E::ReverbDamping), prefix + "damping", 0.0, 100.0, 50.0, "%"));
		}
		return parameters;
	}

	const std::vector<ProgramInfo>* multiEffectPrograms(const std::string& id)
	{
		using E = MultiEffect;
		if (id != "multiEffect")
			return nullptr;
		const auto point = [](int slot, int index)
		{ return E::parameterId(slot, static_cast<E::ModuleParameter>(E::Point1 + index)); };
		static const std::vector<ProgramInfo> programs = {
			{"Tempo duck",
				{{E::Trigger, 0.0}, {E::Sync, 1.0}, {E::Note, 10.0},
					{E::parameterId(0, E::ModuleType), static_cast<double>(E::Volume)},
					{E::parameterId(0, E::ModuleMix), 100.0}, {point(0, 0), 100.0}, {point(0, 1), 15.0},
					{point(0, 2), 100.0}, {point(0, 3), 100.0}, {point(0, 4), 100.0}, {point(0, 5), 100.0},
					{point(0, 6), 100.0}, {point(0, 7), 100.0}}},
			{"Rhythmic filter",
				{{E::Trigger, 0.0}, {E::Sync, 1.0}, {E::Note, 7.0},
					{E::parameterId(0, E::ModuleType), static_cast<double>(E::Filter)},
					{E::parameterId(0, E::ModuleMix), 100.0}, {point(0, 0), 100.0}, {point(0, 1), 20.0},
					{point(0, 2), 100.0}, {point(0, 3), 20.0}, {point(0, 4), 100.0}, {point(0, 5), 20.0},
					{point(0, 6), 100.0}, {point(0, 7), 20.0}}},
			{"Side-chain duck",
				{{E::Trigger, 1.0}, {E::SideChainMode, 1.0}, {E::Threshold, -30.0}, {E::Sync, 1.0}, {E::Note, 10.0},
					{E::parameterId(0, E::ModuleType), static_cast<double>(E::Volume)},
					{E::parameterId(0, E::ModuleMix), 100.0}, {point(0, 0), 0.0}, {point(0, 1), 10.0},
					{point(0, 2), 40.0}, {point(0, 3), 80.0}, {point(0, 4), 100.0}, {point(0, 5), 100.0},
					{point(0, 6), 100.0}, {point(0, 7), 100.0}}},
			{"Auto pan",
				{{E::Trigger, 0.0}, {E::Sync, 1.0}, {E::Note, 10.0},
					{E::parameterId(0, E::ModuleType), static_cast<double>(E::Pan)},
					{E::parameterId(0, E::ModuleMix), 100.0}, {point(0, 0), 0.0}, {point(0, 1), 25.0},
					{point(0, 2), 50.0}, {point(0, 3), 75.0}, {point(0, 4), 100.0}, {point(0, 5), 75.0},
					{point(0, 6), 50.0}, {point(0, 7), 25.0}}}};
		return &programs;
	}
}
