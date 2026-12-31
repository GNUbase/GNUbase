// SPDX-License-Identifier: GPL-3.0-or-later
// AAF import and export (#201): aafFile.tracks lists an AAF file's tracks for the import options, aafFile.import puts
// the clips of its audio tracks on new audio tracks, with their fades, volumes, transitions and timecode. The tests
// write their AAF files with AafWriter below: a Compound File Binary container of storages, one per object, each with a
// "properties" stream, as the format's stored-form specification has it.
#include "engine/aaf/aaf.h"
#include "engine/aaf/cfb.h"
#include "engine/audiofile/audiofile.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"

#include "testutils/heldjob.h"
#include "testutils/tempfolder.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <objbase.h>
#endif

using namespace gnubase::engine;
namespace test = gnubase::test;
namespace fs = std::filesystem;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		REQUIRE(!result.ok());
		return result.error;
	}

	std::string utf8(const fs::path& path)
	{
		return path.u8string();
	}

	Json byId(const Json& list, const Json& id)
	{
		for (const Json& item : list)
			if (item.at("id") == id)
				return item;
		FAIL_CHECK("no " << id);
		return {};
	}

	std::vector<uint8_t> fileBytes(const fs::path& path)
	{
		std::ifstream in(path, std::ios::binary);
		return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
	}

	void writeFile(const fs::path& path, int64_t frames, int channels = 1, double sampleRate = 48000.0,
		AudioFormat format = AudioFormat::Wav)
	{
		fs::create_directories(path.parent_path());
		WriteOptions options;
		options.format = format;
		options.sampleFormat = format == AudioFormat::Aiff ? SampleFormat::Int16 : SampleFormat::Float32;
		options.sampleRate = sampleRate;
		options.channels = channels;
		const auto writer = AudioFileWriter::create(utf8(path), options);
		std::vector<float> samples(static_cast<size_t>(frames * channels));
		for (int64_t frame = 0; frame < frames; ++frame)
			for (int channel = 0; channel < channels; ++channel)
				samples[(static_cast<size_t>(frame) * static_cast<size_t>(channels)) + static_cast<size_t>(channel)] =
					0.1f + (static_cast<float>(frame % 100) * 0.001f);
		writer->write(samples.data(), static_cast<size_t>(frames));
		writer->close();
	}

	using Guid = std::array<uint8_t, 16>;

	constexpr Guid guidOf(uint32_t d1, uint16_t d2, uint16_t d3, std::array<uint8_t, 8> d4)
	{
		return {static_cast<uint8_t>(d1), static_cast<uint8_t>(d1 >> 8), static_cast<uint8_t>(d1 >> 16),
			static_cast<uint8_t>(d1 >> 24), static_cast<uint8_t>(d2), static_cast<uint8_t>(d2 >> 8),
			static_cast<uint8_t>(d3), static_cast<uint8_t>(d3 >> 8), d4[0], d4[1], d4[2], d4[3], d4[4], d4[5], d4[6],
			d4[7]};
	}
	constexpr std::array<uint8_t, 8> g_smpte = {0x06, 0x0e, 0x2b, 0x34, 0x02, 0x06, 0x01, 0x01};

	constexpr Guid g_sig512 = guidOf(0x42464141, 0x000d, 0x4d4f, {0x06, 0x0e, 0x2b, 0x34, 0x01, 0x01, 0x01, 0xff});
	constexpr Guid g_sig4k = guidOf(0x0d010201, 0x0200, 0x0000, {0x06, 0x0e, 0x2b, 0x34, 0x03, 0x02, 0x01, 0x01});
	// The root storage's class, as files written by the AAF SDK and by pyaaf2 have it: the file kind is in the
	// container header's CLSID field, not here.
	constexpr Guid g_clsRoot = guidOf(0xb3b398a5, 0x1c90, 0x11d4, {0x80, 0x53, 0x08, 0x00, 0x36, 0x21, 0x08, 0x04});
	constexpr Guid g_clsHeader = guidOf(0x0d010101, 0x0101, 0x2f00, g_smpte);
	constexpr Guid g_clsContentStorage = guidOf(0x0d010101, 0x0101, 0x1800, g_smpte);
	constexpr Guid g_clsCompositionMob = guidOf(0x0d010101, 0x0101, 0x3500, g_smpte);
	constexpr Guid g_clsSourceMob = guidOf(0x0d010101, 0x0101, 0x3700, g_smpte);
	constexpr Guid g_clsTimelineMobSlot = guidOf(0x0d010101, 0x0101, 0x3b00, g_smpte);
	constexpr Guid g_clsSequence = guidOf(0x0d010101, 0x0101, 0x0f00, g_smpte);
	constexpr Guid g_clsSourceClip = guidOf(0x0d010101, 0x0101, 0x1100, g_smpte);
	constexpr Guid g_clsFiller = guidOf(0x0d010101, 0x0101, 0x0900, g_smpte);
	constexpr Guid g_clsTransition = guidOf(0x0d010101, 0x0101, 0x1700, g_smpte);
	constexpr Guid g_clsOperationGroup = guidOf(0x0d010101, 0x0101, 0x0a00, g_smpte);
	constexpr Guid g_clsNestedScope = guidOf(0x0d010101, 0x0101, 0x0b00, g_smpte);
	constexpr Guid g_clsTimecode = guidOf(0x0d010101, 0x0101, 0x1400, g_smpte);
	constexpr Guid g_clsEssenceData = guidOf(0x0d010101, 0x0101, 0x2300, g_smpte);
	constexpr Guid g_clsWavDescriptor = guidOf(0x0d010101, 0x0101, 0x2c00, g_smpte);
	constexpr Guid g_clsAifcDescriptor = guidOf(0x0d010101, 0x0101, 0x2600, g_smpte);
	constexpr Guid g_clsNetworkLocator = guidOf(0x0d010101, 0x0101, 0x3200, g_smpte);
	constexpr Guid g_clsConstantValue = guidOf(0x0d010101, 0x0101, 0x3d00, g_smpte);
	constexpr Guid g_clsVaryingValue = guidOf(0x0d010101, 0x0101, 0x3e00, g_smpte);
	constexpr Guid g_clsControlPoint = guidOf(0x0d010101, 0x0101, 0x1900, g_smpte);

	constexpr Guid g_dataSound = guidOf(0x01030202, 0x0200, 0x0000, {0x06, 0x0e, 0x2b, 0x34, 0x04, 0x01, 0x01, 0x01});
	constexpr Guid g_dataPicture = guidOf(0x01030202, 0x0100, 0x0000, {0x06, 0x0e, 0x2b, 0x34, 0x04, 0x01, 0x01, 0x01});
	constexpr Guid g_dataTimecode =
		guidOf(0x01030201, 0x0100, 0x0000, {0x06, 0x0e, 0x2b, 0x34, 0x04, 0x01, 0x01, 0x01});
	// The older ids that many files name sound, picture and timecode with.
	constexpr Guid g_dataSoundOld =
		guidOf(0x78e1ebe1, 0x6cef, 0x11d2, {0x80, 0x7d, 0x00, 0x60, 0x08, 0x14, 0x3e, 0x6f});
	constexpr Guid g_dataPictureOld =
		guidOf(0x6f3c8ce1, 0x6cef, 0x11d2, {0x80, 0x7d, 0x00, 0x60, 0x08, 0x14, 0x3e, 0x6f});
	constexpr Guid g_dataTimecodeOld =
		guidOf(0x7f275e81, 0x77e5, 0x11d2, {0x80, 0x7f, 0x00, 0x60, 0x08, 0x14, 0x3e, 0x6f});
	constexpr Guid g_opMonoAudioGain =
		guidOf(0x9d2ea894, 0x0968, 0x11d3, {0x8a, 0x38, 0x00, 0x50, 0x04, 0x0e, 0xf7, 0xd2});
	constexpr Guid g_opMonoAudioDissolve =
		guidOf(0x0c3bea41, 0xfc05, 0x11d2, {0x8a, 0x29, 0x00, 0x50, 0x04, 0x0e, 0xf7, 0xd2});
	// An audio gain's parameter, ParameterDef_Amplitude; ParameterDef_Level belongs to dissolves.
	constexpr Guid g_paramAmplitude =
		guidOf(0xe4962321, 0x2267, 0x11d3, {0x8a, 0x4c, 0x00, 0x50, 0x04, 0x0e, 0xf7, 0xd2});
	constexpr Guid g_typeRational =
		guidOf(0x03010100, 0x0000, 0x0000, {0x06, 0x0e, 0x2b, 0x34, 0x01, 0x04, 0x01, 0x01});

	constexpr uint16_t g_pidRootHeader = 0x0002;
	constexpr uint16_t g_pidDataDefinition = 0x0201;
	constexpr uint16_t g_pidLength = 0x0202;
	constexpr uint16_t g_pidComponents = 0x1001;
	constexpr uint16_t g_pidSourceId = 0x1101;
	constexpr uint16_t g_pidSourceSlotId = 0x1102;
	constexpr uint16_t g_pidStartTime = 0x1201;
	constexpr uint16_t g_pidFadeInLength = 0x1202;
	constexpr uint16_t g_pidFadeInType = 0x1203;
	constexpr uint16_t g_pidFadeOutLength = 0x1204;
	constexpr uint16_t g_pidFadeOutType = 0x1205;
	constexpr uint16_t g_pidTransitionGroup = 0x1801;
	constexpr uint16_t g_pidGroupOperation = 0x0b01;
	constexpr uint16_t g_pidGroupInputs = 0x0b02;
	constexpr uint16_t g_pidGroupParameters = 0x0b03;
	constexpr uint16_t g_pidNestedScopeSlots = 0x0c01;
	constexpr uint16_t g_pidTimecodeStart = 0x1501;
	constexpr uint16_t g_pidTimecodeFps = 0x1502;
	constexpr uint16_t g_pidTimecodeDrop = 0x1503;
	constexpr uint16_t g_pidMobs = 0x1901;
	constexpr uint16_t g_pidEssenceDataList = 0x1902;
	constexpr uint16_t g_pidHeaderContent = 0x3b03;
	constexpr uint16_t g_pidMobId = 0x4401;
	constexpr uint16_t g_pidMobName = 0x4402;
	constexpr uint16_t g_pidMobSlots = 0x4403;
	constexpr uint16_t g_pidEssenceDescription = 0x4701;
	constexpr uint16_t g_pidSlotId = 0x4801;
	constexpr uint16_t g_pidSlotName = 0x4802;
	constexpr uint16_t g_pidSlotSegment = 0x4803;
	constexpr uint16_t g_pidEditRate = 0x4b01;
	constexpr uint16_t g_pidParameterDefinition = 0x4c01;
	constexpr uint16_t g_pidConstantValue = 0x4d01;
	constexpr uint16_t g_pidPointList = 0x4e02;
	constexpr uint16_t g_pidPointValue = 0x1a02;
	constexpr uint16_t g_pidPointTime = 0x1a03;
	constexpr uint16_t g_pidEssenceMobId = 0x2701;
	constexpr uint16_t g_pidEssenceData = 0x2702;
	constexpr uint16_t g_pidLocator = 0x2f01;
	constexpr uint16_t g_pidSampleRate = 0x3001;
	constexpr uint16_t g_pidUrlString = 0x4001;
	constexpr uint16_t g_pidAifcSummary = 0x3101;
	constexpr uint16_t g_pidWavSummary = 0x3801;

	constexpr uint16_t g_sfData = 0x82;
	constexpr uint16_t g_sfDataStream = 0x42;
	constexpr uint16_t g_sfStrongRef = 0x22;
	constexpr uint16_t g_sfVector = 0x32;
	constexpr uint16_t g_sfSet = 0x3a;
	constexpr uint16_t g_sfWeakRef = 0x02;

	// Writes an AAF file: a Compound File Binary container whose storages are the objects, each with a "properties"
	// stream. bigEndian writes the property values big-endian, wideSectors uses 4096-byte sectors.
	class AafWriter
	{
	public:
		explicit AafWriter(bool bigEndian = false, bool wideSectors = false)
			: m_bigEndian(bigEndian), m_sectorSize(wideSectors ? 4096 : 512)
		{
		}

		bool bigEndian() const { return m_bigEndian; }

		uint32_t root()
		{
			Node node;
			node.name = "Root Entry";
			node.type = 5;
			node.clsid = g_clsRoot;
			m_nodes.push_back(std::move(node));
			return 0;
		}

		uint32_t storage(uint32_t parent, const std::string& name, const Guid& clsid)
		{
			Node node;
			node.name = name;
			node.type = 1;
			node.clsid = clsid;
			node.parent = static_cast<int32_t>(parent);
			m_nodes.push_back(std::move(node));
			return static_cast<uint32_t>(m_nodes.size() - 1);
		}

		// A collection's element: a storage named "<collection>{<key in hex>}" under the object's storage.
		uint32_t element(uint32_t object, const std::string& collection, uint32_t key, const Guid& clsid)
		{
			char name[64];
			std::snprintf(name, sizeof(name), "%s{%x}", collection.c_str(), key);
			return storage(object, name, clsid);
		}

		uint32_t stream(uint32_t parent, const std::string& name, std::vector<uint8_t> data)
		{
			Node node;
			node.name = name;
			node.type = 2;
			node.parent = static_cast<int32_t>(parent);
			node.data = std::move(data);
			m_nodes.push_back(std::move(node));
			return static_cast<uint32_t>(m_nodes.size() - 1);
		}

		void set(uint32_t object, uint16_t pid, uint16_t form, const std::vector<uint8_t>& value)
		{
			m_nodes[object].props.push_back({pid, form, value});
		}

		void integer(uint32_t object, uint16_t pid, int64_t value, int size = 8)
		{
			std::vector<uint8_t> bytes(static_cast<size_t>(size));
			const auto raw = static_cast<uint64_t>(value);
			for (int i = 0; i < size; ++i)
				bytes[static_cast<size_t>(i)] = static_cast<uint8_t>(raw >> (8 * (m_bigEndian ? size - 1 - i : i)));
			set(object, pid, g_sfData, bytes);
		}

		void boolean(uint32_t object, uint16_t pid, bool value)
		{
			set(object, pid, g_sfData, {static_cast<uint8_t>(value ? 1 : 0)});
		}

		void rational(uint32_t object, uint16_t pid, int32_t numerator, int32_t denominator)
		{
			std::vector<uint8_t> bytes(8);
			const auto put = [&bytes, this](int32_t value, size_t at)
			{
				const auto raw = static_cast<uint32_t>(value);
				for (size_t i = 0; i < 4; ++i)
					bytes[at + i] = static_cast<uint8_t>(raw >> (8 * (m_bigEndian ? 3 - i : i)));
			};
			put(numerator, 0);
			put(denominator, 4);
			set(object, pid, g_sfData, bytes);
		}

		// A string as UTF-16 units with a null terminator, in the file's byte order.
		std::vector<uint8_t> text(const std::string& value) const
		{
			std::vector<uint8_t> bytes;
			const auto put = [&bytes, this](uint16_t unit)
			{
				bytes.push_back(static_cast<uint8_t>(m_bigEndian ? unit >> 8 : unit));
				bytes.push_back(static_cast<uint8_t>(m_bigEndian ? unit : unit >> 8));
			};
			for (const char c : value)
				put(static_cast<uint16_t>(static_cast<unsigned char>(c)));
			put(0);
			return bytes;
		}

		void string(uint32_t object, uint16_t pid, const std::string& value)
		{
			set(object, pid, g_sfData, text(value));
		}

		void uid(uint32_t object, uint16_t pid, const Guid& id) { set(object, pid, g_sfData, {id.begin(), id.end()}); }

		// A mob id: 32 bytes, remembered for the mobs set's keys.
		std::vector<uint8_t> mobId(uint32_t object, uint64_t id)
		{
			std::vector<uint8_t> bytes(32);
			for (int i = 0; i < 8; ++i)
				bytes[static_cast<size_t>(i)] = static_cast<uint8_t>(id >> (8 * i));
			for (int i = 8; i < 32; ++i)
				bytes[static_cast<size_t>(i)] = static_cast<uint8_t>(i);
			set(object, g_pidMobId, g_sfData, bytes);
			return bytes;
		}

		void weakRef(uint32_t object, uint16_t pid, uint16_t keyPid, const std::vector<uint8_t>& key)
		{
			std::vector<uint8_t> value;
			const auto put16 = [&value, this](uint16_t v)
			{
				value.push_back(static_cast<uint8_t>(m_bigEndian ? v >> 8 : v));
				value.push_back(static_cast<uint8_t>(m_bigEndian ? v : v >> 8));
			};
			put16(0); // the referenced-properties table's tag
			put16(keyPid);
			value.push_back(static_cast<uint8_t>(key.size()));
			value.insert(value.end(), key.begin(), key.end());
			set(object, pid, g_sfWeakRef, value);
		}

		void strongRef(uint32_t object, uint16_t pid, uint32_t child)
		{
			set(object, pid, g_sfStrongRef, text(m_nodes[child].name));
		}

		// A vector or set of contained objects: the property names the collection, an index stream "<name> index"
		// lists the keys, and each element is a storage "<name>{<key>}" under the object, made with element().
		void collection(
			uint32_t object, uint16_t pid, const std::string& name, const std::vector<uint32_t>& elements, bool isSet)
		{
			set(object, pid, isSet ? g_sfSet : g_sfVector, text(name));
			for (size_t i = 0; i < elements.size(); ++i)
			{
				char suffix[32];
				std::snprintf(suffix, sizeof(suffix), "{%x}", static_cast<unsigned>(i + 1));
				m_nodes[elements[i]].name = name + suffix;
			}
			m_pending.push_back({object, name, elements, isSet});
		}

		// The key a set's index names an element by, for sets of mobs: the mob's id.
		void setElementKey(uint32_t element, const std::vector<uint8_t>& key) { m_elementKeys[element] = key; }

		void dataStreamRef(uint32_t object, uint16_t pid, const std::string& streamName)
		{
			std::vector<uint8_t> value{m_bigEndian ? uint8_t{'B'} : uint8_t{'L'}};
			const auto bytes = text(streamName);
			value.insert(value.end(), bytes.begin(), bytes.end());
			set(object, pid, g_sfDataStream, value);
		}

		void save(const fs::path& path)
		{
			// The objects' "properties" streams.
			for (size_t i = 0; i < m_nodes.size(); ++i)
			{
				if (m_nodes[i].type != 1 && m_nodes[i].type != 5)
					continue;
				std::vector<uint8_t> s;
				s.push_back(m_bigEndian ? 'B' : 'L');
				s.push_back(1); // the stored format's version
				const auto put16 = [&s, this](uint16_t v)
				{
					s.push_back(static_cast<uint8_t>(m_bigEndian ? v >> 8 : v));
					s.push_back(static_cast<uint8_t>(m_bigEndian ? v : v >> 8));
				};
				put16(static_cast<uint16_t>(m_nodes[i].props.size()));
				for (const auto& prop : m_nodes[i].props)
				{
					put16(prop.pid);
					put16(prop.form);
					put16(static_cast<uint16_t>(prop.value.size()));
				}
				for (const auto& prop : m_nodes[i].props)
					s.insert(s.end(), prop.value.begin(), prop.value.end());
				stream(static_cast<uint32_t>(i), "properties", std::move(s));
			}
			// The collections' index streams.
			for (const auto& pending : m_pending)
			{
				const auto& [object, name, elements, isSet] = pending;
				std::vector<uint8_t> index;
				const auto put32 = [&index, this](uint32_t v)
				{
					for (int i = 0; i < 4; ++i)
						index.push_back(static_cast<uint8_t>(v >> (8 * (m_bigEndian ? 3 - i : i))));
				};
				put32(static_cast<uint32_t>(elements.size()));
				put32(static_cast<uint32_t>(elements.size() + 1));
				put32(static_cast<uint32_t>(elements.size() + 1));
				if (isSet)
				{
					index.push_back(0x44);
					index.push_back(0x01); // the key's property id: MobID
					index.push_back(32);   // the key's size
				}
				for (size_t i = 0; i < elements.size(); ++i)
				{
					put32(static_cast<uint32_t>(i + 1)); // the local key, which names the element
					if (isSet)
					{
						put32(0); // the weak reference count
						const auto key = m_elementKeys.find(elements[i]);
						const std::vector<uint8_t>& bytes =
							key != m_elementKeys.end() ? key->second : std::vector<uint8_t>(32, 0xab);
						index.insert(index.end(), bytes.begin(), bytes.end());
					}
				}
				stream(object, name + " index", std::move(index));
			}
			m_pending.clear();

			writeContainer(path);
		}

	private:
		struct Prop
		{
			uint16_t pid;
			uint16_t form;
			std::vector<uint8_t> value;
		};
		struct Node
		{
			std::string name;
			int32_t parent = -1;
			uint8_t type = 0; // 1 storage, 2 stream, 5 root
			Guid clsid{};
			std::vector<uint8_t> data; // a stream's bytes
			std::vector<Prop> props;
			uint32_t start = 0;
			uint64_t size = 0;
		};
		struct Pending
		{
			uint32_t object;
			std::string name;
			std::vector<uint32_t> elements;
			bool isSet;
		};

		void writeContainer(const fs::path& path)
		{
			constexpr uint32_t miniCutoff = 4096;
			constexpr uint32_t miniSize = 64;
			constexpr uint32_t endOfChain = 0xfffffffe;
			constexpr uint32_t free = 0xffffffff;

			// The directory's order: the root, then every storage's storages in creation order, then the streams.
			std::vector<uint32_t> order;
			std::vector<int32_t> dirIndex(m_nodes.size(), -1);
			std::vector<uint32_t> todo{0};
			while (!todo.empty())
			{
				const uint32_t id = todo.back();
				todo.pop_back();
				dirIndex[id] = static_cast<int32_t>(order.size());
				order.push_back(id);
				for (size_t i = m_nodes.size(); i-- > 0;)
					if (m_nodes[i].parent == static_cast<int32_t>(id) && m_nodes[i].type == 1)
						todo.push_back(static_cast<uint32_t>(i));
			}
			for (size_t i = 0; i < m_nodes.size(); ++i)
				if (dirIndex[i] < 0)
				{
					dirIndex[i] = static_cast<int32_t>(order.size());
					order.push_back(static_cast<uint32_t>(i));
				}

			// The sectors: the directory, the mini stream, the streams, the mini FAT, the FAT.
			const auto dirSectors = static_cast<uint32_t>(((order.size() * 128) + m_sectorSize - 1) / m_sectorSize);
			std::vector<uint8_t> miniStream;
			std::vector<uint32_t> miniFat;
			std::vector<std::pair<uint32_t, uint32_t>> regular; // the node, its first sector
			uint32_t nextSector = dirSectors;
			const uint32_t firstMiniSector = nextSector;
			uint32_t miniStreamSectors = 0;
			for (const uint32_t id : order)
			{
				if (m_nodes[id].type != 2)
					continue;
				const auto& data = m_nodes[id].data;
				if (data.size() < miniCutoff)
				{
					m_nodes[id].start = static_cast<uint32_t>(miniStream.size() / miniSize);
					m_nodes[id].size = data.size();
					const auto units = static_cast<uint32_t>((data.size() + miniSize - 1) / miniSize);
					for (uint32_t u = 0; u < units; ++u)
						miniFat.push_back(u + 1 < units ? m_nodes[id].start + u + 1 : endOfChain);
					miniStream.insert(miniStream.end(), data.begin(), data.end());
					const uint64_t padding = (miniSize - (data.size() % miniSize)) % miniSize;
					miniStream.resize(miniStream.size() + padding, 0);
				}
				else
				{
					m_nodes[id].start = nextSector;
					m_nodes[id].size = data.size();
					nextSector += static_cast<uint32_t>((data.size() + m_sectorSize - 1) / m_sectorSize);
					regular.emplace_back(id, m_nodes[id].start);
				}
			}
			miniStreamSectors = static_cast<uint32_t>((miniStream.size() + m_sectorSize - 1) / m_sectorSize);
			// The mini stream's sectors come right after the directory, before the streams' own.
			for (auto& [id, first] : regular)
				first += miniStreamSectors;
			for (auto& node : m_nodes)
				if (node.type == 2 && node.size >= miniCutoff)
					node.start += miniStreamSectors;
			nextSector += miniStreamSectors;
			const uint32_t firstMiniFat = nextSector;
			const auto miniFatSectors = static_cast<uint32_t>(((miniFat.size() * 4) + m_sectorSize - 1) / m_sectorSize);
			nextSector += miniFatSectors;
			uint32_t fatSectors = 1;
			while (true)
			{
				const uint32_t total = nextSector + fatSectors;
				const uint32_t needed = ((total * 4) + m_sectorSize - 1) / m_sectorSize;
				if (needed == fatSectors)
					break;
				fatSectors = needed;
			}
			REQUIRE(fatSectors <= 109);
			const uint32_t totalSectors = nextSector + fatSectors;

			// The FAT.
			std::vector<uint32_t> fat(totalSectors, free);
			for (uint32_t s = 0; s + 1 < dirSectors; ++s)
				fat[s] = s + 1;
			if (dirSectors > 0)
				fat[dirSectors - 1] = endOfChain;
			for (uint32_t s = 0; s + 1 < miniStreamSectors; ++s)
				fat[firstMiniSector + s] = firstMiniSector + s + 1;
			if (miniStreamSectors > 0)
				fat[firstMiniSector + miniStreamSectors - 1] = endOfChain;
			for (const auto& [id, first] : regular)
			{
				const auto units = static_cast<uint32_t>((m_nodes[id].size + m_sectorSize - 1) / m_sectorSize);
				for (uint32_t u = 0; u + 1 < units; ++u)
					fat[first + u] = first + u + 1;
				if (units > 0)
					fat[first + units - 1] = endOfChain;
			}
			for (uint32_t s = 0; s + 1 < miniFatSectors; ++s)
				fat[firstMiniFat + s] = firstMiniFat + s + 1;
			if (miniFatSectors > 0)
				fat[firstMiniFat + miniFatSectors - 1] = endOfChain;
			for (uint32_t s = 0; s < fatSectors; ++s)
				fat[nextSector + s] = 0xfffffffd;

			// The directory entries.
			std::vector<uint8_t> directory(static_cast<size_t>(dirSectors) * m_sectorSize, 0);
			auto entry = [&directory](size_t index) { return directory.data() + (index * 128); };
			auto put16 = [](uint8_t* at, size_t offset, uint16_t v)
			{
				at[offset] = static_cast<uint8_t>(v);
				at[offset + 1] = static_cast<uint8_t>(v >> 8);
			};
			auto put32 = [](uint8_t* at, size_t offset, uint32_t v)
			{
				for (int b = 0; b < 4; ++b)
					at[offset + static_cast<size_t>(b)] = static_cast<uint8_t>(v >> (8 * b));
			};
			auto put64 = [](uint8_t* at, size_t offset, uint64_t v)
			{
				for (int b = 0; b < 8; ++b)
					at[offset + static_cast<size_t>(b)] = static_cast<uint8_t>(v >> (8 * b));
			};
			for (size_t i = 0; i < order.size(); ++i)
			{
				const Node& node = m_nodes[order[i]];
				uint8_t* at = entry(i);
				std::u16string wide;
				for (const char c : node.name)
					wide.push_back(static_cast<char16_t>(static_cast<unsigned char>(c)));
				wide.push_back(0);
				for (size_t u = 0; u < wide.size() && u < 32; ++u)
				{
					at[u * 2] = static_cast<uint8_t>(wide[u]);
					at[(u * 2) + 1] = static_cast<uint8_t>(wide[u] >> 8);
				}
				put16(at, 0x40, static_cast<uint16_t>(wide.size() * 2));
				at[0x42] = node.type;
				at[0x43] = 1; // black
				put32(at, 0x44, free);
				put32(at, 0x48, free);
				put32(at, 0x4c, free);
				for (size_t b = 0; b < 16; ++b)
					at[0x50 + b] = node.clsid[b];
				uint32_t start = node.start;
				if (node.type == 5)
					start = miniStreamSectors > 0 ? firstMiniSector : endOfChain;
				put32(at, 0x74, start);
				put64(at, 0x78, node.type == 5 ? miniStream.size() : node.size);
			}
			// Each storage's children: the first is its child, the rest its right siblings.
			for (size_t i = 0; i < order.size(); ++i)
			{
				if (m_nodes[order[i]].type != 1 && m_nodes[order[i]].type != 5)
					continue;
				int32_t previous = -1;
				for (size_t j = 0; j < m_nodes.size(); ++j)
					if (m_nodes[j].parent == static_cast<int32_t>(order[i]))
					{
						const int32_t self = dirIndex[j];
						if (previous < 0)
							put32(entry(i), 0x4c, static_cast<uint32_t>(self));
						else
							put32(entry(static_cast<size_t>(previous)), 0x48, static_cast<uint32_t>(self));
						previous = self;
					}
			}

			// The header.
			std::vector<uint8_t> header(m_sectorSize, 0);
			const uint8_t signature[8] = {0xd0, 0xcf, 0x11, 0xe0, 0xa1, 0xb1, 0x1a, 0xe1};
			std::copy(std::begin(signature), std::end(signature), header.begin());
			// The file kind's CLSID, in the header's CLSID field after the signature.
			const Guid& fileKind = m_sectorSize == 4096 ? g_sig4k : g_sig512;
			std::copy(fileKind.begin(), fileKind.end(), header.begin() + 8);
			auto put16h = [&header](size_t offset, uint16_t v)
			{
				header[offset] = static_cast<uint8_t>(v);
				header[offset + 1] = static_cast<uint8_t>(v >> 8);
			};
			auto put32h = [&header](size_t offset, uint32_t v)
			{
				for (int b = 0; b < 4; ++b)
					header[offset + static_cast<size_t>(b)] = static_cast<uint8_t>(v >> (8 * b));
			};
			put16h(0x18, 0x003e);
			put16h(0x1a, m_sectorSize == 4096 ? 4 : 3);
			put16h(0x1c, 0xfffe);
			put16h(0x1e, m_sectorSize == 4096 ? 12 : 9);
			put16h(0x20, 6);
			put32h(0x28, m_sectorSize == 4096 ? dirSectors : 0);
			put32h(0x2c, fatSectors);
			put32h(0x30, 0); // the directory starts at sector 0
			put32h(0x38, miniCutoff);
			put32h(0x3c, miniFatSectors > 0 ? firstMiniFat : endOfChain);
			put32h(0x40, miniFatSectors);
			put32h(0x44, endOfChain);
			put32h(0x48, 0);
			for (uint32_t s = 0; s < fatSectors && s < 109; ++s)
				put32h(0x4c + (4 * static_cast<size_t>(s)), nextSector + s);

			std::ofstream out(path, std::ios::binary | std::ios::trunc);
			REQUIRE(static_cast<bool>(out));
			const auto writeBytes = [&out, this](const uint8_t* data, size_t size)
			{
				out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
				const size_t padding = m_sectorSize - (size % m_sectorSize);
				if (padding < m_sectorSize && size % m_sectorSize != 0)
				{
					// As many as this writer's sectors need: a buffer shared by all writers would have the first
					// one's sector size, too few for a later writer with larger sectors.
					const std::vector<uint8_t> zeros(padding, 0);
					out.write(reinterpret_cast<const char*>(zeros.data()), static_cast<std::streamsize>(padding));
				}
			};
			writeBytes(header.data(), header.size() == m_sectorSize ? m_sectorSize : 512);
			writeBytes(directory.data(), directory.size());
			writeBytes(miniStream.data(), miniStream.size());
			for (const auto& [id, first] : regular)
			{
				static_cast<void>(first);
				writeBytes(m_nodes[id].data.data(), m_nodes[id].data.size());
			}
			std::vector<uint8_t> miniFatBytes(static_cast<size_t>(miniFatSectors) * m_sectorSize, 0);
			for (size_t i = 0; i < miniFat.size(); ++i)
				for (int b = 0; b < 4; ++b)
					miniFatBytes[(i * 4) + static_cast<size_t>(b)] = static_cast<uint8_t>(miniFat[i] >> (8 * b));
			writeBytes(miniFatBytes.data(), miniFatBytes.size());
			std::vector<uint8_t> fatBytes(static_cast<size_t>(fatSectors) * m_sectorSize, 0);
			for (size_t i = 0; i < fat.size(); ++i)
				for (int b = 0; b < 4; ++b)
					fatBytes[(i * 4) + static_cast<size_t>(b)] = static_cast<uint8_t>(fat[i] >> (8 * b));
			writeBytes(fatBytes.data(), fatBytes.size());
			out.close();
			REQUIRE(static_cast<bool>(out));
		}

		bool m_bigEndian;
		uint32_t m_sectorSize;
		std::vector<Node> m_nodes;
		std::map<uint32_t, std::vector<uint8_t>> m_elementKeys;
		std::vector<Pending> m_pending;
	};

	// The header and the content storage, ready for mobs to be added. Mob keys, which clips refer to, come back from
	// sourceMob and composition.
	struct AafFile
	{
		AafWriter w;
		uint32_t content = 0;
		std::vector<uint32_t> mobs;
		std::vector<uint32_t> essence;
		std::map<uint32_t, std::vector<uint32_t>> slots; // a mob's slots, in order
		std::map<uint32_t, std::vector<uint8_t>> keys;   // a mob's id, which clips refer to

		explicit AafFile(bool bigEndian = false, bool wideSectors = false) : w(bigEndian, wideSectors)
		{
			const uint32_t rootId = w.root();
			const uint32_t header = w.storage(rootId, "Header", g_clsHeader);
			content = w.storage(header, "Content", g_clsContentStorage);
			w.strongRef(rootId, g_pidRootHeader, header);
			w.strongRef(header, g_pidHeaderContent, content);
		}

		// A source mob whose slot plays sound, with its media embedded as a stream or referred to by a URL.
		uint32_t sourceMob(uint64_t id, const std::string& name, double sampleRate, int64_t length,
			const std::vector<uint8_t>* embedded, const std::string& url)
		{
			const uint32_t mob = w.element(content, "Mobs", static_cast<uint32_t>(mobs.size() + 1), g_clsSourceMob);
			const auto key = w.mobId(mob, id);
			w.string(mob, g_pidMobName, name);
			const uint32_t slot = addSlot(mob, "", static_cast<int32_t>(sampleRate));
			const uint32_t filler = w.storage(slot, "seg", g_clsFiller);
			w.weakRef(filler, g_pidDataDefinition, 0x1b01, {g_dataSound.begin(), g_dataSound.end()});
			w.integer(filler, g_pidLength, length);
			w.strongRef(slot, g_pidSlotSegment, filler);
			const uint32_t descriptor = w.storage(mob, "descriptor", g_clsWavDescriptor);
			w.rational(descriptor, g_pidSampleRate, static_cast<int32_t>(sampleRate), 1);
			w.strongRef(mob, g_pidEssenceDescription, descriptor);
			if (embedded != nullptr)
			{
				// The essence stream hangs off its essence data object, as in real files.
				const uint32_t data =
					w.element(content, "EssenceData", static_cast<uint32_t>(essence.size() + 1), g_clsEssenceData);
				w.set(data, g_pidEssenceMobId, g_sfData, key);
				w.stream(data, "Essence", *embedded);
				w.dataStreamRef(data, g_pidEssenceData, "Essence");
				essence.push_back(data);
			}
			if (!url.empty())
			{
				const uint32_t locator = w.element(descriptor, "Locators", 1, g_clsNetworkLocator);
				w.string(locator, g_pidUrlString, url);
				w.collection(descriptor, g_pidLocator, "Locators", {locator}, false);
			}
			mobs.push_back(mob);
			w.setElementKey(mob, key);
			keys[mob] = key;
			return mob;
		}

		// The id a clip's source reference uses to refer to a mob.
		const std::vector<uint8_t>& keyOf(uint32_t mob) const { return keys.at(mob); }

		uint32_t addSlot(uint32_t mob, const std::string& name, int32_t rateNum, int32_t rateDen = 1)
		{
			const auto& list = slots[mob];
			const uint32_t slot = w.element(mob, "Slots", static_cast<uint32_t>(list.size() + 1), g_clsTimelineMobSlot);
			w.integer(slot, g_pidSlotId, static_cast<int64_t>(list.size() + 1));
			if (!name.empty())
				w.string(slot, g_pidSlotName, name);
			w.rational(slot, g_pidEditRate, rateNum, rateDen);
			slots[mob].push_back(slot);
			return slot;
		}

		void setSegment(uint32_t slot, uint32_t segment) { w.strongRef(slot, g_pidSlotSegment, segment); }

		uint32_t composition(uint64_t id, const std::string& name)
		{
			const uint32_t mob =
				w.element(content, "Mobs", static_cast<uint32_t>(mobs.size() + 1), g_clsCompositionMob);
			const auto key = w.mobId(mob, id);
			w.string(mob, g_pidMobName, name);
			mobs.push_back(mob);
			w.setElementKey(mob, key);
			keys[mob] = key;
			return mob;
		}

		// The timecode a composition's timecode slot carries: frames at fps (a UInt16), drop-frame or not, in a slot
		// whose edit rate says whether the frames run slow (30000/1001 and the like).
		void timecodeSlot(uint32_t mob, int64_t start, int32_t fps, bool drop, int32_t rateNum = 0, int32_t rateDen = 1,
			const Guid& kind = g_dataTimecode)
		{
			const uint32_t slot = addSlot(mob, "", rateNum > 0 ? rateNum : fps, rateNum > 0 ? rateDen : 1);
			const uint32_t segment = w.storage(slot, "tc", g_clsTimecode);
			w.weakRef(segment, g_pidDataDefinition, 0x1b01, {kind.begin(), kind.end()});
			w.integer(segment, g_pidTimecodeStart, start);
			w.integer(segment, g_pidTimecodeFps, fps, 2);
			w.boolean(segment, g_pidTimecodeDrop, drop);
			w.strongRef(slot, g_pidSlotSegment, segment);
		}

		void finish(const fs::path& path)
		{
			for (const auto& [mob, list] : slots)
				w.collection(mob, g_pidMobSlots, "Slots", list, false);
			w.collection(content, g_pidMobs, "Mobs", mobs, true);
			if (!essence.empty())
				w.collection(content, g_pidEssenceDataList, "EssenceData", essence, false);
			w.save(path);
		}

		// A sequence of components, under its parent storage.
		uint32_t sequence(uint32_t parent, const std::string& name, const Guid& dataKind, int64_t length)
		{
			const uint32_t object = w.storage(parent, name, g_clsSequence);
			w.weakRef(object, g_pidDataDefinition, 0x1b01, {dataKind.begin(), dataKind.end()});
			w.integer(object, g_pidLength, length);
			return object;
		}

		// The sequence's components, children of the sequence made with clip(), filler(), transition() and gainGroup().
		void components(uint32_t sequence, const std::vector<uint32_t>& list)
		{
			w.collection(sequence, g_pidComponents, "Components", list, false);
		}

		// A nested scope: its slots are the segments themselves, and it plays the last one. The slots are made
		// under the scope with sequence(), filler() and clip(), then listed with scopeSlots().
		uint32_t nestedScope(uint32_t parent, int64_t length)
		{
			const uint32_t object = w.storage(parent, "scope", g_clsNestedScope);
			w.weakRef(object, g_pidDataDefinition, 0x1b01, {g_dataSound.begin(), g_dataSound.end()});
			w.integer(object, g_pidLength, length);
			return object;
		}

		void scopeSlots(uint32_t scope, const std::vector<uint32_t>& segments)
		{
			w.collection(scope, g_pidNestedScopeSlots, "Slots", segments, false);
		}

		uint32_t filler(uint32_t parent, int64_t length, const Guid& dataKind = g_dataSound)
		{
			const uint32_t object = w.storage(parent, "fill", g_clsFiller);
			w.weakRef(object, g_pidDataDefinition, 0x1b01, {dataKind.begin(), dataKind.end()});
			w.integer(object, g_pidLength, length);
			return object;
		}

		// A source clip: the mob it refers to, its start into the media and its length and fades, in the source slot's
		// edit rate. The source reference's SourceID is a MobID, plain data of 32 bytes.
		uint32_t clip(uint32_t parent, const std::vector<uint8_t>& mobKey, int64_t start, int64_t length,
			int64_t fadeIn = 0, int64_t fadeInType = 0, int64_t fadeOut = 0, int64_t fadeOutType = 0,
			const Guid& kind = g_dataSound)
		{
			const uint32_t object = w.storage(parent, "clip", g_clsSourceClip);
			w.weakRef(object, g_pidDataDefinition, 0x1b01, {kind.begin(), kind.end()});
			w.integer(object, g_pidLength, length);
			w.set(object, g_pidSourceId, g_sfData, mobKey);
			w.integer(object, g_pidSourceSlotId, 1);
			w.integer(object, g_pidStartTime, start);
			w.integer(object, g_pidFadeInLength, fadeIn);
			w.integer(object, g_pidFadeInType, fadeInType);
			w.integer(object, g_pidFadeOutLength, fadeOut);
			w.integer(object, g_pidFadeOutType, fadeOutType);
			return object;
		}

		// A dissolve transition between the components around it.
		uint32_t transition(uint32_t parent, int64_t length)
		{
			const uint32_t object = w.storage(parent, "tran", g_clsTransition);
			w.weakRef(object, g_pidDataDefinition, 0x1b01, {g_dataSound.begin(), g_dataSound.end()});
			w.integer(object, g_pidLength, length);
			const uint32_t group = w.storage(object, "group", g_clsOperationGroup);
			w.weakRef(group, g_pidGroupOperation, 0x1e01, {g_opMonoAudioDissolve.begin(), g_opMonoAudioDissolve.end()});
			w.strongRef(object, g_pidTransitionGroup, group);
			return object;
		}

		// A gain on the clips of an input segment, made in three steps: the group, its input, its level parameter.
		uint32_t gainGroup(uint32_t parent, int64_t length)
		{
			const uint32_t group = w.storage(parent, "gain", g_clsOperationGroup);
			w.weakRef(group, g_pidDataDefinition, 0x1b01, {g_dataSound.begin(), g_dataSound.end()});
			w.integer(group, g_pidLength, length);
			w.weakRef(group, g_pidGroupOperation, 0x1e01, {g_opMonoAudioGain.begin(), g_opMonoAudioGain.end()});
			return group;
		}

		// The clip the gain works on, a child of the group.
		void gainInput(uint32_t group, uint32_t input)
		{
			w.collection(group, g_pidGroupInputs, "InputSegments", {input}, false);
		}

		// The gain's Amplitude parameter: a constant level as a fraction of one, or control points at shares of the
		// group's duration, from 0 to 1, with their levels as fractions: {time num, time den, value num, value den}.
		void gainParameter(uint32_t group, const std::vector<std::array<int32_t, 4>>& points)
		{
			const auto indirect = [this](int32_t numerator, int32_t denominator)
			{
				std::vector<uint8_t> value{w.bigEndian() ? uint8_t{'B'} : uint8_t{'L'}};
				value.insert(value.end(), g_typeRational.begin(), g_typeRational.end());
				const auto put32 = [&value, this](int32_t v)
				{
					const auto raw = static_cast<uint32_t>(v);
					for (int i = 0; i < 4; ++i)
						value.push_back(static_cast<uint8_t>(raw >> (8 * (w.bigEndian() ? 3 - i : i))));
				};
				put32(numerator);
				put32(denominator);
				return value;
			};
			const uint32_t parameter = points.size() == 1 ? w.storage(group, "param", g_clsConstantValue)
														  : w.storage(group, "param", g_clsVaryingValue);
			w.uid(parameter, g_pidParameterDefinition, g_paramAmplitude);
			if (points.size() == 1)
			{
				w.set(parameter, g_pidConstantValue, g_sfData, indirect(points[0][2], points[0][3]));
			}
			else
			{
				std::vector<uint32_t> list;
				uint32_t key = 0;
				for (const auto& entry : points)
				{
					const uint32_t point = w.element(parameter, "PointList", ++key, g_clsControlPoint);
					w.rational(point, g_pidPointTime, entry[0], entry[1]);
					w.set(point, g_pidPointValue, g_sfData, indirect(entry[2], entry[3]));
					list.push_back(point);
				}
				w.collection(parameter, g_pidPointList, "PointList", list, false);
			}
			w.collection(group, g_pidGroupParameters, "Parameters", {parameter}, false);
		}
	};
}

