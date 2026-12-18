// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/graph/processor.h"

#include <cstdint>

namespace gnubase::engine
{
	// Finds where playback jumps, block by block: a start, a locate or a cycle jump while playing, and a locate while
	// stopped. A stop where playback ended isn't one. The sequencer (MidiSequencer), a channel's automation
	// (AutomationPlayer) and a MIDI track's mute (ChannelStrip) each follow the transport with one, so they find the
	// same jumps. Real-time safe.
	class TransportJumps
	{
	public:
		// A block while stopped: whether the cursor moved since the last block, i.e. a locate while stopped or since
		// playback stopped. Before any block, where the cursor was isn't known: that counts as a move if unknownMoves.
		bool stopped(int64_t position, bool unknownMoves = false) noexcept
		{
			if (m_playing)
			{
				m_cursor = m_next; // where playback stopped
				m_known = true;
			}
			m_playing = false;
			const bool moved = m_known ? position != m_cursor : unknownMoves;
			m_cursor = position;
			m_known = true;
			return moved;
		}

		// A segment of a playing block, the block's in order: whether playback jumped to its start rather than going
		// on from the last one. The first segment after a stop always does.
		bool plays(const graph::TransportSegment& segment) noexcept
		{
			const bool jumped = !m_playing || segment.position != m_next;
			m_playing = true;
			m_next = segment.position + segment.frames;
			return jumped;
		}

		// Whether the last block played, so that a stopped block now is a stop.
		bool playing() const noexcept { return m_playing; }

	private:
		bool m_playing = false;
		int64_t m_next = 0;   // while playing, where playback goes on without a jump
		bool m_known = false; // whether m_cursor is known
		int64_t m_cursor = 0; // while stopped, the cursor of the last block
	};
}
