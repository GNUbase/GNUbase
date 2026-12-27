// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <filesystem>
#include <stdexcept>

#include "engine/omf/omf.h"

// AAF files (Advanced Authoring Format, reference manual pp. 1543-1546) as far as an import of audio events needs
// them: read() fills the exchange file model (src/engine/omf/omf.h: tracks, clips, fades, gains, transitions, start
// timecode, media) that the import commands work on. An AAF file is a Compound File Binary container of storages,
// one per object, each with a "properties" stream whose index names the properties by their ids; references between
// objects are names of child storages, collections index streams that name their elements. Only the command thread
// reads files. docs/features/aaf.md has the details.
namespace gnubase::engine::aaf
{
	struct Error : std::runtime_error
	{
		using std::runtime_error::runtime_error;
	};

	// Throws Error for files that aren't AAF files or are damaged.
	omf::File read(const std::filesystem::path& path);
	// Writes the media's embedded file, an essence stream of the AAF file at path, to target. Throws Error.
	void copyMedia(const std::filesystem::path& path, const omf::Media& media, const std::filesystem::path& target);
}
