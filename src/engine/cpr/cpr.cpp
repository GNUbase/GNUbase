// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/cpr/cpr.h"

#include <fstream>
#include <iterator>
#include <map>
#include <sstream>

namespace gnubase::engine::cpr
{
	namespace
	{
		std::string hex(std::size_t value)
		{
			std::ostringstream out;
			out << "0x" << std::hex << value;
			return out.str();
		}

		bool printable(std::uint8_t byte)
		{
			return byte >= 0x20 && byte < 0x7f;
		}

		[[noreturn]] void fail(const std::string& label, std::size_t offset, const std::string& what)
		{
			throw Error((label.empty() ? std::string() : label + ": ") + "at " + hex(offset) + ": " + what);
		}

		// A string of this format: u32 length that includes the terminating NUL, then optionally a UTF-8 BOM after it,
		// which is stripped as well. Reads at `offset`, which moves past the string, within [.., end).
		std::string readStringAt(
			const std::vector<std::uint8_t>& bytes, std::size_t& offset, std::size_t end, const std::string& label)
		{
			if (offset > end || end - offset < 4)
				fail(label, offset, "a truncated string length");
			std::size_t size = 0;
			for (std::size_t i = 0; i < 4; ++i)
				size = (size << 8) | bytes[offset + i];
			offset += 4;
			if (offset > end || end - offset < size)
				fail(label, offset, "a string of " + std::to_string(size) + " bytes, which runs past its end");
			const std::size_t text = size > 0 && bytes[offset + size - 1] == 0 ? size - 1 : size;
			std::string value(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
				bytes.begin() + static_cast<std::ptrdiff_t>(offset + text));
			offset += size;
			if (offset + 3 <= end && bytes[offset] == 0xEF && bytes[offset + 1] == 0xBB && bytes[offset + 2] == 0xBF)
				offset += 3;
			return value;
		}

		// Reads one document, turning every inconsistency into an Error that names the offset it was found at.
		class Reader
		{
		public:
			Reader(Document& document, std::string label) : m_document(document), m_label(std::move(label)) {}

			void read()
			{
				readContainer();
				readSections();
				readVersion();
			}

		private:
			[[noreturn]] void fail(std::size_t offset, const std::string& what) const
			{
				cpr::fail(m_label, offset, what);
			}

			std::size_t tagWidth() const { return m_document.container == Container::Rif2 ? 8 : 4; }
			std::size_t headerSize() const { return 4 + tagWidth(); }
			std::size_t firstChunk() const { return m_document.container == Container::Rif2 ? 16 : 12; }

			// A big-endian number of `width` bytes that has to end at or before `limit`.
			std::uint64_t number(std::size_t offset, std::size_t width, std::size_t limit, const char* what) const
			{
				if (offset > limit || limit - offset < width)
					fail(offset, std::string("a truncated ") + what);
				std::uint64_t value = 0;
				for (std::size_t i = 0; i < width; ++i)
					value = (value << 8) | m_document.bytes[offset + i];
				return value;
			}

			// A four-character name, which the format writes as four printable ASCII bytes.
			std::string fourcc(std::size_t offset, std::size_t limit, const char* what) const
			{
				if (offset > limit || limit - offset < 4)
					fail(offset, std::string("a truncated ") + what);
				std::string name(m_document.bytes.begin() + static_cast<std::ptrdiff_t>(offset),
					m_document.bytes.begin() + static_cast<std::ptrdiff_t>(offset + 4));
				for (std::size_t i = 0; i < 4; ++i)
				{
					if (!printable(static_cast<std::uint8_t>(name[i])))
						fail(offset, std::string("a ") + what + " that is not printable ASCII: \"" + name + "\"");
				}
				return name;
			}

