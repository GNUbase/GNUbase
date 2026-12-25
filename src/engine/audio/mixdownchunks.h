// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audiofile/audiofile.h"
#include "engine/time/tempomap.h"
#include "engine/time/timecode.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace gnubase::engine
{
	// What a mixdown's iXML chunk says (reference manual pp. 1483-1484): the metadata of the iXML specification
	// (version 3), with the tempo and the time signature in its ASWG object.
	struct IxmlInfo
	{
		std::string project;
		std::string author;
		std::string track; // what was exported
		time::FrameRate frameRate = time::g_fps25;
		uint64_t timeReference = 0; // the file's start, in samples of the file since midnight
		double sampleRate = 48000.0;
		int bits = 24;
		bool dualMono = false;             // stereo files' channels are L-MIX and R-MIX instead of LEFT and RIGHT
		std::vector<std::string> speakers; // of the file's channels, by speakerName
		std::optional<double> tempo;       // in BPM, where the file starts
		std::string signature;             // there too, such as 4/4
	};

	std::string ixmlDocument(const IxmlInfo& info);

	// A part of the project's timeline, in project samples, and where the file plays it.
	struct FileSegment
	{
		time::Samples start = 0;
		time::Samples end = 0;
		time::Samples at = 0; // from the file's start
	};

	// A project's marker, in project samples, as the file has it wherever a segment plays it: a position marker inside
	// the segment, and the part of a cycle marker (length > 0) that is in it. ratio converts to the file's sample rate.
	void addFileMarkers(std::vector<FileMarker>& markers, const FileMarker& marker,
		const std::vector<FileSegment>& segments, double ratio);
}
