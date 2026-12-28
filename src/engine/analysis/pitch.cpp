// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/analysis/pitch.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <utility>

namespace gnubase::engine::analysis
{
	namespace
	{
		constexpr double g_workRate = 12000.0; // Hz, about: the audio is averaged down to it
		constexpr double g_lowest = 50.0;      // Hz
		constexpr double g_highest = 1200.0;
		constexpr double g_hopSeconds = 0.005;
		// How far a window may differ from itself one period later, of what it differs on average at shorter lags.
		constexpr double g_aperiodicity = 0.15;
		constexpr double g_silence = 1e-5; // the power below the loudest window's (-50 dB) that counts as silence
		// The pitch a note is told by is the median over this many hops either way, about a vibrato cycle in all.
		// ponytail: notes shorter than about 90 ms go to their neighbours; #183's segment editing needs finer ones.
		constexpr size_t g_medianHops = 18;
		constexpr double g_newNote = 0.6;    // semitones from the note's pitch where another one starts
		constexpr size_t g_shortestHops = 8; // shorter ones go to the notes next to them

		double median(std::vector<double> values)
		{
			const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
			std::nth_element(values.begin(), middle, values.end());
			return *middle;
		}
	}

	double PitchCurve::at(double sample) const
	{
		const double position = sample / hop;
		if (position < 0.0 || position >= static_cast<double>(notes.size()))
			return 0.0;
		const auto index = static_cast<size_t>(position);
		const double before = notes[index];
		const double after = index + 1 < notes.size() ? notes[index + 1] : before;
		if (before == 0.0 || after == 0.0)
			return 0.0;
		return before + ((after - before) * (position - static_cast<double>(index)));
	}

	PitchCurve pitchCurve(const std::vector<float>& mono, double sampleRate,
		const std::function<void()>& checkCancelled, const std::function<void(double)>& progress)
	{
		const size_t decimation = std::max<size_t>(1, static_cast<size_t>(sampleRate / g_workRate));
		const double rate = sampleRate / static_cast<double>(decimation);
		const auto longest = static_cast<size_t>(std::ceil(rate / g_lowest));
		const auto shortest = std::max<size_t>(2, static_cast<size_t>(rate / g_highest));
		const size_t window = longest;
		const auto hop = std::max<size_t>(1, static_cast<size_t>(std::lround(rate * g_hopSeconds)));

		// With silence before and after, so that every window fits.
		const size_t pad = window + longest;
		std::vector<double> audio((mono.size() / decimation) + (2 * pad) + 1);
		for (size_t i = 0; i < mono.size(); ++i)
			audio[pad + (i / decimation)] += static_cast<double>(mono[i]) / static_cast<double>(decimation);

		PitchCurve curve;
		curve.hop = static_cast<double>(hop * decimation);
		std::vector<double> powers;
		std::vector<double> difference(longest + 2);
		for (size_t center = 0; center * decimation < mono.size(); center += hop)
		{
			if (checkCancelled && powers.size() % 256 == 0)
				checkCancelled();
			if (progress && powers.size() % 256 == 0)
				progress(static_cast<double>(center * decimation) / static_cast<double>(mono.size()));
			const size_t at = pad + center;
			double power = 0.0;
			for (size_t i = at - (window / 2); i < at + window - (window / 2); ++i)
				power += audio[i] * audio[i];
			powers.push_back(power);

			// How much the window differs from itself lag samples later, relative to the mean over the shorter lags.
			double sum = 0.0;
			difference[0] = 1.0;
			for (size_t lag = 1; lag < difference.size(); ++lag)
			{
				const double* const first = &audio[at - ((window + lag) / 2)];
				const double* const later = first + lag;
				double total = 0.0;
				for (size_t i = 0; i < window; ++i)
				{
					const double change = first[i] - later[i];
					total += change * change;
				}
				sum += total;
				difference[lag] = sum > 0.0 ? total * static_cast<double>(lag) / sum : 1.0;
			}
			size_t period = shortest;
			while (period <= longest && difference[period] >= g_aperiodicity)
				++period;
			if (period > longest)
			{
				curve.notes.push_back(0.0);
				continue;
			}
			while (period < longest && difference[period + 1] < difference[period])
				++period;
			// The minimum between lags, by a parabola through the three around it.
			const double before = difference[period - 1];
			const double after = difference[period + 1];
			const double bend = before - (2.0 * difference[period]) + after;
			const double offset = bend > 0.0 ? std::clamp(0.5 * (before - after) / bend, -0.5, 0.5) : 0.0;
			const double frequency = rate / (static_cast<double>(period) + offset);
			curve.notes.push_back(69.0 + (12.0 * std::log2(frequency / 440.0)));
		}
		const double loudest = powers.empty() ? 0.0 : *std::max_element(powers.begin(), powers.end());
		for (size_t i = 0; i < powers.size(); ++i)
			if (powers[i] <= loudest * g_silence)
				curve.notes[i] = 0.0;
		return curve;
	}

