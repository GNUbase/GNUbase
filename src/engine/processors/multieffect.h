// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/dsp/biquad.h"
#include "engine/dsp/dsp.h"
#include "engine/dsp/reverb.h"
#include "engine/graph/processor.h"
#include "engine/processors/builtin.h"
#include "engine/processors/effects.h"
#include "engine/processors/modulation.h"

#include <array>
#include <atomic>
#include <cstdint>

// The multi-effect (#3361): six effect modules in a chain, each following its own drawn modulation curve. The
// curves are set by eight points across a cycle, which runs at a tempo-synced note value or a free rate, or is
// added to the envelope of a side-chain signal or triggered once by it. MIDI triggering is not there yet (#3427).
namespace gnubase::engine::processors::multi
{
	namespace detail = modulation::detail;

	class MultiEffect
	{
	public:
		enum GlobalParameter : uint8_t
		{
			Mix,
			Output,
			Trigger,
			SideChainMode,
			Threshold,
			Attack,
			Release,
			Sync,
			Rate,
			Note,
		};

		static constexpr int g_slots = 6;
		static constexpr int g_curvePoints = 8;
		static constexpr uint32_t g_moduleBase = 100;
		static constexpr uint32_t g_moduleParameters = 24;

		enum ModuleParameter : uint8_t
		{
			ModuleType,
			Bypass,
			ModuleMix,
			Target,
			Smooth,
			Point1,
			Point2,
			Point3,
			Point4,
			Point5,
			Point6,
			Point7,
			Point8,
			FilterType,
			FlangerFeedback,
			CompressorThreshold,
			CompressorRatio,
			CompressorAttack,
			CompressorRelease,
			CompressorMakeup,
			ReverbPredelay,
			ReverbDecay,
			ReverbSize,
			ReverbDamping,
		};

		enum ModuleTypeId : uint8_t
		{
			Off,
			Volume,
			Pan,
			Filter,
			Chorus,
			Flanger,
			Compressor,
			Reverb,
			Delay,
		};

		static constexpr uint32_t parameterId(int slot, ModuleParameter parameter)
		{
			return g_moduleBase + (static_cast<uint32_t>(slot) * g_moduleParameters) + static_cast<uint32_t>(parameter);
		}

		MultiEffect();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void setTransport(const graph::TransportBlock& transport) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;
		uint32_t tail() const { return m_tail.load(std::memory_order_relaxed); }

	private:
		struct Module
		{
			int type = Off;
			bool bypass = false;
			double mix = 1.0;
			int target = 0;
			double smoothMs = 0.0;
			std::array<double, g_curvePoints> points{};
			int filterType = 0;
			double feedback = 0.4;
			double thresholdDb = -20.0;
			double ratio = 4.0;
			double attackMs = 10.0;
			double releaseMs = 100.0;
			double makeupDb = 0.0;
			double predelayMs = 20.0;
			double decaySeconds = 2.0;
			double size = 50.0;
			double damping = 50.0;

			double smoothCoef = 0.0;
			double attackCoef = 0.0;
			double releaseCoef = 0.0;
			double curve = 0.5;
			double phase = 0.0;
			std::array<double, 2> feedbackState{};
			double reductionDb = 0.0;
			detail::DelayLine lines[2];
			detail::DesignMorph<1> design;
			bool designStarted = false;
			std::array<dsp::BiquadState, dsp::g_maxChannels> filterState{};
			uint64_t frame = 0;
			dsp::Reverb reverb;
		};

		void update() noexcept;
		void updateModule(Module& module) const noexcept;
		static void resetModule(Module& module) noexcept;
		static double evalCurve(const Module& module, double phase) noexcept;
		void applyModule(Module& module, float* const* audio, int count, uint32_t frame, double curve) const noexcept;

		double m_sampleRate = 48000.0;
		double m_mix = 1.0;
		double m_outputDb = 0.0;
		dsp::Smoothed m_mixSm{1.0};
		dsp::Smoothed m_outputSm{1.0};
		int m_trigger = 0;  // 0 Tempo, 1 Side-chain
		int m_sideMode = 0; // 0 Continuous, 1 1 Cycle
		double m_thresholdDb = -40.0;
		double m_thresholdLinear = 0.01;
		double m_attackMs = 5.0;
		double m_releaseMs = 100.0;
		double m_attackCoef = 0.0;
		double m_releaseCoef = 0.0;
		bool m_sync = true;
		int m_note = detail::g_defaultNote;
		double m_rateHz = 1.0;
		detail::Lfo m_lfo;
		double m_envelope = 0.0;
		double m_cyclePhase = 0.0;
		bool m_running = false;
		bool m_armed = true;
		size_t m_lineLength = 0;
		bool m_fresh = true;
		std::array<Module, g_slots> m_modules;
		std::atomic<uint32_t> m_tail{0};
	};

	using MultiEffectEffect = Effect<MultiEffect>;

	std::vector<ParameterInfo> multiEffectParameters();
	const std::vector<ProgramInfo>* multiEffectPrograms(const std::string& id);
}