			void readContainer()
			{
				const std::vector<std::uint8_t>& bytes = m_document.bytes;
				if (bytes.size() < 4)
					fail(0, "a file of " + std::to_string(bytes.size()) + " bytes, too short to be a project");
				const std::string magic(bytes.begin(), bytes.begin() + 4);
				if (magic == "RIF2")
					m_document.container = Container::Rif2;
				else if (magic == "RIFF")
					m_document.container = Container::Riff;
				else
					fail(0, "a magic of \"" + magic + "\", neither \"RIFF\" nor \"RIF2\"");

				const std::size_t width = tagWidth();
				const std::uint64_t size = number(4, width, bytes.size(), "payload size");
				m_document.kind = fourcc(4 + width, bytes.size(), "payload kind");

				const std::size_t start = firstChunk();
				if (start > bytes.size())
					fail(0, "a file too short for its header");
				// A payload size of zero does not mean an empty payload: it is what a save that broke off leaves
				// behind, and then the chunks run to the end of the file.
				const std::size_t end = size == 0 ? bytes.size() : start + static_cast<std::size_t>(size);
				if (end > bytes.size())
					fail(4, "a payload size of " + std::to_string(size) + " bytes, more than the file holds");

				std::size_t offset = start;
				while (offset < end)
				{
					Chunk chunk;
					chunk.name = fourcc(offset, end, "chunk name");
					chunk.size = static_cast<std::size_t>(number(offset + 4, width, end, "chunk size"));
					chunk.offset = offset + headerSize();
					if (chunk.size == 0)
					{
						// The same rule as above, one level down: a zero size means "to the end of the file".
						chunk.size = end - chunk.offset;
						offset = end;
					}
					else
					{
						if (chunk.offset > end || end - chunk.offset < chunk.size)
							fail(offset,
								"a \"" + chunk.name + "\" chunk of " + std::to_string(chunk.size) + " bytes at " +
									hex(chunk.offset) + ", which runs past the end of the file");
						offset = chunk.offset + chunk.size;
					}
					m_document.chunks.push_back(std::move(chunk));
				}
			}

			// Every section is a ROOT chunk naming it and its root class, followed by the ARCH chunk holding its
			// records.
			void readSections()
			{
				const std::vector<Chunk>& chunks = m_document.chunks;
				for (std::size_t i = 0; i < chunks.size(); ++i)
				{
					const Chunk& root = chunks[i];
					if (root.name != "ROOT")
						fail(root.offset - headerSize(),
							"a \"" + root.name + "\" chunk where a section's ROOT chunk belongs");
					if (i + 1 >= chunks.size() || chunks[i + 1].name != "ARCH")
						fail(root.offset - headerSize(), "a ROOT chunk whose ARCH chunk is missing");

					Section section;
					const std::vector<std::string> names = readRootNames(root);
					if (names.empty())
						fail(root.offset, "a ROOT chunk that names no section");
					section.name = names[0];
					section.rootClass = names.size() > 1 ? names[1] : std::string();

					const Chunk& arch = chunks[++i];
					section.archOffset = arch.offset;
					section.archSize = arch.size;
					readRecords(section);
					m_document.sections.push_back(std::move(section));
				}
			}

			// A ROOT payload is length-prefixed strings with nothing between them and, unlike the strings inside
			// bodies, no terminating NUL.
			std::vector<std::string> readRootNames(const Chunk& root) const
			{
				std::vector<std::string> names;
				const std::size_t end = root.offset + root.size;
				std::size_t offset = root.offset;
				while (offset < end)
				{
					const std::size_t size = static_cast<std::size_t>(number(offset, 4, end, "name length"));
					offset += 4;
					if (offset > end || end - offset < size)
						fail(offset, "a section name that runs past its ROOT chunk");
					names.emplace_back(m_document.bytes.begin() + static_cast<std::ptrdiff_t>(offset),
						m_document.bytes.begin() + static_cast<std::ptrdiff_t>(offset + size));
					offset += size;
				}
				return names;
			}

