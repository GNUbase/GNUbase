// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/hrtf.h"

#include "engine/audiofile/resampler.h"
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
					return {};
				const std::vector<uint8_t>& data = *bytes;
				if (data.size() < g_headerSize || std::memcmp(data.data(), g_magic, sizeof(g_magic)) != 0)
				{
					logging::error("The built-in HRTF set is damaged");
					return {};
				}
				const uint32_t rate = readUint32(data.data() + 8);
				const uint32_t taps = readUint32(data.data() + 12);
				const uint32_t ears = readUint32(data.data() + 16);
				const uint32_t orders = readUint32(data.data() + 20);
				if (rate != g_sourceRate || taps != g_sourceTaps || ears != g_ears || orders != g_orders)
				{
					logging::error("The built-in HRTF set has an unexpected format");
					return {};
				}
				size_t components = 0;
				for (uint32_t order = 1; order <= g_orders; ++order)
				{
					const auto width = static_cast<size_t>(order) + 1;
					components += width * width;
				}
				const size_t expected = g_headerSize + (components * g_ears * g_sourceTaps * sizeof(float));
				if (data.size() != expected)
				{
					logging::error("The built-in HRTF set is incomplete");
					return {};
				}
				auto result = std::make_shared<BuiltIn>();
				const uint8_t* at = data.data() + g_headerSize;
				for (uint32_t order = 1; order <= g_orders; ++order)
				{
					const auto width = static_cast<size_t>(order) + 1;
					const size_t count = width * width * g_ears * g_sourceTaps;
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
		const auto width = static_cast<size_t>(order) + 1;
		const size_t components = width * width;
		const std::vector<float>& values = source->order[static_cast<size_t>(order)];
		const size_t taps =
			static_cast<size_t>(std::max<int64_t>(1, std::llround(g_sourceTaps * sampleRate / g_sourceRate)));
		// Resampling the impulse responses keeps their response up to 16 kHz at 44.1 kHz; scaling by the rate ratio
		// keeps their gain the same as at 48 kHz.
		const auto scale = static_cast<float>(static_cast<double>(g_sourceRate) / sampleRate);
		auto filters = std::make_shared<BinauralFilters>();
		filters->components = components;
		filters->taps = taps;
		filters->filters.resize(components * g_ears * taps);
		Resampler resampler(g_sourceRate, sampleRate, 1, g_sourceTaps);
		std::vector<float> input(g_sourceTaps);
		std::vector<float> output;
		for (size_t ear = 0; ear < g_ears; ++ear)
			for (size_t component = 0; component < components; ++component)
			{
				const size_t sourceOffset = ((ear * components) + component) * g_sourceTaps;
				std::copy_n(values.begin() + static_cast<std::ptrdiff_t>(sourceOffset), g_sourceTaps, input.begin());
				resampler.reset();
				output.clear();
				resampler.process(input.data(), g_sourceTaps, output);
				resampler.finish(output);
				float* target = filters->filters.data() + (((ear * components) + component) * taps);
				for (size_t tap = 0; tap < taps; ++tap)
					target[tap] = tap < output.size() ? output[tap] * scale : 0.0f;
			}
		cache.emplace(key, filters);
		return filters;
	}

	void binauralPush(const BinauralFilters& filters, BinauralState& state, const float* components) noexcept
	{
		const size_t taps = filters.taps;
		const size_t count = filters.components;
		const size_t stride = taps * 2;
		if (taps == 0 || count == 0 || state.delay.size() < count * stride)
			return;
		// The lines run backwards, so the past taps read forwards: the newest sample at position, older ones after
		// it, each copied into the second half so that the window stays contiguous across the wrap.
		state.position = state.position == 0 ? taps - 1 : state.position - 1;
		const size_t position = state.position;
		float* const delay = state.delay.data();
		for (size_t component = 0; component < count; ++component)
		{
			float* line = delay + (component * stride);
			line[position] = components[component];
			line[position + taps] = components[component];
		}
	}

	void binauralConvolve(
		const BinauralFilters& filters, const BinauralState& state, float& left, float& right) noexcept
	{
		const size_t taps = filters.taps;
		const size_t count = filters.components;
		const size_t stride = taps * 2;
		if (taps == 0 || count == 0 || state.delay.size() < count * stride)
		{
			left = 0.0f;
			right = 0.0f;
			return;
		}
		const size_t position = state.position;
		const float* const delay = state.delay.data();
		// Sixteen partial sums in a fixed order: the compiler vectorizes the lanes and everyone gets the same
		// result, while a single running sum could neither vectorize nor stay deterministic if reassociated.
		float* const ears[2] = {&left, &right};
		for (size_t ear = 0; ear < 2; ++ear)
		{
			const float* coefficients = filters.filters.data() + (ear * count * taps);
			float s0 = 0.0f;
			float s1 = 0.0f;
			float s2 = 0.0f;
			float s3 = 0.0f;
			float s4 = 0.0f;
			float s5 = 0.0f;
			float s6 = 0.0f;
			float s7 = 0.0f;
			float s8 = 0.0f;
			float s9 = 0.0f;
			float s10 = 0.0f;
			float s11 = 0.0f;
			float s12 = 0.0f;
			float s13 = 0.0f;
			float s14 = 0.0f;
			float s15 = 0.0f;
			for (size_t component = 0; component < count; ++component)
			{
				const float* c = coefficients + (component * taps);
				const float* h = delay + (component * stride) + position;
				size_t tap = 0;
				for (; tap + 16 <= taps; tap += 16)
				{
					s0 += c[tap] * h[tap];
					s1 += c[tap + 1] * h[tap + 1];
					s2 += c[tap + 2] * h[tap + 2];
					s3 += c[tap + 3] * h[tap + 3];
					s4 += c[tap + 4] * h[tap + 4];
					s5 += c[tap + 5] * h[tap + 5];
					s6 += c[tap + 6] * h[tap + 6];
					s7 += c[tap + 7] * h[tap + 7];
					s8 += c[tap + 8] * h[tap + 8];
					s9 += c[tap + 9] * h[tap + 9];
					s10 += c[tap + 10] * h[tap + 10];
					s11 += c[tap + 11] * h[tap + 11];
					s12 += c[tap + 12] * h[tap + 12];
					s13 += c[tap + 13] * h[tap + 13];
					s14 += c[tap + 14] * h[tap + 14];
					s15 += c[tap + 15] * h[tap + 15];
				}
				for (; tap < taps; ++tap)
					s0 += c[tap] * h[tap];
			}
			*ears[ear] = (((s0 + s1) + (s2 + s3)) + ((s4 + s5) + (s6 + s7))) +
				(((s8 + s9) + (s10 + s11)) + ((s12 + s13) + (s14 + s15)));
		}
	}
}
