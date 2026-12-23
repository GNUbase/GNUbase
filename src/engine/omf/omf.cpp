// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/omf/omf.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <utility>

namespace gnubase::engine::omf
{
	namespace
	{
		namespace fs = std::filesystem;

		// The container's label, the last 24 bytes of the file: these 8 bytes, then flags, the table of contents'
		// block size in KiB, the major and minor version (16 bits each), its offset and its size (32 bits each), all in
		// the byte order of the file. The major version says which order that is: 2 is OMF 2.0, 1 is OMF 1.0.
		constexpr std::array<uint8_t, 8> g_magic = {0xA4, 'C', 'M', 0xA5, 'H', 'd', 'r', 0xD7};
		constexpr uint64_t g_labelSize = 24;
		// Files of 4 GiB or more have a second label of the same size before it, and a minor version of 1 and a size of
		// 0 in the label itself. The second one is these 8 bytes, then the table of contents' offset and size (64 bits
		// each).
		constexpr std::array<uint8_t, 8> g_extendedMagic = {0xA5, 'C', 'M', 0xA5, 'H', 'd', 'r', 0xD7};
		// Bento's own objects: the properties that name properties and types, and the type of an object's list of
		// references.
		constexpr uint32_t g_typeName = 23;
		constexpr uint32_t g_propertyName = 24;
		constexpr uint32_t g_referenceData = 32;
		constexpr size_t g_maxValueSize = size_t{1} << 24; // a property other than media data; more is a damaged file
		constexpr int g_maxDepth = 16;                     // clips that refer to clips, for files that loop

		struct Value
		{
			uint32_t type = 0;
			std::vector<uint8_t> immediate; // a value of at most 4 bytes stored in the table of contents
			std::vector<Piece> pieces;      // or the parts of the file that hold it
			uint32_t referenceList = 0;     // the object that holds its references, 0 for none
		};

		// Where a clip's audio comes from: the media file and the time into it, in seconds.
		struct Source
		{
			size_t media = 0;
			double offset = 0.0;
		};

		class Reader
		{
		public:
			explicit Reader(const fs::path& path) : m_stream(path, std::ios::binary)
			{
				if (!m_stream)
					throw Error("can't open " + path.u8string());
				m_stream.seekg(0, std::ios::end);
				m_size = static_cast<uint64_t>(m_stream.tellg());
				if (m_size < g_labelSize)
					throw Error(path.u8string() + " isn't an OMF file");
				const std::vector<uint8_t> label = read({m_size - g_labelSize, g_labelSize});
				if (!std::equal(g_magic.begin(), g_magic.end(), label.begin()))
					throw Error(path.u8string() + " isn't an OMF file");
				m_bigEndian = label[12] == 0;
				if (number(label, 12, 2) == 1)
					throw Error(path.u8string() + " is an OMF 1.0 file: only OMF 2.0 files can be imported");
				if (number(label, 12, 2) != 2)
					throw Error(path.u8string() + " is an OMF file of an unknown version");
				Piece contents{number(label, 16, 4), number(label, 20, 4)};
				if (contents.length == 0 && m_size >= 2 * g_labelSize)
				{
					const std::vector<uint8_t> extended = read({m_size - (2 * g_labelSize), g_labelSize});
					if (std::equal(g_extendedMagic.begin(), g_extendedMagic.end(), extended.begin()))
						contents = {number(extended, 8, 8), number(extended, 16, 8)};
				}
				readContents(contents, number(label, 10, 2) * 1024);
				nameProperties();
			}

