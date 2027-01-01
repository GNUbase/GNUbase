// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/fst/presetfile.h"

#include <algorithm>
#include <cstring>

namespace gnubase::pluginhost::fst
{
	namespace
	{
		constexpr uint32_t g_file = 0x43636e4b;      // "CcnK"
		constexpr uint32_t g_values = 0x4678436b;    // "FxCk"
		constexpr uint32_t g_chunk = 0x46504368;     // "FPCh"
		constexpr uint32_t g_bankChunk = 0x46424368; // "FBCh"
		constexpr uint32_t g_formatVersion = 1;
		constexpr uint32_t g_bankVersion = 2; // the first that has the selected program
		constexpr size_t g_nameSize = 28;
		constexpr size_t g_bankReserved = 124; // after the selected program

		class Writer
		{
		public:
			void u32(uint32_t value)
			{
				for (int shift = 24; shift >= 0; shift -= 8)
					bytes.push_back(static_cast<uint8_t>(value >> static_cast<unsigned>(shift)));
			}

			std::vector<uint8_t> bytes;
		};

		class Reader
		{
		public:
			Reader(const uint8_t* data, size_t size) : m_data(data), m_size(size) {}

			// The next bytes, or nullptr, also for every later call, if there are fewer.
			const uint8_t* take(size_t size)
			{
				if (m_failed || m_size - m_at < size)
				{
					m_failed = true;
					return nullptr;
				}
				m_at += size;
				return m_data + (m_at - size);
			}

			uint32_t u32()
			{
				const uint8_t* at = take(4);
				if (at == nullptr)
					return 0;
				return (uint32_t{at[0]} << 24U) | (uint32_t{at[1]} << 16U) | (uint32_t{at[2]} << 8U) | at[3];
			}

			size_t left() const { return m_failed ? 0 : m_size - m_at; }
			bool failed() const { return m_failed; }

		private:
			const uint8_t* m_data;
			size_t m_size;
			size_t m_at = 0;
			bool m_failed = false;
		};
	}

	std::vector<uint8_t> writePresetFile(const PresetFile& preset)
	{
		Writer body; // everything after the file's size
		const bool bank = preset.bank && preset.hasChunk;
		if (bank)
			body.u32(g_bankChunk);
		else
			body.u32(preset.hasChunk ? g_chunk : g_values);
		body.u32(bank ? g_bankVersion : g_formatVersion);
		body.u32(static_cast<uint32_t>(preset.pluginId));
		body.u32(static_cast<uint32_t>(preset.pluginVersion));
		body.u32(static_cast<uint32_t>(preset.hasChunk ? preset.count : static_cast<int32_t>(preset.values.size())));
		if (bank)
		{
			body.u32(static_cast<uint32_t>(std::max(preset.program, 0)));
			body.bytes.resize(body.bytes.size() + g_bankReserved);
		}
		else
		{
			std::string name = preset.name.substr(0, g_nameSize - 1);
			name.resize(g_nameSize);
			body.bytes.insert(body.bytes.end(), name.begin(), name.end());
		}
		if (preset.hasChunk)
		{
			body.u32(static_cast<uint32_t>(preset.chunk.size()));
			body.bytes.insert(body.bytes.end(), preset.chunk.begin(), preset.chunk.end());
		}
		else
		{
			for (const float value : preset.values)
			{
				uint32_t bits = 0;
				std::memcpy(&bits, &value, sizeof(bits));
				body.u32(bits);
			}
		}
		Writer file;
		file.u32(g_file);
		file.u32(static_cast<uint32_t>(body.bytes.size()));
		file.bytes.insert(file.bytes.end(), body.bytes.begin(), body.bytes.end());
		return std::move(file.bytes);
	}

	std::optional<PresetFile> readPresetFile(const uint8_t* data, size_t size)
	{
		Reader reader(data, size);
		if (reader.u32() != g_file)
			return std::nullopt;
		reader.u32(); // the file's size, which some programs write wrong
		const uint32_t kind = reader.u32();
		if (kind != g_values && kind != g_chunk && kind != g_bankChunk)
			return std::nullopt;
		const uint32_t version = reader.u32();
		PresetFile preset;
		preset.bank = kind == g_bankChunk;
		preset.hasChunk = kind != g_values;
		preset.pluginId = static_cast<int32_t>(reader.u32());
		preset.pluginVersion = static_cast<int32_t>(reader.u32());
		preset.count = static_cast<int32_t>(reader.u32());
		if (preset.bank)
		{
			const uint32_t program = reader.u32();
			if (version >= g_bankVersion)
				preset.program = static_cast<int32_t>(program);
			reader.take(g_bankReserved);
		}
		else if (const uint8_t* name = reader.take(g_nameSize))
		{
			preset.name.assign(name, std::find(name, name + g_nameSize, uint8_t{0}));
		}
		const uint32_t count = preset.hasChunk ? reader.u32() : static_cast<uint32_t>(preset.count);
		if (reader.failed() || count > reader.left() / (preset.hasChunk ? 1 : sizeof(float)))
			return std::nullopt;
		if (preset.hasChunk)
		{
			const uint8_t* chunk = reader.take(count);
			preset.chunk.assign(chunk, chunk + count);
			return preset;
		}
		preset.values.resize(count);
		for (float& value : preset.values)
		{
			const uint32_t bits = reader.u32();
			std::memcpy(&value, &bits, sizeof(value));
		}
		return preset;
	}
}
