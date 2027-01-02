// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/cpr/cpr.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <functional>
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

		// The NUL terminator and the UTF-8 BOM that marks a string as UTF-8 come in either order at the end of a
		// string: both inside the declared length, or the text and its NUL inside it and the BOM after.
		std::string trimmed(std::string value)
		{
			for (bool again = true; again;)
			{
				again = false;
				if (value.size() >= 3 && value.compare(value.size() - 3, 3, "\xEF\xBB\xBF") == 0)
				{
					value.resize(value.size() - 3);
					again = true;
				}
				if (!value.empty() && value.back() == '\0')
				{
					value.pop_back();
					again = true;
				}
			}
			return value;
		}

		// Names the instances whose class was defined later in the section than the instance: a scan that walks one
		// body at a time meets an instance before the definition it refers to when the definition lies further down the
		// file.
		void nameInstances(Record& record, const std::map<std::size_t, std::string>& definitions)
		{
			if (record.kind == Record::Kind::Instance && record.className.empty())
			{
				const auto known = definitions.find(record.definition);
				if (known != definitions.end())
					record.className = known->second;
			}
			for (Record& child : record.children)
				nameInstances(child, definitions);
		}

		// C++17 has no std::endian, so the one place that needs to know asks the machine itself.
		bool bigEndianHost()
		{
			const std::uint16_t one = 1;
			std::uint8_t first = 0;
			std::memcpy(&first, &one, 1);
			return first == 0;
		}

		[[noreturn]] void fail(const std::string& label, std::size_t offset, const std::string& what)
		{
			throw Error((label.empty() ? std::string() : label + ": ") + "at " + hex(offset) + ": " + what);
		}

		// A read position in one body, with every bound check in one place: big-endian numbers, length-prefixed
		// strings, and raw bytes where the format has nothing better.
		class Cursor
		{
		public:
			Cursor(const std::vector<std::uint8_t>& bytes, std::size_t offset, std::size_t end, std::string what)
				: m_bytes(&bytes), m_offset(offset), m_end(end), m_what(std::move(what))
			{
			}

			std::size_t offset() const { return m_offset; }
			std::size_t left() const { return m_offset < m_end ? m_end - m_offset : 0; }
			bool done() const { return m_offset >= m_end; }

			std::uint8_t byte()
			{
				need(1, "a byte");
				return (*m_bytes)[m_offset++];
			}

			std::uint64_t number(std::size_t width, const char* what)
			{
				need(width, what);
				std::uint64_t value = 0;
				for (std::size_t i = 0; i < width; ++i)
					value = (value << 8) | (*m_bytes)[m_offset + i];
				m_offset += width;
				return value;
			}

			// A big-endian f64 or f32: the bytes are read in file order and then reversed on a little-endian host, so
			// that nothing here depends on how the machine lays out a float.
			double real(const char* what)
			{
				need(8, what);
				std::array<std::uint8_t, 8> raw{};
				for (std::uint8_t& each : raw)
					each = byte();
				if (!bigEndianHost())
					std::reverse(raw.begin(), raw.end());
				double value = 0;
				std::memcpy(&value, raw.data(), sizeof value);
				return value;
			}

			float real32(const char* what)
			{
				need(4, what);
				std::array<std::uint8_t, 4> raw{};
				for (std::uint8_t& each : raw)
					each = byte();
				if (!bigEndianHost())
					std::reverse(raw.begin(), raw.end());
				float value = 0;
				std::memcpy(&value, raw.data(), sizeof value);
				return value;
			}

			std::vector<std::uint8_t> bytes(std::size_t count, const char* what)
			{
				need(count, what);
				std::vector<std::uint8_t> out(m_bytes->begin() + static_cast<std::ptrdiff_t>(m_offset),
					m_bytes->begin() + static_cast<std::ptrdiff_t>(m_offset + count));
				m_offset += count;
				return out;
			}

			void skip(std::size_t count, const char* what)
			{
				need(count, what);
				m_offset += count;
			}

			// A string: u32 length that includes its NUL, the text, then optionally the UTF-8 BOM that says the text is
			// really UTF-8.
			std::string string(const char* what)
			{
				const auto size = static_cast<std::size_t>(number(4, what));
				need(size, what);
				std::string value(m_bytes->begin() + static_cast<std::ptrdiff_t>(m_offset),
					m_bytes->begin() + static_cast<std::ptrdiff_t>(m_offset + size));
				m_offset += size;
				value = trimmed(std::move(value));
				if (m_end - m_offset >= 3 && (*m_bytes)[m_offset] == 0xEF && (*m_bytes)[m_offset + 1] == 0xBB &&
					(*m_bytes)[m_offset + 2] == 0xBF)
					m_offset += 3;
				return value;
			}

		private:
			void need(std::size_t count, const char* what)
			{
				if (m_offset > m_end || m_end - m_offset < count)
					throw Error("at " + hex(m_offset) + ": " + m_what + " ends before its " + what);
			}

			const std::vector<std::uint8_t>* m_bytes;
			std::size_t m_offset;
			std::size_t m_end;
			std::string m_what;
		};

		// The records inside a body, and inside theirs likewise. A body holds the class's own fields and the records
		// nested in them, so tags have to be searched for rather than walked from a known start. A definition is
		// recognised by its tag and a valid name, an instance by its tag and a definition already seen in the same ARCH
		// payload; anything else is a field, which is what keeps a wrong guess rare.
		void scanChildren(const std::vector<std::uint8_t>& bytes, std::size_t begin, std::size_t end,
			std::size_t archStart, std::size_t width, std::map<std::size_t, std::string>& definitions, int depth,
			std::vector<Record>& out)
		{
			if (depth > 24)
				return;
			const std::uint64_t allOnes =
				width == 8 ? ~static_cast<std::uint64_t>(0) : static_cast<std::uint64_t>(0xFFFFFFFF);
			std::size_t offset = begin;
			while (offset + width <= end)
			{
				std::uint64_t tag = 0;
				for (std::size_t i = 0; i < width; ++i)
					tag = (tag << 8) | bytes[offset + i];

				if (tag == allOnes || tag == allOnes - 1)
				{
					const std::size_t lengthAt = offset + width;
					if (lengthAt + 4 <= end)
					{
						std::uint64_t nameSize = 0;
						for (std::size_t i = 0; i < 4; ++i)
							nameSize = (nameSize << 8) | bytes[lengthAt + i];
						const std::size_t nameAt = lengthAt + 4;
						if (nameSize >= 2 && nameSize <= 96 && nameAt + nameSize <= end)
						{
							const std::uint8_t* first = bytes.data() + nameAt;
							bool text = first[nameSize - 1] == 0;
							for (std::size_t i = 0; text && i + 1 < nameSize; ++i)
								text = printable(first[i]);
							const std::size_t versionAt = nameAt + nameSize;
							if (text && versionAt + 2 <= end)
							{
								Record record;
								record.offset = offset - archStart;
								record.className.assign(reinterpret_cast<const char*>(first), nameSize - 1);
								record.classVersion =
									static_cast<std::uint16_t>((bytes[versionAt] << 8) | bytes[versionAt + 1]);
								std::size_t after = versionAt + 2;
								if (tag == allOnes)
								{
									std::uint64_t bodySize = 0;
									if (after + width <= end)
									{
										for (std::size_t i = 0; i < width; ++i)
											bodySize = (bodySize << 8) | bytes[after + i];
									}
									after += width;
									if (after <= end && bodySize <= end - after)
									{
										record.kind = Record::Kind::Definition;
										record.bodyOffset = after;
										record.bodySize = static_cast<std::size_t>(bodySize);
										definitions[record.offset] = record.className;
										scanChildren(bytes, record.bodyOffset, record.bodyOffset + record.bodySize,
											archStart, width, definitions, depth + 1, record.children);
										offset = record.bodyOffset + record.bodySize;
										out.push_back(std::move(record));
										continue;
									}
								}
								else
								{
									record.kind = Record::Kind::BaseClass;
									record.bodyOffset = after;
									record.bodySize = 0;
									offset = after;
									out.push_back(std::move(record));
									continue;
								}
							}
						}
					}
				}
				else if ((tag >> ((width * 8) - 1)) != 0)
				{
					const auto definition = static_cast<std::size_t>(tag & (allOnes >> 1));
					const auto known = definitions.find(definition);
					if (known != definitions.end() && offset + (2 * width) <= end)
					{
						std::uint64_t bodySize = 0;
						for (std::size_t i = 0; i < width; ++i)
							bodySize = (bodySize << 8) | bytes[offset + width + i];
						const std::size_t bodyAt = offset + (2 * width);
						if (bodySize <= end - bodyAt)
						{
							Record record;
							record.kind = Record::Kind::Instance;
							record.className = known->second;
							record.offset = offset - archStart;
							record.definition = definition;
							record.bodyOffset = bodyAt;
							record.bodySize = static_cast<std::size_t>(bodySize);
							scanChildren(bytes, record.bodyOffset, record.bodyOffset + record.bodySize, archStart,
								width, definitions, depth + 1, record.children);
							offset = record.bodyOffset + record.bodySize;
							out.push_back(std::move(record));
							continue;
						}
					}
				}
				++offset;
			}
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
			std::string value(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
				bytes.begin() + static_cast<std::ptrdiff_t>(offset + size));
			offset += size;
			value = trimmed(std::move(value));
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
				buildTree();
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
					fail(0, R"(a magic of ")" + magic + R"(", neither "RIFF" nor "RIF2")");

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
					const auto size = static_cast<std::size_t>(number(offset, 4, end, "name length"));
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
				const std::uint64_t allOnes =
					width == 8 ? ~static_cast<std::uint64_t>(0) : static_cast<std::uint64_t>(0xFFFFFFFF);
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
						const auto size = static_cast<std::size_t>(number(offset, 4, end, "class name length"));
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
						if ((tag >> ((width * 8) - 1)) == 0)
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

			// The records nested in every body, found once, so that a caller walks the object graph and not the bytes:
			// an importer asks a record for its children, never for an offset.
			void buildTree()
			{
				const std::size_t width = tagWidth();
				for (Section& section : m_document.sections)
				{
					std::map<std::size_t, std::string> definitions;
					for (const Record& record : section.records)
					{
						if (record.kind == Record::Kind::Definition)
							definitions[record.offset] = record.className;
					}
					// The scan needs a class definition before the instance that refers to it can be skipped, so it
					// runs twice: the first pass collects every definition the bytes hold, the second walks the same
					// bodies again and now steps over the instances it could not follow before.
					std::vector<Record> ignored;
					for (const Record& record : section.records)
					{
						if (record.bodySize > 0)
							scanChildren(m_document.bytes, record.bodyOffset, record.bodyOffset + record.bodySize,
								section.archOffset, width, definitions, 0, ignored);
					}
					for (Record& record : section.records)
					{
						if (record.bodySize > 0)
							scanChildren(m_document.bytes, record.bodyOffset, record.bodyOffset + record.bodySize,
								section.archOffset, width, definitions, 0, record.children);
					}
					section.definitions = definitions;
					for (Record& record : section.records)
						nameInstances(record, section.definitions);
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

	const Record* Record::child(const std::string& name) const
	{
		for (const Record& candidate : children)
		{
			if (candidate.className == name)
				return &candidate;
		}
		return nullptr;
	}

	std::vector<const Record*> Record::childrenOf(const std::string& name) const
	{
		std::vector<const Record*> found;
		for (const Record& candidate : children)
		{
			if (candidate.className == name)
				found.push_back(&candidate);
		}
		return found;
	}

	// The helpers below stay in this file: what a class means is the reader's business, not its callers'.
	namespace
	{
		// Whether the class is one of the records a track list holds: a track, or the conductor track of tempo, time
		// signature or markers. A body's other objects, such as the track's device, are not.
		bool isTrackClass(const std::string& className)
		{
			return (className.size() > 5 && className.compare(className.size() - 5, 5, "Track") == 0) ||
				className.find("TrackEvent") != std::string::npos;
		}

		// The parts a track holds: its body encloses them, and the walk stops at every track it meets, so a folder does
		// not take the parts of the tracks in it.
		void collectOwnedParts(const Record& track, std::vector<const Record*>& out)
		{
			for (const Record& child : track.children)
			{
				if (isTrackClass(child.className))
					continue;
				if (child.className == "MMidiPartEvent")
					out.push_back(&child);
				collectOwnedParts(child, out);
			}
		}

		// The conductor's records: the track list holds them beside the tracks, but they carry the project's tempo,
		// time signatures, markers, chords and the like instead of parts.
		bool isConductorClass(const std::string& className)
		{
			static const std::array<const char*, 10> g_conductors = {"MTempoTrackEvent", "MSignatureTrackEvent",
				"MMarkerTrackEvent", "MAutomationTrackEvent", "MPlayRangeTrackEvent", "MChordTrackEvent",
				"MTransposeTrackEvent", "MArrangerTrackEvent", "MTimeScaleTrackEvent", "MScaleTrackEvent"};
			return std::any_of(g_conductors.begin(), g_conductors.end(),
				[&className](const char* conductor) { return className == conductor; });
		}

		// What kind of track the class names, which says what it holds and what it maps to.
		ArrangedTrack::Kind trackKind(const std::string& className)
		{
			if (className == "MFolderTrack")
				return ArrangedTrack::Kind::Folder;
			if (className == "MMidiTrackEvent")
				return ArrangedTrack::Kind::Midi;
			if (className == "MAudioTrackEvent")
				return ArrangedTrack::Kind::Audio;
			// An instrument, a device and a drum track all play an instrument, which is what the engine calls them.
			if (className == "MInstrumentTrackEvent" || className == "MDeviceTrackEvent" ||
				className == "MDrumTrackEvent")
				return ArrangedTrack::Kind::Instrument;
			if (isConductorClass(className))
				return ArrangedTrack::Kind::Conductor;
			return ArrangedTrack::Kind::Other;
		}

		// The records of that class anywhere below `record`, depth first, which is how a body's nested objects are
		// found.
		void collectClass(const Record& record, const std::string& className, std::vector<const Record*>& out)
		{
			for (const Record& child : record.children)
				if (child.className == className)
					out.push_back(&child);
			for (const Record& child : record.children)
				collectClass(child, className, out);
		}
	}

	ListHeader readListHeader(const Document& document, const Record& record)
	{
		const std::size_t width = document.container == Container::Rif2 ? 8 : 4;
		const std::size_t end = record.bodyOffset + record.bodySize;
		Cursor cursor(document.bytes, record.bodyOffset, end, "\"" + record.className + "\" body");
		ListHeader header;
		header.name = cursor.string("a name");

		// After the name comes a u32 that says which list this is: 0 for a part's events, 1 for a track list.
		const std::uint64_t kind = cursor.number(4, "the kind of list");
		if (kind == 0)
		{
			// An event list: the two ids every part of the document carries, then how many events follow.
			header.kind = ListHeader::Kind::EventList;
			header.firstId = cursor.number(width, "an id");
			header.secondId = cursor.number(width, "an id");
			header.count = static_cast<std::uint32_t>(cursor.number(4, "an event count"));
			header.children = cursor.offset();
			return header;
		}
		if (kind == 1)
		{
			// A track list: 1.0, a zero, and how many records follow, as a u16.
			header.kind = ListHeader::Kind::TrackList;
			cursor.real("the list header's version");
			cursor.number(4, "the list header's unused field");
			header.count = static_cast<std::uint32_t>(cursor.number(2, "a record count"));
			header.children = cursor.offset();
			return header;
		}
		throw Error("at " + hex(record.bodyOffset) + ": \"" + record.className + "\" holds a list of kind " +
			std::to_string(kind) + ", neither a part's events nor a track list");
	}

	TimelineEvent readTimelineEvent(const Document& document, const Record& record)
	{
		const std::size_t end = record.bodyOffset + record.bodySize;
		Cursor cursor(document.bytes, record.bodyOffset, end, "\"" + record.className + "\" body");
		cursor.number(2, "a timeline event's first field");
		TimelineEvent event;
		event.start = cursor.real("the start of a part");
		event.length = cursor.real("the length of a part");
		event.offset = cursor.real("the offset of a part's content");
		return event;
	}

	Arrangement readArrangement(const Document& document)
	{
		const Section* section = document.findSection("Arrangement1");
		if (section == nullptr)
			for (const Section& candidate : document.sections)
				if (candidate.rootClass == "PArrangement")
					section = &candidate;
		if (section == nullptr)
			throw Error("the file has no arrangement section");
		const Record* root = nullptr;
		for (const Record& record : section->records)
			if (record.className == "PArrangement")
				root = &record;
		if (root == nullptr)
			throw Error("the arrangement section holds no \"PArrangement\" record");
		const Record* master = nullptr;
		if (const Record* arrangementRoot = root->child("MRoot"))
			master = arrangementRoot->child("MTrackList");
		if (master == nullptr)
			master = root->child("MTrackList");
		if (master == nullptr)
			throw Error("the arrangement holds no \"MTrackList\" record");

		Arrangement arrangement;

		// Every part of the arrangement, in file order, whatever record holds it. A track's body encloses the parts
		// on it, so this list plus the track list below says which track a part belongs to; a part whose record does
		// not decode stays out of the list and is counted as undecoded.
		std::map<const Record*, std::size_t> partIndex;
		std::vector<const Record*> partEvents;
		collectClass(*root, "MMidiPartEvent", partEvents);
		for (const Record* event : partEvents)
		{
			const Record* content = event->child("MMidiPart");
			if (content == nullptr)
			{
				++arrangement.undecodedParts;
				continue;
			}
			ArrangedPart part;
			try
			{
				part.span = readTimelineEvent(document, *event);
				part.content = readMidiPart(document, *content);
			}
			catch (const Error&)
			{
				++arrangement.undecodedParts;
				continue;
			}
			if (!part.content.complete)
				++arrangement.undecodedParts;
			partIndex[event] = arrangement.parts.size();
			arrangement.parts.push_back(std::move(part));
		}

		// A record of a track list is a track when it is one of the track classes and holds something: a record of a
		// track class without a body only declares the class (an 11.0 file writes `MMidiTrackEvent` that way), and a
		// folder track holds the track list of its tracks.
		const std::function<std::vector<ArrangedTrack>(const Record&)> readTrackList =
			[&](const Record& list) -> std::vector<ArrangedTrack>
		{
			std::vector<ArrangedTrack> tracks;
			for (const Record& record : list.children)
			{
				if (!isTrackClass(record.className))
					continue;
				const Record* nested = record.child("MTrackList");
				if (record.className == "MFolderTrack" ? nested == nullptr : record.bodySize == 0)
					continue;
				const Record* node = record.child("MListNode");
				ArrangedTrack track;
				track.className = record.className;
				track.kind = trackKind(record.className);
				// A folder's name is the name of the track list it holds; the other tracks name theirs in the event
				// list they hold, when they hold one. A track of an 11.0 file holds neither, so it stays unnamed.
				try
				{
					if (node != nullptr)
						track.name = readListHeader(document, *node).name;
					else if (nested != nullptr)
						track.name = readListHeader(document, *nested).name;
				}
				// NOLINTNEXTLINE(bugprone-empty-catch): a track without a name is a track
				catch (const Error&)
				{
				}
				std::vector<const Record*> owned;
				collectOwnedParts(record, owned);
				for (const Record* part : owned)
				{
					const auto found = partIndex.find(part);
					if (found != partIndex.end())
						track.parts.push_back(found->second);
				}
				if (nested != nullptr)
					track.tracks = readTrackList(*nested);
				tracks.push_back(std::move(track));
			}
			return tracks;
		};
		arrangement.tracks = readTrackList(*master);
		{
			// Parts that no track names, which an 11.0 file keeps at the level of the track list.
			std::vector<bool> owned(arrangement.parts.size(), false);
			std::function<void(const std::vector<ArrangedTrack>&)> mark = [&](const std::vector<ArrangedTrack>& tracks)
			{
				for (const ArrangedTrack& track : tracks)
				{
					for (const std::size_t index : track.parts)
						if (index < owned.size())
							owned.at(index) = true;
					mark(track.tracks);
				}
			};
			mark(arrangement.tracks);
			arrangement.unownedParts = static_cast<std::size_t>(std::count(owned.begin(), owned.end(), false));
		}

		std::vector<const Record*> audioEvents;
		collectClass(*root, "MAudioEvent", audioEvents);
		arrangement.audioEvents = audioEvents.size();

		// The conductor tracks hold the project's tempo and time signature.
		std::vector<const Record*> tempos;
		std::vector<const Record*> signatures;
		collectClass(*root, "MTempoTrackEvent", tempos);
		collectClass(*root, "MSignatureTrackEvent", signatures);
		for (const Record* record : tempos)
		{
			try
			{
				const TempoTrack tempo = readTempoTrack(document, *record);
				if (!tempo.points.empty())
				{
					arrangement.tempo = tempo.points;
					break;
				}
			}
			// NOLINTNEXTLINE(bugprone-empty-catch): a tempo track this reader cannot read is no tempo
			catch (const Error&)
			{
			}
		}
		for (const Record* record : signatures)
		{
			try
			{
				const std::vector<SignaturePoint> points = readSignatureTrack(document, *record);
				if (!points.empty())
				{
					arrangement.signatures = points;
					break;
				}
			}
			// NOLINTNEXTLINE(bugprone-empty-catch): a signature track this reader cannot read is no signature
			catch (const Error&)
			{
			}
		}
		return arrangement;
	}

	MidiPart readMidiPart(const Document& document, const Record& record)
	{
		const std::size_t width = document.container == Container::Rif2 ? 8 : 4;
		const std::size_t end = record.bodyOffset + record.bodySize;
		const std::uint64_t allOnes =
			width == 8 ? ~static_cast<std::uint64_t>(0) : static_cast<std::uint64_t>(0xFFFFFFFF);
		const ListHeader header = readListHeader(document, record);

		MidiPart part;
		part.name = header.name;
		part.eventCount = header.count;
		Cursor cursor(document.bytes, header.children, end, "\"" + record.className + "\" body");
		if (part.eventCount == 0)
		{
			// A part without events has no declaration byte at all: the body ends after the header.
			part.complete = cursor.done();
			return part;
		}
		if (cursor.done())
			return part;

		cursor.byte(); // the number of definitions that follow; the tags themselves say where they end
		for (;;)
		{
			if (cursor.left() < width + 4 + 2)
				break;
			Cursor next = cursor;
			const std::uint64_t tag = next.number(width, "an object tag");
			if (tag != allOnes && tag != allOnes - 1)
				break;
			const auto nameSize = static_cast<std::size_t>(next.number(4, "a class name length"));
			if (nameSize < 2 || nameSize > 96 || next.left() < nameSize + 2)
				break;
			next.skip(nameSize + 2, "a class name and its version");
			if (tag == allOnes)
			{
				if (next.left() < width)
					break;
				const auto bodySize = static_cast<std::size_t>(next.number(width, "a body size"));
				if (next.left() < bodySize)
					break;
				next.skip(bodySize, "a body");
			}
			cursor = next;
		}

		while (!cursor.done())
		{
			MidiEvent event;
			event.status = cursor.byte();
			if (event.status == 0)
			{
				// An object where an event belongs: 15.x stores score events inside the event list. It is not a
				// note, so it is skipped, and the events after it still decode.
				Cursor skip = cursor;
				if (skip.left() < width + 4 + width)
					return part;
				if (skip.number(width, "an object tag") != allOnes)
					return part;
				const auto nameSize = static_cast<std::size_t>(skip.number(4, "a class name length"));
				if (nameSize < 2 || nameSize > 96 || skip.left() < nameSize + 2 + width)
					return part;
				skip.skip(nameSize + 2, "a class name and its version");
				const auto bodySize = static_cast<std::size_t>(skip.number(width, "an object body size"));
				if (skip.left() < bodySize)
					return part;
				skip.skip(bodySize, "an object body");
				cursor = skip;
				continue;
			}
			event.position = cursor.real("an event position");
			event.channel = cursor.byte();
			event.data1 = cursor.byte();
			event.data2 = cursor.byte();
			event.flags = static_cast<std::uint16_t>(cursor.number(2, "event flags"));
			cursor.skip(2, "an event's reserved field");
			const auto properties = static_cast<std::size_t>(cursor.number(2, "a property count"));
			for (std::size_t i = 0; i < properties; ++i)
			{
				EventProperty property;
				const std::vector<std::uint8_t> tag = cursor.bytes(4, "a property tag");
				property.tag.assign(tag.begin(), tag.end());
				property.type = static_cast<std::uint16_t>(cursor.number(2, "a property type"));
				if (property.type == 1)
					property.integer = cursor.number(8, "an integer property");
				else if (property.type == 4)
					property.number = cursor.real("a double property");
				else if (property.type == 8)
					property.text = cursor.string("a text property");
				else
					return part; // a property type this reader does not know
				event.properties.push_back(std::move(property));
			}
			const std::uint8_t kind = event.status & 0xF0;
			if (kind == 0x80 || kind == 0x90)
			{
				event.duration = cursor.real("a note duration");
				cursor.skip(16, "a note's unused bytes");
				event.releaseVelocity = cursor.byte();
			}
			else if (event.status == 0xF0)
			{
				cursor.number(4, "a SysEx length");
				const auto length = static_cast<std::size_t>(cursor.number(4, "a SysEx length"));
				event.sysex = cursor.bytes(length, "a SysEx body");
			}
			part.events.push_back(std::move(event));
		}
		part.complete = true;
		return part;
	}

	TempoTrack readTempoTrack(const Document& document, const Record& record)
	{
		Cursor cursor(document.bytes, record.bodyOffset, record.bodyOffset + record.bodySize,
			"\"" + record.className + "\" body");
		TempoTrack track;
		const auto count = static_cast<std::size_t>(cursor.number(4, "a tempo count"));
		for (std::size_t i = 0; i < count; ++i)
		{
			TempoPoint point;
			point.secondsPerBeat = cursor.real32("a tempo");
			point.seconds = cursor.real("a tempo position");
			point.ticks = cursor.real("a tempo tick");
			point.curve = static_cast<std::uint16_t>(cursor.number(2, "a tempo curve"));
			track.points.push_back(point);
		}
		if (!cursor.done())
			track.fixedTempo = cursor.real32("a fixed tempo");
		if (!cursor.done())
			track.mode = static_cast<std::uint16_t>(cursor.number(2, "a tempo mode"));
		return track;
	}

	std::vector<SignaturePoint> readSignatureTrack(const Document& document, const Record& record)
	{
		Cursor cursor(document.bytes, record.bodyOffset, record.bodyOffset + record.bodySize,
			"\"" + record.className + "\" body");
		std::vector<SignaturePoint> points;
		const auto count = static_cast<std::size_t>(cursor.number(4, "a signature count"));
		for (std::size_t i = 0; i < count; ++i)
		{
			SignaturePoint point;
			point.ticks = static_cast<std::uint32_t>(cursor.number(4, "a signature position"));
			point.numerator = static_cast<std::uint16_t>(cursor.number(2, "a numerator"));
			point.denominator = static_cast<std::uint16_t>(cursor.number(2, "a denominator"));
			cursor.skip(8, "a signature's unused bytes");
			points.push_back(point);
		}
		return points;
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
		if (end != nullptr)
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
