// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/automationwrite.h"

#include <cmath>
#include <cstddef>
#include <utility>

namespace gnubase::engine
{
	void removeSpikes(std::vector<AutomationPoint>& points, int64_t range)
	{
		if (range <= 0)
			return;
		for (size_t i = 1; i + 1 < points.size();)
		{
			const AutomationPoint& before = points[i - 1];
			const AutomationPoint& after = points[i + 1];
			const double value = points[i].value;
			if (after.position.value - before.position.value <= range &&
				(value - before.value) * (value - after.value) > 0.0)
				points.erase(points.begin() + static_cast<std::ptrdiff_t>(i));
			else
				++i;
		}
	}

	namespace
	{
		// Douglas-Peucker: marks the points between first and last that the line from first to last doesn't pass
		// within tolerance of, splitting at the farthest one, as kept.
		void keepNeeded(const std::vector<AutomationPoint>& points, size_t first, size_t last, double tolerance,
			std::vector<bool>& kept)
		{
			if (last <= first + 1)
				return;
			const AutomationPoint& a = points[first];
			const AutomationPoint& b = points[last];
			const auto span = static_cast<double>(b.position.value - a.position.value);
			size_t farthest = first;
			double distance = 0.0;
			for (size_t i = first + 1; i < last; ++i)
			{
				const double t =
					span > 0.0 ? static_cast<double>(points[i].position.value - a.position.value) / span : 0.0;
				const double off = std::abs(points[i].value - (a.value + ((b.value - a.value) * t)));
				if (off > distance)
				{
					distance = off;
					farthest = i;
				}
			}
			if (distance <= tolerance + 1e-9) // rounding: a repeated value is on the line
				return;
			kept[farthest] = true;
			keepNeeded(points, first, farthest, tolerance, kept);
			keepNeeded(points, farthest, last, tolerance, kept);
		}
	}

	void reducePoints(std::vector<AutomationPoint>& points, double tolerance, bool stepped)
	{
		if (points.size() < 3)
			return;
		std::vector<bool> kept(points.size(), stepped);
		kept.front() = true;
		kept.back() = true;
		if (stepped)
		{
			double last = points.front().value;
			for (size_t i = 1; i + 1 < points.size(); ++i)
			{
				kept[i] = points[i].value != last;
				if (kept[i])
					last = points[i].value;
			}
		}
		else
		{
			keepNeeded(points, 0, points.size() - 1, tolerance, kept);
		}
		std::vector<AutomationPoint> reduced;
		for (size_t i = 0; i < points.size(); ++i)
			if (kept[i])
				reduced.push_back(points[i]);
		points = std::move(reduced);
	}
}
