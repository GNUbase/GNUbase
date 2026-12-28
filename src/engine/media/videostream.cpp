// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/media/videostream.h"

#include <tuple>

namespace gnubase::engine
{
	bool operator==(const VideoStream& a, const VideoStream& b)
	{
		return std::tie(a.width, a.height, a.frames, a.framesPerSecond, a.variableFrameRate) ==
			std::tie(b.width, b.height, b.frames, b.framesPerSecond, b.variableFrameRate);
	}
}