			File file()
			{
				for (const auto& [object, properties] : m_objects)
				{
					static_cast<void>(properties);
					if (const std::string id = bytesOf(object, "OMFI:MOBJ:MobID"); !id.empty())
						m_mobs.emplace(id, object);
					if (const std::string id = bytesOf(object, "OMFI:MDAT:MobID"); !id.empty())
						m_mediaData.emplace(id, object);
				}
				for (const auto& [object, properties] : m_objects)
				{
					static_cast<void>(properties);
					if (!is(object, "CMOB"))
						continue;
					for (const uint32_t slot : references(object, "OMFI:MOBJ:Slots"))
					{
						const uint32_t description = reference(slot, "OMFI:MSLT:TrackDesc");
						if (description == 0)
							continue; // not a track of the composition, such as a slot for an effect
						const uint32_t segment = reference(slot, "OMFI:MSLT:Segment");
						Track track;
						track.name = text(description, "OMFI:TRKD:TrackName");
						const std::string kind = text(reference(segment, "OMFI:CPNT:DataKind"), "OMFI:DDEF:DataKindID");
						track.kind = "other";
						if (kind.find("Sound") != std::string::npos)
							track.kind = "audio";
						else if (kind.find("Picture") != std::string::npos)
							track.kind = "video";
						if (track.kind == "audio")
						{
							double position = 0.0;
							walk(segment, rate(slot), position, track.clips, 0);
						}
						m_file.tracks.push_back(std::move(track));
					}
				}
				// Then the audio media files that no clip plays, for Import All Media Files.
				for (const auto& [object, properties] : m_objects)
				{
					static_cast<void>(properties);
					if (!is(object, "SMOB"))
						continue;
					for (const uint32_t slot : references(object, "OMFI:MOBJ:Slots"))
						if (text(reference(reference(slot, "OMFI:MSLT:Segment"), "OMFI:CPNT:DataKind"),
								"OMFI:DDEF:DataKindID")
								.find("Sound") != std::string::npos)
						{
							mediaOf(object);
							break;
						}
				}
				return std::move(m_file);
			}

		private:
			std::vector<uint8_t> read(const Piece& piece)
			{
				if (piece.offset > m_size || piece.length > m_size - piece.offset)
					throw Error("the OMF file is damaged: a value lies outside it");
				std::vector<uint8_t> bytes(static_cast<size_t>(piece.length));
				m_stream.seekg(static_cast<std::streamoff>(piece.offset));
				m_stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
				if (!m_stream)
					throw Error("can't read the OMF file");
				return bytes;
			}

			// An unsigned number of size bytes at at, in the file's byte order.
			uint64_t number(const std::vector<uint8_t>& bytes, size_t at, size_t size) const
			{
				if (at + size > bytes.size())
					throw Error("the OMF file is damaged: a value is too short");
				uint64_t value = 0;
				for (size_t i = 0; i < size; ++i)
					value = (value << 8) | bytes[m_bigEndian ? at + i : at + size - 1 - i];
				return value;
			}

			// The table of contents: a list of entries, each a code and its operands, which say which object, property
			// and type the values that follow belong to. It is written in blocks; an entry that doesn't fit into what
			// is left of a block goes into the next one, and the rest of the block is padding.
			void readContents(const Piece& contents, uint64_t blockSize)
			{
				const std::vector<uint8_t> toc = read(contents);
				const size_t block = blockSize == 0 ? toc.size() : static_cast<size_t>(blockSize);
				uint32_t object = 0;
				uint32_t property = 0;
				uint32_t type = 0;
				uint32_t pendingReferenceList = 0; // for the next value; the Bento specification puts it before it
				Value* last = nullptr;             // the value that continued pieces and immediates belong to
				const auto flushPending = [&]()
				{
					if (pendingReferenceList != 0 && last != nullptr)
						last->referenceList = pendingReferenceList;
					pendingReferenceList = 0;
				};
				const auto add = [&](Value value) -> Value*
				{
					value.type = type;
					value.referenceList = pendingReferenceList;
					pendingReferenceList = 0;
					const auto [entry, added] = m_objects[object].emplace(property, std::move(value));
					return added ? &entry->second : nullptr;
				};
				for (size_t start = 0; start < toc.size(); start += block)
				{
					const size_t end = std::min(start + block, toc.size());
					size_t at = start;
					const auto take = [&](size_t size)
					{
						const uint64_t value = number(toc, at, size);
						at += size;
						return value;
					};
					while (at < end)
					{
						const uint8_t code = toc[at++];
						if (code == 0xFF)
							continue; // a filler
						const size_t left = end - at;
						if (code == 1 && left >= 12)
						{
							flushPending();
							object = static_cast<uint32_t>(take(4));
							property = static_cast<uint32_t>(take(4));
							type = static_cast<uint32_t>(take(4));
						}
						else if (code == 2 && left >= 8)
						{
							flushPending();
							property = static_cast<uint32_t>(take(4));
							type = static_cast<uint32_t>(take(4));
						}
						else if (code == 3 && left >= 4)
						{
							flushPending();
							type = static_cast<uint32_t>(take(4));
						}
						else if (code == 4 && left >= 4)
						{
							at += 4; // a generation number
						}
						else if ((code == 5 || code == 6) && left >= 8)
						{
							if (code == 6)
								flushPending();
							const Piece piece{take(4), take(4)};
							addPiece(code == 6, piece, last, add);
						}
						else if (((code == 7 || code == 8) && left >= 12) || ((code == 25 || code == 26) && left >= 16))
						{
							// An 8-byte offset and a 4-byte length (7 and 8), or an 8-byte one (25 and 26).
							const bool continued = code == 8 || code == 26;
							if (continued)
								flushPending();
							const uint64_t offset = take(8);
							const uint64_t length = take(code < 25 ? 4 : 8);
							addPiece(continued, Piece{offset, length}, last, add);
						}
						else if (code == 9)
						{
							last = add({});
						}
						else if (code >= 10 && code <= 14 && left >= 4)
						{
							// 1 to 4 bytes, from the first; 14 continues the last value with 4 more.
							const size_t size = code == 14 ? 4 : code - 9U;
							const std::vector<uint8_t> bytes(toc.begin() + static_cast<std::ptrdiff_t>(at),
								toc.begin() + static_cast<std::ptrdiff_t>(at + size));
							at += 4;
							if (code != 14)
							{
								Value value;
								value.immediate = bytes;
								last = add(std::move(value));
							}
							else if (last != nullptr)
							{
								last->immediate.insert(last->immediate.end(), bytes.begin(), bytes.end());
							}
						}
						else if (code == 15 && left >= 4)
						{
							pendingReferenceList = static_cast<uint32_t>(take(4));
						}
						else
						{
							break; // padding up to the next block
						}
					}
				}
				flushPending();
			}

