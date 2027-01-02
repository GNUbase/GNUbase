// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/analysis/analysis.h"
#include "engine/document/channelformat.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

// Level meters and the loudness meter (reference manual pp. 533-540, docs/features/metering.md). The audio thread
// measures, without allocating or locking, and publishes through atomics: the peaks and the loudness every 100 ms,
// the RMS levels at every tenth of their resolution, and each block's peaks, which it holds until the one reader that
// reads once a frame (the UI) reads them. Any thread reads.
namespace gnubase::engine
{
	inline constexpr int g_maxMeterChannels = static_cast<int>(g_maxFormatSpeakers);

	// A meter's reading per channel, in linear sample values: 0 for silence.
	struct LevelReading
	{
		int channels = 0;
		// The largest sample of the last 100 ms; in a frame's reading (readFrame), the largest since the last one, up
		// to peakMax.
		std::array<float, g_maxMeterChannels> peak{};
		std::array<float, g_maxMeterChannels> rms{};     // over the last 300 ms, or the meter's RMS resolution
		std::array<float, g_maxMeterChannels> peakMax{}; // since the last reset
		std::array<float, g_maxMeterChannels> rmsMax{};
	};

	// Raises the reading's maxima to the other's.
	void keepMaxima(LevelReading& reading, const LevelReading& other);

	struct MeterPublication;

	// The peak and RMS levels of a channel strip's output or the main mix.
	class LevelMeter
	{
	public:
		// What a block's measurements make visible, for publish: the values published at once, or kept with a chain's
		// block that runs ahead and published when its frames play (#3209).
		struct Publication
		{
			int channels = 0;
			std::array<float, g_maxMeterChannels> peak{};
			std::array<float, g_maxMeterChannels> rms{};
			std::array<float, g_maxMeterChannels> blockPeak{};   // the block's own peak
			std::array<float, g_maxMeterChannels> blockRmsMax{}; // its highest RMS level
		};

		// Audio thread: measures a block of up to g_maxMeterChannels channels at the sample rate. With defer, the
		// block runs ahead of the device on a prefetch thread and its values go to defer instead of the published
		// ones, which publish applies when the block plays.
		void process(const float* const* audio, int channels, uint32_t frames, double sampleRate,
			MeterPublication* defer = nullptr) noexcept;
		// Audio thread: publishes a block that was measured ahead, when its frames play, keeping the maxima.
		void publish(const Publication& publication) noexcept;
		// Audio thread, while nothing measures: the chain restarts, so its windows start over.
		void restart() noexcept;
		// Not while the audio thread processes: the meter measures nothing of the next frames, as if they never came.
		void startAfter(uint64_t frames) noexcept { m_startAfter = frames; }

		// Any thread.
		LevelReading read() const noexcept;
		void reset() noexcept;    // the maxima
		void resetRms() noexcept; // only rmsMax
		// The RMS level's resolution, how much of the signal it averages, 1 to 1000 ms (300 until set), and whether
		// it adds AES17's 3 dB, so that a sine's RMS level is its peak level (reference manual p. 540).
		void setRms(int milliseconds, bool aes17) noexcept;

		// The one reader that reads once a frame, the UI (Engine::readMeters): the same as read, but each channel's
		// peak is the largest sample since its last readFrame, so no peak between two frames goes unseen, and never
		// above the reading's peakMax: a reset drops what the frame held from before it.
		LevelReading readFrame() noexcept;

	private:
		static constexpr int g_slices = 10; // that the RMS level's window is made of

		void measure(const float* const* audio, int channels, uint32_t frames, double sampleRate,
			Publication& publication) noexcept;
		void endSlice(int channels) noexcept;
		void endWindow(int channels) noexcept;

