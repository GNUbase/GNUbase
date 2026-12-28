// SPDX-License-Identifier: GPL-3.0-or-later
// The container's parts lie in the file in this order, each in sectors of its own: the header, the directory, the mini
// FAT, the mini stream with the streams shorter than 4096 bytes, the longer streams, the FAT and the DIFAT. All sizes
// are known beforehand, so the file is written from its start to its end.
#include "engine/aaf/cfbwriter.h"

#include "engine/aaf/cfb.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <functional>
#include <system_error>
#include <utility>

namespace gnubase::engine::aaf::cfb
{
	namespace
	{
		namespace fs = std::filesystem;

		constexpr uint32_t g_free = 0xffffffff; // the tables' entries for sectors that aren't part of a chain
		constexpr uint32_t g_endOfChain = 0xfffffffe;
		constexpr uint32_t g_fatSector = 0xfffffffd;
		constexpr uint32_t g_difatSector = 0xfffffffc;
		constexpr size_t g_sectorSize = 4096;
		constexpr size_t g_perSector = g_sectorSize / 4; // a table's entries
		constexpr size_t g_miniSize = 64;
		constexpr uint64_t g_miniCutoff = 4096; // shorter streams go into the mini stream
		constexpr size_t g_entrySize = 128;     // of the directory
		constexpr size_t g_headerDifat = 109;   // the FAT sectors that the header itself lists
		// The sector with the bytes that Windows locks in files of 2 GiB and more holds no data.
		constexpr size_t g_rangeLock = (size_t{0x7fffff00} / g_sectorSize) - 1;

		void put(std::vector<uint8_t>& bytes, size_t at, uint64_t value, size_t size)
		{
			for (size_t i = 0; i < size; ++i)
				bytes[at + i] = static_cast<uint8_t>(value >> (8 * i));
		}

		std::vector<uint8_t> tableBytes(const std::vector<uint32_t>& table)
		{
			std::vector<uint8_t> bytes(table.size() * 4);
			for (size_t i = 0; i < table.size(); ++i)
				put(bytes, i * 4, table[i], 4);
			return bytes;
		}

		// The order of a storage's entries: by the length of the name, then by its capital letters.
		bool before(const std::string& a, const std::string& b)
		{
			if (a.size() != b.size())
				return a.size() < b.size();
			return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(),
				[](unsigned char x, unsigned char y) { return std::toupper(x) < std::toupper(y); });
		}

		// The directory: an entry for each of entries, whose streams start at starts and have sizes. The entries of a
		// storage are a red-black tree, here one that is as flat as possible.
		std::vector<uint8_t> directoryOf(
			const std::vector<Entry>& entries, const std::vector<uint32_t>& starts, const std::vector<uint64_t>& sizes)
		{
			const size_t used = entries.size() * g_entrySize;
			std::vector<uint8_t> directory(((used + g_sectorSize - 1) / g_sectorSize) * g_sectorSize);
			for (size_t at = 0; at < directory.size(); at += g_entrySize)
				for (const size_t link : {size_t{0x44}, size_t{0x48}, size_t{0x4c}}) // left, right, child
					put(directory, at + link, g_free, 4);
			for (size_t i = 0; i < entries.size(); ++i)
			{
				const Entry& entry = entries[i];
				const size_t at = i * g_entrySize;
				if (entry.name.empty() || entry.name.size() > 31)
					throw Error("a storage's name has 1 to 31 characters: " + entry.name);
				for (size_t c = 0; c < entry.name.size(); ++c)
					directory[at + (c * 2)] = static_cast<uint8_t>(entry.name[c]);
				put(directory, at + 0x40, (entry.name.size() + 1) * 2, 2);
				directory[at + 0x42] = entry.storage ? uint8_t{1} : uint8_t{2};
				directory[at + 0x43] = 1; // black
				std::copy(
					entry.clsid.begin(), entry.clsid.end(), directory.begin() + static_cast<std::ptrdiff_t>(at + 0x50));
				put(directory, at + 0x74, starts[i], 4);
				put(directory, at + 0x78, sizes[i], 8);
			}
			directory[0x42] = 5; // the root
			for (size_t i = 0; i < entries.size(); ++i)
			{
				std::vector<size_t> children = entries[i].children;
				std::sort(children.begin(), children.end(),
					[&entries](size_t a, size_t b) { return before(entries[a].name, entries[b].name); });
				// The entries in the tree's last level are red unless they fill it: every path is as long in black
				// ones.
				size_t levels = 0;
				while ((size_t{1} << levels) <= children.size())
					++levels;
				const bool full = children.size() + 1 == size_t{1} << levels;
				const std::function<uint32_t(size_t, size_t, size_t)> tree = [&](size_t from, size_t to, size_t level)
				{
					if (from == to)
						return g_free;
					const size_t middle = from + ((to - from) / 2);
					const size_t at = children[middle] * g_entrySize;
					if (level == levels && !full)
						directory[at + 0x43] = 0;
					put(directory, at + 0x44, tree(from, middle, level + 1), 4);
					put(directory, at + 0x48, tree(middle + 1, to, level + 1), 4);
					return static_cast<uint32_t>(children[middle]);
				};
				put(directory, (i * g_entrySize) + 0x4c, tree(0, children.size(), 1), 4);
			}
			return directory;
		}

