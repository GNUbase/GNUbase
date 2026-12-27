// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/audio/device.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace gnubase::midi
{
	// Assembles the SysEx messages an input receives as raw bytes into whole messages (0xF0 ... 0xF7): fed each chunk
	// of the byte stream (a WinMM MIM_LONGDATA header's bytes, a JACK event's) by take(). An F0 always starts a new
	// message, whatever was open; only the F7 ends one; and one that doesn't fit a message is dropped, together with
	// the rest of it up to its F7, so that a chunk which begins in the middle of a message isn't taken for a new one.
	// handle(message) is called for each whole SysEx. Allocates nothing, so an input's callback may run on a
	// real-time thread.
	class SysexStream
	{
	public:
		// One chunk of the byte stream; handle(message) is called for each whole SysEx that completes.
		template <typename Handle> void take(const uint8_t* bytes, size_t size, Handle&& handle) noexcept
		{
			for (size_t i = 0; i < size; ++i)
			{
				const uint8_t byte = bytes[i];
				if (byte == 0xF0) // an F0 always starts a new message, whatever was open
				{
					m_bytes[0] = byte;
					m_size = 1;
					m_dropping = false;
					continue;
				}
				if (m_dropping) // the rest of a message that didn't fit: dropped up to its F7
				{
					m_dropping = byte != 0xF7;
					continue;
				}
				if (m_size == 0) // no message open: only an F0 starts one
				{
					if (byte != 0xF7)
						m_dropping = true; // in the middle of a message: dropped up to its F7
					continue;
				}
				if (m_size >= audio::MidiMessage::g_maxBytes) // no room for another byte: dropped
				{
					m_size = 0;
					m_dropping = byte != 0xF7;
					continue;
				}
				m_bytes[m_size++] = byte;
				if (byte == 0xF7) // only the F7 ends a message
				{
					audio::MidiMessage message;
					message.size = m_size;
					std::copy(m_bytes.data(), m_bytes.data() + m_size, message.bytes.begin());
					m_size = 0;
					handle(message);
				}
			}
		}

		// Drops what is assembled so far and ends the skipping of a dropped one: another status byte ended the
		// message before its F7 came.
		void abort() noexcept
		{
			m_size = 0;
			m_dropping = false;
		}

		// Whether a message is open: bytes assembled, or the rest of a dropped one being skipped.
		bool open() const noexcept { return m_size != 0 || m_dropping; }

	private:
		std::array<uint8_t, audio::MidiMessage::g_maxBytes> m_bytes{};
		uint8_t m_size = 0;
		bool m_dropping = false; // in the rest of a message that didn't fit, up to its F7
	};
}
