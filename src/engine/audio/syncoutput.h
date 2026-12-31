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
#include <bitset>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <utility>
#include <vector>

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
		bool alwaysSendStart = false;     // Start instead of Continue where playback starts after the project start
		bool clockInStop = false;         // MIDI clock goes on, at the cursor's tempo, while the transport stands
		bool clockFollowsPosition = true; // MIDI Clock Follows Project Position: the Song Position Pointer follows
		bool mtcFollowsTime =
			true; // MIDI Timecode Follows Project Time: with it off, jumps while playing don't move MTC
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
		// Whether the clock ran in the last block, so that a receiver follows it.
		bool clockRunning() const noexcept { return m_clockRunning; }

		// Ends the playback at position: clock() has Stop if the clock ran, mtc() MTC's full-frame SysEx of the
		// position if it ran — and if the cursor moved while stopped, so that a locate positions a receiver that
		// stands still — and the next block that plays starts the clock and MTC afresh.
		void stop(time::Samples position, double sampleRate, time::FrameRate rate, double startTime) noexcept;

		// Nothing to the destinations this block, as a render through external hardware drives them instead (#3334):
		// the clock and MTC start afresh once it ended.
		void silence() noexcept
		{
			m_clock.clear();
			m_mtc.clear();
			m_clockRunning = false;
			m_clockStarted = false;
			m_mtcRunning = false;
			m_stopPhase = 0.0;
			m_stoppedAt = -1;
		}

		// The same, and Stop in clock(), once the render that drove the destinations ended.
		void silenceStop() noexcept;

	private:
		void playClock(const graph::TransportSegment& segment, const time::TempoMap& tempo, double sampleRate,
			const SyncOptions& options) noexcept;
		void playMtc(const graph::TransportSegment& segment, double sampleRate, time::FrameRate rate, double startTime,
			const SyncOptions& options) noexcept;

		audio::MidiBuffer m_clock;
		audio::MidiBuffer m_mtc;
		bool m_clockRunning = false;
		bool m_clockStarted = false; // a Start or Continue went out: with no position following, the receiver's place
		int64_t m_clockNext = 0;     // the position the clock's playback goes on from
		int64_t m_clockTick = 0;     // the next clock, in 24ths of a quarter note
		int64_t m_clockFirst = 0;    // the clock that follows the song position
		int64_t m_clockAt = 0;       // the samples m_clockTick fell on in the last block
		double m_stopPhase = 0.0;    // while stopped: samples to the next clock
		bool m_mtcRunning = false;
		int64_t m_mtcNext = 0;      // the position MTC goes on from
		int64_t m_quarterFrame = 0; // the next quarter frame, counted from timecode zero
		int64_t m_mtcFirst = 0;     // the quarter frame that begins MTC's first full timecode
		int64_t m_mtcAt = 0;        // the samples m_quarterFrame fell on in the last block
		time::FrameRate m_mtcRate;  // the frame rate MTC runs at
		int64_t m_stoppedAt = -1;   // the cursor while stopped, -1 while playing: a locate there sends the full frame
	};

	// The project synchronization setup (reference manual pp. 1507-1512): sync.get and sync.set, the generator that
	// sends the destinations' messages to the MIDI output ports, the follower of incoming timecode that the Sources
	// page sets up, and MIDI machine control both ways. The settings are the user setting sync.setup.
	class SyncOutput
	{
	public:
		static constexpr size_t g_maxPorts = 16; // per kind

		static constexpr int g_maxMachineTracks = 64; // machineControl.tracks

		SyncOutput(); // with the default settings, which an engine without the commands keeps, as an offline render's

		// Registers the sync commands; the ports open through midi.
		void registerCommands(Engine& engine, MidiPorts& midi);
		// Command thread: the user setting sync.setup, all settings or some; the others get their defaults. Emits
		// sync.changed if they changed.
		void apply(const Json& setup, CommandContext* context);
		// Command thread: a render's own destinations and their preferences, as the setup names them, so that the
		// hardware follows the render's playback instead of the live engine's (#3334, p. 51). It follows no timecode
		// and sends no machine control.
		void applyForRender(const Json& setup);
		// Command thread: the MIDI output ports that the destinations name, the MIDI clock's and the timecode's.
		std::vector<std::string> destinations() const;
		// Command thread: the ports the destinations open through, for an engine that registers no commands, such as
		// a render's.
		void usePorts(MidiPorts& midi) { m_midi = &midi; }
		// The cue thread, regularly: has the command thread announce that playback locked to the timecode or lost it,
		// posts the machine control SysEx that came in at the machine control inputs (sync.machineControl), and polls
		// the machine that the MMC Master Panel has online (sync.pollMachine).
		void poll();

		// Audio thread, after the graph processed the block: makes its messages and queues them for the ports, at
		// time, the host time of the block's first frame, plus their frame at the device's sample rate.
		void process(const graph::TransportBlock& transport, uint32_t frames, const time::TempoMap& tempo,
			double sampleRate, time::FrameRate rate, double startTime, MidiPorts& midi, HostTime time,
			double deviceRate) noexcept;
		// Audio thread, instead of process: the destinations get nothing this block, because a render plays through
		// the external hardware and drives them itself (#3334). At the render's first block the settings that came
		// since the last block are taken over, as process does, as no block of the live engine takes them while the
		// render plays: a clock that ran until now gets Stop on the ports it ran on, so that a receiver stands while
		// the render positions it with its Song Position Pointer, and the ports that have the clock now are the ones
		// the render drives.
		void handOverToRender(MidiPorts& midi, HostTime time, double deviceRate) noexcept;
		// Audio thread, and the job's thread under the engine's hardware mutex: Stop to the clock ports that the
		// render drove, once it ended. The clock and the timecode start afresh with the next block that plays.
		void stopDestinations(MidiPorts& midi, HostTime time, double deviceRate) noexcept;

		// Audio thread, before the transport plays the block that starts at device frame blockStart: while external
		// sync follows MIDI timecode, the quarter frames that came in (MidiPorts::timecode) start, move or stop the
		// transport (SyncFollower), and while it follows linear timecode, the block of the audio input it comes in at
		// (of the device's inputs, at deviceRate) does; the latencies are the device's, in frames. While arranger mode
		// plays a chain
		// (plan), the timecode is a time along the chain, not a project position: it is compared with where the
		// transport is along the chain, and playback moves to the step, repeat and position it falls at (pp. 412-413).
		void follow(const audio::MidiBuffer& timecode, const float* const* inputs, int inputChannels, double deviceRate,
			int64_t blockStart, uint32_t frames, uint32_t inputLatency, uint32_t latency, Transport& transport,
			double sampleRate, time::FrameRate rate, double startTime, const ArrangerPlan* plan) noexcept;

		// The start or move the follower waits on (#2318): the cue thread and the offline render loop cue its target,
		// so that the audio tracks' disk streams are ready where playback lands, and answer it.
		CuedChase& chase() { return m_follower.chase(); }
		// Command thread, after every command: the project's frame rate, sample rate and start time.
		void setProject(time::FrameRate rate, double sampleRate, double startTime)
		{
			m_projectRate = rate;
			m_sampleRate = sampleRate;
			m_startTime = startTime;
		}
		// Command thread: the names of the audio device's input ports, as sources.ltcInput has one.
		void setAudioInputs(std::vector<std::string> names);
		// Audio thread: whether playback follows timecode, as of the last block.
		bool following() const { return m_following != Source::Internal; }

		// Command thread: whether MMC master routes the transport commands to the machine control output
		// (machineControl.active while external sync is on, reference manual pp. 1511-1513).
		bool mmcMaster() const;
		// Command thread: whether a Play waits for the incoming timecode instead of starting playback on the
		// internal clock: MMC master while following timecode (p. 1513).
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
		enum class Source : uint8_t
		{
			Internal,
			Mtc,
			Ltc
		};

		// What the audio thread needs of the settings: the output slots (MidiPorts::outputSlot), the options and
		// whether and how it follows timecode.
		struct Config
		{
			std::array<int, g_maxPorts> clockSlots{};
			size_t clockCount = 0;
			std::array<int, g_maxPorts> mtcSlots{};
			size_t mtcCount = 0;
			SyncOptions options;
			Source follow = Source::Internal;
			FollowOptions followOptions;
		};

		Json status() const; // the settings with the status, as sync.get returns them
		// The clock and the timecode destinations of settings, and their preferences, in config.
		void readDestinations(const Json& settings, Config& config);
		// Command thread: applies what came in at the machine control inputs (the sync.machineControl command the cue
		// thread posts): a master's commands, or a machine's response.
		void applyMachineControl(CommandContext& context);
		// One command of a master, its byte and the data after its count: the transport commands move the transport,
		// Record Strobe and Record Exit start and end recording, Write and Masked Write arm the audio tracks, and Read
		// is answered with the position.
		void applyMachineCommand(CommandContext& context, uint8_t command, const std::vector<uint8_t>& data);
		// A response of the machine: its timecode, motion state and record status, for the MMC Master Panel.
		void applyMachineResponse(CommandContext& context, const std::vector<uint8_t>& message);
		// Forgets what the machine answered: it is gone or no longer polled.
		void clearMachineAnswer();
		// Command thread, with MMC master on: the command to the machine control output, or nothing without one.
		// Returns whether the output took it.
		bool mmcSend(const audio::MidiMessage& message);
		// The MMC Master Panel (reference manual p. 1512): sync.machine, sync.setMachine, sync.machineCommand and
		// sync.pollMachine.
		void registerMachineCommands();
		Json machine() const;
		void setMachine(CommandContext& context);
		// Sends the machine a command, whether MMC master is on or not. Throws CommandError where the output is
		// missing.
		void sendToMachine(std::initializer_list<uint8_t> command);
		void sendToMachine(const audio::MidiMessage& message);
		void findLtcInput(); // sets m_ltcInput

		Engine* m_engine = nullptr;
		MidiPorts* m_midi = nullptr;
		Json m_settings;               // command thread
		time::FrameRate m_projectRate; // command thread: for the name of the timecode's, as the next two for MMC's
		double m_sampleRate = 48000.0;
		double m_startTime = 0.0;
		std::vector<std::string> m_audioInputs; // command thread
		std::atomic<int> m_ltcInput{-1};        // the device input sources.ltcInput names, -1 for none there
		std::atomic<int> m_locked{-1};          // written by the audio thread: SyncFollower::lockedCode()
		int m_polled = -1;                      // cue thread: as it last saw that
		rt::TripleBuffer<Config> m_config;
		SyncGenerator m_generator;
		// Audio thread: the clock ports that a render through external hardware took over (#3334), and whether it
		// drives them now. It keeps them whatever the settings say meanwhile, and gets its Stop on them once it
		// ended, so that the final Stop goes to the ports that it drove.
		bool m_rendering = false;
		std::array<int, g_maxPorts> m_renderClock{};
		size_t m_renderClockCount = 0;
		SyncFollower m_follower;
		Source m_following = Source::Internal; // audio thread: the follower's config.follow
		// Command thread: the machine control (MMC master) settings, and the output port they name, kept open.
		bool m_mmcActive = false;
		std::string m_mmcOutput;
		uint8_t m_mmcDeviceId = 0x7F;
		// Command thread: the machine that the MMC Master Panel controls. The armed tracks by their bit in MMC's
		// standard track bitmap: 0 video, 2 timecode, 3 and 4 the auxiliary tracks, from 5 on the audio tracks.
		using MachineTracks = std::bitset<5 + g_maxMachineTracks>;
		// MMC's Write of the Track Record Ready field: the bitmap of the armed tracks, with that many audio tracks.
		static audio::MidiMessage trackRecordReady(uint8_t deviceId, const MachineTracks& armed, size_t tracks);
		MachineTracks m_machineArmed;
		std::atomic<bool> m_machineOnline{false};                // the cue thread polls the machine
		std::chrono::steady_clock::time_point m_machinePolled;   // cue thread
		std::chrono::steady_clock::time_point m_machineAnswered; // the last response
		bool m_machineConnected = false;                         // it answered within the timeout
		std::string m_machineTimecode;                           // empty while it didn't answer with one
		std::string m_machineMotion;                             // its Motion Control Tally state, empty while none
		std::optional<bool> m_machineRecording;                  // its Record Status, empty while none
	};
}
