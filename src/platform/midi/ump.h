// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/audio/device.h"

#include <algorithm>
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

	// The same for an input: each message has the packet (MidiMessage::packet) where it carries all of it, so bank
	// selects and the control changes of a registered or assignable controller have none, and a per-note controller or
	// pitch bend, which MIDI 1.0 doesn't have, is one message without bytes.
	size_t receiveMidi2Voice(uint32_t word0, uint32_t word1, std::array<audio::MidiMessage, 4>& out) noexcept;

	// A message as a packet of group 0 for a MIDI 2.0 port, a MIDI 1.0 one scaled up; and for a MIDI 1.0 port, in one
	// word. System messages are the same in both. Zeros for a message that the protocol doesn't have.
	std::array<uint32_t, 2> midi2Packet(const audio::MidiMessage& message) noexcept;
	std::array<uint32_t, 2> midi1Packet(const audio::MidiMessage& message) noexcept;

	// A SysEx message (its bytes, 0xF0 ... 0xF7 included) as Universal MIDI Packets of type 3 (SysEx7) on the given
	// group: the 7-bit bytes between the F0 and the F7 — the system adds those two — in chunks of up to 6, each
	// packet with its status (0 complete, 1 start, 2 continue, 3 end) and byte count. Writes at most maxPackets
	// packets, two words each, to out, and returns how many it wrote; 0 for a message that isn't a SysEx ending in
	// F7, or one that doesn't fit.
	size_t sysex7Packets(const audio::MidiMessage& message, uint8_t group, uint32_t* out, size_t maxPackets) noexcept;

	// Words in a Universal MIDI Packet, by message type.
	inline constexpr std::array<uint32_t, 16> g_packetWords{1, 1, 1, 2, 2, 4, 1, 1, 2, 2, 2, 3, 3, 4, 4, 4};

	// The messages of a system (UMP type 1) or MIDI 1.0 channel voice (type 2) packet: one, or none for the others.
	bool decodeMidi1(uint32_t word, audio::MidiMessage& message) noexcept;

	// Assembles the SysEx messages an input receives as data packets (UMP types 3, SysEx7, and 5, SysEx8) into whole
	// messages (0xF0 ... 0xF7): one per input port, fed each packet by readPackets. Allocates nothing, so an input's
	// callback may run on a real-time thread.
	class SysexInput
	{
	public:
		// One data packet, words its first word: sysex8 for type 5 (four words), else type 3 (two words).
		// handle(message) is called for each whole SysEx that completes.
		template <typename Handle> void packet(const uint32_t* words, bool sysex8, Handle&& handle) noexcept
		{
			// 0 complete, 1 start, 2 continue, 3 end.
			const auto status = static_cast<uint8_t>((words[0] >> 20U) & 0xFU);
			const auto count = static_cast<uint8_t>((words[0] >> 16U) & 0xFU);
			if (count > (sysex8 ? 13U : 6U))
			{
				m_size = 0;
				return;
			}
			if (status <= 1U) // complete or start: a new SysEx begins
			{
				m_size = 0;
				m_bytes[m_size++] = 0xF0;
			}
			if (m_size == 0) // continue or end without a start: dropped
				return;
			for (uint8_t i = 0; i < count; ++i)
			{
				if (m_size >= audio::MidiMessage::g_maxBytes - 1) // no room for this byte and the F7: dropped
				{
					m_size = 0;
					return;
				}
				m_bytes[m_size++] = static_cast<uint8_t>(data(words, sysex8, i));
			}
			if (status == 0 || status == 3U) // complete or end
			{
				m_bytes[m_size++] = 0xF7;
				audio::MidiMessage message;
				message.size = m_size;
				std::copy(m_bytes.data(), m_bytes.data() + m_size, message.bytes.begin());
				handle(message);
				m_size = 0;
			}
		}

	private:
		// The packet's i-th data byte: two in the first word's low half and four in the second; type 5 goes on with
		// four in the third word and three in the fourth.
		static uint32_t data(const uint32_t* words, bool sysex8, uint8_t i) noexcept
		{
			if (i < 2)
				return (words[0] >> (8U * (1U - i))) & 0xFFU;
			if (i < 6)
				return (words[1] >> (8U * (5U - i))) & 0xFFU;
			if (!sysex8)
				return 0;
			if (i < 10)
				return (words[2] >> (8U * (9U - i))) & 0xFFU;
			return (words[3] >> (8U * (12U - i))) & 0xFFU;
		}

		std::array<uint8_t, audio::MidiMessage::g_maxBytes> m_bytes{};
		uint8_t m_size = 0;
	};

	// Calls handle(group, message) for each message of whole packets; the SysEx ones (types 3 and 5) go through
	// sysexByGroup[group] and come out whole.
	template <typename Handle>
	void readPackets(const uint32_t* words, size_t count, std::array<SysexInput, 16>& sysexByGroup, Handle&& handle)
	{
		for (size_t i = 0; i < count;)
		{
			const uint32_t type = words[i] >> 28U;
			const size_t size = g_packetWords.at(type);
			if (size > count - i)
				return;
			const auto group = static_cast<uint8_t>((words[i] >> 24U) & 0xFU);
			if (type == 3 || type == 5)
			{
				sysexByGroup.at(group).packet(words + i, type == 5,
					[&handle, group](const audio::MidiMessage& message) { handle(group, message); });
			}
			else
			{
				std::array<audio::MidiMessage, 4> messages;
				size_t made = 0;
				if (type == 1 || type == 2)
					made = decodeMidi1(words[i], messages[0]) ? 1 : 0;
				else if (type == 4)
					made = receiveMidi2Voice(words[i], words[i + 1], messages);
				for (size_t each = 0; each < made; ++each)
					handle(group, messages.at(each));
			}
			i += size;
		}
	}

	// A value of fromBits bits with toBits, where fromBits < toBits <= 32, by the MIDI 2.0 specification's
	// min-center-max scaling: 0, the center and the maximum stay where they are.
	uint32_t scaleUp(uint32_t value, int fromBits, int toBits) noexcept;
}
