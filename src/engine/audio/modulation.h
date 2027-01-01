// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/stripsections.h"
#include "engine/document/modulators.h"
#include "engine/graph/events.h"
#include "engine/graph/processor.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// Modulation playback (#187, docs/features/modulators.md): the audio thread computes a track's modulators every
// g_modulationInterval frames and moves the parameters they are connected to around the values that the channel's
// automation or static settings give them.
namespace gnubase::engine
{
	inline constexpr uint32_t g_modulationInterval = 64;

	struct AutomationDelays;
	struct ChannelAutomation;

	// Which of the automation's event buffers a parameter's events are in (AutomationPlayer::play).
	enum class ModulationRoute : uint8_t
	{
		Fader, // the fader's and the strip's sections'
		Source,
		Plugin,
	};

	struct PlayedModulator
	{
		ObjectId id = 0;
		ModulatorType type = ModulatorType::Lfo;
		std::array<double, g_modulatorParameters> values{}; // by ModulatorParameter
		std::vector<ModulatorNode> nodes;
		std::vector<int64_t> triggers; // the note starts that retrigger it (RenderModulator::triggers)
		int sideChainPort = -1; // its side-chain input's port on the channel's node, or -1 for the track's own audio
	};

	// A parameter of the channel that modulators move.
	struct ModulationTarget
	{
		ModulationRoute route = ModulationRoute::Fader;
		uint32_t parameter = 0; // the events' parameter id
		ObjectId slot = 0;      // Plugin
		double value = 0.0;     // the static value
		double minimum = 0.0;
		double maximum = 1.0;
		bool glides = false;       // PlayedLane::glides
		bool reported = false;     // PlayedLane::reported: value is the plugin's own, which no event of the lane has
		bool automated = false;    // the lane has points, whose events say what to move instead of value
		bool interpolates = false; // PlayedLane::interpolates: its events are breakpoints
	};

	// A connection from a modulator to a target, or to a parameter of a modulator (modulated, parameter).
	struct ModulationLink
	{
		size_t modulator = 0;
		int target = -1;
		size_t modulated = 0;
		uint32_t parameter = 0;
		double minimum = 0.0; // of that parameter
		double maximum = 1.0;
		double amount = 0.0; // of the parameter's range
		bool bipolar = false;
	};

	// What a channel's modulators play, compiled by the command thread with its automation.
	struct ModulationPlan
	{
		std::vector<PlayedModulator> modulators; // in the order of their slots, which they run in
		std::vector<ModulationTarget> targets;
		std::vector<ModulationLink> links;

		bool operator==(const ModulationPlan& other) const;
		// The same but for reported values: those come from the plugins, so the lanes don't go out again for them
		// (PlayedLane::operator==).
		bool sameButReported(const ModulationPlan& other) const;
	};

	// Audio thread; made on the command thread for a channel that has modulators, and kept while it does, so that they
	// run on when other settings change.
	class ModulationPlayer
	{
	public:
		ModulationPlayer();

		// The pass before the source renders. It changes a block's automation events (AutomationPlayer::play): the
		// ones of the plan's targets are the values that the modulation moves, and events with the moved values
		// replace them, every g_modulationInterval frames. automation: what plays, with the plan; its revision tells
		// a new one. slots and delays: as for AutomationPlayer::play; a target whose audio arrives late gets the
		// signal of that many frames ago. processors: the source and the slots' plugins, in the order of slots, whose
		// parameters get their moved values again when graph::Processor::settingsSerial says so. sideChain,
		// sideChainCount: the channel's node's side-chain input buses, which arrive with the block and which a
		// side-chained Envelope Follower or Sample & Hold takes its input from. The events for the source (source)
		// go to it, which takes them in this block. fresh: the channel's first block, in which nothing glides, as
		// the fader has no value yet. The modulators that take the track's own audio run in processLate, after the
		// source rendered.
		void process(const ChannelAutomation& automation, bool fresh, const graph::TransportBlock& transport,
			const graph::AudioBus* sideChain, int sideChainCount, uint32_t frames, double sampleRate,
			const std::vector<ObjectId>& slots, const std::vector<const graph::Processor*>& processors,
			const AutomationDelays& delays, graph::EventBuffer& source, graph::EventBuffer& fader,
			graph::EventBuffer& plugins) noexcept;
		// The pass after the source rendered: the followers that take the track's own audio (audio, audioChannels),
		// together with what they move. Their targets behind the source get their events in this block — the audio
		// they hear is already late by the source's latency, so those targets need delays.pre less — and those on
		// the source go to `source` with the next block, their offsets inside it. sourceEvents: the block's source
		// events, which the late targets are moved around (the source has taken them already). fresh: as in
		// process.
		void processLate(const ChannelAutomation& automation, const graph::TransportBlock& transport,
			const float* const* audio, int audioChannels, const graph::AudioBus* sideChain, int sideChainCount,
			uint32_t frames, double sampleRate, const std::vector<ObjectId>& slots,
			const std::vector<const graph::Processor*>& processors, const AutomationDelays& delays,
			const graph::EventBuffer& sourceEvents, graph::EventBuffer& source, graph::EventBuffer& fader,
			graph::EventBuffer& plugins) noexcept;