			template <typename Add> static void addPiece(bool continued, const Piece& piece, Value*& last, Add& add)
			{
				if (!continued)
				{
					Value value;
					value.pieces.push_back(piece);
					last = add(std::move(value));
				}
				else if (last != nullptr)
				{
					last->pieces.push_back(piece);
				}
			}

			// Properties are numbered in the table of contents; the objects of those numbers have their names.
			void nameProperties()
			{
				std::map<uint32_t, std::string> names;
				for (auto& [object, properties] : m_objects)
					for (const uint32_t naming : {g_typeName, g_propertyName})
						if (const auto found = properties.find(naming); found != properties.end())
							names[object] = textOf(found->second);
				for (auto& [object, properties] : m_objects)
					for (auto& [property, value] : properties)
						if (const auto name = names.find(property); name != names.end())
							m_named[object].emplace(name->second, &value);
			}

			const Value* value(uint32_t object, const std::string& name) const
			{
				const auto properties = m_named.find(object);
				if (properties == m_named.end())
					return nullptr;
				const auto found = properties->second.find(name);
				return found == properties->second.end() ? nullptr : found->second;
			}

			std::vector<uint8_t> bytes(const Value& value)
			{
				std::vector<uint8_t> all = value.immediate;
				for (const Piece& piece : value.pieces)
				{
					if (piece.length > g_maxValueSize - all.size())
						throw Error("the OMF file is damaged: a value is too long");
					const std::vector<uint8_t> part = read(piece);
					all.insert(all.end(), part.begin(), part.end());
				}
				return all;
			}

			std::string textOf(const Value& value)
			{
				const std::vector<uint8_t> all = bytes(value);
				const auto end = std::find(all.begin(), all.end(), uint8_t{0});
				return {all.begin(), end};
			}

			// A string property, empty without one.
			std::string text(uint32_t object, const std::string& name)
			{
				const Value* found = value(object, name);
				return found == nullptr ? std::string() : textOf(*found);
			}

			// The raw bytes of a property, such as a mob's ID, empty without one.
			std::string bytesOf(uint32_t object, const std::string& name)
			{
				const Value* found = value(object, name);
				if (found == nullptr)
					return {};
				const std::vector<uint8_t> all = bytes(*found);
				return {all.begin(), all.end()};
			}

