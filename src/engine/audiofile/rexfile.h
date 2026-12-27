// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audiofile/audiofile.h"
#include "engine/time/tempomap.h"

#include <memory>
#include <string>
#include <vector>

// REX and REX2 loops (.rex, .rcy, .rx2; #479, reference manual pp. 363-364): a loop cut into slices, each with its
// place in the bar, so that it plays at any tempo. Decoded by VelociLoops.
namespace gnubase::engine
{
	struct RexSlice
	{
		time::Ticks position = 0; // from the loop's start
		time::Samples offset = 0; // its first frame in RexLoop::samples
		time::Samples frames = 0; // with the tail that fills the gap at slower tempos, if the file asks for one
		bool muted = false;
	};

	struct RexLoop
	{
		double sampleRate = 44100.0;
		int channels = 1;
		double tempo = 0.0; // its own playback tempo in BPM, 0 when the file doesn't say
		time::Ticks length = 0;
		std::vector<RexSlice> slices;
		std::vector<float> samples; // the slices one after another, interleaved
	};

	// Whether the file is a REX2 file by its content, or an older one by its name: those are AIFF files with the slices
	// in a chunk that other readers skip. False for a file that can't be read.
	bool isRexFile(const std::string& path);

	// Throws AudioFileError.
	RexLoop readRexFile(const std::string& path);

	// An AudioFileReader over a loop's decoded slices in memory, as the previewer plays them: the file the import
	// writes for the loop, without writing it. The loop must outlive the reader.
	std::unique_ptr<AudioFileReader> rexLoopReader(std::shared_ptr<const RexLoop> loop);
}
