// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/media/videostream.h"
#include "engine/schema.h"
#include "engine/time/timecode.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Video (#198, reference manual pp. 166, 1526-1542): the video stream of a media file, and the video output and
// player settings. Decoding and re-encoding video files needs a codec library, which GNUbase doesn't have yet, so
// this holds the model only: what a video file's headers say, which track plays which video where, and how a
// project position maps to a frame of the playing video. docs/features/video.md describes it all.
namespace gnubase::engine
{
	class Engine;
}

namespace gnubase::engine::settings
{
	class Store;
}

namespace gnubase::engine
{
	Json toJson(const VideoStream& video);
	// Throws std::invalid_argument on values that don't make a video stream.
	VideoStream videoStreamFromJson(const Json& json);

	// One of the video outputs on a display (#1874): the monitor it shows on, its windowed size, whether it fills
	// the monitor, and how much earlier its picture is delivered to make up for the display's delay. An output whose
	// monitor is gone falls back to the video player window (CLAUDE.md, rule 10).
	struct VideoOutput
	{
		uint64_t id = 0;     // unique and positive, given by video.output.add
		std::string display; // the connected monitor's name, as the UI reports it
		int width = 1280;    // in pixels, when not full screen
		int height = 720;    // in pixels, when not full screen
		bool fullscreen = false;
		double offsetMs = 0.0; // how much earlier this output's picture is delivered (reference manual p. 1532)

		bool operator==(const VideoOutput& other) const
		{
			return id == other.id && display == other.display && width == other.width && height == other.height &&
				fullscreen == other.fullscreen && offsetMs == other.offsetMs;
		}
	};

	// The video output and player settings (reference manual pp. 1531-1533), kept as one "video.settings" user
	// setting, so they are the same in every project, like the reference keeps the offset per output device.
	struct VideoSettings
	{
		std::string outputDevice = "onscreen"; // the active output device: the Onscreen Window, the video player window
		double offsetMs = 0.0; // how much earlier the video is delivered, to make up for the display's delay (p. 1532)
		std::string colorSpace = "auto";              // the output device's: auto, srgb, p3d65 or none
		std::string filesColorSpace = "auto";         // the project's video files': auto, srgb, p3d65 or none
		bool showTimecode = false;                    // the video player window shows the timecode (p. 1532)
		std::string timecodePosition = "bottomRight"; // where: topLeft, topRight, bottomLeft or bottomRight
		std::string playerSize = "actual";            // the window's size: quarter, half, actual, double or fullscreen
		std::string playerAspect = "internal";        // its aspect ratio mode: none, internal or external (p. 1533)
		std::vector<VideoOutput> outputs;             // additional outputs on displays (#1874)
	};

	bool operator==(const VideoSettings& a, const VideoSettings& b);
	inline bool operator!=(const VideoSettings& a, const VideoSettings& b)
	{
		return !(a == b);
	}
	Json toJson(const VideoSettings& settings);
	// Throws std::invalid_argument on values the settings don't allow.
	VideoSettings videoSettingsFromJson(const Json& json);
	Json videoSettingsSchema();

	// video.get and video.set: the settings above as engine commands with schemas, so MCP and Lua reach them too.
	// They run on the command thread and keep the settings in the user settings store.
	void registerVideoSettingCommands(Engine& engine, settings::Store& store);
}