			// A signed integer property of 1, 2, 4 or 8 bytes, such as a length or position.
			std::optional<int64_t> integer(uint32_t object, const std::string& name)
			{
				const Value* found = value(object, name);
				if (found == nullptr)
					return std::nullopt;
				const std::vector<uint8_t> all = bytes(*found);
				const size_t size = all.size();
				if (size != 1 && size != 2 && size != 4 && size != 8)
					return std::nullopt;
				const uint64_t raw = number(all, 0, size);
				const auto shift = static_cast<unsigned>(64 - (size * 8));
				return static_cast<int64_t>(raw << shift) >> shift; // sign extended
			}

			// A mob slot's edit rate, the units per second its lengths and positions count in.
			double rate(uint32_t slot)
			{
				const Value* found = value(slot, "OMFI:MSLT:EditRate");
				if (found == nullptr)
					throw Error("the OMF file is damaged: a track has no edit rate");
				const std::vector<uint8_t> all = bytes(*found);
				const auto numerator = static_cast<int32_t>(number(all, 0, 4));
				const auto denominator = static_cast<int32_t>(number(all, 4, 4));
				if (numerator <= 0 || denominator <= 0)
					throw Error("the OMF file is damaged: a track's edit rate isn't positive");
				return static_cast<double>(numerator) / denominator;
			}

			// The class of an object: 4 letters, which some files store in reverse order.
			bool is(uint32_t object, const char* type)
			{
				std::string found = bytesOf(object, "OMFI:OOBJ:ObjClass");
				if (found == type)
					return true;
				std::reverse(found.begin(), found.end());
				return found == type;
			}

			// An object a reference of object points to: references are keys into a list of the object's (or of the
			// object its reference list is in), pairs of 4-byte numbers, a key and an object. Files written by the
			// OMF Toolkit use the object as the key, so a key that is an object stands for itself.
			uint32_t resolve(uint32_t object, uint32_t key)
			{
				const auto properties = m_objects.find(object);
				if (properties != m_objects.end())
				{
					std::vector<const Value*> lists;
					for (const auto& [property, value] : properties->second)
					{
						if (value.type == g_referenceData)
							lists.push_back(&value);
						if (value.referenceList != 0 && m_objects.count(value.referenceList) != 0)
							for (const auto& [listProperty, listValue] : m_objects.at(value.referenceList))
								if (listValue.type == g_referenceData)
									lists.push_back(&listValue);
					}
					for (const Value* list : lists)
					{
						const std::vector<uint8_t> pairs = bytes(*list);
						for (size_t at = 0; at + 8 <= pairs.size(); at += 8)
						{
							const auto first = static_cast<uint32_t>(number(pairs, at, 4));
							const auto second = static_cast<uint32_t>(number(pairs, at + 4, 4));
							if (first == key && m_objects.count(second) != 0)
								return second;
							if (second == key && m_objects.count(first) != 0)
								return first;
						}
					}
				}
				return m_objects.count(key) != 0 ? key : 0;
			}

			uint32_t reference(uint32_t object, const std::string& name)
			{
				const Value* found = value(object, name);
				if (found == nullptr)
					return 0;
				const std::vector<uint8_t> all = bytes(*found);
				return all.size() == 4 ? resolve(object, static_cast<uint32_t>(number(all, 0, 4))) : 0;
			}

			// An array of references: a 16-bit count and the references, or the references alone.
			std::vector<uint32_t> references(uint32_t object, const std::string& name)
			{
				const Value* found = value(object, name);
				if (found == nullptr)
					return {};
				const std::vector<uint8_t> all = bytes(*found);
				const size_t start = all.size() % 4 == 2 ? 2 : 0;
				std::vector<uint32_t> objects;
				for (size_t at = start; at + 4 <= all.size(); at += 4)
					if (const uint32_t target = resolve(object, static_cast<uint32_t>(number(all, at, 4))); target != 0)
						objects.push_back(target);
				return objects;
			}

			double length(uint32_t component, double editRate)
			{
				return static_cast<double>(integer(component, "OMFI:CPNT:Length").value_or(0)) / editRate;
			}

