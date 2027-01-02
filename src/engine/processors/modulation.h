// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/dsp/biquad.h"
#include "engine/dsp/dsp.h"
#include "engine/graph/processor.h"
#include "engine/processors/builtin.h"
#include "engine/processors/effects.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

namespace gnubase::time
{
	class TempoMap;
}

// The modulation effects: chorus, two-stage chorus, flanger, phaser, tremolo, chopper, vibrato, auto pan, rotary
// speaker, ring modulator, detuned voices, frequency shifter and metallic comb. Their DSP cores run sample by sample in
// Effect, so the block size changes nothing; tempo sync follows the project position and tempo map, and a side-chain
// input drives the modulation from its envelope above the threshold.
namespace gnubase::engine::processors::modulation
{
	namespace detail
	{
		inline constexpr int g_defaultNote = 10; // 1/4
		inline constexpr double g_maxDelaySeconds = 0.25;
		inline constexpr int g_apStages = 4;
		inline constexpr uint64_t g_designInterval = 16; // frames, counted from the last reset

		// A ring buffer with fractional read, allocated in prepare.
		struct DelayLine
		{
			std::vector<float> buffer;
			size_t write = 0;

			void allocate(size_t length);
			void clear() noexcept;
			// The sample `delay` samples ago (1: the last one), between samples read with cubic interpolation.
			float read(double delay) const noexcept;
			// The same with linear interpolation.
			float readLinear(double delay) const noexcept;
			void push(float sample) noexcept;
		};

		// Keeps a modulation jump from clicking: the difference between where the modulation was and where it jumps
		// to is added to the new value and runs out over g_smoothingSeconds.
		struct JumpSmoother
		{
			double offset = 0.0;
			double last = 0.0;
			double coefficient = 0.0;
			bool started = false;

			void prepare(double sampleRate) noexcept;
			void reset() noexcept;
			double next(double target, bool jump) noexcept;
		};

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

		// Free-running or tempo-synced LFO phase. Synced and playing, the phase comes from the project position
		// through the transport's segments and tempo map, so a render is the same wherever it starts and follows
		// tempo changes and ramps; free while playing it starts from the project position and counts on from there.
		struct Lfo
		{
			double sampleRate = 48000.0;
			double rateHz = 1.0;
			double tempo = 120.0;
			int note = g_defaultNote;
			int factor = 1;
			bool sync = false;
			bool playing = false;
			int64_t position = 0;
			const graph::TransportSegment* segments = nullptr;
			size_t segmentCount = 0;
			const gnubase::time::TempoMap* tempoMap = nullptr;
			double cycles = 0.0;
			int64_t lastPosition = 0;
			bool hadPosition = false;
			bool started = false;
			bool jumped = false;

			void prepare(double sampleRate) noexcept;
			void reset() noexcept;
			void setRate(double hz, bool sync, int note) noexcept;
			void setFactor(int factorValue) noexcept;
			void setTransport(const graph::TransportBlock& transport) noexcept;
			// The cycles of the current sample, at this frame offset in the block; jumped tells whether the phase
			// jumped since the previous sample (a cycle jump, a locate or playback starting).
			double next(uint32_t offset) noexcept;
			// The current cycle's length in seconds, for the square wave's edges.
			double periodSeconds() const noexcept;
			// The square wave's edge width as a share of a cycle: 2 ms, at most a quarter of the cycle.
			double squareEdge() const noexcept;
		};

		// Waveforms for lfoValue: bipolar -1 to 1. Square edges take edge (a share of the cycle) each.
		enum class Waveform : uint8_t
		{
			Sine,
			Triangle,
			Square,
			RandomOneShot,
			RandomContinuous,
		};
		double lfoValue(int waveform, double cycles, double offset, uint64_t seed, double edge = 0.0) noexcept;

		// The side-chain's envelope follower per channel: its level and the blend from the LFO to it, 0 to 1, which
		// glides to 1 while the envelope is above the threshold and back to 0 over the release.
		struct SideChain
		{
			double threshold = 0.01;
			double attack = 0.0;
			double release = 0.0;
			double rise = 0.0;
			double fall = 0.0;
			double smooth = 0.0;
			std::array<double, dsp::g_maxChannels> envelope{};
			std::array<double, dsp::g_maxChannels> smoothed{};
			std::array<double, dsp::g_maxChannels> blend{};

