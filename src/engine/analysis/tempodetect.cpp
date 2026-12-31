// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/analysis/tempodetect.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <numeric>
#include <optional>
#include <utility>

namespace gnubase::engine::analysis
{
	namespace
	{
		constexpr double g_frameRate = 200.0;     // onset envelope frames per second
		constexpr double g_blur = 2.0;            // frames: the envelope's Gaussian, for timing that wavers
		constexpr double g_waver = 0.06;          // how far a tempo may be off to count for another
		constexpr double g_wideBlur = 5.0;        // the same for finding the tempo, which wavers from beat to beat
		constexpr double g_slowest = 40.0;        // BPM
		constexpr double g_fastest = 240.0;       // BPM
		constexpr double g_preferred = 120.0;     // BPM, where the period's weighting peaks
		constexpr double g_octaves = 1.0;         // its width
		constexpr double g_keptOctaves = 0.4;     // its width around the tempo of beats kept, which it peaks at then
		constexpr double g_tightness = 25.0;      // how much beat tracking keeps to the period
		constexpr double g_keptTightness = 100.0; // the same after beats kept
		constexpr double g_keptLoudness = 1.0;    // after beats kept, all sounds count alike above that: the listener
												  // knows better than loudness which are the beats
		constexpr double g_snap = 0.125;          // of a beat: how far a beat moves onto a pulse
		constexpr double g_secondsPerMinute = 60.0;
		constexpr size_t g_step = 100;           // frames between two tempo estimates
		constexpr size_t g_span = 1600;          // frames an estimate listens to: 8 seconds
		constexpr double g_tempoStep = 1.02;     // from one tempo to the next in the choice
		constexpr size_t g_reach = 12;           // how many of them the tempo may change by in a step
		constexpr double g_steadiness = 0.05;    // how much a change by one costs
		constexpr double g_strengthScale = 17.7; // a steady tempo's strength: the width of the blur's peak
		// The spectral flux, seconds unless said otherwise.
		constexpr double g_fluxWindow = 0.04;
		constexpr double g_fluxHop = 0.01;
		constexpr double g_fluxCompression = 1000.0; // of the magnitudes, before their logarithm
		constexpr double g_fluxAround = 0.5;         // the average a peak must stand out from, either way
		constexpr double g_fluxOver = 1.5;           // how many times over it
		constexpr double g_fluxLeast = 0.4;          // of the usual peak
		constexpr double g_apart = 0.05;             // a peak nearer to an onset than that is the same sound
		constexpr double g_softWeight = 0.5;         // of the average onset: what the usual peak weighs
		constexpr double g_heardSlowest = 60.0;      // BPM: the slowest level of beats an ear hears
		constexpr double g_heardFastest = 180.0;     // BPM: the fastest one
		constexpr double g_levelNearly = 0.75;  // share of a level's beats a sound is under when nearly all have one
		constexpr double g_levelFilled = 0.9;   // the share when the sounds fill the level
		constexpr double g_levelBetween = 0.62; // of the beats' weight: the sounds between them from which they make
												// a level twice as fast
		constexpr double g_levelEqual = 0.95;   // up to which they only make it: as strong, the level is either
		constexpr double g_levelSwung = 0.25;   // share of the faster beats a sound two thirds between them is under
		constexpr double g_levelPlain = 0.25;   // of the beats' weight: up to which nothing sounds between them
		constexpr double g_levelWeaker = 0.85;  // of the weight a beat from it: how much weaker the sounds two beats
												// from a beat without one are, as the offbeats of a phrase's eighths
		constexpr size_t g_levelStretch = 2;    // beats without a sound in a row up to which they are scattered
		constexpr int g_levelSteps = 2;         // how often the level of the beats may be corrected

