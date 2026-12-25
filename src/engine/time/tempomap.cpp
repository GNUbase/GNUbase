// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/time/tempomap.h"

#include <algorithm>

#include <cmath>
#include <limits>
#include <stdexcept>

namespace gnubase::time
{
	namespace
	{
		double toBeats(double ticks)
		{
			return ticks / static_cast<double>(g_ticksPerQuarter);
		}
	}

	TempoMap::TempoMap(double bpm) : TempoMap(std::vector<TempoPoint>{{0, bpm, false}})
	{
	}

	TempoMap::TempoMap(const std::vector<TempoPoint>& points) : m_points(points)
	{
		if (points.empty() || points.front().position != 0)
			throw std::invalid_argument("a tempo map starts with a point at position 0");
		m_segments.reserve(points.size());
		for (const TempoPoint& point : points)
		{
			const bool inRange = point.bpm >= g_minBpm && point.bpm <= g_maxBpm; // false for NaN
			if (!inRange)
				throw std::invalid_argument("tempo out of range");
			if (!m_segments.empty())
			{
				Segment& previous = m_segments.back();
				if (point.position <= previous.start)
					throw std::invalid_argument("tempo points must be in increasing order");
				if (point.ramp)
					previous.slope =
						(point.bpm - previous.bpm) / toBeats(static_cast<double>(point.position - previous.start));
			}
			// The segments up to this point are complete, so toSeconds can already measure it.
			const double seconds = m_segments.empty() ? 0.0 : toSeconds(point.position);
			m_segments.push_back({point.position, seconds, point.bpm, 0.0});
		}
	}

	double TempoMap::toSeconds(Ticks tick) const
	{
		return toSecondsExact(static_cast<double>(tick));
	}

	double TempoMap::toSecondsExact(double tick) const
	{
		// The segments start at whole ticks, so the floored tick finds the one the exact tick is in. A tick near the
		// largest Ticks value rounds up to 2^63 as a double, past every Ticks value: the last segment holds it.
		const double floored = std::floor(tick);
		const auto largest = std::numeric_limits<Ticks>::max();
		const Ticks whole = floored < static_cast<double>(largest) ? static_cast<Ticks>(floored) : largest;
		const Segment& segment = detail::lastAtOrBefore(m_segments, &Segment::start, whole);
		const double beats = toBeats(tick - static_cast<double>(segment.start));
		if (segment.slope == 0.0 || beats < 0.0)
			return segment.seconds + (beats * 60.0 / segment.bpm);
		// The tempo grows linearly per beat, so the time is the integral of 60 / tempo.
		return segment.seconds + (60.0 / segment.slope * std::log1p(segment.slope * beats / segment.bpm));
	}

	Ticks TempoMap::toTicks(double seconds) const
	{
		return std::llround(toTicksExact(seconds));
	}

	double TempoMap::toTicksExact(double seconds) const
	{
		const Segment& segment = detail::lastAtOrBefore(m_segments, &Segment::seconds, seconds);
		const double offset = seconds - segment.seconds;
		const double beats = segment.slope == 0.0 || offset < 0.0
			? offset * segment.bpm / 60.0
			: segment.bpm / segment.slope * std::expm1(segment.slope * offset / 60.0);
		return static_cast<double>(segment.start) + (beats * static_cast<double>(g_ticksPerQuarter));
	}

	Samples TempoMap::toSamples(Ticks tick, double sampleRate) const
	{
		return std::llround(toSeconds(tick) * sampleRate);
	}

	Ticks TempoMap::toTicks(Samples sample, double sampleRate) const
	{
		return toTicks(static_cast<double>(sample) / sampleRate);
	}

	Ticks gridTicks(Samples sample, const TempoMap& tempo, double sampleRate)
	{
		const Ticks nearest = tempo.toTicks(sample, sampleRate);
		for (Ticks division = 1; division <= 128; ++division)
		{
			if (g_ticksPerQuarter % division != 0)
				continue;
			const Ticks step = g_ticksPerQuarter / division;
			const Ticks onGrid = (nearest + (step / 2)) / step * step;
			if (tempo.toSamples(onGrid, sampleRate) == sample)
				return onGrid;
		}
		return nearest;
	}

	bool TempoMap::operator==(const TempoMap& other) const
	{
		return std::equal(m_points.begin(), m_points.end(), other.m_points.begin(), other.m_points.end(),
			[](const TempoPoint& a, const TempoPoint& b)
			{ return a.position == b.position && a.bpm == b.bpm && a.ramp == b.ramp; });
	}

	double TempoMap::bpmAt(Ticks tick) const
	{
		const Segment& segment = detail::lastAtOrBefore(m_segments, &Segment::start, tick);
		const double beats = toBeats(static_cast<double>(tick - segment.start));
		return beats < 0.0 ? segment.bpm : segment.bpm + (segment.slope * beats);
	}
}
