// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/time/tempomap.h"

#include <pugixml.hpp>

#include <cstddef>
#include <string>
#include <vector>

// A note's per-note expression in DAWproject's own content (#1516, docs/features/note-expression.md): timelines of
// points inside the Note element, their times counted from the note's start.
namespace gnubase::engine
{
	// Ticks read from a file are cut here, far after the longest project's end, where cutAtLongest cuts them: they
	// can't overflow.
	inline constexpr double g_farthestTicks = 1e18;

	// How many points the ramps of one file's notes may add, so that a small file can't fill the memory.
	inline constexpr size_t g_maxRampPoints = size_t{1} << 20;

	// Writes the expression a note plays into its Note element: a Points timeline for each expression that DAWproject
	// has a type for, in Lanes if there are several, as a note holds one timeline. The points hold their value, as
	// playback does. Vibrato, expression and the points that don't play, after the note's end and its release phase,
	// are left out. id is unique in the file for this note.
	void writeNoteExpressions(pugi::xml_node element, const Note& note, const std::string& id);

	// The ticks from start, in ticks on the timeline, to time later, which is in seconds or else in beats. 0 for a
	// time that isn't finite.
	time::Ticks ticksAfter(const time::TempoMap& tempo, double start, double time, bool seconds);

	// The expression points inside a Note element, sorted by position. note has its length, channel and pitch already;
	// start is where it starts on the timeline, in ticks; seconds is the time unit around the element. Linear segments
	// become steps up to the note's end, as playback has no ramps. rampPoints counts the points they add to the file's
	// notes: once it is above g_maxRampPoints, steps were left out. Expressions and units that GNUbase doesn't know,
	// and points whose time or value isn't a finite number, are left out; values out of range are clamped.
	std::vector<ExpressionPoint> readNoteExpressions(const pugi::xml_node& element, const Note& note,
		const time::TempoMap& tempo, double start, bool seconds, size_t& rampPoints);
}