		// The onset envelope: the pulses' weights at their frames, blurred and scaled to a standard deviation of 1.
		std::vector<double> envelope(const std::vector<Pulse>& pulses, size_t frames, double blur)
		{
			std::vector<double> impulses(frames, 0.0);
			for (const Pulse& pulse : pulses)
			{
				const auto frame = std::llround(pulse.time * g_frameRate);
				if (frame >= 0 && static_cast<size_t>(frame) < frames)
					impulses[static_cast<size_t>(frame)] += std::max(pulse.weight, 0.0);
			}
			const auto radius = static_cast<int64_t>(3.0 * blur);
			std::vector<double> kernel;
			for (int64_t k = -radius; k <= radius; ++k)
				kernel.push_back(std::exp(-0.5 * static_cast<double>(k * k) / (blur * blur)));
			std::vector<double> blurred(frames, 0.0);
			double sum = 0.0;
			for (size_t n = 0; n < frames; ++n)
			{
				if (impulses[n] == 0.0)
					continue;
				for (int64_t k = -radius; k <= radius; ++k)
				{
					const auto at = static_cast<int64_t>(n) + k;
					if (at >= 0 && static_cast<size_t>(at) < frames)
						blurred[static_cast<size_t>(at)] += impulses[n] * kernel[static_cast<size_t>(k + radius)];
				}
			}
			for (const double value : blurred)
				sum += value * value;
			const double deviation = std::sqrt(sum / static_cast<double>(frames));
			if (deviation > 0.0)
				for (double& value : blurred)
					value /= deviation;
			return blurred;
		}

		// The beat period in frames around each g_step frames: the path through the local autocorrelations of the
		// envelope, weighted towards the preferred tempo, that has the most in it while its tempo changes little from
		// one to the next (Viterbi). Empty for material too short. With first, the period of the beats kept
		// up to frame from, that one is preferred instead.
		std::vector<double> periods(const std::vector<double>& envelope, double first, size_t from)
		{
			const auto shortest = static_cast<size_t>(g_frameRate * g_secondsPerMinute / g_fastest);
			const auto longest = static_cast<size_t>(g_frameRate * g_secondsPerMinute / g_slowest);
			if (envelope.size() <= shortest + 2)
				return {};
			std::vector<double> lags; // the tempos to choose from, evenly spaced as the ear hears them
			lags.push_back(static_cast<double>(shortest));
			while (lags.back() * g_tempoStep <= static_cast<double>(longest))
				lags.push_back(lags.back() * g_tempoStep);
			std::vector<double> preference;
			std::vector<size_t> widths; // how far around a tempo counts, in frames of lag, as playing wavers
			for (const double lag : lags)
			{
				widths.push_back(static_cast<size_t>(std::lround(lag * g_waver)));
				const double octaves = first > 0.0
					? std::log2(lag / first) / g_keptOctaves
					: std::log2(lag * g_preferred / (g_frameRate * g_secondsPerMinute)) / g_octaves;
				// A steady tempo's peak, as wide as the envelope's blur, counts the same at every lag.
				preference.push_back(std::exp(-0.5 * octaves * octaves) /
					std::erf((static_cast<double>(widths.back()) + 0.5) / (2.0 * g_wideBlur)));
			}
			const size_t steps = ((envelope.size() - 1) / g_step) + 1;
			std::vector<std::vector<uint8_t>> cameFrom(steps, std::vector<uint8_t>(lags.size(), 0));
			std::vector<double> total(lags.size(), 0.0);
			std::vector<double> before;
			std::vector<double> correlation(longest + 2, 0.0);
			const size_t start = std::min(from / g_step, steps - 1);
			for (size_t step = start; step < steps; ++step)
			{
				// The autocorrelation of the frames around, at most half a span either way, more on the other side
				// where the material ends.
				const size_t center = step * g_step;
				const size_t begin = std::min(
					center - std::min(center, g_span / 2), envelope.size() - std::min(envelope.size(), g_span));
				const size_t end = std::min(envelope.size(), begin + g_span);
				double energy = 0.0;
				for (size_t n = begin; n < end; ++n)
					energy += envelope[n] * envelope[n];
				for (size_t lag = shortest - 1; lag < correlation.size(); ++lag)
				{
					double sum = 0.0;
					for (size_t n = begin; n + lag < end; ++n)
						sum += envelope[n] * envelope[n + lag];
					const double overlap =
						static_cast<double>(end - begin) / static_cast<double>(end - std::min(end - 1, begin + lag));
					correlation[lag] = energy > 0.0 ? sum * std::min(overlap, 2.0) / energy : 0.0;
				}
				before = total;
				for (size_t i = 0; i < lags.size(); ++i)
				{
					double best = -1e300;
					for (size_t j = i - std::min(i, g_reach); j < std::min(lags.size(), i + g_reach + 1); ++j)
					{
						const double change = static_cast<double>(i) - static_cast<double>(j);
						const double candidate = before[j] - (step == start ? 0.0 : g_steadiness * std::abs(change));
						if (candidate > best)
						{
							best = candidate;
							cameFrom[step][i] = static_cast<uint8_t>(j);
						}
					}
					const auto lag = static_cast<size_t>(std::lround(lags[i]));
					double strength = 0.0;
					for (size_t k = std::max(lag - widths[i], shortest - 1);
						k <= std::min(lag + widths[i], correlation.size() - 1); ++k)
						strength += correlation[k];
					total[i] = best + (strength * preference[i] / g_strengthScale);
				}
			}
			std::vector<double> path(steps, 0.0);
			auto at = static_cast<size_t>(std::max_element(total.begin(), total.end()) - total.begin());
			for (size_t step = steps; step-- > start;)
			{
				path[step] = lags[at];
				at = cameFrom[step][at];
			}
			std::fill(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(start), path[start]);
			return path;
		}

