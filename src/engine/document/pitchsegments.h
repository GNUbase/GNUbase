// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/dsp/warp.h"
#include "engine/schema.h"

#include <string>
#include <vector>

// Audio pitch editing (#183, reference manual pp. 659-689, docs/features/pitch-editing.md): the notes found in a clip's
// monophonic audio, moving, quantizing and straightening them, and how events play them.
namespace gnubase::engine
{
	class Engine;
	class Jobs;
	class ProjectModel;

	// Whether a segment plays other than its audio does.
	bool edited(const ClipPitchSegment& segment);

	// Whether an audio event plays a part of an edited segment of its clip.
	bool playsPitchEdits(const Clip& clip, const AudioEvent& event);

	// Where a move by semitones takes a pitch with a Pitch Snap Mode (reference manual p. 674): absolute, on the
	// semitone closest to it, relative, by whole semitones, or off, as it is.
	double movedPitch(double pitch, double semitones, const std::string& snap);

	// The pitch map of an event of the clip that plays by a warp map: the event's own, such as global transposition's,
	// with what its clip's segments add. Straightening glides through a segment, in steps of a few milliseconds.
	std::vector<dsp::PitchPoint> withPitchEdits(
		const Clip& clip, const std::vector<dsp::WarpPoint>& map, const std::vector<dsp::PitchPoint>& pitch);

	// The algorithm an event of the clip plays with: with pitch edits it keeps the formants, so that a moved voice
	// stays the same singer's.
	dsp::StretchAlgorithm playedAlgorithm(const Clip& clip, const AudioEvent& event, dsp::StretchAlgorithm algorithm);

	Json toJson(const ClipPitchSegment& segment);
	// Reads a clip's segments, by start. Leaves out those that aren't within length frames, overlap the one before or
	// have values out of range.
	std::vector<ClipPitchSegment> pitchSegmentsFromJson(const Json& json, time::Samples length);

	// clip.detectPitch (a job), clip.setPitchSegments, clip.getPitchSegments, clip.movePitchSegments,
	// clip.quantizePitchSegments, clip.straightenPitchSegments, clip.resetPitchSegments, clip.splitPitchSegments,
	// clip.gluePitchSegments, clip.deletePitchSegments and clip.resizePitchSegments.
	void registerPitchSegmentCommands(ProjectModel& model, Engine& engine, Jobs& jobs);
}