			void prepare(double sampleRate) noexcept;
			void reset() noexcept;
			void setThreshold(double db) noexcept;
			// The blend for this channel, with its smoothed envelope level in level (0 to 1). Without a side-chain
			// routed it follows silence, so that its ducking runs out instead of jumping back later.
			double next(const float* const* sideChain, int sideChainChannels, int channel, bool routed, uint32_t frame,
				double& level) noexcept;
		};

		// The Lo and Hi filters of the effect signal, first-order high pass and low pass. Their frequencies glide in
		// octaves over g_smoothingSeconds and are designed anew every few frames, as the equalizer's do.
		struct WetFilter
		{
			double sampleRate = 48000.0;
			dsp::Smoothed lowOctaves{std::log2(20.0), 1e-9};
			dsp::Smoothed highOctaves{std::log2(20000.0), 1e-9};
			dsp::Biquad lowCut;
			dsp::Biquad highCut;
			std::array<dsp::BiquadState, dsp::g_maxChannels> lowState;
			std::array<dsp::BiquadState, dsp::g_maxChannels> highState;
			uint64_t frame = 0;

			void prepare(double sampleRate) noexcept;
			void setFrequencies(double lowHz, double highHz, bool glide) noexcept;
			void reset() noexcept;
			void advance() noexcept;
			double process(int channel, double x) noexcept;
			void design() noexcept;
		};

		// How long a feedback delay rings: repeats until 90 dB down, as dsp::Delay::update computes it.
		uint32_t tailFrames(double feedback, double longestFrames) noexcept;
	}

	// One chorus stage, or two cascaded stages that are independent.
	template <int Stages> class ChorusCore
	{
	public:
		enum Parameter : uint8_t
		{
			Delay,
			Width,
			Spatial,
			Mix,
			Rate,
			Sync,
			Note,
			Waveform,
			LoFilter,
			HiFilter,
			Threshold,
		};

		ChorusCore();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void setTransport(const graph::TransportBlock& transport) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;
		uint32_t tail() const { return m_tail.load(std::memory_order_relaxed); }

	private:
		void update() noexcept;

		std::atomic<uint32_t> m_tail{0};
		double m_sampleRate = 48000.0;
		double m_delayMs = 10.0;
		double m_width = 0.5;
		double m_spatial = 0.5;
		double m_mix = 0.5;
		double m_rateHz = 0.5;
		bool m_sync = false;
		int m_note = detail::g_defaultNote;
		int m_waveform = 0;
		double m_loHz = 20.0;
		double m_hiHz = 20000.0;
		double m_thresholdDb = -40.0;
		std::array<detail::Lfo, static_cast<size_t>(Stages)> m_lfo;
		detail::SideChain m_sideChain;
		detail::WetFilter m_filter;
		dsp::Smoothed m_delaySm{10.0};
		dsp::Smoothed m_widthSm{0.5};
		dsp::Smoothed m_spatialSm{0.5};
		dsp::Smoothed m_mixSm{0.5};
		std::array<std::array<detail::JumpSmoother, 2>, static_cast<size_t>(Stages)> m_jump;
		std::array<std::array<detail::DelayLine, 2>, static_cast<size_t>(Stages)> m_lines;
		size_t m_length = 0;
		bool m_jumpPending = false;
		bool m_fresh = true;
	};

	using Chorus = ChorusCore<1>;
	using TwoStageChorus = ChorusCore<2>;

	class Flanger
	{
	public:
		enum Parameter : uint8_t
		{
			Delay,
			Feedback,
			Mode,
			Rate,
			Sync,
			Note,
			Manual,
			Spatial,
			Mix,
			LoRange,
			HiRange,
			Waveform,
			LoFilter,
			HiFilter,
			Threshold,
		};

		Flanger();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void setTransport(const graph::TransportBlock& transport) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;
		uint32_t tail() const { return m_tail.load(std::memory_order_relaxed); }

