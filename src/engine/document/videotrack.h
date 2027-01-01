// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/schema.h"

#include <cstdint>
#include <optional>
#include <vector>

// Video tracks and their video events (#198, reference manual pp. 166, 1526-1542): a project has at most two video
// tracks (TrackType::Video, no channel), and each holds video events (project.videoEvents) that play the video of a
// pool media file. Decoding the pictures needs a codec library GNUbase doesn't have yet, so the engine models the
// videos and maps project positions to their frames (video.frameAt); the UI's video player window comes with the UI
// part. docs/features/video.md describes it all. videotrack.cpp has the commands, videoEvent.* and video.*.
namespace gnubase::engine
{
	class CommandContext;

	// The video track that plays at a position in samples: the lowest video track that is not muted, in itself or its
	// folder, and has video events, with its event covering the position; none when no event covers it there.
	struct PlayingVideo
	{
		ObjectId track = 0;
		ObjectId event = 0;
	};
	PlayingVideo videoAt(const Project& project, time::Samples position);

	// The video event's frame that plays at a project position in samples: the event's offset plus the frames the
	// position is into the event at the video's own frame rate, with the frame's timecode label counted at the project
	// rate that follows the video's true rate (the project's frame rate when none does, reference manual p. 1527).
	// None past the video's last frame.
	struct VideoFrame
	{
		int64_t frame = 0;
		time::FrameRate rate = time::g_fps25;
		double framesPerSecond = 0.0; // the video's true rate
		time::Timecode timecode;
	};
	std::optional<VideoFrame> frameAt(const Project& project, const VideoEvent& event, time::Samples position);

	// The video events of the project as videoEvent.list gives them, in timeline order: track order first, then
	// position, with each event's position and end also in samples.
	Json videoEventsJson(const Project& project);
}