		// The file, written sector by sector.
		class Sectors
		{
		public:
			explicit Sectors(const fs::path& path) : m_out(path, std::ios::binary | std::ios::trunc) {}

			// Whole sectors, but for the end of a chain: finish() fills up its last one.
			void write(const uint8_t* bytes, size_t size)
			{
				while (size > 0)
				{
					if (m_within == 0 && m_sector == g_rangeLock + 1) // the header is the sector before the first
						padding(g_sectorSize);
					const size_t part = std::min(size, g_sectorSize - m_within);
					m_out.write(reinterpret_cast<const char*>(bytes), static_cast<std::streamsize>(part));
					advance(part);
					bytes += part;
					size -= part;
				}
			}
			void finish()
			{
				if (m_within > 0)
					padding(g_sectorSize - m_within);
			}
			void section(const std::vector<uint8_t>& bytes)
			{
				write(bytes.data(), bytes.size());
				finish();
			}
			bool close()
			{
				m_out.close();
				return static_cast<bool>(m_out);
			}
			bool good() const { return static_cast<bool>(m_out); }

		private:
			void padding(size_t size)
			{
				static const std::array<char, g_sectorSize> zeros{};
				m_out.write(zeros.data(), static_cast<std::streamsize>(size));
				advance(size);
			}
			void advance(size_t size)
			{
				m_within += size;
				if (m_within == g_sectorSize)
				{
					m_within = 0;
					++m_sector;
				}
			}

			std::ofstream m_out;
			size_t m_sector = 0;
			size_t m_within = 0; // the bytes of the sector written so far
		};

