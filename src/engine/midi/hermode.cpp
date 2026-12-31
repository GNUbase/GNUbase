// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/hermode.h"

#include <algorithm>
#include <cmath>

namespace gnubase::engine::midi
{
	namespace
	{
		// A pure 3/5 interval's distance from 12-tone equal temperament, in cents, and how strongly it counts.
		struct Interval
		{
			double cents = 0.0;
			double weight = 0.0;
			bool tuned = false;
		};

		Interval intervalOf(int semitones, HmtType type) noexcept
		{
			const int pitchClass = ((semitones % 12) + 12) % 12;
			switch (pitchClass)
			{
			case 0:
				return {0.0, 1.0, true};
			case 7: // perfect fifth, 3/2
				return {1.955, 1.0, true};
			case 5: // perfect fourth, 4/3
				return {-1.955, 1.0, true};
			case 4: // major third, 5/4
				return {-13.686, 1.0, true};
			case 8: // minor sixth, 8/5
				return {13.686, 1.0, true};
			case 3: // minor third, 6/5
				return {15.641, 1.0, true};
			case 9: // major sixth, 5/3
				return {-15.641, 1.0, true};
			case 10: // natural seventh, 7/4, in the 3/5/7 mode
				return {type == HmtType::PopJazz ? -31.174 : 0.0, type == HmtType::PopJazz ? 0.6 : 0.0,
					type == HmtType::PopJazz};
			case 2: // its inversion, 8/7
				return {type == HmtType::PopJazz ? 31.174 : 0.0, type == HmtType::PopJazz ? 0.6 : 0.0,
					type == HmtType::PopJazz};
			default:
				return {};
			}
		}

		// How strongly the mode pulls notes back towards equal temperament or keeps the harmony before.
		double anchorWeight(HmtType type) noexcept
		{
			switch (type)
			{
			case HmtType::None:
				return 1.0;
			case HmtType::Reference:
				return 1e-6;
			case HmtType::Classic:
			case HmtType::PopJazz:
				return 0.05;
			case HmtType::Baroque:
				return 0.3;
			}
			return 1.0;
		}

		double clampCents(double cents) noexcept
		{
			return std::clamp(cents, -g_hmtMaxCents, g_hmtMaxCents);
		}

		// The offset of an upper note relative to a lower one for a pure interval, or whether it counts.
		struct Pair
		{
			size_t lower = 0;
			size_t upper = 0;
			double deviation = 0.0;
			double weight = 0.0;
		};

		Pair makePair(size_t a, size_t b, int pitchA, int pitchB, HmtType type) noexcept
		{
			Pair pair;
			pair.lower = pitchA <= pitchB ? a : b;
			pair.upper = pitchA <= pitchB ? b : a;
			const int d = std::abs(pitchB - pitchA);
			const Interval interval = intervalOf(d, type);
			pair.deviation = interval.cents;
			pair.weight = interval.weight;
			return pair;
		}
	}

	const char* toString(HmtType type)
	{
		return g_hmtTypes[static_cast<size_t>(type)];
	}

	std::optional<HmtType> hmtTypeFromString(const std::string& name)
	{
		for (size_t i = 0; i < g_hmtTypes.size(); ++i)
			if (name == g_hmtTypes[i])
				return static_cast<HmtType>(i);
		return std::nullopt;
	}

