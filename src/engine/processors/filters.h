// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/dsp/biquad.h"
#include "engine/dsp/dsp.h"
#include "engine/graph/processor.h"
#include "engine/processors/builtin.h"
#include "engine/processors/effects.h"
#include "engine/processors/modulation.h"

#include <array>
#include <cstdint>
#include <vector>

// The filter effects (#3361): an auto filter, a dual low-pass/high-pass filter, a morphing filter, a wah and a
// 16-step pattern filter. Their DSP cores run sample by sample in Effect, so the block size changes nothing; the
// auto filter and the wah take a side-chain input, and the step filter follows the project position through the
// transport's segments and tempo map.
namespace gnubase::engine::processors::filters
{
	namespace detail
	{
		inline constexpr uint64_t g_designInterval = 16; // frames, counted from the last reset

		// The coefficients of a core's filter sections. A new design starts from the coefficients in use and glides to
		// it linearly over a number of frames, so parameter moves and discrete switches don't click. Sections not in
		// use hold the pass-through coefficients.
		template <size_t N> struct DesignMorph
		{
			std::array<dsp::Biquad, N> from{};
			std::array<dsp::Biquad, N> to{};
			double position = 0.0;
			double length = 0.0;

			bool active() const noexcept { return length > 0.0 && position < length; }
			bool switching() const noexcept { return length > static_cast<double>(g_designInterval); }
			std::array<dsp::Biquad, N> coefficients() const noexcept
			{
				std::array<dsp::Biquad, N> result = to;
				if (active())
				{
					const double t = position / length;
					for (size_t k = 0; k < N; ++k)
						result[k] = dsp::Biquad::between(from[k], to[k], t);
				}
				return result;
			}
			void snap(const std::array<dsp::Biquad, N>& design) noexcept
			{
				from = design;
				to = design;
				position = 0.0;
				length = 0.0;
			}
			void start(const std::array<dsp::Biquad, N>& design, double frames) noexcept
			{
				const std::array<dsp::Biquad, N> current = coefficients();
				if (current == design || frames <= 0.0)
				{
					snap(design);
					return;
				}
				from = current;
				to = design;
				position = 0.0;
				length = frames;
			}
			void advance() noexcept
			{
				if (!active())
					return;
				position += 1.0;
				if (position >= length)
				{
					from = to;
					position = 0.0;
					length = 0.0;
				}
			}
		};
	}

	class AutoFilter
	{
	public:
		enum Parameter : uint8_t
		{
			FilterType,
			Output,
			Resonance,
			Mode,
			Range,
			Frequency,
			Mix,
			Attack,
			Gate,
			Release,
		};

		AutoFilter();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;

	private:
		void update() noexcept;
		std::array<dsp::Biquad, 1> designFilter(double cutoff, double q) const noexcept;

		double m_sampleRate = 48000.0;
		int m_type = 0;
		double m_outputDb = 0.0;
		double m_resonance = 50.0;
		int m_mode = 0; // 0 Auto, 1 Manual
		double m_range = 7.0;
		double m_frequency = 1000.0;
		double m_mix = 1.0;
		double m_attackMs = 10.0;
		bool m_gate = false;
		double m_releaseMs = 200.0;
		dsp::Smoothed m_outputSm{1.0};
		dsp::Smoothed m_resonanceSm{50.0};
		dsp::Smoothed m_rangeSm{7.0};
		dsp::Smoothed m_frequencyLogSm{10.0};
		dsp::Smoothed m_mixSm{1.0};
		double m_attackCoef = 0.0;
		double m_releaseCoef = 0.0;
		double m_gateOpenCoef = 0.0;
		double m_envelope = 0.0;
		double m_gateGain = 1.0;
		std::array<dsp::BiquadState, dsp::g_maxChannels> m_state{};
		detail::DesignMorph<1> m_design;
		double m_designCutoff = 0.0;
		double m_designQ = 0.0;
		int m_designType = -1;
		uint64_t m_frame = 0;
		uint32_t m_morphFrames = 0;
		bool m_discrete = false;
		bool m_fresh = true;
	};

	class DualFilter
	{
	public:
		enum Parameter : uint8_t
		{
			Position,
			Resonance,
		};

		DualFilter();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept;

	private:
		void update() noexcept;
		void designAt(double position, double resonance) noexcept;

