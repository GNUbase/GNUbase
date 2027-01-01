// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/file.h"

#include <memory>
#include <string>

// AAC files (#1872): AAC in M4A and MP4 containers, and raw ADTS streams (.aac). AudioFileReader::open picks this
// reader by content.
namespace gnubase::engine::detail
{
	// Whether the file looks like one: a file type box ("ftyp") at its start, or an ADTS frame, after an ID3v2 tag if
	// there is one. Leaves the file at its start.
	bool looksLikeAac(std::FILE* file);

	// Reads the file's tables and decodes its first block. Throws AudioFileError.
	std::unique_ptr<AudioFileReader> openAacReader(File file, const std::string& path);
}