	private:
		void update() noexcept;

		std::atomic<uint32_t> m_tail{0};
		double m_sampleRate = 48000.0;
		double m_delayMs = 1.0;
		double m_feedback = 0.5;
		int m_mode = 0;
		double m_rateHz = 0.2;
		bool m_sync = false;
		int m_note = detail::g_defaultNote;
		double m_manual = 0.0;
		double m_spatial = 0.5;
		double m_mix = 0.5;
		double m_loRange = 100.0;
		double m_hiRange = 8000.0;
		int m_waveform = 0;
		double m_loHz = 20.0;
		double m_hiHz = 20000.0;
		double m_thresholdDb = -40.0;
		detail::Lfo m_lfo;
		detail::SideChain m_sideChain;
		detail::WetFilter m_filter;
		dsp::Smoothed m_delaySm{1.0};
		dsp::Smoothed m_feedbackSm{0.5};
		dsp::Smoothed m_manualSm{0.0};
		dsp::Smoothed m_spatialSm{0.5};
		dsp::Smoothed m_mixSm{0.5};
		dsp::Smoothed m_loSweepSm{5.0};
		dsp::Smoothed m_hiSweepSm{0.0625};
		std::array<detail::JumpSmoother, 2> m_jump;
		std::array<detail::DelayLine, 2> m_lines;
		size_t m_length = 0;
		bool m_jumpPending = false;
		bool m_fresh = true;
	};

	class Phaser
	{
	public:
		enum Parameter : uint8_t
		{
			Feedback,
			Width,
			Mode,
			Rate,
			Sync,
			Note,
			Manual,
			Spatial,
			Mix,
			LoFilter,
			HiFilter,
			Threshold,
		};

		Phaser();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void setTransport(const graph::TransportBlock& transport) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;
		uint32_t tail() const { return m_tail.load(std::memory_order_relaxed); }

	private:
		void update() noexcept;

		std::atomic<uint32_t> m_tail{0};
		double m_sampleRate = 48000.0;
		double m_feedback = 0.5;
		double m_width = 0.5;
		int m_mode = 0;
		double m_rateHz = 0.5;
		bool m_sync = false;
		int m_note = detail::g_defaultNote;
		double m_manual = 0.0;
		double m_spatial = 0.5;
		double m_mix = 0.5;
		double m_loHz = 20.0;
		double m_hiHz = 20000.0;
		double m_thresholdDb = -40.0;
		detail::Lfo m_lfo;
		detail::SideChain m_sideChain;
		detail::WetFilter m_filter;
		dsp::Smoothed m_feedbackSm{0.5};
		dsp::Smoothed m_widthSm{0.5};
		dsp::Smoothed m_manualSm{0.0};
		dsp::Smoothed m_spatialSm{0.5};
		dsp::Smoothed m_mixSm{0.5};
		std::array<std::array<double, detail::g_apStages>, 2> m_state{};
		std::array<double, 2> m_feedbackState{};
		std::array<detail::JumpSmoother, 2> m_jump;
		bool m_jumpPending = false;
		bool m_fresh = true;
	};

	class Tremolo
	{
	public:
		enum Parameter : uint8_t
		{
			Rate,
			Sync,
			Note,
			Depth,
			Spatial,
			Output,
			Threshold,
		};

		Tremolo();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void setTransport(const graph::TransportBlock& transport) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;

	private:
		void update() noexcept;

		double m_sampleRate = 48000.0;
		double m_rateHz = 5.0;
		bool m_sync = false;
		int m_note = detail::g_defaultNote;
		double m_depth = 0.5;
		double m_spatial = 0.0;
		double m_outputDb = 0.0;
		double m_thresholdDb = -40.0;
		detail::Lfo m_lfo;
		detail::SideChain m_sideChain;
		dsp::Smoothed m_depthSm{0.5};
		dsp::Smoothed m_spatialSm{0.0};
		dsp::Smoothed m_outputSm{1.0};
		std::array<detail::JumpSmoother, 2> m_jump;
		bool m_jumpPending = false;
		bool m_fresh = true;
	};