		double m_sampleRate = 48000.0;
		double m_position = 0.0;
		double m_resonance = 50.0;
		dsp::Smoothed m_positionSm{0.0};
		dsp::Smoothed m_resonanceSm{50.0};
		std::array<dsp::BiquadState, dsp::g_maxChannels> m_lowState{};
		std::array<dsp::BiquadState, dsp::g_maxChannels> m_highState{};
		detail::DesignMorph<2> m_design; // low pass, high pass
		double m_designLow = 0.0;
		double m_designHigh = 0.0;
		double m_designQ = 0.0;
		uint64_t m_frame = 0;
		bool m_fresh = true;
	};

	class MorphFilter
	{
	public:
		enum Parameter : uint8_t
		{
			FilterA,
			FilterB,
			Resonance,
			Frequency,
			Morph,
		};

		MorphFilter();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept;

	private:
		void update() noexcept;
		std::array<dsp::Biquad, 4> designFilters(double frequency, double qScale) const noexcept;

		double m_sampleRate = 48000.0;
		int m_filterA = 3;
		int m_filterB = 3;
		double m_resonance = 50.0;
		double m_frequency = 1000.0;
		double m_morph = 50.0;
		dsp::Smoothed m_resonanceSm{50.0};
		dsp::Smoothed m_frequencyLogSm{10.0};
		dsp::Smoothed m_morphSm{50.0};
		std::array<std::array<dsp::BiquadState, 2>, dsp::g_maxChannels> m_stateA{};
		std::array<std::array<dsp::BiquadState, 2>, dsp::g_maxChannels> m_stateB{};
		detail::DesignMorph<4> m_design; // A's two sections, B's two sections
		double m_designFrequency = 0.0;
		double m_designQScale = 0.0;
		int m_designA = -1;
		int m_designB = -1;
		uint64_t m_frame = 0;
		uint32_t m_morphFrames = 0;
		bool m_discrete = false;
		bool m_fresh = true;
	};

	class Wah
	{
	public:
		enum Parameter : uint8_t
		{
			Pedal,
			FreqLow,
			FreqHigh,
			WidthLow,
			WidthHigh,
			GainLow,
			GainHigh,
			Slope,
		};

		Wah();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;

	private:
		void update() noexcept;
		std::array<dsp::Biquad, 2> designFilter(double frequency, double q) const noexcept;

		double m_sampleRate = 48000.0;
		double m_pedal = 0.0;
		double m_freqLow = 400.0;
		double m_freqHigh = 2000.0;
		double m_widthLow = 50.0;
		double m_widthHigh = 50.0;
		double m_gainLow = 0.0;
		double m_gainHigh = 0.0;
		int m_slope = 1;
		dsp::Smoothed m_freqLowLog{8.643856189774724};   // log2(400)
		dsp::Smoothed m_freqHighLog{10.965784284662087}; // log2(2000)
		dsp::Smoothed m_widthLowSm{50.0};
		dsp::Smoothed m_widthHighSm{50.0};
		dsp::Smoothed m_gainLowSm{0.0};
		dsp::Smoothed m_gainHighSm{0.0};
		dsp::Smoothed m_pedalSm{0.0};
		double m_sideEnvelope = 0.0;
		std::array<std::array<dsp::BiquadState, 2>, dsp::g_maxChannels> m_state{};
		double m_sideAttackCoef = 0.0;
		double m_sideReleaseCoef = 0.0;
		detail::DesignMorph<2> m_design;
		double m_designFrequency = 0.0;
		double m_designQ = 0.0;
		int m_designSlope = -1;
		uint64_t m_frame = 0;
		uint32_t m_morphFrames = 0;
		bool m_discrete = false;
		bool m_fresh = true;
	};

	class StepFilter
	{
	public:
		enum Parameter : uint8_t
		{
			FilterType,
			FilterMode,
			Mix,
			BaseCutoff,
			CutoffRandom,
			BaseResonance,
			ResonanceRandom,
			Rate,
			Sync,
			HardClip,
			Glide,
			Output,
			Pattern,
			RateHz,
		};

