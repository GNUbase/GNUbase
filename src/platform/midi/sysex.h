// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/audio/device.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace gnubase::midi
{
	// Cuts the SysEx an input receives as raw bytes into messages: fed each chunk of the byte stream (a WinMM
	// MIM_LONGDATA header's bytes, a JACK or ALSA event's) by take(). A SysEx that fits a message
	// (MidiMessage::g_maxBytes) comes out whole, 0xF0 ... 0xF7, once its F7 came; a longer one in pieces as it comes in
	// (MidiMessage::piece), which SysexAssembler puts together. An F0 always starts a new SysEx, whatever was open, and
	// only the F7 completes one; another status byte ends it without its F7, but for the real-time messages (F8 and
	// up), which are left out. Bytes outside of a SysEx, as when the input opened in the middle of one, are dropped.
	// handle(message) is called for each message. Allocates nothing, so an input's callback may run on a real-time
	// thread.
	class SysexStream
	{
	public:
		template <typename Handle> void take(const uint8_t* bytes, size_t size, Handle&& handle) noexcept
		{
			for (size_t i = 0; i < size; ++i)
			{
				const uint8_t byte = bytes[i];
				if (byte == 0xF0)
				{
					m_message.piece = 0;
					m_message.size = 0;
					m_open = true;
				}
				else if (byte >= 0x80 && byte < 0xF7)
				{
					m_open = false;
				}
				if (!m_open || byte > 0xF7)
					continue;
				if (m_message.size == audio::MidiMessage::g_maxBytes)
				{
					handle(std::as_const(m_message));
					++m_message.piece;
					m_message.size = 0;
				}
				m_message.bytes.at(m_message.size++) = byte;
				if (byte == 0xF7)
				{
					std::fill(m_message.bytes.begin() + m_message.size, m_message.bytes.end(), uint8_t{0});
					handle(std::as_const(m_message));
					m_open = false;
				}
			}
		}

		// Drops the rest of the open SysEx: another status byte ended it before its F7 came. Pieces that came out
		// already stay without an end, which the assembler drops.
		void abort() noexcept { m_open = false; }

		// Whether a SysEx is open: its F7 is still to come.
		bool open() const noexcept { return m_open; }

	private:
		audio::MidiMessage m_message;
		bool m_open = false;
	};

	// Puts the SysEx of several input ports together from their messages (SysexStream), on the audio thread. One that
	// came in pieces waits in a buffer until its last piece; at most g_open ports send one at a time, and a further
	// one takes the buffer that was taken first. One that lost a piece, or is longer than g_maxBytes, is dropped.
	// Memory is allocated in the constructor only.
	class SysexAssembler
	{
	public:
		static constexpr size_t g_maxBytes = 65536;
		static constexpr size_t g_open = 4;

		struct Bytes
		{
			const uint8_t* data = nullptr; // null for none
			size_t size = 0;
		};

		SysexAssembler()
		{
			for (Open& open : m_open)
				open.bytes.resize(g_maxBytes);
		}

		// The SysEx that the port's message is or ends, from F0 to F7, or none. Its bytes are valid until the next
		// call, and as long as message is. Other messages, such as the clock, may come between the pieces.
		Bytes take(int port, const audio::MidiMessage& message) noexcept
		{
			if (message.size == 0 || (message.piece == 0 && message.bytes[0] != 0xF0))
				return {};
			const bool ends = message.bytes.at(message.size - 1U) == 0xF7;
			Open* open = find(port);
			if (message.piece == 0)
			{
				if (open != nullptr)
					open->port = g_none; // the one before never ended
				if (ends)
					return {message.bytes.data(), message.size};
				open = find(g_none);
				if (open == nullptr)
					open = &*std::min_element(
						m_open.begin(), m_open.end(), [](const Open& a, const Open& b) { return a.since < b.since; });
				open->port = port;
				open->since = ++m_count;
				open->size = 0;
				open->next = 0;
			}
			if (open == nullptr)
				return {};
			if (message.piece != open->next || open->size + message.size > g_maxBytes)
			{
				open->port = g_none;
				return {};
			}
			std::copy_n(
				message.bytes.begin(), message.size, open->bytes.begin() + static_cast<std::ptrdiff_t>(open->size));
			open->size += message.size;
			++open->next;
			if (!ends)
				return {};
			open->port = g_none;
			return {open->bytes.data(), open->size};
		}

	private:
		static constexpr int g_none = -1;
		struct Open
		{
			int port = g_none;
			uint64_t since = 0; // m_count when its first piece came
			size_t size = 0;
			uint16_t next = 0; // the piece that comes next
			std::vector<uint8_t> bytes;
		};
		// The SysEx open at the port, or a free buffer for g_none; null if there is none.
		Open* find(int port) noexcept
		{
			for (Open& open : m_open)
				if (open.port == port)
					return &open;
			return nullptr;
		}

		std::array<Open, g_open> m_open;
		uint64_t m_count = 0;
	};
}
