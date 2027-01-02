// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/dsp/biquad.h"
#include "engine/dsp/dsp.h"
#include "engine/dsp/dynamics.h"
#include "engine/dsp/equalizer.h"

#include <array>
#include <cstdint>
#include <vector>

// The channel strip's tube and vintage compressor, its detection filter, de-esser and saturation (#3370, reference
// manual pp. 482-487). Its other modules are the cores of the built-in effects: dynamics.h, equalizer.h and chains.h.
namespace gnubase::engine::dsp
{
	// What a strip's gate or compressor detects: its own input or a side-chain input, both through a filter while that
	// is on, which Listen plays instead of the processor's output (reference manual pp. 482, 506).
	class StripDetector
	{
	public:
		enum Parameter : uint8_t
		{
			On,        // 0 or 1: the filter
			Type,      // 0 low-pass, 1 band-pass, 2 high-pass
			Frequency, // Hz, 25 to 20000
			Q,         // 0.1 to 12
			Listen,    // 0 or 1
		};

		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;

		// Filters what the processor detects, before that changes it. Returns its channels, as the processors take them
		// as their side-chain input: the filter's, or while that is off the signal's own.
		const float* const* filter(const float* const* signal, int channels, uint32_t begin, uint32_t end) noexcept;
		// Plays them instead of the processor's output while Listen is on.
		void listen(float* const* audio, int channels, uint32_t begin, uint32_t end) noexcept;

	private:
		void update() noexcept;

		double m_sampleRate = 48000.0;
		bool m_on = false;
		int m_type = 1;
		double m_frequency = 500.0;
		double m_q = 1.0;
		bool m_listens = false;
		Smoothed m_listen{0.0};
		Biquad m_filter;
		std::array<BiquadState, g_maxChannels> m_states{};
		std::vector<float> m_samples; // g_maxChannels channels of a block
		std::array<float*, g_maxChannels> m_channels{};
		bool m_fresh = true; // nothing processed since the last reset: parameters apply at once
	};

	// A compressor as of old hardware (reference manual pp. 483-484): its threshold is fixed, and the input gain pushes
	// the signal over it. Behind it, a tube's curve, the output gain and a mix with the input.
	class DrivenCompressor
	{
	public:
		enum Parameter : uint8_t
		{
			Input,  // dB, -24 to 48
			Output, // dB, -48 to 24
			Ratio,  // as Compressor's, from here to Punch
			Attack,
			Release,
			AutoReleaseOn,
			Punch,
			Drive, // dB, 0 to 24: how far the tube's curve bends the signal, 0 not at all; half of it is heard as gain
			Character, // %, 0 to 100: how much of the lows the curve leaves alone and how many overtones the highs get
			Mix,       // %, 0 to 100: the compressed signal's share
		};

		static constexpr double g_threshold = -20.0; // dB

		explicit DrivenCompressor(double knee); // dB, the compressor's
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;

		// As Compressor's.
		double strongestReduction() const { return m_compressor.strongestReduction(); }

	private:
		// A channel's sample through the tube's curve, which g bends; gain is what quiet samples get.
		double bend(size_t channel, double x, double g, double gain, double character) noexcept;

		Compressor m_compressor;
		uint32_t m_maxFrames = 0;
		Smoothed m_input{0.0, 1e-4}; // dB
		Smoothed m_output{0.0, 1e-4};
		Smoothed m_drive{0.0, 1e-4};
		Smoothed m_character{0.0};
		Smoothed m_mix{1.0};
		double m_lowCoefficient = 0.0; // of the one-pole filters that split the lows and the highs off
		double m_highCoefficient = 0.0;
		double m_blockCoefficient = 0.0;
		struct Tube
		{
			double low = 0.0;
			double belowHigh = 0.0;
			double blockIn = 0.0; // the DC blocker's
			double blockOut = 0.0;
		};
		std::array<Tube, g_maxChannels> m_tubes{};
		std::vector<float> m_dry; // g_maxChannels channels of a block
		bool m_fresh = true;      // nothing processed since the last reset: parameters apply at once
	};

	// Lowers a band of the signal while that band gets loud: a bell over the band whose gain is the share of what is
	// above the threshold that the reduction takes away. The channels are linked, as in the dynamics processors.
	class StripDeEsser
	{
	public:
		enum Parameter : uint8_t
		{
			Threshold,     // dB, -50 to 0
			Reduction,     // %, 0 to 100
			AutoThreshold, // 0 or 1: the threshold is below the signal's own level by a fixed distance
			Release,       // ms, 1 to 1000
			Low,           // Hz: the band's edges, 100 to 20000
			High,
			Solo, // 0 or 1: plays the band only
			Diff, // 0 or 1: plays what the de-esser takes away
		};

		// The most it takes away, in dB.
		static constexpr double g_most = 24.0;
		// With the automatic threshold: how far that is below the signal's level, and the level below which the
		// signal passes as it is, both in dB (p. 485).
		static constexpr double g_autoDistance = 12.0;
		static constexpr double g_autoQuietest = -30.0;

		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		// With a side-chain input, its level and its band are what the de-esser goes by.
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;

