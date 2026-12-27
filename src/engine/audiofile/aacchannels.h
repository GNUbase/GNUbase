// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

// The speakers of an AAC stream's channels where FAAD2 doesn't know them (#3117): in streams with a program config
// element (PCE), as FAAD2 looks only at its numbers of channels and takes a front center to be first, and in ADTS
// streams of channel configuration 7, which it doesn't place at all.
namespace gnubase::engine::detail
{
	struct AacLayout
	{
		size_t channels = 0; // 0 if the PCE is missing or damaged
		// The speakers (WAVEFORMATEXTENSIBLE bits) of the channels in the order in which the decoder gives them; all 0
		// if there are more than eight or it isn't certain which they are.
		std::array<uint32_t, 8> speakers{};
		// Not empty: the AudioSpecificConfig to start FAAD2 with instead of the file's.
		std::vector<uint8_t> decoderConfig;
	};

	// The layout from the AudioSpecificConfig of an MP4 file; absent if its channel configuration says it.
	std::optional<AacLayout> aacConfigLayout(const uint8_t* data, size_t size);

	// The layout from a whole ADTS frame, the first of the stream; absent for channel configurations 1 to 6.
	std::optional<AacLayout> adtsLayout(const uint8_t* data, size_t size);
}
