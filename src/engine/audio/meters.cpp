// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/meters.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace gnubase::engine
{
	namespace
	{
		constexpr double g_publishSeconds = 0.1; // how often the level meters publish
		constexpr double g_absoluteGate = -70.0; // LUFS
		constexpr double g_pi = 3.14159265358979323846;
		constexpr double g_nothing = std::numeric_limits<double>::quiet_NaN();

		double toLoudness(double meanSquare)
		{
			return -0.691 + (10.0 * std::log10(meanSquare));
		}

		std::optional<double> value(double published)
		{
			return std::isnan(published) ? std::nullopt : std::optional<double>(published);
		}

		// The modified Bessel function of the first kind of order 0, for the Kaiser window.
		double besselI0(double x)
		{
			double sum = 1.0;
			double term = 1.0;
			for (int k = 1; k < 50; ++k)
			{
				term *= (x / (2.0 * k)) * (x / (2.0 * k));
				sum += term;
			}
			return sum;
		}

		// Raises a held value for the one writer, against the reader that takes it (exchange): lock-free, and no
		// value goes unseen. What the writer stored before is visible to the reader that takes this value, but not
		// always to one that takes a larger value held from before, since a value that isn't larger writes nothing:
		// the writer's relaxed stores before this and its relaxed load here may be reordered (x86's store buffer
		// already allows it), so that reader can still see older values. The level meter therefore replaces the
		// frame's held peak in the first block after a reset instead of raising it (LevelMeter::publish).
		void raise(std::atomic<float>& held, float value) noexcept
		{
			float current = held.load(std::memory_order_relaxed);
			while (value > current &&
				!held.compare_exchange_weak(current, value, std::memory_order_release, std::memory_order_relaxed))
			{
			}
		}

		// How many frames of a block a meter leaves out, taken off those it still has to (startAfter).
		uint32_t leaveOut(uint64_t& left, uint32_t frames) noexcept
		{
			const auto count = static_cast<uint32_t>(std::min<uint64_t>(left, frames));
			left -= count;
			return count;
		}

		constexpr float g_aes17 = 1.41421356f; // AES17's +3.01 dB on the RMS level
	}

	void LevelMeter::process(
		const float* const* audio, int channels, uint32_t frames, double sampleRate, MeterPublication* defer) noexcept
	{
		Publication local;
		Publication& publication = defer != nullptr ? defer->level : local;
		measure(audio, channels, frames, sampleRate, publication);
		if (defer != nullptr)
			defer->levelMeasured = true;
		else
			publish(publication);
	}

	void LevelMeter::measure(
		const float* const* audio, int channels, uint32_t frames, double sampleRate, Publication& publication) noexcept
	{
		channels = std::clamp(channels, 0, g_maxMeterChannels);
		// Channels that come back, e.g. a mono channel's second side, start without what they measured before.
		for (int c = m_measuredChannels; c < channels; ++c)
		{
			const auto index = static_cast<size_t>(c);
			m_windowPeak[index] = 0.0f;
			m_sliceSquares[index] = 0.0;
			m_squares[index] = {};
			m_lastPeak[index] = 0.0f;
			m_lastRms[index] = 0.0f;
			m_blockRms[index] = 0.0f;
		}
		m_measuredChannels = channels;
		m_blockRms.fill(0.0f);
		// The RMS window follows its resolution and the sample rate: a new one starts empty.
		if (const int resolution = m_rmsResolution.load(std::memory_order_relaxed);
			resolution != m_resolution || sampleRate != m_sampleRate)
		{
			m_resolution = resolution;
			m_sampleRate = sampleRate;
			m_rmsFrames = static_cast<uint32_t>(std::max(1L, std::lround(resolution * sampleRate / 1000.0)));
			m_slices = static_cast<int>(std::min<uint32_t>(g_slices, m_rmsFrames));
			m_squares = {};
			m_sliceSquares = {};
			m_sliceLengths = {};
			m_sliceIndex = 0;
			m_sliceFrames = 0;
			m_squaresFrames = 0;
			m_windowLength = static_cast<uint32_t>(std::max(1L, std::lround(g_publishSeconds * sampleRate)));
			m_windowFrames = std::min(m_windowFrames, m_windowLength - 1);
		}
		std::array<float, g_maxMeterChannels> blockPeak{};
		for (uint32_t done = leaveOut(m_startAfter, frames); done < frames;)
		{
			// Up to where the current slice or the 100 ms peak window ends. The slices share the window's frames out
			// evenly, so that the ring holds exactly the window once it is full.
			const auto slice = static_cast<uint64_t>(m_sliceIndex);
			const auto sliceLength =
				static_cast<uint32_t>((((slice + 1) * m_rmsFrames) / static_cast<uint64_t>(m_slices)) -
					((slice * m_rmsFrames) / static_cast<uint64_t>(m_slices)));
			const uint32_t count =
				std::min({frames - done, sliceLength - m_sliceFrames, m_windowLength - m_windowFrames});
			for (size_t c = 0; c < static_cast<size_t>(channels); ++c)
			{
				float peak = 0.0f; // of this part only, which lies in one 100 ms window
				double squares = m_sliceSquares[c];
				for (uint32_t i = done; i < done + count; ++i)
				{
					const float x = audio[c][i];
					peak = std::max(peak, std::abs(x));
					squares += static_cast<double>(x) * x;
				}
				blockPeak[c] = std::max(blockPeak[c], peak);
				m_windowPeak[c] = std::max(m_windowPeak[c], peak);
				m_sliceSquares[c] = squares;
			}
			done += count;
			m_sliceFrames += count;
			m_windowFrames += count;
			if (m_sliceFrames == sliceLength)
				endSlice(channels);
			if (m_windowFrames == m_windowLength)
				endWindow(channels);
		}
		publication = Publication{};
		publication.channels = channels;
		for (size_t c = 0; c < static_cast<size_t>(channels); ++c)
		{
			publication.peak[c] = m_lastPeak[c];
			publication.rms[c] = m_lastRms[c];
			publication.blockPeak[c] = blockPeak[c];
			publication.blockRmsMax[c] = m_blockRms[c];
		}
	}

	void LevelMeter::publish(const Publication& publication) noexcept
	{
		const int channels = std::clamp(publication.channels, 0, g_maxMeterChannels);
		const uint32_t resets = m_resets.load(std::memory_order_acquire);
		const bool afterReset = resets != m_resetsSeen;
		if (afterReset)
		{
			m_resetsSeen = resets;
			m_peakMax.fill(0.0f);
			m_rmsMax.fill(0.0f);
		}
		if (const uint32_t rmsResets = m_rmsResets.load(std::memory_order_acquire); rmsResets != m_rmsResetsSeen)
		{
			m_rmsResetsSeen = rmsResets;
			m_rmsMax.fill(0.0f);
		}
		// Channels that come back start without what they measured before.
		for (int c = m_channels.load(std::memory_order_relaxed); c < channels; ++c)
		{
			const auto index = static_cast<size_t>(c);
			m_peak[index].store(0.0f, std::memory_order_relaxed);
			m_framePeak[index].store(0.0f, std::memory_order_relaxed);
			m_rms[index].store(0.0f, std::memory_order_relaxed);
			m_publishedPeakMax[index].store(0.0f, std::memory_order_relaxed);
			m_publishedRmsMax[index].store(0.0f, std::memory_order_relaxed);
			m_peakMax[index] = 0.0f;
			m_rmsMax[index] = 0.0f;
		}
		for (int c = 0; c < channels; ++c)
		{
			const auto index = static_cast<size_t>(c);
			m_peakMax[index] = std::max(m_peakMax[index], publication.blockPeak[index]);
			m_rmsMax[index] = std::max(m_rmsMax[index], publication.blockRmsMax[index]);
			m_peak[index].store(publication.peak[index], std::memory_order_relaxed);
			m_rms[index].store(publication.rms[index], std::memory_order_relaxed);
			m_publishedPeakMax[index].store(m_peakMax[index], std::memory_order_relaxed);
			m_publishedRmsMax[index].store(m_rmsMax[index], std::memory_order_relaxed);
		}
		// After the values it cleared: a reader that sees a channel come back doesn't read its old values (read).
		m_channels.store(channels, std::memory_order_release);
		// The first block after a reset replaces the held peak instead of raising it: raising it, a quieter block
		// would write nothing, and a reader that takes the peak from before the reset could read the reset's maximum
		// of 0 instead of this block's (see raise) and limit the frame to it, so that this block's peak never reaches
		// a frame. Replaced, the peak from before the reset is dropped here, and only a frame read before this block
		// can take it, which the maximum it reads limits (readFrame), as it limits a channel this block doesn't
		// measure until the channel comes back.
		for (int c = 0; c < channels; ++c)
		{
			const auto index = static_cast<size_t>(c);
			if (afterReset)
				m_framePeak[index].store(publication.blockPeak[index], std::memory_order_release);
			else
				raise(m_framePeak[index], publication.blockPeak[index]);
		}
	}

	void LevelMeter::restart() noexcept
	{
		// The windows hold frames of blocks that won't play: start them over.
		m_windowPeak.fill(0.0f);
		m_squares = {};
		m_sliceSquares = {};
		m_sliceLengths = {};
		m_sliceIndex = 0;
		m_sliceFrames = 0;
		m_squaresFrames = 0;
		m_windowFrames = 0;
		m_lastPeak.fill(0.0f);
		m_lastRms.fill(0.0f);
		m_blockRms.fill(0.0f);
	}

	void LevelMeter::endSlice(int channels) noexcept
	{
		// The slice replaces the oldest in the ring, which the RMS level averages.
		const auto slot = static_cast<size_t>(m_sliceIndex);
		m_squaresFrames += m_sliceFrames - m_sliceLengths[slot];
		m_sliceLengths[slot] = m_sliceFrames;
		m_sliceIndex = (m_sliceIndex + 1) % m_slices;
		m_sliceFrames = 0;
		for (size_t c = 0; c < static_cast<size_t>(channels); ++c)
		{
			m_squares[c][slot] = m_sliceSquares[c];
			m_sliceSquares[c] = 0.0;
			double sum = 0.0;
			for (size_t s = 0; s < static_cast<size_t>(m_slices); ++s)
				sum += m_squares[c][s];
			const auto rms = static_cast<float>(std::sqrt(sum / std::max<uint32_t>(m_squaresFrames, 1)));
			m_blockRms[c] = std::max(m_blockRms[c], rms);
			m_lastRms[c] = rms;
		}
	}

	void LevelMeter::endWindow(int channels) noexcept
	{
		m_windowFrames = 0;
		for (size_t c = 0; c < static_cast<size_t>(channels); ++c)
		{
			m_lastPeak[c] = m_windowPeak[c];
			m_windowPeak[c] = 0.0f;
		}
	}

	LevelReading LevelMeter::read() const noexcept
	{
		const float rmsGain = m_aes17.load(std::memory_order_relaxed) ? g_aes17 : 1.0f;
		LevelReading reading;
		reading.channels = m_channels.load(std::memory_order_acquire);
		for (size_t c = 0; c < static_cast<size_t>(reading.channels); ++c)
		{
			reading.peak[c] = m_peak[c].load(std::memory_order_relaxed);
			reading.rms[c] = m_rms[c].load(std::memory_order_relaxed) * rmsGain;
			reading.peakMax[c] = m_publishedPeakMax[c].load(std::memory_order_relaxed);
			reading.rmsMax[c] = m_publishedRmsMax[c].load(std::memory_order_relaxed) * rmsGain;
		}
		return reading;
	}

	LevelReading LevelMeter::readFrame() noexcept
	{
		// The peaks first: the audio thread publishes a block's maximum before it raises the held peak, so the maximum
		// read after them is below them only when a reset or a channel coming back cleared it. A reset can come at any
		// point of this, from another thread, and until the audio thread's first block after it replaces the held
		// peaks, they can be from before it: the maximum read limits them.
		std::array<float, g_maxMeterChannels> peaks{};
		for (size_t c = 0; c < peaks.size(); ++c)
			peaks[c] = m_framePeak[c].exchange(0.0f, std::memory_order_acquire);
		LevelReading reading = read();
		for (size_t c = 0; c < peaks.size(); ++c)
			reading.peak[c] = std::min(peaks[c], reading.peakMax[c]);
		return reading;
	}

	void LevelMeter::setRms(int milliseconds, bool aes17) noexcept
	{
		m_rmsResolution.store(std::clamp(milliseconds, 1, 1000), std::memory_order_relaxed);
		m_aes17.store(aes17, std::memory_order_relaxed);
	}

	void LevelMeter::reset() noexcept
	{
		// The maxima are kept where blocks are published, which clears them at its next block and replaces the frame's
		// held peaks with its own; until then reads show none, unless a block under way publishes its maximum once
		// more.
		for (size_t c = 0; c < m_publishedPeakMax.size(); ++c)
		{
			m_publishedPeakMax[c].store(0.0f, std::memory_order_relaxed);
			m_publishedRmsMax[c].store(0.0f, std::memory_order_relaxed);
		}
		m_resets.fetch_add(1, std::memory_order_release);
	}

	void LevelMeter::resetRms() noexcept
	{
		// The RMS maximum plays no part in the frame's peaks: the audio thread clears its own at its next block.
		for (std::atomic<float>& rmsMax : m_publishedRmsMax)
			rmsMax.store(0.0f, std::memory_order_relaxed);
		m_rmsResets.fetch_add(1, std::memory_order_release);
	}

	uint32_t ReductionMeter::leaveOut(uint32_t frames) noexcept
	{
		return engine::leaveOut(m_startAfter, frames);
	}

	void ReductionMeter::process(const std::array<float, StripReadingCount>& reductions, uint32_t frames,
		double sampleRate, MeterPublication* defer) noexcept
	{
		m_windowFrames += frames;
		const bool ended = m_windowFrames >= g_publishSeconds * sampleRate;
		if (ended)
			m_windowFrames = 0;
		Publication local;
		Publication& publication = defer != nullptr ? defer->reductions : local;
		publication = Publication{};
		for (size_t i = 0; i < reductions.size(); ++i)
		{
			const float reduction = reductions[i];
			if (reduction < 0.0f)
			{
				m_window[i] = 0.0f;
				m_publishedState[i] = g_off;
				continue;
			}
			m_window[i] = std::max(m_window[i], reduction);
			// A module that came on shows at once.
			if (ended || m_publishedState[i] < 0.0f)
				m_publishedState[i] = m_window[i];
			if (ended)
				m_window[i] = 0.0f;
			publication.published[i] = m_publishedState[i];
			publication.reduction[i] = reduction;
		}
		if (defer != nullptr)
			defer->reductionsMeasured = true;
		else
			publish(publication);
	}

	void ReductionMeter::publish(const Publication& publication) noexcept
	{
		for (size_t i = 0; i < publication.reduction.size(); ++i)
		{
			const float reduction = publication.reduction[i];
			if (reduction < 0.0f)
			{
				m_published[i].store(g_off, std::memory_order_relaxed);
				m_frame[i].store(0.0f, std::memory_order_relaxed);
				continue;
			}
			if (m_published[i].load(std::memory_order_relaxed) != publication.published[i])
				m_published[i].store(publication.published[i], std::memory_order_relaxed);
			raise(m_frame[i], reduction);
		}
	}

	void ReductionMeter::restart() noexcept
	{
		// The window holds blocks that won't play: start it over.
		m_window.fill(0.0f);
		m_windowFrames = 0;
		m_publishedState.fill(g_off);
	}

	ReductionReading ReductionMeter::read() const noexcept
	{
		ReductionReading reading;
		for (size_t i = 0; i < reading.size(); ++i)
			if (const float reduction = m_published[i].load(std::memory_order_relaxed); reduction >= 0.0f)
				reading[i] = reduction;
		return reading;
	}

	ReductionReading ReductionMeter::readFrame() noexcept
	{
		ReductionReading reading =
			read(); // which modules are on, and the gate's state, which has no strongest in a frame
		for (size_t i = 0; i < g_stripModuleCount; ++i)
			if (const float strongest = m_frame[i].exchange(0.0f, std::memory_order_acquire); reading[i])
				reading[i] = strongest;
		return reading;
	}

	void LoudnessMeter::Histogram::add(double meanSquare) noexcept
	{
		if (!(meanSquare > 0.0))
			return;
		const double loudness = toLoudness(meanSquare);
		if (loudness < g_absoluteGate)
			return;
		const auto bin = std::min(static_cast<int>((loudness - g_absoluteGate) * 10.0), g_bins - 1);
		energy[static_cast<size_t>(bin)] += meanSquare;
		++count[static_cast<size_t>(bin)];
	}

	void LoudnessMeter::Histogram::clear() noexcept
	{
		energy.fill(0.0);
		count.fill(0);
	}

	std::pair<double, uint64_t> LoudnessMeter::Histogram::above(double loudness) const noexcept
	{
		double sum = 0.0;
		uint64_t blocks = 0;
		for (int bin = 0; bin < g_bins; ++bin)
			if (g_absoluteGate + ((bin + 0.5) / 10.0) > loudness)
			{
				sum += energy[static_cast<size_t>(bin)];
				blocks += count[static_cast<size_t>(bin)];
			}
		return {blocks > 0 ? sum / static_cast<double>(blocks) : 0.0, blocks};
	}

	LoudnessMeter::LoudnessMeter()
		: m_momentary(g_nothing), m_shortTerm(g_nothing), m_publishedMomentaryMax(g_nothing),
		  m_publishedShortTermMax(g_nothing), m_integrated(g_nothing), m_range(g_nothing)
	{
		// The true peak interpolator: a Kaiser-windowed sinc for 4x oversampling, centred on a tap so that its phases
		// fall on the samples and 1/4, 1/2 and 3/4 between them; each phase scaled to a gain of 1.
		constexpr double beta = 7.0;
		const double center = g_taps / 2.0;
		for (int n = 0; n < g_taps; ++n)
		{
			const double x = (n - center) / 4.0;
			const double sinc = x == 0.0 ? 1.0 : std::sin(g_pi * x) / (g_pi * x);
			const double r = (n - center) / center;
			m_interpolator[static_cast<size_t>(n)] = sinc * besselI0(beta * std::sqrt(std::max(0.0, 1.0 - (r * r))));
		}
		for (int phase = 0; phase < 4; ++phase)
		{
			double sum = 0.0;
			for (int n = phase; n < g_taps; n += 4)
				sum += m_interpolator[static_cast<size_t>(n)];
			for (int n = phase; n < g_taps; n += 4)
				m_interpolator[static_cast<size_t>(n)] /= sum;
		}
		prepare(48000.0);
	}

	void LoudnessMeter::prepare(double sampleRate, bool keepMeasurement)
	{
		const bool keep = keepMeasurement && sampleRate == m_sampleRate;
		m_sampleRate = sampleRate;
		m_filters = analysis::kWeighting(sampleRate);
		m_stepLength = static_cast<uint32_t>(std::max(1L, std::lround(g_publishSeconds * sampleRate)));
		m_filterState = {};
		m_history = {};
		m_stepFrames = 0;
		m_stepEnergy = 0.0;
		m_stepCount = 0;
		m_stepIndex = 0;
		m_windowTruePeak.fill(0.0f);
		m_momentary.store(g_nothing);
		m_shortTerm.store(g_nothing);
		// Blocks start again where playback goes on, so none spans the restart.
		m_playingSteps = 0;
		m_wasMeasuring = false;
		m_freshSamples = 0;
		for (std::atomic<float>& peak : m_frameTruePeak)
			peak.store(0.0f, std::memory_order_relaxed);
		if (!keep)
			clear();
		publish();
	}

	void LoudnessMeter::clear() noexcept
	{
		m_blocks.clear();
		m_shortTerms.clear();
		m_momentaryMax.reset();
		m_shortTermMax.reset();
		m_truePeakMax.fill(0.0f);
		m_measuredFrames = 0;
		m_playingSteps = 0;
	}

	void LoudnessMeter::process(
		const float* const* audio, int channels, uint32_t frames, bool measuring, const double* weights) noexcept
	{
		channels = std::clamp(channels, 0, g_maxMeterChannels);
		const uint32_t resets = m_resets.load(std::memory_order_acquire);
		const bool afterReset = resets != m_resetsSeen;
		if (afterReset)
		{
			m_resetsSeen = resets;
			clear();
		}
		const uint32_t holdResets = m_holdResets.load(std::memory_order_acquire);
		const bool afterHoldReset = holdResets != m_holdResetsSeen;
		if (afterHoldReset)
		{
			m_holdResetsSeen = holdResets;
			m_truePeakHold.fill(0.0f);
		}
		// Playback stopped within a step: what played of it counts, unless a reset came since.
		if (m_wasMeasuring && !measuring && !afterReset)
			stop();
		if (channels != m_channels)
		{
			// Channels that come back start without what they measured before.
			for (size_t c = static_cast<size_t>(std::max(m_channels, 0)); c < static_cast<size_t>(channels); ++c)
			{
				m_windowTruePeak[c] = 0.0f;
				m_truePeakMax[c] = 0.0f;
				m_truePeakHold[c] = 0.0f;
				m_truePeak[c].store(0.0f, std::memory_order_relaxed);
				m_publishedTruePeakHold[c].store(0.0f, std::memory_order_relaxed);
				m_frameTruePeak[c].store(0.0f, std::memory_order_relaxed);
				m_publishedTruePeakMax[c].store(0.0f, std::memory_order_relaxed);
			}
			m_channels = channels;
			m_filterState = {};
			m_history = {};
			m_publishedChannels.store(channels, std::memory_order_release); // after the values it cleared (read)
		}
		if (measuring && (!m_wasMeasuring || afterReset))
		{
			// Playback starts, or a reset comes while it plays: a fresh step, blocks of only the steps from here on and
			// fresh K-weighting filters, whose high pass would carry loud low frequencies on for about 10 ms, so no
			// block or true peak holds audio from while the transport stood or from before the reset.
			m_stepEnergy = 0.0;
			m_stepFrames = 0;
			m_playingSteps = 0;
			m_filterState = {};
			m_windowTruePeak.fill(0.0f);
			// The interpolator holds only new samples from the g_taps / 4th on.
			m_freshSamples = (g_taps / 4) - 1;
		}
		m_wasMeasuring = measuring;
		std::array<float, g_maxMeterChannels> blockTruePeak{}; // for the frame's reading
		const analysis::Biquad& shelf = m_filters[0];
		const analysis::Biquad& highPass = m_filters[1];
		constexpr int length = g_taps / 4;
		for (uint32_t i = leaveOut(m_startAfter, frames); i < frames; ++i)
		{
			double energy = 0.0;
			for (size_t c = 0; c < static_cast<size_t>(channels); ++c)
			{
				const float sample = audio[c][i];
				// K-weighting: the shelf, then the high pass, transposed direct form II.
				std::array<double, 4>& z = m_filterState[c];
				const double x = sample;
				const double y1 = (shelf.b0 * x) + z[0];
				z[0] = (shelf.b1 * x) - (shelf.a1 * y1) + z[1];
				z[1] = (shelf.b2 * x) - (shelf.a2 * y1);
				const double y2 = (highPass.b0 * y1) + z[2];
				z[2] = (highPass.b1 * y1) - (highPass.a1 * y2) + z[3];
				z[3] = (highPass.b2 * y1) - (highPass.a2 * y2);
				energy += y2 * y2 * (weights != nullptr ? weights[c] : 1.0);

				// True peak: the sample and the three points between it and the one before, interpolated.
				std::array<float, g_taps / 2>& history = m_history[c];
				history[static_cast<size_t>(m_historyIndex)] = sample;
				history[static_cast<size_t>(m_historyIndex) + static_cast<size_t>(length)] = sample;
				float peak = std::abs(sample);
				const float* newest = history.data() + m_historyIndex + length; // newest[-k] is k samples ago
				// Right after playback starts, the points between the samples would still read audio from before.
				for (int phase = 0; phase < 4 && m_freshSamples == 0; ++phase)
				{
					double interpolated = 0.0;
					for (int k = 0; k < length; ++k)
						interpolated +=
							m_interpolator[static_cast<size_t>(phase) + (4 * static_cast<size_t>(k))] * newest[-k];
					peak = std::max(peak, static_cast<float>(std::abs(interpolated)));
				}
				m_windowTruePeak[c] = std::max(m_windowTruePeak[c], peak);
				blockTruePeak[c] = std::max(blockTruePeak[c], peak);
			}
			m_historyIndex = (m_historyIndex + 1) % length;
			if (m_freshSamples > 0)
				--m_freshSamples;
			m_stepEnergy += energy;
			if (++m_stepFrames == m_stepLength)
				step(measuring);
		}
		// The hold before the frame's held true peak, and after a reset of the hold replacing it, as the level meter's
		// peakMax and frame peak (LevelMeter::process).
		for (size_t c = 0; c < static_cast<size_t>(channels); ++c)
		{
			m_truePeakHold[c] = std::max(m_truePeakHold[c], blockTruePeak[c]);
			m_publishedTruePeakHold[c].store(m_truePeakHold[c], std::memory_order_relaxed);
			if (afterHoldReset)
				m_frameTruePeak[c].store(blockTruePeak[c], std::memory_order_release);
			else
				raise(m_frameTruePeak[c], blockTruePeak[c]);
		}
	}

	void LoudnessMeter::step(bool measuring) noexcept
	{
		const double meanSquare = m_stepEnergy / m_stepLength;
		m_stepEnergy = 0.0;
		m_stepFrames = 0;
		m_steps[static_cast<size_t>(m_stepIndex)] = meanSquare;
		m_stepIndex = (m_stepIndex + 1) % g_steps;
		m_stepCount = std::min(m_stepCount + 1, g_steps);
		// The mean square of the last steps.
		const auto last = [this](int steps)
		{
			double sum = 0.0;
			for (int k = 1; k <= steps; ++k)
				sum += m_steps[static_cast<size_t>((m_stepIndex - k + g_steps) % g_steps)];
			return sum / steps;
		};
		const double momentary = m_stepCount >= 4 ? last(4) : 0.0;
		const double shortTerm = m_stepCount >= g_steps ? last(g_steps) : 0.0;
		m_momentary.store(momentary > 0.0 ? toLoudness(momentary) : g_nothing, std::memory_order_relaxed);
		m_shortTerm.store(shortTerm > 0.0 ? toLoudness(shortTerm) : g_nothing, std::memory_order_relaxed);

		m_playingSteps = measuring ? m_playingSteps + 1 : 0;
		if (measuring)
		{
			m_measuredFrames += m_stepLength;
			// Blocks of 400 ms every 100 ms, and of 3 s every second, from where playback started: none holds audio
			// from while the transport stood.
			if (m_playingSteps >= 4 && momentary > 0.0)
			{
				m_blocks.add(momentary);
				m_momentaryMax = std::max(m_momentaryMax.value_or(-1e9), toLoudness(momentary));
			}
			if (m_playingSteps >= g_steps && shortTerm > 0.0)
			{
				m_shortTermMax = std::max(m_shortTermMax.value_or(-1e9), toLoudness(shortTerm));
				if ((m_playingSteps - g_steps) % 10 == 0)
					m_shortTerms.add(shortTerm);
			}
			for (size_t c = 0; c < static_cast<size_t>(m_channels); ++c)
				m_truePeakMax[c] = std::max(m_truePeakMax[c], m_windowTruePeak[c]);
		}
		publish();
		m_windowTruePeak.fill(0.0f);
	}

	void LoudnessMeter::stop() noexcept
	{
		// What played of the step counts as if the step ended at the stop, with the 400 ms and 3 s blocks that end
		// there. Their oldest step lies partly before them, and the part they reach is taken at that step's mean
		// square.
		if (m_stepFrames == 0)
			return;
		m_measuredFrames += m_stepFrames;
		const double played = static_cast<double>(m_stepFrames) / m_stepLength;
		const auto block = [this, played](int steps)
		{
			double sum = m_stepEnergy / m_stepLength; // in steps' mean squares
			for (int k = 1; k < steps; ++k)
				sum += m_steps[static_cast<size_t>((m_stepIndex - k + g_steps) % g_steps)];
			sum += (1.0 - played) * m_steps[static_cast<size_t>((m_stepIndex - steps + g_steps) % g_steps)];
			return sum / steps;
		};
		if (m_playingSteps >= 4)
			if (const double momentary = block(4); momentary > 0.0)
			{
				m_blocks.add(momentary);
				m_momentaryMax = std::max(m_momentaryMax.value_or(-1e9), toLoudness(momentary));
			}
		if (m_playingSteps >= g_steps)
			if (const double shortTerm = block(g_steps); shortTerm > 0.0)
				m_shortTermMax = std::max(m_shortTermMax.value_or(-1e9), toLoudness(shortTerm));
		for (size_t c = 0; c < static_cast<size_t>(m_channels); ++c)
			m_truePeakMax[c] = std::max(m_truePeakMax[c], m_windowTruePeak[c]);
		publish();
	}

	void LoudnessMeter::publish() noexcept
	{
		// Integrated: the blocks above the absolute gate, then those above 10 LU below their loudness.
		double integrated = g_nothing;
		if (const auto [meanSquare, blocks] = m_blocks.above(g_absoluteGate); blocks > 0)
			if (const auto [gated, count] = m_blocks.above(toLoudness(meanSquare) - 10.0); count > 0)
				integrated = toLoudness(gated);
		// Loudness range: the short-term blocks above 20 LU below their loudness, from the 10th to the 95th
		// percentile.
		double range = g_nothing;
		if (const auto [meanSquare, blocks] = m_shortTerms.above(g_absoluteGate); blocks > 0)
		{
			const double gate = toLoudness(meanSquare) - 20.0;
			uint64_t total = 0;
			for (int bin = 0; bin < Histogram::g_bins; ++bin)
				if (g_absoluteGate + ((bin + 0.5) / 10.0) > gate)
					total += m_shortTerms.count[static_cast<size_t>(bin)];
			std::optional<double> low;
			std::optional<double> high;
			uint64_t seen = 0;
			for (int bin = 0; bin < Histogram::g_bins && total > 0; ++bin)
			{
				const double center = g_absoluteGate + ((bin + 0.5) / 10.0);
				if (center <= gate)
					continue;
				seen += m_shortTerms.count[static_cast<size_t>(bin)];
				if (!low && static_cast<double>(seen) >= 0.10 * static_cast<double>(total))
					low = center;
				if (!high && static_cast<double>(seen) >= 0.95 * static_cast<double>(total))
					high = center;
			}
			if (low && high)
				range = *high - *low;
		}
		m_integrated.store(integrated, std::memory_order_relaxed);
		m_range.store(range, std::memory_order_relaxed);
		m_publishedMomentaryMax.store(m_momentaryMax.value_or(g_nothing), std::memory_order_relaxed);
		m_publishedShortTermMax.store(m_shortTermMax.value_or(g_nothing), std::memory_order_relaxed);
		m_seconds.store(static_cast<double>(m_measuredFrames) / m_sampleRate, std::memory_order_relaxed);
		for (size_t c = 0; c < static_cast<size_t>(g_maxMeterChannels); ++c)
		{
			m_truePeak[c].store(m_windowTruePeak[c], std::memory_order_relaxed);
			m_publishedTruePeakMax[c].store(m_truePeakMax[c], std::memory_order_relaxed);
		}
	}

	LoudnessReading LoudnessMeter::read() const noexcept
	{
		LoudnessReading reading;
		reading.momentary = value(m_momentary.load(std::memory_order_relaxed));
		reading.shortTerm = value(m_shortTerm.load(std::memory_order_relaxed));
		reading.momentaryMax = value(m_publishedMomentaryMax.load(std::memory_order_relaxed));
		reading.shortTermMax = value(m_publishedShortTermMax.load(std::memory_order_relaxed));
		reading.integrated = value(m_integrated.load(std::memory_order_relaxed));
		reading.range = value(m_range.load(std::memory_order_relaxed));
		reading.seconds = m_seconds.load(std::memory_order_relaxed);
		reading.channels = m_publishedChannels.load(std::memory_order_acquire);
		for (size_t c = 0; c < static_cast<size_t>(reading.channels); ++c)
		{
			reading.truePeak[c] = m_truePeak[c].load(std::memory_order_relaxed);
			reading.truePeakMax[c] = m_publishedTruePeakMax[c].load(std::memory_order_relaxed);
			reading.truePeakHold[c] = m_publishedTruePeakHold[c].load(std::memory_order_relaxed);
		}
		return reading;
	}

	LoudnessReading LoudnessMeter::readFrame() noexcept
	{
		// The true peaks first, then the hold that limits them, as LevelMeter::readFrame.
		std::array<float, g_maxMeterChannels> peaks{};
		for (size_t c = 0; c < peaks.size(); ++c)
			peaks[c] = m_frameTruePeak[c].exchange(0.0f, std::memory_order_acquire);
		LoudnessReading reading = read();
		for (size_t c = 0; c < static_cast<size_t>(reading.channels); ++c)
			reading.truePeak[c] = std::min(peaks[c], reading.truePeakHold[c]);
		return reading;
	}

	void LoudnessMeter::resetTruePeakHold() noexcept
	{
		// The audio thread clears its own at its next block, as LevelMeter::reset.
		for (std::atomic<float>& peak : m_publishedTruePeakHold)
			peak.store(0.0f, std::memory_order_relaxed);
		m_holdResets.fetch_add(1, std::memory_order_release);
	}

	void LoudnessMeter::reset() noexcept
	{
		// The audio thread starts over at its next block; until then reads show nothing measured.
		m_integrated.store(g_nothing, std::memory_order_relaxed);
		m_range.store(g_nothing, std::memory_order_relaxed);
		m_publishedMomentaryMax.store(g_nothing, std::memory_order_relaxed);
		m_publishedShortTermMax.store(g_nothing, std::memory_order_relaxed);
		m_seconds.store(0.0, std::memory_order_relaxed);
		for (std::atomic<float>& peak : m_publishedTruePeakMax)
			peak.store(0.0f, std::memory_order_relaxed);
		m_resets.fetch_add(1, std::memory_order_release);
	}
}
