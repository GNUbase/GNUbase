// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/automationtrim.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <optional>

namespace gnubase::engine
{
	namespace
	{
		// A curve's points in the order it plays them: by position, and at one position in the order they came.
		std::vector<const AutomationPoint*> sorted(const std::map<ObjectId, AutomationPoint>& points)
		{
			std::vector<const AutomationPoint*> list;
			list.reserve(points.size());
			for (const auto& [id, point] : points)
				list.push_back(&point);
			std::stable_sort(list.begin(), list.end(), [](const AutomationPoint* a, const AutomationPoint* b)
				{ return a->position.value < b->position.value; });
			return list;
		}

		// What a curve does at a position: its value coming from before (nullopt in a gap) and from there on
		// (nullopt in a gap), and the segment that starts there.
		struct Sample
		{
			std::optional<double> before;
			std::optional<double> at;
			AutomationShape shape = AutomationShape::Step; // of the segment from here on
			bool gapAfter = false;                         // the segment from here on is a gap
			bool terminator = false;                       // the last point here is a terminator
		};

		// The value of the segment that starts at points[from], at position x up to the next point.
		double segmentValue(const std::vector<const AutomationPoint*>& points, size_t from, int64_t x)
		{
			const AutomationPoint& a = *points[from];
			if (a.shape == AutomationShape::Step || from + 1 == points.size())
				return a.value;
			const AutomationPoint& b = *points[from + 1];
			if (b.position.value == a.position.value)
				return b.value;
			const double t =
				static_cast<double>(x - a.position.value) / static_cast<double>(b.position.value - a.position.value);
			double bent = t;
			if (a.shape == AutomationShape::Curve && a.curve != 0.0)
			{
				// As the automation plays it (curveValueAt): above 0 the value moves fast at first.
				const double k = 6.0 * a.curve;
				bent = (1.0 - std::exp(-k * t)) / (1.0 - std::exp(-k));
			}
			return a.value + ((b.value - a.value) * bent);
		}

		// A trim curve is 0 before its first point and has no gaps. An automation curve has the first point's value
		// before it and the last one's after the last, or gaps there with virgin territory, and a gap after each
		// terminator.
		Sample sample(const std::vector<const AutomationPoint*>& points, int64_t x, bool trim, bool virginTerritory)
		{
			Sample result;
			const bool outerGaps = !trim && virginTerritory;
			const auto gapFrom = [&](size_t from)
			{ return (!trim && points[from]->terminator) || (outerGaps && from + 1 == points.size()); };
			const auto firstAt = std::lower_bound(points.begin(), points.end(), x,
				[](const AutomationPoint* point, int64_t position) { return point->position.value < position; });
			const auto firstAfter = std::upper_bound(points.begin(), points.end(), x,
				[](int64_t position, const AutomationPoint* point) { return position < point->position.value; });
			std::optional<double> outside;
			if (trim)
				outside = 0.0;
			else if (!virginTerritory)
				outside = points.front()->value;
			if (firstAt == points.begin())
				result.before = outside;
			else if (const auto from = static_cast<size_t>(std::distance(points.begin(), firstAt) - 1); !gapFrom(from))
				result.before = segmentValue(points, from, x);
			if (firstAfter == points.begin())
			{
				result.at = outside;
				result.gapAfter = outerGaps;
				return result;
			}
			const auto from = static_cast<size_t>(std::distance(points.begin(), firstAfter) - 1);
			const AutomationPoint& point = *points[from];
			const bool here = point.position.value == x;
			result.terminator = !trim && here && point.terminator;
			result.gapAfter = gapFrom(from);
			result.shape = from + 1 == points.size() ? AutomationShape::Step : point.shape;
			if (here)
				result.at = point.value;
			else if (!result.gapAfter)
				result.at = segmentValue(points, from, x);
			return result;
		}
	}