	void hermodeOffsets(const HmtNote* notes, size_t count, HmtType type, int depthPercent,
		const double* previousByPitch, double* offsets) noexcept
	{
		for (size_t i = 0; i < count && i < g_hmtMaxNotes; ++i)
			offsets[i] = 0.0;
		if (type == HmtType::None || depthPercent <= 0 || count == 0)
			return;
		count = std::min(count, g_hmtMaxNotes);
		const double depth = static_cast<double>(std::clamp(depthPercent, 0, g_hmtMaxDepth)) / 100.0;
		const double anchor = anchorWeight(type);

		std::array<size_t, g_hmtMaxNotes> analysisIndex{};
		size_t analysisCount = 0;
		for (size_t i = 0; i < count; ++i)
			if (notes[i].analysis)
				analysisIndex[analysisCount++] = i;
		if (analysisCount == 0)
			return;

		// Analysis notes that also apply tuning move; those that only analyze stay at 0 as the reference.
		std::array<double, g_hmtMaxNotes> solved{};
		std::array<bool, g_hmtMaxNotes> locked{};
		for (size_t k = 0; k < analysisCount; ++k)
		{
			const size_t i = analysisIndex[k];
			locked[i] = !notes[i].tuned;
			if (!locked[i] && type == HmtType::Baroque && previousByPitch != nullptr)
				solved[i] = clampCents(previousByPitch[static_cast<size_t>(std::clamp(notes[i].pitch, 0, 127))]);
		}

		// Pairs of analysis notes constrain each other's offsets to pure intervals.
		std::array<Pair, g_hmtMaxNotes*(g_hmtMaxNotes - 1) / 2> pairs{};
		size_t pairCount = 0;
		for (size_t a = 0; a < analysisCount; ++a)
			for (size_t b = a + 1; b < analysisCount; ++b)
			{
				const Pair pair = makePair(analysisIndex[a], analysisIndex[b], notes[analysisIndex[a]].pitch,
					notes[analysisIndex[b]].pitch, type);
				if (pair.weight > 0.0)
					pairs[pairCount++] = pair;
			}

		for (int iteration = 0; iteration < 64; ++iteration)
			for (size_t k = 0; k < analysisCount; ++k)
			{
				const size_t i = analysisIndex[k];
				if (locked[i])
					continue;
				const int pitch = std::clamp(notes[i].pitch, 0, 127);
				const double previous = type == HmtType::Baroque && previousByPitch != nullptr
					? previousByPitch[static_cast<size_t>(pitch)]
					: 0.0;
				double numerator = anchor * previous;
				double denominator = anchor;
				for (size_t p = 0; p < pairCount; ++p)
				{
					const Pair& pair = pairs[p];
					if (pair.lower == i)
					{
						// solved[upper] - solved[lower] = deviation
						numerator += pair.weight * (solved[pair.upper] - pair.deviation);
						denominator += pair.weight;
					}
					else if (pair.upper == i)
					{
						numerator += pair.weight * (solved[pair.lower] + pair.deviation);
						denominator += pair.weight;
					}
				}
				if (denominator > 0.0)
					solved[i] = clampCents(numerator / denominator);
			}

		for (size_t k = 0; k < analysisCount; ++k)
		{
			const size_t i = analysisIndex[k];
			if (notes[i].tuned)
				offsets[i] = clampCents(solved[i]) * depth;
		}

		// Tuned notes that aren't analyzed follow the analyzed notes, taking intervals to them where they can.
		for (size_t i = 0; i < count; ++i)
		{
			if (notes[i].analysis || !notes[i].tuned)
				continue;
			const int pitch = std::clamp(notes[i].pitch, 0, 127);
			const double previous = type == HmtType::Baroque && previousByPitch != nullptr
				? previousByPitch[static_cast<size_t>(pitch)]
				: 0.0;
			double numerator = anchor * previous;
			double denominator = anchor;
			for (size_t k = 0; k < analysisCount; ++k)
			{
				const size_t j = analysisIndex[k];
				const int otherPitch = std::clamp(notes[j].pitch, 0, 127);
				const bool mineHigher = pitch >= otherPitch;
				const int d = std::abs(pitch - otherPitch);
				const Interval interval = intervalOf(d, type);
				if (!interval.tuned || interval.weight <= 0.0)
					continue;
				const double other = locked[j] ? 0.0 : clampCents(solved[j]);
				const double target = mineHigher ? other + interval.cents : other - interval.cents;
				numerator += interval.weight * target;
				denominator += interval.weight;
			}
			offsets[i] = clampCents(numerator / denominator) * depth;
		}
	}
}