TEST_CASE("aafFile.import puts the clips of an AAF file's audio tracks on new tracks", "[integration]")
{
	const bool bigEndian = GENERATE(false, true);
	const bool wideSectors = GENERATE(false, true);
	INFO("big-endian " << bigEndian << ", 4096-byte sectors " << wideSectors);
	const test::TempDir dir;
	writeFile(dir.path() / "mix" / "snare.wav", 44100, 2, 44100.0);
	writeFile(dir.path() / "mix" / "hat.wav", 4800, 1);
	writeFile(dir.path() / "kick.wav", 48000, 1);
	const std::vector<uint8_t> kick = fileBytes(dir.path() / "kick.wav");

	AafFile aaf(bigEndian, wideSectors);
	const uint32_t kickMob = aaf.sourceMob(1, "kick", 48000.0, 48000, &kick, "");
	const uint32_t snareMob = aaf.sourceMob(2, "snare", 44100.0, 44100, nullptr, "file:///D:/Sounds/snare.wav");
	aaf.sourceMob(3, "hat", 48000.0, 4800, nullptr, "file:///D:/Sounds/hat.wav");
	const uint32_t mix = aaf.composition(4, "Mix");
	aaf.timecodeSlot(mix, 25 * 3600LL, 25, false); // 01:00:00:00 at 25 fps
	const uint32_t dialog = aaf.addSlot(mix, "Dialog", 48000);
	const uint32_t dialogSegment = aaf.sequence(dialog, "seq", g_dataSound, 33600 + 48000);
	const uint32_t kickClip = aaf.clip(dialogSegment, aaf.keyOf(kickMob), 14400, 19200, 4800, 1);
	const uint32_t group = aaf.gainGroup(dialogSegment, 48000);
	const uint32_t snareClip = aaf.clip(group, aaf.keyOf(snareMob), 0, 48000);
	aaf.gainInput(group, snareClip);
	aaf.gainParameter(group, {{0, 1, 1, 2}});
	aaf.components(
		dialogSegment, {aaf.filler(dialogSegment, 24000), kickClip, aaf.transition(dialogSegment, 9600), group});
	aaf.setSegment(dialog, dialogSegment);
	const uint32_t video = aaf.addSlot(mix, "V1", 25);
	const uint32_t videoSegment = aaf.sequence(video, "seq", g_dataPicture, 2500);
	aaf.components(videoSegment, {aaf.clip(videoSegment, aaf.keyOf(kickMob), 0, 2500, 0, 0, 0, 0, g_dataPicture)});
	aaf.setSegment(video, videoSegment);
	const fs::path file = dir.path() / "mix" / "mix.aaf";
	aaf.finish(file);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	CHECK(run(client, "aafFile.tracks", {{"file", utf8(file)}}).at("tracks") ==
		Json::parse(
			R"([{"name": "Dialog", "type": "audio", "clips": 2}, {"name": "V1", "type": "video", "clips": 1}])"));

	const Json result = run(client, "aafFile.import", {{"file", utf8(file)}, {"position", 48000}});
	REQUIRE(result.at("tracks").size() == 1); // only the audio track; the video one is refused
	REQUIRE(result.at("media").size() == 2);
	REQUIRE(result.at("events").size() == 2);
	const Json project = run(client, "project.get");
	// The embedded kick is written where an unsaved project's recordings go; the snare is found next to the AAF file.
	const fs::path written = dir.path() / "settings" / "Recordings" / "kick.wav";
	CHECK(byId(project.at("media"), result.at("media")[0]).at("path") == utf8(written));
	CHECK(fileBytes(written) == kick);
	CHECK(byId(project.at("media"), result.at("media")[1]).at("path") == utf8(dir.path() / "mix" / "snare.wav"));

	const Json dialogTrack = byId(project.at("tracks"), result.at("tracks")[0]);
	CHECK(dialogTrack.at("name") == "Dialog");
	CHECK(dialogTrack.at("timeBase") == "linear");
	CHECK(byId(project.at("channels"), dialogTrack.at("channel")).at("format") == "mono");

	// After half a second of filler, 0.4 s of the kick from 0.3 s into the file; the dissolve moves the snare back by
	// 0.2 s, and its gain of one half is the event's volume.
	const Json first = byId(project.at("audioEvents"), result.at("events")[0]);
	CHECK(first.at("track") == result.at("tracks")[0]);
	CHECK(first.at("position") == 72000);
	CHECK(first.at("offset") == 14400);
	CHECK(first.at("length") == 19200);
	CHECK(first.at("fadeIn") == Json({{"length", 4800}, {"shape", "linear"}}));
	CHECK(first.at("crossfade").is_null());
	const Json second = byId(project.at("audioEvents"), result.at("events")[1]);
	CHECK(second.at("position") == 81600);
	CHECK(second.at("offset") == 0);
	CHECK(second.at("length") == 44100);
	CHECK(second.at("crossfade").at("from") == result.at("events")[0]);
	CHECK(second.at("crossfade").at("mode") == "equalGain");
	CHECK(second.at("volume").get<double>() == Approx(-6.0206).margin(0.001));

	CHECK(run(client, "history.get").at("steps").back().at("action") == "Import AAF file");
	run(client, "history.undo");
	const Json undone = run(client, "project.get");
	CHECK(undone.at("tracks").empty());
	CHECK(undone.at("audioEvents").empty());

	// tracks chooses audio tracks by their index.
	CHECK_THAT(reject(client, "aafFile.import", {{"file", utf8(file)}, {"tracks", {1}}}), ContainsSubstring("video"));
	CHECK_THAT(
		reject(client, "aafFile.import", {{"file", utf8(file)}, {"tracks", {5}}}), ContainsSubstring("no track 5"));
	const Json chosen = run(client, "aafFile.import", {{"file", utf8(file)}, {"tracks", {0}}});
	CHECK(chosen.at("tracks").size() == 1);
	CHECK(chosen.at("events").size() == 2);
	// importAllMedia also puts the hat, which no clip plays, into the pool.
	const Json all = run(client, "aafFile.import", {{"file", utf8(file)}, {"tracks", {0}}, {"importAllMedia", true}});
	REQUIRE(all.at("media").size() == 3);
	CHECK(byId(run(client, "project.get").at("media"), all.at("media")[2]).at("path") ==
		utf8(dir.path() / "mix" / "hat.wav"));
	// videoMarkers adds a marker where the video track's clip starts.
	const Json marked =
		run(client, "aafFile.import", {{"file", utf8(file)}, {"tracks", Json::array()}, {"videoMarkers", true}});
	CHECK(marked.at("markers").size() == 1);
	CHECK(marked.at("tracks").empty());
}

