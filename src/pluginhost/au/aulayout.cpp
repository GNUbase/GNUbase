// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/au/aulayout.h"

#include <algorithm>
#include <bitset>
#include <cstring>

namespace gnubase::pluginhost::au
{
	namespace
	{
		constexpr int g_speakers = 18; // front left to top back right

		// The speaker bit of a label, or -1. The labels 1 to 18 are the bits in their order, except that Left Surround
		// is the back speaker of a layout with one pair and the side speaker of one with Rear Surround too.
		int speakerOf(AudioChannelLabel label, bool surroundIsSide)
		{
			switch (label)
			{
			case kAudioChannelLabel_LeftSurround:
			case kAudioChannelLabel_RightSurround:
				return static_cast<int>(label) - 1 + (surroundIsSide ? 5 : 0);
			case kAudioChannelLabel_RearSurroundLeft:
			case kAudioChannelLabel_RearSurroundRight:
				return static_cast<int>(label - kAudioChannelLabel_RearSurroundLeft) + 4;
			case kAudioChannelLabel_LeftTopRear:
			case kAudioChannelLabel_CenterTopRear:
			case kAudioChannelLabel_RightTopRear:
				return static_cast<int>(label - kAudioChannelLabel_LeftTopRear) + 15;
			default:
				return label >= 1 && label <= g_speakers ? static_cast<int>(label) - 1 : -1;
			}
		}

		size_t channelsOf(uint64_t speakers)
		{
			return std::bitset<64>(speakers).count();
		}

		std::vector<uint32_t> orderFor(
			const std::vector<AudioChannelLabel>& labels, uint64_t speakers, bool surroundIsSide)
		{
			std::vector<uint32_t> order;
			uint64_t found = 0;
			for (const AudioChannelLabel label : labels)
			{
				const int speaker = speakerOf(label, surroundIsSide);
				const uint64_t bit = speaker >= 0 ? uint64_t{1} << speaker : 0;
				if ((speakers & bit) == 0 || (found & bit) != 0)
					return {};
				found |= bit;
				order.push_back(static_cast<uint32_t>(channelsOf(speakers & (bit - 1))));
			}
			return found == speakers ? order : std::vector<uint32_t>();
		}
	}

	std::vector<AudioChannelLabel> labelsOf(AudioChannelLayoutTag tag)
	{
		UInt32 size = 0;
		if (AudioFormatGetPropertyInfo(kAudioFormatProperty_ChannelLayoutForTag, sizeof(tag), &tag, &size) != noErr ||
			size < offsetof(AudioChannelLayout, mChannelDescriptions))
			return {};
		std::vector<std::byte> bytes(size);
		if (AudioFormatGetProperty(kAudioFormatProperty_ChannelLayoutForTag, sizeof(tag), &tag, &size, bytes.data()) !=
			noErr)
			return {};
		const auto* const layout = reinterpret_cast<const AudioChannelLayout*>(bytes.data());
		const size_t fit =
			(size - offsetof(AudioChannelLayout, mChannelDescriptions)) / sizeof(AudioChannelDescription);
		std::vector<AudioChannelLabel> labels(std::min<size_t>(layout->mNumberChannelDescriptions, fit));
		for (size_t i = 0; i < labels.size(); ++i)
			labels[i] = layout->mChannelDescriptions[i].mChannelLabel;
		return labels;
	}

	std::vector<uint32_t> channelOrder(const std::vector<AudioChannelLabel>& labels, uint64_t speakers)
	{
		std::vector<uint32_t> order;
		if (std::find(labels.begin(), labels.end(), kAudioChannelLabel_RearSurroundLeft) == labels.end())
			order = orderFor(labels, speakers, false);
		return order.empty() ? orderFor(labels, speakers, true) : order;
	}

	std::vector<std::byte> describeSpeakers(uint64_t speakers)
	{
		constexpr uint64_t back = 0x30;
		constexpr uint64_t side = 0x600;
		const bool both = (speakers & back) != 0 && (speakers & side) != 0;
		const size_t count = channelsOf(speakers);
		std::vector<std::byte> bytes(
			offsetof(AudioChannelLayout, mChannelDescriptions) + (count * sizeof(AudioChannelDescription)));
		auto* const layout = reinterpret_cast<AudioChannelLayout*>(bytes.data());
		layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
		layout->mNumberChannelDescriptions = static_cast<UInt32>(count);
		size_t channel = 0;
		for (uint32_t speaker = 0; speaker < g_speakers; ++speaker)
		{
			const uint64_t bit = uint64_t{1} << speaker;
			if ((speakers & bit) == 0)
				continue;
			AudioChannelLabel label = speaker + 1;
			if (both && (bit & back) != 0)
				label = kAudioChannelLabel_RearSurroundLeft + (speaker - 4);
			else if ((bit & side) != 0)
				label = kAudioChannelLabel_LeftSurround + (speaker - 9);
			layout->mChannelDescriptions[channel++].mChannelLabel = label;
		}
		return bytes;
	}
}
