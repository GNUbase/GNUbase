// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// The preset files of FST plugins, which are also their state in projects: .fxp files with one program, as the
// plugin's own data (a chunk) or its parameter values, and .fxb files with a bank, all programs, as a chunk. Numbers
// are big-endian.
namespace gnubase::pluginhost::fst
{
	struct PresetFile
	{
		int32_t pluginId = 0;
		int32_t pluginVersion = 0;
		bool bank = false;     // chunk holds the whole bank
		int32_t count = 0;     // the plugin's parameters, or a bank's programs
		int32_t program = -1;  // a bank's selected program, -1 if the file doesn't say
		std::string name;      // the program's, at most 27 bytes are kept; a bank has none
		bool hasChunk = false; // chunk is the state; otherwise values are
		std::vector<uint8_t> chunk;
		std::vector<float> values; // one per parameter
	};

	std::vector<uint8_t> writePresetFile(const PresetFile& preset);
	// Nothing for data that is no preset file, is cut off or holds a bank of parameter values.
	std::optional<PresetFile> readPresetFile(const uint8_t* data, size_t size);
}