TEST_CASE("aafFile.import places clips at their timecode with placement timecode and absolute", "[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "take.wav", 48000, 1);
	AafFile aaf;
	const uint32_t takeMob = aaf.sourceMob(1, "take", 48000.0, 48000, nullptr, "file:///D:/take.wav");
	// The composition starts at 01:00:00:00 at 25 fps; its track runs at 48 kHz with a clip after half a second.
	const uint32_t mix = aaf.composition(2, "Mix");
	aaf.timecodeSlot(mix, 25 * 3600LL, 25, false);
	const uint32_t track = aaf.addSlot(mix, "Tour", 48000);
	const uint32_t tourSegment = aaf.sequence(track, "seq", g_dataSound, 48000);
	aaf.components(tourSegment, {aaf.filler(tourSegment, 24000), aaf.clip(tourSegment, aaf.keyOf(takeMob), 0, 24000)});
	aaf.setSegment(track, tourSegment);
	const fs::path file = dir.path() / "take.aaf";
	fs::copy(dir.path() / "take.wav", dir.path() / "take2.wav");
	aaf.finish(file);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "project.set", {{"frameRate", "25"}, {"startTime", 3600.0}});
	// At its own timecode: 01:00:00:12, half a second after the project's start at 01:00:00:00.
	Json result = run(client, "aafFile.import", {{"file", utf8(file)}, {"placement", "timecode"}});
	REQUIRE(result.at("events").size() == 1);
	Json project = run(client, "project.get");
	CHECK(byId(project.at("audioEvents"), result.at("events")[0]).at("position") == 24000);
	run(client, "history.undo");
	// The composition's start at its timecode, and the clips at their distances from it: the same at the same rate.
	result = run(client, "aafFile.import", {{"file", utf8(file)}, {"placement", "absolute"}});
	REQUIRE(result.at("events").size() == 1);
	project = run(client, "project.get");
	CHECK(byId(project.at("audioEvents"), result.at("events")[0]).at("position") == 24000);
	run(client, "history.undo");
	// A timecode before the project's start moves the start back to the first clip's timecode, 01:00:00:12.
	run(client, "project.set", {{"startTime", 3700.0}});
	result = run(client, "aafFile.import", {{"file", utf8(file)}, {"placement", "timecode"}});
	REQUIRE(result.at("events").size() == 1);
	project = run(client, "project.get");
	CHECK(project.at("startTime").get<double>() == Approx(3600.48).margin(1e-6));
	CHECK(byId(project.at("audioEvents"), result.at("events")[0]).at("position") == 0);
	run(client, "history.undo");
	// Absolute placement moves it to where the first clip goes: the composition's 01:00:00:00 and half a second.
	result = run(client, "aafFile.import", {{"file", utf8(file)}, {"placement", "absolute"}});
	REQUIRE(result.at("events").size() == 1);
	project = run(client, "project.get");
	CHECK(project.at("startTime").get<double>() == Approx(3600.5).margin(1e-6));
	CHECK(byId(project.at("audioEvents"), result.at("events")[0]).at("position") == 0);
}