	private:
		// A modulator's state from step to step.
		struct State
		{
			ObjectId id = 0;
			bool started = false;
			bool triggering = false; // Retrigger was on in the last step
			uint32_t starts = 0;
			std::array<double, 2> cycles{}; // free running: since it started; the Morph LFO's second one too
			double offset = 0.0;            // the phase it started at
			int64_t cycle = 0;              // Random and Sample & Hold: the cycle whose value they hold
			double from = 0.5;              // Random's drift
			double to = 0.5;
			double output = 0.0;   // 0 to 1
			double envelope = 0.0; // an Envelope Follower's smoothed level
			int64_t since = 0;     // the frame it started at (Step::begin), and its output there, which it has before
			double first = 0.0;
		};
		// The outputs of a step, each at its modulator's index in m_states.
		struct Step
		{
			int64_t begin = 0; // counted in the frames processed
			uint32_t frames = 0;
			int64_t position = 0; // the project position of its first frame (run)
			std::array<double, g_maxModulators> outputs{};
		};
		struct Moved
		{
			ModulationTarget target;
			ParameterRamp base; // the value it is moved around
			double sent = 0.0;
			bool send = true;      // the next value goes out also if it is the same
			uint64_t settings = 0; // its processor's settingsSerial; 0: it gets no values
		};
		struct Out
		{
			size_t target = 0;
			graph::ProcessEvent event;
		};

		using Buffers = std::array<graph::EventBuffer*, 3>; // by ModulationRoute

		void take(
			const ChannelAutomation& automation, const std::vector<ObjectId>& slots, const Buffers& buffers) noexcept;
		static double play(const PlayedModulator& modulator, const std::array<double, g_modulatorParameters>& values,
			State& state, const graph::TransportBlock& transport, uint32_t at, int64_t position, uint32_t frames,
			double sampleRate, double input) noexcept;
		// Runs the modulators of the pass before the source over the block, step by step, and makes the block's
		// steps. sideChain, sideChainCount: the channel's node's side-chain buses, for the modulators that take an
		// audio input from one.
		void run(const ModulationPlan& plan, const graph::TransportBlock& transport, const graph::AudioBus* sideChain,
			int sideChainCount, uint32_t frames, double sampleRate) noexcept;
		// Runs the modulators of the pass after the source over the block's steps, which run made. audio,
		// audioChannels: the channel's node's audio after the source rendered, for the followers that take it as their
		// input.
		void runLate(const ModulationPlan& plan, const graph::TransportBlock& transport, const float* const* audio,
			int audioChannels, const graph::AudioBus* sideChain, int sideChainCount, uint32_t frames,
			double sampleRate) noexcept;
		// Moves the targets of one pass around their events and puts the moved values out. late: the pass after the
		// source; sourceEvents: the block's source events, which the late pass's source targets are moved around.
		void moveTargets(const ModulationPlan& plan, const Buffers& buffers, const std::vector<ObjectId>& slots,
			const std::vector<const graph::Processor*>& processors, const AutomationDelays& delays, uint32_t frames,
			const graph::EventBuffer& sourceEvents, bool late) noexcept;
		// Follows a target's events over a block of frames frames, delay frames after the steps, and puts out the moved
		// values.
		void move(const ModulationPlan& plan, size_t index, int key, const graph::EventBuffer& events, uint32_t frames,
			uint32_t delay) noexcept;
		void moveBreakpoints(const ModulationPlan& plan, size_t index, int key, const graph::EventBuffer& events,
			uint32_t frames, uint32_t delay) noexcept;
		void put(size_t index, int key, uint32_t offset, double value, uint32_t ramp) noexcept;
		// How far a step moves a target.
		double amount(const ModulationPlan& plan, size_t index, const Step& step) const noexcept;
		// The step so many before the last one, and how many before it the one with a frame is: the oldest for an
		// earlier frame.
		const Step& step(size_t back) const noexcept;
		size_t stepAt(int64_t frame) const noexcept;

		uint64_t m_revision = 0;
		bool m_fresh = false; // process's fresh, until a block with frames (processLate ends it)
		int64_t m_idle = 0;   // frames since playback stopped, for modulators in sync with the project
		std::array<State, g_maxModulators> m_states{};
		std::array<size_t, g_maxModulators> m_running{}; // the index in m_states of each of the plan's modulators
		// The modulators of the pass after the source, by their index in the plan: the followers that take the
		// track's own audio, and the modulators they move (take).
		std::array<bool, g_maxModulators> m_late{};
		// The targets moved in the pass after the source, by their index in m_moved: those a late modulator moves.
		std::array<bool, g_maxModulatorConnections> m_targetLate{};
		// ponytail: the last 4096 steps, 5 s at 48 kHz or half of that with blocks of 32 frames, for later audio the
		// oldest one; sized by the delays if a path is ever later than that.
		std::vector<Step> m_steps;
		uint64_t m_stepCount = 0; // all there were
		uint64_t m_blockStep = 0; // the first of the last block's steps (run)
		int64_t m_end = 0;        // the frames processed
		std::array<Moved, g_maxModulatorConnections> m_moved{};
		size_t m_movedCount = 0;
		std::vector<Out> m_out; // never grows on the audio thread
	};

	// The quarter notes a value of the Note parameters lasts.
	double modulatorNoteLength(double note);

	// The waveform displays' points per modulator (reference manual pp. 1053-1054).
	inline constexpr size_t g_modulatorWaveformPoints = 64;

	// What a modulator plays over one cycle of its speed, as that many values from 0 to 1 that the waveform displays
	// draw (reference manual pp. 1053-1054): a Step Modulator's whole sequence of steps, four cycles of Random's
	// speed, and the same value for what doesn't move within a cycle, such as a Macro Knob's. Computed on the command
	// thread from the modulator's settings, without what only playback has: an Envelope Follower's envelope, a
	// retrigger that notes cause, and Random's drift, which keeps the values of its last cycles.
	std::vector<double> modulatorWaveform(const Modulator& modulator, size_t points = g_modulatorWaveformPoints);
}
