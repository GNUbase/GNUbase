// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

// The video stream of a media file (#198, reference manual p. 1526): what its container headers say about the
// video, without decoding the pictures. In its own header without a JSON dependency, so that the audio file readers
// and document.h can hold a media file's video without pulling in the schema. media/video.h has the JSON functions.
// Decoding and re-encoding video files needs a codec library, which GNUbase doesn't have yet. docs/features/video.md
// describes the feature.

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
		// The frame durations differ by more than rounding: no single rate fits, so video.adoptFrameRate refuses it.
		bool variableFrameRate = false;
	};

	bool operator==(const VideoStream& a, const VideoStream& b);
	inline bool operator!=(const VideoStream& a, const VideoStream& b)
	{
		return !(a == b);
	}
}
