// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

#include <cstdint>

// The video stream of a media file (#198, reference manual p. 1526): what its container headers say about the
// video, without decoding the pictures. In its own header, so that document.h can hold a media file's video without
// pulling in the settings namespace. Decoding and re-encoding video files needs a codec library, which GNUbase
// doesn't have yet. docs/features/video.md describes the feature.

namespace gnubase::engine
{
	// The video stream of a media file: the size of its pictures, how many frames it has and the true rate they go
	// by in real time. Read from the file's container headers (audiofile/videoinfo).
	struct VideoStream
	{
		int width = 0;
		int height = 0;
		int64_t frames = 0;
		double framesPerSecond = 0.0;
	};

	bool operator==(const VideoStream& a, const VideoStream& b);
	inline bool operator!=(const VideoStream& a, const VideoStream& b)
	{
		return !(a == b);
	}
	Json toJson(const VideoStream& video);
	// Throws std::invalid_argument on values that don't make a video stream.
	VideoStream videoStreamFromJson(const Json& json);
}
