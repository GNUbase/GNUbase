// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/dsp/dsp.h"

#include <cstdint>
#include <vector>

// Dynamics processors. Their channels are linked: one detector follows the loudest channel, and every channel gets
// the same gain, so the stereo image stays where it is.
namespace gnubase::engine::dsp
{
	// Finds the release that fits the material, for the processors' automatic releases: short after hits, so that the
	// gain is back for the next sound, and long while a sound holds, so that it doesn't pump. It follows the crest
	// factor, as in Giannoulis, Massberg and Reiss, "Parameter Automation in a Dynamic Range Compressor" (2013).
	class AutoRelease
	{
	public:
		void prepare(double sampleRate) noexcept;
		void reset() noexcept;
		// The smoothing coefficient of the release for a sample, from the square of its level.
		double next(double square) noexcept;

	private:
		double m_sampleRate = 48000.0;
		double m_average = 0.0; // a smoothing coefficient
		double m_peak = 0.0;    // the squares of the levels
		double m_mean = 0.0;
		double m_release = 0.0;
		uint32_t m_frame = 0;
	};

	// Lets signals above the threshold through and attenuates the rest by the range. Hold keeps the gate open for a
	// while after the level fell below the threshold, which also bridges the zero crossings of low notes.
	class Gate
	{
	public:
		enum Parameter : uint8_t
		{
			Threshold,     // dB, -80 to 0
			Range,         // dB, -80 to 0: the gain while closed
			Attack,        // ms, 0.01 to 100: opening
			Hold,          // ms, 0 to 2000
			Release,       // ms, 1 to 4000: closing
			AutoReleaseOn, // 0 or 1: the release follows the material instead
		};

		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		// With a side-chain input, the gate opens and closes by its level and the audio passes at the gain it gives.
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;

		// The gain applied to the last sample, linear: for tests and meters.
		double gain() const { return m_gain; }
		// The lowest gain that the last process call applied from its frame measureFrom on, linear: for the gain
		// reduction meters.
		double lowestGain() const { return m_lowestGain; }

		// How far the gate is open after the last sample, for its LED (reference manual p. 482): open and closed from
		// 99 % of the way on. A gate that lets everything through while it is closed is open.
		enum class State : uint8_t
		{
			Open,
			Between,
			Closed,
		};
		State state() const noexcept;

	private:
		void update() noexcept;

		double m_sampleRate = 48000.0;
		double m_thresholdDb = -40.0;
		double m_rangeDb = -80.0;
		double m_attackMs = 0.1;
		double m_holdMs = 20.0;
		double m_releaseMs = 100.0;

		double m_threshold = 0.01; // linear
		double m_range = 1e-4;     // linear
		double m_attack = 0.0;     // smoothing coefficients
		double m_release = 0.0;
		AutoRelease m_autoRelease;
		bool m_auto = false;
		uint64_t m_holdFrames = 0;

		double m_gain = 0.0; // starts closed
		double m_lowestGain = 1.0;
		uint64_t m_holding = 0;
	};

	// A feed-forward compressor with a soft knee. The gain computer is the one of Giannoulis, Massberg and Reiss,
	// "Digital Dynamic Range Compressor Design" (2012): below the knee nothing happens, above it the level rises by
	// 1/ratio, and within it a quadratic joins the two. Attack and release smooth the gain reduction in dB.
	class Compressor
	{
	public:
		enum Parameter : uint8_t
		{
			Threshold,     // dB, -80 to 4: over 0 for a detector before an input gain that lowers
			Ratio,         // 1 to 20
			Knee,          // dB, 0 to 24: the width of the soft knee
			Attack,        // ms, 0.1 to 100
			Release,       // ms, 10 to 2000
			Makeup,        // dB, 0 to 24
			Detection,     // 0 peak, 1 RMS (averaged over 10 ms)
			AutoReleaseOn, // 0 or 1: the release follows the material instead
			AutoMakeup,    // 0 or 1: half of what a signal at 0 dB loses instead of the makeup gain
			Punch, // 0 or 1: the reduction sets in late, so that the start of a sound passes even with a short attack
			Hold,  // ms, 0 to 5000: how long the reduction stays after it last grew, before the release begins
			Analysis, // %, 0 to 100: the RMS level's share in what Peak detects
			DryMix,   // %, 0 to 100: how much of the input is added to the output
		};

		enum class DetectionMode : uint8_t
		{
			Peak,
			Rms,
		};

		// The static curve: the output level for an input level, both in dB, without makeup gain.
		static double curve(double inputDb, double thresholdDb, double ratio, double kneeDb);

		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		// With a side-chain input, the detector follows its level and the audio gets the gain that gives.
		void process(float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0,
			const float* const* sideChain = nullptr, int sideChainChannels = 0) noexcept;

		// The gain reduction applied to the last sample, in dB (0 or less): for tests and meters.
		double gainReduction() const { return m_reduction; }
		// The strongest that the last process call applied from its frame measureFrom on, in dB (0 or less), without
		// the makeup gain: for the gain reduction meters.
		double strongestReduction() const { return m_strongestReduction; }

	private:
		void update() noexcept;

		double m_sampleRate = 48000.0;
		double m_thresholdDb = -20.0;
		double m_ratio = 4.0;
		double m_kneeDb = 6.0;
		double m_attackMs = 10.0;
		double m_releaseMs = 100.0;
		double m_makeupDb = 0.0;
		DetectionMode m_detection = DetectionMode::Peak;

