// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/midi/ump.h"

#include "platform/midi/port.h"

namespace gnubase::midi
{
	size_t decodeMidi2Voice(uint32_t word0, uint32_t word1, std::array<audio::MidiMessage, 4>& out) noexcept
	{
		const auto status = static_cast<uint8_t>((word0 >> 20U) & 0xFU);
		const auto channel = static_cast<uint8_t>((word0 >> 16U) & 0xFU);
		size_t count = 0;
		const auto add = [&out, &count, channel](uint8_t statusNibble, uint8_t data1, uint8_t data2)
		{
			const auto statusByte = static_cast<uint8_t>((statusNibble << 4U) | channel);
			audio::MidiMessage& message = out[count++];
			message.size = static_cast<uint8_t>(messageSize(statusByte));
			message.bytes = {statusByte, data1, data2};
		};
		switch (status)
		{
		case 0x2U:
		case 0x3U: // registered (RPN) or assignable (NRPN) controller
		{
			const bool registered = status == 0x2U;
			const auto numberMsb = static_cast<uint8_t>((word0 >> 8U) & 0x7FU);
			const auto numberLsb = static_cast<uint8_t>(word0 & 0x7FU);
			const auto value = static_cast<uint16_t>(word1 >> 18U); // 32-bit value to 14 bits
			add(0xBU, registered ? 101 : 99, numberMsb);
			add(0xBU, registered ? 100 : 98, numberLsb);
			add(0xBU, 6, static_cast<uint8_t>(value >> 7U));
			add(0xBU, 38, static_cast<uint8_t>(value & 0x7FU));
			break;
		}
		case 0x8U:
		case 0x9U:
		case 0xAU:
		case 0xBU:
		{
			auto data2 = static_cast<uint8_t>(word1 >> 25U); // 16-bit velocity or 32-bit pressure or value
			if (status == 0x9U && data2 == 0)
				data2 = 1;
			add(status, static_cast<uint8_t>((word0 >> 8U) & 0x7FU), data2);
			if (status == 0x9U)
			{
				audio::MidiMessage& message = out[count - 1];
				const auto attributeType = static_cast<uint8_t>(word0 & 0xFFU);
				if (attributeType >= 0x10U && attributeType <= 0x1FU)
				{
					message.attributeType = attributeType;
					message.attributeData = static_cast<uint16_t>(word1 & 0xFFFFU);
				}
			}
			break;
		}
		case 0xCU: // program change, with bank select MSB and LSB before it when the bank is valid
		{
			const auto program = static_cast<uint8_t>((word1 >> 24U) & 0x7FU);
			if ((word0 & 1U) != 0)
			{
				add(0xBU, 0, static_cast<uint8_t>((word1 >> 8U) & 0x7FU));
				add(0xBU, 32, static_cast<uint8_t>(word1 & 0x7FU));
			}
			add(0xCU, program, 0);
			break;
		}
		case 0xDU: // channel pressure: 32-bit pressure in word 1
			add(0xDU, static_cast<uint8_t>(word1 >> 25U), 0);
			break;
		case 0xEU: // pitch bend: 32-bit value in word 1 to 14 bits
		{
			const uint32_t bend = word1 >> 18U;
			add(0xEU, static_cast<uint8_t>(bend & 0x7FU), static_cast<uint8_t>((bend >> 7U) & 0x7FU));
			break;
		}
		default:
			break;
		}
		return count;
	}

	uint32_t scaleUp(uint32_t value, int fromBits, int toBits) noexcept
	{
		// Values up to the center shift; above it the bits below the top one repeat to fill the new low bits, so the
		// maximum reaches the new maximum.
		const int scaleBits = toBits - fromBits;
		const uint64_t shifted = static_cast<uint64_t>(value) << scaleBits;
		const uint32_t center = 1U << (fromBits - 1);
		if (value <= center)
			return static_cast<uint32_t>(shifted);
		const int repeatBits = fromBits - 1;
		uint64_t repeat = value & ((1U << repeatBits) - 1U);
		repeat = scaleBits > repeatBits ? repeat << (scaleBits - repeatBits) : repeat >> (repeatBits - scaleBits);
		uint64_t result = shifted;
		while (repeat != 0)
		{
			result |= repeat;
			repeat >>= repeatBits;
		}
		return static_cast<uint32_t>(result);
	}
}
