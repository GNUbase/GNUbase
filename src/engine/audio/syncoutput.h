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
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

namespace gnubase::engine
{
	class CommandContext;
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
		// every 24th of a quarter note from that sixteenth on. MTC starts with its full-frame SysEx of the
		// position and the next quarter frame that begins a full timecode (8 quarter frames, 2 frames), so a receiver
		// never mixes two positions. A tempo, frame rate or start time change that moves the next clock or quarter
		// frame away from the playback position is a jump.
		void process(const graph::TransportBlock& transport, uint32_t frames, const time::TempoMap& tempo,
			double sampleRate, time::FrameRate rate, double startTime, const SyncOptions& options) noexcept;

		const audio::MidiBuffer& clock() const { return m_clock; }
		const audio::MidiBuffer& mtc() const { return m_mtc; }

		// Ends the playback at position: clock() has Stop if the clock ran, mtc() MTC's full-frame SysEx of the
		// position if it ran — and if the cursor moved while stopped, so that a locate positions a receiver that
		// stands still — and the next block that plays starts the clock and MTC afresh.
		void stop(time::Samples position, double sampleRate, time::FrameRate rate, double startTime) noexcept;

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
		int64_t m_stoppedAt = -1;   // the cursor while stopped, -1 while playing: a locate there sends the full frame
	};

	// The project synchronization setup (reference manual pp. 1507-1511): sync.get and sync.set, the generator that
	// sends the destinations' messages to the MIDI output ports, and the follower of incoming MIDI timecode that the
	// Sources page sets up. The settings are the user setting sync.setup.
	class SyncOutput
	{
	public:
		static constexpr size_t g_maxPorts = 16; // per kind

		// Registers sync.get and sync.set; the ports open through midi.
		void registerCommands(Engine& engine, MidiPorts& midi);
		// Command thread: the user setting sync.setup, all settings or some; the others get their defaults. Emits
		// sync.changed if they changed.
		void apply(const Json& setup, CommandContext* context);
		// The cue thread, regularly: has the command thread announce that playback locked to the timecode or lost it,
		// and posts the machine control SysEx that came in at the machine control input (sync.machineControl).
		void poll();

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

		// The start or move the follower waits on (#2318): the cue thread and the offline render loop cue its target,
		// so that the audio tracks' disk streams are ready where playback lands, and answer it.
		CuedChase& chase() { return m_follower.chase(); }
		// Command thread, after every command: the project's frame rate.
		void setProjectRate(time::FrameRate rate) { m_projectRate = rate; }
		// Audio thread: whether playback follows MIDI timecode, as of the last block.
		bool following() const { return m_following; }

		// Command thread: whether MMC master routes the transport commands to the machine control output
		// (machineControl.active while external sync is on, reference manual pp. 1511-1513).
		bool mmcMaster() const;
		// Command thread: whether a Play waits for the incoming timecode instead of starting playback on the
		// internal clock: MMC master while following MIDI timecode (p. 1513).
		bool mmcPlayWaits() const;
		// Command thread, with MMC master on: the MMC commands to machineControl.output, sent now — a locate to
		// position (project samples, at the project's frame rate and start time), play, stop, record on or off.
		// Each returns whether the output took it; with no output named or one that isn't there, it returns false.
		bool mmcLocate(time::Samples position, double sampleRate, time::FrameRate rate, double startTime);
		bool mmcPlay();
		bool mmcStop();
		bool mmcRecord(bool on);
		// Command thread: the machine control output's key, empty for none.
		const std::string& mmcOutput() const { return m_mmcOutput; }
		// Command thread: whether the machine control output is a present output port now.
		bool mmcOutputConnected() const;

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

		Json status() const; // the settings with the status, as sync.get returns them
		// Command thread: applies a machine control command that came in at the machine control input (the
		// sync.machineControl command the cue thread posts): the transport commands move the transport, the record
		// commands arm or disarm the audio tracks they select.
		void applyMachineControl(CommandContext& context) const;
		// Command thread, with MMC master on: the command to the machine control output, or nothing without one.
		// Returns whether the output took it.
		bool mmcSend(const audio::MidiMessage& message);

		Engine* m_engine = nullptr;
		MidiPorts* m_midi = nullptr;
		Json m_settings;               // command thread
		time::FrameRate m_projectRate; // command thread: for the name of the timecode's
		std::atomic<int> m_locked{-1}; // written by the audio thread: SyncFollower::lockedCode()
		int m_polled = -1;             // cue thread: as it last saw that
		rt::TripleBuffer<Config> m_config;
		SyncGenerator m_generator;
		SyncFollower m_follower;
		bool m_following = false; // audio thread: the follower's config.follow
		// Command thread: the machine control (MMC master) settings, and the output port they name, kept open.
		bool m_mmcActive = false;
		std::string m_mmcOutput;
		uint8_t m_mmcDeviceId = 0x7F;
	};
}
