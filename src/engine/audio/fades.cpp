// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/fades.h"

#include "engine/audio/automation.h"

#include <algorithm>
#include <cmath>

namespace gnubase::engine
{
	namespace
	{
		constexpr double g_pi = 3.14159265358979323846;

		double exponential(double x) noexcept
		{
			return std::expm1(g_fadeCurvature * x) / std::expm1(g_fadeCurvature);
		}
	}

	double fadeGain(FadeShape shape, double x) noexcept
	{
		x = std::clamp(x, 0.0, 1.0);
		switch (shape)
		{
		case FadeShape::Linear:
			return x;
		case FadeShape::Exponential:
			return exponential(x);
		case FadeShape::Logarithmic:
			return 1.0 - exponential(1.0 - x);
		case FadeShape::SCurve:
			return (1.0 - std::cos(g_pi * x)) / 2.0;
		case FadeShape::EqualPower:
			return std::sin(g_pi * x / 2.0);
		}
		return x; // not reached: every shape is handled
	}

	bool mirrorShape(FadeShape shape, FadeShape& mirror) noexcept
	{
		switch (shape)
		{
		case FadeShape::Linear:
		case FadeShape::SCurve:
			mirror = shape;
			return true;
		case FadeShape::Exponential:
			mirror = FadeShape::Logarithmic;
			return true;
		case FadeShape::Logarithmic:
			mirror = FadeShape::Exponential;
			return true;
		case FadeShape::EqualPower:
			break;
		}
		return false;
	}

	namespace
	{
		// The knots of a curve drawn with points: (0, 0), the points, (1, 1).
		FadePoint knot(const std::vector<FadePoint>& points, size_t i) noexcept
		{
			if (i == 0)
				return {0.0, 0.0};
			return i <= points.size() ? points[i - 1] : FadePoint{1.0, 1.0};
		}

		double slope(const FadePoint& a, const FadePoint& b) noexcept
		{
			return (b.gain - a.gain) / (b.position - a.position);
		}

		// The slope of the curve at knot i of n.
		double tangent(const std::vector<FadePoint>& points, size_t i, size_t n, bool damped) noexcept
		{
			if (i == 0)
				return slope(knot(points, 0), knot(points, 1));
			if (i + 1 == n)
				return slope(knot(points, i - 1), knot(points, i));
			const double m = slope(knot(points, i - 1), knot(points, i + 1));
			if (!damped)
				return m;
			const double before = slope(knot(points, i - 1), knot(points, i));
			const double next = slope(knot(points, i), knot(points, i + 1));
			if (before * next <= 0.0)
				return 0.0;
			const double limit = 3.0 * std::min(std::abs(before), std::abs(next));
			return std::clamp(m, -limit, limit);
		}

		double pointsGain(const std::vector<FadePoint>& points, FadeInterpolation interpolation, double x) noexcept
		{
			const size_t n = points.size() + 2;
			// The segment from knot i to knot i + 1 that holds x.
			const auto next = std::upper_bound(
				points.begin(), points.end(), x, [](double at, const FadePoint& point) { return at < point.position; });
			const auto i = static_cast<size_t>(next - points.begin());
			const FadePoint a = knot(points, i);
			const FadePoint b = knot(points, i + 1);
			const double h = b.position - a.position;
			const double t = (x - a.position) / h;
			if (interpolation == FadeInterpolation::Linear)
				return a.gain + ((b.gain - a.gain) * t);
			// Cubic Hermite from a to b.
			const bool damped = interpolation == FadeInterpolation::DampedSpline;
			const double t2 = t * t;
			const double t3 = t2 * t;
			const double h00 = (2.0 * t3) - (3.0 * t2) + 1.0;
			const double h10 = t3 - (2.0 * t2) + t;
			const double h01 = (3.0 * t2) - (2.0 * t3);
			const double h11 = t3 - t2;
			const double gain = (h00 * a.gain) + (h10 * h * tangent(points, i, n, damped)) + (h01 * b.gain) +
				(h11 * h * tangent(points, i + 1, n, damped));
			return std::clamp(gain, 0.0, 1.0);
		}
	}

	double fadeGain(const Fade& fade, double x) noexcept
	{
		if (fade.points.empty())
			return fadeGain(fade.shape, x);
		return pointsGain(fade.points, fade.interpolation, std::clamp(x, 0.0, 1.0));
	}

	std::vector<FadePoint> mirroredPoints(const std::vector<FadePoint>& points)
	{
		std::vector<FadePoint> mirrored;
		mirrored.reserve(points.size());
		for (auto point = points.rbegin(); point != points.rend(); ++point)
			mirrored.push_back({1.0 - point->position, 1.0 - point->gain});
		return mirrored;
	}

	bool validFadePoints(const std::vector<FadePoint>& points) noexcept
	{
		double previous = 0.0;
		for (const FadePoint& point : points)
		{
			const bool inside = point.position > previous && point.position < 1.0 && point.gain >= 0.0 &&
				point.gain <= 1.0; // false for NaN too
			if (!inside)
				return false;
			previous = point.position;
		}
		return points.size() <= g_maxFadePoints;
	}

	Fade shapedFade(FadeShape shape)
	{
		Fade fade;
		fade.shape = shape;
		return fade;
	}

	Fade crossfadeCurve(const Crossfade& crossfade, bool out)
	{
		Fade fade = shapedFade(out ? crossfade.outShape : crossfade.shape);
		fade.points = out ? crossfade.outPoints : crossfade.points;
		fade.interpolation = out ? crossfade.outInterpolation : crossfade.interpolation;
		return fade;
	}

