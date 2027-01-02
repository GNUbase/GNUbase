// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

// The State of a plugin with several audio sources (RandomAccess::openAudioSources, docs/features/extensions.md).
namespace gnubase::plugin
{
	// The edits of each source, in the sources' order, as one state. Loading a source's edits that are empty leaves the
	// ones it has.
	inline std::vector<uint8_t> packEdits(const std::vector<std::vector<uint8_t>>& edits)
	{
		std::vector<uint8_t> packed;
		const auto number = [&packed](uint64_t value)
		{
			for (int shift = 0; shift < 64; shift += 8)
				packed.push_back(static_cast<uint8_t>((value >> shift) & 0xFF));
		};
		number(edits.size());
		for (const std::vector<uint8_t>& each : edits)
		{
			number(each.size());
			packed.insert(packed.end(), each.begin(), each.end());
		}
		return packed;
	}

	// None if the data isn't what packEdits makes of that many sources' edits.
	inline std::optional<std::vector<std::vector<uint8_t>>> unpackEdits(
		const uint8_t* data, size_t size, size_t sources)
	{
		size_t at = 0;
		const auto number = [&]() -> std::optional<uint64_t>
		{
			if (size - at < 8)
				return std::nullopt;
			uint64_t value = 0;
			for (int shift = 0; shift < 64; shift += 8)
				value |= static_cast<uint64_t>(data[at++]) << shift;
			return value;
		};
		if (number() != uint64_t{sources})
			return std::nullopt;
		std::vector<std::vector<uint8_t>> edits;
		for (size_t i = 0; i < sources; ++i)
		{
			const std::optional<uint64_t> length = number();
			if (!length || *length > size - at)
				return std::nullopt;
			edits.emplace_back(data + at, data + at + static_cast<size_t>(*length));
			at += static_cast<size_t>(*length);
		}
		return at == size ? std::optional(std::move(edits)) : std::nullopt;
	}
}
