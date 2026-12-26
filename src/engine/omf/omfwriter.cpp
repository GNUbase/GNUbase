// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/omf/omfwriter.h"

#include "engine/omf/omf.h"

#include <fstream>
#include <limits>
#include <numeric>
#include <system_error>
#include <utility>

namespace gnubase::engine::omf
{
	namespace
	{
		namespace fs = std::filesystem;

		constexpr size_t g_blockSize = 1024; // the table of contents' blocks: in KiB in the label
		constexpr uint32_t g_firstObject = 1000;
		constexpr uint32_t g_firstName = 64;
		constexpr uint32_t g_listOffset = 5000; // reference list objects: their object's number plus this
		// Bento's own objects, as in omf.cpp: the string type, the properties that name types and properties, and the
		// property and type of an object's list of references.
		constexpr uint32_t g_string = 21;
		constexpr uint32_t g_typeName = 23;
		constexpr uint32_t g_propertyName = 24;
		constexpr uint32_t g_references = 31;
		constexpr uint32_t g_referenceData = 32;

		void append(std::vector<uint8_t>& to, const std::vector<uint8_t>& bytes)
		{
			to.insert(to.end(), bytes.begin(), bytes.end());
		}
	}

	uint32_t Writer::add(const char* type)
	{
		const auto id = static_cast<uint32_t>(g_firstObject + m_objects.size());
		m_objects.emplace_back();
		set(id, m_firstVersion ? "OMFI:ObjID" : "OMFI:OOBJ:ObjClass", "omfi:ClassID",
			std::vector<uint8_t>(type, type + 4));
		return id;
	}

	void Writer::set(uint32_t object, std::string name, std::string type, std::vector<uint8_t> bytes)
	{
		m_objects.at(object - g_firstObject).push_back({std::move(name), std::move(type), std::move(bytes), {}});
	}

	void Writer::setFile(uint32_t object, std::string name, std::string type, fs::path file)
	{
		m_objects.at(object - g_firstObject).push_back({std::move(name), std::move(type), {}, std::move(file)});
	}

	std::vector<uint8_t> Writer::number(uint64_t value, size_t size) const
	{
		std::vector<uint8_t> bytes(size);
		for (size_t i = 0; i < size; ++i)
			bytes[m_bigEndian ? size - 1 - i : i] = static_cast<uint8_t>(value >> (8 * i));
		return bytes;
	}

	void Writer::integer(uint32_t object, std::string name, int64_t value, std::string type, size_t size)
	{
		set(object, std::move(name), std::move(type), number(static_cast<uint64_t>(value), size));
	}

	void Writer::text(uint32_t object, std::string name, const std::string& value)
	{
		std::vector<uint8_t> bytes(value.begin(), value.end());
		bytes.push_back(0);
		set(object, std::move(name), "omfi:String", std::move(bytes));
	}

	void Writer::rate(uint32_t object, std::string name, uint32_t numerator, uint32_t denominator, std::string type)
	{
		std::vector<uint8_t> bytes = number(numerator, 4);
		append(bytes, number(denominator, 4));
		set(object, std::move(name), std::move(type), std::move(bytes));
	}

	std::vector<uint8_t> Writer::uidBytes(uint32_t major, uint32_t minor) const
	{
		std::vector<uint8_t> bytes = number(7, 4); // prefix, major, minor
		append(bytes, number(major, 4));
		append(bytes, number(minor, 4));
		return bytes;
	}

	void Writer::uid(uint32_t object, std::string name, uint32_t major, uint32_t minor)
	{
		set(object, std::move(name), "omfi:UID", uidBytes(major, minor));
	}

	void Writer::timeStamp(uint32_t object, std::string name, uint32_t seconds)
	{
		std::vector<uint8_t> bytes = number(seconds, 4);
		bytes.push_back(1); // IsGMT
		set(object, std::move(name), "omfi:TimeStamp", std::move(bytes));
	}

	void Writer::reference(uint32_t object, std::string name, uint32_t target)
	{
		set(object, std::move(name), "omfi:ObjRef", number(key(object, target), 4));
	}

	// The number of references in an array, which has 16 bits.
	std::vector<uint8_t> Writer::count(size_t references) const
	{
		if (references > std::numeric_limits<uint16_t>::max())
			throw Error("the OMF file would have more than 65535 clips on a track or objects in a list");
		return number(references, 2);
	}