TEST_CASE("aafFile.import moves the project's start back and shifts the timeline in one undo step", "[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "take.wav", 48000, 1);
	writeFile(dir.path() / "existing.wav", 96000, 1);
	AafFile aaf;
	const uint32_t takeMob = aaf.sourceMob(1, "take", 48000.0, 48000, nullptr, "file:///D:/take.wav");
	const uint32_t mix = aaf.composition(2, "Mix");
	aaf.timecodeSlot(mix, 25 * 3600LL, 25, false); // 01:00:00:00 at 25 fps
	const uint32_t track = aaf.addSlot(mix, "Tour", 48000);
	const uint32_t segment = aaf.sequence(track, "seq", g_dataSound, 24000);
	aaf.components(segment, {aaf.clip(segment, aaf.keyOf(takeMob), 0, 24000)});
	aaf.setSegment(track, segment);
	const fs::path file = dir.path() / "take.aaf";
	aaf.finish(file);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	constexpr gnubase::time::Ticks beat = gnubase::time::g_ticksPerQuarter;
	constexpr gnubase::time::Ticks shiftTicks =
		200 * beat;                           // 100 s at 120 BPM, the project's start moving back from 3700 s
	constexpr int64_t shiftSamples = 4800000; // and the same in samples at 48 kHz
	run(client, "project.set",
		{{"frameRate", "25"}, {"startTime", 3700.0}, {"length", 60.0}, {"tempoTrackActive", true}});
	// A ramp from the first tempo event keeps its length and shape: a new point goes at the old start's shift.
	run(client, "tempo.add", {{"position", 2 * beat}, {"bpm", 60.0}, {"ramp", true}});
	run(client, "signature.add", {{"bar", 2}, {"numerator", 3}, {"denominator", 4}});
	const ObjectId audioTrack =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<ObjectId>();
	const Json media = run(client, "media.add", {{"path", utf8(dir.path() / "existing.wav")}}).at("media");
	const Json clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip");
	const Json first = run(client, "audioEvent.add",
		{{"track", audioTrack}, {"clip", clip.at("id")}, {"position", 48000}, {"offset", 0}, {"length", 24000}})
						   .at("event");
	const Json second = run(client, "audioEvent.add",
		{{"track", audioTrack}, {"clip", clip.at("id")}, {"position", 120000}, {"offset", 0}, {"length", 24000}})
							.at("event");
	const ObjectId part =
		run(client, "event.toPart", {{"events", {second.at("id")}}}).at("events").at(0).get<ObjectId>();
	const Json lane =
		run(client, "automationLane.add", {{"track", audioTrack}, {"target", {{"type", "volume"}}}}).at("lane");
	run(client, "automationPoint.add",
		{{"lane", lane.at("id")},
			{"points", {{{"position", 24000}, {"value", 0.0}}, {{"position", 48000}, {"value", -6.0}}}}});
	run(client, "automationPoint.add",
		{{"lane", lane.at("id")}, {"trim", true}, {"points", {{{"position", 36000}, {"value", -3.0}}}}});
	const ObjectId midiTrack = run(client, "track.add", {{"type", "midi"}}).at("track").at("id").get<ObjectId>();
	const Json midiPart =
		run(client, "midiPart.add", {{"track", midiTrack}, {"position", 2 * beat}, {"length", 4 * beat}}).at("part");
	run(client, "note.add",
		{{"part", midiPart.at("id")},
			{"notes", {{{"position", beat / 2}, {"length", beat}, {"pitch", 60}, {"velocity", 0.5}}}}});
	const ObjectId markerTrack =
		run(client, "track.add", {{"type", "marker"}, {"timeBase", "linear"}}).at("track").at("id").get<ObjectId>();
	const ObjectId pointMarker =
		run(client, "marker.add", {{"track", markerTrack}, {"position", 120000}, {"name", "Point"}})
			.at("marker")
			.at("id")
			.get<ObjectId>();
	const ObjectId cycleMarker = run(client, "marker.add",
		{{"track", markerTrack}, {"type", "cycle"}, {"position", 200000}, {"end", 300000}, {"name", "Cycle"}})
									 .at("marker")
									 .at("id")
									 .get<ObjectId>();
	run(client, "track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
	run(client, "arranger.add", {{"position", 100000}, {"end", 200000}});
	run(client, "track.add", {{"type", "transpose"}, {"timeBase", "musical"}});
	run(client, "transpose.add", {{"position", 2 * beat}, {"value", 2}});
	run(client, "track.add", {{"type", "chord"}, {"timeBase", "musical"}});
	run(client, "chord.add", {{"position", 4 * beat}, {"chord", "C"}});
	run(client, "chord.follow", {{"track", midiTrack}, {"mode", "chords"}, {"sync", "direct"}});
	const int64_t cursor = 48000;
	const int64_t left = 24000;
	const int64_t right = 96000;
	const int64_t punchIn = 36000;
	const int64_t punchOut = 84000;
	run(client, "transport.set",
		{{"left", left}, {"right", right}, {"lockPunchToLocators", false}, {"punchInPosition", punchIn},
			{"punchOutPosition", punchOut}});
	run(client, "transport.locate", {{"position", cursor}});

	const Json imported = run(client, "aafFile.import", {{"file", utf8(file)}, {"placement", "timecode"}});
	REQUIRE(imported.at("events").size() == 1);
	const Json moved = run(client, "project.get");
	CHECK(moved.at("startTime").get<double>() == Approx(3600.0));
	CHECK(moved.at("length").get<double>() == Approx(160.0));
	CHECK(byId(moved.at("audioEvents"), imported.at("events")[0]).at("position") == 0);
	// Events and parts, including an event in an audio part.
	CHECK(byId(moved.at("audioEvents"), first.at("id")).at("position") == 48000 + shiftSamples);
	CHECK(byId(moved.at("audioEvents"), second.at("id")).at("position") == 120000 + shiftSamples);
	CHECK(byId(moved.at("audioParts"), part).at("position") == 120000 + shiftSamples);
	CHECK(byId(moved.at("midiParts"), midiPart.at("id")).at("position") == (2 * beat) + shiftTicks);
	CHECK(byId(moved.at("midiParts"), midiPart.at("id")).at("notes")[0].at("position") == beat / 2);
	// Automation, its trim curve and markers, both kinds.
	const Json movedLane = byId(moved.at("automation"), lane.at("id"));
	CHECK(movedLane.at("points")[0].at("position") == 24000 + shiftSamples);
	CHECK(movedLane.at("points")[1].at("position") == 48000 + shiftSamples);
	CHECK(movedLane.at("trim")[0].at("position") == 36000 + shiftSamples);
	REQUIRE(moved.at("markers").size() == 2);
	CHECK(byId(moved.at("markers"), pointMarker).at("position") == 120000 + shiftSamples);
	CHECK(byId(moved.at("markers"), cycleMarker).at("position") == 200000 + shiftSamples);
	CHECK(byId(moved.at("markers"), cycleMarker).at("end") == 300000 + shiftSamples);
	// Tempo and signature tracks: the ramp's new start point, the moved ramp, the signature bars.
	const Json movedTempo = Json::array(
		{{{"position", 0}, {"bpm", 120.0}, {"ramp", false}}, {{"position", shiftTicks}, {"bpm", 120.0}, {"ramp", true}},
			{{"position", (2 * beat) + shiftTicks}, {"bpm", 60.0}, {"ramp", true}}});
	CHECK(moved.at("tempoTrack") == movedTempo);
	REQUIRE(moved.at("signatures").size() == 2);
	CHECK(moved.at("signatures")[1].at("bar") == 52);
	// The arranger, transpose and chord tracks and the chord follow's source.
	const Json arranger = run(client, "arranger.get");
	REQUIRE(arranger.at("events").size() == 1);
	CHECK(arranger.at("events")[0].at("position") == 100000 + shiftSamples);
	CHECK(arranger.at("events")[0].at("end") == 200000 + shiftSamples);
	CHECK(run(client, "transpose.get").at("events")[0].at("position") == (2 * beat) + shiftTicks);
	const Json chords = run(client, "chord.get");
	CHECK(chords.at("events")[0].at("position") == (4 * beat) + shiftTicks);
	REQUIRE(chords.at("follow").size() == 1);
	CHECK(chords.at("follow")[0].at("source")[0].at("position") == (4 * beat) + shiftTicks);
	// The transport's cursor, locators and punch points move with the content.
	const Json transport = run(client, "transport.get");
	CHECK(transport.at("position") == cursor + shiftSamples);
	CHECK(transport.at("left") == left + shiftSamples);
	CHECK(transport.at("right") == right + shiftSamples);
	CHECK(transport.at("punchInPosition") == punchIn + shiftSamples);
	CHECK(transport.at("punchOutPosition") == punchOut + shiftSamples);

	// One undo step puts the start, the length and all the content back.
	run(client, "history.undo");
	const Json undone = run(client, "project.get");
	CHECK(undone.at("startTime").get<double>() == Approx(3700.0));
	CHECK(undone.at("length").get<double>() == Approx(60.0));
	REQUIRE(undone.at("audioEvents").size() == 2);
	CHECK(byId(undone.at("audioEvents"), first.at("id")).at("position") == 48000);
	CHECK(byId(undone.at("audioEvents"), second.at("id")).at("position") == 120000);
	CHECK(byId(undone.at("audioParts"), part).at("position") == 120000);
	CHECK(byId(undone.at("midiParts"), midiPart.at("id")).at("position") == 2 * beat);
	const Json undoneLane = byId(undone.at("automation"), lane.at("id"));
	CHECK(undoneLane.at("points")[0].at("position") == 24000);
	CHECK(undoneLane.at("points")[1].at("position") == 48000);
	CHECK(undoneLane.at("trim")[0].at("position") == 36000);
	REQUIRE(undone.at("markers").size() == 2);
	CHECK(byId(undone.at("markers"), pointMarker).at("position") == 120000);
	CHECK(byId(undone.at("markers"), cycleMarker).at("position") == 200000);
	CHECK(byId(undone.at("markers"), cycleMarker).at("end") == 300000);
	const Json oldTempo = Json::array(
		{{{"position", 0}, {"bpm", 120.0}, {"ramp", false}}, {{"position", 2 * beat}, {"bpm", 60.0}, {"ramp", true}}});
	CHECK(undone.at("tempoTrack") == oldTempo);
	REQUIRE(undone.at("signatures").size() == 2);
	CHECK(undone.at("signatures")[1].at("bar") == 2);
	const Json undoneArranger = run(client, "arranger.get");
	CHECK(undoneArranger.at("events")[0].at("position") == 100000);
	CHECK(undoneArranger.at("events")[0].at("end") == 200000);
	CHECK(run(client, "transpose.get").at("events")[0].at("position") == 2 * beat);
	const Json undoneChords = run(client, "chord.get");
	CHECK(undoneChords.at("events")[0].at("position") == 4 * beat);
	CHECK(undoneChords.at("follow")[0].at("source")[0].at("position") == 4 * beat);
}

TEST_CASE("aafFile.import shifts an inactive tempo map by the active tempo map's distance", "[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "take.wav", 48000, 1);
	AafFile aaf;
	const uint32_t takeMob = aaf.sourceMob(1, "take", 48000.0, 48000, nullptr, "file:///D:/take.wav");
	const uint32_t mix = aaf.composition(2, "Mix");
	aaf.timecodeSlot(mix, 25 * 3600LL, 25, false); // 01:00:00:00 at 25 fps
	const uint32_t track = aaf.addSlot(mix, "Tour", 48000);
	const uint32_t segment = aaf.sequence(track, "seq", g_dataSound, 24000);
	aaf.components(segment, {aaf.clip(segment, aaf.keyOf(takeMob), 0, 24000)});
	aaf.setSegment(track, segment);
	const fs::path file = dir.path() / "take.aaf";
	aaf.finish(file);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	constexpr gnubase::time::Ticks beat = gnubase::time::g_ticksPerQuarter;
	run(client, "project.set", {{"frameRate", "25"}, {"startTime", 3700.0}, {"length", 60.0}});
	// Fixed tempo mode at 120 BPM, with an inactive tempo track that starts at 60 and has an event at beat 8.
	run(client, "tempo.add", {{"position", 0}, {"bpm", 60.0}, {"ramp", false}});
	run(client, "tempo.add", {{"position", 8 * beat}, {"bpm", 90.0}, {"ramp", false}});
	const ObjectId midiTrack = run(client, "track.add", {{"type", "midi"}}).at("track").at("id").get<ObjectId>();
	const Json part =
		run(client, "midiPart.add", {{"track", midiTrack}, {"position", 8 * beat}, {"length", 2 * beat}}).at("part");
	REQUIRE(run(client, "project.get").at("tempoTrackActive") == false);

	// 100 s at the active 120 BPM are 200 beats, for the part and the inactive tempo event alike.
	constexpr gnubase::time::Ticks shift = 200 * beat;
	run(client, "aafFile.import", {{"file", utf8(file)}, {"placement", "timecode"}});
	const Json moved = run(client, "project.get");
	CHECK(byId(moved.at("midiParts"), part.at("id")).at("position") == (8 * beat) + shift);
	const Json expectedTempo = Json::array({{{"position", 0}, {"bpm", 60.0}, {"ramp", false}},
		{{"position", (8 * beat) + shift}, {"bpm", 90.0}, {"ramp", false}}});
	CHECK(moved.at("tempoTrack") == expectedTempo);
}

TEST_CASE("aafFile.import refuses to move the start while a track is frozen", "[integration]")
{
	const test::TempDir dir; // outlives the engine, which plays the freeze file
	writeFile(dir.path() / "take.wav", 48000, 1);
	writeFile(dir.path() / "existing.wav", 96000, 1);
	AafFile aaf;
	const uint32_t takeMob = aaf.sourceMob(1, "take", 48000.0, 48000, nullptr, "file:///D:/take.wav");
	const uint32_t mix = aaf.composition(2, "Mix");
	aaf.timecodeSlot(mix, 25 * 3600LL, 25, false); // 01:00:00:00 at 25 fps
	const uint32_t track = aaf.addSlot(mix, "Tour", 48000);
	const uint32_t segment = aaf.sequence(track, "seq", g_dataSound, 24000);
	aaf.components(segment, {aaf.clip(segment, aaf.keyOf(takeMob), 0, 24000)});
	aaf.setSegment(track, segment);
	const fs::path file = dir.path() / "take.aaf";
	aaf.finish(file);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 30}});
	run(client, "project.set", {{"frameRate", "25"}, {"startTime", 3700.0}});
	const ObjectId audioTrack = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"name", "Drums"}})
									.at("track")
									.at("id")
									.get<ObjectId>();
	const Json media = run(client, "media.add", {{"path", utf8(dir.path() / "existing.wav")}}).at("media");
	const Json clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip");
	run(client, "audioEvent.add",
		{{"track", audioTrack}, {"clip", clip.at("id")}, {"position", 0}, {"offset", 0}, {"length", 24000}});
	run(client, "project.save", {{"path", utf8(dir.path() / "song.dawproject")}, {"embedMedia", false}});
	const Json job = run(client, "track.freeze", {{"tracks", {audioTrack}}, {"tail", 0}});
	REQUIRE(gnubase::test::waitForJob(client, job.at("job").at("id").get<uint64_t>()).at("state") == "done");

	const Json before = run(client, "project.get");
	CHECK_THAT(reject(client, "aafFile.import", {{"file", utf8(file)}, {"placement", "timecode"}}),
		ContainsSubstring("Drums is frozen: unfreeze it"));
	CHECK(run(client, "project.get") == before);
}