	class Chopper
	{
	public:
		enum Parameter : uint8_t
		{
			Waveform,
			Depth,
			Sync,
			Speed,
			Note,
			Mono,
			Mix,
		};

		Chopper();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void setTransport(const graph::TransportBlock& transport) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;

	private:
		void update() noexcept;

		double m_sampleRate = 48000.0;
		int m_waveform = 0;
		double m_depth = 0.5;
		bool m_sync = false;
		double m_speedHz = 5.0;
		int m_note = detail::g_defaultNote;
		bool m_mono = false;
		double m_mix = 0.5;
		detail::Lfo m_lfo;
		dsp::Smoothed m_depthSm{0.5};
		dsp::Smoothed m_mixSm{0.5};
		std::array<detail::JumpSmoother, 2> m_jump;
		bool m_jumpPending = false;
		bool m_fresh = true;
	};

	class Vibrato
	{
	public:
		enum Parameter : uint8_t
		{
			Depth,
			Rate,
			Sync,
			Note,
			Spatial,
			Threshold,
		};

		Vibrato();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void setTransport(const graph::TransportBlock& transport) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;
		uint32_t latency() const { return m_baseFrames; }
		uint32_t tail() const { return m_tail.load(std::memory_order_relaxed); }

	private:
		void update() noexcept;

		std::atomic<uint32_t> m_tail{0};
		double m_sampleRate = 48000.0;
		double m_depth = 0.5;
		double m_rateHz = 5.0;
		bool m_sync = false;
		int m_note = detail::g_defaultNote;
		double m_spatial = 0.0;
		double m_thresholdDb = -40.0;
		detail::Lfo m_lfo;
		detail::SideChain m_sideChain;
		dsp::Smoothed m_depthSm{0.5};
		dsp::Smoothed m_spatialSm{0.0};
		std::array<detail::JumpSmoother, 2> m_jump;
		std::array<detail::DelayLine, dsp::g_maxChannels> m_lines;
		size_t m_length = 0;
		uint32_t m_baseFrames = 0;
		bool m_jumpPending = false;
		bool m_fresh = true;
	};

	class AutoPan
	{
	public:
		enum Parameter : uint8_t
		{
			Waveform,
			Phase,
			Factor,
			Rate,
			Sync,
			Note,
			Link,
			Width,
			Smooth,
			Threshold,
		};

		AutoPan();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void setTransport(const graph::TransportBlock& transport) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;

	private:
		void update() noexcept;

		double m_sampleRate = 48000.0;
		int m_waveform = 0;
		double m_phase = 0.0;
		int m_factor = 1;
		double m_rateHz = 0.5;
		bool m_sync = false;
		int m_note = detail::g_defaultNote;
		bool m_link = false;
		double m_width = 0.5;
		double m_smooth = 0.0;
		double m_thresholdDb = -40.0;
		detail::Lfo m_lfo;
		detail::SideChain m_sideChain;
		dsp::Smoothed m_widthSm{0.5};
		std::array<detail::JumpSmoother, 2> m_jump;
		double m_smoothCoefficient = 1.0;
		double m_smoothed = 0.0;
		bool m_smoothedInit = false;
		bool m_jumpPending = false;
		bool m_fresh = true;
	};

	// A rotating speaker cabinet: two rotors (horn and bass) turn at a slow or fast speed, with acceleration, a
	// crossover, overdrive, microphone angle, phase and distance, and amplitude and frequency modulation.
	class RotarySpeaker
	{
	public:
		enum Parameter : uint8_t
		{
			Speed,
			SpeedMod,
			SpeedMode,
			Overdrive,
			Crossover,
			HornSlow,
			HornFast,
			HornAccel,
			HornAmp,
			HornFreq,
			BassSlow,
			BassFast,
			BassAccel,
			BassAmp,
			BassLevel,
			MicPhase,
			MicAngle,
			MicDistance,
			Output,
			Mix,
		};

		RotarySpeaker();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept;
		uint32_t tail() const { return m_tail.load(std::memory_order_relaxed); }