	void Writer::references(uint32_t object, std::string name, const std::vector<uint32_t>& targets)
	{
		std::vector<uint8_t> bytes = count(targets.size());
		for (const uint32_t target : targets)
			append(bytes, number(key(object, target), 4));
		set(object, std::move(name), "omfi:ObjRefArray", std::move(bytes));
	}

	void Writer::mobIndex(
		uint32_t object, std::string name, uint32_t major, const std::vector<std::pair<uint32_t, uint32_t>>& targets)
	{
		std::vector<uint8_t> bytes = count(targets.size());
		for (const auto& [minor, target] : targets)
		{
			append(bytes, uidBytes(major, minor));
			append(bytes, number(key(object, target), 4));
		}
		set(object, std::move(name), "omfi:MobIndex", std::move(bytes));
	}

	std::vector<uint32_t> Writer::objects() const
	{
		std::vector<uint32_t> all(m_objects.size());
		std::iota(all.begin(), all.end(), g_firstObject);
		return all;
	}

	// References are keys of their object, here other numbers than the objects'.
	uint32_t Writer::key(uint32_t object, uint32_t target)
	{
		std::map<uint32_t, uint32_t>& keys = m_keys[object];
		return keys.emplace(target, static_cast<uint32_t>(0x70000 + keys.size())).first->second;
	}

