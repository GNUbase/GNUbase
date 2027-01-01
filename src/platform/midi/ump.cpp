// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/midi/ump.h"

#include "platform/midi/port.h"

#include <algorithm>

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

	size_t receiveMidi2Voice(uint32_t word0, uint32_t word1, std::array<audio::MidiMessage, 4>& out) noexcept
	{
		const std::array<uint32_t, 2> packet{word0 & 0xF0FFFFFFU, word1};
		const uint32_t status = (word0 >> 20U) & 0xFU;
		if (status <= 0x1U || status == 0x6U) // per-note controllers and pitch bend
		{
			out[0] = {};
			out[0].packet = packet;
			return 1;
		}
		const size_t count = decodeMidi2Voice(word0, word1, out);
		if (count == 1)
			out[0].packet = packet;
		return count;
	}

	std::array<uint32_t, 2> midi2Packet(const audio::MidiMessage& message) noexcept
	{
		if (message.packet[0] != 0)
			return message.packet;
		const uint32_t status = message.bytes[0] & 0xF0U;
		if (messageSize(message.bytes[0]) == 0 || status == 0xF0U)
			return midi1Packet(message);
		const uint32_t data1 = message.bytes[1] & 0x7FU;
		const uint32_t data2 = message.bytes[2] & 0x7FU;
		const auto packet = [&message](uint32_t statusBits, uint32_t index, uint32_t value)
		{
			return std::array<uint32_t, 2>{
				(0x4U << 28U) | ((statusBits | (message.bytes[0] & 0xFU)) << 16U) | index, value};
		};
		// ponytail: bank selects, RPNs and NRPNs stay control changes, as in the plugin hosts' NoteConverter; collect
		// them per channel if a device wants MIDI 2.0's own messages for them.
		switch (status)
		{
		case 0x90U:
			if (data2 == 0) // MIDI 1.0's other note-off, which MIDI 2.0 doesn't have
				return packet(0x80U, data1 << 8U, 0x80000000U);
			return packet(
				status, (data1 << 8U) | message.attributeType, (scaleUp(data2, 7, 16) << 16U) | message.attributeData);
		case 0x80U:
			return packet(status, data1 << 8U, scaleUp(data2, 7, 16) << 16U);
		case 0xC0U:
			return packet(status, 0, data1 << 24U);
		case 0xD0U:
			return packet(status, 0, scaleUp(data1, 7, 32));
		case 0xE0U:
			return packet(status, 0, scaleUp((data2 << 7U) | data1, 14, 32));
		default: // poly pressure and controllers
			return packet(status, data1 << 8U, scaleUp(data2, 7, 32));
		}
	}

	std::array<uint32_t, 2> midi1Packet(const audio::MidiMessage& message) noexcept
	{
		const uint32_t status = message.bytes[0];
		if (messageSize(message.bytes[0]) == 0)
			return {};
		return {((status >= 0xF0U ? 0x1U : 0x2U) << 28U) | (status << 16U) | (uint32_t{message.bytes[1]} << 8U) |
				message.bytes[2],
			0};
	}

	size_t sysex7Packets(const audio::MidiMessage& message, uint8_t group, uint32_t* out, size_t maxPackets) noexcept
	{
		// The packets of type 3 carry only the 7-bit bytes between the F0 and the F7; the system adds those two.
		if (message.bytes[0] != 0xf0 || message.size < 2 || message.bytes[message.size - 1] != 0xf7)
			return 0;
		const size_t dataBytes = message.size - 2;
		const size_t chunks = (dataBytes + 5) / 6; // up to 6 data bytes per packet
		if (chunks > maxPackets)
			return 0;
		for (size_t chunk = 0; chunk < chunks; ++chunk)
		{
			const size_t first = chunk * 6;
			const size_t count = std::min<size_t>(6, dataBytes - first);
			// 0 complete, 1 start, 2 continue, 3 end.
			uint32_t status = 0;
			if (chunks > 1)
			{
				if (chunk == 0)
					status = 1;
				else if (chunk + 1 == chunks)
					status = 3;
				else
					status = 2;
			}
			uint32_t* words = out + (chunk * 2);
			words[0] =
				(0x3U << 28U) | (uint32_t{group} << 24U) | (status << 20U) | (static_cast<uint32_t>(count) << 16U);
			words[1] = 0;
			for (size_t i = 0; i < count; ++i)
			{
				const uint32_t byte = message.bytes[first + i + 1]; // after the F0
				if (i < 2)
					words[0] |= byte << (8U * static_cast<uint32_t>(1 - i));
				else
					words[1] |= byte << (8U * static_cast<uint32_t>(5 - i));
			}
		}
		return chunks;
	}

	bool decodeMidi1(uint32_t word, audio::MidiMessage& message) noexcept
	{
		message = {};
		const std::array<uint8_t, 3> bytes{static_cast<uint8_t>(word >> 16U),
			static_cast<uint8_t>((word >> 8U) & 0x7FU), static_cast<uint8_t>(word & 0x7FU)};
		message.size = static_cast<uint8_t>(messageSize(bytes[0]));
		for (size_t i = 0; i < message.size; ++i)
			message.bytes.at(i) = bytes.at(i);
		return message.size > 0;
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
