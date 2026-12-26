// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/analysis/pitch.h"

#include <cstdint>
#include <functional>
#include <vector>

// Changing the notes of monophonic audio (#184, docs/features/harmony-voices.md), one vector of samples per channel.
// The audio keeps its length and timing, and what is between the notes stays as it is. Not real-time safe.
namespace gnubase::engine::dsp
{
	using Channels = std::vector<std::vector<float>>;

	// Flattens the steady pitch of each note towards its middle pitch by amount, 0 (as it is) to 1 (no vibrato), by
	// playing the note's audio that much faster or slower as its pitch moves. Slides between notes stay as they are.
	// checkCancelled, if given, runs now and then.
	Channels reduceVibrato(const Channels& audio, const analysis::PitchCurve& curve,
		const std::vector<analysis::PitchSegment>& notes, double amount,
		const std::function<void()>& checkCancelled = {});

	struct ShiftedNote
	{
		int64_t start = 0;
		int64_t end = 0;
		double semitones = 0.0;
	};

	// Shifts the pitch of each note, keeping its formants, with short crossfades at its ends. The notes are in order
	// and don't overlap. checkCancelled, if given, runs now and then; progress gets the part of the samples done, 0
	// to 1.
	Channels shiftNotes(const Channels& audio, double sampleRate, const std::vector<ShiftedNote>& notes,
		const std::function<void()>& checkCancelled = {}, const std::function<void(double)>& progress = {});
}