	void Writer::save(const fs::path& path) const
	{
		std::ofstream out(path, std::ios::binary | std::ios::trunc);
		if (!out)
			throw Error("can't write " + path.u8string());
		uint64_t dataSize = 0; // the values written so far, all before the table of contents
		std::vector<uint8_t> toc;
		std::map<std::string, uint32_t> names;
		std::vector<std::pair<uint32_t, std::string>> naming; // (property or type name, name) in order
		const auto write = [&](const char* bytes, std::streamsize size)
		{
			out.write(bytes, size);
			dataSize += static_cast<uint64_t>(size);
		};
		const auto nameId = [&](const std::string& name, uint32_t kind)
		{
			const auto [found, added] = names.emplace(name, g_firstName + static_cast<uint32_t>(names.size()));
			if (added)
				naming.emplace_back(kind, name);
			return found->second;
		};
		// The table of contents is written in blocks: an entry that doesn't fit into what is left of a block goes into
		// the next one, and zeros pad the rest of the block.
		const auto put = [&](const std::vector<uint8_t>& bytes)
		{
			if ((toc.size() % g_blockSize) + bytes.size() > g_blockSize)
				toc.resize(((toc.size() / g_blockSize) + 1) * g_blockSize);
			append(toc, bytes);
		};
		const auto entry = [&](uint8_t code, const std::vector<uint64_t>& operands)
		{
			std::vector<uint8_t> bytes{code};
			for (const uint64_t operand : operands)
				append(bytes, number(operand, 4));
			put(bytes);
		};
		// TOC codes 7 and 8: an 8-byte offset and a 4-byte length. The large form has codes 25 and 26 instead, with an
		// 8-byte length, and here a filler byte (0xFF) before each.
		const auto entryWide = [&](uint8_t code, uint64_t offset, uint64_t length)
		{
			std::vector<uint8_t> bytes{code};
			if (m_large)
				bytes = {0xFF, static_cast<uint8_t>(code + 18)};
			append(bytes, number(offset, 8));
			append(bytes, number(length, m_large ? 8 : 4));
			put(bytes);
		};
		const auto value = [&](const Property& property)
		{
			const uint64_t start = dataSize;
			if (!property.file.empty())
			{
				std::ifstream in(property.file, std::ios::binary);
				if (!in)
					throw Error("can't read " + property.file.u8string());
				std::vector<char> buffer(size_t{1} << 20);
				while (in.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || in.gcount() > 0)
					write(buffer.data(), in.gcount());
				if (in.bad())
					throw Error("can't read " + property.file.u8string());
			}
			else if (property.bytes.size() <= 4)
			{
				std::vector<uint8_t> immediate{static_cast<uint8_t>(9 + property.bytes.size())};
				if (!property.bytes.empty())
				{
					append(immediate, property.bytes);
					immediate.resize(5); // padded to 4 bytes
				}
				put(immediate);
				return;
			}
			else if ((m_wideOffsets || m_large) && property.bytes.size() >= 8)
			{
				// Two pieces, to exercise continuations (TOC codes 8 and 26) too.
				const size_t half = property.bytes.size() / 2;
				write(reinterpret_cast<const char*>(property.bytes.data()), static_cast<std::streamsize>(half));
				if (dataSize > std::numeric_limits<uint32_t>::max())
					throw Error("the OMF file would be larger than 4 GiB: export media file references instead");
				entryWide(7, start, dataSize - start);
				const uint64_t second = dataSize;
				write(reinterpret_cast<const char*>(property.bytes.data() + half),
					static_cast<std::streamsize>(property.bytes.size() - half));
				if (dataSize > std::numeric_limits<uint32_t>::max())
					throw Error("the OMF file would be larger than 4 GiB: export media file references instead");
				entryWide(8, second, dataSize - second);
				return;
			}
			else
			{
				write(reinterpret_cast<const char*>(property.bytes.data()),
					static_cast<std::streamsize>(property.bytes.size()));
			}
			if (dataSize > std::numeric_limits<uint32_t>::max())
				throw Error("the OMF file would be larger than 4 GiB: export media file references instead");
			if (m_wideOffsets || m_large)
				entryWide(7, start, dataSize - start);
			else
				entry(5, {start, dataSize - start});
		};
		try
		{
			for (size_t i = 0; i < m_objects.size(); ++i)
			{
				const auto object = static_cast<uint32_t>(g_firstObject + i);
				const auto keys = m_keys.find(object);
				const std::vector<Property>& properties = m_objects[i];
				const auto writeProperty = [&](size_t p, bool first)
				{
					const Property& property = properties[p];
					const uint32_t name = nameId(property.name, g_propertyName);
					const uint32_t type = nameId(property.type, g_typeName);
					if (first)
						entry(1, {object, name, type});
					else
						entry(2, {name, type});
					const bool references = property.type == "omfi:ObjRef" || property.type == "omfi:ObjRefArray" ||
						property.type == "omfi:MobIndex";
					const bool listHere = m_referenceLists && keys != m_keys.end();
					if (listHere && !m_referenceListAfterValue && references)
						entry(15, {object + g_listOffset});
					value(property);
					if (listHere && m_referenceListAfterValue && first)
						entry(15, {object + g_listOffset});
				};
				if (m_classLast && properties.size() > 1)
				{
					for (size_t p = 1; p < properties.size(); ++p)
						writeProperty(p, p == 1);
					writeProperty(0, false);
				}
				else
				{
					for (size_t p = 0; p < properties.size(); ++p)
						writeProperty(p, p == 0);
				}
				if (keys == m_keys.end())
					continue;
				Property pairs;
				for (const auto& [target, key] : keys->second)
				{
					append(pairs.bytes, number(m_objectFirst ? target : key, 4));
					append(pairs.bytes, number(m_objectFirst ? key : target, 4));
				}
				if (m_referenceLists)
					entry(1, {object + g_listOffset, g_references, g_referenceData});
				else
					entry(2, {g_references, g_referenceData});
				value(pairs);
			}
			for (const auto& [kind, name] : naming)
			{
				Property named;
				named.bytes.assign(name.begin(), name.end());
				named.bytes.push_back(0);
				entry(1, {names.at(name), kind, g_string});
				value(named);
			}
			if (dataSize + toc.size() > std::numeric_limits<uint32_t>::max())
				throw Error("the OMF file would be larger than 4 GiB: export media file references instead");
			std::vector<uint8_t> label = toc;
			if (m_large) // the extended label, before the label, which then has minor version 1, offset and size 0
			{
				append(label, {0xA5, 'C', 'M', 0xA5, 'H', 'd', 'r', 0xD7});
				append(label, number(dataSize, 8));
				append(label, number(toc.size(), 8));
			}
			append(label, {0xA4, 'C', 'M', 0xA5, 'H', 'd', 'r', 0xD7});
			append(label, number(0, 2));                  // flags
			append(label, number(g_blockSize / 1024, 2)); // block size in KiB
			append(label, number(m_firstVersion ? 1 : 2, 2));
			append(label, number(m_large ? 1 : 0, 2));
			append(label, number(m_large ? 0 : dataSize, 4));
			append(label, number(m_large ? 0 : toc.size(), 4));
			out.write(reinterpret_cast<const char*>(label.data()), static_cast<std::streamsize>(label.size()));
			out.close();
			if (!out)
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
