// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/analysis/statistics.h"
#include "engine/analysis/fft.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <limits>
#include <vector>

namespace gnubase::engine::analysis
{
	namespace
	{
		constexpr double g_pi = 3.14159265358979323846;
		constexpr double g_hold = 0.020;    // seconds below the close threshold that close a section
		constexpr double g_rmsPart = 0.010; // seconds: Max. RMS windows start this far apart
		constexpr int g_mantissaBits = 24;  // a float's
		constexpr int g_floatDepth = 32;

		constexpr size_t g_pitchFft = 8192;     // the zero-padded FFT of the pitch window's spectrum
		constexpr double g_pitchLow = 40.0;     // Hz, the lowest fundamental estimated
		constexpr double g_pitchHigh = 2000.0;  // Hz, the highest
		constexpr size_t g_pitchHarmonics = 32; // the most harmonics a salience sums
		constexpr double g_subharmonic = 0.8;   // a subharmonic this close to the strongest salience is the fundamental
		constexpr double g_fundamental = 0.2;   // the fundamental bin's share of the loudest harmonic required
		constexpr double g_clarity = 4.0;       // the strongest salience over the average one, for a clear pitch

		double linear(double decibels)
		{
			return std::pow(10.0, decibels / 20.0);
		}

		int64_t frames(double seconds, double sampleRate)
		{
			return std::max<int64_t>(0, std::llround(seconds * sampleRate));
		}

		// The bits a sample needs: the fewest b for which sample * 2^(b - 1) is a whole number, 32 beyond 24.
		int bitsOf(double sample)
		{
			int exponent = 0;
			const double mantissa = std::frexp(std::abs(sample), &exponent); // from 0.5 to 1
			auto bits = static_cast<uint32_t>(std::ldexp(mantissa, g_mantissaBits));
			int zeros = 0;
			for (; (bits & 1U) == 0 && zeros < g_mantissaBits; bits >>= 1U)
				++zeros;
			const int needed = g_mantissaBits + 1 - exponent - zeros;
			return needed > g_mantissaBits ? g_floatDepth : std::max(1, needed);
		}
	}

	SilenceDetector::SilenceDetector(double sampleRate, int channels, const SilenceSettings& settings)
		: m_sampleRate(sampleRate), m_channels(std::max(channels, 1)), m_settings(settings),
		  m_open(linear(settings.openThreshold)), m_close(linear(settings.closeThreshold)),
		  m_hold(frames(g_hold, sampleRate)), m_minimumOpen(frames(settings.minimumOpen, sampleRate)),
		  m_minimumClosed(frames(settings.minimumClosed, sampleRate))
	{
	}

	void SilenceDetector::feed(const float* frames, size_t count)
	{
		const auto channels = static_cast<size_t>(m_channels);
		for (size_t i = 0; i < count; ++i, ++m_frame)
		{
			double level = 0.0;
			for (size_t c = 0; c < channels; ++c)
				level = std::max(level, static_cast<double>(std::abs(frames[(i * channels) + c])));
			if (m_start < 0)
			{
				if (level >= m_open && m_frame >= m_reopen)
					m_start = m_last = m_frame;
			}
			else if (level >= m_close)
			{
				m_last = m_frame;
			}
			else if (m_frame - m_last > m_hold && m_frame >= m_start + m_minimumOpen)
			{
				close(m_frame);
			}
		}
	}

	void SilenceDetector::close(int64_t limit)
	{
		const int64_t end = std::min(limit, std::max(m_last + 1, m_start + m_minimumOpen));
		m_sections.push_back({m_start, end});
		m_reopen = end + m_minimumClosed;
		m_start = -1;
	}

	std::vector<Section> SilenceDetector::finish()
	{
		if (m_start >= 0)
			close(m_frame);

		std::vector<Section> result;
		const int64_t preRoll = frames(m_settings.preRoll, m_sampleRate);
		const int64_t postRoll = frames(m_settings.postRoll, m_sampleRate);
		for (const Section& section : m_sections)
		{
			const Section wide = {
				std::max<int64_t>(0, section.start - preRoll), std::min(m_frame, section.end + postRoll)};
			if (!result.empty() && wide.start <= result.back().end)
				result.back().end = std::max(result.back().end, wide.end);
			else
				result.push_back(wide);
		}
		return result;
	}

	PitchEstimator::PitchEstimator(double sampleRate)
		: m_rate(sampleRate), m_decimation(std::max<size_t>(1, static_cast<size_t>(sampleRate / 12000.0)))
	{
		m_rate /= static_cast<double>(m_decimation);
		m_pending.reserve(2048);
	}