			// Adds the clips of a track's segment from position on and moves position to its end. Transitions overlap
			// the components around them; fillers and what isn't audio only take time.
			void walk(uint32_t segment, double editRate, double& position, std::vector<Clip>& clips, int depth)
			{
				if (depth > g_maxDepth)
					throw Error("the OMF file is damaged: its clips refer to each other in a loop");
				const double duration = length(segment, editRate);
				if (is(segment, "SEQU"))
				{
					for (const uint32_t component : references(segment, "OMFI:SEQU:Components"))
						walk(component, editRate, position, clips, depth + 1);
					return;
				}
				if (is(segment, "TRAN"))
				{
					position -= duration;
				}
				else if (is(segment, "SCLP"))
				{
					if (const std::optional<Source> source = sourceOf(segment, depth + 1); source)
					{
						Clip clip{position, duration, source->offset, source->media};
						const auto fade = [&](const char* name, double& length, bool& power)
						{
							const std::string prefix = std::string("OMFI:SCLP:Fade") + name;
							const int64_t type = integer(segment, prefix + "Type").value_or(1);
							if (type != 0) // FadeNone
								length =
									static_cast<double>(integer(segment, prefix + "Length").value_or(0)) / editRate;
							power = type == 2; // FadeLinearPower
						};
						fade("In", clip.fadeIn, clip.fadeInPower);
						fade("Out", clip.fadeOut, clip.fadeOutPower);
						clips.push_back(clip);
					}
					position += duration;
				}
				else
				{
					// A nested scope plays its last segment, an effect its input (argument -1), such as a clip
					// with its volume.
					uint32_t inner = 0;
					if (is(segment, "NEST"))
					{
						const std::vector<uint32_t> nested = references(segment, "OMFI:NEST:Slots");
						inner = nested.empty() ? 0 : nested.back();
					}
					else if (is(segment, "EFFE"))
					{
						for (const uint32_t slot : references(segment, "OMFI:EFFE:EffectSlots"))
							if (integer(slot, "OMFI:ESLT:ArgID") == -1)
								inner = reference(slot, "OMFI:ESLT:ArgValue");
					}
					else if (is(segment, "SLCT"))
					{
						inner = selectedOf(segment);
					}
					double start = position;
					if (inner != 0)
						walk(inner, editRate, start, clips, depth + 1);
					position += duration;
				}
			}

			// What a source clip plays: the media of the mob it refers to, or what that mob's track plays there, down
			// the chain from master mobs to the file's source mob.
			std::optional<Source> sourceOf(uint32_t clip, int depth)
			{
				const auto mob = m_mobs.find(bytesOf(clip, "OMFI:SCLP:SourceID"));
				if (mob == m_mobs.end())
					return std::nullopt; // the end of the chain, or a source that isn't in the file
				const int64_t track = integer(clip, "OMFI:SCLP:SourceTrackID").value_or(0);
				const int64_t start = integer(clip, "OMFI:SCLP:StartTime")
										  .value_or(integer(clip, "OMFI:SCLP:SourcePosition").value_or(0));
				for (const uint32_t slot : references(mob->second, "OMFI:MOBJ:Slots"))
				{
					const uint32_t description = reference(slot, "OMFI:MSLT:TrackDesc");
					if (integer(description, "OMFI:TRKD:TrackID") != track)
						continue;
					const double at =
						static_cast<double>(start + integer(description, "OMFI:TRKD:Origin").value_or(0)) / rate(slot);
					if (const std::optional<size_t> media = mediaOf(mob->second); media)
						return Source{*media, at};
					return find(reference(slot, "OMFI:MSLT:Segment"), rate(slot), at, depth + 1);
				}
				return std::nullopt;
			}

			// A selector plays its selected alternate, or the first one if none is marked selected.
			uint32_t selectedOf(uint32_t selector)
			{
				if (const uint32_t selected = reference(selector, "OMFI:SLCT:Selected"); selected != 0)
					return selected;
				const std::vector<uint32_t> alternates = references(selector, "OMFI:SLCT:Alternates");
				return alternates.empty() ? 0 : alternates.front();
			}

