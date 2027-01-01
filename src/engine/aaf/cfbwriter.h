// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// Writes a Compound File Binary container (MS-CFB), the structured storage that AAF files come in, for the AAF export
// (src/engine/aaf/aafwriter.h). cfb.h reads them. docs/features/aaf.md has the details.
namespace gnubase::engine::aaf::cfb
{
	// A storage or a stream to write.
	struct Entry
	{
		std::string name; // ASCII, at most 31 characters
		bool storage = false;
		std::array<uint8_t, 16> clsid{}; // a storage's class
		std::vector<size_t> children;    // a storage's entries, by index
		std::vector<uint8_t> bytes;      // a stream's
		std::filesystem::path file;      // a stream that is a whole file instead: write() copies it in pieces
	};

	// Writes the container with 4096-byte sectors, which files of 2 GiB and more need. entries.front() is the root
	// storage, kind the CLSID in the container's header, which says what kind of file it is. Throws Error (cfb.h) when
	// a file can't be read or written; the partly written container is removed.
	void write(
		const std::filesystem::path& path, const std::array<uint8_t, 16>& kind, const std::vector<Entry>& entries);
}