TEST_CASE("aafFile.import refuses to move the start while recording or counting in", "[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "take.wav", 48000, 1);
	AafFile aaf;
	const uint32_t takeMob = aaf.sourceMob(1, "take", 48000.0, 48000, nullptr, "file:///D:/take.wav");
	const uint32_t mix = aaf.composition(2, "Mix");
	aaf.timecodeSlot(mix, 25 * 3600LL, 25, false); // 01:00:00:00 at 25 fps
	const uint32_t track = aaf.addSlot(mix, "Tour", 48000);
	const uint32_t segment = aaf.sequence(track, "seq", g_dataSound, 24000);
	aaf.components(segment, {aaf.clip(segment, aaf.keyOf(takeMob), 0, 24000)});
	aaf.setSegment(track, segment);
	const fs::path file = dir.path() / "take.aaf";
	aaf.finish(file);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 30}});
	run(client, "project.set", {{"frameRate", "25"}, {"startTime", 3700.0}});
	run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const Json before = run(client, "project.get");

	run(client, "transport.record");
	REQUIRE(run(client, "transport.get").at("recording") == true);
	CHECK_THAT(reject(client, "aafFile.import", {{"file", utf8(file)}, {"placement", "timecode"}}),
		ContainsSubstring("stop recording first"));
	CHECK(run(client, "project.get") == before);
	CHECK(run(client, "transport.get").at("recording") == true);
	run(client, "transport.stop");

	run(client, "metronome.set", {{"countIn", {{"enabled", true}}}});
	const Json beforeCountIn = run(client, "project.get");
	run(client, "transport.record");
	REQUIRE(run(client, "transport.get").at("countingIn") == true);
	CHECK_THAT(reject(client, "aafFile.import", {{"file", utf8(file)}, {"placement", "timecode"}}),
		ContainsSubstring("stop recording first"));
	CHECK(run(client, "project.get") == beforeCountIn);
	run(client, "transport.stop");
}

TEST_CASE("aafFile.import reads pull-down from the timecode slot's edit rate, as the OMF reader does", "[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "take.wav", 48000, 1);
	const std::vector<uint8_t> take = fileBytes(dir.path() / "take.wav");

	// A composition whose timecode slot runs at 2997/100, another way to write 29.97: its 30 fps frames run
	// slow, and a clip ten minutes in keeps its distance from the start when placed by timecode.
	AafFile slow;
	const uint32_t slowMob = slow.sourceMob(1, "take", 48000.0, 48000, &take, "");
	const uint32_t slowMix = slow.composition(2, "Mix");
	slow.timecodeSlot(slowMix, 30 * 3600LL, 30, false, 2997, 100); // 01:00:00:00, frames at 29.97
	const uint32_t slowTrack = slow.addSlot(slowMix, "Tour", 48000);
	const uint32_t slowSegment = slow.sequence(slowTrack, "seq", g_dataSound, 28800000 + 48000);
	slow.components(
		slowSegment, {slow.filler(slowSegment, 28800000), slow.clip(slowSegment, slow.keyOf(slowMob), 0, 48000)});
	slow.setSegment(slowTrack, slowSegment);
	const fs::path slowFile = dir.path() / "slow.aaf";
	slow.finish(slowFile);

	// One whose timecode slot counts in samples like the sound slots, at 25 fps: no pull-down, though a test of
	// 1000/1001 divisions reads 48000/1 as one.
	AafFile counted;
	const uint32_t countedMob = counted.sourceMob(1, "take", 48000.0, 48000, &take, "");
	const uint32_t countedMix = counted.composition(2, "Mix");
	counted.timecodeSlot(countedMix, 25 * 3600LL, 25, false, 48000, 1); // 01:00:00:00 at 25 fps
	const uint32_t countedTrack = counted.addSlot(countedMix, "Tour", 48000);
	const uint32_t countedSegment = counted.sequence(countedTrack, "seq", g_dataSound, 28800000 + 48000);
	counted.components(countedSegment,
		{counted.filler(countedSegment, 28800000), counted.clip(countedSegment, counted.keyOf(countedMob), 0, 48000)});
	counted.setSegment(countedTrack, countedSegment);
	const fs::path countedFile = dir.path() / "counted.aaf";
	counted.finish(countedFile);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "project.set", {{"frameRate", "29.97"}, {"startTime", 3600.0}});
	// 2997/100 at 30 fps is pull-down: the clip ten minutes in is at 01:09:59:12, which at 29.97 is 4203.6 s from
	// timecode zero, 603.6 s after the project's start at 48 kHz -- the same as absolute placement, which adds
	// its 600 s to the start's 3603.6 s. Without pull-down it would read 01:10:00:00, 0.6 s too far.
	Json result = run(client, "aafFile.import", {{"file", utf8(slowFile)}, {"placement", "timecode"}});
	REQUIRE(result.at("events").size() == 1);
	Json project = run(client, "project.get");
	CHECK(byId(project.at("audioEvents"), result.at("events")[0]).at("position") == 28972800);
	run(client, "history.undo");
	result = run(client, "aafFile.import", {{"file", utf8(slowFile)}, {"placement", "absolute"}});
	REQUIRE(result.at("events").size() == 1);
	project = run(client, "project.get");
	CHECK(byId(project.at("audioEvents"), result.at("events")[0]).at("position") == 28972800);
	run(client, "history.undo");

	run(client, "project.set", {{"frameRate", "25"}, {"startTime", 3600.0}});
	// 48000/1 at 25 fps is no pull-down: the clip ten minutes in is at 01:10:00:00, 600 s after the project's
	// start, at 48 kHz. With pull-down it would land 0.6 s early.
	result = run(client, "aafFile.import", {{"file", utf8(countedFile)}, {"placement", "timecode"}});
	REQUIRE(result.at("events").size() == 1);
	project = run(client, "project.get");
	CHECK(byId(project.at("audioEvents"), result.at("events")[0]).at("position") == 28800000);
	run(client, "history.undo");
	result = run(client, "aafFile.import", {{"file", utf8(countedFile)}, {"placement", "absolute"}});
	REQUIRE(result.at("events").size() == 1);
	project = run(client, "project.get");
	CHECK(byId(project.at("audioEvents"), result.at("events")[0]).at("position") == 28800000);
}

