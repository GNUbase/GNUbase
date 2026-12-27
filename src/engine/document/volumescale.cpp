// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/volumescale.h"

#include <array>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		// The volume scale's levels and their positions, straight lines between them; the maximum is at 1.
		constexpr std::array<std::pair<double, double>, 9> g_volumeScale = {{{g_silence, 0.0}, {-60.0, 0.03},
			{-48.0, 0.08}, {-36.0, 0.15}, {-24.0, 0.25}, {-18.0, 0.32}, {-12.0, 0.42}, {-6.0, 0.55}, {0.0, 0.75}}};

		// Where x is on the line through two points.
		double between(double x, double fromX, double toX, double fromY, double toY)
		{
			return toX > fromX ? fromY + ((x - fromX) / (toX - fromX) * (toY - fromY)) : toY;
		}
	}

	double volumePosition(double decibels, double maximum)
	{
		if (decibels >= maximum)
			return 1.0;
		std::pair<double, double> low = g_volumeScale.front();
		if (decibels <= low.first)
			return low.second;
		for (const auto& high : g_volumeScale)
		{
			if (decibels < high.first)
				return between(decibels, low.first, high.first, low.second, high.second);
			low = high;
		}
		return between(decibels, low.first, maximum, low.second, 1.0);
	}

	double volumeAt(double position, double maximum)
	{
		if (position >= 1.0)
			return maximum;
		std::pair<double, double> low = g_volumeScale.front();
		if (position <= low.second)
			return low.first;
		for (const auto& high : g_volumeScale)
		{
			if (position < high.second)
				return between(position, low.second, high.second, low.first, high.first);
			low = high;
		}
		return between(position, low.second, 1.0, low.first, maximum);
	}
}