	private:
		void update() noexcept;
		double hornTarget() const noexcept;
		double bassTarget() const noexcept;

		std::atomic<uint32_t> m_tail{0};
		double m_sampleRate = 48000.0;
		int m_speed = 1;
		double m_speedMod = 0.0;
		int m_speedMode = 0;
		double m_overdrive = 15.0;
		double m_crossover = 800.0;
		double m_hornSlow = 0.8;
		double m_hornFast = 6.5;
		double m_hornAccel = 0.5;
		double m_hornAmp = 50.0;
		double m_hornFreq = 50.0;
		double m_bassSlow = 0.7;
		double m_bassFast = 5.5;
		double m_bassAccel = 0.4;
		double m_bassAmp = 40.0;
		double m_bassLevelDb = 0.0;
		double m_micPhase = 50.0;
		double m_micAngle = 120.0;
		double m_micDistance = 12.0;
		double m_outputDb = 0.0;
		double m_mix = 1.0;
		dsp::Smoothed m_overdriveSm{0.15};
		dsp::Smoothed m_crossoverCoefSm{0.0};
		dsp::Smoothed m_hornAmpSm{50.0};
		dsp::Smoothed m_hornFreqSm{50.0};
		dsp::Smoothed m_bassAmpSm{40.0};
		dsp::Smoothed m_bassLevelSm{1.0};
		dsp::Smoothed m_micPhaseSm{50.0};
		dsp::Smoothed m_micAngleSm{120.0};
		dsp::Smoothed m_micDistanceSm{12.0};
		dsp::Smoothed m_outputSm{1.0};
		dsp::Smoothed m_mixSm{1.0};
		double m_hornAccelCoef = 0.0;
		double m_bassAccelCoef = 0.0;
		double m_hornSpeed = 0.0;
		double m_bassSpeed = 0.0;
		double m_hornPhase = 0.0;
		double m_bassPhase = 0.0;
		std::array<std::array<double, 2>, 2> m_lowState{};
		std::array<std::array<double, 2>, 2> m_highState{};
		std::array<detail::DelayLine, 2> m_lines;
		size_t m_length = 0;
		bool m_fresh = true;
	};

	// A ring modulator: an oscillator multiplies the input, its frequency set by Frequency, Range, an envelope
	// follower and an LFO, with an optional roll-off low pass on the oscillator waveform and a per-channel LFO
	// inversion for stereo.
	class RingModulator
	{
	public:
		enum Parameter : uint8_t
		{
			Waveform,
			LfoAmount,
			EnvAmount,
			Frequency,
			RollOff,
			Range,
			LfoWaveform,
			LfoSpeed,
			LfoEnvAmount,
			Invert,
			Attack,
			Decay,
			Lock,
			Mix,
			Output,
		};

		RingModulator();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept;

	private:
		void update() noexcept;

		double m_sampleRate = 48000.0;
		int m_waveform = 1;
		double m_lfoAmount = 0.0;
		double m_envAmount = 0.0;
		double m_frequency = 50.0;
		double m_rollOff = 0.0;
		int m_range = 1;
		int m_lfoWaveform = 1;
		double m_lfoSpeed = 1.0;
		double m_lfoEnvAmount = 0.0;
		bool m_invert = false;
		double m_attackMs = 5.0;
		double m_decayMs = 100.0;
		bool m_lock = true;
		double m_mix = 1.0;
		double m_outputDb = 0.0;
		dsp::Smoothed m_lfoAmountSm{0.0};
		dsp::Smoothed m_envAmountSm{0.0};
		dsp::Smoothed m_frequencySm{50.0};
		dsp::Smoothed m_rollOffSm{0.0};
		dsp::Smoothed m_lfoSpeedSm{1.0};
		dsp::Smoothed m_lfoEnvAmountSm{0.0};
		dsp::Smoothed m_mixSm{1.0};
		dsp::Smoothed m_outputSm{1.0};
		double m_attackCoef = 0.0;
		double m_decayCoef = 0.0;
		std::array<double, 2> m_envelope{};
		double m_lockedEnvelope = 0.0;
		double m_lfoPhase = 0.0;
		std::array<double, 2> m_oscPhase{};
		std::array<double, 2> m_rollState{};
		std::array<detail::JumpSmoother, 2> m_jump;
		bool m_jumpPending = false;
		bool m_fresh = true;
	};