		// The beat frames that fit the envelope and the periods best (dynamic programming, as in D. Ellis, "Beat
		// Tracking by Dynamic Programming", 2007): each frame's score is its envelope plus the best score of a beat
		// half a period to two periods before, less the squared log of how far that is from the period there. With
		// anchored, every beat follows from the one at frame from.
		std::vector<size_t> track(
			const std::vector<double>& envelope, const std::vector<double>& periods, size_t from, bool anchored)
		{
			constexpr double never = -1e300;
			const size_t frames = envelope.size();
			std::vector<double> score(frames, anchored ? never : 0.0);
			std::vector<int64_t> previous(frames, -1);
			const double tightness = anchored ? g_keptTightness : g_tightness;
			if (anchored)
				score[from] = 0.0;
			for (size_t n = anchored ? from + 1 : 0; n < frames; ++n)
			{
				const double beat = periods[n / g_step];
				const auto nearest = std::max<int64_t>(1, std::llround(beat / 2.0));
				const auto farthest = std::llround(beat * 2.0);
				double best = anchored ? never : 0.0; // or a new start
				for (int64_t gap = nearest; gap <= farthest && gap <= static_cast<int64_t>(n); ++gap)
				{
					const double off = std::log(static_cast<double>(gap) / beat);
					const double candidate = score[n - static_cast<size_t>(gap)] - (tightness * off * off);
					if (candidate > best)
					{
						best = candidate;
						previous[n] = static_cast<int64_t>(n) - gap;
					}
				}
				score[n] =
					best == never ? never : (anchored ? std::min(envelope[n], g_keptLoudness) : envelope[n]) + best;
			}
			// From the best frame in the last period back.
			const auto last = std::max(
				anchored ? from : 0, frames - std::min(frames, static_cast<size_t>(std::ceil(periods.back()))));
			const auto end = std::max_element(score.begin() + static_cast<std::ptrdiff_t>(last), score.end());
			std::vector<size_t> beats;
			for (auto n = static_cast<int64_t>(end - score.begin()); n >= 0; n = previous[static_cast<size_t>(n)])
				beats.push_back(static_cast<size_t>(n));
			std::reverse(beats.begin(), beats.end());
			return beats;
		}

		// The middle of the gaps of a level of beats, seconds, 0 for fewer than two.
		double gapOf(const std::vector<double>& beats)
		{
			if (beats.size() < 2)
				return 0.0;
			std::vector<double> gaps;
			gaps.reserve(beats.size() - 1);
			for (size_t i = 0; i + 1 < beats.size(); ++i)
				gaps.push_back(beats[i + 1] - beats[i]);
			std::nth_element(gaps.begin(), gaps.begin() + static_cast<std::ptrdiff_t>(gaps.size() / 2), gaps.end());
			return gaps[gaps.size() / 2];
		}

