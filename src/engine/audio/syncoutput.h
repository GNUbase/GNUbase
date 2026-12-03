// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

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

namespace gnubase::engine
{
	class Engine;
	class MidiPorts;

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

	// The project synchronization setup's destinations (reference manual pp. 1507-1511): sync.get and sync.set, and
	// the generator that sends their messages to the MIDI output ports. The settings last while the engine runs.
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

	private:
		// What the audio thread needs of the settings: the output slots (MidiPorts::outputSlot) and the options.
		struct Config
		{
			std::array<int, g_maxPorts> clockSlots{};
			size_t clockCount = 0;
			std::array<int, g_maxPorts> mtcSlots{};
			size_t mtcCount = 0;
			SyncOptions options;
		};

		Json m_settings; // command thread: as sync.get returns them
		rt::TripleBuffer<Config> m_config;
		SyncGenerator m_generator;
	};
}
