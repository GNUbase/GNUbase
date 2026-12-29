// SPDX-License-Identifier: GPL-3.0-or-later
// The AAF reader (#201): an AAF file is a Compound File Binary container (src/engine/aaf/cfb.h) whose root storage
// holds the Header object, which holds the ContentStorage with the file's mobs and essence data. Every object is a
// storage whose "properties" stream indexes the object's properties by their ids, the values following the index; a
// contained object is a child storage named in the property's value, a collection an index stream that names its
// elements "<name>{<key>}". The ids of classes, properties, data and operation definitions are fixed by the
// format's meta-dictionary, so they are constants here; the file's own meta-dictionary only carries extensions.
// Written from the format's public specifications and checked against files the tests write and against files
// written by another implementation (tests/data, made with pyaaf2).
#include "engine/aaf/aaf.h"

#include "engine/aaf/cfb.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::aaf
{
	namespace
	{
		constexpr int g_maxDepth = 16; // clips that refer to clips, for files that loop

		// A class, property, data or operation definition's id, as the CLSID of a storage or a property's value: the
		// GUID in its binary form.
		constexpr std::array<uint8_t, 16> guid(uint32_t d1, uint16_t d2, uint16_t d3, std::array<uint8_t, 8> d4)
		{
			return {static_cast<uint8_t>(d1), static_cast<uint8_t>(d1 >> 8), static_cast<uint8_t>(d1 >> 16),
				static_cast<uint8_t>(d1 >> 24), static_cast<uint8_t>(d2), static_cast<uint8_t>(d2 >> 8),
				static_cast<uint8_t>(d3), static_cast<uint8_t>(d3 >> 8), d4[0], d4[1], d4[2], d4[3], d4[4], d4[5],
				d4[6], d4[7]};
		}
		constexpr std::array<uint8_t, 8> g_smpte = {0x06, 0x0e, 0x2b, 0x34, 0x02, 0x06, 0x01, 0x01};

		// Class ids.
		constexpr auto g_clsHeader = guid(0x0d010101, 0x0101, 0x2f00, g_smpte);
		constexpr auto g_clsContentStorage = guid(0x0d010101, 0x0101, 0x1800, g_smpte);
		constexpr auto g_clsCompositionMob = guid(0x0d010101, 0x0101, 0x3500, g_smpte);
		constexpr auto g_clsSourceMob = guid(0x0d010101, 0x0101, 0x3700, g_smpte);
		constexpr auto g_clsSequence = guid(0x0d010101, 0x0101, 0x0f00, g_smpte);
		constexpr auto g_clsSourceClip = guid(0x0d010101, 0x0101, 0x1100, g_smpte);
		constexpr auto g_clsTransition = guid(0x0d010101, 0x0101, 0x1700, g_smpte);
		constexpr auto g_clsOperationGroup = guid(0x0d010101, 0x0101, 0x0a00, g_smpte);
		constexpr auto g_clsSelector = guid(0x0d010101, 0x0101, 0x0e00, g_smpte);
		constexpr auto g_clsNestedScope = guid(0x0d010101, 0x0101, 0x0b00, g_smpte);
		constexpr auto g_clsTimecode = guid(0x0d010101, 0x0101, 0x1400, g_smpte);
		constexpr auto g_clsAifcDescriptor = guid(0x0d010101, 0x0101, 0x2600, g_smpte);
		constexpr auto g_clsNetworkLocator = guid(0x0d010101, 0x0101, 0x3200, g_smpte);
		constexpr auto g_clsTextLocator = guid(0x0d010101, 0x0101, 0x3300, g_smpte);

		// Data definitions, the AUIDs a component's DataDefinition refers to.
		constexpr auto g_dataSound = guid(0x01030202, 0x0200, 0x0000, {0x06, 0x0e, 0x2b, 0x34, 0x04, 0x01, 0x01, 0x01});
		constexpr auto g_dataPicture =
			guid(0x01030202, 0x0100, 0x0000, {0x06, 0x0e, 0x2b, 0x34, 0x04, 0x01, 0x01, 0x01});
		constexpr auto g_dataTimecode =
			guid(0x01030201, 0x0100, 0x0000, {0x06, 0x0e, 0x2b, 0x34, 0x04, 0x01, 0x01, 0x01});
		// The older ids that many files name sound, picture and timecode with.
		constexpr auto g_dataSoundOld =
			guid(0x78e1ebe1, 0x6cef, 0x11d2, {0x80, 0x7d, 0x00, 0x60, 0x08, 0x14, 0x3e, 0x6f});
		constexpr auto g_dataPictureOld =
			guid(0x6f3c8ce1, 0x6cef, 0x11d2, {0x80, 0x7d, 0x00, 0x60, 0x08, 0x14, 0x3e, 0x6f});
		constexpr auto g_dataTimecodeOld =
			guid(0x7f275e81, 0x77e5, 0x11d2, {0x80, 0x7f, 0x00, 0x60, 0x08, 0x14, 0x3e, 0x6f});

		// Operation definitions, the AUIDs an operation group's Operation refers to.
		constexpr auto g_opMonoAudioGain =
			guid(0x9d2ea894, 0x0968, 0x11d3, {0x8a, 0x38, 0x00, 0x50, 0x04, 0x0e, 0xf7, 0xd2});
		constexpr auto g_opStereoAudioGain =
			guid(0x9d2ea895, 0x0968, 0x11d3, {0x8a, 0x38, 0x00, 0x50, 0x04, 0x0e, 0xf7, 0xd2});
		constexpr auto g_opMonoAudioDissolve =
			guid(0x0c3bea41, 0xfc05, 0x11d2, {0x8a, 0x29, 0x00, 0x50, 0x04, 0x0e, 0xf7, 0xd2});
		constexpr auto g_opTwoParameterMonoAudioDissolve =
			guid(0x2311bd90, 0xb5da, 0x4285, {0xaa, 0x3a, 0x85, 0x52, 0x84, 0x87, 0x79, 0xb3});
		constexpr auto g_opStereoAudioDissolve =
			guid(0x0c3bea42, 0xfc05, 0x11d2, {0x8a, 0x29, 0x00, 0x50, 0x04, 0x0e, 0xf7, 0xd2});
		// An audio gain's parameter. ParameterDef_Level belongs to dissolves.
		constexpr auto g_paramAmplitude =
			guid(0xe4962321, 0x2267, 0x11d3, {0x8a, 0x4c, 0x00, 0x50, 0x04, 0x0e, 0xf7, 0xd2});

		// Property ids.
		constexpr uint16_t g_pidRootHeader = 0x0002;
		constexpr uint16_t g_pidComponentDataDefinition = 0x0201;
		constexpr uint16_t g_pidComponentLength = 0x0202;
		constexpr uint16_t g_pidSequenceComponents = 0x1001;
		constexpr uint16_t g_pidSourceId = 0x1101;
		constexpr uint16_t g_pidSourceMobSlotId = 0x1102;
		constexpr uint16_t g_pidStartTime = 0x1201;
		constexpr uint16_t g_pidFadeInLength = 0x1202;
		constexpr uint16_t g_pidFadeInType = 0x1203;
		constexpr uint16_t g_pidFadeOutLength = 0x1204;
		constexpr uint16_t g_pidFadeOutType = 0x1205;
		constexpr uint16_t g_pidTransitionOperationGroup = 0x1801;
		constexpr uint16_t g_pidOperationGroupOperation = 0x0b01;
		constexpr uint16_t g_pidOperationGroupInputSegments = 0x0b02;
		constexpr uint16_t g_pidOperationGroupParameters = 0x0b03;
		constexpr uint16_t g_pidSelectorSelected = 0x0f01;
		constexpr uint16_t g_pidSelectorAlternates = 0x0f02;
		constexpr uint16_t g_pidNestedScopeSlots = 0x0c01;
		constexpr uint16_t g_pidTimecodeStart = 0x1501;
		constexpr uint16_t g_pidTimecodeFps = 0x1502;
		constexpr uint16_t g_pidTimecodeDrop = 0x1503;
		constexpr uint16_t g_pidContentStorageMobs = 0x1901;
		constexpr uint16_t g_pidContentStorageEssenceData = 0x1902;
		constexpr uint16_t g_pidHeaderContent = 0x3b03;
		constexpr uint16_t g_pidMobId = 0x4401;
		constexpr uint16_t g_pidMobName = 0x4402;
		constexpr uint16_t g_pidMobSlots = 0x4403;
		constexpr uint16_t g_pidSourceMobEssenceDescription = 0x4701;
		constexpr uint16_t g_pidSlotId = 0x4801;
		constexpr uint16_t g_pidSlotName = 0x4802;
		constexpr uint16_t g_pidSlotSegment = 0x4803;
		constexpr uint16_t g_pidTimelineSlotEditRate = 0x4b01;
		constexpr uint16_t g_pidParameterDefinition = 0x4c01;
		constexpr uint16_t g_pidConstantValue = 0x4d01;
		constexpr uint16_t g_pidVaryingValuePointList = 0x4e02;
		constexpr uint16_t g_pidControlPointValue = 0x1a02;
		constexpr uint16_t g_pidControlPointTime = 0x1a03;
		constexpr uint16_t g_pidEssenceDataMobId = 0x2701;
		constexpr uint16_t g_pidEssenceDataData = 0x2702;
		constexpr uint16_t g_pidEssenceDescriptorLocator = 0x2f01;
		constexpr uint16_t g_pidFileDescriptorSampleRate = 0x3001;
		constexpr uint16_t g_pidNetworkLocatorUrl = 0x4001;
		constexpr uint16_t g_pidTextLocatorName = 0x4101;

		// Stored forms: how a property's value is stored.
		constexpr uint16_t g_sfDataStream = 0x42;            // a byte order byte and the name of a child stream
		constexpr uint16_t g_sfStrongObjectReference = 0x22; // the name of a child storage
		constexpr uint16_t g_sfStrongObjectReferenceVector = 0x32;
		constexpr uint16_t g_sfStrongObjectReferenceSet = 0x3a;
		constexpr uint16_t g_sfWeakObjectReference = 0x02; // a tag, the key's property id and size, and the key

		constexpr size_t g_maxPropertiesStream = 64u << 20; // a "properties" stream bigger than this is damage

		// Whether a weak reference's key is a definition's id.
		bool same(const std::vector<uint8_t>& bytes, const std::array<uint8_t, 16>& id)
		{
			return bytes.size() == id.size() && std::equal(bytes.begin(), bytes.end(), id.begin());
		}

		// Whether a data definition is sound, picture or timecode, by either its id.
		bool isSound(const std::vector<uint8_t>& data)
		{
			return same(data, g_dataSound) || same(data, g_dataSoundOld);
		}
		bool isPicture(const std::vector<uint8_t>& data)
		{
			return same(data, g_dataPicture) || same(data, g_dataPictureOld);
		}
		bool isTimecode(const std::vector<uint8_t>& data)
		{
			return same(data, g_dataTimecode) || same(data, g_dataTimecodeOld);
		}

		// A locator's URL as a file path: the scheme and a host such as "localhost" taken off, percent escapes like
		// %20 decoded, and the slash before a Windows drive letter removed.
		std::string urlPath(std::string url)
		{
			const size_t scheme = url.find("://");
			if (scheme != std::string::npos)
			{
				url.erase(0, scheme + 3);
				const size_t slash = url.find('/');
				if (slash != std::string::npos && slash > 0)
					url.erase(0, slash); // the host before the path
			}
			const auto hex = [](char c)
			{
				const auto digit = static_cast<unsigned char>(c);
				return static_cast<uint8_t>(std::isdigit(digit) ? digit - '0' : std::tolower(digit) - 'a' + 10);
			};
			std::string path;
			for (size_t i = 0; i < url.size(); ++i)
			{
				if (url[i] == '%' && i + 2 < url.size() && std::isxdigit(static_cast<unsigned char>(url[i + 1])) != 0 &&
					std::isxdigit(static_cast<unsigned char>(url[i + 2])) != 0)
				{
					path.push_back(static_cast<char>((hex(url[i + 1]) << 4) | hex(url[i + 2])));
					i += 2;
				}
				else
				{
					path.push_back(url[i]);
				}
			}
			if (path.size() > 2 && path[0] == '/' && path[2] == ':')
				path.erase(0, 1);
			return path;
		}

		struct Prop
		{
			uint16_t pid = 0;
			uint16_t storedForm = 0;
			const uint8_t* value = nullptr; // into the object's stream
			uint16_t length = 0;
		};

		// A UTF-16 string of the file's byte order, as UTF-8. The strings end with a null unit.
		std::string utf8(const uint8_t* at, size_t bytes, bool bigEndian)
		{
			std::string out;
			for (size_t i = 0; i + 1 < bytes; i += 2)
			{
				uint32_t unit = bigEndian ? (static_cast<uint32_t>(at[i]) << 8) | at[i + 1]
										  : (static_cast<uint32_t>(at[i + 1]) << 8) | at[i];
				if (unit >= 0xd800 && unit <= 0xdbff && i + 3 < bytes)
				{
					const uint32_t low = bigEndian ? (static_cast<uint32_t>(at[i + 2]) << 8) | at[i + 3]
												   : (static_cast<uint32_t>(at[i + 3]) << 8) | at[i + 2];
					if (low >= 0xdc00 && low <= 0xdfff)
					{
						unit = 0x10000 + ((unit - 0xd800) << 10) + (low - 0xdc00);
						i += 2;
					}
				}
				if (unit == 0)
					break;
				if (unit < 0x80)
				{
					out.push_back(static_cast<char>(unit));
				}
				else if (unit < 0x800)
				{
					out.push_back(static_cast<char>(0xc0 | (unit >> 6)));
					out.push_back(static_cast<char>(0x80 | (unit & 0x3f)));
				}
				else if (unit < 0x10000)
				{
					out.push_back(static_cast<char>(0xe0 | (unit >> 12)));
					out.push_back(static_cast<char>(0x80 | ((unit >> 6) & 0x3f)));
					out.push_back(static_cast<char>(0x80 | (unit & 0x3f)));
				}
				else
				{
					out.push_back(static_cast<char>(0xf0 | (unit >> 18)));
					out.push_back(static_cast<char>(0x80 | ((unit >> 12) & 0x3f)));
					out.push_back(static_cast<char>(0x80 | ((unit >> 6) & 0x3f)));
					out.push_back(static_cast<char>(0x80 | (unit & 0x3f)));
				}
			}
			return out;
		}

		// The same string as UTF-16, for a child storage's name.
		std::u16string utf16(const uint8_t* at, size_t bytes, bool bigEndian)
		{
			std::u16string out;
			for (size_t i = 0; i + 1 < bytes; i += 2)
			{
				const auto unit = static_cast<char16_t>(bigEndian ? (static_cast<uint16_t>(at[i]) << 8) | at[i + 1]
																  : (static_cast<uint16_t>(at[i + 1]) << 8) | at[i]);
				if (unit == 0)
					break;
				out.push_back(unit);
			}
			return out;
		}

		// A UTF-16 string, a child storage's name, as UTF-8.
		std::string utf8(const std::u16string& text)
		{
			std::string out;
			for (const char16_t unit : text)
			{
				if (unit < 0x80)
				{
					out.push_back(static_cast<char>(unit));
				}
				else if (unit < 0x800)
				{
					out.push_back(static_cast<char>(0xc0 | (unit >> 6)));
					out.push_back(static_cast<char>(0x80 | (unit & 0x3f)));
				}
				else
				{
					out.push_back(static_cast<char>(0xe0 | (unit >> 12)));
					out.push_back(static_cast<char>(0x80 | ((unit >> 6) & 0x3f)));
					out.push_back(static_cast<char>(0x80 | (unit & 0x3f)));
				}
			}
			return out;
		}

		// An ASCII name (a collection element's "{key}" part) as UTF-16.
		std::u16string ascii16(const std::string& text)
		{
			std::u16string out;
			for (const char c : text)
				out.push_back(static_cast<char16_t>(static_cast<unsigned char>(c)));
			return out;
		}

		// A UTF-8 string as UTF-16, for a child storage's name.
		std::u16string utf8to16(const std::string& text)
		{
			std::u16string out;
			for (size_t i = 0; i < text.size();)
			{
				const auto c = static_cast<unsigned char>(text[i]);
				uint32_t unit = 0;
				size_t follow = 0;
				if (c < 0x80)
				{
					unit = c;
				}
				else if ((c >> 5) == 0x6 && i + 1 < text.size())
				{
					unit = c & 0x1f;
					follow = 1;
				}
				else if ((c >> 4) == 0xe && i + 2 < text.size())
				{
					unit = c & 0x0f;
					follow = 2;
				}
				else if ((c >> 3) == 0x1e && i + 3 < text.size())
				{
					unit = c & 0x07;
					follow = 3;
				}
				else
				{
					++i;
					continue; // damaged UTF-8: skip the byte
				}
				for (size_t f = 1; f <= follow; ++f)
					unit = (unit << 6) | (static_cast<unsigned char>(text[i + f]) & 0x3f);
				i += follow + 1;
				if (unit >= 0x10000)
				{
					out.push_back(static_cast<char16_t>(0xd800 + ((unit - 0x10000) >> 10)));
					out.push_back(static_cast<char16_t>(0xdc00 + ((unit - 0x10000) & 0x3ff)));
				}
				else
				{
					out.push_back(static_cast<char16_t>(unit));
				}
			}
			return out;
		}

		// An object of the file: a storage with its "properties" stream read and indexed.
		class Object
		{
		public:
			Object(const cfb::File& file, const cfb::Node& node) : m_file(&file), m_node(&node)
			{
				const cfb::Node* stream = file.child(node, u"properties");
				if (stream == nullptr)
					throw Error("an object without a properties stream");
				if (stream->size > g_maxPropertiesStream)
					throw Error("an object with an implausibly large properties stream");
				file.readStream(*stream, m_stream);
				if (m_stream.size() < 4)
					throw Error("an object with a damaged properties stream");
				m_bigEndian = m_stream[0] == 'B';
				const uint16_t count = u16(m_stream.data() + 2);
				if (4 + (static_cast<size_t>(count) * 6) > m_stream.size())
					throw Error("an object with a damaged property index");
				size_t at = 4 + (static_cast<size_t>(count) * 6);
				m_props.reserve(count);
				for (size_t i = 0; i < count; ++i)
				{
					const uint8_t* entry = m_stream.data() + (4 + (i * 6));
					Prop prop;
					prop.pid = u16(entry);
					prop.storedForm = u16(entry + 2);
					prop.length = u16(entry + 4);
					if (at + prop.length > m_stream.size())
						throw Error("an object with a property value beyond its stream");
					prop.value = m_stream.data() + at;
					at += prop.length;
					m_props.push_back(prop);
				}
			}

			// A copy keeps the properties' values pointing into its own stream, not the other's.
			Object(const Object& other)
				: m_file(other.m_file), m_node(other.m_node), m_stream(other.m_stream), m_props(other.m_props),
				  m_bigEndian(other.m_bigEndian)
			{
				rebaseValues(other);
			}
			Object& operator=(const Object& other)
			{
				if (this != &other)
				{
					m_file = other.m_file;
					m_node = other.m_node;
					m_stream = other.m_stream;
					m_props = other.m_props;
					m_bigEndian = other.m_bigEndian;
					rebaseValues(other);
				}
				return *this;
			}
			Object(Object&&) = default;
			Object& operator=(Object&&) = default;

			bool is(const std::array<uint8_t, 16>& clsid) const { return m_node->clsid == clsid; }
			const cfb::Node& node() const { return *m_node; }

			const Prop* find(uint16_t pid) const
			{
				for (const Prop& prop : m_props)
					if (prop.pid == pid)
						return &prop;
				return nullptr;
			}

			std::optional<int64_t> integer(uint16_t pid) const
			{
				const Prop* prop = find(pid);
				if (prop == nullptr ||
					(prop->length != 1 && prop->length != 2 && prop->length != 4 && prop->length != 8))
					return std::nullopt;
				uint64_t raw = 0;
				for (size_t i = 0; i < prop->length; ++i)
					raw |= static_cast<uint64_t>(prop->value[i]) << (8 * (m_bigEndian ? (prop->length - 1 - i) : i));
				const uint64_t sign = uint64_t{1} << ((8 * prop->length) - 1);
				return static_cast<int64_t>(raw ^ sign) - static_cast<int64_t>(sign);
			}

			std::optional<bool> boolean(uint16_t pid) const
			{
				const auto value = integer(pid);
				return value ? std::optional<bool>(*value != 0) : std::nullopt;
			}

			std::optional<std::pair<int32_t, int32_t>> rational(uint16_t pid) const
			{
				const Prop* prop = find(pid);
				if (prop == nullptr || prop->length != 8)
					return std::nullopt;
				const auto read = [this, prop](size_t at)
				{
					uint32_t raw = 0;
					for (size_t i = 0; i < 4; ++i)
						raw |= static_cast<uint32_t>(prop->value[at + i]) << (8 * (m_bigEndian ? 3 - i : i));
					return static_cast<int32_t>(raw);
				};
				return std::pair{read(0), read(4)};
			}

			// A rational property as a double: its value per unit.
			double rate(uint16_t pid, double fallback) const
			{
				const auto value = rational(pid);
				if (!value || value->second == 0)
					return fallback;
				return static_cast<double>(value->first) / static_cast<double>(value->second);
			}

			std::optional<std::string> string(uint16_t pid) const
			{
				const Prop* prop = find(pid);
				if (prop == nullptr || (prop->length % 2) != 0)
					return std::nullopt;
				return utf8(prop->value, prop->length, m_bigEndian);
			}

			std::optional<std::array<uint8_t, 16>> uid(uint16_t pid) const
			{
				const Prop* prop = find(pid);
				if (prop == nullptr || prop->length != 16)
					return std::nullopt;
				std::array<uint8_t, 16> out;
				std::copy(prop->value, prop->value + 16, out.begin());
				return out;
			}

			// A weak reference's key: the id of the object it refers to.
			std::optional<std::vector<uint8_t>> weakKey(uint16_t pid) const
			{
				const Prop* prop = find(pid);
				if (prop == nullptr || prop->storedForm != g_sfWeakObjectReference || prop->length < 5)
					return std::nullopt;
				const uint8_t keySize = prop->value[4];
				if (5 + keySize > prop->length)
					return std::nullopt;
				return std::vector<uint8_t>(prop->value + 5, prop->value + 5 + keySize);
			}

			// A contained object: the property's value names a child storage.
			std::optional<Object> object(uint16_t pid) const
			{
				const Prop* prop = find(pid);
				if (prop == nullptr || prop->storedForm != g_sfStrongObjectReference || (prop->length % 2) != 0)
					return std::nullopt;
				const std::u16string name = utf16(prop->value, prop->length, m_bigEndian);
				const cfb::Node* child = m_file->child(*m_node, name);
				if (child == nullptr)
					throw Error(
						"a reference to a storage that isn't there: " + utf8(prop->value, prop->length, m_bigEndian));
				return Object(*m_file, *child);
			}

			// A contained collection: the property's value names an index stream, whose entries name the elements
			// "<name>{<key in hex>}" as child storages, in the index's order.
			std::vector<Object> objects(uint16_t pid) const
			{
				const Prop* prop = find(pid);
				if (prop == nullptr ||
					(prop->storedForm != g_sfStrongObjectReferenceVector &&
						prop->storedForm != g_sfStrongObjectReferenceSet) ||
					(prop->length % 2) != 0)
					return {};
				const std::u16string wide = utf16(prop->value, prop->length, m_bigEndian);
				const std::string name = utf8(prop->value, prop->length, m_bigEndian);
				const cfb::Node* index = m_file->child(*m_node, wide + u" index");
				if (index == nullptr)
					throw Error("a collection without its index stream: " + name);
				std::vector<uint8_t> stream;
				m_file->readStream(*index, stream);
				const auto u32at = [&stream, big = m_bigEndian](size_t at)
				{
					uint32_t raw = 0;
					for (size_t i = 0; i < 4 && at + i < stream.size(); ++i)
						raw |= static_cast<uint32_t>(stream[at + i]) << (8 * (big ? 3 - i : i));
					return raw;
				};
				if (stream.size() < 12)
					throw Error("a collection with a damaged index stream: " + name);
				const uint32_t count = u32at(0);
				if (count > stream.size() / 4)
					throw Error("a collection with an implausible index: " + name);
				const bool set = prop->storedForm == g_sfStrongObjectReferenceSet;
				const size_t headerSize = set ? 15 : 12;
				if (stream.size() < headerSize)
					throw Error("a collection with a damaged index stream: " + name);
				const uint8_t keySize = set ? stream[14] : 0;
				size_t at = headerSize;
				std::vector<Object> out;
				out.reserve(count);
				for (uint32_t i = 0; i < count; ++i)
				{
					if (at + 4 > stream.size())
						throw Error("a collection index entry beyond its stream: " + name);
					const uint32_t key = u32at(at);
					at += 4;
					if (set)
					{
						if (at + 4 + keySize > stream.size())
							throw Error("a collection index entry beyond its stream: " + name);
						at += 4 + keySize; // the weak reference count and the element's key
					}
					char suffix[32];
					std::snprintf(suffix, sizeof(suffix), "{%x}", key);
					const cfb::Node* child = m_file->child(*m_node, wide + ascii16(suffix));
					if (child == nullptr)
						throw Error("a collection element that isn't there: " + name + suffix);
					out.emplace_back(*m_file, *child);
				}
				return out;
			}

			// The name of the child stream that holds a data stream's bytes.
			std::optional<std::string> streamName(uint16_t pid) const
			{
				const Prop* prop = find(pid);
				if (prop == nullptr || prop->storedForm != g_sfDataStream || prop->length < 3 ||
					(prop->length % 2) != 1)
					return std::nullopt;
				return utf8(prop->value + 1, prop->length - 1, m_bigEndian);
			}

		private:
			// Moves the properties' values from the other object's stream into this one's.
			void rebaseValues(const Object& other)
			{
				for (size_t i = 0; i < m_props.size(); ++i)
					m_props[i].value = m_stream.data() + (other.m_props[i].value - other.m_stream.data());
			}

			uint16_t u16(const uint8_t* at) const
			{
				return m_bigEndian ? static_cast<uint16_t>((at[0] << 8) | at[1])
								   : static_cast<uint16_t>((at[1] << 8) | at[0]);
			}

			const cfb::File* m_file;
			const cfb::Node* m_node;
			std::vector<uint8_t> m_stream;
			std::vector<Prop> m_props;
			bool m_bigEndian = false;
		};

		// Opens the container of an AAF file, telling a file that isn't a container at all from a damaged one.
		cfb::File openContainer(const std::filesystem::path& path)
		{
			if (!cfb::hasSignature(path))
				throw Error(path.u8string() + " is not an AAF file");
			return cfb::File(path);
		}

		struct Reader
		{
			explicit Reader(const std::filesystem::path& path) : file(openContainer(path))
			{
				const cfb::Node& root = file.root();
				// The file is taken by its Header object: neither the root storage's class nor the header's CLSID is
				// the file kind in every file, so neither is checked.
				if (file.child(root, u"properties") == nullptr)
					throw Error(path.u8string() + " is not an AAF file: its root storage has no properties");
				const Object rootObject(file, root);
				const auto header = rootObject.object(g_pidRootHeader);
				if (!header || !header->is(g_clsHeader))
					throw Error("no header object in " + path.u8string());
				const auto content = header->object(g_pidHeaderContent);
				if (!content || !content->is(g_clsContentStorage))
					throw Error("no content storage in " + path.u8string());
				mobs = content->objects(g_pidContentStorageMobs);
				for (const Object& mob : mobs)
				{
					const Prop* id = mob.find(g_pidMobId);
					if (id != nullptr && id->length == 32)
						mobById[{id->value, id->value + 32}] = &mob;
				}
				// The essence data streams, by the id of the mob whose media they hold: the essence data object's
				// storage name and the stream's name in it, as the stream hangs off the object, not the content.
				for (const Object& data : content->objects(g_pidContentStorageEssenceData))
				{
					const Prop* mob = data.find(g_pidEssenceDataMobId);
					const auto stream = data.streamName(g_pidEssenceDataData);
					if (mob != nullptr && mob->length == 32 && stream)
						essence[{mob->value, mob->value + 32}] = {utf8(data.node().name), *stream};
				}
			}

			omf::File read()
			{
				omf::File out;
				for (const Object& mob : mobs)
					if (mob.is(g_clsCompositionMob))
						readComposition(mob, out);
				// Then the audio media files that no clip plays, for Import All Media Files.
				for (const Object& mob : mobs)
					if (mob.is(g_clsSourceMob))
					{
						const Prop* id = mob.find(g_pidMobId);
						if (id != nullptr && id->length == 32 && mediaIndex.count({id->value, id->value + 32}) == 0)
							mediaOf(mob, out);
					}
				return out;
			}

			// The media of a source mob, added to the file's list on first use; its index, or nullopt when the mob
			// has no audio essence.
			std::optional<size_t> mediaOf(const Object& mob, omf::File& out)
			{
				const Prop* id = mob.find(g_pidMobId);
				if (id == nullptr || id->length != 32)
					return std::nullopt;
				const std::vector<uint8_t> mobId(id->value, id->value + 32);
				if (const auto known = mediaIndex.find(mobId); known != mediaIndex.end())
					return known->second;
				const auto description = mob.object(g_pidSourceMobEssenceDescription);
				if (!description)
					return std::nullopt;
				// Only audio essence is imported: a source mob whose slots' segments are sound.
				bool sound = false;
				for (const Object& slot : mob.objects(g_pidMobSlots))
					if (const auto segment = slot.object(g_pidSlotSegment))
						if (const auto data = segment->weakKey(g_pidComponentDataDefinition); data && isSound(*data))
							sound = true;
				if (!sound)
					return std::nullopt;
				omf::Media media;
				if (const auto name = mob.string(g_pidMobName); name && !name->empty())
					media.name = *name;
				if (const auto stream = essence.find(mobId); stream != essence.end())
				{
					media.embeddedObject = stream->second.first;
					media.embeddedStream = stream->second.second;
					media.extension = description->is(g_clsAifcDescriptor) ? ".aif" : ".wav";
				}
				for (const Object& locator : description->objects(g_pidEssenceDescriptorLocator))
				{
					std::optional<std::string> path;
					if (locator.is(g_clsNetworkLocator))
						path = locator.string(g_pidNetworkLocatorUrl);
					else if (locator.is(g_clsTextLocator))
						path = locator.string(g_pidTextLocatorName);
					if (!path || path->empty())
						continue;
					std::string& url = *path;
					// The locator's URL as a path: the scheme, a host and percent escapes come off, so the media
					// is looked for under the name it has on disk, also next to the AAF file.
					url = urlPath(std::move(url));
					media.paths.push_back(url);
					if (media.name.empty())
					{
						const size_t slash = url.find_last_of("/\\");
						media.name = slash == std::string::npos ? url : url.substr(slash + 1);
					}
				}
				mediaIndex[mobId] = out.media.size();
				out.media.push_back(std::move(media));
				return out.media.size() - 1;
			}

			void readComposition(const Object& mob, omf::File& out)
			{
				const std::vector<Object> slots = mob.objects(g_pidMobSlots);
				std::optional<omf::StartTimecode> start;
				for (const Object& slot : slots)
					if (const auto segment = slot.object(g_pidSlotSegment))
						if (const auto timecode = timecodeOf(*segment, slot))
						{
							start = timecode;
							break;
						}
				for (const Object& slot : slots)
				{
					const auto segment = slot.object(g_pidSlotSegment);
					if (!segment)
						continue;
					const auto data = segment->weakKey(g_pidComponentDataDefinition);
					if (data && isTimecode(*data))
						continue; // the timecode track gives the composition's start, not a track
					omf::Track track;
					if (const auto name = slot.string(g_pidSlotName); name && !name->empty())
						track.name = *name;
					track.kind = "other";
					if (data && isSound(*data))
						track.kind = "audio";
					else if (data && isPicture(*data))
						track.kind = "video";
					track.start = start;
					const double editRate = slot.rate(g_pidTimelineSlotEditRate, 1.0);
					if (track.kind == "audio" || track.kind == "video")
					{
						double position = 0.0;
						walk(*segment, editRate, position, track.clips, track.kind == "video", 0, out);
					}
					out.tracks.push_back(std::move(track));
				}
			}

			// The composition's start from a Timecode segment, or from a sequence's first one. The frames per
			// second are the Timecode's own UInt16; whether the frames run slow (pull-down) follows from the edit
			// rate of the timecode's slot, as in the OMF reader.
			static std::optional<omf::StartTimecode> timecodeOf(const Object& segment, const Object& slot)
			{
				const Object* timecode = &segment;
				if (segment.is(g_clsSequence))
				{
					const std::vector<Object> components = segment.objects(g_pidSequenceComponents);
					if (components.empty() || !components.front().is(g_clsTimecode))
						return std::nullopt;
					timecode = &components.front();
				}
				if (!timecode->is(g_clsTimecode))
					return std::nullopt;
				omf::StartTimecode out;
				out.frame = timecode->integer(g_pidTimecodeStart).value_or(0);
				out.fps = std::max(1, static_cast<int>(timecode->integer(g_pidTimecodeFps).value_or(25)));
				out.drop = timecode->boolean(g_pidTimecodeDrop).value_or(false);
				const double rate = slot.rate(g_pidTimelineSlotEditRate, 0.0);
				// Pull-down, as in the OMF reader: the slot's rate runs a little below the frames per second
				// (30000/1001, 2997/100 and the like), or the timecode is drop-frame.
				out.pullDown = out.drop || (rate < out.fps && rate > out.fps * 0.99);
				return out;
			}

			// Adds the clips of a segment from position on and moves position to its end. Transitions overlap the
			// components around them; fillers and what isn't audio only take time.
			void walk(const Object& segment, double editRate, double& position, std::vector<omf::Clip>& clips,
				bool video, int depth, omf::File& out)
			{
				if (depth > g_maxDepth)
					throw Error("the AAF file is damaged: its segments refer to each other in a loop");
				const double duration = durationOf(segment, editRate);
				if (segment.is(g_clsSequence))
				{
					const Object* transition = nullptr;
					bool endsWithClip = false;
					const double tolerance = 0.5 / editRate;
					for (const Object& component : segment.objects(g_pidSequenceComponents))
					{
						const size_t before = clips.size();
						const double start = position;
						walk(component, editRate, position, clips, video, depth + 1, out);
						if (component.is(g_clsTransition))
						{
							transition = &component;
							continue;
						}
						const bool found = clips.size() > before;
						if (transition != nullptr)
						{
							const bool startsWithClip = found && clips[before].position <= start + tolerance;
							const bool dissolve = isDissolve(*transition);
							if (startsWithClip && endsWithClip)
							{
								clips[before].transition = true;
								clips[before].dissolve = dissolve;
							}
							else if (dissolve && startsWithClip) // from a filler: a fade in
							{
								clips[before].fadeIn = durationOf(*transition, editRate);
							}
							else if (dissolve && endsWithClip) // to a filler: a fade out
							{
								clips[before - 1].fadeOut = durationOf(*transition, editRate);
							}
						}
						transition = nullptr;
						endsWithClip = found && clips.back().position + clips.back().length >= position - tolerance;
					}
					return;
				}
				if (segment.is(g_clsTransition))
				{
					position -= duration;
					return;
				}
				if (segment.is(g_clsSourceClip))
				{
					const auto source = video ? std::nullopt : sourceOf(segment, depth + 1, out);
					if (video || source)
					{
						omf::Clip clip;
						clip.position = position;
						clip.length = duration;
						if (source)
						{
							clip.offset = source->offset;
							clip.media = source->media;
							clip.name = source->name;
						}
						const auto fade = [&](uint16_t lengthPid, uint16_t typePid, double& length, bool& power)
						{
							const int64_t type = segment.integer(typePid).value_or(0);
							if (type != 0) // no fade
								length = static_cast<double>(segment.integer(lengthPid).value_or(0)) / editRate;
							power = type == 2; // linear power, else linear amplitude
						};
						fade(g_pidFadeInLength, g_pidFadeInType, clip.fadeIn, clip.fadeInPower);
						fade(g_pidFadeOutLength, g_pidFadeOutType, clip.fadeOut, clip.fadeOutPower);
						clips.push_back(std::move(clip));
					}
					position += duration;
					return;
				}
				if (segment.is(g_clsOperationGroup))
				{
					// An operation group plays its input segments, with its gain on the clips they add.
					const size_t before = clips.size();
					double start = position;
					for (const Object& input : segment.objects(g_pidOperationGroupInputSegments))
						walk(input, editRate, start, clips, video, depth + 1, out);
					if (isGain(segment))
						if (const auto gain = gainOf(segment, position, duration))
							for (size_t i = before; i < clips.size(); ++i)
								clips[i].gain = *gain;
					position += duration;
					return;
				}
				// A nested scope plays its last slot, a selector its selected alternate.
				std::optional<Object> inner;
				if (segment.is(g_clsNestedScope))
				{
					// A nested scope's slots are segments themselves, so the last element is the segment to play.
					const std::vector<Object> slots = segment.objects(g_pidNestedScopeSlots);
					if (!slots.empty())
						inner = slots.back();
				}
				else if (segment.is(g_clsSelector))
				{
					if (const auto selected = segment.object(g_pidSelectorSelected))
					{
						inner = selected;
					}
					else
					{
						const std::vector<Object> alternates = segment.objects(g_pidSelectorAlternates);
						if (!alternates.empty())
							inner = alternates.front();
					}
				}
				if (inner)
				{
					double start = position;
					walk(*inner, editRate, start, clips, video, depth + 1, out);
				}
				position += duration;
			}

			static double durationOf(const Object& segment, double editRate)
			{
				return static_cast<double>(segment.integer(g_pidComponentLength).value_or(0)) / editRate;
			}

			// Whether a transition's operation is a dissolve, which fades the two clips itself.
			static bool isDissolve(const Object& transition)
			{
				const auto group = transition.object(g_pidTransitionOperationGroup);
				if (!group)
					return false;
				const auto operation = group->weakKey(g_pidOperationGroupOperation);
				return operation &&
					(same(*operation, g_opMonoAudioDissolve) || same(*operation, g_opTwoParameterMonoAudioDissolve) ||
						same(*operation, g_opStereoAudioDissolve));
			}

			static bool isGain(const Object& group)
			{
				const auto operation = group.weakKey(g_pidOperationGroupOperation);
				return operation && (same(*operation, g_opMonoAudioGain) || same(*operation, g_opStereoAudioGain));
			}

			// The amplitudes a gain operation group plays its input with, from its Amplitude parameter: a constant,
			// or control points at shares of the group's duration, from 0 to 1.
			static std::optional<std::vector<omf::GainPoint>> gainOf(
				const Object& group, double position, double duration)
			{
				for (const Object& parameter : group.objects(g_pidOperationGroupParameters))
				{
					const auto definition = parameter.uid(g_pidParameterDefinition);
					if (!definition || *definition != g_paramAmplitude)
						continue;
					std::vector<omf::GainPoint> points;
					if (const Prop* constant = parameter.find(g_pidConstantValue); constant != nullptr)
						if (const auto value = indirectRational(*constant))
							points.push_back({position, *value});
					for (const Object& point : parameter.objects(g_pidVaryingValuePointList))
					{
						const auto time = point.rational(g_pidControlPointTime);
						const Prop* value = point.find(g_pidControlPointValue);
						if (!time || time->second == 0 || value == nullptr)
							continue;
						const auto gain = indirectRational(*value);
						if (!gain)
							continue;
						const double share = static_cast<double>(time->first) / time->second;
						points.push_back({position + std::clamp(share * duration, 0.0, duration), *gain});
					}
					if (!points.empty())
						return points;
				}
				return std::nullopt;
			}

			// An indirect value's rational: a byte order byte, the type's id, then two 32-bit numbers.
			static std::optional<double> indirectRational(const Prop& prop)
			{
				if (prop.length < 25)
					return std::nullopt;
				const bool bigEndian = prop.value[0] == 'B';
				const auto read = [&prop, bigEndian](size_t at)
				{
					uint32_t raw = 0;
					for (size_t i = 0; i < 4; ++i)
						raw |= static_cast<uint32_t>(prop.value[at + i]) << (8 * (bigEndian ? 3 - i : i));
					return static_cast<int32_t>(raw);
				};
				const int32_t denominator = read(21);
				if (denominator == 0)
					return std::nullopt;
				return static_cast<double>(read(17)) / static_cast<double>(denominator);
			}

			struct Source
			{
				size_t media = 0;
				double offset = 0.0;
				std::string name;
			};

			// What a source clip plays: the media of the mob it refers to, or what that mob's slot plays there, down
			// the chain from master mobs to the file's source mob. The clip's start time counts in the referenced
			// slot's edit rate.
			std::optional<Source> sourceOf(const Object& clip, int depth, omf::File& out)
			{
				if (depth > g_maxDepth)
					throw Error("the AAF file is damaged: its clips refer to each other in a loop");
				// The source reference's SourceID is a MobID, stored as plain data of 32 bytes.
				const Prop* id = clip.find(g_pidSourceId);
				if (id == nullptr || id->length != 32)
					return std::nullopt;
				const auto mob = mobById.find(std::vector<uint8_t>(id->value, id->value + 32));
				if (mob == mobById.end())
					return std::nullopt; // a source that isn't in the file
				const Object& target = *mob->second;
				const int64_t slotId = clip.integer(g_pidSourceMobSlotId).value_or(1);
				// The referenced slot: by the clip's source slot id, or the mob's first one.
				const std::vector<Object> targetSlots = target.objects(g_pidMobSlots);
				const Object* slot = nullptr;
				for (const Object& each : targetSlots)
					if (each.integer(g_pidSlotId).value_or(0) == slotId)
					{
						slot = &each;
						break;
					}
				if (slot == nullptr && !targetSlots.empty())
					slot = &targetSlots.front();
				double slotRate = 0.0;
				if (const auto description = target.object(g_pidSourceMobEssenceDescription))
					slotRate = description->rate(g_pidFileDescriptorSampleRate, 0.0);
				if (slot != nullptr)
					slotRate = slot->rate(g_pidTimelineSlotEditRate, slotRate);
				if (slotRate <= 0.0)
					slotRate = 1.0;
				const double at = static_cast<double>(clip.integer(g_pidStartTime).value_or(0)) / slotRate;
				if (const auto media = mediaOf(target, out))
				{
					Source source;
					source.media = *media;
					source.offset = at;
					if (const auto name = target.string(g_pidMobName); name && !name->empty())
						source.name = *name;
					return source;
				}
				// A master mob: what its slot plays at that time, under the master mob's name.
				if (slot != nullptr)
					if (const auto segment = slot->object(g_pidSlotSegment))
						if (auto source = find(*segment, slotRate, at, depth + 1, out))
						{
							if (const auto name = target.string(g_pidMobName); name && !name->empty())
								source->name = *name;
							return source;
						}
				return std::nullopt;
			}

			// What a segment plays at a time (in seconds) from its start.
			std::optional<Source> find(const Object& segment, double editRate, double at, int depth, omf::File& out)
			{
				if (depth > g_maxDepth)
					throw Error("the AAF file is damaged: its clips refer to each other in a loop");
				if (segment.is(g_clsSourceClip))
				{
					auto source = sourceOf(segment, depth + 1, out);
					if (source)
						source->offset += at;
					return source;
				}
				if (segment.is(g_clsSelector))
				{
					if (const auto selected = segment.object(g_pidSelectorSelected))
						return find(*selected, editRate, at, depth + 1, out);
					const std::vector<Object> alternates = segment.objects(g_pidSelectorAlternates);
					return alternates.empty() ? std::nullopt : find(alternates.front(), editRate, at, depth + 1, out);
				}
				if (!segment.is(g_clsSequence))
					return std::nullopt;
				double position = 0.0;
				for (const Object& component : segment.objects(g_pidSequenceComponents))
				{
					const double duration = durationOf(component, editRate);
					if (component.is(g_clsTransition))
					{
						position -= duration;
						continue;
					}
					if (at >= position && at < position + duration)
						return find(component, editRate, at - position, depth + 1, out);
					position += duration;
				}
				return std::nullopt;
			}

			cfb::File file;
			std::vector<Object> mobs;
			std::map<std::vector<uint8_t>, const Object*> mobById;
			// The essence data by mob id: the essence data object's storage name and the stream's name in it.
			std::map<std::vector<uint8_t>, std::pair<std::string, std::string>> essence;
			std::map<std::vector<uint8_t>, size_t> mediaIndex;
		};
	}

	omf::File read(const std::filesystem::path& path)
	{
		Reader reader(path);
		return reader.read();
	}

	void copyMedia(const std::filesystem::path& path, const omf::Media& media, const std::filesystem::path& target)
	{
		if (media.embeddedStream.empty())
			throw Error("the media has no embedded stream");
		const cfb::File file = openContainer(path);
		const Object rootObject(file, file.root());
		const auto header = rootObject.object(g_pidRootHeader);
		const auto content = header ? header->object(g_pidHeaderContent) : std::nullopt;
		if (!content)
			throw Error("no content storage in " + path.u8string());
		// The essence stream hangs off its essence data object, a child storage of the content storage.
		const cfb::Node* dataObject = file.child(content->node(), utf8to16(media.embeddedObject));
		if (dataObject == nullptr)
			throw Error("no essence data object " + media.embeddedObject + " in " + path.u8string());
		const cfb::Node* stream = file.child(*dataObject, utf8to16(media.embeddedStream));
		if (stream == nullptr)
			throw Error("no essence stream " + media.embeddedStream + " in " + path.u8string());
		std::ofstream out(target, std::ios::binary | std::ios::trunc);
		if (!out)
			throw Error("can't write " + target.u8string());
		file.readStream(*stream, 0, stream->size, [&out](const uint8_t* data, size_t size)
			{ out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size)); });
		if (!out)
			throw Error("can't write " + target.u8string());
	}
}