		void copyFile(Sectors& out, const fs::path& file, uint64_t size)
		{
			std::ifstream in(file, std::ios::binary);
			std::vector<char> buffer(size_t{1} << 20);
			uint64_t copied = 0;
			while (in && copied < size)
			{
				in.read(buffer.data(), static_cast<std::streamsize>(std::min<uint64_t>(buffer.size(), size - copied)));
				out.write(reinterpret_cast<const uint8_t*>(buffer.data()), static_cast<size_t>(in.gcount()));
				copied += static_cast<uint64_t>(in.gcount());
			}
			if (copied < size)
				throw Error("can't read " + file.u8string());
			out.finish();
		}

	}

	void write(const fs::path& path, const std::array<uint8_t, 16>& kind, const std::vector<Entry>& entries)
	{
		std::vector<uint64_t> sizes(entries.size());
		for (size_t i = 0; i < entries.size(); ++i)
		{
			std::error_code error;
			sizes[i] = entries[i].file.empty() ? entries[i].bytes.size() : fs::file_size(entries[i].file, error);
			if (error)
				throw Error("can't read " + entries[i].file.u8string() + ": " + error.message());
		}

		std::vector<uint32_t> starts(entries.size(), g_endOfChain);
		std::vector<uint32_t> miniFat;
		std::vector<uint8_t> miniStream;
		for (size_t i = 0; i < entries.size(); ++i)
		{
			if (entries[i].storage)
			{
				starts[i] = 0;
				continue;
			}
			if (sizes[i] == 0 || sizes[i] >= g_miniCutoff)
				continue;
			std::vector<uint8_t> bytes = entries[i].bytes;
			if (!entries[i].file.empty())
			{
				bytes.resize(static_cast<size_t>(sizes[i]));
				std::ifstream in(entries[i].file, std::ios::binary);
				if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
					throw Error("can't read " + entries[i].file.u8string());
			}
			starts[i] = static_cast<uint32_t>(miniFat.size());
			for (size_t left = (bytes.size() + g_miniSize - 1) / g_miniSize; left > 0; --left)
				miniFat.push_back(left > 1 ? static_cast<uint32_t>(miniFat.size() + 1) : g_endOfChain);
			miniStream.insert(miniStream.end(), bytes.begin(), bytes.end());
			miniStream.resize(miniFat.size() * g_miniSize);
		}
		miniFat.resize((miniFat.size() + g_perSector - 1) / g_perSector * g_perSector, g_free);

		std::vector<uint32_t> fat;
		const auto sector = [&fat](uint32_t entry)
		{
			if (fat.size() == g_rangeLock)
				fat.push_back(g_endOfChain);
			fat.push_back(entry);
			return static_cast<uint32_t>(fat.size() - 1);
		};
		const auto chain = [&fat, &sector](uint64_t size)
		{
			uint32_t first = g_endOfChain;
			uint32_t last = g_endOfChain;
			for (uint64_t left = (size + g_sectorSize - 1) / g_sectorSize; left > 0; --left)
			{
				const uint32_t next = sector(g_endOfChain);
				(last == g_endOfChain ? first : fat[last]) = next;
				last = next;
			}
			return first;
		};
		const size_t directorySectors = ((entries.size() * g_entrySize) + g_sectorSize - 1) / g_sectorSize;
		const uint32_t directoryStart = chain(uint64_t{directorySectors} * g_sectorSize);
		const uint32_t miniFatStart = chain(miniFat.size() * 4);
		starts[0] = chain(miniStream.size());
		sizes[0] = miniStream.size();
		for (size_t i = 1; i < entries.size(); ++i)
			if (!entries[i].storage && sizes[i] >= g_miniCutoff)
				starts[i] = chain(sizes[i]);
		// The FAT also covers its own sectors, those of the DIFAT and the one of the range lock.
		size_t fatSectors = 0;
		size_t difatSectors = 0;
		do
		{
			++fatSectors;
			difatSectors =
				fatSectors > g_headerDifat ? (fatSectors - g_headerDifat + g_perSector - 2) / (g_perSector - 1) : 0;
		} while (fat.size() + fatSectors + difatSectors + 1 > fatSectors * g_perSector);
		std::vector<uint32_t> fatIds(fatSectors);
		for (uint32_t& id : fatIds)
			id = sector(g_fatSector);
		std::vector<uint32_t> difatIds(difatSectors);
		for (uint32_t& id : difatIds)
			id = sector(g_difatSector);
		fat.resize(fatSectors * g_perSector, g_free);
		// Each DIFAT sector lists FAT sectors and ends with the next DIFAT sector.
		std::vector<uint32_t> difat;
		for (size_t i = 0; i < difatSectors; ++i)
		{
			for (size_t each = 0; each + 1 < g_perSector; ++each)
			{
				const size_t index = g_headerDifat + (i * (g_perSector - 1)) + each;
				difat.push_back(index < fatIds.size() ? fatIds[index] : g_free);
			}
			difat.push_back(i + 1 < difatSectors ? difatIds[i + 1] : g_endOfChain);
		}

		std::vector<uint8_t> header(g_sectorSize);
		const std::array<uint8_t, 8> signature{0xd0, 0xcf, 0x11, 0xe0, 0xa1, 0xb1, 0x1a, 0xe1};
		std::copy(signature.begin(), signature.end(), header.begin());
		std::copy(kind.begin(), kind.end(), header.begin() + 8);
		put(header, 0x18, 0x3e, 2);   // minor version
		put(header, 0x1a, 4, 2);      // major version: 4096-byte sectors
		put(header, 0x1c, 0xfffe, 2); // little-endian
		put(header, 0x1e, 12, 2);     // the sector size's and the mini sector size's power of two
		put(header, 0x20, 6, 2);
		put(header, 0x28, directorySectors, 4);
		put(header, 0x2c, fatSectors, 4);
		put(header, 0x30, directoryStart, 4);
		put(header, 0x38, g_miniCutoff, 4);
		put(header, 0x3c, miniFatStart, 4);
		put(header, 0x40, miniFat.size() / g_perSector, 4);
		put(header, 0x44, difatIds.empty() ? g_endOfChain : difatIds.front(), 4);
		put(header, 0x48, difatSectors, 4);
		for (size_t i = 0; i < g_headerDifat; ++i)
			put(header, 0x4c + (4 * i), i < fatIds.size() ? fatIds[i] : g_free, 4);

		Sectors out(path);
		if (!out.good())
			throw Error("can't write " + path.u8string());
		try
		{
			out.section(header);
			out.section(directoryOf(entries, starts, sizes));
			out.section(tableBytes(miniFat));
			out.section(miniStream);
			for (size_t i = 1; i < entries.size(); ++i)
			{
				if (entries[i].storage || sizes[i] < g_miniCutoff)
					continue;
				if (entries[i].file.empty())
					out.section(entries[i].bytes);
				else
					copyFile(out, entries[i].file, sizes[i]);
			}
			out.section(tableBytes(fat));
			out.section(tableBytes(difat));
			if (!out.close())
				throw Error("can't write " + path.u8string());
		}
		catch (...)
		{
			out.close();
			std::error_code ignored;
			fs::remove(path, ignored);
			throw;
		}
	}
}
