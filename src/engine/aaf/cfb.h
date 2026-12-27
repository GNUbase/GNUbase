// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

// A reader of a Compound File Binary container (MS-CFB), the structured storage that AAF files come in. Only the
// command thread reads files. Streams are read sector by sector, so embedded media are copied in pieces and never
// held in memory as a whole. docs/features/aaf.md has the details.
namespace gnubase::engine::aaf::cfb
{
	struct Error : std::runtime_error
	{
		using std::runtime_error::runtime_error;
	};

	// Whether the file starts with the container's g_signature, so a file that isn't one at all can be told apart
	// from a damaged one.
	bool hasSignature(const std::filesystem::path& path);

	// A storage or a stream of the container: one directory entry of it.
	struct Node
	{
		std::u16string name;
		uint8_t type = 0; // 1 storage, 2 stream, 5 the root
		std::array<uint8_t, 16> clsid{};
		uint32_t start = 0; // the first sector of the stream; of the mini stream for the root
		uint64_t size = 0;  // the stream's size in bytes
		int32_t left = -1;  // the sibling and child directory entries, -1 for none
		int32_t right = -1;
		int32_t child = -1;
	};

	class File
	{
	public:
		// Throws Error for files that aren't Compound File Binary containers or are damaged.
		explicit File(const std::filesystem::path& path);

		const Node& root() const { return m_nodes.front(); }
		// The child of a storage by name, or nullptr.
		const Node* child(const Node& storage, const std::u16string& name) const;

		// Reads the whole stream of a node into out. Throws Error.
		void readStream(const Node& node, std::vector<uint8_t>& out) const;
		// Passes the bytes of the stream from offset, at most size of them, to sink in pieces. Throws Error.
		void readStream(const Node& node, uint64_t offset, uint64_t size,
			const std::function<void(const uint8_t*, size_t)>& sink) const;

	private:
		// The units of a chain in a table (the FAT's sectors or the mini FAT's mini sectors), from its first, up to
		// the limit. A chain longer than the table loops. Throws Error.
		static std::vector<uint32_t> chain(uint32_t start, const std::vector<uint32_t>& table, uint64_t limit);
		void readSector(uint32_t id, uint8_t* out) const; // throws Error
		void readFat();                                   // throws Error
		void readMiniFat();                               // throws Error
		void readDirectory();                             // throws Error

		mutable std::ifstream m_file;
		std::array<uint8_t, 512> m_header{};
		uint32_t m_sectorSize = 512;
		uint32_t m_miniSize = 64;
		uint32_t m_miniCutoff = 4096;
		uint64_t m_sectorCount = 0; // the sectors the file has, so every sector id can be checked against it
		uint64_t m_miniCount = 0;   // the mini sectors the mini stream has
		std::vector<uint32_t> m_fat;
		std::vector<uint32_t> m_miniFat;
		std::vector<uint32_t> m_miniChain; // the root's chain of whole sectors, which holds the mini stream
		std::vector<Node> m_nodes;
	};
}