			// What a segment plays at a time (in seconds) from its start.
			std::optional<Source> find(uint32_t segment, double editRate, double at, int depth)
			{
				if (depth > g_maxDepth)
					throw Error("the OMF file is damaged: its clips refer to each other in a loop");
				if (is(segment, "SCLP"))
				{
					std::optional<Source> source = sourceOf(segment, depth + 1);
					if (source)
						source->offset += at;
					return source;
				}
				if (is(segment, "SLCT"))
				{
					const uint32_t selected = selectedOf(segment);
					return selected == 0 ? std::nullopt : find(selected, editRate, at, depth + 1);
				}
				if (!is(segment, "SEQU"))
					return std::nullopt;
				double position = 0.0;
				for (const uint32_t component : references(segment, "OMFI:SEQU:Components"))
				{
					const double duration = length(component, editRate);
					if (is(component, "TRAN"))
					{
						position -= duration;
						continue;
					}
					if (at >= position && at < position + duration)
						return find(component, editRate, at - position, depth + 1);
					position += duration;
				}
				return std::nullopt;
			}

			// The media of a source mob that describes a file (one with a sample rate), added to the file's media
			// once. The OMF file contains its data if a media data object has the mob's ID.
			std::optional<size_t> mediaOf(uint32_t mob)
			{
				if (const auto known = m_mediaIndex.find(mob); known != m_mediaIndex.end())
					return known->second;
				const uint32_t description = reference(mob, "OMFI:SMOB:MediaDescription");
				if (value(description, "OMFI:MDFL:SampleRate") == nullptr)
					return std::nullopt;
				Media media;
				media.name = text(mob, "OMFI:MOBJ:Name");
				if (const auto data = m_mediaData.find(bytesOf(mob, "OMFI:MOBJ:MobID")); data != m_mediaData.end())
				{
					const bool wave = is(data->second, "WAVE");
					if (const Value* found = value(data->second, wave ? "OMFI:WAVE:Data" : "OMFI:AIFC:Data"); found)
					{
						media.embedded = found->pieces;
						media.extension = wave ? ".wav" : ".aif";
					}
				}
				// Path locators hold a path name; Mac locators hold a file name instead, such as OMFI:MACL:FileName.
				for (const uint32_t locator : references(description, "OMFI:MDES:Locator"))
					for (const auto& [name, found] : m_named[locator])
					{
						const bool pathName = name.size() >= 8 && name.compare(name.size() - 8, 8, "PathName") == 0;
						const bool fileName = name.size() >= 8 && name.compare(name.size() - 8, 8, "FileName") == 0;
						if (pathName || fileName)
							media.paths.push_back(textOf(*found));
					}
				m_file.media.push_back(std::move(media));
				m_mediaIndex.emplace(mob, m_file.media.size() - 1);
				return m_file.media.size() - 1;
			}

			std::ifstream m_stream;
			uint64_t m_size = 0;
			bool m_bigEndian = false;
			std::map<uint32_t, std::map<uint32_t, Value>> m_objects;         // by object, by property
			std::map<uint32_t, std::map<std::string, const Value*>> m_named; // by object, by property name
			std::map<std::string, uint32_t> m_mobs;                          // by mob ID
			std::map<std::string, uint32_t> m_mediaData;                     // by the ID of their mob
			std::map<uint32_t, size_t> m_mediaIndex;                         // source mob to File::media
			File m_file;
		};
	}

	File read(const fs::path& path)
	{
		return Reader(path).file();
	}

	void copyMedia(const fs::path& path, const Media& media, const fs::path& target)
	{
		std::ifstream in(path, std::ios::binary);
		std::ofstream out(target, std::ios::binary);
		if (!in || !out)
			throw Error("can't copy the media file " + media.name + " to " + target.u8string());
		std::vector<char> buffer(size_t{1} << 20);
		for (const Piece& piece : media.embedded)
		{
			in.seekg(static_cast<std::streamoff>(piece.offset));
			for (uint64_t left = piece.length; left > 0 && in;)
			{
				const auto size = static_cast<std::streamsize>(std::min<uint64_t>(left, buffer.size()));
				in.read(buffer.data(), size);
				out.write(buffer.data(), in.gcount());
				left -= static_cast<uint64_t>(in.gcount());
				if (in.gcount() != size)
					throw Error("the OMF file is damaged: the media file " + media.name + " lies outside it");
			}
		}
		if (!out.flush())
			throw Error("can't write " + target.u8string());
	}
}
