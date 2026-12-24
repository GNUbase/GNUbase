// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"

#include <limits>
#include <optional>
#include <utility>

// The editors' Independent Track Loop (#719, reference manual pp. 700-701, 1123, 1142): docs/features/midi-editors.md
// describes it.
namespace gnubase::engine::midi
{
	// A loop is at least a sixty-fourth note long, so that a long project doesn't repeat it without end.
	inline constexpr time::Ticks g_minTrackLoop = time::g_ticksPerQuarter / 16;

	// The ids of a loop's repeats go down from the highest one, and no event of a project has one above this.
	inline constexpr ObjectId g_lastEventId = std::numeric_limits<ObjectId>::max() / 2;

	// The part with the events from start to before end repeated up to until, and those from end on gone, all in ticks
	// from the part's start: the loop goes on from there, whatever length the part has. What starts before the loop
	// stays; a note in it ends with it, and each repeat starts with the controller values and directions that the loop
	// starts with. In cycle, project cycle playback, the loop starts anew at the cycle's start, if that lies in it or
	// after it.
	MidiPart repeatedLoop(const MidiPart& part, time::Ticks start, time::Ticks end, time::Ticks until,
		const std::optional<std::pair<time::Ticks, time::Ticks>>& cycle = std::nullopt);

	// The part as it plays in the loop of the editor that shows it (Project::trackLoops), up to the project's length
	// or the end of its cycle, or nothing if no editor loops it.
	std::optional<MidiPart> playedLoop(const Project& project, const MidiPart& part);
}
