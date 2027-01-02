// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/stripsections.h"
#include "engine/audio/eqresponse.h"
#include "engine/document/stripparameters.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <tuple>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		using dsp::Equalizer;

		// How long an equalizer goes on running after its last band went off: its glide to a pass-through and more.
		constexpr double g_filterTailSeconds = 0.1;
		// The modules with side-chain inputs, in the order of StripSideChain::Input.
		constexpr std::array<StripPlace, g_stripSideChains.size()> g_sideChainPlaces = {
			StripPlace::Gate, StripPlace::Compressor, StripPlace::Tools};
		// How long the modules crossfade when they switch on or off, as long as channel.set's glides.
		constexpr double g_switchSeconds = 0.005;

		double slopeIndex(int slope)
		{
			const std::array<int, 5> slopes = {6, 12, 24, 36, 48}; // dsp::Slope's order
			return static_cast<double>(std::find(slopes.begin(), slopes.end(), slope) - slopes.begin());
		}

		dsp::FilterType filterType(EqBandType type)
		{
			switch (type)
			{
			case EqBandType::LowShelf:
				return dsp::FilterType::LowShelf;
			case EqBandType::HighShelf:
				return dsp::FilterType::HighShelf;
			case EqBandType::LowCut:
				return dsp::FilterType::LowCut;
			case EqBandType::HighCut:
				return dsp::FilterType::HighCut;
			case EqBandType::Bell:
				break;
			}
			return dsp::FilterType::Bell;
		}

		void setBand(Equalizer& core, int band, bool on, dsp::FilterType type, double frequency, double gain, double q,
			double slope) noexcept
		{
			// On last: a band that is off takes the others at once, so that it comes in at them.
			core.setParameter(Equalizer::parameter(band, Equalizer::Type), static_cast<double>(type));
			core.setParameter(Equalizer::parameter(band, Equalizer::Frequency), frequency);
			core.setParameter(Equalizer::parameter(band, Equalizer::Gain), gain);
			core.setParameter(Equalizer::parameter(band, Equalizer::Q), q);
			core.setParameter(Equalizer::parameter(band, Equalizer::Slope), slope);
			core.setParameter(Equalizer::parameter(band, Equalizer::On), on ? 1.0 : 0.0);
		}

		// The core's bands for the strip's cuts, its first and its last.
		void setCuts(Equalizer& core, const ChannelSections& settings) noexcept
		{
			const auto cut = [&core](int band, const CutFilter& filter, dsp::FilterType type)
			{ setBand(core, band, filter.on, type, filter.frequency, 0.0, 0.71, slopeIndex(filter.slope)); };
			cut(0, settings.lowCut, dsp::FilterType::LowCut);
			cut(Equalizer::g_bands - 1, settings.highCut, dsp::FilterType::HighCut);
		}

		// Those for the channel EQ's bands, between the cuts'; returns whether one of them is on.
		bool setEq(Equalizer& core, const ChannelSections& settings) noexcept
		{
			bool any = false;
			for (size_t i = 0; i < settings.eq.size(); ++i)
			{
				const EqBand& band = settings.eq[i];
				const bool on = band.on && !settings.eqBypass;
				setBand(core, static_cast<int>(i) + 1, on, filterType(band.type), band.frequency, band.gain, band.q,
					slopeIndex(12));
				any = any || on;
			}
			return any;
		}

		bool samePre(const ChannelSections& a, const ChannelSections& b)
		{
			return std::tie(a.phase, a.lowCut, a.highCut) == std::tie(b.phase, b.lowCut, b.highCut);
		}

		bool samePost(const ChannelSections& a, const ChannelSections& b)
		{
			return std::tie(a.eqBypass, a.eq, a.gate, a.compressor, a.limiter, a.modules) ==
				std::tie(b.eqBypass, b.eq, b.gate, b.compressor, b.limiter, b.modules);
		}

		// Which of the tools plays, and whether the saturation does.
		bool deEsserOn(const StripModules& modules)
		{
			return modules.toolsOn >= 0.5 && modules.toolsType < 0.5;
		}

		bool shaperOn(const StripModules& modules)
		{
			return modules.toolsOn >= 0.5 && modules.toolsType >= 0.5;
		}

		bool saturationOn(const StripModules& modules)
		{
			return modules.saturationOn >= 0.5 && modules.saturationType < 1.5;
		}

		bool tapeMachineOn(const StripModules& modules)
		{
			return modules.saturationOn >= 0.5 && modules.saturationType >= 1.5;
		}

		enum class CompressorType : uint8_t
		{
			Standard,
			Tube,
			Vintage,
		};

		bool compressorOn(const ChannelSections& sections, CompressorType type)
		{
			return sections.compressor.on && static_cast<long>(type) == std::lround(sections.modules.compressorType);
		}

		// Switches a module's core: one that comes on starts afresh, rather than with what it held when it went off.
		template <typename Core> void turn(Core& core, ParameterRamp& wet, bool on, bool was, bool all, uint32_t fade)
		{
			if (on && (all || !was))
				core.reset();
			if (all || on != was)
				wet.set(on ? 1.0 : 0.0, fade);
		}

		void setFilter(dsp::StripDetector& detector, double on, double type, double frequency, double q, double listen)
		{
			using Detector = dsp::StripDetector;
			detector.setParameter(Detector::On, on);
			detector.setParameter(Detector::Type, type);
			detector.setParameter(Detector::Frequency, frequency);
			detector.setParameter(Detector::Q, q);
			detector.setParameter(Detector::Listen, listen);
		}
	}

	std::vector<double> eqResponse(
		const ChannelSections& sections, double sampleRate, const std::vector<double>& frequencies)
	{
		dsp::Equalizer core;
		core.prepare(sampleRate, 0);
		setCuts(core, sections);
		setEq(core, sections);
		return core.response(frequencies);
	}

	void ParameterRamp::set(double newValue, uint32_t ramp) noexcept
	{
		if (ramp == 0)
		{
			value = target = newValue;
			length = 0;
			return;
		}
		start = value;
		target = newValue;
		length = ramp;
		done = 0;
	}

	double ParameterRamp::next() noexcept
	{
		if (length == 0)
			return value;
		const double current = value;
		++done;
		if (done >= length)
		{
			value = target;
			length = 0;
		}
		else
		{
			value = start + ((target - start) * (static_cast<double>(done) / static_cast<double>(length)));
		}
		return current;
	}

	StripSections::StripSections()
	{
		m_gain.set(1.0, 0);
		m_orderGain.set(1.0, 0);
		// Each equalizer has only its own bands: the cuts the first and the last, the channel EQ those between.
		for (int band = 0; band < Equalizer::g_bands; ++band)
			(band == 0 || band == Equalizer::g_bands - 1 ? m_eq : m_cuts)
				.core.setParameter(Equalizer::parameter(band, Equalizer::On), 0.0);
	}

	void StripSections::prepare(double sampleRate, uint32_t maxFrames)
	{
		if (sampleRate == m_sampleRate && maxFrames == m_maxFrames)
			return;
		m_sampleRate = sampleRate;
		m_maxFrames = maxFrames;
		m_tailFrames = static_cast<uint32_t>(sampleRate * g_filterTailSeconds);
		m_switchFrames = static_cast<uint32_t>(std::lround(sampleRate * g_switchSeconds));
		m_dry.assign(static_cast<size_t>(dsp::g_maxChannels) * maxFrames, 0.0f);
		m_polarity.setTime(dsp::g_smoothingSeconds, sampleRate);
		m_cuts.core.prepare(sampleRate, maxFrames);
		m_eq.core.prepare(sampleRate, maxFrames);
		if (!m_freshPre)
			m_cuts.core.glideChanges();
		if (!m_freshPost)
			m_eq.core.glideChanges();
		m_gate.prepare(sampleRate, maxFrames);
		m_gateDetector.prepare(sampleRate, maxFrames);
		m_compressor.prepare(sampleRate, maxFrames);
		m_tube.prepare(sampleRate, maxFrames);
		m_tubeDetector.prepare(sampleRate, maxFrames);
		m_vintage.prepare(sampleRate, maxFrames);
		m_deEsser.prepare(sampleRate, maxFrames);
		m_shaper.prepare(sampleRate, maxFrames);
		m_saturation.prepare(sampleRate, maxFrames);
		m_tape.prepare(sampleRate, maxFrames);
		m_limiter.prepare(sampleRate, maxFrames);
		for (LateInput& late : m_late)
			late = {std::vector<float>(static_cast<size_t>(dsp::g_maxChannels) * m_limiter.latency()), 0, false};
		m_lateSamples.assign(m_dry.size(), 0.0f);
		for (size_t c = 0; c < m_lateChannels.size(); ++c)
			m_lateChannels.at(c) = m_lateSamples.data() + (c * maxFrames);
		m_limiterRuns = false; // prepare cleared it
	}

	template <typename Render>
	void StripSections::play(const graph::EventBuffer& events, bool pre, uint32_t frames, const Render& render) noexcept
	{
		uint32_t at = 0;
		for (const graph::ProcessEvent& event : events)
		{
			if (event.type != graph::ProcessEvent::Type::Parameter || event.parameter < g_stripEvents ||
				isPreSection(event.parameter - g_stripEvents) != pre || isSurroundPan(event.parameter - g_stripEvents))
				continue;
			const uint32_t offset = std::min(event.offset, frames);
			if (offset > at)
			{
				render(at, offset);
				at = offset;
			}
			const uint32_t id = event.parameter - g_stripEvents;
			if (id == StripParameter::PreGain)
				m_gain.set(event.parameterValue, event.ramp);
			else
				setStripValue(pre ? m_preValues : m_postValues, id, event.parameterValue);
		}
		if (at < frames)
			render(at, frames);
	}

	void StripSections::applyPre() noexcept
	{
		const ChannelSections& settings = m_preValues;
		if (!m_freshPre && samePre(settings, m_appliedPre))
			return;
		const ChannelSections& old = m_appliedPre;
		const bool all = m_freshPre;
		m_polarity.set(settings.phase ? -1.0 : 1.0, !all);
		if (all || !(settings.lowCut == old.lowCut) || !(settings.highCut == old.highCut))
		{
			setCuts(m_cuts.core, settings);
			m_cuts.on = settings.lowCut.on || settings.highCut.on;
		}
		m_appliedPre = settings;
		m_freshPre = false;
		// Only the first values apply at once, even to an equalizer that hasn't processed yet.
		m_cuts.core.glideChanges();
	}

	void StripSections::applyPost() noexcept
	{
		const ChannelSections& settings = m_postValues;
		if (!m_freshPost && samePost(settings, m_appliedPost))
			return;
		const ChannelSections& old = m_appliedPost;
		const bool all = m_freshPost;
		if (all || settings.eqBypass != old.eqBypass || settings.eq != old.eq)
			m_eq.on = setEq(m_eq.core, settings);

		// The modules crossfade in and out, except with the first values.
		const uint32_t fade = all ? 0 : m_switchFrames;
		if (all ||
			!(settings.gate == old.gate && settings.compressor == old.compressor && settings.modules == old.modules))
			applyDynamics(all, fade);
		applyModules(all, fade);

		m_appliedPost = settings;
		m_freshPost = false;
		m_eq.core.glideChanges();
	}

	void StripSections::applyDynamics(bool all, uint32_t fade) noexcept
	{
		const ChannelSections& settings = m_postValues;
		const ChannelSections& old = m_appliedPost;
		const StripModules& modules = settings.modules;
		const StripGate& gate = settings.gate;
		if (gate.on && (all || !old.gate.on))
			m_gateDetector.reset();
		turn(m_gate, m_gateWet, gate.on, old.gate.on, all, fade);
		m_gate.setParameter(dsp::Gate::Threshold, gate.threshold);
		m_gate.setParameter(dsp::Gate::Range, gate.range);
		m_gate.setParameter(dsp::Gate::Attack, gate.attack);
		m_gate.setParameter(dsp::Gate::Release, gate.release);
		m_gate.setParameter(dsp::Gate::AutoReleaseOn, modules.gateAutoRelease);
		constexpr double bandPass = 1.0;
		setFilter(m_gateDetector, modules.gateFilter, bandPass, modules.gateFilterFrequency, modules.gateFilterQ,
			modules.gateListen);

		const auto turnCompressor = [&](auto& core, ParameterRamp& wet, CompressorType type)
		{ turn(core, wet, compressorOn(settings, type), compressorOn(old, type), all, fade); };
		using Compressor = dsp::Compressor;
		const StripCompressor& compressor = settings.compressor;
		turnCompressor(m_compressor, m_compressorWet, CompressorType::Standard);
		m_compressor.setParameter(Compressor::Threshold, compressor.threshold);
		constexpr double highRatio = 20.0;
		constexpr double softKnee = 6.0; // dB
		m_compressor.setParameter(Compressor::Ratio, modules.compressorHighRatio >= 0.5 ? highRatio : compressor.ratio);
		m_compressor.setParameter(Compressor::Knee, modules.compressorSoftKnee >= 0.5 ? softKnee : 0.0);
		m_compressor.setParameter(Compressor::Attack, compressor.attack);
		m_compressor.setParameter(Compressor::Release, compressor.release);
		m_compressor.setParameter(Compressor::Makeup, compressor.makeup);
		m_compressor.setParameter(Compressor::AutoReleaseOn, modules.compressorAutoRelease);
		m_compressor.setParameter(Compressor::AutoMakeup, modules.compressorAutoMakeup);
		m_compressor.setParameter(Compressor::Hold, modules.compressorHold);
		m_compressor.setParameter(Compressor::Analysis, modules.compressorAnalysis);
		m_compressor.setParameter(Compressor::DryMix, modules.compressorDryMix);

		using Driven = dsp::DrivenCompressor;
		if (compressorOn(settings, CompressorType::Tube) && (all || !compressorOn(old, CompressorType::Tube)))
			m_tubeDetector.reset();
		turnCompressor(m_tube, m_tubeWet, CompressorType::Tube);
		m_tube.setParameter(Driven::Input, modules.tubeInput);
		m_tube.setParameter(Driven::Output, modules.tubeOutput);
		m_tube.setParameter(Driven::Ratio, modules.tubeRatio >= 0.5 ? 10.0 : 3.0);
		m_tube.setParameter(Driven::Attack, modules.tubeAttack);
		m_tube.setParameter(Driven::Release, modules.tubeRelease);
		m_tube.setParameter(Driven::AutoReleaseOn, modules.tubeAutoRelease);
		m_tube.setParameter(Driven::Drive, modules.tubeDrive);
		m_tube.setParameter(Driven::Character, modules.tubeCharacter);
		m_tube.setParameter(Driven::Mix, modules.tubeMix);
		setFilter(m_tubeDetector, modules.tubeFilter, modules.tubeFilterType, modules.tubeFilterFrequency,
			modules.tubeFilterQ, modules.tubeListen);

		turnCompressor(m_vintage, m_vintageWet, CompressorType::Vintage);
		constexpr std::array<double, 4> ratios = {2.0, 4.0, 8.0, 20.0};
		const long ratio = std::max(0L, std::min(3L, std::lround(modules.vintageRatio)));
		m_vintage.setParameter(Driven::Input, modules.vintageInput);
		m_vintage.setParameter(Driven::Output, modules.vintageOutput);
		m_vintage.setParameter(Driven::Ratio, ratios[static_cast<size_t>(ratio)]);
		m_vintage.setParameter(Driven::Attack, modules.vintageAttack);
		m_vintage.setParameter(Driven::Release, modules.vintageRelease);
		m_vintage.setParameter(Driven::AutoReleaseOn, modules.vintageAutoRelease);
		m_vintage.setParameter(Driven::Punch, modules.vintagePunch);
		m_vintage.setParameter(Driven::Mix, modules.vintageMix);
	}

	void StripSections::applyModules(bool all, uint32_t fade) noexcept
	{
		const StripModules& modules = m_postValues.modules;
		const StripModules& old = m_appliedPost.modules;
		const StripLimiter& limiter = m_postValues.limiter;
		if (all || !(modules == old))
		{
			using DeEsser = dsp::StripDeEsser;
			turn(m_deEsser, m_deEsserWet, deEsserOn(modules), deEsserOn(old), all, fade);
			m_deEsser.setParameter(DeEsser::Threshold, modules.deEsserThreshold);
			m_deEsser.setParameter(DeEsser::Reduction, modules.deEsserReduction);
			m_deEsser.setParameter(DeEsser::AutoThreshold, modules.deEsserAuto);
			m_deEsser.setParameter(DeEsser::Release, modules.deEsserRelease);
			m_deEsser.setParameter(DeEsser::Low, modules.deEsserLow);
			m_deEsser.setParameter(DeEsser::High, modules.deEsserHigh);
			m_deEsser.setParameter(DeEsser::Solo, modules.deEsserSolo);
			m_deEsser.setParameter(DeEsser::Diff, modules.deEsserDiff);

			using Shaper = dsp::TransientShaper;
			turn(m_shaper, m_shaperWet, shaperOn(modules), shaperOn(old), all, fade);
			m_shaper.setParameter(Shaper::Attack, modules.shaperAttack * 100.0 / Shaper::g_range);
			m_shaper.setParameter(Shaper::Sustain, modules.shaperRelease * 100.0 / Shaper::g_range);
			m_shaper.setParameter(Shaper::Length, modules.shaperLength);
			m_shaper.setParameter(Shaper::Output, modules.shaperOutput);

			using Saturation = dsp::StripSaturation;
			turn(m_saturation, m_saturationWet, saturationOn(modules), saturationOn(old), all, fade);
			if (!tapeMachineOn(modules)) // while it fades out into the tape machine it stays what it was
				m_saturation.setParameter(Saturation::Tube, modules.saturationType);
			m_saturation.setParameter(Saturation::Drive, modules.saturationDrive);
			m_saturation.setParameter(Saturation::Low, modules.saturationLow);
			m_saturation.setParameter(Saturation::High, modules.saturationHigh);
			m_saturation.setParameter(Saturation::Dual, modules.saturationDual);
			m_saturation.setParameter(Saturation::AutoGain, modules.saturationAutoGain);
			m_saturation.setParameter(Saturation::Output, modules.saturationOutput);

			using Tape = dsp::TapeMachine;
			turn(m_tape, m_tapeWet, tapeMachineOn(modules), tapeMachineOn(old), all, fade);
			m_tape.setParameter(Tape::Saturation, modules.tapeSaturation);
			m_tape.setParameter(Tape::Low, modules.tapeLow);
			m_tape.setParameter(Tape::High, modules.tapeHigh);
			m_tape.setParameter(Tape::HighAdjust, modules.tapeHighAdjust);
			m_tape.setParameter(Tape::HighAdjustOn, modules.tapeHighAdjustOn);
			m_tape.setParameter(Tape::Solo, modules.tapeSolo);
			m_tape.setParameter(Tape::Output, modules.tapeOutput);
		}

		// The limiters and the maximizer are one core, so that a change of the type needs no other look-ahead.
		struct Limiting
		{
			double input;
			double ceiling;
			double release;
			double autoRelease;
			double mix = 100.0;
			double softClip = 0.0;
			double recover = 0.0;
		};
		Limiting values{0.0, limiter.threshold, limiter.release, modules.limiterAutoRelease};
		if (const long type = std::lround(modules.limiterType); type == 1)
		{
			const bool modern = modules.maximizerMode >= 0.5;
			values = {modules.maximizerOptimize, modules.maximizerOutput,
				modern ? modules.maximizerRelease : StripLimiter{}.release, 0.0, modules.maximizerMix,
				modules.maximizerSoftClip, modern ? modules.maximizerRecover : 0.0};
		}
		else if (type == 2)
		{
			values = {
				modules.standardInput, modules.standardOutput, modules.standardRelease, modules.standardAutoRelease};
		}
		using Limiter = dsp::Limiter;
		m_limiter.setParameter(Limiter::Input, values.input);
		m_limiter.setParameter(Limiter::Ceiling, values.ceiling);
		m_limiter.setParameter(Limiter::Release, values.release);
		m_limiter.setParameter(Limiter::AutoReleaseOn, values.autoRelease);
		m_limiter.setParameter(Limiter::Mix, values.mix);
		m_limiter.setParameter(Limiter::SoftClip, values.softClip);
		m_limiter.setParameter(Limiter::Recover, values.recover);
	}

	template <typename Core> void StripSections::crossfade(Core& core, ParameterRamp& wet, float* const* audio,
		int channels, uint32_t begin, uint32_t end, uint32_t measureFrom, const graph::AudioBus* sideChain,
		dsp::StripDetector* detector) noexcept
	{
		const auto process = [&]
		{
			const float* const* detected = sideChain != nullptr ? sideChain->audio : nullptr;
			const int detectedChannels = sideChain != nullptr ? sideChain->channels : channels;
			if (detector != nullptr)
			{
				const float* const* const signal = detected != nullptr ? detected : audio;
				if (const float* const* filtered = detector->filter(signal, detectedChannels, begin, end);
					filtered != signal)
					detected = filtered;
			}
			core.process(audio, channels, begin, end, measureFrom, detected, detectedChannels);
			if (detector != nullptr)
				detector->listen(audio, std::min(channels, detectedChannels), begin, end);
		};
		if (wet.length == 0)
		{
			if (wet.value != 0.0)
				process();
			return;
		}
		const int count = std::min(channels, dsp::g_maxChannels);
		for (int c = 0; c < count; ++c)
			std::copy(audio[c] + begin, audio[c] + end, m_dry.begin() + (static_cast<std::ptrdiff_t>(c) * m_maxFrames));
		process();
		for (uint32_t i = begin; i < end; ++i)
		{
			const auto amount = static_cast<float>(wet.next());
			for (int c = 0; c < count; ++c)
			{
				const float dry = m_dry[(static_cast<size_t>(c) * m_maxFrames) + (i - begin)];
				audio[c][i] = dry + (amount * (audio[c][i] - dry));
			}
		}
	}

	void StripSections::Filters::process(
		float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t tailFrames) noexcept
	{
		if (!on && tail == 0)
			return;
		// Coming back after it stopped needs no reset: a band clears the filter sections it starts to use.
		tail = on ? tailFrames : tail - std::min(tail, end - begin);
		core.process(audio, channels, begin, end);
	}

	void StripSections::processPre(
		const graph::EventBuffer& events, float* const* audio, int channels, uint32_t frames) noexcept
	{
		play(events, true, frames,
			[&](uint32_t begin, uint32_t end)
			{
				applyPre();
				if (m_gain.length != 0 || !m_polarity.settled() || m_gain.value * m_polarity.value() != 1.0)
					for (uint32_t i = begin; i < end; ++i)
					{
						const auto gain = static_cast<float>(m_gain.next() * m_polarity.next());
						for (int c = 0; c < channels; ++c)
							audio[c][i] *= gain;
					}
				m_cuts.process(audio, channels, begin, end, m_tailFrames);
			});
	}

	bool StripSections::ordered(bool lookAhead) const noexcept
	{
		int running = (m_eq.on || m_eq.tail != 0 ? 1 : 0) + (lookAhead ? 1 : 0);
		for (const ParameterRamp* wet : {&m_gateWet, &m_compressorWet, &m_tubeWet, &m_vintageWet, &m_deEsserWet,
				 &m_shaperWet, &m_saturationWet, &m_tapeWet})
			running += wet->length != 0 || wet->value != 0.0 ? 1 : 0;
		return running > 1;
	}

	const graph::AudioBus* StripSections::sideChainOf(StripSideChain::Input input, StripPlace place, double on,
		const Block& block, uint32_t begin, uint32_t end) noexcept
	{
		if (input >= block.sideChainCount || block.sideChain[input].channels <= 0)
			return nullptr;
		const graph::AudioBus& bus = block.sideChain[input];
		if (!block.lookAhead || !isAfterLimiter(m_order, place))
			return on >= 0.5 ? &bus : nullptr;
		// The audio is late by the limiter's look-ahead here, and so is what the module detects.
		LateInput& late = m_late.at(input);
		if (!late.used)
			std::fill(late.ring.begin(), late.ring.end(), 0.0f);
		late.used = true;
		const uint32_t length = m_limiter.latency();
		m_lateBus = {m_lateChannels.data(), std::min(bus.channels, dsp::g_maxChannels)};
		uint32_t position = late.position;
		for (int c = 0; c < m_lateBus.channels; ++c)
		{
			float* const ring = late.ring.data() + (static_cast<size_t>(c) * length);
			position = late.position;
			for (uint32_t i = begin; i < end; ++i)
			{
				m_lateBus.audio[c][i] = std::exchange(ring[position], bus.audio[c][i]);
				position = position + 1 < length ? position + 1 : 0;
			}
		}
		late.position = position;
		return on >= 0.5 ? &m_lateBus : nullptr;
	}

	void StripSections::processModule(StripPlace place, Block& block, uint32_t begin, uint32_t end) noexcept
	{
		const ChannelSections& settings = m_postValues;
		const StripModules& modules = settings.modules;
		const auto read = [&block](StripModule module, double reading)
		{ block.readings.at(module) = std::max(block.readings.at(module), static_cast<float>(reading)); };
		const auto run = [&](auto& core, ParameterRamp& wet, const graph::AudioBus* sideChain = nullptr,
							 dsp::StripDetector* detector = nullptr)
		{ crossfade(core, wet, block.audio, block.channels, begin, end, block.measureFrom, sideChain, detector); };
		switch (place)
		{
		case StripPlace::Gate:
			run(m_gate, m_gateWet, sideChainOf(StripSideChain::Gate, place, modules.gateSideChain, block, begin, end),
				&m_gateDetector);
			if (settings.gate.on)
			{
				read(GateModule, -dsp::gainToDb(m_gate.lowestGain()));
				block.readings.at(GateStateReading) = static_cast<float>(m_gate.state());
			}
			break;
		case StripPlace::Compressor:
		{
			const graph::AudioBus* const sideChain =
				sideChainOf(StripSideChain::Compressor, place, modules.compressorSideChain, block, begin, end);
			run(m_compressor, m_compressorWet, sideChain);
			run(m_tube, m_tubeWet, sideChain, &m_tubeDetector);
			run(m_vintage, m_vintageWet, sideChain);
			if (compressorOn(settings, CompressorType::Standard))
				read(CompressorModule, -m_compressor.strongestReduction());
			else if (compressorOn(settings, CompressorType::Tube))
				read(CompressorModule, -m_tube.strongestReduction());
			else if (compressorOn(settings, CompressorType::Vintage))
				read(CompressorModule, -m_vintage.strongestReduction());
			break;
		}
		case StripPlace::Equalizer:
			m_eq.process(block.audio, block.channels, begin, end, m_tailFrames);
			break;
		case StripPlace::Tools:
		{
			const graph::AudioBus* const sideChain =
				sideChainOf(StripSideChain::Tools, place, modules.toolsSideChain, block, begin, end);
			run(m_deEsser, m_deEsserWet, sideChain);
			run(m_shaper, m_shaperWet, sideChain);
			if (deEsserOn(modules))
				read(ToolsModule, -m_deEsser.strongestReduction());
			break;
		}
		case StripPlace::Saturation:
			run(m_saturation, m_saturationWet);
			run(m_tape, m_tapeWet);
			if (saturationOn(modules))
				read(SaturationModule, -m_saturation.reduction());
			else if (tapeMachineOn(modules))
				read(SaturationModule, -m_tape.reduction());
			break;
		case StripPlace::Limiter:
			// Only while its look-ahead counts in the channel's latency, so that it never delays a channel the
			// graph doesn't compensate for; a limiter that starts running does so afresh, unless it ran bypassed
			// to keep its look-ahead.
			if (block.lookAhead)
			{
				if (!m_limiterRuns)
					m_limiter.reset();
				m_limiter.setBypass(!settings.limiter.on);
				m_limiter.process(block.audio, block.channels, begin, end, block.measureFrom);
				if (settings.limiter.on)
					read(LimiterModule, -dsp::gainToDb(m_limiter.lowestGain()));
			}
			m_limiterRuns = block.lookAhead;
			break;
		}
	}

	void StripSections::processPost(const graph::EventBuffer& events, bool lookAhead, const StripOrder& order,
		float* const* audio, int channels, uint32_t frames, MeterPublication* meters, const graph::AudioBus* sideChain,
		int sideChainCount) noexcept
	{
		Block block{audio, channels, m_reductions.leaveOut(frames), lookAhead, sideChain, sideChainCount, {}};
		play(events, false, frames,
			[&](uint32_t begin, uint32_t end)
			{
				const bool first = m_freshPost;
				applyPost();
				if (first || (order != m_order && !ordered(lookAhead)))
				{
					m_order = order;
					m_orderGain.set(1.0, 0);
				}
				while (begin < end)
				{
					// Another order plays once what the modules made in the old one faded out.
					if (order != m_order && m_orderGain.target != 0.0)
						m_orderGain.set(0.0, m_switchFrames);
					const uint32_t until =
						m_orderGain.length != 0 ? std::min(end, begin + (m_orderGain.length - m_orderGain.done)) : end;
					for (const StripPlace place : m_order)
						processModule(place, block, begin, until);
					if (m_orderGain.length != 0)
						for (uint32_t i = begin; i < until; ++i)
						{
							const auto gain = static_cast<float>(m_orderGain.next());
							for (int c = 0; c < channels; ++c)
								audio[c][i] *= gain;
						}
					if (m_orderGain.length == 0 && m_orderGain.value == 0.0)
					{
						m_order = order;
						m_orderGain.set(1.0, m_switchFrames);
					}
					begin = until;
				}
			});
		for (size_t i = 0; i < m_late.size(); ++i) // one that no module asked for in a block starts from silence
			m_late.at(i).used = lookAhead && m_late.at(i).used && sideChainCount > static_cast<int>(i) &&
				isAfterLimiter(m_order, g_sideChainPlaces.at(i));
		// A module that is off at the block's end has no reading.
		const StripModules& modules = m_postValues.modules;
		const std::array<bool, StripReadingCount> on = {m_postValues.gate.on, m_postValues.compressor.on,
			m_postValues.limiter.on && lookAhead, deEsserOn(modules), saturationOn(modules) || tapeMachineOn(modules),
			m_postValues.gate.on};
		for (size_t i = 0; i < on.size(); ++i)
			if (!on[i])
				block.readings[i] = -1.0f;
		m_reductions.process(block.readings, frames - block.measureFrom, m_sampleRate, meters);
	}
}