		// Audio thread.
		uint64_t m_startAfter = 0;  // the frames still to leave out (startAfter)
		int m_measuredChannels = 0; // channels the measurement state has
		// The sums of squares of the last slices of the RMS window, a ring, and of the current one.
		std::array<std::array<double, g_slices>, g_maxMeterChannels> m_squares{};
		std::array<double, g_maxMeterChannels> m_sliceSquares{};
		std::array<uint32_t, g_slices> m_sliceLengths{}; // the frames each slice in the ring holds
		int m_sliceIndex = 0;                            // where the next slice goes
		int m_slices = g_slices;                         // in the window, fewer when it has fewer frames
		uint32_t m_rmsFrames = 0;                        // the window's length
		uint32_t m_sliceFrames = 0;                      // in the current slice
		uint32_t m_squaresFrames = 0;                    // in the ring
		int m_resolution = 0;                            // the RMS resolution in ms that the window is for
		double m_sampleRate = 0.0;                       // and the sample rate
		std::array<float, g_maxMeterChannels> m_windowPeak{};
		std::array<float, g_maxMeterChannels> m_lastPeak{};
		std::array<float, g_maxMeterChannels> m_lastRms{};
		std::array<float, g_maxMeterChannels> m_blockRms{}; // the block's highest RMS level while measuring
		std::array<float, g_maxMeterChannels> m_peakMax{};  // published
		std::array<float, g_maxMeterChannels> m_rmsMax{};   // published
		uint32_t m_windowFrames = 0;
		uint32_t m_windowLength = 4800; // 100 ms
		uint32_t m_resetsSeen = 0;
		uint32_t m_rmsResetsSeen = 0;

		std::atomic<int> m_channels{0};
		std::array<std::atomic<float>, g_maxMeterChannels> m_peak{};
		std::array<std::atomic<float>, g_maxMeterChannels> m_framePeak{}; // since the last readFrame
		std::array<std::atomic<float>, g_maxMeterChannels> m_rms{};
		std::array<std::atomic<float>, g_maxMeterChannels> m_publishedPeakMax{};
		std::array<std::atomic<float>, g_maxMeterChannels> m_publishedRmsMax{};
		std::atomic<uint32_t> m_resets{0};
		std::atomic<uint32_t> m_rmsResets{0};
		std::atomic<int> m_rmsResolution{300}; // ms
		std::atomic<bool> m_aes17{false};
	};

	// The strip's modules that reduce the signal's level.
	enum StripModule : uint8_t
	{
		GateModule,
		CompressorModule,
		LimiterModule, // or the maximizer
		ToolsModule,   // the de-esser; the envelope shaper has no reading
		SaturationModule,
		// The gate's state is read with them (reference manual p. 482): a dsp::Gate::State, the most closed it was.
		GateStateReading,
		StripReadingCount,
	};
	constexpr size_t g_stripModuleCount = GateStateReading; // the readings before it are the modules'

	// By how many dB each strip module reduces the level, 0 or more, or nothing while the module is off.
	using ReductionReading = std::array<std::optional<float>, StripReadingCount>;

	// The gain reduction meters of a strip's modules (reference manual pp. 481-489).
	class ReductionMeter
	{
		static constexpr float g_off = -1.0f;

	public:
		// What a block's measurements make visible, for publish: the strongest reductions of the last 100 ms, and
		// the block's own, g_off for a module that is off.
		struct Publication
		{
			std::array<float, StripReadingCount> published{g_off, g_off, g_off, g_off, g_off, g_off};
			std::array<float, StripReadingCount> reduction{g_off, g_off, g_off, g_off, g_off, g_off};
		};

		// As LevelMeter::startAfter.
		void startAfter(uint64_t frames) noexcept { m_startAfter = frames; }

		// Audio thread, once a block before process: how many of its first frames the meter leaves out (startAfter).
		uint32_t leaveOut(uint32_t frames) noexcept;
		// Audio thread: each module's strongest reduction in a block's other frames, in dB, below 0 for a module that
		// is off, and how many frames those are. With defer, as LevelMeter::process.
		void process(const std::array<float, StripReadingCount>& reductions, uint32_t frames, double sampleRate,
			MeterPublication* defer = nullptr) noexcept;
		// Audio thread: publishes a block that was measured ahead, when its frames play.
		void publish(const Publication& publication) noexcept;
		// Audio thread, while nothing measures: the chain restarts, so its window starts over.
		void restart() noexcept;

