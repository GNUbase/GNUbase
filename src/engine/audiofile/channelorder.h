// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// Ogg Vorbis and AAC store surround channels in an order of their own, and their decoders give it: 5.1 is
// L C R Ls Rs LFE in Ogg Vorbis and C L R Ls Rs LFE in AAC. The readers bring them into WAVE's order, L R C LFE Ls Rs,
// which the channel formats have too (engine/document/channelformat.h), so that whatever reads a file gets each speaker
// where a track plays it (#3117).
namespace gnubase::engine::detail
{
	// For each channel that a reader gives, the decoder's channel it is: a permutation of 0 to channels - 1.
	using ChannelOrder = std::vector<size_t>;

	inline ChannelOrder sameOrder(size_t channels)
	{
		ChannelOrder order(channels);
		std::iota(order.begin(), order.end(), size_t{0});
		return order;
	}

	// WAVE's order, ascending speaker bits, of channels that a decoder gives for these speakers
	// (WAVEFORMATEXTENSIBLE bits). They keep their order if one has no speaker or two have the same, as then nothing
	// says where they belong, and if there are more than speakers has.
	inline ChannelOrder waveOrder(const std::array<uint32_t, 8>& speakers, size_t channels)
	{
		ChannelOrder order = sameOrder(channels);
		if (channels > speakers.size())
			return order;
		uint32_t seen = 0;
		for (size_t channel = 0; channel < channels; ++channel)
		{
			if (speakers[channel] == 0 || (seen & speakers[channel]) != 0)
				return order;
			seen |= speakers[channel];
		}
		std::sort(order.begin(), order.end(), [&speakers](size_t a, size_t b) { return speakers[a] < speakers[b]; });
		return order;
	}

	// The speakers of the channels in that order.
	inline std::array<uint32_t, 8> inOrder(const std::array<uint32_t, 8>& speakers, const ChannelOrder& order)
	{
		std::array<uint32_t, 8> result{};
		for (size_t channel = 0; channel < std::min(order.size(), result.size()); ++channel)
			result[channel] = speakers.at(order[channel]);
		return result;
	}

	// The speakers of an Ogg Vorbis file's channels as they are stored (Vorbis I specification, section 4.3.9); absent
	// for more than eight, which the specification leaves to the application.
	inline std::optional<std::array<uint32_t, 8>> vorbisSpeakers(int channels)
	{
		constexpr std::array<std::array<uint32_t, 8>, 8> speakers{
			{{4}, {1, 2}, {1, 4, 2}, {1, 2, 0x10, 0x20}, {1, 4, 2, 0x10, 0x20}, {1, 4, 2, 0x10, 0x20, 8},
				{1, 4, 2, 0x200, 0x400, 0x100, 8}, {1, 4, 2, 0x200, 0x400, 0x10, 0x20, 8}}};
		if (channels < 1 || channels > 8)
			return std::nullopt;
		return speakers[static_cast<size_t>(channels - 1)];
	}

	// The comment with which GNUbase's Ogg Vorbis files say the order of a layout that Vorbis doesn't have, such as
	// 5.0.2: for each channel that the reader gives the file's channel it is, from 0, separated by spaces.
	inline constexpr const char* g_channelOrderComment = "GNUBASE_CHANNEL_ORDER";

	inline std::string channelOrderText(const ChannelOrder& order)
	{
		std::string text;
		for (const size_t channel : order)
			text += (text.empty() ? "" : " ") + std::to_string(channel);
		return text;
	}

	// Absent if text isn't an order of this many channels, each of them once.
	inline std::optional<ChannelOrder> parseChannelOrder(std::string_view text, size_t channels)
	{
		ChannelOrder order;
		std::vector<bool> seen(channels, false);
		while (order.size() < channels)
		{
			if (!order.empty())
			{
				if (text.empty() || text.front() != ' ')
					return std::nullopt;
				text.remove_prefix(1);
			}
			size_t channel = 0;
			const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), channel);
			if (error != std::errc() || channel >= channels || seen[channel])
				return std::nullopt;
			seen[channel] = true;
			order.push_back(channel);
			text.remove_prefix(static_cast<size_t>(end - text.data()));
		}
		return text.empty() ? std::optional(order) : std::nullopt;
	}
}