	void PitchEstimator::keepWindow()
	{
		if (m_pending.size() < static_cast<size_t>(std::ceil(2.0 * m_rate / 40.0)))
			return;
		double sum = 0.0;
		double squares = 0.0;
		for (const double sample : m_pending)
		{
			sum += sample;
			squares += sample * sample;
		}
		const double mean = sum / static_cast<double>(m_pending.size());
		const double energy = (squares / static_cast<double>(m_pending.size())) - (mean * mean);
		if (energy <= std::max(m_energy, 1e-10))
			return;
		m_energy = energy;
		m_best = m_pending;
	}

	void PitchEstimator::feed(const float* samples, size_t count, size_t stride)
	{
		for (size_t i = 0; i < count; ++i)
		{
			m_sum += samples[i * stride];
			if (++m_count < m_decimation)
				continue;
			m_pending.push_back(m_sum / static_cast<double>(m_decimation));
			m_count = 0;
			m_sum = 0.0;
			if (m_pending.size() == 2048)
			{
				keepWindow();
				m_pending.clear();
			}
		}
	}

	std::optional<double> PitchEstimator::finish()
	{
		keepWindow();
		if (m_best.empty())
			return std::nullopt;

		// The magnitude spectrum of the loudest window, Hann-windowed and zero-padded.
		const size_t length = m_best.size();
		std::vector<std::complex<double>> data(g_pitchFft);
		for (size_t i = 0; i < length; ++i)
		{
			const double hann =
				0.5 - (0.5 * std::cos(2.0 * g_pi * static_cast<double>(i) / static_cast<double>(length - 1)));
			data[i] = hann * m_best[i];
		}
		Fft(g_pitchFft).transform(data);
		const size_t bins = (g_pitchFft / 2) + 1;
		std::vector<double> magnitude(bins);
		for (size_t k = 0; k < bins; ++k)
			magnitude[k] = std::abs(data[k]);
		const double binWidth = m_rate / static_cast<double>(g_pitchFft);
		const double nyquist = m_rate / 2.0;
		const double highest = std::min(g_pitchHigh, nyquist);

		// The magnitude between bins, linearly.
		const auto magnitudeAt = [&](double frequency)
		{
			if (!(frequency > 0.0) || frequency >= nyquist)
				return 0.0;
			const double at = frequency / binWidth;
			const size_t below = std::min(bins - 1, static_cast<size_t>(at));
			const size_t above = std::min(bins - 1, below + 1);
			const double fraction = at - static_cast<double>(below);
			return (magnitude[below] * (1.0 - fraction)) + (magnitude[above] * fraction);
		};
		// The harmonic salience of a fundamental: its harmonics' magnitudes, weighted down with their number.
		const auto salience = [&](double fundamental)
		{
			const size_t harmonics = std::min(g_pitchHarmonics, static_cast<size_t>(nyquist / fundamental));
			double sum = 0.0;
			for (size_t k = 1; k <= harmonics; ++k)
				sum += magnitudeAt(static_cast<double>(k) * fundamental) / static_cast<double>(k);
			return sum;
		};

		// The salience of every candidate fundamental, one per bin from the lowest to the highest.
		const auto first = static_cast<size_t>(std::ceil(g_pitchLow / binWidth));
		const auto last = static_cast<size_t>(std::floor(highest / binWidth));
		if (last < first)
			return std::nullopt;
		std::vector<double> saliences(last - first + 1);
		double total = 0.0;
		for (size_t i = 0; i < saliences.size(); ++i)
		{
			saliences[i] = salience(static_cast<double>(first + i) * binWidth);
			total += saliences[i];
		}
		const double average = total / static_cast<double>(saliences.size());
		std::vector<double> sorted(saliences);
		const size_t middle = sorted.size() / 2;
		std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(middle), sorted.end());
		const double median = sorted[middle];

		// The strongest fundamental by salience, not the loudest bin: a subharmonic whose harmonic series carries
		// nearly as much is the fundamental of a series whose overtones are louder.
		const size_t strongest =
			static_cast<size_t>(std::max_element(saliences.begin(), saliences.end()) - saliences.begin());
		const double strongestSalience = saliences[strongest];
		const double strongestFrequency = static_cast<double>(first + strongest) * binWidth;
		double fundamental = strongestFrequency;
		for (size_t divisor = 2; strongestFrequency / static_cast<double>(divisor) >= g_pitchLow; ++divisor)
		{
			if (salience(strongestFrequency / static_cast<double>(divisor)) >= g_subharmonic * strongestSalience)
				fundamental = strongestFrequency / static_cast<double>(divisor);
		}

