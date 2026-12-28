// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/cuedchase.h"
#include "engine/audio/ltcreader.h"
#include "engine/time/tempomap.h"
#include "engine/time/timecode.h"
#include "platform/audio/device.h"

#include <array>
#include <atomic>
#include <cstdint>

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

	// Follows incoming timecode, MIDI timecode (the quarter frames, and MTC's full-frame SysEx as the position at once)
	// or linear timecode: where the transport has to play so that it runs with the timecode, and when it has to stop.
	// Audio thread; it allocates nothing.
	class SyncFollower
	{
	public:
		static constexpr time::Samples g_keep = CuedChase::g_keep; // follow(): the transport goes on as it is
		static constexpr time::Samples g_stop = -1;                // follow(): the transport stops
		static constexpr time::Samples g_locate =
			-3; // follow(): the cursor goes to locateTarget(), playback stays as it is

		// Before the transport plays the block that starts at device frame blockStart: timecode has the quarter frames
		// (F1) that came in, at their offsets, and MTC's full-frame SysEx (F0 7F 7F 01 01 ... F7) as the whole
		// timecode at once. They arrived a block earlier (midi::InputQueue), and the block sounds latency frames later,
		// so the transport's position at the block's first frame is the timecode's at a quarter frame plus frames -
		// its offset + latency. playing and position say what the transport does at that frame. The project's frame
		// rate gives the pull-down of the incoming frame count (MIDI timecode carries 24, 25, 30 drop or 30), and its
		// start time where the timecode is. Returns where the transport has to play from at that frame (it locks, or
		// follows a jump or drift of more than a frame), g_stop, g_locate (a full frame while playback stands: the
		// cursor goes there), or g_keep.
		//
		// A start or a move waits until the audio tracks' disk streams are cued there (CuedChase, #2318).
		time::Samples follow(const audio::MidiBuffer& timecode, int64_t blockStart, uint32_t frames, uint32_t latency,
			bool playing, time::Samples position, double sampleRate, time::FrameRate projectRate, double startTime,
			const FollowOptions& options) noexcept;

		// The same for linear timecode (LTC): samples is the block of the audio input it comes in at, null for none.
		// They come at deviceRate, which can be another than the project's sampleRate. What the input's first sample
		// carries sounded inputLatency frames before the block starts. LTC has no full frames, so this never returns
		// g_locate.
		time::Samples followLtc(const float* samples, double deviceRate, int64_t blockStart, uint32_t frames,
			uint32_t inputLatency, uint32_t latency, bool playing, time::Samples position, double sampleRate,
			time::FrameRate projectRate, double startTime, const FollowOptions& options) noexcept;

		// Audio thread, with follow() having returned g_locate: where the cursor goes.
		time::Samples locateTarget() const noexcept { return m_target; }

		// Forgets the timecode, unlocked: the next one is counted afresh (external sync switched on or off).
		void reset() noexcept;

		bool locked() const { return m_locked; }
		// The frame count of the timecode it is locked to, as MIDI timecode numbers them (0 24, 1 25, 2 30 drop,
		// 3 30), -1 while unlocked; and its frame rate, pulled down if the project's is.
		int lockedCode() const { return m_locked ? m_code : -1; }
		static time::FrameRate rateOf(int code, time::FrameRate project) noexcept;

		// Audio thread, with Auto-Detect Frame Rate Changes: the frame rate change that stopped playback, as
		// (old code << 8) | new code, or -1 for none; any thread takes it.
		int takeRateChange() noexcept { return m_rateChange.exchange(-1, std::memory_order_acq_rel); }

		// The start or move that waits for its cue: any thread but the audio thread reads its target and answers it.
		CuedChase& chase() { return m_chase; }

	private:
		// A quarter frame at device frame at, which continues the run, or starts one with piece 0.
		void receive(uint8_t data, int64_t at, time::FrameRate projectRate) noexcept;
		// A frame of linear timecode that ended at device frame at: four quarter frames, which continue the run or
		// start one.
		void receiveFrame(const time::Timecode& timecode, int code, int64_t at, time::FrameRate projectRate) noexcept;
		// What follow returns once the block's timecode is in: received says that some was, full that it was a full
		// frame, and ahead how far the timecode has gone on from there when the block's first frame is heard.
		time::Samples chaseTimecode(bool received, bool full, int64_t ahead, int64_t blockStart, uint32_t frames,
			bool playing, time::Samples position, double sampleRate, time::FrameRate projectRate, double startTime,
			const FollowOptions& options) noexcept;

		LtcReader m_ltc;
		std::array<uint8_t, 8> m_nibbles{}; // the pieces of the timecode that comes in
		int m_piece = -1;                   // the last piece in the run, -1 for none
		int64_t m_run = 0;                  // quarter frames in a row with known timecode
		bool m_known = false;               // m_quarter is the timecode of the last quarter frame
		int64_t m_quarter = 0;              // quarter frames since timecode zero
		int m_code = -1;                    // the frame count of the run: 0 24, 1 25, 2 30 drop, 3 30
		int64_t m_last = 0;                 // the device frame the last quarter frame came at
		int64_t m_ignoreUntil = 0;          // Inhibit Restart: timecode before this device frame is ignored
		int64_t m_block = 0;                // the device frame the last block started at
		bool m_locked = false;
		int m_lockedCode = -1;

		// Where the timecode is at the current block's first frame, once it is known (m_known).
		time::Samples m_target = 0;
		CuedChase m_chase;
		std::atomic<int> m_rateChange{-1}; // takeRateChange: a change that stopped playback, packed codes
	};
}
