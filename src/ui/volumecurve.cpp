// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/volumecurve.h"

#include "engine/audio/fades.h"
#include "ui/canvas.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		double gain(double db)
		{
			return std::pow(10.0, db / 20.0);
		}

		double xOf(const VolumeCurvePlace& place, double seconds)
		{
			return (seconds - place.viewStart) / place.secondsPerDp;
		}

		double clampedX(const VolumeCurveEvent& event, const VolumeCurvePlace& place, double x)
		{
			const double left = xOf(place, event.shownStart);
			const double right = xOf(place, event.shownEnd);
			return std::clamp(x, std::min(left, right), std::max(left, right));
		}

		double secondsOf(const VolumeCurveEvent& event, int64_t position)
		{
			return event.start + (static_cast<double>(position - event.offset) / event.timeRate);
		}

		engine::VolumePoint pointAt(
			const VolumeCurveEvent& event, const VolumeCurvePlace& place, double x, double fraction)
		{
			const double seconds = place.viewStart + (x * place.secondsPerDp);
			const int64_t frame = event.offset +
				std::clamp<int64_t>(std::llround((seconds - event.start) * event.timeRate), 0, event.length);
			return engine::VolumePoint{frame, engine::volumeDb(fraction * g_volumeLineTop / gain(event.volume)), 0.0};
		}
	}

	std::optional<std::pair<double, double>> volumeCurvePointDp(
		const VolumeCurveEvent& event, const VolumeCurvePlace& place, const engine::VolumePoint& point)
	{
		if (!(event.timeRate > 0.0) || !(place.secondsPerDp > 0.0))
			return std::nullopt;
		const double seconds = secondsOf(event, point.position);
		if (seconds < event.shownStart || seconds > event.shownEnd)
			return std::nullopt;
		const double height = place.bottom - place.top;
		const double fraction = std::clamp(gain(event.volume) * gain(point.volume) / g_volumeLineTop, 0.0, 1.0);
		return std::make_pair(xOf(place, seconds), place.bottom - (fraction * height));
	}

	std::optional<size_t> volumeCurvePointAt(const VolumeCurveEvent& event, const VolumeCurvePlace& place,
		const std::vector<engine::VolumePoint>& curve, double x, double y)
	{
		if (!(event.timeRate > 0.0) || !(place.secondsPerDp > 0.0))
			return std::nullopt;
		std::optional<size_t> found;
		double nearest = g_curvePointReach;
		for (size_t i = 0; i < curve.size(); ++i)
		{
			const auto at = volumeCurvePointDp(event, place, curve[i]);
			if (!at)
				continue;
			const double distance = std::max(std::abs(x - at->first), std::abs(y - at->second));
			if (distance <= nearest)
			{
				nearest = distance;
				found = i;
			}
		}
		return found;
	}

	void volumeCurveDrawTo(std::vector<std::pair<double, double>>& drawn, const VolumeCurveEvent& event,
		const VolumeCurvePlace& place, double x, double y, bool release)
	{
		if (drawn.empty() || !(place.secondsPerDp > 0.0))
			return;
		x = clampedX(event, place, x);
		// ponytail: a point every few dp the mouse goes sideways, and one where it is let go; thin them out if curves
		// get too dense.
		constexpr double step = 4.0;
		const double from = drawn.back().first;
		if (x == from || (!release && std::abs(x - from) < step))
			return;
		// Where the drawing goes back over itself, it replaces what it drew there before.
		const auto passed = [from, x](const std::pair<double, double>& point)
		{ return x > from ? point.first > from && point.first <= x : point.first >= x && point.first < from; };
		const auto last = std::prev(drawn.end());
		drawn.erase(std::remove_if(drawn.begin(), last, passed), last);
		drawn.emplace_back(x, y);
	}

	std::vector<engine::VolumePoint> volumeCurveDrawn(const VolumeCurveEvent& event, const VolumeCurvePlace& place,
		const std::vector<engine::VolumePoint>& base, const std::vector<std::pair<double, double>>& drawn)
	{
		std::vector<engine::VolumePoint> points;
		points.reserve(drawn.size());
		for (const auto& [x, y] : drawn)
			points.push_back(volumeCurveNewPoint(event, place, x, y));
		std::stable_sort(points.begin(), points.end(),
			[](const engine::VolumePoint& a, const engine::VolumePoint& b) { return a.position < b.position; });
		std::vector<engine::VolumePoint> curve = base;
		if (!points.empty())
		{
			// The drawn points replace those between the first and the last of them.
			curve.erase(
				std::remove_if(curve.begin(), curve.end(), [&points](const engine::VolumePoint& point)
					{ return point.position >= points.front().position && point.position <= points.back().position; }),
				curve.end());
			curve.insert(curve.end(), points.begin(), points.end());
			std::stable_sort(curve.begin(), curve.end(),
				[](const engine::VolumePoint& a, const engine::VolumePoint& b) { return a.position < b.position; });
		}
		return curve;
	}

	engine::VolumePoint volumeCurveNewPoint(
		const VolumeCurveEvent& event, const VolumeCurvePlace& place, double x, double y)
	{
		const double height = place.bottom - place.top;
		const double fraction = height > 0.0 ? std::clamp((place.bottom - y) / height, 0.0, 1.0) : 0.0;
		return pointAt(event, place, clampedX(event, place, x), fraction);
	}

	engine::VolumePoint volumeCurveMovedPoint(const VolumeCurveEvent& event, const VolumeCurvePlace& place,
		const engine::VolumePoint& point, double dx, double dy)
	{
		const double height = place.bottom - place.top;
		const double fromX = xOf(place, secondsOf(event, point.position));
		// From the point's own volume, which can be above the line's top where the point is drawn at the top (#683):
		// there a drag down lowers it by the drag's distance, a drag up leaves it as it is, and a sideways drag
		// keeps its volume exactly.
		const double from = gain(event.volume) * gain(point.volume) / g_volumeLineTop;
		const double fraction = std::clamp(from - (height > 0.0 ? dy / height : 0.0), 0.0, std::max(from, 1.0));
		const bool keepsVolume = dy == 0.0 || fraction == from;
		engine::VolumePoint moved = pointAt(event, place, clampedX(event, place, fromX + dx), fraction);
		moved.curve = point.curve;
		if (keepsVolume)
			moved.volume = point.volume;
		return moved;
	}
}