		static constexpr uint32_t g_cutoffStepBase = 16;
		static constexpr uint32_t g_resonanceStepBase = g_cutoffStepBase + (8 * 16);
		static constexpr uint32_t g_parameterCount = g_resonanceStepBase + (8 * 16);
		static constexpr uint32_t cutoffStep(int pattern, int step)
		{
			return g_cutoffStepBase + (static_cast<uint32_t>(pattern) * 16) + static_cast<uint32_t>(step);
		}
		static constexpr uint32_t resonanceStep(int pattern, int step)
		{
			return g_resonanceStepBase + (static_cast<uint32_t>(pattern) * 16) + static_cast<uint32_t>(step);
		}

		StepFilter();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void setTransport(const graph::TransportBlock& transport) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept;

	private:
		void update() noexcept;
		std::array<dsp::Biquad, 1> designFilter(double cutoff, double q) const noexcept;

		double m_sampleRate = 48000.0;
		int m_type = 0;
		int m_mode = 0;
		double m_mix = 1.0;
		double m_baseCutoff = 1000.0;
		double m_cutoffRandom = 0.0;
		double m_baseResonance = 50.0;
		double m_resonanceRandom = 0.0;
		int m_rate = 4; // note value when synced
		double m_rateHz = 1.0;
		bool m_sync = true;
		double m_hardClip = 50.0;
		double m_glide = 0.0;
		double m_outputDb = 0.0;
		int m_pattern = 0;
		std::array<std::array<double, 16>, 8> m_cutoffSteps{};
		std::array<std::array<double, 16>, 8> m_resonanceSteps{};
		modulation::detail::Lfo m_lfo;
		dsp::Smoothed m_mixSm{1.0};
		dsp::Smoothed m_cutoffLogSm{10.0};
		dsp::Smoothed m_resonanceSm{50.0};
		dsp::Smoothed m_outputSm{1.0};
		dsp::Smoothed m_hardClipSm{50.0};
		dsp::Smoothed m_modernSm{0.0};
		std::array<dsp::BiquadState, dsp::g_maxChannels> m_state{};
		detail::DesignMorph<1> m_design;
		double m_designCutoff = 0.0;
		double m_designQ = 0.0;
		int m_designType = -1;
		int64_t m_randomCycle = 0;
		int m_randomPattern = -1;
		double m_randomCutoff = 0.0;
		double m_randomResonance = 0.0;
		uint64_t m_frame = 0;
		uint32_t m_morphFrames = 0;
		bool m_discrete = false;
		bool m_started = false;
		bool m_fresh = true;
	};

	// A very steep low-pass: 8 Butterworth sections (16 poles, 96 dB/oct) whose cutoff glides, with an optional
	// resampling stage that folds the high frequencies into the pass band.
	class SteepLowPass
	{
	public:
		enum Parameter : uint8_t
		{
			Frequency,
			Resample,
		};

		SteepLowPass();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept;

	private:
		void update() noexcept;
		std::array<dsp::Biquad, 8> designFilter(double cutoff) const noexcept;

		double m_sampleRate = 48000.0;
		double m_frequency = 1000.0;
		bool m_resample = false;
		dsp::Smoothed m_frequencyLogSm{9.965784284662087};
		dsp::Smoothed m_resampleSm{0.0};
		std::array<std::array<dsp::BiquadState, 8>, dsp::g_maxChannels> m_state{};
		detail::DesignMorph<8> m_design;
		double m_designCutoff = 0.0;
		std::array<double, dsp::g_maxChannels> m_held{};
		std::array<uint32_t, dsp::g_maxChannels> m_holdCounter{};
		uint64_t m_frame = 0;
		bool m_fresh = true;
	};

	using AutoFilterEffect = Effect<AutoFilter>;
	using DualFilterEffect = Effect<DualFilter>;
	using MorphFilterEffect = Effect<MorphFilter>;
	using WahEffect = Effect<Wah>;
	using StepFilterEffect = Effect<StepFilter>;
	using SteepLowPassEffect = Effect<SteepLowPass>;

	std::vector<ParameterInfo> autoFilterParameters();
	std::vector<ParameterInfo> dualFilterParameters();
	std::vector<ParameterInfo> morphFilterParameters();
	std::vector<ParameterInfo> wahParameters();
	std::vector<ParameterInfo> stepFilterParameters();
	std::vector<ParameterInfo> steepLowPassParameters();

	// The factory presets of the filter effects, or nullptr for any other id.
	const std::vector<ProgramInfo>* filterPrograms(const std::string& id);
}
