// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/schema.h"

#include <cstdint>
#include <vector>

// Video tracks and their video events (#198, reference manual pp. 166, 1526-1542): a project has at most two video
// tracks (TrackType::Video, no channel), and each holds video events (project.videoEvents) that play the video of a
// pool media file. Decoding the pictures needs a codec library GNUbase doesn't have yet, so the engine models the
// videos and maps project positions to their frames (video.frameAt); the UI's video player window comes with the UI
// part. docs/features/video.md describes it all. videotrack.cpp has the commands, videoEvent.* and video.*.
namespace gnubase::engine
{
	class CommandContext;

	// The video track that plays at a position in samples: the lowest unmuted video track that has an event covering
	// it, with that event; none when no video plays there.
	struct PlayingVideo
	{
		ObjectId track = 0;
		ObjectId event = 0;
	};
	PlayingVideo videoAt(const Project& project, time::Samples position);

	// The video event's frame that plays at a project position in samples: the event's offset plus the frames the
	// position is into the event, counted at the video's own frame rate (the project frame rate when the file's rate
	// is none of the supported ones, reference manual p. 1527). The frame's timecode label at that rate.
	struct VideoFrame
	{
		int64_t frame = 0;
		time::FrameRate rate = time::g_fps25;
		double framesPerSecond = 0.0; // the video's true rate
		time::Timecode timecode;
	};
	VideoFrame frameAt(const Project& project, const VideoEvent& event, time::Samples position);

	// The video events of the project as videoEvent.list gives them, in timeline order: track order first, then
	// position, with each event's position and end also in samples.
	Json videoEventsJson(const Project& project);
}