		// How strongly the sound nearest to a time stands out, 0 for none: the pulses are in order of time, so the
		// sounds near a time are those from the first within g_apart before it to the last within g_apart after it.
		double weightNear(const std::vector<Pulse>& pulses, double at)
		{
			auto next = std::lower_bound(pulses.begin(), pulses.end(), at - g_apart,
				[](const Pulse& pulse, double time) { return pulse.time < time; });
			double weight = 0.0;
			for (; next != pulses.end() && next->time <= at + g_apart; ++next)
				weight = std::max(weight, next->weight);
			return weight;
		}

		// How well a level of beats fits the sounds (#1863): the share of its beats a sound is under, how strongly the
		// sounds between them stand out next to those on them, the share of the faster beats with a sound two thirds of
		// the way between them (the swung eighths of fast swing), how the beats without a sound lie: in how many
		// stretches, the longest of them in beats, and how the sounds around them weigh: those two beats from such a
		// beat against those one beat from it, which are the offbeats of a phrase heard at its eighths and its beats'
		// own weight for quarters that rest now and then.
		struct Level
		{
			double covered = 0.0;
			double between = 0.0;
			double twothirds = 0.0;
			size_t stretches = 0;
			size_t longest = 0;
			double around = 1.0;
		};

		Level levelOf(const std::vector<double>& beats, const std::vector<Pulse>& pulses)
		{
			Level level;
			if (beats.size() < 2)
				return level;
			std::vector<double> weights;
			weights.reserve(beats.size());
			for (const double beat : beats)
				weights.push_back(weightNear(pulses, beat));
			size_t covered = 0;
			size_t thirds = 0;
			size_t swung = 0;
			size_t missing = 0;
			double on = 0.0;
			double between = 0.0;
			double oneAway = 0.0; // the weight of the sounds one beat from a beat without a sound
			double oneCount = 0.0;
			double twoAway = 0.0; // the same of those two beats from it
			double twoCount = 0.0;
			for (size_t i = 0; i < beats.size(); ++i)
			{
				const double weight = weights[i];
				covered += weight > 0.0 ? 1 : 0;
				on += weight;
				if (weight <= 0.0)
				{
					if (missing == 0)
						++level.stretches;
					level.longest = std::max(level.longest, ++missing);
					for (const int64_t offset : {-2, -1, 1, 2})
					{
						const auto at = static_cast<int64_t>(i) + offset;
						if (at < 0 || at >= static_cast<int64_t>(weights.size()) ||
							weights[static_cast<size_t>(at)] <= 0.0)
							continue;
						if (std::abs(offset) == 2)
						{
							twoAway += weights[static_cast<size_t>(at)];
							twoCount += 1.0;
						}
						else
						{
							oneAway += weights[static_cast<size_t>(at)];
							oneCount += 1.0;
						}
					}
				}
				else
				{
					missing = 0;
				}
				if (i + 1 < beats.size())
				{
					const double gap = beats[i + 1] - beats[i];
					const double faster = 0.5 * gap; // the faster beats: these two, and the one between them
					between += weightNear(pulses, beats[i] + faster);
					for (const double ahead : {0.0, 1.0})
					{
						++thirds;
						swung += weightNear(pulses, beats[i] + ((ahead + (2.0 / 3.0)) * faster)) > 0.0 ? 1 : 0;
					}
				}
			}
			level.covered = static_cast<double>(covered) / static_cast<double>(beats.size());
			const auto count = static_cast<double>(beats.size());
			level.between = on > 0.0 ? (between / (count - 1.0)) / (on / count) : 0.0;
			level.twothirds = thirds > 0 ? static_cast<double>(swung) / static_cast<double>(thirds) : 0.0;
			level.around = oneAway > 0.0 && twoAway > 0.0 ? (twoAway / twoCount) / (oneAway / oneCount) : 1.0;
			return level;
		}

