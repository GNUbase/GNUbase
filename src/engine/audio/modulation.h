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
		bool glides = false;   // PlayedLane::glides
		bool reported = false; // PlayedLane::reported: no event has its static value, so the player sends it back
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
	};

	// Audio thread; made on the command thread for a channel that has modulators, and kept while it does, so that they
	// run on when other settings change.
	class ModulationPlayer
	{
	public:
		ModulationPlayer();

		// Changes a block's automation events (AutomationPlayer::play): the ones of the plan's targets are the values
		// that the modulation moves, and events with the moved values replace them, every g_modulationInterval frames.
		// revision tells a new plan. slots: as for AutomationPlayer::play. fresh: the channel's first block, in which
		// nothing glides, as the fader has no value yet.
		void process(const ModulationPlan& plan, uint64_t revision, bool fresh, const graph::TransportBlock& transport,
			uint32_t frames, double sampleRate, const std::vector<ObjectId>& slots, graph::EventBuffer& source,
			graph::EventBuffer& fader, graph::EventBuffer& plugins) noexcept;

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
			double output = 0.0; // 0 to 1
		};
		struct Moved
		{
			ModulationTarget target;
			ParameterRamp base; // the value it is moved around
			double sent = 0.0;
			bool send = true; // the next value goes out also if it is the same
		};
		struct Out
		{
			size_t target = 0;
			graph::ProcessEvent event;
		};

		void take(const ModulationPlan& plan, const std::vector<ObjectId>& slots,
			const std::array<graph::EventBuffer*, 3>& buffers) noexcept;
		static double play(const PlayedModulator& modulator, const std::array<double, g_modulatorParameters>& values,
			State& state, const graph::TransportBlock& transport, int64_t position, uint32_t frames,
			double sampleRate) noexcept;

		uint64_t m_revision = 0;
		int64_t m_idle = 0; // frames since playback stopped, for modulators in sync with the project
		std::array<State, g_maxModulators> m_states{};
		std::array<Moved, g_maxModulatorConnections> m_moved{};
		size_t m_movedCount = 0;
		std::vector<Out> m_out; // never grows on the audio thread
	};

	// The quarter notes a value of the Note parameters lasts.
	double modulatorNoteLength(double note);
}
