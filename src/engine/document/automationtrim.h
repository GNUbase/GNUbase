// SPDX-License-Identifier: GPL-3.0-or-later
// Trim (#122, reference manual p. 888): a trim curve raises or lowers an automation curve by its values, so that a
// write pass in trim mode changes the curve from a previous pass and keeps its shape.
#pragma once

#include "engine/document/document.h"

#include <cstdint>
#include <map>
#include <vector>

namespace gnubase::engine
{
	// The curve of points (an automation lane's, sorted by position as the lane plays them) with trim's values added:
	// points where either curve has one, with the sum of both curves' values there, clamped to minimum and maximum.
	// The trim curve is 0 before its first point and has its last point's value after its last one; its terminators
	// don't count. Wherever the trim holds one value, the result is points as they are, shifted by that value: with
	// their ids, shapes and bends — before the trim curve's first point (where it is 0), after its last one, and
	// between two of its points whose segment holds one value (a step, or equal values at both ends), which with
	// the fill options are the stretches outside the pass. A bent segment the trim's points cut keeps its bend,
	// scaled to the part on each side of the cut. Where the trim varies between its points, the result is rebuilt:
	// points where either curve has one, where a curve jumps the result does too, and a bent segment of either
	// curve becomes eight straight pieces. Trim changes only existing automation: where points have a gap (a
	// terminator, or with virginTerritory before their first and after their last point) the result has the gap
	// too, and without points it has none. The result's points at the trim curve's points, and where the trim
	// varies, have no ids; the points the trim leaves as they are keep theirs, and positions in points' time base.
	std::vector<AutomationPoint> trimmedCurve(const std::map<ObjectId, AutomationPoint>& points,
		const std::map<ObjectId, AutomationPoint>& trim, bool virginTerritory, double minimum, double maximum);

	// A trim curve's value at a position, from there on: 0 before its first point, its last point's value after its
	// last one.
	double trimValueAt(const std::map<ObjectId, AutomationPoint>& trim, int64_t at);

	// The points a lane plays, sorted by position: its points, trimmed by its trim curve while that is kept apart.
	std::vector<AutomationPoint> playedCurve(const Project& project, const AutomationLane& lane);

	// Freezes a lane's trim curve (reference manual p. 889): its points become the curve it plays, and the lane keeps
	// no trim curve apart any more. For the edits that cut or move a lane's points, which the trim curve then follows
	// as part of them (#2485). Does nothing without a trim curve; whether it froze one.
	bool freezeLaneTrim(Project& project, AutomationLane& lane);
}
