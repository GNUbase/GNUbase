// SPDX-License-Identifier: GPL-3.0-or-later
// What a punch out does to the points a write pass wrote (#122, reference manual p. 894): spike detection and
// reduction. Both take the pass's points sorted by position and keep the first and the last one.
#pragma once

#include "engine/document/document.h"

#include <cstdint>
#include <vector>

namespace gnubase::engine
{
	// Spike detection: removes a point that leaves the values of both its neighbours in the same direction while
	// they lie at most range apart (in the points' time base), a sudden change and back. A range of 0 removes none.
	void removeSpikes(std::vector<AutomationPoint>& points, int64_t range);

	// Reduction: removes the points the curve doesn't need. Of a ramp, those that the straight line between the
	// points kept around them passes within tolerance of (in the points' unit; 0 removes the points that lie on that
	// line, as repeated values do); of a step curve (stepped), those that repeat the value before them.
	void reducePoints(std::vector<AutomationPoint>& points, double tolerance, bool stepped);
}
