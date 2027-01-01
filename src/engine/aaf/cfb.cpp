// SPDX-License-Identifier: GPL-3.0-or-later
// The Compound File Binary container (MS-CFB) of AAF files: the header, its FAT and DIFAT, the directory and the
// mini FAT, read from the file sector by sector. Written from the format's public description (MS-CFB) and checked
// against files the tests write.
#include "engine/aaf/cfb.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <utility>

namespace gnubase::engine::aaf::cfb
{
	bool hasSignature(const std::filesystem::path& path)
	{
		std::ifstream in(path, std::ios::binary);
		std::array<uint8_t, 8> read{};
		in.read(reinterpret_cast<char*>(read.data()), static_cast<std::streamsize>(read.size()));
		static const std::array<uint8_t, 8> container{0xd0, 0xcf, 0x11, 0xe0, 0xa1, 0xb1, 0x1a, 0xe1};
		return in && read == container;
	}

	namespace
	{
		constexpr uint8_t g_signature[8] = {0xd0, 0xcf, 0x11, 0xe0, 0xa1, 0xb1, 0x1a, 0xe1};
		constexpr uint32_t g_freeSector = 0xffffffff; // the table entries that end a chain or mark a kind of sector
		constexpr uint32_t g_endOfChain = 0xfffffffe;
		constexpr uint32_t g_fatSector = 0xfffffffd;
		constexpr uint32_t g_difatSector = 0xfffffffc;
		constexpr size_t g_headerSize = 512;
		constexpr size_t g_nodeSize = 128; // a directory entry
		constexpr int32_t g_noEntry = -1;  // a directory entry's link to no entry: 0xffffffff in the file

		uint16_t u16(const uint8_t* at)
		{
			return static_cast<uint16_t>(at[0] | (at[1] << 8));
		}

		uint32_t u32(const uint8_t* at)
		{
			return static_cast<uint32_t>(at[0]) | (static_cast<uint32_t>(at[1]) << 8) |
				(static_cast<uint32_t>(at[2]) << 16) | (static_cast<uint32_t>(at[3]) << 24);
		}

		uint64_t u64(const uint8_t* at)
		{
			return static_cast<uint64_t>(u32(at)) | (static_cast<uint64_t>(u32(at + 4)) << 32);
		}
	}

	File::File(const std::filesystem::path& path)
	{
		m_file.open(path, std::ios::binary);
		if (!m_file)
			throw Error("can't open " + path.u8string());
		m_file.seekg(0, std::ios::end);
		const uint64_t fileSize = static_cast<uint64_t>(m_file.tellg());
		m_file.seekg(0, std::ios::beg);
		if (fileSize < g_headerSize)
			throw Error(path.u8string() + " is too small to be a structured storage file");
		m_file.read(reinterpret_cast<char*>(m_header.data()), g_headerSize);
		if (!m_file || std::memcmp(m_header.data(), g_signature, sizeof(g_signature)) != 0)
			throw Error(path.u8string() + " is not a Compound File Binary file: no signature");
		m_sectorSize = uint32_t{1} << u16(m_header.data() + 0x1e);
		m_miniSize = uint32_t{1} << u16(m_header.data() + 0x20);
		if ((m_sectorSize != 512 && m_sectorSize != 4096) || m_miniSize != 64)
			throw Error("unsupported sector size in " + path.u8string());
		m_miniCutoff = u32(m_header.data() + 0x38);
		if (m_miniCutoff == 0)
			m_miniCutoff = 4096;
		m_sectorCount = (fileSize - g_headerSize + m_sectorSize - 1) / m_sectorSize;
		readFat();
		readMiniFat();
		readDirectory();
		if (m_nodes.empty() || m_nodes.front().type != 5)
			throw Error(path.u8string() + " has no root storage");
		m_miniCount = m_nodes.front().size / m_miniSize;
		// The mini stream's chain of whole sectors, kept once: every small stream reads through it.
		if (m_miniCount > 0)
			m_miniChain = chain(m_nodes.front().start, m_fat, m_sectorCount);
	}

