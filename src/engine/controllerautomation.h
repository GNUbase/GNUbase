// SPDX-License-Identifier: GPL-3.0-or-later
// MIDI controller data that a record-enabled track receives while it writes automation (#2502, reference manual
// pp. 1183-1185). The audio thread queues it for the command thread, which writes it onto the controller's
// automation track.
#pragma once

#include "engine/document/document.h"

#include <cstdint>

namespace gnubase::engine
{
	// One controller event from a track's MIDI input, as the audio thread played it.
	struct ControllerAutomationInput
	{
		ObjectId track = 0;
		int64_t position = 0;   // project samples where playback played it
		uint8_t controller = 0; // 0-127
		uint8_t channel = 0;    // the MIDI channel, 0-15
		double value = 0.0;     // 0 to 1
		// What playback had when it played it, which a later command thread no longer sees: the cycle lap
		// (PlayedPositions::lapAt), the arranger chain turns before it and the locates applied before it. A write
		// pass starts a new pass where the lap or the arranger turns changed since its last write, and input whose
		// locates is older than the transport's is dropped. lapFrom is the right locator the lap jumped from,
		// arrangerJumpFrom where the arranger turn jumped from, as a queued write's punch out needs them (-1 if
		// neither happened).
		uint64_t lap = 0;
		uint64_t arrangerJumps = 0;
		uint64_t locates = 0;
		int64_t lapFrom = -1;
		int64_t arrangerJumpFrom = -1;
	};
}
