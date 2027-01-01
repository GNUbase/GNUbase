// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/analysis/pitch.h"
#include "engine/document/document.h"
#include "engine/dsp/warp.h"
#include "engine/schema.h"

#include <string>
#include <vector>

// Audio pitch editing (#183, reference manual pp. 659-689, docs/features/pitch-editing.md): the notes found in a clip's
// monophonic audio, moving, quantizing and straightening them, and how events play them.
namespace gnubase::engine
{
	namespace midi
	{
		struct Scale;
	}
	class Engine;
	class JobContext;
	class Jobs;
	class ProjectModel;

	// Reads a scale from {root, type} as the commands take it; throws CommandError for values that don't fit.
	midi::Scale readScale(const Json& given);

	// Where a clip frame of an audio event plays, in project samples, and a project sample in ticks.
	time::Samples sampleOfEvent(const Project& project, const AudioEvent& event, time::Samples frame);
	time::Ticks ticksOfSample(const Project& project, time::Samples sample);

	// A note found in a section of an audio file, with the pitch segment that makes it.
	struct DetectedNote
	{
		analysis::PitchSegment note; // in samples from the section's start
		ClipPitchSegment segment;    // in file frames, with its pitch and curve; shift and straighten are 0
	};

	// Finds the notes in the frames from start to end of a media file and makes their pitch segments. Reports
	// progress and cancellation on job. Fails if the file can't be read.
	std::vector<DetectedNote> detectNotes(
		const MediaFile& media, time::Samples start, time::Samples end, JobContext& job);

	// Whether a segment plays other than its audio does.
	bool edited(const ClipPitchSegment& segment);

	// Whether an audio event plays a part of an edited segment of its clip, and the clip doesn't bypass its changes.
	bool playsPitchEdits(const Clip& clip, const AudioEvent& event);

	// The clip frame of a pitch segment that decides which chord it plays under (#184): where its pitch is reached, the
	// first curve value within 50 cents of its pitch (its start without a curve), plus min(50 ms, half of what is
	// left). sampleRate is that of the clip's frames.
	time::Samples segmentChordFrame(const ClipPitchSegment& segment, double sampleRate);

	// Where a move by semitones takes a pitch with a Pitch Snap Mode (reference manual p. 674): absolute, on the
	// semitone closest to it, relative, by whole semitones, or off, as it is.
	double movedPitch(double pitch, double semitones, const std::string& snap);

	// The pitch a segment plays at a clip frame, in MIDI notes with fractions: its pitch and shift, with its curve,
	// straightened over its range, and its tilt.
	double playedPitch(const ClipPitchSegment& segment, double frame);

	// The pitch map of an event of the clip that plays by a warp map: the event's own, such as global transposition's,
	// with what its clip's segments add. Straightening glides through a segment, in steps of a few milliseconds.
	std::vector<dsp::PitchPoint> withPitchEdits(
		const Clip& clip, const std::vector<dsp::WarpPoint>& map, const std::vector<dsp::PitchPoint>& pitch);
	// The formant map of an event of the clip, in semitones from the algorithm's own formant shift, and its gain map
	// from the segments' volumes and mutes, with ramps of a few milliseconds at their boundaries. Both are empty
	// while the clip bypasses its changes.
	std::vector<dsp::FormantPoint> withFormantEdits(const Clip& clip, const std::vector<dsp::WarpPoint>& map);
	std::vector<dsp::GainPoint> withGainEdits(
		const Clip& clip, const std::vector<dsp::WarpPoint>& map, double sampleRate);

	// The algorithm an event of the clip plays with: with pitch edits it keeps the formants, so that a moved voice
	// stays the same singer's, and uses an algorithm that can shift them on its own when the clip's can't.
	dsp::StretchAlgorithm playedAlgorithm(const Clip& clip, const AudioEvent& event, dsp::StretchAlgorithm algorithm);

	Json toJson(const ClipPitchSegment& segment);
	// Reads a clip's segments, by start. Leaves out those that aren't within length frames, overlap the one before or
	// have values out of range.
	std::vector<ClipPitchSegment> pitchSegmentsFromJson(const Json& json, time::Samples length);

	// clip.detectPitch (a job), clip.setPitchSegments, clip.getPitchSegments, clip.movePitchSegments,
	// clip.quantizePitchSegments, clip.straightenPitchSegments, clip.setPitchSegmentFormant,
	// clip.setPitchSegmentVolume, clip.setPitchSegmentMute, clip.setPitchBypass, clip.resetPitchSegments,
	// clip.splitPitchSegments, clip.gluePitchSegments, clip.deletePitchSegments and clip.resizePitchSegments.
	void registerPitchSegmentCommands(ProjectModel& model, Engine& engine, Jobs& jobs);
}
