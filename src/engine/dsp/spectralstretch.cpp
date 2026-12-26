// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/dsp/spectralstretch.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace gnubase::engine::dsp
{
	namespace
	{
		constexpr double g_pi = 3.14159265358979323846;
		constexpr size_t g_overlap = 4;           // windows over each output frame
		constexpr double g_attack = 0.1;          // a partial that was quieter than this times what it is starts anew
		constexpr double g_envelopeWidth = 300.0; // Hz either way: wider than voices' partials are apart
		constexpr double g_longestHold = 8.0;     // seconds a magnitude takes to decay by 60 dB just below a freeze
		constexpr double g_rounding = 1e-4;       // frames: what sums of blocks may be off by
		constexpr uint32_t g_seed = 0x2545F491;

		size_t windowFrames(double sampleRate, double milliseconds)
		{
			const double frames =
				sampleRate * std::clamp(milliseconds, g_minSpectralWindow, g_maxSpectralWindow) / 1000.0;
			return size_t{1} << static_cast<size_t>(std::max(6L, std::lround(std::log2(frames))));
		}

		// A phase within half a turn of 0.
		double wrapped(double phase)
		{
			return phase - (2.0 * g_pi * std::round(phase / (2.0 * g_pi)));
		}
	}

	SpectralStretcher::SpectralStretcher(
		int channels, double sampleRate, size_t maxBlockFrames, bool smearing, const SpectralSettings& settings)
		: m_size(windowFrames(sampleRate, settings.window)), m_hop(m_size / g_overlap), m_fft(m_size), m_window(m_size),
		  m_smearing(smearing),
		  m_envelopeReach(std::max<size_t>(
			  1, static_cast<size_t>(std::lround(g_envelopeWidth * static_cast<double>(m_size) / sampleRate)))),
		  m_channels(static_cast<size_t>(channels)), m_now(m_size), m_past(m_size), m_out(m_size),
		  m_magnitudes((m_size / 2) + 1), m_sums((m_size / 2) + 2), m_phases((m_size / 2) + 1), m_weight(m_size)
	{
		for (size_t n = 0; n < m_size; ++n)
			m_window[n] = 0.5 - (0.5 * std::cos(2.0 * g_pi * static_cast<double>(n) / static_cast<double>(m_size)));
		const double amount = std::clamp(settings.smear, 0.0, 100.0) / 100.0;
		// The time to decay grows with the square of the amount; at the end nothing decays.
		const double seconds = g_longestHold * amount * amount;
		if (amount >= 1.0)
			m_hold = 1.0;
		else if (seconds > 0.0)
			m_hold = std::pow(10.0, -3.0 * static_cast<double>(m_hop) / (seconds * sampleRate));
		for (Channel& channel : m_channels)
		{
			// From a start pad before where the output is to one after it, and what makes a block of output at the
			// lowest ratio, 0.1, with a block to spare.
			channel.input.resize((3 * startPad()) + (11 * maxBlockFrames) + (10 * m_hop));
			channel.output.resize(m_size);
			channel.before.resize((m_size / 2) + 1);
			channel.held.resize((m_size / 2) + 1);
		}
		reset();
	}

	void SpectralStretcher::reset() noexcept
	{
		for (Channel& channel : m_channels)
		{
			std::fill(channel.output.begin(), channel.output.end(), 0.0);
			std::fill(channel.before.begin(), channel.before.end(), 0.0);
			std::fill(channel.held.begin(), channel.held.end(), 0.0);
		}
		std::fill(m_weight.begin(), m_weight.end(), 0.0);
		m_first = 0;
		m_stored = 0;
		m_at = static_cast<double>(startPad());
		m_due = 0.0;
		m_read = m_hop;
		m_final = false;
		m_random = g_seed;
	}

	double SpectralStretcher::reach() const noexcept
	{
		// Until its end the output needs a start pad of input after it: a window's half, and the hop that startPad has
		// before the first one. After the end comes silence, up to the window whose first hop is the output's end,
		// which is the latency behind the windows' middles.
		const auto end = static_cast<double>(m_first + static_cast<int64_t>(m_stored));
		if (m_final)
			return ((end - m_at) * m_ratio) + static_cast<double>(latency()) - m_due;
		return ((end - static_cast<double>(startPad()) - m_at) * m_ratio) - m_due;
	}

	size_t SpectralStretcher::ready() const noexcept
	{
		const double beyond = reach() + g_rounding;
		return beyond < 0.0 ? 0 : static_cast<size_t>(beyond / static_cast<double>(m_hop)) + 1;
	}

	void SpectralStretcher::settle() noexcept
	{
		if (m_final) // no input comes that another ratio could hold for
			return;
		const double beyond = reach();
		const double on = (beyond + m_due) / m_ratio; // input frames to its end
		if (beyond + g_rounding >= 0.0 || on <= 0.0)
			return;
		m_at += on;
		m_due = -beyond;
	}

	void SpectralStretcher::setRatio(double ratio) noexcept
	{
		settle();
		m_ratio = ratio;
	}

	size_t SpectralStretcher::inputRequired() const noexcept
	{
		if (m_final)
			return 0;
		const double needed = static_cast<double>(ready() * m_hop) - reach();
		return static_cast<size_t>(std::max(1.0, std::ceil((needed / m_ratio) - g_rounding)));
	}

	void SpectralStretcher::process(const float* const* input, size_t frames, bool final) noexcept
	{
		if (m_final)
			return;
		settle();
		// What lies before the window that ends a hop before the output isn't needed any more.
		const auto keep = static_cast<int64_t>(m_at) - static_cast<int64_t>(startPad()) - 1;
		const auto drop = static_cast<size_t>(std::clamp<int64_t>(keep - m_first, 0, static_cast<int64_t>(m_stored)));
		const size_t left = m_stored - drop;
		const size_t taken = std::min(frames, m_channels.front().input.size() - left);
		for (size_t c = 0; c < m_channels.size(); ++c)
		{
			std::vector<float>& stored = m_channels[c].input;
			std::copy(stored.begin() + static_cast<std::ptrdiff_t>(drop),
				stored.begin() + static_cast<std::ptrdiff_t>(m_stored), stored.begin());
			std::copy_n(input[c], taken, stored.begin() + static_cast<std::ptrdiff_t>(left));
		}
		m_first += static_cast<int64_t>(drop);
		m_stored = left + taken;
		m_final = final;
	}

	size_t SpectralStretcher::retrieve(float* const* output, size_t frames) noexcept
	{
		size_t done = 0;
		while (done < frames)
		{
			if (m_read == m_hop)
			{
				if (ready() == 0)
					break;
				m_at += m_due / m_ratio;
				m_due = static_cast<double>(m_hop);
				synthesize();
			}
			const size_t count = std::min(frames - done, m_hop - m_read);
			for (size_t c = 0; c < m_channels.size(); ++c)
				for (size_t n = 0; n < count; ++n)
				{
					const double weight = m_weight[m_read + n];
					output[c][done + n] =
						weight > 1e-6 ? static_cast<float>(m_channels[c].output[m_read + n] / weight) : 0.0F;
				}
			done += count;
			m_read += count;
		}
		return done;
	}

	void SpectralStretcher::analyze(
		const Channel& channel, int64_t center, std::vector<std::complex<double>>& spectrum) noexcept
	{
		// The middle of the window comes first, so that a partial's phase is the same in all bins around its peak.
		const auto half = static_cast<int64_t>(m_size / 2);
		for (size_t n = 0; n < m_size; ++n)
		{
			const int64_t at = center - half + static_cast<int64_t>(n) - m_first;
			const double sample =
				at >= 0 && at < static_cast<int64_t>(m_stored) ? channel.input[static_cast<size_t>(at)] : 0.0;
			spectrum[(n + (m_size / 2)) % m_size] = sample * m_window[n];
		}
		m_fft.transform(spectrum);
	}

	void SpectralStretcher::synthesize() noexcept
	{
		// The hop that went out makes room for the window's last one.
		const auto shift = [this](std::vector<double>& sums)
		{
			std::copy(sums.begin() + static_cast<std::ptrdiff_t>(m_hop), sums.end(), sums.begin());
			std::fill(sums.end() - static_cast<std::ptrdiff_t>(m_hop), sums.end(), 0.0);
		};
		for (Channel& channel : m_channels)
			shift(channel.output);
		shift(m_weight);
		for (size_t n = 0; n < m_size; ++n)
			m_weight[n] += m_window[n] * m_window[n];
		if (m_smearing)
			for (double& phase : m_phases)
				phase = g_pi * random();

		const auto center = static_cast<int64_t>(std::llround(m_at + g_rounding));
		for (Channel& channel : m_channels)
		{
			analyze(channel, center, m_now);
			if (m_smearing)
				smear(channel);
			else
				moveOn(channel);
			// Before the formants change its level: moveOn compares it with the input's to find attacks.
			std::copy_n(m_out.begin(), channel.before.size(), channel.before.begin());
			if (m_shapeFormants)
				shapeFormants(m_smearing ? channel.held : m_now);
			// Back to a real signal: the other half of the spectrum mirrors this one, and the inverse transform is the
			// forward one of the conjugate.
			m_out[0] = m_out[0].real();
			m_out[m_size / 2] = m_out[m_size / 2].real();
			for (size_t k = 1; k < m_size / 2; ++k)
			{
				m_out[m_size - k] = m_out[k];
				m_out[k] = std::conj(m_out[k]);
			}
			m_fft.transform(m_out);
			for (size_t n = 0; n < m_size; ++n)
				channel.output[n] +=
					m_out[(n + (m_size / 2)) % m_size].real() * m_window[n] / static_cast<double>(m_size);
		}
		m_read = 0;
	}

	void SpectralStretcher::moveOn(Channel& channel) noexcept
	{
		const size_t bins = (m_size / 2) + 1;
		for (size_t k = 0; k < bins; ++k)
			m_magnitudes[k] = std::abs(m_now[k]);
		analyze(channel, static_cast<int64_t>(std::llround(m_at + g_rounding)) - static_cast<int64_t>(m_hop), m_past);
		std::fill(m_out.begin(), m_out.end(), 0.0);
		const double turn = 2.0 * g_pi * static_cast<double>(m_hop) / static_cast<double>(m_size); // a bin's, per hop
		const auto louder = [this, bins](size_t a, size_t b) { return b >= bins || m_magnitudes[a] > m_magnitudes[b]; };
		size_t from = 0; // the first bin that belongs to the peak
		while (from < bins)
		{
			// The next peak, louder than the two bins after it, and down from it to where the next rise begins.
			size_t peak = from;
			while (peak + 1 < bins && (!louder(peak, peak + 1) || !louder(peak, peak + 2)))
				++peak;
			size_t to = peak + 1;
			while (to < bins && m_magnitudes[to] <= m_magnitudes[to - 1])
				++to;

			// How far the partial turned over the last hop of the input, and so its frequency.
			const double middle = turn * static_cast<double>(peak);
			const double turned = middle + wrapped(std::arg(m_now[peak]) - std::arg(m_past[peak]) - middle);
			const double bin = turned / turn;
			const auto shift = std::llround((m_pitch - 1.0) * bin);
			const auto target = static_cast<int64_t>(peak) + shift;
			if (target >= 0 && target < static_cast<int64_t>(bins))
			{
				const std::complex<double>& last = channel.before[static_cast<size_t>(target)];
				// A sound that starts there starts as it is, which keeps its attack.
				const double phase = std::abs(last) > g_attack * m_magnitudes[peak]
					? std::arg(last) + (turned * m_pitch) - std::arg(m_now[peak])
					: 0.0;
				const std::complex<double> rotation = std::polar(1.0, phase);
				for (size_t k = from; k < to; ++k)
				{
					const int64_t moved = static_cast<int64_t>(k) + shift;
					if (moved >= 0 && moved < static_cast<int64_t>(bins))
						m_out[static_cast<size_t>(moved)] += m_now[k] * rotation;
				}
			}
			from = to;
		}
	}

	void SpectralStretcher::smear(Channel& channel) noexcept
	{
		// Windows with random phases add up by their power, not their amplitude: half as loud, at four over each frame.
		constexpr double gain = 2.0;
		const size_t bins = channel.held.size();
		for (size_t k = 0; k < bins; ++k)
		{
			channel.held[k] *= m_hold;
			if (std::norm(m_now[k]) >= std::norm(channel.held[k]))
				channel.held[k] = m_now[k];
		}
		for (size_t k = 0; k < bins; ++k)
		{
			const double source = static_cast<double>(k) / m_pitch;
			const auto low = static_cast<size_t>(source);
			if (low >= bins)
			{
				m_out[k] = 0.0;
				continue;
			}
			// Between two bins by their magnitudes, with the phase of the louder one, so that what the channels differ
			// by stays: the random part is the same in all.
			const std::complex<double>& below = channel.held[low];
			const std::complex<double>& above = channel.held[std::min(low + 1, bins - 1)];
			const double part = source - static_cast<double>(low);
			const double first = std::abs(below);
			const double second = std::abs(above);
			m_out[k] = std::polar(gain * ((first * (1.0 - part)) + (second * part)),
				std::arg(first >= second ? below : above) + m_phases[k]);
		}
	}

	void SpectralStretcher::shapeFormants(const std::vector<std::complex<double>>& source) noexcept
	{
		// The envelope: the average magnitude around each bin of what m_out was made of. m_out has it where the pitch
		// shift put it.
		const size_t bins = m_magnitudes.size();
		const auto average = [this, bins](double bin)
		{
			const auto middle = static_cast<size_t>(std::clamp(std::round(bin), 0.0, static_cast<double>(bins - 1)));
			const size_t low = middle - std::min(middle, m_envelopeReach);
			const size_t high = std::min(bins, middle + m_envelopeReach + 1);
			return (m_sums[high] - m_sums[low]) / static_cast<double>(high - low);
		};
		m_sums[0] = 0.0;
		for (size_t k = 0; k < bins; ++k)
			m_sums[k + 1] = m_sums[k] + std::abs(source[k]);
		for (size_t k = 0; k < bins; ++k)
		{
			const double has = average(static_cast<double>(k) / m_pitch);
			const double wanted = average(static_cast<double>(k) / m_formants);
			m_out[k] *= has > 0.0 ? std::min(wanted / has, 100.0) : 0.0;
		}
	}

	double SpectralStretcher::random() noexcept
	{
		m_random = (m_random * 1664525U) + 1013904223U;
		return (static_cast<double>(m_random >> 8U) / 8388608.0) - 1.0;
	}
}
