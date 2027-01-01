// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/hermode.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace gnubase::engine::midi
{
	namespace
	{
		constexpr int g_pitchClasses = 12;

		// A pure interval's distance from 12-tone equal temperament, in cents, from a lower note to a higher one a
		// number of semitones away, and how strongly it counts.
		struct Interval
		{
			double cents = 0.0;
			double weight = 0.0;
			bool tuned = false;
		};

		int pitchClassOf(int pitch) noexcept
		{
			return ((pitch % g_pitchClasses) + g_pitchClasses) % g_pitchClasses;
		}

		// The roots whose natural seventh, 7/4, sounds in the harmony: a dominant seventh, or a seventh without a
		// third above its root (a seventh that sounds alone).
		uint16_t activeSevenths(HmtType type, uint16_t present) noexcept
		{
			if (type != HmtType::PopJazz)
				return 0;
			uint16_t roots = 0;
			for (int root = 0; root < g_pitchClasses; ++root)
			{
				if ((present & (1u << root)) == 0)
					continue;
				if ((present & (1u << ((root + 10) % g_pitchClasses))) == 0)
					continue;
				const bool major = (present & (1u << ((root + 4) % g_pitchClasses))) != 0;
				const bool minor = (present & (1u << ((root + 3) % g_pitchClasses))) != 0;
				if (major || !minor)
					roots = static_cast<uint16_t>(roots | (1u << root));
			}
			return roots;
		}

		// The interval from pitch class from to to, in cents as the offset of to relative to from.
		Interval intervalBetween(HmtType type, int from, int to, uint16_t roots) noexcept
		{
			const int distance = ((to - from) % g_pitchClasses + g_pitchClasses) % g_pitchClasses;
			if (distance == 0)
				return {0.0, 1.0, true};
			// In a dominant seventh, the fifth and the natural seventh don't also make a minor third: no pure seventh
			// allows it.
			if (type == HmtType::PopJazz && (distance == 3 || distance == 9))
				for (int root = 0; root < g_pitchClasses; ++root)
					if ((roots & (1u << root)) != 0)
					{
						const int fifth = (root + 7) % g_pitchClasses;
						const int seventh = (root + 10) % g_pitchClasses;
						if ((from == fifth && to == seventh) || (from == seventh && to == fifth))
							return {};
					}
			if (distance == 10 || distance == 2)
			{
				if (type != HmtType::PopJazz)
					return {};
				const int root = distance == 10 ? from : to;
				if ((roots & (1u << root)) == 0)
					return {};
				return {distance == 10 ? -31.174 : 31.174, 0.6, true};
			}
			switch (distance)
			{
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
				return 0.001;
			case HmtType::Baroque:
				return 0.3;
			}
			return 1.0;
		}

		double clampCents(double cents) noexcept
		{
			return std::clamp(cents, -g_hmtMaxCents, g_hmtMaxCents);
		}

		// Solves matrix * solution = rhs in place by Gaussian elimination with partial pivoting, at most 12 rows.
		void solveLinear(double matrix[g_pitchClasses][g_pitchClasses], double rhs[g_pitchClasses], int count,
			double solution[g_pitchClasses]) noexcept
		{
			for (int column = 0; column < count; ++column)
			{
				int pivot = column;
				for (int row = column + 1; row < count; ++row)
					if (std::abs(matrix[row][column]) > std::abs(matrix[pivot][column]))
						pivot = row;
				if (pivot != column)
				{
					for (int k = column; k < count; ++k)
						std::swap(matrix[pivot][k], matrix[column][k]);
					std::swap(rhs[pivot], rhs[column]);
				}
				const double diagonal = matrix[column][column];
				if (std::abs(diagonal) < 1e-18)
					continue;
				for (int row = column + 1; row < count; ++row)
				{
					const double factor = matrix[row][column] / diagonal;
					if (factor == 0.0)
						continue;
					rhs[row] -= factor * rhs[column];
					for (int k = column; k < count; ++k)
						matrix[row][k] -= factor * matrix[column][k];
				}
			}
			for (int row = count - 1; row >= 0; --row)
			{
				double sum = rhs[row];
				for (int k = row + 1; k < count; ++k)
					sum -= matrix[row][k] * solution[k];
				solution[row] = std::abs(matrix[row][row]) > 1e-18 ? sum / matrix[row][row] : 0.0;
			}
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
		for (size_t i = 0; i < count; ++i)
			offsets[i] = 0.0;
		if (type == HmtType::None || depthPercent <= 0 || count == 0)
			return;
		const double depth = static_cast<double>(std::clamp(depthPercent, 0, g_hmtMaxDepth)) / 100.0;
		const double anchor = anchorWeight(type);

		uint16_t analysisMask = 0;
		std::array<bool, g_pitchClasses> locked{};
		std::array<double, g_pitchClasses> previousSum{};
		std::array<int, g_pitchClasses> previousCount{};
		for (size_t i = 0; i < count; ++i)
		{
			if (!notes[i].analysis)
				continue;
			const int pitchClass = pitchClassOf(notes[i].pitch);
			analysisMask = static_cast<uint16_t>(analysisMask | (1u << pitchClass));
			if (!notes[i].tuned)
				locked[static_cast<size_t>(pitchClass)] = true;
			if (previousByPitch != nullptr)
			{
				const int pitch = std::clamp(notes[i].pitch, 0, 127);
				previousSum.at(static_cast<size_t>(pitchClass)) += previousByPitch[pitch];
				++previousCount.at(static_cast<size_t>(pitchClass));
			}
		}
		if (analysisMask == 0)
			return;

		const uint16_t roots = activeSevenths(type, analysisMask);
		std::array<int, g_pitchClasses> variableOf{};
		variableOf.fill(-1);
		int variables = 0;
		for (int pitchClass = 0; pitchClass < g_pitchClasses; ++pitchClass)
			if ((analysisMask & (1u << pitchClass)) != 0 && !locked.at(static_cast<size_t>(pitchClass)))
				variableOf.at(static_cast<size_t>(pitchClass)) = variables++;

		double matrix[g_pitchClasses][g_pitchClasses] = {};
		double rhs[g_pitchClasses] = {};
		for (int pitchClass = 0; pitchClass < g_pitchClasses; ++pitchClass)
		{
			const int variable = variableOf.at(static_cast<size_t>(pitchClass));
			if (variable < 0)
				continue;
			double target = 0.0;
			if (type == HmtType::Baroque && previousByPitch != nullptr &&
				previousCount.at(static_cast<size_t>(pitchClass)) > 0)
				target = previousSum.at(static_cast<size_t>(pitchClass)) /
					static_cast<double>(previousCount.at(static_cast<size_t>(pitchClass)));
			matrix[variable][variable] += anchor;
			rhs[variable] += anchor * target;
		}

		for (int lower = 0; lower < g_pitchClasses; ++lower)
		{
			if ((analysisMask & (1u << lower)) == 0)
				continue;
			for (int upper = lower + 1; upper < g_pitchClasses; ++upper)
			{
				if ((analysisMask & (1u << upper)) == 0)
					continue;
				const Interval interval = intervalBetween(type, lower, upper, roots);
				if (interval.weight <= 0.0)
					continue;
				const int lowerVariable = variableOf.at(static_cast<size_t>(lower));
				const int upperVariable = variableOf.at(static_cast<size_t>(upper));
				const double weight = interval.weight;
				const double deviation = interval.cents;
				if (lowerVariable >= 0 && upperVariable >= 0)
				{
					matrix[lowerVariable][lowerVariable] += weight;
					matrix[upperVariable][upperVariable] += weight;
					matrix[lowerVariable][upperVariable] -= weight;
					matrix[upperVariable][lowerVariable] -= weight;
					rhs[lowerVariable] -= weight * deviation;
					rhs[upperVariable] += weight * deviation;
				}
				else if (lowerVariable < 0 && upperVariable >= 0)
				{
					matrix[upperVariable][upperVariable] += weight;
					rhs[upperVariable] += weight * deviation;
				}
				else if (lowerVariable >= 0 && upperVariable < 0)
				{
					matrix[lowerVariable][lowerVariable] += weight;
					rhs[lowerVariable] -= weight * deviation;
				}
			}
		}

		double solution[g_pitchClasses] = {};
		solveLinear(matrix, rhs, variables, solution);
		std::array<double, g_pitchClasses> classOffset{};
		for (int pitchClass = 0; pitchClass < g_pitchClasses; ++pitchClass)
		{
			if ((analysisMask & (1u << pitchClass)) == 0)
				continue;
			const int variable = variableOf.at(static_cast<size_t>(pitchClass));
			classOffset.at(static_cast<size_t>(pitchClass)) = variable < 0 ? 0.0 : clampCents(solution[variable]);
		}

		for (size_t i = 0; i < count; ++i)
			if (notes[i].analysis && notes[i].tuned)
				offsets[i] = classOffset.at(static_cast<size_t>(pitchClassOf(notes[i].pitch))) * depth;

		// Tuned notes that aren't analyzed follow the analyzed notes, taking intervals to them where they can.
		for (size_t i = 0; i < count; ++i)
		{
			if (notes[i].analysis || !notes[i].tuned)
				continue;
			const int pitch = std::clamp(notes[i].pitch, 0, 127);
			const int tunedClass = pitchClassOf(pitch);
			const uint16_t present = static_cast<uint16_t>(analysisMask | (1u << tunedClass));
			const uint16_t tunedRoots = activeSevenths(type, present);
			double previous = 0.0;
			if (type == HmtType::Baroque && previousByPitch != nullptr)
				previous = previousByPitch[pitch];
			double numerator = anchor * previous;
			double denominator = anchor;
			for (int analysisClass = 0; analysisClass < g_pitchClasses; ++analysisClass)
			{
				if ((analysisMask & (1u << analysisClass)) == 0)
					continue;
				const Interval interval = intervalBetween(type, analysisClass, tunedClass, tunedRoots);
				if (!interval.tuned || interval.weight <= 0.0)
					continue;
				const double target = classOffset.at(static_cast<size_t>(analysisClass)) + interval.cents;
				numerator += interval.weight * target;
				denominator += interval.weight;
			}
			offsets[i] = clampCents(numerator / denominator) * depth;
		}
	}
}
