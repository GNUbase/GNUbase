// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/time/tempomap.h"
#include "platform/rt/seqlockpair.h"
#include "platform/rt/spscqueue.h"

#include <cstdint>
#include <utility>

namespace gnubase::engine
{
	// Moves playback to where a master is (external sync, Ableton Link) once the audio tracks' disk streams are cued
	// there (#2318). While a move waits, it publishes where it will take playback: about half a second ahead of the
	// master, a whole number of blocks, kept fixed. The cue side (the cue thread, or the offline render loop) cues
	// there and answers, and playback moves in the block that starts nearest to where the master reaches the target, as
	// the master's position varies by a sample or drifts a little, so that the block plays from a voice waiting there
	// instead of silence. If the answer comes after the master has passed the target, a new one is published further
	// ahead, with a horizon that grows at each late answer (a cue side that is always slower than the last horizon
	// would never be answered in time), up to the cue's two-second window.
	class CuedChase
	{
	public:
		static constexpr time::Samples g_keep = -2; // move(): the transport goes on as it is

		// Audio thread, once per block of frames while the move waits: to is where the master is at the block's first
		// frame, not negative. Returns where the transport has to play from at that frame, or g_keep. A master that
		// jumped away from the published target gets a new one.
		time::Samples move(time::Samples to, uint32_t frames, double sampleRate) noexcept;

		// Audio thread, once per block before move: takes the answers of the cue side.
		void takeAnswers() noexcept;
		// Audio thread: no move waits any more.
		void clear() noexcept;
		// Audio thread: the same, and forgets the answers so far.
		void reset() noexcept;
		// Audio thread: whether a move waits for its cue.
		bool pending() const noexcept { return m_pending; }

		// Any thread but the audio thread: where the move that waits will take playback and the publication's sequence
		// number, 0 while none waits.
		std::pair<time::Samples, uint64_t> target() const { return m_shared.load(); }
		// The cue side (never two threads at once), after it cued the published target and its voices are buffered.
		void acknowledge(uint64_t sequence, time::Samples position) noexcept
		{
			m_answers.tryPush(Answer{sequence, position});
		}

	private:
		struct Answer
		{
			uint64_t sequence = 0;
			time::Samples position = 0;
		};

		void publish(time::Samples target) noexcept;

		bool m_pending = false;
		time::Samples m_target = 0;     // published, fixed while the move waits
		time::Samples m_horizon = 0;    // how far ahead of the master it was published
		uint64_t m_sequence = 0;        // the last published sequence number, counted up across resets
		uint64_t m_pendingSequence = 0; // the sequence of the move that waits
		Answer m_answer;                // the latest one
		rt::SeqLockPair<time::Samples, uint64_t> m_shared;
		rt::SpscQueue<Answer> m_answers{64};
	};
}
