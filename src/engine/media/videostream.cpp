// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/media/videostream.h"

#include <stdexcept>
#include <string>
#include <tuple>

namespace gnubase::engine
{
	bool operator==(const VideoStream& a, const VideoStream& b)
	{
		return std::tie(a.width, a.height, a.frames, a.framesPerSecond) ==
			std::tie(b.width, b.height, b.frames, b.framesPerSecond);
	}

	Json toJson(const VideoStream& video)
	{
		return {{"width", video.width}, {"height", video.height}, {"frames", video.frames},
			{"framesPerSecond", video.framesPerSecond}};
	}

	VideoStream videoStreamFromJson(const Json& json)
	{
		VideoStream video;
		video.width = json.at("width").get<int>();
		video.height = json.at("height").get<int>();
		video.frames = json.at("frames").get<int64_t>();
		video.framesPerSecond = json.at("framesPerSecond").get<double>();
		if (video.width <= 0 || video.height <= 0 || video.frames < 0 || video.framesPerSecond <= 0.0)
			throw std::invalid_argument("not a video stream: " + json.dump());
		return video;
	}

}