		// Any thread: the strongest reductions of the last 100 ms.
		ReductionReading read() const noexcept;
		// The one reader that reads once a frame (Engine::readMeters): the strongest since its last readFrame.
		ReductionReading readFrame() noexcept;

	private:
		uint64_t m_startAfter = 0;                       // audio thread: the frames still to leave out
		std::array<float, StripReadingCount> m_window{}; // audio thread: the strongest so far in the current 100 ms
		uint32_t m_windowFrames = 0;
		std::array<float, StripReadingCount> m_publishedState{g_off, g_off, g_off, g_off, g_off, g_off};
		std::array<std::atomic<float>, StripReadingCount> m_published{g_off, g_off, g_off, g_off, g_off, g_off};
		std::array<std::atomic<float>, StripReadingCount> m_frame{}; // since the last readFrame
	};

	// A channel's or bus's meter measurements of one block that its chain processed ahead of the device (#3209),
	// kept with the block's frames and published when they play, so the meters show what is heard.
	struct MeterPublication
	{
		bool levelMeasured = false;
		LevelMeter::Publication level;
		bool reductionsMeasured = false;
		ReductionMeter::Publication reductions;
		bool midiActivityMeasured = false;
		bool midiActivity = false;
	};

	// The loudness meter's reading (EBU R 128, ITU-R BS.1770-4, EBU Tech 3341 and 3342). Loudness in LUFS, nothing
	// until there is a value or for silence; true peak as a linear level.
	struct LoudnessReading
	{
		std::optional<double> momentary;    // the last 400 ms
		std::optional<double> shortTerm;    // the last 3 s
		std::optional<double> momentaryMax; // the largest momentary loudness while measuring
		std::optional<double> shortTermMax;
		std::optional<double> integrated; // gated, while measuring
		std::optional<double> range;      // the loudness range in LU, while measuring
		int channels = 0;
		// The last 100 ms, 4x oversampled; in a frame's reading (readFrame), the largest since the last one.
		std::array<float, g_maxMeterChannels> truePeak{};
		std::array<float, g_maxMeterChannels> truePeakMax{}; // while measuring
		// The largest true peak since resetTruePeakHold, also while the transport stands: the master meter's peak
		// marks and Peak Max., which count as the level meters' peakMax do.
		std::array<float, g_maxMeterChannels> truePeakHold{};
		double seconds = 0.0; // how long it measured
	};

	// The loudness and true peak of the main mix. Momentary and short-term loudness and the true peak always follow
	// the signal; the integrated loudness, the loudness range, the maxima and the time accumulate only while the
	// transport plays.
	class LoudnessMeter
	{
	public:
		LoudnessMeter();

		// Not while the audio thread processes: the sample rate. Starts over; with keepMeasurement, as for a device
		// reset, and the same sample rate as before, only what follows the signal does (momentary and short-term
		// loudness, the true peak), and the integrated loudness, range, maxima and time go on.
		void prepare(double sampleRate, bool keepMeasurement = false);

		// Audio thread: a block of the main mix's channels. Optional per-channel energy weights affect loudness,
		// never true peak; without them every channel weighs 1. The array has at least channels entries.
		void process(const float* const* audio, int channels, uint32_t frames, bool measuring,
			const double* weights = nullptr) noexcept;
		// As LevelMeter::startAfter.
		void startAfter(uint64_t frames) noexcept { m_startAfter = frames; }

		// Any thread.
		LoudnessReading read() const noexcept;
		void reset() noexcept; // everything but momentary and short-term loudness, and truePeakHold
		void resetTruePeakHold() noexcept;

		// The one reader that reads once a frame (Engine::readMeters): the same as read, but truePeak is the largest
		// since its last readFrame, and never above truePeakHold, as LevelMeter::readFrame's peaks.
		LoudnessReading readFrame() noexcept;

	private:
		// Gated loudness of blocks: the energy and count of the blocks per 0.1 LU from -70 LUFS up.
		struct Histogram
		{
			static constexpr int g_bins = 800;
			std::array<double, g_bins> energy{};
			std::array<uint64_t, g_bins> count{};

