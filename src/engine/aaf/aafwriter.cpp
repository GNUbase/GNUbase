// SPDX-License-Identifier: GPL-3.0-or-later
// The AAF writer (#201). It builds the file's objects as a tree and turns each into a storage with a "properties"
// stream, as the reader (aaf.cpp) describes it. Next to the header with the mobs, the root holds the meta-dictionary
// with the definitions of the classes, properties and types used (aafdefinitions.h), and the "referenced properties"
// stream with the paths to the definitions that weak references name.
#include "engine/aaf/aafwriter.h"

#include "engine/aaf/aafdefinitions.h"
#include "engine/aaf/cfb.h"
#include "engine/aaf/cfbwriter.h"
#include "engine/engine.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gnubase::engine::aaf
{
	namespace
	{
		namespace fs = std::filesystem;
		using Bytes = std::vector<uint8_t>;
		using Id = std::array<uint8_t, 16>; // an AUID

		constexpr Id id(uint32_t d1, uint16_t d2, uint16_t d3, uint64_t d4)
		{
			Id out{static_cast<uint8_t>(d1), static_cast<uint8_t>(d1 >> 8), static_cast<uint8_t>(d1 >> 16),
				static_cast<uint8_t>(d1 >> 24), static_cast<uint8_t>(d2), static_cast<uint8_t>(d2 >> 8),
				static_cast<uint8_t>(d3), static_cast<uint8_t>(d3 >> 8)};
			for (size_t i = 0; i < 8; ++i)
				out[8 + i] = static_cast<uint8_t>(d4 >> (8 * (7 - i)));
			return out;
		}

		constexpr uint64_t g_classLabel = 0x060e2b3402060101;
		constexpr uint64_t g_propertyLabel = 0x060e2b3401010100; // and the property's version
		constexpr uint64_t g_typeLabel = 0x060e2b3401040101;

		constexpr Id classId(uint16_t code)
		{
			return code >= 0x0200 ? id(0x0d010101, code, 0, g_classLabel)
								  : id(0x0d010101, 0x0101, static_cast<uint16_t>(code << 8), g_classLabel);
		}
		constexpr Id typeId(uint32_t type)
		{
			return id(type, 0, 0, g_typeLabel);
		}
		constexpr Id propertyId(const PropertyDefinition& property)
		{
			return id(property.id1, property.id2, property.id3, g_propertyLabel | property.version);
		}

		// The kind of file, a binary AAF file with 4096-byte sectors, and the root storage's class.
		constexpr Id g_fileKind = id(0x0d010201, 0x0200, 0x0000, 0x060e2b3403020101);
		constexpr Id g_rootClass = id(0xb3b398a5, 0x1c90, 0x11d4, 0x8053080036210804);
		constexpr Id g_sound = id(0x01030202, 0x0200, 0x0000, 0x060e2b3404010101);
		constexpr Id g_timecode = id(0x01030201, 0x0100, 0x0000, 0x060e2b3404010101);
		constexpr Id g_gain = id(0x9d2ea894, 0x0968, 0x11d3, 0x8a380050040ef7d2);
		constexpr Id g_dissolve = id(0x0c3bea41, 0xfc05, 0x11d2, 0x8a290050040ef7d2);
		constexpr Id g_mixdown = id(0x8d896ad0, 0x2261, 0x11d3, 0x8a4c0050040ef7d2);
		constexpr Id g_amplitude = id(0xe4962321, 0x2267, 0x11d3, 0x8a4c0050040ef7d2);
		constexpr Id g_linear = id(0x5b6c85a4, 0x0ede, 0x11d3, 0x80a9006008143e6f);
		constexpr Id g_inAaf = id(0x4313b571, 0xd8ba, 0x11d2, 0x809b006008143e6f);    // where the essence is: in the
		constexpr Id g_external = id(0x4313b572, 0xd8ba, 0x11d2, 0x809b006008143e6f); // AAF file or in its own
		constexpr Id g_topLevel = id(0x0d010102, 0x0101, 0x0700, 0x060e2b3404010101); // the usage of the composition
		constexpr Id g_product = id(0x6d0a1f42, 0x5b87, 0x4c0e, 0x9a3b51d7e2c4806f);  // this program

		// How a property's value is stored.
		constexpr uint16_t g_data = 0x82;
		constexpr uint16_t g_stream = 0x42;
		constexpr uint16_t g_strongReference = 0x22;
		constexpr uint16_t g_strongVector = 0x32;
		constexpr uint16_t g_strongSet = 0x3a;
		constexpr uint16_t g_weakReference = 0x02;
		constexpr uint16_t g_weakVector = 0x12;
		constexpr uint16_t g_weakSet = 0x1a;

		// The sets of definitions that weak references name objects of: the path of properties to each from the root,
		// and the property that is its objects' key. A weak reference has the index of its set here.
		struct Target
		{
			std::array<uint16_t, 3> path;
			uint16_t key;
		};
		constexpr std::array<Target, 7> g_targets = {{{{0x0001, 0x0003, 0}, 0x0005}, {{0x0001, 0x0004, 0}, 0x0005},
			{{0x0002, 0x3b04, 0x2605}, 0x1b01}, {{0x0002, 0x3b04, 0x2604}, 0x1b01}, {{0x0002, 0x3b04, 0x2603}, 0x1b01},
			{{0x0002, 0x3b04, 0x2609}, 0x1b01}, {{0x0002, 0x3b04, 0x2608}, 0x1b01}}};
		enum class Set : uint8_t
		{
			Classes,
			Types,
			Data,
			Parameters,
			Operations,
			Interpolations,
			Containers
		};

		void put(Bytes& bytes, uint64_t value, size_t size)
		{
			for (size_t i = 0; i < size; ++i)
				bytes.push_back(static_cast<uint8_t>(value >> (8 * i)));
		}

		template <typename Range> void append(Bytes& bytes, const Range& more)
		{
			bytes.insert(bytes.end(), more.begin(), more.end());
		}

		template <typename Range> Bytes bytesOf(const Range& range)
		{
			return Bytes(range.begin(), range.end());
		}

		// UTF-8 as UTF-16 with a null at the end.
		void putText(Bytes& bytes, const std::string& text)
		{
			for (size_t i = 0; i < text.size();)
			{
				const auto lead = static_cast<unsigned char>(text[i++]);
				uint32_t code = lead;
				int more = 0;
				if (lead >= 0xc0)
				{
					more = 1;
					if (lead >= 0xe0)
						more = lead >= 0xf0 ? 3 : 2;
					code = lead & (0x3fU >> static_cast<unsigned>(more));
				}
				for (; more > 0 && i < text.size(); --more)
					code = (code << 6U) | (static_cast<unsigned char>(text[i++]) & 0x3fU);
				if (code >= 0x10000)
				{
					put(bytes, 0xd800 + ((code - 0x10000) >> 10U), 2);
					put(bytes, 0xdc00 + ((code - 0x10000) & 0x3ffU), 2);
				}
				else
				{
					put(bytes, code, 2);
				}
			}
			put(bytes, 0, 2);
		}

		Bytes textOf(const std::string& text)
		{
			Bytes bytes;
			putText(bytes, text);
			return bytes;
		}

		Bytes weakReference(Set set, const Id& key)
		{
			Bytes bytes;
			put(bytes, static_cast<uint64_t>(set), 2);
			put(bytes, g_targets.at(static_cast<size_t>(set)).key, 2);
			put(bytes, key.size(), 1);
			append(bytes, key);
			return bytes;
		}

		// A value that says its type: here a Rational, near value, which is at most 4 (a gain of 12 dB).
		Bytes indirect(double value)
		{
			constexpr int32_t denominator = 1 << 28;
			Bytes bytes{'L'};
			append(bytes, typeId(0x03010100));
			put(bytes, static_cast<uint64_t>(std::llround(value * denominator)), 4);
			put(bytes, denominator, 4);
			return bytes;
		}

		// An object of the file: a storage with its properties.
		struct Object
		{
			struct Property
			{
				uint16_t pid = 0;
				uint16_t form = g_data;
				Bytes value;                   // of data and weak references; a weak set's or vector's index
				std::vector<Object*> children; // of strong references
				uint16_t key = 0;              // a strong set's: the property of its objects that is their key
				fs::path file;                 // a stream's
			};

			Id type{};
			std::vector<Property> properties;

			void data(uint16_t pid, Bytes value) { properties.push_back({pid, g_data, std::move(value), {}, 0, {}}); }
			void integer(uint16_t pid, int64_t value, size_t size)
			{
				Bytes bytes;
				put(bytes, static_cast<uint64_t>(value), size);
				data(pid, std::move(bytes));
			}
			void rational(uint16_t pid, int32_t numerator, int32_t denominator)
			{
				Bytes bytes;
				put(bytes, static_cast<uint32_t>(numerator), 4);
				put(bytes, static_cast<uint32_t>(denominator), 4);
				data(pid, std::move(bytes));
			}
			void text(uint16_t pid, const std::string& value) { data(pid, textOf(value)); }
			void weak(uint16_t pid, Set set, const Id& key)
			{
				properties.push_back({pid, g_weakReference, weakReference(set, key), {}, 0, {}});
			}
			void child(uint16_t pid, Object& object)
			{
				properties.push_back({pid, g_strongReference, {}, {&object}, 0, {}});
			}
			void children(uint16_t pid, std::vector<Object*> objects)
			{
				properties.push_back({pid, g_strongVector, {}, std::move(objects), 0, {}});
			}
			void set(uint16_t pid, uint16_t key, std::vector<Object*> objects)
			{
				properties.push_back({pid, g_strongSet, {}, std::move(objects), key, {}});
			}
			// A vector, or with form g_weakSet a set, of weak references.
			void weakList(uint16_t pid, uint16_t form, Set set, const std::vector<Id>& keys)
			{
				Bytes index;
				put(index, keys.size(), 4);
				const Bytes prefix = weakReference(set, {});
				index.insert(index.end(), prefix.begin(), prefix.begin() + 5); // the set, its key and the key's size
				for (const Id& key : keys)
					append(index, key);
				properties.push_back({pid, form, std::move(index), {}, 0, {}});
			}
		};

		// The name of a property's storage or stream, as other applications write it: the property's name, shortened
		// to leave room for the key of a collection's element, and its id.
		std::string storageName(uint16_t pid, bool collection)
		{
			std::string name = pid == 0x0001 ? "MetaDictionary" : "Header"; // the root's, which has no definition
			for (const PropertyDefinition& each : g_properties)
				if (each.pid == pid)
					name = each.name;
			if (collection && name.size() > 16)
				name = name.substr(0, 8) + "-" + name.substr(name.size() - 7);
			std::array<char, 8> suffix{};
			std::snprintf(suffix.data(), suffix.size(), "-%x", static_cast<unsigned>(pid));
			return name + suffix.data();
		}

		// Adds the storage of an object, with the streams and storages in it, to entries.
		void addStorage(std::vector<cfb::Entry>& entries, size_t storage, const Object& object)
		{
			const auto add = [&entries, storage](std::string name, bool isStorage)
			{
				cfb::Entry entry;
				entry.name = std::move(name);
				entry.storage = isStorage;
				entries.push_back(std::move(entry));
				entries[storage].children.push_back(entries.size() - 1);
				return entries.size() - 1;
			};
			entries[storage].clsid = object.type;
			Bytes index{'L', 0x20};
			put(index, object.properties.size(), 2);
			Bytes values;
			for (const Object::Property& property : object.properties)
			{
				const bool collection = property.form == g_strongVector || property.form == g_strongSet ||
					property.form == g_weakVector || property.form == g_weakSet;
				const std::string name = storageName(property.pid, collection);
				Bytes value;
				if (property.form == g_data || property.form == g_weakReference)
				{
					value = property.value;
				}
				else
				{
					if (property.form == g_stream)
						value.push_back(0x55); // the stream's byte order: not specified
					append(value, textOf(name));
				}
				if (value.size() > std::numeric_limits<uint16_t>::max())
					throw cfb::Error("an AAF file can't hold a name or value of more than 65535 bytes");
				put(index, property.pid, 2);
				put(index, property.form, 2);
				put(index, value.size(), 2);
				append(values, value);
				if (property.form == g_stream)
				{
					const size_t stream = add(name, false);
					entries[stream].file = property.file;
				}
				else if (property.form == g_strongReference)
				{
					addStorage(entries, add(name, true), *property.children.front());
				}
				else if (collection)
				{
					Bytes list = property.value;
					const size_t count = property.children.size();
					if (property.form == g_strongVector || property.form == g_strongSet)
					{
						put(list, count, 4);
						put(list, count, 4); // the first free key, and the last one
						put(list, 0xffffffff, 4);
					}
					for (size_t i = 0; i < count; ++i)
					{
						const Object& child = *property.children[i];
						if (property.form == g_strongSet)
						{
							const auto key = std::find_if(child.properties.begin(), child.properties.end(),
								[&property](const Object::Property& each) { return each.pid == property.key; });
							if (i == 0)
							{
								put(list, property.key, 2);
								put(list, key->value.size(), 1);
							}
							put(list, i, 4);
							put(list, 1, 4); // the number of references, which nobody reads
							append(list, key->value);
						}
						else
						{
							put(list, i, 4);
						}
						std::array<char, 12> suffix{};
						std::snprintf(suffix.data(), suffix.size(), "{%x}", static_cast<unsigned>(i));
						addStorage(entries, add(name + suffix.data(), true), child);
					}
					const size_t stream = add(name + " index", false);
					entries[stream].bytes = std::move(list);
				}
			}
			append(index, values);
			const size_t properties = add("properties", false);
			entries[properties].bytes = std::move(index);
		}

		// The words of a definition's details, "name=value name=value".
		std::vector<std::pair<std::string, std::string>> detailsOf(std::string_view details)
		{
			std::vector<std::pair<std::string, std::string>> words;
			while (!details.empty())
			{
				const size_t end = std::min(details.find(' '), details.size());
				const std::string_view word = details.substr(0, end);
				const size_t equals = word.find('=');
				words.emplace_back(word.substr(0, equals), word.substr(equals + 1));
				details.remove_prefix(std::min(end + 1, details.size()));
			}
			return words;
		}

		// The file being built: its objects and what they have in common.
		class Builder
		{
		public:
			explicit Builder(const omf::Export& contents) : m_contents(contents)
			{
				std::random_device random;
				for (size_t i = 0; i < m_run.size(); i += 4)
				{
					const uint32_t value = random();
					for (size_t b = 0; b < 4; ++b)
						m_run[i + b] = static_cast<uint8_t>(value >> (8 * b));
				}
				const std::time_t now = std::time(nullptr);
				std::tm utc{};
#ifdef _WIN32
				gmtime_s(&utc, &now);
#else
				gmtime_r(&now, &utc);
#endif
				put(m_now, static_cast<uint64_t>(utc.tm_year) + 1900, 2);
				for (const int part : {utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec, 0})
					put(m_now, static_cast<uint64_t>(part), 1);
			}

			std::vector<cfb::Entry> build()
			{
				Object root;
				root.type = g_rootClass;
				root.child(0x0001, metaDictionary());
				root.child(0x0002, header());
				std::vector<cfb::Entry> entries(2);
				entries[0].name = "Root Entry";
				entries[0].storage = true;
				entries[0].children = {1};
				// The paths of the weak references' targets, each ended by a zero.
				entries[1].name = "referenced properties";
				size_t length = 0;
				Bytes paths;
				for (const Target& target : g_targets)
				{
					for (const uint16_t pid : target.path)
						if (pid != 0)
						{
							put(paths, pid, 2);
							++length;
						}
					put(paths, 0, 2);
					++length;
				}
				entries[1].bytes = {'L'};
				put(entries[1].bytes, g_targets.size(), 2);
				put(entries[1].bytes, length, 4);
				append(entries[1].bytes, paths);
				addStorage(entries, 0, root);
				return entries;
			}

		private:
			Object& add(uint16_t code)
			{
				m_objects.emplace_back().type = classId(code);
				return m_objects.back();
			}

			Object& metaDictionary()
			{
				std::vector<Object*> classes;
				for (const ClassDefinition& each : g_classes)
				{
					Object& definition = add(0x0201);
					definition.text(0x0006, each.name);
					definition.data(0x0005, bytesOf(classId(each.code)));
					definition.integer(0x000a, each.concrete ? 1 : 0, 1);
					definition.weak(0x0008, Set::Classes, classId(each.parent));
					std::vector<Object*> properties;
					for (const PropertyDefinition& property : g_properties)
					{
						if (property.owner != each.code)
							continue;
						Object& object = add(0x0202);
						object.text(0x0006, property.name);
						object.integer(0x000c, property.optional ? 1 : 0, 1);
						object.integer(0x000e, property.unique ? 1 : 0, 1);
						object.integer(0x000d, property.pid, 2);
						object.data(0x0005, bytesOf(propertyId(property)));
						object.data(0x000b, bytesOf(typeId(property.type)));
						properties.push_back(&object);
					}
					if (!properties.empty())
						definition.set(0x0009, 0x0005, std::move(properties));
					classes.push_back(&definition);
				}
				std::vector<Object*> types;
				types.reserve(std::size(g_types));
				for (const TypeDefinition& each : g_types)
					types.push_back(&typeDefinition(each));
				Object& dictionary = add(0x0225);
				dictionary.set(0x0003, 0x0005, std::move(classes));
				dictionary.set(0x0004, 0x0005, std::move(types));
				return dictionary;
			}

			Object& typeDefinition(const TypeDefinition& type)
			{
				Object& object = add(static_cast<uint16_t>(0x0200 | static_cast<uint16_t>(type.kind)));
				object.text(0x0006, type.name);
				object.data(0x0005, bytesOf(typeId(type.id)));
				const Id target = typeId(type.target);
				Bytes names;
				Bytes values;
				for (const auto& [name, value] : detailsOf(type.details))
				{
					putText(names, name);
					if (type.kind == TypeKind::Enumeration)
						put(values, std::strtoull(value.c_str(), nullptr, 10), 8);
					else if (type.kind == TypeKind::ExtendibleEnumeration)
						append(values, usage(value));
				}
				switch (type.kind)
				{
				case TypeKind::Integer:
					object.integer(0x000f, type.count, 1);
					object.integer(0x0010, type.target, 1);
					break;
				case TypeKind::StrongReference:
					object.weak(0x0011, Set::Classes, classId(static_cast<uint16_t>(type.target)));
					break;
				case TypeKind::WeakReference:
					object.weak(0x0012, Set::Classes, classId(static_cast<uint16_t>(type.target)));
					object.data(0x0013, targetPath(type.target));
					break;
				case TypeKind::Enumeration:
					object.weak(0x0014, Set::Types, target);
					object.data(0x0015, std::move(names));
					object.data(0x0016, std::move(values));
					break;
				case TypeKind::FixedArray:
					object.weak(0x0017, Set::Types, target);
					object.integer(0x0018, type.count, 4);
					break;
				case TypeKind::VariableArray:
					object.weak(0x0019, Set::Types, target);
					break;
				case TypeKind::Set:
					object.weak(0x001a, Set::Types, target);
					break;
				case TypeKind::String:
					object.weak(0x001b, Set::Types, target);
					break;
				case TypeKind::Record:
				{
					std::vector<Id> members;
					for (const auto& [name, value] : detailsOf(type.details))
						members.push_back(typeId(static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 16))));
					object.weakList(0x001c, g_weakVector, Set::Types, members);
					object.data(0x001d, std::move(names));
					break;
				}
				case TypeKind::Rename:
					object.weak(0x001e, Set::Types, target);
					break;
				case TypeKind::ExtendibleEnumeration:
					object.data(0x001f, std::move(names));
					object.data(0x0020, std::move(values));
					break;
				case TypeKind::Stream:
				case TypeKind::Indirect:
				case TypeKind::Character:
					break;
				}
				return object;
			}

			// An id of the usage codes, which differ in their third part.
			static Id usage(const std::string& part)
			{
				return id(0x0d010102, 0x0101, static_cast<uint16_t>(std::strtoul(part.c_str(), nullptr, 16)),
					0x060e2b3404010101);
			}

			// The ids of the properties that lead to the set with the definitions of a class.
			static Bytes targetPath(uint32_t code)
			{
				constexpr uint64_t label = g_propertyLabel | 2U;
				Bytes path;
				if (code >= 0x0200) // the meta-dictionary's classes or types
				{
					append(path, id(0x0d010301, 0x0101, 0x0100, label));
					append(path, id(0x06010107, code == 0x0201 ? 0x0700 : 0x0800, 0, label));
					return path;
				}
				append(path, id(0x0d010301, 0x0102, 0x0100, label));
				append(path, id(0x06010104, 0x0202, 0, label));
				uint16_t set = 0x0509; // the interpolations'
				switch (code)
				{
				case 0x1b:
					set = 0x0505;
					break;
				case 0x1c:
					set = 0x0503;
					break;
				case 0x1d:
					set = 0x0504;
					break;
				case 0x20:
					set = 0x0508;
					break;
				default:
					break;
				}
				append(path, id(0x06010104, set, 0, label));
				return path;
			}

			Object& header()
			{
				Object& identification = add(0x30);
				identification.text(0x3c01, "Kuhbeat");
				identification.text(0x3c02, "Kuhbeat");
				identification.text(0x3c04, version());
				identification.data(0x3c05, bytesOf(g_product));
				identification.data(0x3c06, m_now);
				identification.data(0x3c09, bytesOf(m_run));

				Object& object = add(0x2f);
				object.data(0x3b01, {'I', 'I'}); // little-endian
				object.data(0x3b02, m_now);
				object.data(0x3b05, {1, 2}); // the format's version
				object.integer(0x3b07, 1, 4);
				object.children(0x3b06, {&identification});
				object.child(0x3b04, dictionary());
				object.child(0x3b03, content());
				return object;
			}

			Object& definition(uint16_t code, const char* name, const Id& key)
			{
				Object& object = add(code);
				object.data(0x1b01, bytesOf(key));
				object.text(0x1b02, name);
				return object;
			}

			Object& dictionary()
			{
				Object& amplitude = definition(0x1d, "ParameterDef_Amplitude", g_amplitude);
				amplitude.weak(0x1f01, Set::Types, typeId(0x03010100)); // a Rational
				const auto operation = [this](const char* name, const Id& key)
				{
					Object& object = definition(0x1c, name, key);
					object.weak(0x1e01, Set::Data, g_sound);
					object.integer(0x1e07, 1, 4); // the number of inputs, as other applications write it
					return &object;
				};
				Object* gain = operation("OperationDef_MonoAudioGain", g_gain);
				gain->weakList(0x1e09, g_weakSet, Set::Parameters, {g_amplitude});
				Object& object = add(0x22);
				object.set(0x2603, 0x1b01,
					{gain, operation("OperationDef_MonoAudioDissolve", g_dissolve),
						operation("OperationDef_MonoAudioMixdown", g_mixdown)});
				object.set(0x2604, 0x1b01, {&amplitude});
				object.set(0x2605, 0x1b01,
					{&definition(0x1b, "DataDef_Sound", g_sound), &definition(0x1b, "DataDef_Timecode", g_timecode)});
				object.set(0x2608, 0x1b01,
					{&definition(0x20, "ContainerDef_AAF", g_inAaf),
						&definition(0x20, "ContainerDef_External", g_external)});
				object.set(0x2609, 0x1b01, {&definition(0x21, "InterpolationDef_Linear", g_linear)});
				return object;
			}

			// A mob's id names it across files: a label, and 16 random bytes for each export with the mob's number.
			Bytes mobId(size_t number) const
			{
				Bytes bytes{0x06, 0x0a, 0x2b, 0x34, 0x01, 0x01, 0x01, 0x05, 0x01, 0x01, 0x0f, 0x20, 0x13, 0, 0, 0};
				Id material = m_run;
				for (size_t i = 0; i < 4; ++i)
					material[i] = static_cast<uint8_t>(number >> (8 * i));
				append(bytes, material);
				return bytes;
			}
			// The mobs' numbers: the composition's, then the sources' master mobs and the media's source mobs.
			static size_t masterNumber(size_t source) { return source + 1; }
			size_t mediaNumber(size_t media) const { return m_contents.sources.size() + media + 1; }

			Object& mob(uint16_t code, size_t number, const std::string& name, std::vector<Object*> slots)
			{
				Object& object = add(code);
				object.data(0x4401, mobId(number));
				if (!name.empty())
					object.text(0x4402, name);
				object.children(0x4403, std::move(slots));
				object.data(0x4404, m_now);
				object.data(0x4405, m_now);
				return object;
			}

			Object& slot(size_t number, const std::string& name, int32_t rate, Object& segment, int32_t denominator = 1)
			{
				Object& object = add(0x3b);
				object.integer(0x4801, static_cast<int64_t>(number), 4);
				if (!name.empty())
					object.text(0x4802, name);
				object.integer(0x4804, static_cast<int64_t>(number), 4);
				object.child(0x4803, segment);
				object.rational(0x4b01, rate, denominator);
				object.integer(0x4b02, 0, 8);
				return object;
			}

			Object& component(uint16_t code, int64_t length, const Id& kind = g_sound)
			{
				Object& object = add(code);
				object.weak(0x0201, Set::Data, kind);
				object.integer(0x0202, length, 8);
				return object;
			}

			// A clip of the first slot of a mob, or of the original source.
			Object& sourceClip(Bytes mob, int64_t offset, int64_t length)
			{
				Object& object = component(0x11, length);
				object.integer(0x1201, offset, 8);
				object.integer(0x1102, mob.empty() ? 0 : 1, 4);
				mob.resize(32);
				object.data(0x1101, std::move(mob));
				return object;
			}

			Object& operationGroup(const Id& operation, int64_t length)
			{
				Object& object = component(0x0a, length);
				object.weak(0x0b01, Set::Operations, operation);
				return object;
			}

			Object& content()
			{
				std::vector<Object*> mobs{&composition()};
				const auto rate = static_cast<int32_t>(std::lround(m_contents.sampleRate));
				for (size_t i = 0; i < m_contents.sources.size(); ++i)
				{
					const omf::Export::Source& source = m_contents.sources[i];
					const omf::Export::Media& media = m_contents.media.at(source.media);
					// The master mob's slot counts at the project's rate, as the clips that refer to it do.
					const int64_t length =
						std::llround(static_cast<double>(media.length) * m_contents.sampleRate / media.sampleRate);
					mobs.push_back(&mob(0x36, masterNumber(i), source.name,
						{&slot(1, "", rate, sourceClip(mobId(mediaNumber(source.media)), 0, length))}));
				}
				std::vector<Object*> essence;
				for (size_t i = 0; i < m_contents.media.size(); ++i)
				{
					const omf::Export::Media& media = m_contents.media[i];
					mobs.push_back(&sourceMob(media, mediaNumber(i)));
					if (!media.embedded)
						continue;
					essence.push_back(&add(0x23));
					essence.back()->data(0x2701, mobId(mediaNumber(i)));
					essence.back()->properties.push_back({0x2702, g_stream, {}, {}, 0, media.file});
				}
				Object& storage = add(0x18);
				storage.set(0x1901, 0x4401, std::move(mobs));
				if (!essence.empty())
					storage.set(0x1902, 0x2701, std::move(essence));
				return storage;
			}

			Object& sourceMob(const omf::Export::Media& media, size_t number)
			{
				const auto rate = static_cast<int32_t>(std::lround(media.sampleRate));
				Object& descriptor = add(media.aiff ? 0x26 : 0x2c);
				descriptor.rational(0x3001, rate, 1);
				descriptor.integer(0x3002, media.length, 8);
				descriptor.weak(0x3004, Set::Containers, media.embedded ? g_inAaf : g_external);
				descriptor.data(media.aiff ? 0x3101 : 0x3801, summaryOf(media));
				if (!media.embedded)
				{
					Object& locator = add(0x32);
					locator.text(0x4001, urlOf(media.file));
					descriptor.children(0x2f01, {&locator});
				}
				Object& object = mob(0x37, number, media.name, {&slot(1, "", rate, sourceClip({}, 0, media.length))});
				object.child(0x4701, descriptor);
				return object;
			}

			// A media file's header without the chunks that only describe it further, as a value has at most 64 KiB:
			// those that say how the samples are stored, and the start of the samples' chunk.
			static Bytes summaryOf(const omf::Export::Media& media)
			{
				constexpr size_t form = 12; // the file's form, size and type
				const Bytes& header = media.header;
				Bytes summary(
					header.begin(), header.begin() + static_cast<std::ptrdiff_t>(std::min(form, header.size())));
				for (size_t at = form; at + 8 <= header.size();)
				{
					const std::string chunk(header.begin() + static_cast<std::ptrdiff_t>(at),
						header.begin() + static_cast<std::ptrdiff_t>(at + 4));
					size_t size = 0; // big-endian in AIFF, little-endian in WAV
					for (size_t i = 0; i < 4; ++i)
						size |= size_t{header[at + (media.aiff ? 4 + i : 7 - i)]} << (8 * (3 - i));
					const size_t end = std::min(at + 8 + size + (size & 1U), header.size());
					if (chunk == "fmt " || chunk == "fact" || chunk == "ds64" || chunk == "data" || chunk == "FVER" ||
						chunk == "COMM" || chunk == "SSND")
						summary.insert(summary.end(), header.begin() + static_cast<std::ptrdiff_t>(at),
							header.begin() + static_cast<std::ptrdiff_t>(end));
					at = end;
				}
				return summary;
			}

			// The URL of a file, as other applications write it: file://localhost/C:/A%20file.wav.
			static std::string urlOf(const fs::path& file)
			{
				const std::string path = file.generic_u8string();
				// A network path keeps its server in the path: file:////server/share/file.wav.
				std::string url = path.compare(0, 2, "//") == 0 ? "file://" : "file://localhost";
				if (path.empty() || path.front() != '/')
					url += '/';
				for (const char c : path)
				{
					const auto byte = static_cast<unsigned char>(c);
					const bool plain = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
						(byte >= '0' && byte <= '9') || std::string_view("-._~/:").find(c) != std::string_view::npos;
					std::array<char, 4> escaped{};
					std::snprintf(escaped.data(), escaped.size(), "%%%02X", static_cast<unsigned>(byte));
					url += plain ? std::string(1, c) : std::string(escaped.data());
				}
				return url;
			}

			Object& composition()
			{
				std::vector<Object*> slots;
				slots.reserve(m_contents.tracks.size() + 1);
				const auto rate = static_cast<int32_t>(std::lround(m_contents.sampleRate));
				for (const omf::Export::Track& track : m_contents.tracks)
					slots.push_back(&slot(slots.size() + 1, track.name, rate, sequence(track)));
				const time::FrameRate& frames = m_contents.frameRate;
				Object& timecode = component(0x14, m_contents.frames, g_timecode);
				timecode.integer(0x1501, m_contents.startFrame, 8);
				timecode.integer(0x1502, frames.framesPerSecond, 2);
				timecode.integer(0x1503, frames.dropFrame ? 1 : 0, 1);
				slots.push_back(&slot(slots.size() + 1, "", frames.framesPerSecond * (frames.pullDown ? 1000 : 1),
					timecode, frames.pullDown ? 1001 : 1));
				Object& object = mob(0x35, 0, m_contents.name, std::move(slots));
				object.data(0x4408, bytesOf(g_topLevel));
				return object;
			}

			Object& sequence(const omf::Export::Track& track)
			{
				std::vector<Object*> components;
				int64_t at = 0;
				for (size_t i = 0; i < track.clips.size(); ++i)
				{
					const omf::Export::Clip& clip = track.clips[i];
					if (clip.position > at)
						components.push_back(&component(0x09, clip.position - at));
					if (clip.overlap > 0)
					{
						// A dissolve fades the clips itself; a mixdown plays both, with their own fades.
						Object& transition = component(0x17, clip.overlap);
						transition.child(0x1801, operationGroup(clip.dissolve ? g_dissolve : g_mixdown, clip.overlap));
						transition.integer(0x1802, clip.overlap / 2, 8);
						components.push_back(&transition);
					}
					const bool dissolvesOut = i + 1 < track.clips.size() && track.clips[i + 1].dissolve;
					components.push_back(&withGain(clip, clipOf(clip, dissolvesOut)));
					at = clip.position + clip.length;
				}
				Object& object = component(0x0f, track.length);
				object.children(0x1001, std::move(components));
				return object;
			}

			Object& clipOf(const omf::Export::Clip& clip, bool dissolvesOut)
			{
				Object& object = sourceClip(mobId(masterNumber(clip.source)), clip.offset, clip.length);
				const auto fade = [&object](const omf::Export::Fade& each, uint16_t length, uint16_t type)
				{
					if (each.length <= 0)
						return;
					object.integer(length, each.length, 8);
					object.integer(type, each.power ? 2 : 1, 1);
				};
				if (!clip.dissolve)
					fade(clip.fadeIn, 0x1202, 0x1203);
				if (!dissolvesOut)
					fade(clip.fadeOut, 0x1204, 0x1205);
				return object;
			}

			// The clip in an audio gain with its volume.
			Object& withGain(const omf::Export::Clip& clip, Object& segment)
			{
				if (clip.gain.empty())
					return segment;
				Object& parameter = add(clip.gain.size() == 1 ? 0x3d : 0x3e);
				parameter.data(0x4c01, bytesOf(g_amplitude));
				if (clip.gain.size() == 1)
				{
					parameter.data(0x4d01, indirect(clip.gain.front().second));
				}
				else
				{
					parameter.weak(0x4e01, Set::Interpolations, g_linear);
					std::vector<Object*> points;
					for (const auto& [part, gain] : clip.gain)
					{
						constexpr int32_t whole = 1 << 30;
						points.push_back(&add(0x19));
						points.back()->rational(0x1a03, static_cast<int32_t>(std::llround(part * whole)), whole);
						points.back()->data(0x1a02, indirect(gain));
					}
					parameter.children(0x4e02, std::move(points));
				}
				Object& group = operationGroup(g_gain, clip.length);
				group.children(0x0b02, {&segment});
				group.set(0x0b03, 0x4c01, {&parameter});
				return group;
			}

			const omf::Export& m_contents;
			std::deque<Object> m_objects; // which keeps references to them valid
			Id m_run{};                   // a random id of this export
			Bytes m_now;                  // a TimeStamp
		};
	}

	void write(const fs::path& path, const omf::Export& contents)
	{
		cfb::write(path, g_fileKind, Builder(contents).build());
	}
}