	void File::readSector(uint32_t id, uint8_t* out) const
	{
		if (id >= m_sectorCount)
			throw Error("a sector id beyond the file's end");
		m_file.seekg(static_cast<std::streamoff>((static_cast<uint64_t>(id) + 1) * m_sectorSize), std::ios::beg);
		m_file.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(m_sectorSize));
		if (!m_file)
			throw Error("can't read sector " + std::to_string(id));
	}

	std::vector<uint32_t> File::chain(uint32_t start, const std::vector<uint32_t>& table, uint64_t limit)
	{
		std::vector<uint32_t> sectors;
		uint32_t id = start;
		while (id != g_endOfChain && id != g_freeSector)
		{
			if (id >= limit || id >= table.size())
				throw Error("a chain leads beyond the file's end");
			// A chain can't be longer than the table it runs in: one step more and it loops.
			if (sectors.size() >= table.size())
				throw Error("a chain loops");
			sectors.push_back(id);
			id = table[id];
		}
		return sectors;
	}

	void File::readFat()
	{
		const uint32_t fatSectors = u32(m_header.data() + 0x2c);
		const uint32_t firstDifat = u32(m_header.data() + 0x44);
		const uint32_t difatSectors = u32(m_header.data() + 0x48);
		if (fatSectors > (1u << 20) || difatSectors > (1u << 20))
			throw Error("implausible table sizes in the header");

		// The DIFAT: 109 entries in the header, then chains of DIFAT sectors.
		std::vector<uint32_t> difat;
		difat.reserve(109 + (static_cast<size_t>(difatSectors) * (m_sectorSize / 4)));
		for (size_t i = 0; i < 109; ++i)
			difat.push_back(u32(m_header.data() + (0x4c + (4 * i))));
		uint32_t next = firstDifat;
		for (uint32_t i = 0; i < difatSectors && next != g_endOfChain && next != g_freeSector; ++i)
		{
			if (next == g_fatSector || next == g_difatSector || next >= m_sectorCount)
				throw Error("the DIFAT chain names an implausible sector");
			std::vector<uint8_t> sector(m_sectorSize);
			readSector(next, sector.data());
			const uint32_t entries = (m_sectorSize / 4) - 1;
			for (uint32_t e = 0; e < entries; ++e)
				difat.push_back(u32(sector.data() + static_cast<size_t>(4 * e)));
			next = u32(sector.data() + static_cast<size_t>(4 * entries));
		}
		m_fat.reserve(static_cast<size_t>(fatSectors) * (m_sectorSize / 4));
		for (const uint32_t id : difat)
		{
			if (id == g_freeSector)
				continue;
			if (id == g_fatSector || id == g_difatSector)
				throw Error("the DIFAT names a sector of its own kind");
			if (id >= m_sectorCount)
				throw Error("the DIFAT names a sector beyond the file's end");
			std::vector<uint8_t> sector(m_sectorSize);
			readSector(id, sector.data());
			for (uint32_t e = 0; e < m_sectorSize / 4; ++e)
				m_fat.push_back(u32(sector.data() + static_cast<size_t>(4 * e)));
		}
	}

	void File::readMiniFat()
	{
		const uint32_t firstMiniFat = u32(m_header.data() + 0x3c);
		if (firstMiniFat == g_endOfChain || firstMiniFat == g_freeSector)
			return;
		for (const uint32_t id : chain(firstMiniFat, m_fat, m_sectorCount))
		{
			std::vector<uint8_t> sector(m_sectorSize);
			readSector(id, sector.data());
			for (uint32_t e = 0; e < m_sectorSize / 4; ++e)
				m_miniFat.push_back(u32(sector.data() + static_cast<size_t>(4 * e)));
		}
	}

	void File::readDirectory()
	{
		const uint32_t firstDirectory = u32(m_header.data() + 0x30);
		if (firstDirectory == g_endOfChain || firstDirectory == g_freeSector)
			throw Error("no directory in the file");
		std::vector<uint8_t> entries;
		for (const uint32_t id : chain(firstDirectory, m_fat, m_sectorCount))
		{
			std::vector<uint8_t> sector(m_sectorSize);
			readSector(id, sector.data());
			entries.insert(entries.end(), sector.begin(), sector.end());
		}
		const size_t count = entries.size() / g_nodeSize;
		m_nodes.resize(count);
		for (size_t i = 0; i < count; ++i)
		{
			const uint8_t* at = entries.data() + (i * static_cast<size_t>(g_nodeSize));
			Node& node = m_nodes[i];
			const uint16_t nameLength = u16(at + 0x40);
			if (nameLength > 64 || (nameLength % 2) != 0)
				throw Error("a directory entry with an implausible name length");
			node.name.assign(reinterpret_cast<const char16_t*>(at), nameLength / 2);
			if (!node.name.empty() && node.name.back() == u'\0')
				node.name.pop_back();
			node.type = at[0x42];
			std::copy(at + 0x50, at + 0x60, node.clsid.begin());
			node.left = static_cast<int32_t>(u32(at + 0x44));
			node.right = static_cast<int32_t>(u32(at + 0x48));
			node.child = static_cast<int32_t>(u32(at + 0x4c));
			node.start = u32(at + 0x74);
			node.size = u64(at + 0x78);
			// Every entry's links, an unused entry's too: a link of an entry in use may lead to one, and the walk for
			// a child follows the links of whatever it comes to. A link is "no entry" or an entry of the directory.
			for (const int32_t link : {node.left, node.right, node.child})
			{
				if (link != g_noEntry && (link < 0 || static_cast<size_t>(link) >= count))
					throw Error("a directory entry links beyond the directory");
			}
		}
	}

	const Node* File::child(const Node& storage, const std::u16string& name) const
	{
		// The children of a storage hang off its child entry as a tree; walk it whole, the entries are few. A damaged
		// tree can't lead out of the directory: readDirectory refuses a file with a link that does, in entries that are
		// in use and in unused ones, and a link that is no entry of the directory is skipped here once more, as the
		// storage may be a node the caller made. The entries the walk has seen are remembered, so links that form a
		// ring end it.
		std::vector<int32_t> todo{storage.child};
		std::vector<char> seen(m_nodes.size(), 0);
		while (!todo.empty())
		{
			const int32_t index = todo.back();
			todo.pop_back();
			if (index < 0 || static_cast<size_t>(index) >= m_nodes.size() || seen[static_cast<size_t>(index)] != 0)
				continue;
			seen[static_cast<size_t>(index)] = 1;
			const Node& node = m_nodes[static_cast<size_t>(index)];
			if (node.name == name && (node.type == 1 || node.type == 2))
				return &node;
			todo.push_back(node.left);
			todo.push_back(node.right);
		}
		return nullptr;
	}

	void File::readStream(const Node& node, std::vector<uint8_t>& out) const
	{
		readStream(
			node, 0, node.size, [&out](const uint8_t* data, size_t size) { out.insert(out.end(), data, data + size); });
	}

	void File::readStream(
		const Node& node, uint64_t offset, uint64_t size, const std::function<void(const uint8_t*, size_t)>& sink) const
	{
		if (node.type != 2 && node.type != 5)
			throw Error("not a stream");
		// A stream smaller than the cutoff lives in the mini stream, which the root's chain holds in whole sectors;
		// its own chain then runs through the mini FAT, in units of mini sectors.
		const bool mini = node.type != 5 && node.size < m_miniCutoff;
		const uint32_t unitSize = mini ? m_miniSize : m_sectorSize;
		const std::vector<uint32_t> units =
			mini ? chain(node.start, m_miniFat, m_miniCount) : chain(node.start, m_fat, m_sectorCount);
		// The mini stream's units are mini sectors inside the root's chain of whole sectors, which the open kept.
		const std::vector<uint32_t>& container = mini ? m_miniChain : units;
		const uint32_t perSector = m_sectorSize / unitSize;

		std::vector<uint8_t> sector(m_sectorSize);
		uint32_t lastSector = std::numeric_limits<uint32_t>::max();
		uint64_t done = 0;
		const uint64_t unitCount = (std::min(node.size, offset + size) + unitSize - 1) / unitSize;
		for (uint64_t unit = offset / unitSize; unit < unitCount && done < size; ++unit)
		{
			if (unit >= units.size())
				break; // the chain is shorter than the size says
			uint32_t sectorId = 0;
			uint32_t within = 0;
			if (mini)
			{
				const uint32_t miniId = units[static_cast<size_t>(unit)];
				if (miniId / perSector >= container.size())
					throw Error("a mini sector beyond the mini stream");
				sectorId = container[miniId / perSector];
				within = (miniId % perSector) * unitSize;
			}
			else
			{
				sectorId = units[static_cast<size_t>(unit)];
			}
			if (sectorId != lastSector)
			{
				readSector(sectorId, sector.data());
				lastSector = sectorId;
			}
			const uint64_t from = unit * unitSize;
			const uint64_t skip = from < offset ? std::min(offset - from, uint64_t{unitSize}) : 0;
			const size_t give = static_cast<size_t>(std::min(uint64_t{unitSize} - skip, size - done));
			if (give > 0)
				sink(sector.data() + within + skip, give);
			done += give;
		}
	}
}