	namespace
	{
		// The first point after position.
		std::vector<GainPoint>::const_iterator after(const std::vector<GainPoint>& points, double position) noexcept
		{
			return std::upper_bound(points.begin(), points.end(), position,
				[](double at, const GainPoint& point) { return at < static_cast<double>(point.position); });
		}
	}

	double curveGain(const std::vector<GainPoint>& points, double position) noexcept
	{
		if (points.empty())
			return 1.0;
		const auto next = after(points, position);
		if (next == points.begin())
			return next->gain;
		if (next == points.end())
			return points.back().gain;
		const GainPoint& from = *(next - 1);
		const double x =
			(position - static_cast<double>(from.position)) / static_cast<double>(next->position - from.position);
		return from.gain + ((next->gain - from.gain) * automationBend(x, from.curve));
	}

	namespace
	{
		double envelopeSlope(const std::vector<GainPoint>& points, size_t i) noexcept
		{
			const double h = static_cast<double>(points[i + 1].position - points[i].position);
			return h > 0.0 ? (points[i + 1].gain - points[i].gain) / h : 0.0;
		}

		double envelopeTangent(const std::vector<GainPoint>& points, size_t i, bool damped) noexcept
		{
			const size_t n = points.size();
			if (n == 1)
				return 0.0;
			if (i == 0)
				return envelopeSlope(points, 0);
			if (i + 1 == n)
				return envelopeSlope(points, n - 2);
			const double before = envelopeSlope(points, i - 1);
			const double next = envelopeSlope(points, i);
			const double h = static_cast<double>(points[i + 1].position - points[i - 1].position);
			const double m = h > 0.0 ? (points[i + 1].gain - points[i - 1].gain) / h : 0.0;
			if (!damped)
				return m;
			if (before * next <= 0.0)
				return 0.0;
			const double limit = 3.0 * std::min(std::abs(before), std::abs(next));
			return std::clamp(m, -limit, limit);
		}
	}

	double curveGain(const std::vector<GainPoint>& points, double position, FadeInterpolation interpolation) noexcept
	{
		if (interpolation == FadeInterpolation::Linear)
			return curveGain(points, position);
		if (points.empty())
			return 1.0;
		const auto next = after(points, position);
		if (next == points.begin())
			return next->gain;
		if (next == points.end())
			return points.back().gain;
		const size_t i = static_cast<size_t>((next - points.begin()) - 1);
		const GainPoint& a = points[i];
		const GainPoint& b = points[i + 1];
		const double h = static_cast<double>(b.position - a.position);
		if (h <= 0.0)
			return b.gain;
		const double t = (position - static_cast<double>(a.position)) / h;
		const bool damped = interpolation == FadeInterpolation::DampedSpline;
		const double t2 = t * t;
		const double t3 = t2 * t;
		const double h00 = (2.0 * t3) - (3.0 * t2) + 1.0;
		const double h10 = t3 - (2.0 * t2) + t;
		const double h01 = (3.0 * t2) - (2.0 * t3);
		const double h11 = t3 - t2;
		const double gain = (h00 * a.gain) + (h10 * h * envelopeTangent(points, i, damped)) + (h01 * b.gain) +
			(h11 * h * envelopeTangent(points, i + 1, damped));
		return std::max(0.0, gain);
	}

	bool curveChanges(const std::vector<GainPoint>& points, time::Samples position, time::Samples frames) noexcept
	{
		if (points.empty())
			return false;
		// Between points the gain only rises or falls, so it is level where no point is inside and the block's first
		// and last frames agree. Not the frame after it: a jump there can return to the first frame's gain (#670).
		const auto next = after(points, static_cast<double>(position));
		return (next != points.end() && next->position < position + frames) ||
			curveGain(points, static_cast<double>(position)) !=
			curveGain(points, static_cast<double>(position + frames - 1));
	}

	std::vector<GainPoint> gainPoints(const std::vector<VolumePoint>& points)
	{
		std::vector<GainPoint> result;
		result.reserve(points.size());
		for (const VolumePoint& point : points)
			result.push_back({point.position, std::pow(10.0, point.volume / 20.0), point.curve});
		return result;
	}

	double volumeDb(double gain)
	{
		return gain > 0.0 ? std::clamp(20.0 * std::log10(gain), g_minEventVolume, g_maxEventVolume) : g_minEventVolume;
	}

	std::vector<VolumePoint> cutVolumeCurve(
		const std::vector<VolumePoint>& points, time::Samples from, time::Samples to)
	{
		std::vector<VolumePoint> result;
		if (points.empty())
			return result;
		const std::vector<GainPoint> gains = gainPoints(points);
		const auto add = [&](time::Samples position)
		{ result.push_back({position, volumeDb(curveGain(gains, static_cast<double>(position))), 0.0}); };
		if (std::none_of(
				points.begin(), points.end(), [from](const VolumePoint& point) { return point.position == from; }))
			add(from);
		for (const VolumePoint& point : points)
			if (point.position >= from && point.position <= to)
				result.push_back(point);
		if (result.back().position != to)
			add(to);
		// Each point bends like the part of the segment it was in, up to the next point: a part from a to b of a
		// segment (as fractions of it) is automationBend's exponential again, with curve * (b - a).
		for (size_t i = 0; i + 1 < result.size(); ++i)
		{
			const time::Samples q = result[i].position;
			const time::Samples r = result[i + 1].position;
			const auto next = std::upper_bound(points.begin(), points.end(), q,
				[](time::Samples at, const VolumePoint& point) { return at < point.position; });
			if (r == q || next == points.begin() || next == points.end())
				continue;
			const VolumePoint& start = *(next - 1);
			result[i].curve =
				start.curve * static_cast<double>(r - q) / static_cast<double>(next->position - start.position);
		}
		return result;
	}
}
