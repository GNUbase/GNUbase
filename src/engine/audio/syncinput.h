// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/time/tempomap.h"
#include "engine/time/timecode.h"
#include "platform/audio/device.h"
#include "platform/rt/seqlockpair.h"
#include "platform/rt/spscqueue.h"

#include <array>
#include <cstdint>
#include <utility>

namespace gnubase::engine
{
	// The Timecode Source Preferences of the project synchronization setup's Sources page (reference manual p. 1509).
	struct FollowOptions
	{
		int lockFrames = 2;             // frames of uninterrupted timecode before playback locks to it
		int dropOutFrames = 10;         // frames without timecode before playback stops
		int inhibitRestartMs = 0;       // after a stop, incoming timecode is ignored this long
		bool detectRateChanges = false; // a frame rate change of the incoming timecode stops playback
	};

	// Follows incoming MIDI timecode (quarter frames): where the transport has to play so that it runs with the
	// timecode, and when it has to stop. Audio thread; it allocates nothing.
	class SyncFollower
	{
	public:
		static constexpr time::Samples g_keep = -2; // follow(): the transport goes on as it is
		static constexpr time::Samples g_stop = -1; // follow(): the transport stops

		// What the cue side last answered a published chase with: the publication's sequence number and where it
		// cued.
		struct CueAck
		{
			uint64_t sequence = 0;
			time::Samples position = 0;
		};

		// Before the transport plays the block that starts at device frame blockStart: timecode has the quarter frames
		// (F1) that came in, at their offsets. They arrived a block earlier (midi::InputQueue), and the block sounds
		// latency frames later, so the transport's position at the block's first frame is the timecode's at a quarter
		// frame plus frames - its offset + latency. playing and position say what the transport does at that frame.
		// The project's frame rate gives the pull-down of the incoming frame count (MIDI timecode carries 24, 25, 30
		// drop or 30), and its start time where the timecode is. Returns where the transport has to play from at
		// that frame (it locks, or follows a jump or drift of more than a frame), g_stop or g_keep. With arranging
		// (arranger mode plays a chain) the transport's own turns in the chain make it differ from the timecode, so
		// a lock follows a jump of the timecode only, not a drift (reference manual pp. 412-413).
		//
		// A start or a move doesn't happen where the audio tracks' disk streams aren't cued yet: while it waits, the
		// follower publishes where it will move playback (cueTarget) — a target far enough ahead to cover the cue,
		// about half a second, kept fixed while the cue is pending — and moves playback to it in the block where the
		// timecode reaches it, once the cue side has cued there and answered (acknowledgeCue), so that the block
		// plays from a voice waiting there instead of silence (#2318). If the answer comes after the timecode has
		// passed the published target, it publishes a new one further ahead.
		time::Samples follow(const audio::MidiBuffer& timecode, int64_t blockStart, uint32_t frames, uint32_t latency,
			bool playing, time::Samples position, double sampleRate, time::FrameRate projectRate, double startTime,
			const FollowOptions& options, bool arranging = false) noexcept;

		// Forgets the timecode, unlocked: the next one is counted afresh (external sync switched on or off).
		void reset() noexcept;

		bool locked() const { return m_locked; }

		// Any thread but the audio thread: the chase the follower waits for, as {where it will move playback, the
		// publication's sequence number}, with sequence 0 while it waits for none. The cue side cues there.
		std::pair<time::Samples, uint64_t> cueTarget() const { return m_cueTarget.load(); }

		// The cue thread, or the offline render loop, after it cued the published chase target and its voices are
		// buffered: tells the follower, which moves playback once the timecode reaches the cued target.
		void acknowledgeCue(uint64_t sequence, time::Samples position) noexcept
		{
			m_cueAck.tryPush(CueAck{sequence, position});
		}

	private:
		// A quarter frame at device frame at, which continues the run, or starts one with piece 0.
		void receive(uint8_t data, int64_t at, time::FrameRate projectRate) noexcept;
		// Publishes where the follower will move playback, or clears the publication with sequence 0.
		void publish(time::Samples target, uint64_t sequence) noexcept { m_cueTarget.store(target, sequence); }
		// No chase waits for a cue any more.
		void clearPending() noexcept;

		std::array<uint8_t, 8> m_nibbles{}; // the pieces of the timecode that comes in
		int m_piece = -1;                   // the last piece in the run, -1 for none
		int64_t m_run = 0;                  // quarter frames in a row with known timecode
		bool m_known = false;               // m_quarter is the timecode of the last quarter frame
		bool m_jumped = false;              // the timecode jumped, and playback has not moved to it yet
		int64_t m_quarter = 0;              // quarter frames since timecode zero
		int m_code = -1;                    // the frame count of the run: 0 24, 1 25, 2 30 drop, 3 30
		int64_t m_last = 0;                 // the device frame the last quarter frame came at
		int64_t m_ignoreUntil = 0;          // Inhibit Restart: timecode before this device frame is ignored
		int64_t m_block = 0;                // the device frame the last block started at
		bool m_locked = false;
		int m_lockedCode = -1;

		// Where the timecode is at the current block's first frame, once it is known (m_known).
		time::Samples m_target = 0;
		bool m_pending = false;         // a start or move is published and waits for its cue
		time::Samples m_publish = 0;    // the published target, fixed while the cue is pending
		time::Samples m_horizon = 0;    // how far ahead of the timecode the published target is
		uint64_t m_sequence = 0;        // the last published sequence number, counted up across resets
		uint64_t m_pendingSequence = 0; // the first sequence of the pending chase
		CueAck m_ack;                   // the latest acknowledgement the cue side sent
		// Audio thread: the published chase, as {where it will move playback, sequence}, 0 while none waits.
		rt::SeqLockPair<time::Samples, uint64_t> m_cueTarget;
		// The cue side (the cue thread, or the offline render loop, never both at once) answers here; the audio
		// thread takes the answers.
		rt::SpscQueue<CueAck> m_cueAck{64};
	};
}
