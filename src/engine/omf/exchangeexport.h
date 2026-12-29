// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "engine/time/timecode.h"

// What an export writes into an exchange file: omfFile.export (#202) and aafFile.export (#201) collect the same from
// the project and differ in the file they make of it. All times count in the project's sample frames from the file's
// start unless a comment says otherwise. docs/features/omf.md has the details.
namespace gnubase::engine::omf
{
	struct Export
	{
		// A media file, or the WAV file written for the stretch of one that a clip plays.
		struct Media
		{
			std::string name;
			double sampleRate = 48000.0;
			int64_t length = 0;          // in its own sample frames
			bool aiff = false;           // else a WAV file
			std::vector<uint8_t> header; // the WAV or AIFF file up to its samples
			std::filesystem::path file;
			bool embedded = false; // goes into the exchange file, which otherwise refers to it
		};
		// What clips refer to: a pool clip, playing all of a media file.
		struct Source
		{
			std::string name;
			size_t media = 0;
		};
		struct Fade
		{
			int64_t length = 0;
			bool power = false; // a fade of the power, else of the amplitude
		};
		struct Clip
		{
			size_t source = 0;
			int64_t position = 0;
			int64_t length = 0;
			int64_t offset = 0;    // into the source
			int64_t overlap = 0;   // with the clip before, which crossfades into this one; the fades there are its
			bool dissolve = false; // the crossfade is a linear one over all of the overlap
			Fade fadeIn;
			Fade fadeOut;
			// The amplitudes it plays with, in straight lines between points at parts of the clip (0 to 1): a single
			// one for a constant volume, none for 0 dB.
			std::vector<std::pair<double, double>> gain;
		};
		struct Track
		{
			std::string name;
			std::vector<Clip> clips;
			int64_t length = 0;
		};

		std::string name;
		double sampleRate = 48000.0;
		time::FrameRate frameRate;
		int64_t startFrame = 0; // the timecode of the file's start
		int64_t frames = 0;     // the longest track in frames of frameRate
		std::vector<Media> media;
		std::vector<Source> sources;
		std::vector<Track> tracks;
	};
}