		double m_attack = 0.0;
		double m_release = 0.0;
		double m_rmsCoefficient = 0.0;
		AutoRelease m_autoRelease;
		bool m_auto = false;
		bool m_autoMakeup = false;
		bool m_punch = false;
		double m_punchCoefficient = 0.0;
		double m_holdMs = 0.0;
		uint64_t m_holdFrames = 0;
		double m_analysis = 0.0;
		double m_dry = 0.0;

		double m_meanSquare = 0.0;
		double m_computed = 0.0;  // dB: the reduction before the punch holds it back
		double m_reduction = 0.0; // dB
		double m_strongestReduction = 0.0;
		uint64_t m_holding = 0; // the frames the reduction still stays for
		Smoothed m_makeup;      // dB
		Smoothed m_dryMix{0.0};
		bool m_fresh = true; // nothing processed since the last reset: parameters apply at once
	};

	// A look-ahead peak limiter: no sample leaves it above the ceiling. It delays the signal by 1 ms and lowers the
	// gain over that time before a peak arrives, so there is no overshoot and no clipping: the gain is the minimum of
	// the required gains over the look-ahead window, released smoothly, and then averaged over the window, which keeps
	// it at or below every required gain within reach. A final clamp catches the last rounding error.
	//
	// It limits sample peaks. The waveform between the samples, as a converter reconstructs it, can rise above them:
	// by about 3 dB for a sine at a quarter of the sample rate whose samples miss its peaks, by less than 1 dB for
	// most music. With the default ceiling of -0.3 dB such inter-sample peaks can still go over 0 dBFS. Where that
	// matters (true-peak limits for delivery), set the ceiling lower; oversampled true-peak detection is a later
	// addition.
	class Limiter
	{
	public:
		enum Parameter : uint8_t
		{
			Input,   // dB, -24 to 24: gain before limiting
			Ceiling, // dB, -30 to 0: the highest output level
			Release, // ms, 0.1 to 1000
			Mix,     // %, 0 to 100: the share of the limited signal; the rest is the input, without the input gain
			// 0 or 1: peaks bend before they are limited. The gain lets them pass up to 3.5 dB over the ceiling, and
			// the cubic x - 4/27 x^3, which is flat at that height, brings them down to it.
			SoftClip,
			AutoReleaseOn, // 0 or 1: the release follows the material instead
			Recover,       // %, 0 to 100: the share of the reduction that goes at once when the release begins
		};

		static constexpr double g_lookaheadSeconds = 0.001;

		void prepare(double sampleRate, uint32_t maxFrames);
		void reset() noexcept;
		void setParameter(uint32_t id, double value) noexcept;
		void process(
			float* const* audio, int channels, uint32_t begin, uint32_t end, uint32_t measureFrom = 0) noexcept;
		// Bypassed, it only delays: the output skips the input gain, the gain and the clamp, but the detector and its
		// gain keep running, so when the bypass ends during a loud passage the gain is ready from the first frame and
		// nothing is hard-clipped. Its delay stays, so it can be switched on and off while it plays.
		void setBypass(bool bypass) noexcept { m_bypass = bypass; }

		// The delay in samples, from prepare on.
		uint32_t latency() const { return m_lookahead; }
		// The gain computed for the last frame, before the final clamp: for tests and meters. While bypassed it is
		// not applied to the output, but it keeps following the input.
		double gain() const { return m_gain; }
		// The lowest of the last process call from its frame measureFrom on: for the gain reduction meters.
		double lowestGain() const { return m_lowestGain; }

	private:
		void update() noexcept;

		double m_sampleRate = 48000.0;
		double m_inputDb = 0.0;
		double m_ceilingDb = -0.3;
		double m_releaseMs = 50.0;
		Smoothed m_input{1.0}; // linear
		Smoothed m_mix{1.0};
		Smoothed m_softClip{0.0};
		Smoothed m_recover{0.0};
		double m_ceiling = 1.0;
		double m_release = 0.0;
		double m_fastRelease = 0.0;
		AutoRelease m_autoRelease;
		bool m_auto = false;

		uint32_t m_lookahead = 0; // L samples
		uint32_t m_window = 1;    // L + 1
		uint32_t m_position = 0;  // where the delay lines are read and written next

		std::vector<float> m_delay;        // g_maxChannels lines of L samples, without the input gain
		std::vector<float> m_delayedInput; // the input gain of each of their frames
		std::vector<double> m_average;     // the last L + 1 released gains, at frame % (L + 1)
		double m_sum = 0.0;                // their sum
		// The sliding minimum of the required gains over L + 1 samples: a ring of candidates, increasing from front
		// to back, each with the sample index it leaves the window at. Expired candidates leave before a new one
		// comes in, so the ring never holds more than L + 1.
		std::vector<double> m_minValues;
		std::vector<uint64_t> m_minExpiry;
		uint32_t m_minFront = 0;
		uint32_t m_minSize = 0;
		uint64_t m_frame = 0;
		double m_released = 1.0;
		double m_recovered = 1.0; // as m_released, with the fast release
		double m_gain = 1.0;
		double m_lowestGain = 1.0;
		bool m_fresh = true; // nothing processed since the last reset: parameters apply at once
		bool m_bypass = false;
	};
}
