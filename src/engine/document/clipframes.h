// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What plays a clip follows its audio when an edit of it moves the audio inside the file: the sample editor's Cut,
// Paste, Delete and Insert Silence (sampleeditor.cpp), and offline processes that change the clip's length
// (offlineprocessing.cpp).
#include "engine/document/document.h"

#include <functional>

namespace gnubase::engine
{
	class CommandContext;
	class ProjectModel;

	// Where an edit takes the frames of a clip.
	struct FrameMove
	{
		std::function<time::Samples(time::Samples)> edge;   // the edge of a range of the audio, such as an event's
		std::function<time::Samples(time::Samples)> anchor; // a point in the audio, such as a hitpoint
		// Whether the edit takes the audio at a frame away; none for an edit that keeps all of it, whose events then
		// keep a frame at least.
		std::function<bool(time::Samples)> removed;
	};

	struct ClipReplacement
	{
		ObjectId clip = 0;
		ObjectId event = 0; // gets a new version of the clip, which keeps its audio for its other users; 0: all change
		ObjectId media = 0; // the clip's file from now on, in the project already
		const FrameMove* move = nullptr; // none: the audio stays where it is
	};

	// Gives a clip, or the new version of it, another file, and moves its regions, hitpoints, pitch segments, fades and
	// snap point and the offsets, lengths, fades, volume curves and snap points of the events that play it, in inactive
	// track versions too. change makes the edit's other changes to the clip, its warp among them, before its events
	// move. Events left without audio go. Emits clip.added or clip.changed, audioEvent.changed, audioEvent.removed and
	// track.changed. Returns the clip changed, or the new version.
	ObjectId replaceClipMedia(Project& project, ProjectModel& model, CommandContext& context,
		const ClipReplacement& replacement, const std::function<void(Clip&)>& change);
}