	std::vector<AutomationPoint> trimmedCurve(const std::map<ObjectId, AutomationPoint>& points,
		const std::map<ObjectId, AutomationPoint>& trim, bool virginTerritory, double minimum, double maximum)
	{
		std::vector<AutomationPoint> result;
		const std::vector<const AutomationPoint*> curve = sorted(points);
		const std::vector<const AutomationPoint*> offsets = sorted(trim);
		// Outside the trim curve's points the result is the points themselves, shifted by the trim there (0 before
		// its first point, its last value after its last one): they keep their ids, shapes and bends.
		const auto copy = [&](const AutomationPoint& point, double offset)
		{
			AutomationPoint copied = point;
			copied.value = std::clamp(point.value + offset, minimum, maximum);
			result.push_back(copied);
		};
		if (curve.empty() || offsets.empty())
		{
			for (const AutomationPoint* point : curve)
				copy(*point, 0.0);
			return result;
		}
		// Where in the segment from a to b position x is, from 0 to 1.
		const auto fraction = [](const AutomationPoint& a, const AutomationPoint& b, int64_t x)
		{
			return static_cast<double>(x - a.position.value) / static_cast<double>(b.position.value - a.position.value);
		};
		const int64_t first = offsets.front()->position.value;
		const int64_t last = offsets.back()->position.value;
		for (size_t i = 0; i < curve.size() && curve[i]->position.value < first; ++i)
		{
			copy(*curve[i], 0.0);
			// A bent segment the trim starts in keeps its bend up to there: the same curve, scaled to that part.
			if (i + 1 < curve.size() && curve[i + 1]->position.value > first &&
				curve[i]->shape == AutomationShape::Curve)
				result.back().curve *= fraction(*curve[i], *curve[i + 1], first);
		}
		const time::TimeBase base = curve.front()->position.base;
		std::vector<int64_t> positions;
		for (const std::vector<const AutomationPoint*>* list : {&curve, &offsets})
			for (const AutomationPoint* point : *list)
				if (point->position.value >= first && point->position.value <= last)
					positions.push_back(point->position.value);
		std::sort(positions.begin(), positions.end());
		positions.erase(std::unique(positions.begin(), positions.end()), positions.end());
		// The trim's stretches within [first, last] where it holds one value: a segment from a trim point
		// holds its value when it is a step or the next point has the same value, and neighbouring segments
		// that hold the same value with no jump between them are one stretch.
		struct Stretch
		{
			int64_t from;
			int64_t to;
			double value;
		};
		std::vector<Stretch> stretches;
		for (size_t j = 0; j < offsets.size(); ++j)
		{
			if (j + 1 < offsets.size() && offsets[j + 1]->position.value == offsets[j]->position.value)
				continue; // not the last point at its position: its segment is empty
			const int64_t from = offsets[j]->position.value;
			if (from >= last)
				break; // the segment from the last point on holds its value past last
			const bool holds = j + 1 == offsets.size() || offsets[j]->shape == AutomationShape::Step ||
				offsets[j + 1]->value == offsets[j]->value;
			if (!holds)
				continue;
			const double value = offsets[j]->value;
			const int64_t to = std::min(j + 1 == offsets.size() ? last : offsets[j + 1]->position.value, last);
			const Sample atFrom = sample(offsets, from, true, false);
			if (!stretches.empty() && stretches.back().to == from && stretches.back().value == value && atFrom.before &&
				*atFrom.before == value)
				stretches.back().to = to; // no jump at from: the stretch goes on
			else
				stretches.push_back({from, to, value});
		}
		// Whether [from, to] lies within one stretch; the stretch x lies strictly inside, if any; the end of the
		// stretch x lies in, where the trim holds one value from x on (x within a stretch, at its start).
		const auto withinStretch = [&](int64_t from, int64_t to)
		{
			return std::any_of(
				stretches.begin(), stretches.end(), [&](const Stretch& s) { return s.from <= from && to <= s.to; });
		};
		const auto stretchInside = [&](int64_t x) -> const Stretch*
		{
			for (const Stretch& s : stretches)
				if (s.from < x && x < s.to)
					return &s;
			return nullptr;
		};
		const auto stretchEndAt = [&](int64_t x) -> std::optional<int64_t>
		{
			for (const Stretch& s : stretches)
				if (s.from <= x && x < s.to)
					return s.to;
			return std::nullopt;
		};
		// A bent segment of either curve becomes eight straight pieces where the trim varies between the
		// positions; where it holds one value, the curve keeps its bend.
		const size_t corners = positions.size();
		for (size_t i = 0; i + 1 < corners; ++i)
		{
			const int64_t from = positions[i];
			const int64_t to = positions[i + 1];
			if (withinStretch(from, to))
				continue;
			if (sample(curve, from, false, virginTerritory).shape != AutomationShape::Curve &&
				sample(offsets, from, true, false).shape != AutomationShape::Curve)
				continue;
			for (int64_t piece = 1; piece < 8; ++piece)
				positions.push_back(from + ((to - from) * piece / 8));
		}
		std::sort(positions.begin(), positions.end());
		positions.erase(std::unique(positions.begin(), positions.end()), positions.end());
		const auto add = [&](int64_t position, double value, AutomationShape shape, double bend, bool terminator)
		{
			AutomationPoint point;
			point.position = {base, position};
			point.value = std::clamp(value, minimum, maximum);
			point.shape = shape;
			point.curve = bend;
			point.terminator = terminator;
			result.push_back(point);
		};
		for (const int64_t position : positions)
		{
			const Sample original = sample(curve, position, false, virginTerritory);
			if (!original.at)
				continue; // in a gap: trim changes only existing automation
			// Every lane point at a position strictly inside a stretch where the trim holds one value keeps
			// its point as it is, shifted by that value; where the lane has no point, the stretch adds nothing.
			if (const Stretch* stretch = stretchInside(position))
			{
				const auto firstAtPos = std::lower_bound(curve.begin(), curve.end(), position,
					[](const AutomationPoint* point, int64_t x) { return point->position.value < x; });
				const auto after = std::upper_bound(curve.begin(), curve.end(), position,
					[](int64_t x, const AutomationPoint* point) { return x < point->position.value; });
				if (firstAtPos != curve.end() && (*firstAtPos)->position.value == position)
				{
					for (auto it = firstAtPos; it != after; ++it)
						copy(**it, stretch->value);
					// A bent segment the stretch ends in keeps its bend up to there: the same curve, scaled
					// to that part.
					const AutomationPoint& lastAtPos = **std::prev(after);
					if (lastAtPos.shape == AutomationShape::Curve && after != curve.end() &&
						(*after)->position.value > stretch->to)
						result.back().curve *= fraction(lastAtPos, **after, stretch->to);
				}
				continue;
			}
			const Sample offset = sample(offsets, position, true, false);
			const double at = *original.at + offset.at.value_or(0.0);
			// Where either curve jumps, the result arrives at the value from before first, unless it holds a step's.
			if (original.before && (result.empty() || result.back().shape != AutomationShape::Step))
			{
				const double before = *original.before + offset.before.value_or(0.0);
				if (before != at)
					add(position, before, AutomationShape::Step, 0.0, false);
			}
			const bool steps = original.shape == AutomationShape::Step && offset.shape == AutomationShape::Step;
			AutomationShape shape = steps ? AutomationShape::Step : AutomationShape::Linear;
			double bend = 0.0;
			if (position == last || stretchEndAt(position).has_value())
			{
				// From here on the trim holds one value: the segment from here keeps its shape, a point here
				// its own, and a bent segment the part of its bend up to whichever comes first, the stretch's
				// end or the lane's next point.
				shape = original.shape;
				const auto next = std::upper_bound(curve.begin(), curve.end(), position,
					[](int64_t x, const AutomationPoint* point) { return x < point->position.value; });
				if (next != curve.begin())
				{
					const AutomationPoint& from = **std::prev(next);
					if (from.position.value == position)
						shape = from.shape;
					if (shape == AutomationShape::Curve)
					{
						if (next == curve.end())
						{
							bend = from.curve; // the lane's last point: its own bend
						}
						else
						{
							const std::optional<int64_t> stretchEnd = stretchEndAt(position);
							const int64_t end =
								std::min(stretchEnd.value_or((*next)->position.value), (*next)->position.value);
							bend = from.curve * (fraction(from, **next, end) - fraction(from, **next, position));
						}
					}
				}
			}
			add(position, at, shape, bend, original.terminator);
		}
		for (const AutomationPoint* point : curve)
			if (point->position.value > last)
				copy(*point, offsets.back()->value);
		return result;
	}

	double trimValueAt(const std::map<ObjectId, AutomationPoint>& trim, int64_t at)
	{
		return sample(sorted(trim), at, true, false).at.value_or(0.0);
	}

	std::vector<AutomationPoint> playedCurve(const Project& project, const AutomationLane& lane)
	{
		if (!lane.trim.empty())
			return trimmedCurve(lane.points, lane.trim, project.virginTerritory, g_minChannelVolume, project.maxVolume);
		std::vector<AutomationPoint> points;
		points.reserve(lane.points.size());
		for (const AutomationPoint* point : sorted(lane.points))
			points.push_back(*point);
		return points;
	}

	bool freezeLaneTrim(Project& project, AutomationLane& lane)
	{
		if (lane.trim.empty())
			return false;
		std::vector<AutomationPoint> played = playedCurve(project, lane);
		lane.points.clear();
		lane.trim.clear();
		for (AutomationPoint& point : played)
		{
			if (point.id == 0) // trimmedCurve keeps the ids of the points it leaves as they are
				point.id = project.newId();
			lane.points[point.id] = point;
		}
		return true;
	}
}