			void readRecords(Section& section)
			{
				const std::size_t width = tagWidth();
				const std::uint64_t allOnes = width == 8 ? ~std::uint64_t(0) : std::uint64_t(0xFFFFFFFF);
				const std::size_t start = section.archOffset;
				const std::size_t end = start + section.archSize;
				std::map<std::size_t, std::string> definitions; // offset in the ARCH payload -> class name
				std::size_t offset = start;
				while (offset < end)
				{
					Record record;
					const std::size_t recordOffset = offset;
					record.offset = recordOffset - start;
					const std::uint64_t tag = number(offset, width, end, "object tag");
					offset += width;
					if (tag == allOnes || tag == allOnes - 1)
					{
						const std::size_t size = static_cast<std::size_t>(number(offset, 4, end, "class name length"));
						offset += 4;
						if (size < 2 || size > 96)
							fail(offset - 4, "a class name of " + std::to_string(size) + " bytes");
						if (offset > end || end - offset < size)
							fail(offset, "a class name that runs past its section");
						const std::uint8_t* first = m_document.bytes.data() + offset;
						for (std::size_t i = 0; i + 1 < size; ++i)
						{
							if (!printable(first[i]))
								fail(offset, "a class name that is not printable ASCII");
						}
						if (first[size - 1] != 0)
							fail(offset, "a class name without its terminating NUL");
						record.className.assign(reinterpret_cast<const char*>(first), size - 1);
						offset += size;
						record.classVersion = static_cast<std::uint16_t>(number(offset, 2, end, "class version"));
						offset += 2;
						if (tag == allOnes)
						{
							record.kind = Record::Kind::Definition;
							record.bodySize = static_cast<std::size_t>(number(offset, width, end, "body size"));
							offset += width;
							record.bodyOffset = offset;
							if (offset > end || end - offset < record.bodySize)
								fail(recordOffset, "a \"" + record.className + "\" body that runs past its section");
							offset += record.bodySize;
							definitions[record.offset] = record.className;
						}
						else
						{
							record.kind = Record::Kind::BaseClass;
							record.bodyOffset = offset;
							record.bodySize = 0;
						}
					}
					else
					{
						if ((tag >> (width * 8 - 1)) == 0)
							fail(recordOffset,
								"a tag of " + hex(static_cast<std::size_t>(tag)) +
									", which is neither -1, -2 nor an instance");
						record.kind = Record::Kind::Instance;
						record.definition = static_cast<std::size_t>(tag & (allOnes >> 1));
						record.bodySize = static_cast<std::size_t>(number(offset, width, end, "body size"));
						offset += width;
						record.bodyOffset = offset;
						if (offset > end || end - offset < record.bodySize)
							fail(recordOffset, "an instance body that runs past its section");
						offset += record.bodySize;
						const auto definition = definitions.find(record.definition);
						if (definition != definitions.end())
							record.className = definition->second;
					}
					section.records.push_back(std::move(record));
				}
			}

			// The version block is the one body this layer decodes: it tells a caller which generation of the format
			// the rest of the file is in.
			void readVersion()
			{
				for (const Section& section : m_document.sections)
				{
					if (section.rootClass != "PAppVersion")
						continue;
					for (const Record& record : section.records)
					{
						if (record.kind != Record::Kind::Definition || record.className != "PAppVersion")
							continue;
						m_document.version = readAppVersion(record);
						return;
					}
				}
			}

			Version readAppVersion(const Record& record) const
			{
				const std::size_t end = record.bodyOffset + record.bodySize;
				std::size_t offset = record.bodyOffset;
				Version version;
				version.application = readStringAt(m_document.bytes, offset, end, m_label);
				version.version = readStringAt(m_document.bytes, offset, end, m_label);
				version.buildDate = readStringAt(m_document.bytes, offset, end, m_label);
				version.build = static_cast<std::uint32_t>(number(offset, 4, end, "build number"));
				offset += 4;
				if (offset < end)
				{
					// From 5.x on the block continues with the platform, an unused string, the text encoding and the
					// locale. Before that it ends at the build number.
					version.platform = readStringAt(m_document.bytes, offset, end, m_label);
					readStringAt(m_document.bytes, offset, end, m_label); // unused, empty in every file seen
					version.encoding = readStringAt(m_document.bytes, offset, end, m_label);
					version.locale = readStringAt(m_document.bytes, offset, end, m_label);
				}
				return version;
			}

			Document& m_document;
			const std::string m_label;
		};
	}

	Document readFile(const std::string& path)
	{
		std::ifstream file(path, std::ios::binary);
		if (!file)
			throw Error(path + ": cannot be read");
		std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
		return readBytes(std::move(bytes), path);
	}

	Document readBytes(std::vector<std::uint8_t> bytes, const std::string& name)
	{
		Document document;
		document.bytes = std::move(bytes);
		Reader(document, name).read();
		return document;
	}

	std::string Document::readString(std::size_t offset, std::size_t* end) const
	{
		std::size_t at = offset;
		std::string value = readStringAt(bytes, at, bytes.size(), {});
		if (end)
			*end = at;
		return value;
	}

	const Section* Document::findSection(const std::string& name) const
	{
		for (const Section& section : sections)
		{
			if (section.name == name)
				return &section;
		}
		return nullptr;
	}
}