		// The level of the beats an ear hears (#1863): 1 as they are, 2 twice as fast, 0.5 half as fast. Twice as fast
		// when the sounds halfway between the beats stand out from about two thirds of those on them and not as much,
		// and the sounds two thirds of the way between the faster beats that makes are there too (fast swing), which
		// only a tempo up to g_heardFastest allows. Half as fast when nearly every beat has a sound under it but not
		// all, those without scattered rather than a stretch of them without any (a break), with the sounds on the
		// level and none elsewhere, so that a level where every one has a sound is heard instead (a slow phrase at its
		// beats rather than at its eighths), and with the sounds two beats from them weaker than those one beat from
		// them, as the offbeats of a phrase heard at its eighths are: quarters that rest now and then have sounds of
		// their own weight around the beats without one and are heard at their tempo. Either keeps the level within the
		// tempos beats are heard at.
		double heardLevel(const std::vector<double>& beats, const std::vector<Pulse>& pulses)
		{
			if (beats.size() < 4)
				return 1.0;
			const double gap = gapOf(beats);
			if (gap <= 0.0)
				return 1.0;
			const double bpm = g_secondsPerMinute / gap;
			const Level level = levelOf(beats, pulses);
			if (2.0 * bpm <= g_heardFastest && level.between >= g_levelBetween && level.between < g_levelEqual &&
				level.twothirds >= g_levelSwung)
				return 2.0;
			if (0.5 * bpm >= g_heardSlowest && level.covered >= g_levelNearly && level.covered < g_levelFilled &&
				level.between <= g_levelPlain && pulses.size() <= beats.size() && level.stretches > 1 &&
				level.longest <= g_levelStretch && level.around <= g_levelWeaker)
				return 0.5;
			return 1.0;
		}

		// The time from beat to beat at the end of the beats kept, 0 for fewer than two: the middle one of the last
		// three gaps, as the last beat may have been moved off the tempo before it; of two gaps the first.
		double lastGap(const std::vector<double>& kept)
		{
			std::vector<double> gaps;
			for (size_t i = kept.size() - std::min<size_t>(kept.size(), 4); i + 1 < kept.size(); ++i)
				gaps.push_back(kept[i + 1] - kept[i]);
			if (gaps.empty())
				return 0.0;
			if (gaps.size() == 3)
				std::nth_element(gaps.begin(), gaps.begin() + 1, gaps.end());
			return gaps.size() == 3 ? gaps[1] : gaps.front();
		}

		size_t fluxWindow(double sampleRate)
		{
			size_t size = 256;
			while (static_cast<double>(size) < sampleRate * g_fluxWindow)
				size *= 2;
			return size;
		}
	}

	PulseDetector::PulseDetector(double sampleRate, int channels)
		: m_sampleRate(sampleRate), m_channels(static_cast<size_t>(std::max(channels, 1))),
		  m_onsets(sampleRate, channels), m_hop(static_cast<size_t>(std::lround(sampleRate * g_fluxHop))),
		  m_window(fluxWindow(sampleRate)), m_fft(m_window.size()), m_bins(m_window.size())
	{
		constexpr double pi = 3.14159265358979323846;
		for (size_t n = 0; n < m_window.size(); ++n)
			m_window[n] =
				(0.5 - (0.5 * std::cos(2.0 * pi * static_cast<double>(n) / static_cast<double>(m_window.size())))) *
				4.0 / static_cast<double>(m_window.size()); // a full-scale sine's bin is 1
		for (std::vector<double>& levels : m_levels)
			levels.assign(m_window.size() / 2, 0.0);
		m_mono.assign(m_window.size() / 2, 0.0); // so that the first window is around the first frame
	}

	void PulseDetector::feed(const float* frames, size_t count)
	{
		m_onsets.feed(frames, count);
		for (size_t n = 0; n < count; ++n)
		{
			double sum = 0.0;
			for (size_t c = 0; c < m_channels; ++c)
				sum += frames[(n * m_channels) + c];
			m_mono.push_back(sum / static_cast<double>(m_channels));
		}
		analyze();
	}

