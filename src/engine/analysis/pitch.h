// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <functional>
#include <vector>

// The pitch of monophonic audio over time and the notes in it (#184, docs/features/harmony-voices.md). They allocate
// and take time in proportion to the audio, so they run on job threads, never on audio threads.
namespace gnubase::engine::analysis
{
	// The pitch as MIDI note numbers with fractions (69 is 440 Hz), one value every hop samples, the first at sample 0.
	// 0 where the audio has no pitch: silence, breath, consonants, chords.
	struct PitchCurve
	{
		double hop = 1.0;
		std::vector<double> notes;

		// The pitch at a sample, between two values linearly; 0 where either has none.
		double at(double sample) const;
	};

	// The pitch of a single voice or instrument between 50 and 1200 Hz, every 5 ms, by the YIN method (de Cheveigné and
	// Kawahara, 2002) on the audio averaged down to about 12 kHz. checkCancelled, if given, runs now and then,
	// and progress gets the part of the audio done, 0 to 1.
	PitchCurve pitchCurve(const std::vector<float>& mono, double sampleRate,
		const std::function<void()>& checkCancelled = {}, const std::function<void(double)>& progress = {});

	// A note of monophonic audio: its samples and its middle pitch, around which its vibrato moves.
	struct PitchSegment
	{
		int64_t start = 0;
		int64_t end = 0; // after its last sample
		double pitch = 0.0;
		// The samples in it where the pitch stays around that, without the slides from and to other notes.
		int64_t steadyStart = 0;
		int64_t steadyEnd = 0;
	};

	// The notes of a pitch curve over length samples, in order: a note ends where the pitch does, or where it moves to
	// another note. Vibrato stays within its note, and two notes with a slide between them meet in its middle.
	std::vector<PitchSegment> pitchSegments(const PitchCurve& curve, int64_t length);
}