			void add(double meanSquare) noexcept;
			void clear() noexcept;
			// The mean square of the blocks louder than a loudness, and how many there are.
			std::pair<double, uint64_t> above(double loudness) const noexcept;
		};

		static constexpr int g_taps = 96;  // of the true peak interpolator, g_taps / 4 per phase
		static constexpr int g_steps = 30; // 100 ms steps in the short-term window

		void step(bool measuring) noexcept;
		void stop() noexcept;
		void clear() noexcept;
		void publish() noexcept;

		// Audio thread.
		uint64_t m_startAfter = 0; // the frames still to leave out (startAfter)
		std::array<analysis::Biquad, 2> m_filters;
		std::array<std::array<double, 4>, g_maxMeterChannels> m_filterState{}; // per channel: z1, z2 of each
		std::array<double, g_taps> m_interpolator{};
		// Per channel the last g_taps / 4 input samples, twice in a row, so they read without wrapping.
		std::array<std::array<float, g_taps / 2>, g_maxMeterChannels> m_history{};
		int m_historyIndex = 0;
		uint32_t m_stepLength = 4800;
		uint32_t m_stepFrames = 0;
		double m_stepEnergy = 0.0;
		std::array<double, g_steps> m_steps{}; // the mean squares of the last steps, a ring
		int m_stepCount = 0;                   // how many steps are in the ring, up to g_steps
		int m_stepIndex = 0;                   // where the next one goes
		Histogram m_blocks;                    // 400 ms blocks every 100 ms, for the integrated loudness
		Histogram m_shortTerms;                // 3 s blocks every second, for the loudness range
		std::optional<double> m_momentaryMax;
		std::optional<double> m_shortTermMax;
		std::array<float, g_maxMeterChannels> m_windowTruePeak{};
		std::array<float, g_maxMeterChannels> m_truePeakMax{};
		std::array<float, g_maxMeterChannels> m_truePeakHold{};
		uint64_t m_measuredFrames = 0; // since the last reset
		uint64_t m_playingSteps = 0;   // since playback last started
		bool m_wasMeasuring = false;
		int m_freshSamples = 0; // the samples left after playback started until the interpolator holds only newer ones
		uint32_t m_resetsSeen = 0;
		uint32_t m_holdResetsSeen = 0;
		int m_channels = 0;
		double m_sampleRate = 0.0; // that it was last prepared for

		// Published; NaN for nothing.
		std::atomic<double> m_momentary;
		std::atomic<double> m_shortTerm;
		std::atomic<double> m_publishedMomentaryMax;
		std::atomic<double> m_publishedShortTermMax;
		std::atomic<double> m_integrated;
		std::atomic<double> m_range;
		std::atomic<double> m_seconds{0.0};
		std::atomic<int> m_publishedChannels{0};
		std::array<std::atomic<float>, g_maxMeterChannels> m_truePeak{};
		std::array<std::atomic<float>, g_maxMeterChannels> m_frameTruePeak{}; // since the last readFrame
		std::array<std::atomic<float>, g_maxMeterChannels> m_publishedTruePeakMax{};
		std::array<std::atomic<float>, g_maxMeterChannels> m_publishedTruePeakHold{};
		std::atomic<uint32_t> m_resets{0};
		std::atomic<uint32_t> m_holdResets{0};
	};

	// All meters at once, as the UI reads them once a frame (Engine::readMeters): the channels to read go in, the
	// readings come out, in vectors that keep their memory from frame to frame.
	struct MeterFrame
	{
		std::vector<uint64_t> channels;   // set by the reader: their ObjectIds; one may be listed more than once
		std::vector<LevelReading> levels; // one per channel; no channels for one without a meter (yet)
		// One per channel: whether a note-on or controller reached it in the last 100 ms (meter.get's midiActivity).
		std::vector<uint8_t> midi;
		std::vector<ReductionReading> reductions; // one per channel: its strip modules' gain reductions
		LevelReading main;                        // the main mix
		LoudnessReading loudness;
	};
}
