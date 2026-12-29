// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	// An audio event's volume curve as the project window's event display and the audio part editor draw and edit it
	// (reference manual pp. 398-400): where its points sit in dp and how a drag moves them.
	struct VolumeCurveEvent
	{
		double start = 0.0;      // the event's own start, seconds, where its clip offset plays
		double shownStart = 0.0; // the part of it shown, seconds: no point outside it
		double shownEnd = 0.0;
		int64_t offset = 0;    // the clip frame at its start
		int64_t length = 0;    // the clip frames it plays
		double timeRate = 0.0; // clip frames per second
		double volume = 0.0;   // the event's volume, dB
	};

	// The lane the event's curve is in and the stretch the display shows, in dp: x dp is (seconds - viewStart) /
	// secondsPerDp, and the curve goes from the lane's bottom (silence) to its top (+6 dB, g_volumeLineTop).
	struct VolumeCurvePlace
	{
		double top = 0.0;
		double bottom = 0.0;
		double viewStart = 0.0;
		double secondsPerDp = 0.0;
	};

	inline constexpr double g_curvePointReach = 6.0; // dp around a curve point that grab it

	std::optional<std::pair<double, double>> volumeCurvePointDp(
		const VolumeCurveEvent& event, const VolumeCurvePlace& place, const engine::VolumePoint& point);
	std::optional<size_t> volumeCurvePointAt(const VolumeCurveEvent& event, const VolumeCurvePlace& place,
		const std::vector<engine::VolumePoint>& curve, double x, double y);
	void volumeCurveDrawTo(std::vector<std::pair<double, double>>& drawn, const VolumeCurveEvent& event,
		const VolumeCurvePlace& place, double x, double y, bool release);
	std::vector<engine::VolumePoint> volumeCurveDrawn(const VolumeCurveEvent& event, const VolumeCurvePlace& place,
		const std::vector<engine::VolumePoint>& base, const std::vector<std::pair<double, double>>& drawn);
	engine::VolumePoint volumeCurveNewPoint(
		const VolumeCurveEvent& event, const VolumeCurvePlace& place, double x, double y);
	engine::VolumePoint volumeCurveMovedPoint(const VolumeCurveEvent& event, const VolumeCurvePlace& place,
		const engine::VolumePoint& point, double dx, double dy);
}
