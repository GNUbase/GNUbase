// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/dsp/biquad.h"
#include "engine/dsp/dsp.h"
#include "engine/dsp/equalizer.h"

#include <array>
#include <cstdint>

// The channel strip's de-esser and saturation (#3370, reference manual pp. 485-487). Its other modules are the cores of
// the built-in effects: dynamics.h, equalizer.h and chains.h.
namespace gnubase::engine::dsp
{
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
		void process(
			float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0) noexcept;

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
		void process(
			float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0) noexcept;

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
}
