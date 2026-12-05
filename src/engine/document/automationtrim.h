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
	// don't count. Outside the trim curve's first and last point the result is points as they are, shifted by that
	// constant trim: with their ids, shapes and bends. Between them, where a curve jumps, the result does too, and a
	// bent segment of either curve becomes eight straight pieces. Trim changes only existing automation: where points
	// have a gap (a terminator, or with virginTerritory before their first and after their last point) the result
	// has the gap too, and without points it has none. The result's points between the trim curve's first and last
	// point have no ids, and positions in points' time base.
	std::vector<AutomationPoint> trimmedCurve(const std::map<ObjectId, AutomationPoint>& points,
		const std::map<ObjectId, AutomationPoint>& trim, bool virginTerritory, double minimum, double maximum);
}
