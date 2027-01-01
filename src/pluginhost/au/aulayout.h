// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <AudioToolbox/AudioToolbox.h>

#include <cstddef>
#include <cstdint>
#include <vector>

// Surround layouts of an Audio Unit's elements. The plugin API names a port's speakers with the bits of
// WAVE_FORMAT_EXTENSIBLE and has its channels in the order of the bits; a unit names a layout with a tag that has an
// order of its own.
namespace gnubase::pluginhost::au
{
	// The labels of a tag's channels in the unit's order; empty for a tag that names no channels.
	std::vector<AudioChannelLabel> labelsOf(AudioChannelLayoutTag tag);

	// For each of the unit's channels, the port's channel with the same speaker. Empty if they are other speakers.
	std::vector<uint32_t> channelOrder(const std::vector<AudioChannelLabel>& labels, uint64_t speakers);

	// An AudioChannelLayout that describes the port's channels one by one, in the port's order.
	std::vector<std::byte> describeSpeakers(uint64_t speakers);
}