		// Refine between bins with a parabola through the salience around the fundamental, in log frequency.
		const double step = binWidth / fundamental;
		const double left = salience(fundamental * std::exp(-step));
		const double center = salience(fundamental);
		const double right = salience(fundamental * std::exp(step));
		const double curve = left - (2.0 * center) + right;
		const double shift = curve != 0.0 ? std::clamp(0.5 * (left - right) / curve, -0.5, 0.5) : 0.0;
		fundamental *= std::exp(shift * step);

		// A pitch needs its fundamental present (not only a subharmonic of an unsupported high tone) and a
		// salience peak clear over the spectrum's average: noise, drums and a flat salience give none.
		const size_t harmonics = std::min(g_pitchHarmonics, static_cast<size_t>(nyquist / fundamental));
		double loudestHarmonic = 0.0;
		for (size_t k = 1; k <= harmonics; ++k)
			loudestHarmonic = std::max(loudestHarmonic, magnitudeAt(static_cast<double>(k) * fundamental));
		if (magnitudeAt(fundamental) < g_fundamental * loudestHarmonic)
			return std::nullopt;
		if (!(strongestSalience > g_clarity * average) || !(strongestSalience > g_clarity * median))
			return std::nullopt;
		if (fundamental < g_pitchLow || fundamental > g_pitchHigh)
			return std::nullopt;
		return fundamental;
	}

	StatisticsMeter::StatisticsMeter(double sampleRate, int channels)
		: m_part(std::max<int64_t>(1, frames(g_rmsPart, sampleRate)))
	{
		for (int c = 0; c < std::max(channels, 1); ++c)
			m_channels.emplace_back(sampleRate);
		for (Channel& channel : m_channels)
		{
			channel.statistics.minSample = std::numeric_limits<double>::infinity();
			channel.statistics.maxSample = -std::numeric_limits<double>::infinity();
		}
	}

	void StatisticsMeter::feed(const float* frames, size_t count)
	{
		if (count == 0)
			return;
		const size_t channels = m_channels.size();
		const auto window = static_cast<int64_t>(m_channels.front().parts.size()) * m_part;
		for (size_t c = 0; c < channels; ++c)
			m_channels[c].pitch.feed(frames + c, count, channels);
		for (size_t i = 0; i < count; ++i)
		{
			++m_frames;
			const bool partEnds = m_frames % m_part == 0;
			for (size_t c = 0; c < channels; ++c)
			{
				Channel& channel = m_channels[c];
				ChannelStatistics& statistics = channel.statistics;
				const double x = frames[(i * channels) + c];
				statistics.minSample = std::min(statistics.minSample, x);
				statistics.maxSample = std::max(statistics.maxSample, x);
				statistics.peak = std::max(statistics.peak, std::abs(x));
				if (x != 0.0)
					statistics.bitDepth = std::max(statistics.bitDepth, bitsOf(x));
				channel.sum += x;
				channel.squares += x * x;
				channel.part += x * x;
				if (!partEnds)
					continue;
				std::rotate(channel.parts.begin(), channel.parts.begin() + 1, channel.parts.end());
				channel.parts.back() = channel.part;
				channel.part = 0.0;
				if (m_frames >= window)
				{
					double squares = 0.0;
					for (const double part : channel.parts)
						squares += part;
					statistics.maxRms = std::max(statistics.maxRms, std::sqrt(squares / static_cast<double>(window)));
				}
			}
		}
	}

	std::vector<ChannelStatistics> StatisticsMeter::finish()
	{
		std::vector<ChannelStatistics> result;
		for (Channel& channel : m_channels)
		{
			ChannelStatistics statistics = channel.statistics;
			if (m_frames == 0)
			{
				statistics.minSample = statistics.maxSample = 0.0;
			}
			else
			{
				const auto count = static_cast<double>(m_frames);
				statistics.dcOffset = channel.sum / count;
				statistics.averageRms = std::sqrt(channel.squares / count);
				if (m_frames < static_cast<int64_t>(channel.parts.size()) * m_part)
					statistics.maxRms = statistics.averageRms;
			}
			statistics.pitch = channel.pitch.finish();
			result.push_back(statistics);
		}
		return result;
	}
}