	std::vector<PitchSegment> pitchSegments(const PitchCurve& curve, int64_t length)
	{
		std::vector<PitchSegment> segments;
		const auto sampleOf = [&](size_t index)
		{ return std::min(length, static_cast<int64_t>(std::llround(static_cast<double>(index) * curve.hop))); };
		// A note from first to last whose own pitch lasts from steady to steadyEnd.
		const auto add = [&](size_t first, size_t last, size_t steady, size_t steadyEnd)
		{
			const auto begin = curve.notes.begin();
			segments.push_back({sampleOf(first), sampleOf(last),
				median({begin + static_cast<std::ptrdiff_t>(steady), begin + static_cast<std::ptrdiff_t>(steadyEnd)}),
				sampleOf(steady), sampleOf(steadyEnd)});
		};
		for (size_t from = 0; from < curve.notes.size();)
		{
			if (curve.notes[from] == 0.0)
			{
				++from;
				continue;
			}
			const auto begin = curve.notes.begin() + static_cast<std::ptrdiff_t>(from);
			const auto count = static_cast<size_t>(std::distance(begin, std::find(begin, curve.notes.end(), 0.0)));
			// The pitch without vibrato: the median around each value, at the ends of a sound the one next to them.
			const size_t width = std::min(count, (2 * g_medianHops) + 1);
			std::vector<std::pair<size_t, size_t>> steady; // where the pitch stays long enough for a note
			const auto stays = [&](size_t first, size_t last)
			{
				if (last - first >= g_shortestHops)
					steady.emplace_back(from + first, from + last);
			};
			size_t start = 0;
			double sum = 0.0;
			for (size_t i = 0; i < count; ++i)
			{
				const size_t low = std::min(i - std::min(i, g_medianHops), count - width);
				const double pitch = median(
					{begin + static_cast<std::ptrdiff_t>(low), begin + static_cast<std::ptrdiff_t>(low + width)});
				if (i > start && std::abs(pitch - (sum / static_cast<double>(i - start))) > g_newNote)
				{
					stays(start, i);
					start = i;
					sum = 0.0;
				}
				sum += pitch;
			}
			stays(start, count);
			// A sound that slides all the way is one note.
			if (steady.empty() && count >= g_shortestHops)
				steady.emplace_back(from, from + count);
			// What is between two notes of a sound, such as a slide, belongs half to each, and its ends to the notes
			// there.
			size_t first = from;
			for (size_t i = 0; i < steady.size(); ++i)
			{
				const auto [begins, ends] = steady[i];
				const size_t last = i + 1 < steady.size() ? (ends + steady[i + 1].first) / 2 : from + count;
				add(first, last, begins, ends);
				first = last;
			}
			from += count;
		}
		// A sound's pitch shows only once a window is full of it, so a note next to a pause starts a little earlier
		// and ends a little later.
		const auto more = static_cast<int64_t>(2.0 * curve.hop);
		int64_t previous = 0;
		for (size_t i = 0; i < segments.size(); ++i)
		{
			PitchSegment& segment = segments[i];
			const int64_t next = i + 1 < segments.size() ? segments[i + 1].start : length;
			segment.start -= std::min(more, segment.start - previous);
			segment.end += std::min(more, i + 1 < segments.size() ? (next - segment.end) / 2 : next - segment.end);
			previous = segment.end;
		}
		return segments;
	}
}