TEST_CASE("aafFile.import reads a varying gain as the event's volume curve", "[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "take.wav", 96000, 1); // two seconds, so the last gain point isn't clamped to the media
	AafFile aaf;
	const uint32_t takeMob = aaf.sourceMob(1, "take", 48000.0, 48000, nullptr, "file:///D:/take.wav");
	const uint32_t mix = aaf.composition(2, "Mix");
	const uint32_t track = aaf.addSlot(mix, "Tour", 48000);
	const uint32_t tourSegment = aaf.sequence(track, "seq", g_dataSound, 48000);
	const uint32_t group = aaf.gainGroup(tourSegment, 48000);
	aaf.gainInput(group, aaf.clip(group, aaf.keyOf(takeMob), 4800, 43200));
	// The gain falls to a half over the composition's first half second: points at shares 0, 1/2 and 1 of the group.
	aaf.gainParameter(group, {{0, 1, 1, 1}, {1, 2, 1, 2}, {1, 1, 1, 1}});
	aaf.components(tourSegment, {group});
	aaf.setSegment(track, tourSegment);
	const fs::path file = dir.path() / "mix.aaf";
	aaf.finish(file);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json result = run(client, "aafFile.import", {{"file", utf8(file)}});
	REQUIRE(result.at("events").size() == 1);
	const Json project = run(client, "project.get");
	const Json event = byId(project.at("audioEvents"), result.at("events")[0]);
	CHECK(event.at("position") == 0);
	CHECK(event.at("offset") == 4800);
	CHECK(event.at("length") == 43200);
	// The gain falls to a half over the composition's first half second: points at 0, 0.5 s and 1 s.
	const Json& curve = event.at("volumeCurve");
	REQUIRE(curve.size() == 3);
	CHECK(curve[0].at("position") == 4800);
	CHECK(curve[0].at("volume").get<double>() == Approx(0.0).margin(0.001));
	CHECK(curve[1].at("position") == 4800 + 24000);
	CHECK(curve[1].at("volume").get<double>() == Approx(-6.0206).margin(0.001));
	CHECK(curve[2].at("position") == 4800 + 48000);
}

TEST_CASE("aafFile.import refuses what it can't import", "[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "kick.wav", 4800, 1);
	const std::vector<uint8_t> kick = fileBytes(dir.path() / "kick.wav");
	AafFile aaf;
	const uint32_t kickMob = aaf.sourceMob(1, "kick", 48000.0, 4800, &kick, "");
	const uint32_t snareMob = aaf.sourceMob(2, "snare", 44100.0, 44100, nullptr, "file:///D:/Sounds/snare.wav");
	const uint32_t mix = aaf.composition(3, "Mix");
	const uint32_t track = aaf.addSlot(mix, "Dialog", 48000);
	const uint32_t trackSegment = aaf.sequence(track, "seq", g_dataSound, 44100);
	aaf.components(trackSegment,
		{aaf.clip(trackSegment, aaf.keyOf(kickMob), 0, 4800), aaf.clip(trackSegment, aaf.keyOf(snareMob), 0, 44100)});
	aaf.setSegment(track, trackSegment);
	const uint32_t video = aaf.addSlot(mix, "V1", 25);
	const uint32_t videoSegment = aaf.sequence(video, "seq", g_dataPicture, 2500);
	aaf.components(videoSegment, {aaf.clip(videoSegment, aaf.keyOf(kickMob), 0, 2500, 0, 0, 0, 0, g_dataPicture)});
	aaf.setSegment(video, videoSegment);
	const fs::path file = dir.path() / "mix.aaf";
	aaf.finish(file);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json empty = run(client, "project.get");

	CHECK_THAT(reject(client, "aafFile.tracks", {{"file", utf8(dir.path() / "kick.wav")}}),
		ContainsSubstring("is not an AAF file"));
	CHECK_THAT(reject(client, "aafFile.tracks", {{"file", utf8(dir.path() / "gone.aaf")}}), ContainsSubstring("gone"));
	CHECK_THAT(reject(client, "aafFile.import", {{"file", utf8(file)}, {"tracks", {1}}}), ContainsSubstring("video"));
	// The snare isn't where the AAF file says nor next to it. The kick, written before, is removed again.
	CHECK_THAT(reject(client, "aafFile.import", {{"file", utf8(file)}, {"tracks", {0}}}), ContainsSubstring("snare"));
	CHECK(run(client, "project.get") == empty);
	REQUIRE(fs::exists(dir.path() / "settings" / "Recordings"));
	CHECK(fs::is_empty(dir.path() / "settings" / "Recordings"));
}

TEST_CASE("aafFile.import reads a file another implementation wrote (pyaaf2)", "[integration]")
{
	const test::TempDir dir;
	// tests/data/pyaaf2-mix.aaf was made with pyaaf2 1.7.1 (MIT, from PyPI) by a script in a throwaway venv outside
	// this repository -- pyaaf2 is not a dependency of the project. The script opened a new AAF file and wrote a
	// composition with two sound tracks, "Dialog" and "Music": on Dialog, 0.5 s of filler, a clip of the "kick"
	// mob (a wav embedded in the file, 0.4 s from 0.3 s in, with a 0.1 s fade-in) and a clip of the "snare" mob
	// (1 s, its locator the URL file://localhost/C:/My%20Sounds/snare%20take.wav), overlapping in a 0.2 s
	// dissolve; on Music, a 1 s clip under an audio gain with a volume curve of three points (levels 1, 1/2, 1 at
	// shares 0, 1/2, 1 of the group); and a 30 fps drop-frame timecode slot at 30000/1001, starting 01:00:03:18.
	// pyaaf2 writes the same structures as the AAF SDK, so the file has what real files have.
	const fs::path file = dir.path() / "mix" / "pyaaf2-mix.aaf";
	fs::create_directories(file.parent_path());
	fs::copy_file(fs::path(GNUBASE_TEST_DATA_DIR) / "pyaaf2-mix.aaf", file);
	// The media file the snare's locator refers to, next to the AAF file under the name its URL decodes to.
	writeFile(dir.path() / "mix" / "snare take.wav", 48000, 1);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	CHECK(run(client, "aafFile.tracks", {{"file", utf8(file)}}).at("tracks") ==
		Json::parse(
			R"([{"name": "Dialog", "type": "audio", "clips": 2}, {"name": "Music", "type": "audio", "clips": 1}])"));

	const Json result = run(client, "aafFile.import", {{"file", utf8(file)}});
	REQUIRE(result.at("tracks").size() == 2);
	REQUIRE(result.at("media").size() == 2);
	REQUIRE(result.at("events").size() == 3);
	const Json project = run(client, "project.get");
	// The embedded kick is written where an unsaved project's recordings go; the snare is found next to the AAF
	// file, under the name its URL decodes to.
	const fs::path written = dir.path() / "settings" / "Recordings" / "kick.wav";
	CHECK(byId(project.at("media"), result.at("media")[0]).at("path") == utf8(written));
	CHECK(byId(project.at("media"), result.at("media")[1]).at("path") == utf8(dir.path() / "mix" / "snare take.wav"));

	const Json dialogTrack = byId(project.at("tracks"), result.at("tracks")[0]);
	CHECK(dialogTrack.at("name") == "Dialog");
	const Json musicTrack = byId(project.at("tracks"), result.at("tracks")[1]);
	CHECK(musicTrack.at("name") == "Music");

	// Dialog: after half a second of filler, 0.4 s of the kick from 0.3 s into the file; the dissolve moves the
	// snare back by 0.2 s and overlaps the kick.
	const Json first = byId(project.at("audioEvents"), result.at("events")[0]);
	CHECK(first.at("position") == 24000);
	CHECK(first.at("offset") == 14400);
	CHECK(first.at("length") == 19200);
	CHECK(first.at("fadeIn") == Json({{"length", 4800}, {"shape", "linear"}}));
	CHECK(first.at("crossfade").is_null());
	const Json second = byId(project.at("audioEvents"), result.at("events")[1]);
	CHECK(second.at("position") == 33600);
	CHECK(second.at("offset") == 0);
	CHECK(second.at("length") == 48000);
	CHECK(second.at("crossfade").at("from") == result.at("events")[0]);
	CHECK(second.at("crossfade").at("mode") == "equalGain");
	// Music: the gain's curve, points at shares 0, 1/2 and 1 of the group, with levels 1, 1/2 and 1.
	const Json third = byId(project.at("audioEvents"), result.at("events")[2]);
	CHECK(third.at("position") == 0);
	CHECK(third.at("offset") == 0);
	CHECK(third.at("length") == 48000);
	const Json& curve = third.at("volumeCurve");
	REQUIRE(curve.size() == 3);
	CHECK(curve[0].at("position") == 0);
	CHECK(curve[0].at("volume").get<double>() == Approx(0.0).margin(0.001));
	CHECK(curve[1].at("position") == 24000);
	CHECK(curve[1].at("volume").get<double>() == Approx(-6.0206).margin(0.001));
	CHECK(curve[2].at("position") == 48000);
	CHECK(curve[2].at("volume").get<double>() == Approx(0.0).margin(0.001));

	// The 30 fps timecode, drop-frame with frames at 30000/1001, reads 01:00:03:18: in a project at 29.97 drop-frame
	// starting at 01:00:00:00, the composition starts 3.6 s in and the clips keep their distances in time.
	run(client, "history.undo");
	run(client, "project.set", {{"frameRate", "29.97dfps"}, {"startTime", 3600.0}});
	const Json absolute = run(client, "aafFile.import", {{"file", utf8(file)}, {"placement", "absolute"}});
	const Json placed = run(client, "project.get");
	CHECK(byId(placed.at("audioEvents"), absolute.at("events")[2]).at("position") == 172800); // 3.6 s at 48 kHz
	CHECK(byId(placed.at("audioEvents"), absolute.at("events")[0]).at("position") == 196800); // 3.6 s + 0.5 s
	run(client, "history.undo");
	const Json timecoded = run(client, "aafFile.import", {{"file", utf8(file)}, {"placement", "timecode"}});
	const Json timed = run(client, "project.get");
	CHECK(byId(timed.at("audioEvents"), timecoded.at("events")[0]).at("position") == 196800);
}

TEST_CASE("aafFile.tracks takes the older data definitions for sound, picture and timecode", "[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "take.wav", 48000, 1);
	AafFile aaf;
	const uint32_t takeMob = aaf.sourceMob(1, "take", 48000.0, 48000, nullptr, "file:///D:/take.wav");
	const uint32_t mix = aaf.composition(2, "Mix");
	aaf.timecodeSlot(mix, 25 * 3600LL, 25, false, 0, 1, g_dataTimecodeOld);
	const uint32_t sound = aaf.addSlot(mix, "Sound", 48000);
	const uint32_t soundSegment = aaf.sequence(sound, "seq", g_dataSoundOld, 48000);
	aaf.components(soundSegment, {aaf.clip(soundSegment, aaf.keyOf(takeMob), 0, 48000, 0, 0, 0, 0, g_dataSoundOld)});
	aaf.setSegment(sound, soundSegment);
	const uint32_t video = aaf.addSlot(mix, "V1", 25);
	const uint32_t videoSegment = aaf.sequence(video, "seq", g_dataPictureOld, 2500);
	aaf.components(videoSegment, {aaf.clip(videoSegment, aaf.keyOf(takeMob), 0, 2500, 0, 0, 0, 0, g_dataPictureOld)});
	aaf.setSegment(video, videoSegment);
	const fs::path file = dir.path() / "mix.aaf";
	aaf.finish(file);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	// The tracks are of their types, not "other", and the timecode track is left out.
	CHECK(run(client, "aafFile.tracks", {{"file", utf8(file)}}).at("tracks") ==
		Json::parse(
			R"([{"name": "Sound", "type": "audio", "clips": 1}, {"name": "V1", "type": "video", "clips": 1}])"));
}

TEST_CASE("aafFile.import plays a nested scope's last slot, a segment itself", "[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "take.wav", 48000, 1);
	AafFile aaf;
	const uint32_t takeMob = aaf.sourceMob(1, "take", 48000.0, 48000, nullptr, "file:///D:/take.wav");
	const uint32_t mix = aaf.composition(2, "Mix");
	const uint32_t track = aaf.addSlot(mix, "Tour", 48000);
	// The scope's slots are segments; the last one, a sequence, is what plays.
	const uint32_t scope = aaf.nestedScope(track, 48000);
	const uint32_t fillerSegment = aaf.filler(scope, 24000);
	const uint32_t inner = aaf.sequence(scope, "inner", g_dataSound, 48000);
	aaf.components(inner, {aaf.clip(inner, aaf.keyOf(takeMob), 0, 24000)});
	aaf.scopeSlots(scope, {fillerSegment, inner});
	aaf.setSegment(track, scope);
	const fs::path file = dir.path() / "mix.aaf";
	aaf.finish(file);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	CHECK(run(client, "aafFile.tracks", {{"file", utf8(file)}}).at("tracks") ==
		Json::parse(R"([{"name": "Tour", "type": "audio", "clips": 1}])"));
	const Json result = run(client, "aafFile.import", {{"file", utf8(file)}});
	REQUIRE(result.at("events").size() == 1);
	const Json event = byId(run(client, "project.get").at("audioEvents"), result.at("events")[0]);
	CHECK(event.at("position") == 0);
	CHECK(event.at("offset") == 0);
	CHECK(event.at("length") == 24000);
}

TEST_CASE("the AAF container reads a stream of many sectors and ends a directory walk at a ring", "[integration]")
{
	const test::TempDir dir;
	// A stream of many sectors: 64 MB in 4096-byte sectors, 16384 of them, read back whole.
	std::vector<uint8_t> big(64u << 20);
	for (size_t i = 0; i < big.size(); ++i)
		big[i] = static_cast<uint8_t>((i * 31) + 7);
	{
		AafWriter w(false, true);
		const uint32_t rootId = w.root();
		const uint32_t object = w.storage(rootId, "obj", g_clsHeader);
		w.stream(object, "big", big);
		w.save(dir.path() / "big.aaf");
	}
	{
		const aaf::cfb::File file(dir.path() / "big.aaf");
		const aaf::cfb::Node* object = file.child(file.root(), u"obj");
		REQUIRE(object != nullptr);
		const aaf::cfb::Node* stream = file.child(*object, u"big");
		REQUIRE(stream != nullptr);
		CHECK(stream->size == big.size());
		std::vector<uint8_t> read;
		file.readStream(*stream, read);
		CHECK(read == big);
	}

	// A directory whose sibling links form a ring: the walk remembers the entries it has seen, so it ends.
	{
		AafWriter w;
		const uint32_t rootId = w.root();
		w.storage(rootId, "A", g_clsHeader);
		w.storage(rootId, "B", g_clsHeader);
		const fs::path ring = dir.path() / "ring.aaf";
		w.save(ring);
		// Link B's right sibling back to A, so the walk from the root's child runs around the ring.
		auto bytes = fileBytes(ring);
		const auto u16at = [&bytes](size_t at) { return static_cast<uint16_t>(bytes[at] | (bytes[at + 1] << 8)); };
		size_t entryA = 0;
		size_t entryB = 0;
		// The directory starts at sector 0, right after the header.
		for (size_t entry = 0; 512 + ((entry + 1) * 128) <= bytes.size(); ++entry)
		{
			const size_t at = 512 + (entry * 128);
			if (u16at(at + 0x40) == 4 && bytes[at] != 0)
			{
				if (bytes[at] == 'A')
					entryA = entry;
				else if (bytes[at] == 'B')
					entryB = entry;
			}
		}
		REQUIRE(entryA != entryB);
		const size_t atB = 512 + (entryB * 128);
		for (int b = 0; b < 4; ++b)
			bytes[atB + 0x48 + static_cast<size_t>(b)] = static_cast<uint8_t>(entryA >> (8 * b));
		std::ofstream out(ring, std::ios::binary | std::ios::trunc);
		out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		out.close();
		REQUIRE(static_cast<bool>(out));

		const aaf::cfb::File file(ring);
		CHECK(file.child(file.root(), u"A") != nullptr);
		CHECK(file.child(file.root(), u"nope") == nullptr);
	}
}