	void PulseDetector::analyze()
	{
		size_t at = 0;
		for (; at + m_window.size() <= m_mono.size(); at += m_hop)
		{
			for (size_t n = 0; n < m_window.size(); ++n)
				m_bins[n] = m_mono[at + n] * m_window[n];
			m_fft.transform(m_bins);
			double flux = 0.0;
			for (size_t k = 0; k < m_levels[0].size(); ++k)
			{
				const double level = std::log1p(g_fluxCompression * std::abs(m_bins[k]));
				flux += std::max(0.0, level - m_levels[0][k]);
				m_levels[0][k] = std::exchange(m_levels[1][k], level);
			}
			m_flux.push_back(flux);
		}
		m_mono.erase(m_mono.begin(), m_mono.begin() + static_cast<std::ptrdiff_t>(std::min(at, m_mono.size())));
	}

	std::vector<Pulse> PulseDetector::finish()
	{
		std::vector<Pulse> pulses;
		double weight = 0.0;
		for (const Onset& onset : m_onsets.finish())
		{
			pulses.push_back({static_cast<double>(onset.frame) / m_sampleRate, std::pow(10.0, onset.peak / 20.0)});
			weight += pulses.back().weight;
		}
		weight = pulses.empty() ? 1.0 : g_softWeight * weight / static_cast<double>(pulses.size());
		m_mono.resize(m_mono.size() + (m_window.size() / 2), 0.0);
		analyze();

		// The flux's peaks: the most within 50 ms either way and well over its average around.
		const auto near = static_cast<int64_t>(std::lround(g_apart / g_fluxHop));
		const auto around = static_cast<int64_t>(std::lround(g_fluxAround / g_fluxHop));
		const auto count = static_cast<int64_t>(m_flux.size());
		std::vector<Pulse> peaks;
		std::vector<double> heights;
		for (int64_t n = 0; n < count; ++n)
		{
			const auto section = [&](int64_t reach)
			{
				return std::pair{
					m_flux.begin() + std::max<int64_t>(0, n - reach), m_flux.begin() + std::min(count, n + reach + 1)};
			};
			const double flux = m_flux[static_cast<size_t>(n)];
			const auto [nearFirst, nearLast] = section(near);
			const auto [first, last] = section(around);
			const double average = std::accumulate(first, last, 0.0) / static_cast<double>(last - first);
			if (flux < g_fluxOver * average || flux <= 0.0 ||
				std::max_element(nearFirst, nearLast) != m_flux.begin() + n)
				continue;
			// It rises over two hops: the middle of them.
			peaks.push_back(
				{std::max(0.0, static_cast<double>(n - 1) * static_cast<double>(m_hop) / m_sampleRate), flux});
			heights.push_back(flux);
		}
		if (peaks.empty())
			return pulses;
		// Judged by the usual one: where the audio starts or stops at once, a peak is far higher.
		const auto middle = heights.begin() + static_cast<std::ptrdiff_t>(heights.size() / 2);
		std::nth_element(heights.begin(), middle, heights.end());
		const size_t hard = pulses.size();
		for (const Pulse& peak : peaks)
		{
			const auto end = pulses.begin() + static_cast<std::ptrdiff_t>(hard);
			const auto next = std::lower_bound(
				pulses.begin(), end, peak.time - g_apart, [](const Pulse& pulse, double t) { return pulse.time < t; });
			if (peak.weight >= g_fluxLeast * *middle && (next == end || next->time > peak.time + g_apart))
				pulses.push_back({peak.time, weight * std::min(1.0, peak.weight / *middle)});
		}
		std::sort(pulses.begin(), pulses.end(), [](const Pulse& a, const Pulse& b) { return a.time < b.time; });
		return pulses;
	}

