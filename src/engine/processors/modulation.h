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

// The modulation effects: chorus, two-stage chorus, flanger, phaser, tremolo, chopper, vibrato and auto pan. Their
// DSP cores run sample by sample in Effect, so the block size changes nothing; tempo sync follows the project
// position and tempo map, and a side-chain input drives the modulation from its envelope above the threshold.
namespace gnubase::engine::processors::modulation
{
	namespace detail
	{
		inline constexpr int g_defaultNote = 10; // 1/4
		inline constexpr double g_maxDelaySeconds = 0.25;
		inline constexpr int g_apStages = 4;

		// A ring buffer with fractional read, allocated in prepare.
		struct DelayLine
		{
			std::vector<float> buffer;
			size_t write = 0;

			void allocate(size_t length);
			void clear() noexcept;
			// The sample `delay` samples ago (1: the last one), between samples read with cubic interpolation.
			float read(double delay) const noexcept;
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

	using ChorusEffect = Effect<Chorus>;
	using TwoStageChorusEffect = Effect<TwoStageChorus>;
	using FlangerEffect = Effect<Flanger>;
	using PhaserEffect = Effect<Phaser>;
	using TremoloEffect = Effect<Tremolo>;
	using ChopperEffect = Effect<Chopper>;
	using VibratoEffect = Effect<Vibrato>;
	using AutoPanEffect = Effect<AutoPan>;

	std::vector<ParameterInfo> chorusParameters();
	std::vector<ParameterInfo> twoStageChorusParameters();
	std::vector<ParameterInfo> flangerParameters();
	std::vector<ParameterInfo> phaserParameters();
	std::vector<ParameterInfo> tremoloParameters();
	std::vector<ParameterInfo> chopperParameters();
	std::vector<ParameterInfo> vibratoParameters();
	std::vector<ParameterInfo> autoPanParameters();

	// The factory presets of the modulation effects, or nullptr for any other id.
	const std::vector<ProgramInfo>* modulationPrograms(const std::string& id);
}
