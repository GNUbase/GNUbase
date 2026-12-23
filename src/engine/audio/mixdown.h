// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

#include <cstdint>

namespace gnubase::engine
{
	// Shared by mixdown.export and project-saved export queue definitions, on the command thread.
	Json mixdownParameters();
	void checkMixdownFormat(const Json& parameters, double projectRate);

	// How much of what is before a real-time export's range renders in real time; the rest renders as fast as it can.
	inline constexpr double g_realTimeLeadSeconds = 30.0;

	// The pacing of a real-time export whose first lead frames are before its range: when done rendered frames are due,
	// in seconds after the end of the part that renders as fast as it can. 0 up to that end, where nothing waits.
	double realTimeDue(uint64_t done, uint64_t lead, double rate);
}