	std::vector<double> detectBeats(const std::vector<Pulse>& pulses, double length, const std::vector<double>& kept)
	{
		const auto frames = static_cast<size_t>(std::max(0.0, std::floor(length * g_frameRate))) + 1;
		const std::vector<double> onsets = envelope(pulses, frames, g_blur);
		const size_t from =
			kept.empty() ? 0 : std::min(static_cast<size_t>(std::llround(kept.back() * g_frameRate)), frames - 1);
		std::vector<double> tempo = periods(envelope(pulses, frames, g_wideBlur), lastGap(kept) * g_frameRate, from);
		if (tempo.empty())
			return kept;
		// The pulses in order of time: the beats move onto the nearest of them, and the level of the beats looks the
		// sounds up around a time.
		std::vector<Pulse> sorted = pulses;
		std::sort(sorted.begin(), sorted.end(), [](const Pulse& a, const Pulse& b) { return a.time < b.time; });
		// The beats the tracker places at the period at each time, each onto the nearest pulse if it is near; those
		// before the first such beat and after the last are left out, but for the beats kept.
		const auto beatsAt = [&](const std::vector<double>& periodsAt)
		{
			std::vector<double> placed = kept;
			std::vector<bool> onPulse(kept.size(), true);
			for (const size_t frame : track(onsets, periodsAt, from, !kept.empty()))
			{
				if (!kept.empty() && frame <= from)
					continue;
				const double at = static_cast<double>(frame) / g_frameRate;
				const auto next = std::lower_bound(sorted.begin(), sorted.end(), at,
					[](const Pulse& pulse, double time) { return pulse.time < time; });
				double closest = g_snap * periodsAt[frame / g_step] / g_frameRate;
				std::optional<double> snapped;
				if (next != sorted.end() && next->time - at <= closest)
				{
					closest = next->time - at;
					snapped = next->time;
				}
				if (next != sorted.begin() && at - std::prev(next)->time <= closest)
					snapped = std::prev(next)->time;
				const double hit = snapped.value_or(at);
				if (!placed.empty() && hit <= placed.back())
					continue;
				placed.push_back(hit);
				onPulse.push_back(snapped.has_value());
			}
			const auto first = std::find(onPulse.begin(), onPulse.end(), true) - onPulse.begin();
			const auto last = onPulse.rend() - std::find(onPulse.rbegin(), onPulse.rend(), true);
			if (last - first < 2)
				return std::vector<double>{};
			return std::vector<double>(placed.begin() + first, placed.begin() + last);
		};
		std::vector<double> beats = beatsAt(tempo);
		// The level an ear hears (#1863), which Multiply by 2 and Divide by 2 correct by hand: twice as fast or half as
		// fast, at a period as much shorter or longer. Beats kept say which level it is, so it goes on in it.
		for (int step = 0; step < g_levelSteps && kept.empty(); ++step)
		{
			const double level = heardLevel(beats, sorted);
			if (level == 1.0)
				break;
			for (double& period : tempo)
				period /= level;
			beats = beatsAt(tempo);
		}
		return beats;
	}

	std::vector<double> rescaleBeats(const std::vector<double>& beats, double factor, bool offbeat)
	{
		if (beats.size() < 2 || factor <= 0.0)
			return beats;
		const auto last = static_cast<double>(beats.size() - 1);
		std::vector<double> rescaled;
		for (int64_t k = 0;; ++k)
		{
			const double x = (static_cast<double>(k) + (offbeat ? 0.5 : 0.0)) / factor;
			if (x > last + 1e-9)
				break;
			const auto i = std::min(static_cast<size_t>(x), beats.size() - 2);
			rescaled.push_back(beats[i] + ((x - static_cast<double>(i)) * (beats[i + 1] - beats[i])));
		}
		return rescaled;
	}

	std::vector<double> smoothBeats(const std::vector<double>& beats)
	{
		// No early `return beats;` for fewer than two beats: GCC 13's -Warray-bounds misreads that copy.
		if (beats.empty())
			return {};
		const auto count = static_cast<double>(beats.size());
		double sumX = 0.0;
		double sumY = 0.0;
		double sumXX = 0.0;
		double sumXY = 0.0;
		for (size_t i = 0; i < beats.size(); ++i)
		{
			const auto x = static_cast<double>(i);
			sumX += x;
			sumY += beats[i];
			sumXX += x * x;
			sumXY += x * beats[i];
		}
		const double slope =
			beats.size() < 2 ? 0.0 : ((count * sumXY) - (sumX * sumY)) / ((count * sumXX) - (sumX * sumX));
		const double start = (sumY - (slope * sumX)) / count;
		std::vector<double> smoothed;
		smoothed.reserve(beats.size());
		for (size_t i = 0; i < beats.size(); ++i)
			smoothed.push_back(start + (slope * static_cast<double>(i)));
		return smoothed;
	}
}
