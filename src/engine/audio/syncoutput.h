// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/syncinput.h"
#include "engine/graph/processor.h"
#include "engine/schema.h"
#include "engine/time/tempomap.h"
#include "engine/time/timecode.h"
#include "platform/audio/device.h"
#include "platform/hosttime.h"
#include "platform/rt/triplebuffer.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace gnubase::engine
{
	class Engine;
	class MidiPorts;
	class Transport;
	struct ArrangerPlan;

	// What the project's synchronization destinations send (reference manual pp. 1510-1511), for the generator.
	struct SyncOptions
	{
		bool alwaysSendStart = false; // Start instead of Continue where playback starts after the project start
		bool clockInStop = false;     // MIDI clock goes on, at the cursor's tempo, while the transport stands
	};

	// MIDI clock and MIDI timecode (quarter frames) for one block, at the frames they fall on. Audio thread; nothing
	// here allocates after construction. The messages are the same however the playback is split into blocks.
	class SyncGenerator
	{
	public:
		SyncGenerator();

		// The messages of the block, which plays as transport says, the project's tempo and frame rate and the time
		// shown at its start (startTime, in seconds) given: clock() and mtc() have them until the next call.
		// Playback that starts or jumps (a locate, a cycle) sends Stop if the clock ran, the Song Position Pointer of
		// the next sixteenth and Continue, or Start from the project start or with alwaysSendStart, then a clock
		// every 24th of a quarter note from that sixteenth on. MTC starts with the next quarter frame that begins a
		// full timecode (8 quarter frames, 2 frames), so a receiver never mixes two positions. A tempo, frame rate or
		// start time change that moves the next clock or quarter frame away from the playback position is a jump.
		void process(const graph::TransportBlock& transport, uint32_t frames, const time::TempoMap& tempo,
			double sampleRate, time::FrameRate rate, double startTime, const SyncOptions& options) noexcept;

		const audio::MidiBuffer& clock() const { return m_clock; }
		const audio::MidiBuffer& mtc() const { return m_mtc; }

		// Ends the playback: clock() has Stop if the clock ran, mtc() nothing, and the next block that plays starts
		// the clock and MTC afresh.
		void stop() noexcept;

	private:
		void playClock(const graph::TransportSegment& segment, const time::TempoMap& tempo, double sampleRate,
			const SyncOptions& options) noexcept;
		void playMtc(
			const graph::TransportSegment& segment, double sampleRate, time::FrameRate rate, double startTime) noexcept;

		audio::MidiBuffer m_clock;
		audio::MidiBuffer m_mtc;
		bool m_clockRunning = false;
		int64_t m_clockNext = 0;  // the position the clock's playback goes on from
		int64_t m_clockTick = 0;  // the next clock, in 24ths of a quarter note
		int64_t m_clockFirst = 0; // the clock that follows the song position
		int64_t m_clockAt = 0;    // the samples m_clockTick fell on in the last block
		double m_stopPhase = 0.0; // while stopped: samples to the next clock
		bool m_mtcRunning = false;
		int64_t m_mtcNext = 0;      // the position MTC goes on from
		int64_t m_quarterFrame = 0; // the next quarter frame, counted from timecode zero
		int64_t m_mtcFirst = 0;     // the quarter frame that begins MTC's first full timecode
		int64_t m_mtcAt = 0;        // the samples m_quarterFrame fell on in the last block
		time::FrameRate m_mtcRate;  // the frame rate MTC runs at
	};

	// The project synchronization setup (reference manual pp. 1507-1511): sync.get and sync.set, the generator that
	// sends the destinations' messages to the MIDI output ports, and the follower of incoming MIDI timecode that the
	// Sources page sets up. The settings last while the engine runs.
	class SyncOutput
	{
	public:
		static constexpr size_t g_maxPorts = 16; // per kind

		// Registers sync.get and sync.set; the ports open through midi.
		void registerCommands(Engine& engine, MidiPorts& midi);

		// Audio thread, after the graph processed the block: makes its messages and queues them for the ports, at
		// time, the host time of the block's first frame, plus their frame at the device's sample rate.
		void process(const graph::TransportBlock& transport, uint32_t frames, const time::TempoMap& tempo,
			double sampleRate, time::FrameRate rate, double startTime, MidiPorts& midi, HostTime time,
			double deviceRate) noexcept;

		// Audio thread, before the transport plays the block that starts at device frame blockStart: while external
		// sync follows MIDI timecode, the quarter frames that came in (MidiPorts::timecode) start, move or stop the
		// transport (SyncFollower), latency the device's output latency in frames. While arranger mode plays a chain
		// (plan), the timecode is a time along the chain, not a project position: it is compared with where the
		// transport is along the chain, and playback moves to the step, repeat and position it falls at (pp. 412-413).
		void follow(const audio::MidiBuffer& timecode, int64_t blockStart, uint32_t frames, uint32_t latency,
			Transport& transport, double sampleRate, time::FrameRate rate, double startTime,
			const ArrangerPlan* plan) noexcept;

		// Any thread but the audio thread: the start or move the follower waits on, as {where it will move playback,
		// the publication's sequence number}, with sequence 0 while it waits for none (#2318). The cue thread and the
		// offline render loop cue there, so that the audio tracks' disk streams are ready where playback lands.
		std::pair<time::Samples, uint64_t> cueTarget() const { return m_follower.cueTarget(); }
		// The cue thread, or the offline render loop, after it cued the published target and its voices are buffered:
		// tells the follower, which moves playback once the timecode reaches the cued target.
		void acknowledgeCue(uint64_t sequence, time::Samples position) noexcept
		{
			m_follower.acknowledgeCue(sequence, position);
		}

	private:
		// What the audio thread needs of the settings: the output slots (MidiPorts::outputSlot), the options and
		// whether and how it follows MIDI timecode.
		struct Config
		{
			std::array<int, g_maxPorts> clockSlots{};
			size_t clockCount = 0;
			std::array<int, g_maxPorts> mtcSlots{};
			size_t mtcCount = 0;
			SyncOptions options;
			bool follow = false;
			FollowOptions followOptions;
		};

		Json m_settings; // command thread: as sync.get returns them
		rt::TripleBuffer<Config> m_config;
		SyncGenerator m_generator;
		SyncFollower m_follower;
		bool m_following = false; // audio thread: the follower's config.follow
	};
}