		// The strongest gain that the last process call applied to the band from its frame measureFrom on, in dB (0 or
		// less): for the gain reduction meters.
		double strongestReduction() const { return m_strongestReduction; }

	private:
		static constexpr uint64_t g_designInterval = 16; // frames, counted from the last reset

		void update() noexcept;

		double m_sampleRate = 48000.0;
		double m_thresholdDb = -30.0;
		double m_share = 0.5;
		bool m_auto = false;
		double m_releaseMs = 50.0;
		double m_low = 5000.0;
		double m_high = 12000.0;
		Smoothed m_solo{0.0};
		Smoothed m_diff{0.0};

		double m_attack = 0.0; // smoothing coefficients
		double m_release = 0.0;
		double m_levelFall = 0.0;
		Biquad m_highPass; // the band, which the detector hears
		Biquad m_lowPass;
		double m_bandGain = 1.0;  // what the detector adds, so that the band's middle has its own level
		double m_center = 7746.0; // Hz
		double m_q = 1.0;
		Biquad m_bell;

		std::array<BiquadState, g_maxChannels> m_highPassStates{};
		std::array<BiquadState, g_maxChannels> m_lowPassStates{};
		std::array<BiquadState, g_maxChannels> m_sideHighPassStates{}; // the side-chain input's band
		std::array<BiquadState, g_maxChannels> m_sideLowPassStates{};
		std::array<BiquadState, g_maxChannels> m_bellStates{};
		double m_level = 0.0;     // of the whole signal, for the automatic threshold: falls slowly
		double m_reduction = 0.0; // dB
		double m_strongestReduction = 0.0;
		uint64_t m_frame = 0; // frames processed since the last reset
		bool m_fresh = true;  // nothing processed since the last reset: parameters apply at once
	};

	// Saturation as of tape, a symmetric tanh curve that makes odd harmonics, or as of a tube, whose curve bends more
	// on one side and makes even ones too; then a low shelf at 100 Hz, a high cut and the output gain. ponytail: not
	// oversampled, as Saturator; oversample here if its aliasing is ever heard.
	class StripSaturation
	{
	public:
		enum Parameter : uint8_t
		{
			Tube,     // 0 tape, 1 tube
			Drive,    // dB, 0 to 24
			Low,      // dB, -12 to 12: the low shelf's gain
			High,     // Hz, 1000 to 20000: the high cut, off at the highest
			Dual,     // 0 or 1, tape only: two curves one after the other, which share the drive
			AutoGain, // 0 or 1, tape only: takes half of the drive's dB back after the curve
			Output,   // dB, -24 to 24
		};

		StripSaturation();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		// As the strip's other modules', but it has no use for a side-chain input.
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;

		// By how many dB the curve lowered the peak of what went into it in the last process call from its frame
		// measureFrom on (0 or less): for the meter.
		double reduction() const { return m_reduction; }

	private:
		void update() noexcept;

		bool m_tube = false;
		bool m_dual = false;
		bool m_autoGain = true;
		double m_driveDb = 6.0;
		double m_outputDb = 0.0;
		Smoothed m_drive{6.0, 1e-4}; // dB
		Smoothed m_gain{-3.0, 1e-4}; // dB: after the curve
		Smoothed m_tubeShare{0.0};   // 0 tape, 1 tube
		Smoothed m_dualShare{0.0};   // 0 one tape machine, 1 two
		double m_blockCoefficient = 0.0;
		std::array<double, g_maxChannels> m_blockIn{}; // the tube's DC blocker
		std::array<double, g_maxChannels> m_blockOut{};
		Equalizer m_filters;
		double m_reduction = 0.0;
		bool m_fresh = true; // nothing processed since the last reset: parameters apply at once
	};

	// A tape machine that saturates one band of the signal only, from the low to the high frequency, and leaves the
	// rest as it is (reference manual p. 486). The band passes the curve tanh(k x) / k, which doesn't bend at a
	// saturation of 0 %, with some gain for what is quiet, then a high shelf, its HF adjust.
	class TapeMachine
	{
	public:
		enum Parameter : uint8_t
		{
			Saturation, // %, 0 to 100
			Low,        // Hz, 20 to 20000: the band's edges, off at the ends
			High,
			HighAdjust,   // dB, -12 to 12: the shelf's gain
			HighAdjustOn, // 0 or 1
			Solo,         // 0 or 1: plays the band only
			Output,       // dB, -24 to 24
		};

		TapeMachine();
		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		// As StripSaturation's, and its reduction too.
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;
		double reduction() const { return m_reduction; }

	private:
		Smoothed m_saturation{0.25}; // 0 to 1
		Smoothed m_solo{0.0};
		Smoothed m_output{0.0, 1e-4}; // dB
		double m_highAdjust = 0.0;
		bool m_highAdjustOn = true;
		Equalizer m_band;
		Equalizer m_shelf;
		std::vector<float> m_samples; // g_maxChannels channels of a block: the band
		std::array<float*, g_maxChannels> m_channels{};
		double m_reduction = 0.0;
		bool m_fresh = true; // nothing processed since the last reset: parameters apply at once
	};
}