TEST_CASE(
	"the AAF container refuses directory links that lead out of the directory, in unused entries too", "[integration]")
{
	const test::TempDir dir;
	const fs::path plain = dir.path() / "plain.aaf";
	{
		AafWriter w;
		const uint32_t rootId = w.root();
		w.storage(rootId, "A", g_clsHeader);
		w.storage(rootId, "B", g_clsHeader);
		w.save(plain);
	}
	const std::vector<uint8_t> bytes = fileBytes(plain);
	// The directory is the first two sectors, right after the header: eight entries of 128 bytes, the root first.
	// Six are in use, for the root, the two storages and the properties stream of each, and the rest of the second
	// sector is two unused entries, all zeros.
	constexpr size_t directory = 512;
	constexpr size_t entrySize = 128;
	constexpr size_t entries = 8;
	constexpr size_t typeAt = 0x42;
	constexpr size_t leftAt = 0x44;
	constexpr size_t rightAt = 0x48;
	constexpr size_t childAt = 0x4c;
	constexpr uint32_t none = 0xffffffff; // the format's "no entry"
	REQUIRE(bytes.size() >= directory + (entries * entrySize));
	size_t used = 0;
	size_t unused = 0;
	for (size_t entry = 1; entry < entries; ++entry)
	{
		if (bytes[directory + (entry * entrySize) + typeAt] == 0)
			unused = entry;
		else
			used = entry;
	}
	REQUIRE(used != 0);
	REQUIRE(unused != 0);

	int files = 0;
	// The file with one link of an entry changed, and with the root's child link leading to that entry if asked.
	const auto changed = [&](size_t entry, size_t field, uint32_t link, bool rootLeadsThere = false)
	{
		std::vector<uint8_t> copy = bytes;
		const auto put = [&copy](size_t at, uint32_t value)
		{
			for (size_t b = 0; b < 4; ++b)
				copy[at + b] = static_cast<uint8_t>(value >> (8 * b));
		};
		put(directory + (entry * entrySize) + field, link);
		if (rootLeadsThere)
			put(directory + childAt, static_cast<uint32_t>(entry));
		const fs::path path = dir.path() / ("links" + std::to_string(++files) + ".aaf");
		std::ofstream out(path, std::ios::binary | std::ios::trunc);
		out.write(reinterpret_cast<const char*>(copy.data()), static_cast<std::streamsize>(copy.size()));
		out.close();
		REQUIRE(static_cast<bool>(out));
		return path;
	};
	const auto opens = [](const fs::path& path)
	{
		try
		{
			const aaf::cfb::File file(path);
			return true;
		}
		catch (const aaf::cfb::Error&)
		{
			return false;
		}
	};

	// The root's child is an unused entry whose left link is far beyond the directory: the walk for a child of the
	// root would go there. The file is refused when it opens, before anything walks its directory.
	const fs::path crafted = changed(unused, leftAt, 0x7fffff00, true);
	REQUIRE(!opens(crafted));
	// An unused entry's links are checked like any other's, whichever link it is, and so is the first entry that
	// isn't there.
	CHECK(!opens(changed(unused, rightAt, static_cast<uint32_t>(entries))));
	CHECK(!opens(changed(unused, childAt, 0x10000000)));
	// A negative link that isn't "no entry" is none either: in an unused entry and in one in use.
	CHECK(!opens(changed(unused, leftAt, 0x80000000)));
	CHECK(!opens(changed(unused, childAt, 0xfffffffe)));
	CHECK(!opens(changed(used, rightAt, 0x80000004)));
	CHECK(!opens(changed(used, leftAt, 0xfffffffe)));
	// "No entry" and an entry of the directory stay what they are, as in the zero-filled entry above.
	CHECK(opens(plain));
	CHECK(opens(changed(unused, leftAt, none)));
	CHECK(opens(changed(unused, rightAt, static_cast<uint32_t>(entries - 1))));
	{
		// The root's child is an unused entry that leads on to an entry in use: the walk passes it and stays inside.
		const aaf::cfb::File file(changed(unused, leftAt, static_cast<uint32_t>(used), true));
		CHECK(file.child(file.root(), u"nope") == nullptr);
	}

	// The import dialog reads a file's tracks as soon as it is chosen.
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	CHECK_THAT(reject(client, "aafFile.tracks", {{"file", utf8(crafted)}}), ContainsSubstring("directory"));
}

namespace
{
	// The objects of a file that the export wrote: storages with their properties.
	struct StoredObjects
	{
		struct Property
		{
			uint16_t form = 0;
			std::vector<uint8_t> value;
		};
		aaf::cfb::File container;

		explicit StoredObjects(const fs::path& file) : container(file) {}

		std::vector<uint8_t> bytesOf(const aaf::cfb::Node& node) const
		{
			std::vector<uint8_t> bytes;
			container.readStream(node, bytes);
			return bytes;
		}

		static uint16_t u16(const std::vector<uint8_t>& bytes, size_t at)
		{
			return static_cast<uint16_t>(bytes.at(at) | (bytes.at(at + 1) << 8));
		}

		std::map<uint16_t, Property> propertiesOf(const aaf::cfb::Node& storage) const
		{
			const aaf::cfb::Node* stream = container.child(storage, u"properties");
			REQUIRE(stream != nullptr);
			const std::vector<uint8_t> bytes = bytesOf(*stream);
			std::map<uint16_t, Property> properties;
			size_t value = 4 + (size_t{6} * u16(bytes, 2));
			for (size_t at = 4; at < 4 + (size_t{6} * u16(bytes, 2)); at += 6)
			{
				const auto from = bytes.begin() + static_cast<std::ptrdiff_t>(value);
				properties[u16(bytes, at)] = {u16(bytes, at + 2), {from, from + u16(bytes, at + 4)}};
				value += u16(bytes, at + 4);
			}
			CHECK(value == bytes.size());
			return properties;
		}

		static std::u16string nameOf(const std::vector<uint8_t>& value)
		{
			std::u16string name;
			for (size_t at = 0; at + 3 < value.size(); at += 2)
				name.push_back(static_cast<char16_t>(u16(value, at)));
			return name;
		}

		// Calls each with every property of an object and of the objects it owns.
		void visit(const aaf::cfb::Node& storage,
			const std::function<void(const aaf::cfb::Node&, uint16_t, const Property&)>& each) const
		{
			for (const auto& [pid, property] : propertiesOf(storage))
			{
				each(storage, pid, property);
				if (property.form == g_sfStrongRef)
				{
					const aaf::cfb::Node* child = container.child(storage, nameOf(property.value));
					REQUIRE(child != nullptr);
					visit(*child, each);
				}
				else if (property.form == g_sfVector || property.form == g_sfSet)
				{
					const std::u16string name = nameOf(property.value);
					for (int i = 0;; ++i)
					{
						char suffix[16];
						std::snprintf(suffix, sizeof(suffix), "{%x}", static_cast<unsigned>(i));
						const std::string narrow = suffix;
						const aaf::cfb::Node* child =
							container.child(storage, name + std::u16string(narrow.begin(), narrow.end()));
						if (child == nullptr)
							break;
						visit(*child, each);
					}
				}
			}
		}
	};

	// An engine with clips of media files in a folder and linear audio tracks, which exports AAF files into it and
	// imports them into another engine.
	struct AafExport
	{
		test::TempDir dir;
		Engine engine{gnubase::audio::makeBackends(), dir.path() / "settings"};
		Client client{engine};
		Engine importing{gnubase::audio::makeBackends(), dir.path() / "importing"};
		Client reader{importing};

		Json clip(const char* file, const char* name)
		{
			const Json media =
				run(client, "media.add", {{"path", utf8(dir.path() / fs::u8path(file))}}).at("media").at("id");
			return run(client, "clip.add", {{"media", media}, {"name", name}}).at("clip").at("id");
		}

		Json track(const char* name)
		{
			return run(client, "track.add", {{"type", "audio"}, {"name", name}, {"timeBase", "linear"}})
				.at("track")
				.at("id");
		}

		Json event(const Json& on, const Json& of, int64_t position, int64_t offset, int64_t length)
		{
			return run(client, "audioEvent.add",
				{{"track", on}, {"clip", of}, {"position", position}, {"offset", offset}, {"length", length}})
				.at("event")
				.at("id");
		}

		// The events that aafFile.import makes of an exported file.
		Json imported(const fs::path& file)
		{
			const Json result = run(reader, "aafFile.import", {{"file", utf8(file)}});
			const Json project = run(reader, "project.get");
			Json events = Json::array();
			for (const Json& id : result.at("events"))
				events.push_back(byId(project.at("audioEvents"), id));
			return events;
		}

		// [position, offset, length] of the events the export of a track with options plays.
		Json exported(const Json& track, Json options = Json::object())
		{
			const fs::path file = dir.path() / "out.aaf";
			options["file"] = utf8(file);
			options["tracks"] = Json::array({track});
			if (!options.contains("embedMedia"))
				options["embedMedia"] = false;
			run(client, "aafFile.export", options);
			Json events = Json::array();
			for (const Json& found : imported(file))
				events.push_back({found.at("position"), found.at("offset"), found.at("length")});
			return events;
		}
	};
}

TEST_CASE("aafFile.export writes audio tracks into an AAF file that aafFile.import reads back", "[integration]")
{
	const bool embed = GENERATE(true, false);
	INFO("embedMedia " << embed);
	AafExport f;
	writeFile(f.dir.path() / "kick drum.wav", 48000, 1);
	writeFile(f.dir.path() / "snare.wav", 44100, 2, 44100.0);
	const Json kick = f.clip("kick drum.wav", "Kick");
	const Json snare = f.clip("snare.wav", "Snare");
	const Json drums = f.track("Drums");
	const Json other = f.track("Other");
	const Json midi = run(f.client, "track.add", {{"type", "midi"}}).at("track").at("id");
	const Json faded = f.event(drums, kick, 48000, 4800, 24000);
	run(f.client, "audioEvent.setFades",
		{{"event", faded}, {"fadeIn", {{"length", 4800}, {"shape", "linear"}}},
			{"fadeOut", {{"length", 2400}, {"shape", "equalPower"}}}});
	run(f.client, "audioEvent.set", {{"event", faded}, {"volume", -6.0}});
	f.event(drums, snare, 96000, 11025, 22050); // from a quarter of a second into the file at 44.1 kHz
	const Json curve = f.event(other, kick, 0, 0, 48000);
	run(f.client, "audioEvent.setVolumeCurve",
		{{"event", curve}, {"points", {{{"position", 0}, {"volume", 0.0}}, {{"position", 24000}, {"volume", -12.0}}}}});
	run(f.client, "project.set", {{"frameRate", "25"}, {"startTime", 3600.0}});

	const fs::path file = f.dir.path() / "mix.aaf";
	CHECK(run(f.client, "aafFile.export", {{"file", utf8(file)}, {"embedMedia", embed}}) ==
		Json{{"tracks", 2}, {"events", 3}});
	CHECK_THAT(reject(f.client, "aafFile.export", {{"file", utf8(file)}, {"tracks", {midi}}}),
		ContainsSubstring("isn't an audio track"));

	// Embedded media come from the AAF file, references lead to the files, also with a space in the name.
	if (embed)
	{
		fs::remove(f.dir.path() / "kick drum.wav");
		fs::remove(f.dir.path() / "snare.wav");
	}
	const Json listed = run(f.reader, "aafFile.tracks", {{"file", utf8(file)}});
	CHECK(listed.at("tracks") ==
		Json::parse(R"([{"name": "Drums", "type": "audio", "clips": 2}, {"name": "Other", "type": "audio",
			"clips": 1}])"));
	CHECK(listed.at("start") == "01:00:00:00");
	CHECK(listed.at("framesPerSecond") == 25.0);
	CHECK(listed.at("media") == 2);
	CHECK(listed.at("embeddedMedia") == (embed ? 2 : 0));

	const Json events = f.imported(file);
	REQUIRE(events.size() == 3);
	CHECK(events[0].at("position") == 48000);
	CHECK(events[0].at("offset") == 4800);
	CHECK(events[0].at("length") == 24000);
	CHECK(events[0].at("fadeIn") == Json{{"length", 4800}, {"shape", "linear"}});
	CHECK(events[0].at("fadeOut") == Json{{"length", 2400}, {"shape", "equalPower"}});
	CHECK(events[0].at("volume").get<double>() == Approx(-6.0).margin(0.001));
	CHECK(events[1].at("position") == 96000);
	CHECK(events[1].at("offset") == 11025);
	CHECK(events[1].at("length") == 22050);
	CHECK(events[1].at("volume") == 0.0);
	REQUIRE(events[2].at("volumeCurve").size() >= 2);
	CHECK(events[2].at("volumeCurve")[0].at("volume").get<double>() == Approx(0.0).margin(0.001));
	CHECK(events[2].at("volumeCurve")[1].at("position") == 24000);
	CHECK(events[2].at("volumeCurve")[1].at("volume").get<double>() == Approx(-12.0).margin(0.001));

	// Only what lies between the locators, moved to the file's start.
	if (!embed)
		CHECK(f.exported(drums, {{"range", {{"start", 60000}, {"end", 100800}}}}) ==
			Json::parse("[[0, 16800, 12000], [36000, 11025, 4410]]"));
	// A failed export leaves no file behind.
	const fs::path failed = f.dir.path() / "failed.aaf";
	fs::remove(f.dir.path() / "kick drum.wav");
	CHECK_THAT(reject(f.client, "aafFile.export", {{"file", utf8(failed)}}), ContainsSubstring("kick drum"));
	CHECK(!fs::exists(failed));
}

