// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/media/videostream.h"

#include <optional>
#include <string>

// The video stream of a movie file (#198, reference manual p. 1526): readVideoStream parses the headers of a MOV,
// MP4 or AVI file for its first video stream, without decoding anything, so a media file knows its video's size, frame
// count and true frame rate when it is added to the pool. videoinfo.cpp has the parsing.
namespace gnubase::engine::detail
{
	// The first video stream's header of a MOV, MP4 or AVI file. None when the file is none of those containers, has
	// no video stream, or its headers can't be read. Throws AudioFileError when the file can't be opened.
	std::optional<VideoStream> readVideoStream(const std::string& path);
}