	// Detuned voices: up to four delayed voices, each detuned and delayed by its own relative amount, spread across
	// the stereo spectrum, with optional humanize modulation of detune and delay and a natural or linear pitch read.
	class DetunedVoices
	{
	public:
		enum Parameter : uint8_t
		{
			Voices,
			Detune1,
			Detune2,
			Detune3,
			Detune4,
			Delay1,
			Delay2,
			Delay3,
			Delay4,
			Detune,
			Natural,
			HumanizeDetune,
			StaticDetune,
			Mix,
			Spatial,
			Output,
			Delay,
			HumanizeDelay,
			StaticDelay,
		};

		DetunedVoices();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept;
		uint32_t tail() const { return m_tail.load(std::memory_order_relaxed); }

	private:
		void update() noexcept;

		std::atomic<uint32_t> m_tail{0};
		double m_sampleRate = 48000.0;
		int m_voices = 2;
		std::array<double, 4> m_detuneRelative{{20.0, -20.0, 35.0, -35.0}};
		std::array<double, 4> m_delayRelative{{20.0, 50.0, 75.0, 100.0}};
		double m_detune = 30.0;
		double m_delay = 30.0;
		double m_humanizeDetune = 0.0;
		double m_humanizeDelay = 0.0;
		bool m_natural = false;
		bool m_staticDetune = true;
		bool m_staticDelay = true;
		double m_mix = 50.0;
		double m_spatial = 50.0;
		double m_outputDb = 0.0;
		dsp::Smoothed m_detuneSm{30.0};
		dsp::Smoothed m_delaySm{30.0};
		dsp::Smoothed m_humanizeDetuneSm{0.0};
		dsp::Smoothed m_humanizeDelaySm{0.0};
		dsp::Smoothed m_mixSm{50.0};
		dsp::Smoothed m_outputSm{1.0};
		dsp::Smoothed m_normSm{0.7071067811865476};
		std::array<dsp::Smoothed, 4> m_detuneRelativeSm;
		std::array<dsp::Smoothed, 4> m_delayRelativeSm;
		std::array<dsp::Smoothed, 4> m_voiceSm;
		std::array<dsp::Smoothed, 4> m_panSm;
		std::array<double, 4> m_phase{};
		std::array<detail::DelayLine, 2> m_lines;
		std::array<detail::JumpSmoother, 4> m_modeJump;
		std::array<detail::JumpSmoother, 4> m_humanizeDetuneJump;
		std::array<detail::JumpSmoother, 4> m_humanizeDelayJump;
		std::array<bool, 4> m_wasDirect{};
		bool m_detuneJumpPending = false;
		bool m_delayJumpPending = false;
		size_t m_length = 0;
		uint64_t m_frame = 0;
		bool m_fresh = true;
	};

	// A frequency shifter: shifts every frequency of the input by Shift Hz with a windowed Hilbert FIR, feedback
	// around it, and a mix between the delayed dry signal and the shifted one.
	class FrequencyShifter
	{
	public:
		enum Parameter : uint8_t
		{
			Shift,
			Feedback,
			Mix,
		};

		static constexpr int g_taps = 127;
		static constexpr int g_center = g_taps / 2;
		static constexpr size_t g_history = 256;

		FrequencyShifter();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept;
		static uint32_t latency() { return static_cast<uint32_t>(g_center); }
		uint32_t tail() const { return m_tail.load(std::memory_order_relaxed); }

	private:
		void update() noexcept;

		std::atomic<uint32_t> m_tail{0};
		double m_sampleRate = 48000.0;
		double m_shift = 100.0;
		double m_feedback = 0.0;
		double m_mix = 100.0;
		dsp::Smoothed m_shiftSm{100.0};
		dsp::Smoothed m_feedbackSm{0.0};
		dsp::Smoothed m_mixSm{100.0};
		std::array<double, g_taps> m_hilbert{};
		std::array<std::array<double, g_history>, 2> m_history{};
		size_t m_write = 0;
		std::array<double, 2> m_feedbackState{};
		double m_phase = 0.0;
		bool m_fresh = true;
	};

