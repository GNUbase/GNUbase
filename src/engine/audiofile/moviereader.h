// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/file.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// The audio of video files (#479, reference manual p. 363) that isn't AAC: PCM and MP3, which an AVI, MOV or MP4 file
// keeps in pieces between its pictures. aacreader.h finds the pieces of MOV and MP4 files, this reads those of AVI
// files.
namespace gnubase::engine::detail
{
	// A length in the units of the file: ticks of the media's time scale (an edit list's start), frames (a
	// tag's), or, with a scale of 0, output frames.
	struct Span
	{
		uint64_t ticks = 0;
		uint32_t scale = 0; // ticks per second; 0 for output frames
		bool known = false;
	};

	// The span in frames at the sample rate, at most limit.
	int64_t framesOf(const Span& span, double sampleRate, int64_t limit);

	// Bytes of the audio next to each other in the file.
	struct Piece
	{
		uint64_t offset = 0;
		uint64_t size = 0;
	};

	struct MovieAudio
	{
		bool mp3 = false; // else PCM, which the fields up to channelMask describe
		double sampleRate = 0.0;
		int channels = 0;
		int bits = 0;
		bool floating = false;
		bool bigEndian = false;
		bool isUnsigned = false; // 8 bits only
		uint32_t channelMask = 0;
		std::vector<Piece> pieces;
		Span skip;   // before the audio starts (an edit list's or a gapless tag's); none if unknown
		Span length; // of the audio; all if unknown
	};

	// Throws AudioFileError.
	std::unique_ptr<AudioFileReader> openMovieAudio(File file, const std::string& path, const MovieAudio& audio);

	// Reads the first audio stream of an AVI file. Throws AudioFileError.
	std::unique_ptr<AudioFileReader> openAviReader(File file, const std::string& path);
}