TEST_CASE("aafFile.export writes crossfades as transitions, a linear one as a dissolve", "[integration]")
{
	AafExport f;
	writeFile(f.dir.path() / "long.wav", 96000, 1);
	const Json clip = f.clip("long.wav", "Long");
	const Json track = f.track("Tour");
	const Json a = f.event(track, clip, 0, 0, 48000);
	const Json b = f.event(track, clip, 40000, 0, 24000);
	const fs::path file = f.dir.path() / "out.aaf";
	const auto crossfaded = [&](const Json& options)
	{
		Json parameters = {{"from", a}, {"to", b}};
		parameters.update(options);
		run(f.client, "crossfade.set", parameters);
		run(f.client, "aafFile.export", {{"file", utf8(file)}, {"embedMedia", false}});
		const Json events = f.imported(file);
		REQUIRE(events.size() == 2);
		CHECK(events[0].at("length") == 48000);
		CHECK(events[1].at("position") == 40000);
		CHECK(events[1].at("crossfade").at("from") == events[0].at("id"));
		return events[1].at("crossfade");
	};
	Json crossfade = crossfaded(Json::object());
	CHECK(crossfade.at("mode") == "equalGain");
	CHECK(crossfade.at("shape") == "linear");
	CHECK(gnubase::engine::aaf::read(file).tracks.at(0).clips.at(1).dissolve);
	crossfade = crossfaded({{"mode", "equalPower"}});
	CHECK(crossfade.at("mode") == "equalPower");
	CHECK(!gnubase::engine::aaf::read(file).tracks.at(0).clips.at(1).dissolve);
	crossfade = crossfaded(
		{{"mode", "custom"}, {"shape", "linear"}, {"outShape", "equalPower"}, {"length", 6000}, {"outLength", 4000}});
	CHECK(crossfade.at("mode") == "custom");
	CHECK(crossfade.at("length") == 6000);
	CHECK(crossfade.at("outLength") == 4000);
}

TEST_CASE("aafFile.export writes muted events without volume with mutedEvents", "[integration]")
{
	AafExport f;
	writeFile(f.dir.path() / "long.wav", 96000, 1);
	const Json clip = f.clip("long.wav", "Long");
	const Json track = f.track("Tour");
	f.event(track, clip, 0, 0, 48000);
	run(f.client, "audioEvent.set", {{"event", f.event(track, clip, 24000, 0, 48000)}, {"mute", true}});
	const Json muted = {{"mutedEvents", true}};
	const auto volumes = [&f]
	{
		Json found = Json::array();
		for (const Json& event : f.imported(f.dir.path() / "out.aaf"))
			found.push_back(event.at("volume").get<double>());
		return found;
	};
	CHECK(f.exported(track) == Json::parse("[[0, 0, 48000]]"));
	// Treated as deleted, a muted event doesn't hide the one behind it.
	CHECK(f.exported(track, muted) == Json::parse("[[0, 0, 48000], [48000, 24000, 24000]]"));
	CHECK(volumes() == Json{0.0, -144.0});
	run(f.client, "settings.set", {{"key", "editing.treatMutedAudioLikeDeleted"}, {"value", false}});
	CHECK(f.exported(track, muted) == Json::parse("[[0, 0, 24000], [24000, 0, 48000]]"));
	CHECK(volumes() == Json{0.0, -144.0});
	// Moved to a frame (of 1920 samples), an audible event shortens the muted one before it, which it would overlap,
	// and keeps its start. A muted one with nothing left is left out.
	run(f.client, "project.set", {{"frameRate", "25"}});
	const Json frames = {{"mutedEvents", true}, {"quantizeToFrames", true}};
	const Json before = f.track("Muted before");
	run(f.client, "audioEvent.set", {{"event", f.event(before, clip, 0, 0, 48000)}, {"mute", true}});
	f.event(before, clip, 47000, 1000, 24000);
	CHECK(f.exported(before, frames) == Json::parse("[[0, 0, 46080], [46080, 1000, 24000]]"));
	CHECK(volumes() == Json{-144.0, 0.0});
	const Json shorter = f.track("Muted within the frame");
	run(f.client, "audioEvent.set", {{"event", f.event(shorter, clip, 46500, 0, 10000)}, {"mute", true}});
	f.event(shorter, clip, 47000, 1000, 24000);
	CHECK(f.exported(shorter, frames) == Json::parse("[[46080, 1000, 24000]]"));
}

TEST_CASE("aafFile.export describes AIFF files and WAV files with long chunks by their headers", "[integration]")
{
	const bool aiff = GENERATE(true, false);
	const bool embed = GENERATE(true, false);
	INFO("AIFF " << aiff << ", embedMedia " << embed);
	AafExport f;
	const std::string name = aiff ? "horn.aif" : "horn.wav";
	const fs::path horn = f.dir.path() / name;
	writeFile(horn, 48000, 1, 48000.0, aiff ? AudioFormat::Aiff : AudioFormat::Wav);
	if (!aiff)
	{
		// A chunk of more than 64 KiB, which a property can't hold, before the samples.
		std::vector<uint8_t> bytes = fileBytes(horn);
		constexpr uint32_t size = 70000;
		std::vector<uint8_t> chunk{'J', 'U', 'N', 'K'};
		for (unsigned shift = 0; shift < 32; shift += 8)
			chunk.push_back(static_cast<uint8_t>(size >> shift));
		chunk.resize(8 + size);
		bytes.insert(bytes.begin() + 12, chunk.begin(), chunk.end());
		const auto form = static_cast<uint32_t>(bytes.size() - 8);
		for (unsigned i = 0; i < 4; ++i)
			bytes[4 + i] = static_cast<uint8_t>(form >> (8 * i));
		std::ofstream(horn, std::ios::binary)
			.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	}
	const Json track = f.track("Brass");
	f.event(track, f.clip(name.c_str(), "Horn"), 0, 4800, 24000);
	CHECK(f.exported(track, {{"embedMedia", embed}}) == Json::parse("[[0, 4800, 24000]]"));
	// The media file that the import found or wrote is the exported one, with its extension.
	const fs::path found = fs::u8path(run(f.reader, "project.get").at("media").at(0).at("path").get<std::string>());
	CHECK(fs::equivalent(found, horn) == !embed);
	CHECK(found.extension() == horn.extension());
	CHECK(fileBytes(found) == fileBytes(horn));

	// The descriptor's Summary: the header with the chunks that say how the samples are stored, up to the samples.
	const StoredObjects stored(f.dir.path() / "out.aaf");
	std::vector<std::string> summaries;
	stored.visit(stored.container.root(),
		[&](const aaf::cfb::Node& storage, uint16_t pid, const StoredObjects::Property& property)
		{
			if (pid != (aiff ? g_pidAifcSummary : g_pidWavSummary))
				return;
			CHECK(storage.clsid == (aiff ? g_clsAifcDescriptor : g_clsWavDescriptor));
			summaries.emplace_back(property.value.begin(), property.value.end());
		});
	REQUIRE(summaries.size() == 1);
	const std::string& summary = summaries.front();
	REQUIRE(summary.size() > 20);
	CHECK(summary.size() < 200);
	CHECK(summary.substr(0, 4) == (aiff ? "FORM" : "RIFF"));
	CHECK(summary.find(aiff ? "COMM" : "fmt ") != std::string::npos);
	CHECK(summary.substr(summary.size() - 8, 4) == (aiff ? "SSND" : "data"));
}

TEST_CASE("aafFile.export writes names with any characters", "[integration]")
{
	AafExport f;
	// Not next to the AAF file, where the import would find it without the path of its URL.
	const char* path = "Kl\u00e4nge/Bl\u00e4ser \u65e5\u672c \U0001d11e.wav";
	const fs::path horn = f.dir.path() / fs::u8path(path);
	writeFile(horn, 48000);
	const std::string trackName = "Gr\u00fc\u00dfe \u65e5\u672c \U0001d11e";
	const std::string clipName = "Fanf\u00e4r\u00e9 \U0001d11e";
	const Json track = f.track(trackName.c_str());
	f.event(track, f.clip(path, clipName.c_str()), 0, 0, 24000);
	const fs::path file = f.dir.path() / "out.aaf";
	run(f.client, "aafFile.export", {{"file", utf8(file)}, {"embedMedia", false}});
	CHECK(run(f.reader, "aafFile.tracks", {{"file", utf8(file)}}).at("tracks").at(0).at("name") == trackName);
	const Json events = f.imported(file);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("name") == clipName);
	const Json project = run(f.reader, "project.get");
	CHECK(project.at("tracks").at(0).at("name") == trackName);
	CHECK(fs::equivalent(fs::u8path(project.at("media").at(0).at("path").get<std::string>()), horn));
}

TEST_CASE("aafFile.tracks shows a drop-frame timecode, and none for a file without one", "[integration]")
{
	AafExport f;
	f.track("Tour");
	run(f.client, "project.set", {{"frameRate", "29.97dfps"}, {"startTime", 3600.0}});
	const fs::path file = f.dir.path() / "drop.aaf";
	run(f.client, "aafFile.export", {{"file", utf8(file)}});
	Json listed = run(f.reader, "aafFile.tracks", {{"file", utf8(file)}});
	CHECK(listed.at("start") == "01:00:00;00");
	CHECK(listed.at("framesPerSecond") == 29.97);

	AafFile bare;
	const uint32_t mix = bare.composition(1, "Mix");
	const uint32_t track = bare.addSlot(mix, "Tour", 48000);
	bare.setSegment(track, bare.sequence(track, "seq", g_dataSound, 0));
	const fs::path untimed = f.dir.path() / "untimed.aaf";
	bare.finish(untimed);
	listed = run(f.reader, "aafFile.tracks", {{"file", utf8(untimed)}});
	CHECK(listed.at("tracks").size() == 1);
	CHECK(!listed.contains("start"));
	CHECK(!listed.contains("framesPerSecond"));
}

TEST_CASE("aafFile.export copies, consolidates and converts media files and moves clips to frames", "[integration]")
{
	AafExport f;
	writeFile(f.dir.path() / "long.wav", 96000, 1);
	const Json track = f.track("Tour");
	f.event(track, f.clip("long.wav", "Long"), 1000, 24000, 24000);
	const fs::path media = f.dir.path() / "out Media";

	// With handles of a tenth of a second, into the folder next to the AAF file.
	CHECK(f.exported(track, {{"consolidate", true}, {"handleLength", 100}, {"sampleSize", 24}}) ==
		Json::parse("[[1000, 4800, 24000]]"));
	const auto portion = AudioFileReader::open(utf8(media / "long.wav"));
	CHECK(portion->info().frames == 24000 + 9600);
	CHECK(portion->info().sampleFormat == SampleFormat::Int24);
	// Copies of the whole files, into a chosen folder.
	CHECK(f.exported(track, {{"copyMedia", true}, {"mediaFolder", utf8(f.dir.path() / "copies")}}) ==
		Json::parse("[[1000, 24000, 24000]]"));
	CHECK(fileBytes(f.dir.path() / "copies" / "long.wav") == fileBytes(f.dir.path() / "long.wav"));
	// A frame at 25 frames per second has 1920 samples.
	run(f.client, "project.set", {{"frameRate", "25"}});
	CHECK(f.exported(track, {{"quantizeToFrames", true}}) == Json::parse("[[1920, 24000, 24000]]"));
}

TEST_CASE("an exported AAF file defines what it refers to, in a container other programs can read", "[integration]")
{
	AafExport f;
	writeFile(f.dir.path() / "long.wav", 96000, 1);
	const Json clip = f.clip("long.wav", "Long");
	const Json track = f.track("Tour");
	for (int64_t i = 0; i < 300; ++i) // enough storages for several levels of the directory's trees and FAT sectors
		run(f.client, "audioEvent.set", {{"event", f.event(track, clip, i * 200, i, 100)}, {"volume", -i % 7}});
	const fs::path file = f.dir.path() / "out.aaf";
	run(f.client, "aafFile.export", {{"file", utf8(file)}});
	CHECK(f.imported(file).size() == 300);

	// The definitions that weak references name: a set for each path in the root's "referenced properties", with the
	// keys in the set's index, and every weak reference in the header's objects names one of them.
	const StoredObjects stored(file);
	const aaf::cfb::File& container = stored.container;
	const aaf::cfb::Node* paths = container.child(container.root(), u"referenced properties");
	REQUIRE(paths != nullptr);
	const std::vector<uint8_t> table = stored.bytesOf(*paths);
	std::vector<std::string> targets; // the bytes of each set's index
	const aaf::cfb::Node* at = &container.root();
	std::string index;
	for (size_t i = 7; i < table.size(); i += 2)
	{
		if (StoredObjects::u16(table, i) == 0)
		{
			targets.push_back(index);
			at = &container.root();
			continue;
		}
		const StoredObjects::Property property = stored.propertiesOf(*at).at(StoredObjects::u16(table, i));
		const std::u16string name = StoredObjects::nameOf(property.value);
		if (property.form == g_sfStrongRef)
		{
			at = container.child(*at, name);
			REQUIRE(at != nullptr);
			continue;
		}
		const aaf::cfb::Node* stream = container.child(*at, name + u" index");
		REQUIRE(stream != nullptr);
		const std::vector<uint8_t> bytes = stored.bytesOf(*stream);
		index.assign(bytes.begin(), bytes.end());
	}
	CHECK(targets.size() == StoredObjects::u16(table, 1));
	int references = 0;
	stored.visit(container.root(),
		[&](const aaf::cfb::Node& /*storage*/, uint16_t pid, const StoredObjects::Property& property)
		{
			if (property.form != g_sfWeakRef)
				return;
			++references;
			const std::string key(property.value.begin() + 5, property.value.end());
			INFO("property " << pid);
			CHECK(targets.at(StoredObjects::u16(property.value, 0)).find(key) != std::string::npos);
		});
	CHECK(references > 1000);

#ifdef _WIN32
	// Windows' own reader of these containers finds the storages by the order of the directory's trees.
	IStorage* storage = nullptr;
	REQUIRE(StgOpenStorageEx(file.c_str(), STGM_READ | STGM_SHARE_DENY_WRITE, STGFMT_STORAGE, 0, nullptr, nullptr,
				IID_IStorage, reinterpret_cast<void**>(&storage)) == S_OK);
	size_t found = 0;
	const std::function<void(IStorage&)> open = [&](IStorage& parent)
	{
		IEnumSTATSTG* entries = nullptr;
		REQUIRE(parent.EnumElements(0, nullptr, 0, &entries) == S_OK);
		for (STATSTG entry{}; entries->Next(1, &entry, nullptr) == S_OK;)
		{
			const std::wstring name = entry.pwcsName;
			CoTaskMemFree(entry.pwcsName);
			++found;
			if (entry.type == STGTY_STORAGE)
			{
				IStorage* child = nullptr;
				REQUIRE(parent.OpenStorage(
							name.c_str(), nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, nullptr, 0, &child) == S_OK);
				open(*child);
				child->Release();
				continue;
			}
			IStream* child = nullptr;
			REQUIRE(parent.OpenStream(name.c_str(), nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &child) == S_OK);
			std::vector<char> bytes(entry.cbSize.LowPart);
			ULONG read = 0;
			CHECK(child->Read(bytes.data(), entry.cbSize.LowPart, &read) == S_OK);
			CHECK(read == entry.cbSize.LowPart);
			child->Release();
		}
		entries->Release();
	};
	open(*storage);
	storage->Release();
	CHECK(found > 1000);
#endif
}