	// A metallic comb filter: a feedback delay tuned by Tone, damped by a resonant band pass whose Sharpness sets its
	// width, with the delay swept by an LFO or tempo-synced, optional mono output and mix.
	class MetallicComb
	{
	public:
		enum Parameter : uint8_t
		{
			Mix,
			Modulation,
			Speed,
			Sync,
			Note,
			Mono,
			Feedback,
			Sharpness,
			Tone,
			Output,
		};

		MetallicComb();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void setTransport(const graph::TransportBlock& transport) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept;
		uint32_t tail() const { return m_tail.load(std::memory_order_relaxed); }

	private:
		void update() noexcept;
		std::array<dsp::Biquad, 1> designFilter(double frequency, double q) const noexcept;

		std::atomic<uint32_t> m_tail{0};
		double m_sampleRate = 48000.0;
		double m_mix = 50.0;
		bool m_modulation = true;
		double m_speed = 0.5;
		bool m_sync = false;
		int m_note = detail::g_defaultNote;
		bool m_mono = false;
		double m_feedback = 50.0;
		double m_sharpness = 50.0;
		double m_tone = 440.0;
		double m_outputDb = 0.0;
		detail::Lfo m_lfo;
		dsp::Smoothed m_mixSm{50.0};
		dsp::Smoothed m_feedbackSm{0.5};
		dsp::Smoothed m_sharpnessSm{0.5};
		dsp::Smoothed m_toneLogSm{8.78135971352466};
		dsp::Smoothed m_outputSm{1.0};
		dsp::Smoothed m_modulationSm{1.0};
		dsp::Smoothed m_monoSm{0.0};
		std::array<detail::JumpSmoother, 2> m_delayJump;
		std::array<detail::DelayLine, 2> m_lines;
		std::array<dsp::BiquadState, 2> m_state{};
		detail::DesignMorph<1> m_design;
		double m_designFrequency = 0.0;
		double m_designQ = 0.0;
		uint64_t m_frame = 0;
		size_t m_length = 0;
		bool m_jumpPending = false;
		bool m_fresh = true;
	};

	using ChorusEffect = Effect<Chorus>;
	using TwoStageChorusEffect = Effect<TwoStageChorus>;
	using FlangerEffect = Effect<Flanger>;
	using PhaserEffect = Effect<Phaser>;
	using TremoloEffect = Effect<Tremolo>;
	using ChopperEffect = Effect<Chopper>;
	using VibratoEffect = Effect<Vibrato>;
	using AutoPanEffect = Effect<AutoPan>;
	using RotarySpeakerEffect = Effect<RotarySpeaker>;
	using RingModulatorEffect = Effect<RingModulator>;
	using DetunedVoicesEffect = Effect<DetunedVoices>;
	using FrequencyShifterEffect = Effect<FrequencyShifter>;
	using MetallicCombEffect = Effect<MetallicComb>;

	std::vector<ParameterInfo> chorusParameters();
	std::vector<ParameterInfo> twoStageChorusParameters();
	std::vector<ParameterInfo> flangerParameters();
	std::vector<ParameterInfo> phaserParameters();
	std::vector<ParameterInfo> tremoloParameters();
	std::vector<ParameterInfo> chopperParameters();
	std::vector<ParameterInfo> vibratoParameters();
	std::vector<ParameterInfo> autoPanParameters();
	std::vector<ParameterInfo> rotarySpeakerParameters();
	std::vector<ParameterInfo> ringModulatorParameters();
	std::vector<ParameterInfo> detunedVoicesParameters();
	std::vector<ParameterInfo> frequencyShifterParameters();
	std::vector<ParameterInfo> metallicCombParameters();

	// The factory presets of the modulation effects, or nullptr for any other id.
	const std::vector<ProgramInfo>* modulationPrograms(const std::string& id);
}
