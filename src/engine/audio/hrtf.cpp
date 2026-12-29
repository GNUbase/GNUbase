// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/hrtf.h"

#include "platform/log.h"
#include "platform/process.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		constexpr char g_magic[8] = {'G', 'B', 'H', 'R', 'T', 'F', '0', '1'};
		constexpr uint32_t g_sourceRate = 48000;
		constexpr uint32_t g_sourceTaps = 256;
		constexpr uint32_t g_ears = 2;
		constexpr uint32_t g_orders = 4;
		constexpr size_t g_headerSize = 8 + (4 * 4);

		uint32_t readUint32(const uint8_t* data)
		{
			return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
				(static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
		}

		float readFloat(const uint8_t* data)
		{
			const uint32_t bits = readUint32(data);
			float value = 0.0f;
			std::memcpy(&value, &bits, sizeof(value));
			return value;
		}

		// The filters of orders 1 to 4 as the file stores them, at 48 kHz.
		struct BuiltIn
		{
			std::array<std::vector<float>, g_orders + 1> order; // index 1 to 4
		};

		std::optional<std::vector<uint8_t>> readResource()
		{
			const std::filesystem::path relative = std::filesystem::path("hrtf") / "sadie-ii-ku100.hrtf";
			const std::filesystem::path resources = std::filesystem::u8path(GNUBASE_SOURCE_RESOURCES_DIR);
			const std::filesystem::path executable = platform::currentExecutablePath();
			const std::array<std::filesystem::path, 2> candidates = {
				executable.empty() ? std::filesystem::path() : executable.parent_path() / "resources" / relative,
				resources / relative};
			for (const std::filesystem::path& path : candidates)
			{
				if (path.empty())
					continue;
				std::ifstream file(path, std::ios::binary);
				if (!file)
					continue;
				std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
				if (!bytes.empty())
					return bytes;
			}
			logging::error("Cannot find the built-in HRTF set {}", (resources / relative).u8string());
			return std::nullopt;
		}

		std::shared_ptr<const BuiltIn> builtIn()
		{
			static const std::shared_ptr<const BuiltIn> set = []() -> std::shared_ptr<const BuiltIn>
			{
				const std::optional<std::vector<uint8_t>> bytes = readResource();
				if (!bytes.has_value())
					return std::shared_ptr<const BuiltIn>();
				const std::vector<uint8_t>& data = *bytes;
				if (data.size() < g_headerSize || std::memcmp(data.data(), g_magic, sizeof(g_magic)) != 0)
				{
					logging::error("The built-in HRTF set is damaged");
					return std::shared_ptr<const BuiltIn>();
				}
				const uint32_t rate = readUint32(data.data() + 8);
				const uint32_t taps = readUint32(data.data() + 12);
				const uint32_t ears = readUint32(data.data() + 16);
				const uint32_t orders = readUint32(data.data() + 20);
				if (rate != g_sourceRate || taps != g_sourceTaps || ears != g_ears || orders != g_orders)
				{
					logging::error("The built-in HRTF set has an unexpected format");
					return std::shared_ptr<const BuiltIn>();
				}
				size_t components = 0;
				for (uint32_t order = 1; order <= g_orders; ++order)
					components += (order + 1) * (order + 1);
				const size_t expected = g_headerSize + (components * g_ears * g_sourceTaps * sizeof(float));
				if (data.size() != expected)
				{
					logging::error("The built-in HRTF set is incomplete");
					return std::shared_ptr<const BuiltIn>();
				}
				auto result = std::make_shared<BuiltIn>();
				const uint8_t* at = data.data() + g_headerSize;
				for (uint32_t order = 1; order <= g_orders; ++order)
				{
					const size_t count = (order + 1) * (order + 1) * g_ears * g_sourceTaps;
					std::vector<float>& values = result->order[order];
					values.resize(count);
					for (size_t i = 0; i < count; ++i)
					{
						values[i] = readFloat(at);
						at += sizeof(float);
					}
				}
				return result;
			}();
			return set;
		}

		// One sample of the source filter at a fractional position, zero past its ends.
		float at(const std::vector<float>& source, size_t offset, double position)
		{
			const size_t index = static_cast<size_t>(position);
			if (index >= g_sourceTaps)
				return 0.0f;
			const double fraction = position - static_cast<double>(index);
			float value = source[offset + index];
			if (fraction > 0.0 && index + 1 < g_sourceTaps)
				value += static_cast<float>(fraction) * (source[offset + index + 1] - value);
			return value;
		}
	}

	std::shared_ptr<const BinauralFilters> binauralFilters(int order, double sampleRate)
	{
		if (order < 1 || order > static_cast<int>(g_orders) || !(sampleRate > 0.0))
			return nullptr;
		const std::shared_ptr<const BuiltIn> source = builtIn();
		if (!source)
			return nullptr;
		const int64_t rate = std::max<int64_t>(1, std::llround(sampleRate));
		static std::mutex mutex;
		static std::map<std::pair<int, int64_t>, std::shared_ptr<const BinauralFilters>> cache;
		const auto key = std::make_pair(order, rate);
		const std::scoped_lock lock(mutex);
		if (const auto found = cache.find(key); found != cache.end())
			return found->second;
		const size_t components = static_cast<size_t>(order + 1) * static_cast<size_t>(order + 1);
		const std::vector<float>& values = source->order[static_cast<size_t>(order)];
		const size_t taps =
			static_cast<size_t>(std::max<int64_t>(1, std::llround(g_sourceTaps * sampleRate / g_sourceRate)));
		const double step = static_cast<double>(g_sourceRate) / sampleRate;
		const float scale = static_cast<float>(step);
		auto filters = std::make_shared<BinauralFilters>();
		filters->components = components;
		filters->taps = taps;
		filters->filters.resize(components * g_ears * taps);
		for (size_t ear = 0; ear < g_ears; ++ear)
			for (size_t component = 0; component < components; ++component)
			{
				const size_t sourceOffset = ((ear * components) + component) * g_sourceTaps;
				float* target = filters->filters.data() + (((ear * components) + component) * taps);
				for (size_t tap = 0; tap < taps; ++tap)
					target[tap] = at(values, sourceOffset, static_cast<double>(tap) * step) * scale;
			}
		cache.emplace(key, filters);
		return filters;
	}
}
