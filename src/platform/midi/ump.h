// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/audio/device.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace gnubase::midi
{
	// A MIDI 2.0 channel voice packet (UMP type 4) as the MIDI 1.0 messages that stand for it, following the MIDI 2.0
	// to MIDI 1.0 translation rules: one message for most, bank select MSB and LSB before a program change with a valid
	// bank, four control changes for a registered or assignable (RPN or NRPN) controller. A note-on with a 16-bit
	// velocity below 512 keeps velocity 1 and carries its attribute when it has one. Returns how many messages were
	// written.
	size_t decodeMidi2Voice(uint32_t word0, uint32_t word1, std::array<audio::MidiMessage, 4>& out) noexcept;

	// A value of fromBits bits with toBits, where fromBits < toBits <= 32, by the MIDI 2.0 specification's
	// min-center-max scaling: 0, the center and the maximum stay where they are.
	uint32_t scaleUp(uint32_t value, int fromBits, int toBits) noexcept;
}
