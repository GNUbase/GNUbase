// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/modulation.h"

#include "engine/audio/automation.h"
#include "engine/document/stripparameters.h"
#include "engine/graph/graph.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <tuple>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		constexpr double g_pi = 3.14159265358979323846;

		// A random number from 0 to 1 that depends on its arguments alone, so that every render is the same.
		double randomAt(uint64_t seed, int64_t index) noexcept
		{
			uint64_t x = (seed * 0x9E3779B97F4A7C15ULL) ^ (static_cast<uint64_t>(index) * 0xBF58476D1CE4E5B9ULL);
			x = (x ^ (x >> 30U)) * 0xBF58476D1CE4E5B9ULL;
			x = (x ^ (x >> 27U)) * 0x94D049BB133111EBULL;
			x ^= x >> 31U;
			return static_cast<double>(x >> 11U) / 9007199254740992.0;
		}

		double lerp(double a, double b, double x) noexcept
		{
			return a + ((b - a) * x);
		}

		double unipolar(double x) noexcept
		{
			return std::clamp(0.5 + (0.5 * x), 0.0, 1.0);
		}

		double triangle(double phase) noexcept // as a sine: from the middle up
		{
			const double x = phase + 0.25 - std::floor(phase + 0.25);
			return 1.0 - (4.0 * std::abs(x - 0.5));
		}

		// Stepped random values that glide to each new one over the first part of its step.
		double sampleAndHold(double before, double now, double phase, double glide) noexcept
		{
			return phase < glide ? lerp(before, now, phase / glide) : now;
		}

		double lfoWave(int waveform, double shape, double phase, int64_t cycle, uint64_t seed) noexcept
		{
			const auto alternating = [seed](int64_t k)
			{ return (0.5 * randomAt(seed, k)) + ((k % 2 == 0) ? 0.5 : 0.0); };
			switch (static_cast<LfoWaveform>(waveform))
			{
			case LfoWaveform::Sine:
				return unipolar((std::sin(2.0 * g_pi * phase) + (0.5 * shape * std::sin(6.0 * g_pi * phase))) /
					(1.0 + (0.5 * shape)));
			case LfoWaveform::Triangle: // clipped to a trapezoid
				return unipolar(std::clamp(triangle(phase) / (1.0 - (0.9 * shape)), -1.0, 1.0));
			case LfoWaveform::Saw: // its top moves from the start to the end
				return phase < shape ? phase / shape : (1.0 - phase) / std::max(1.0 - shape, 1e-9);
			case LfoWaveform::Pulse:
				return phase < std::clamp(shape, 0.01, 0.99) ? 1.0 : 0.0;
			case LfoWaveform::Ramp: // after silence
				return phase < shape ? 0.0 : (phase - shape) / std::max(1.0 - shape, 1e-9);
			case LfoWaveform::Log:
				return automationBend(phase, (2.0 * shape) - 1.0);
			case LfoWaveform::SampleHold1:
				return sampleAndHold(randomAt(seed, cycle - 1), randomAt(seed, cycle), phase, shape);
			case LfoWaveform::SampleHold2:
				return sampleAndHold(alternating(cycle - 1), alternating(cycle), phase, shape);
			}
			return 0.0;
		}

		double stepLevel(const std::array<double, g_modulatorParameters>& values, double cycles) noexcept
		{
			const auto count = std::clamp<int64_t>(std::llround(values[ModulatorParameter::StepCount]), 1, 32);
			const auto level = [&values, count](int64_t step)
			{
				return values.at(
					ModulatorParameter::StepLevels + static_cast<size_t>(((step % count) + count) % count));
			};
			const auto step = static_cast<int64_t>(std::floor(cycles));
			const double before = level(step - 1);
			const double now = level(step);
			const auto slope = static_cast<StepSlope>(std::lround(values[ModulatorParameter::StepSlopes]));
			const bool ramps = slope == StepSlope::All || (slope == StepSlope::Rising && now > before) ||
				(slope == StepSlope::Falling && now < before);
			return sampleAndHold(
				before, now, cycles - std::floor(cycles), ramps ? values[ModulatorParameter::StepSlopeAmount] : 0.0);
		}

		double envelope(const std::vector<ModulatorNode>& nodes, double phase) noexcept
		{
			if (nodes.empty())
				return 0.0;
			const auto next = std::upper_bound(nodes.begin(), nodes.end(), phase,
				[](double at, const ModulatorNode& node) { return at < node.position; });
			if (next == nodes.begin())
				return next->value;
			const ModulatorNode& from = *(next - 1);
			if (next == nodes.end())
				return from.value;
			return lerp(from.value, next->value,
				automationBend((phase - from.position) / (next->position - from.position), from.curve));
		}

		double morphWave(double curve, double phase) noexcept
		{
			switch (static_cast<MorphCurve>(std::lround(curve)))
			{
			case MorphCurve::Sine:
				return unipolar(std::sin(2.0 * g_pi * phase));
			case MorphCurve::Triangle:
				return unipolar(triangle(phase));
			case MorphCurve::Saw:
				return 1.0 - phase;
			case MorphCurve::Ramp:
				return phase;
			case MorphCurve::Square:
				return phase < 0.5 ? 1.0 : 0.0;
			case MorphCurve::Pulse:
				return phase < 0.25 ? 1.0 : 0.0;
			}
			return 0.0;
		}

		// Folds what goes beyond -1 to 1 back.
		double wavefold(double phase, double fold, double shape) noexcept
		{
			const double x = lerp(std::sin(2.0 * g_pi * phase), triangle(phase), shape) * (1.0 + (4.0 * fold));
			const double wrapped = (x + 1.0) / 4.0;
			return 1.0 - (2.0 * std::abs(wrapped - std::floor(wrapped) - 0.5));
		}

		// The project position of a frame of the block, idle frames after the cursor while stopped.
		int64_t positionAt(const graph::TransportBlock& transport, uint32_t frame, int64_t idle) noexcept
		{
			for (size_t s = 0; s < transport.segmentCount; ++s)
			{
				const graph::TransportSegment& segment = transport.segments[s];
				if (frame < segment.offset + segment.frames)
					return segment.position + static_cast<int64_t>(frame) - static_cast<int64_t>(segment.offset);
			}
			return transport.position + idle;
		}

		double quartersAt(const graph::TransportBlock& transport, int64_t position, double sampleRate) noexcept
		{
			if (transport.tempoMap != nullptr)
				return static_cast<double>(transport.tempoMap->toTicks(position, sampleRate)) /
					static_cast<double>(time::g_ticksPerQuarter);
			return static_cast<double>(position) / sampleRate * transport.tempo / 60.0;
		}

		double signal(double output, bool bipolar) noexcept
		{
			return bipolar ? (2.0 * output) - 1.0 : output;
		}

		int slotKey(const ModulationTarget& target, const std::vector<ObjectId>& slots) noexcept
		{
			if (target.route != ModulationRoute::Plugin)
				return 0;
			const auto slot = std::find(slots.begin(), slots.end(), target.slot);
			return slot == slots.end() ? -1 : static_cast<int>(slot - slots.begin());
		}

		// AutomationDelays::of for a target, a plugin's by its key. In the pass before the source, a target whose
		// audio arrives late gets the signal of that many frames ago, the pre section included: the audio there is
		// the source's output, which is late by the source's own latency, and delays.pre is that. In the pass after
		// the source, the follower that moves the target hears that audio itself, so its targets behind the
		// source need delays.pre less. The source route's events go with the next block in that pass, so no delay.
		uint32_t delayOf(const AutomationDelays& delays, const ModulationTarget& target, int key, bool late) noexcept
		{
			uint32_t delay = 0;
			switch (target.route)
			{
			case ModulationRoute::Fader:
				if (target.parameter < g_stripEvents)
					delay = delays.fader;
				else
					delay = isPreSection(target.parameter - g_stripEvents) ? delays.pre : delays.strip;
				break;
			case ModulationRoute::Plugin:
			{
				const auto slot = static_cast<size_t>(key);
				delay = slot < delays.slots.size() ? delays.slots[slot] : 0;
				break;
			}
			case ModulationRoute::Source:
				return late ? 0 : delays.instrument;
			}
			if (!late)
				return delay;
			return delay > delays.pre ? delay - delays.pre : 0;
		}

		bool isFor(const graph::ProcessEvent& event, const ModulationTarget& target, int key) noexcept
		{
			// A key of 0xFF marks an event that came with the block from the last one's late pass
			// (ChannelStrip::process): a moved value, not the automation that a target is moved around.
			return event.key != 0xFF && event.type == graph::ProcessEvent::Type::Parameter &&
				event.parameter == target.parameter && (target.route != ModulationRoute::Plugin || event.key == key);
		}

		graph::ProcessEvent parameterEvent(
			const ModulationTarget& target, int key, uint32_t offset, double value, uint32_t ramp) noexcept
		{
			graph::ProcessEvent event;
			event.type = graph::ProcessEvent::Type::Parameter;
			event.offset = offset;
			event.key = static_cast<uint8_t>(key);
			event.parameter = target.parameter;
			event.parameterValue = value;
			event.ramp = ramp;
			return event;
		}

		// A breakpoint lane's value at a frame of the block: straight from one of its events to the next.
		double breakpointValue(const graph::EventBuffer& events, const ModulationTarget& target, int key, double before,
			uint32_t frame) noexcept
		{
			double from = -1.0;
			for (const graph::ProcessEvent& event : events)
			{
				if (!isFor(event, target, key))
					continue;
				if (event.offset > frame)
					return lerp(before, event.parameterValue, (frame - from) / (event.offset - from));
				from = event.offset;
				before = event.parameterValue;
			}
			return before;
		}

		bool sameParameter(const ModulationTarget& a, const ModulationTarget& b) noexcept
		{
			return std::tie(a.route, a.parameter, a.slot) == std::tie(b.route, b.parameter, b.slot);
		}

		auto fields(const PlayedModulator& m)
		{
			return std::tie(m.id, m.type, m.values, m.nodes, m.triggers, m.sideChainPort);
		}
		// Not a reported value (ModulationPlan::sameButReported).
		auto fields(const ModulationTarget& t)
		{
			return std::tuple(t.route, t.parameter, t.slot, t.reported ? 0.0 : t.value, t.minimum, t.maximum, t.glides,
				t.reported, t.automated, t.interpolates);
		}
		auto fields(const ModulationLink& l)
		{
			return std::tie(l.modulator, l.target, l.modulated, l.parameter, l.minimum, l.maximum, l.amount, l.bipolar);
		}
		template <typename T> bool same(const std::vector<T>& a, const std::vector<T>& b)
		{
			return std::equal(
				a.begin(), a.end(), b.begin(), b.end(), [](const T& x, const T& y) { return fields(x) == fields(y); });
		}
	}

	double modulatorNoteLength(double note)
	{
		constexpr std::array<double, 3> variants = {1.0, 2.0 / 3.0, 1.5};
		const auto index = static_cast<size_t>(std::clamp<long>(std::lround(note), 0, 23));
		return 16.0 / static_cast<double>(1U << (index / 3)) * variants.at(index % 3);
	}

	namespace
	{
		// What a modulator plays, from 0 to 1, at a phase of its cycle, by the functions the audio thread plays it
		// with. cycles counts the cycles since the display started, which a Step Modulator's steps and Random's values
		// change with.
		double waveformAt(ModulatorType type, ObjectId id, const std::vector<ModulatorNode>& nodes,
			const std::array<double, g_modulatorParameters>& values, double phase, double cycles) noexcept
		{
			using P = ModulatorParameter;
			switch (type)
			{
			case ModulatorType::Lfo:
				return lfoWave(static_cast<int>(std::lround(values[P::LfoWave])), values[P::LfoShape], phase, 0, id);
			case ModulatorType::Step:
				return stepLevel(values, cycles);
			case ModulatorType::Random:
			{
				const auto model = static_cast<RandomModel>(std::lround(values[P::RandomModels]));
				const auto cycle = static_cast<int64_t>(std::floor(cycles));
				const double within = cycles - std::floor(cycles);
				if (model == RandomModel::Steps)
					return randomAt(id, cycle);
				const double glide = within * within * (3.0 - (2.0 * within));
				const auto eitherEnd = [](double value) { return 0.5 + ((value - 0.5) * 0.5); };
				// Drift goes on from the value its last cycle left, which the display has not: it starts at the
				// middle.
				const double from = model == RandomModel::Smooth ? randomAt(id, cycle) : eitherEnd(randomAt(id, cycle));
				const double to =
					model == RandomModel::Smooth ? randomAt(id, cycle + 1) : eitherEnd(randomAt(id, cycle + 1));
				return lerp(from, to, glide);
			}
			case ModulatorType::Shaper:
				return envelope(nodes, phase);
			case ModulatorType::AttackDecay:
			{
				const double attack = std::clamp(values[P::AttackDecaySkew], 0.001, 0.999);
				return automationBend(
					phase < attack ? phase / attack : (1.0 - phase) / (1.0 - attack), values[P::AttackDecayCurve]);
			}
			case ModulatorType::MorphLfo:
			{
				const double second = phase + values[P::MorphPhase2];
				return lerp(morphWave(values[P::MorphCurve1], phase),
					morphWave(values[P::MorphCurve2], second - std::floor(second)), values[P::MorphAmount]);
			}
			case ModulatorType::WavefoldLfo:
				return wavefold(phase, values[P::FoldAmount], values[P::FoldShape]);
			case ModulatorType::Macro:
				return values[P::MacroValue];
			case ModulatorType::Crossfader:
				return lerp(values[P::CrossfaderInput2], values[P::CrossfaderInput1], values[P::CrossfaderFade]);
			case ModulatorType::SampleHold:
				return values[P::SampleHoldInput];
			case ModulatorType::EnvelopeFollower:
				return 0.0;
			}
			return 0.0;
		}
	}

	std::vector<double> modulatorWaveform(const Modulator& modulator, size_t points)
	{
		std::vector<double> waveform;
		const std::optional<ModulatorType> type = modulatorType(modulator.type);
		// An Envelope Follower has none: what it plays is the envelope of its audio input, which only playback has.
		if (!type || points == 0 || *type == ModulatorType::EnvelopeFollower)
			return waveform;
		std::array<double, g_modulatorParameters> values{};
		for (const processors::ParameterInfo& parameter : modulatorTypes().at(static_cast<size_t>(*type)).parameters)
		{
			const auto set = modulator.parameters.find(parameter.id);
			values.at(parameter.id) = set == modulator.parameters.end() ? parameter.defaultValue : set->second;
		}
		// The cycles of its speed that the display covers: a Step Modulator's whole sequence, one step per cycle, and
		// four cycles of Random's speed, as its values change with them.
		const auto steps = std::clamp<int64_t>(std::llround(values[ModulatorParameter::StepCount]), 1, 32);
		double covered = 1.0;
		if (*type == ModulatorType::Step)
			covered = static_cast<double>(steps);
		else if (*type == ModulatorType::Random)
			covered = 4.0;
		const double phaseOffset = values[ModulatorParameter::Phase];
		waveform.reserve(points);
		for (size_t i = 0; i < points; ++i)
		{
			const double position = (static_cast<double>(i) + 0.5) / static_cast<double>(points);
			const double cycles = position * covered;
			// A Step Modulator's phase shifts by a step: its cycles are its steps.
			const double phase = position + phaseOffset;
			const double value = *type == ModulatorType::Step
				? waveformAt(*type, modulator.id, modulator.nodes, values, phase, cycles + (phaseOffset * covered))
				: waveformAt(*type, modulator.id, modulator.nodes, values, phase - std::floor(phase), cycles);
			waveform.push_back(std::clamp(value, 0.0, 1.0));
		}
		return waveform;
	}

	bool ModulationPlan::operator==(const ModulationPlan& other) const
	{
		return sameButReported(other) &&
			std::equal(targets.begin(), targets.end(), other.targets.begin(), other.targets.end(),
				[](const ModulationTarget& a, const ModulationTarget& b) { return a.value == b.value; });
	}

	bool ModulationPlan::sameButReported(const ModulationPlan& other) const
	{
		return same(modulators, other.modulators) && same(targets, other.targets) && same(links, other.links);
	}

	ModulationPlayer::ModulationPlayer() : m_steps(4096)
	{
		m_out.reserve(3 * graph::g_maxEventsPerBlock);
	}

	void ModulationPlayer::take(
		const ChannelAutomation& automation, const std::vector<ObjectId>& slots, const Buffers& buffers) noexcept
	{
		const ModulationPlan& plan = automation.modulation;
		// A modulator that stays keeps its place in m_states, where the steps have its outputs.
		std::array<bool, g_maxModulators> taken{};
		std::array<bool, g_maxModulators> kept{};
		const size_t modulators = std::min(plan.modulators.size(), m_states.size());
		for (size_t i = 0; i < modulators; ++i)
			for (size_t s = 0; s < m_states.size(); ++s)
				if (m_states.at(s).id == plan.modulators[i].id)
				{
					m_running.at(i) = s;
					taken.at(s) = true;
					kept.at(i) = true;
				}
		for (size_t i = 0, s = 0; i < modulators; ++i)
		{
			if (kept.at(i))
				continue;
			while (taken.at(s))
				++s;
			m_running.at(i) = s;
			taken.at(s) = true;
			State& state = m_states.at(s);
			state = {};
			state.id = plan.modulators[i].id;
			state.since = m_end;
		}
		for (size_t s = 0; s < m_states.size(); ++s)
			if (!taken.at(s))
				m_states.at(s) = {};

		// The modulators of the pass after the source: the followers that take the track's own audio, and the
		// modulators they move, so that those run after them too.
		for (size_t i = 0; i < modulators; ++i)
			m_late.at(i) =
				plan.modulators[i].type == ModulatorType::EnvelopeFollower && plan.modulators[i].sideChainPort < 0;
		for (bool changed = true; changed;)
		{
			changed = false;
			for (const ModulationLink& link : plan.links)
				if (link.target < 0 && m_late.at(link.modulator) && !m_late.at(link.modulated))
				{
					m_late.at(link.modulated) = true;
					changed = true;
				}
		}
		for (size_t t = 0; t < plan.targets.size() && t < m_targetLate.size(); ++t)
		{
			bool late = false;
			for (const ModulationLink& link : plan.links)
				if (link.target == static_cast<int>(t) && m_late.at(link.modulator))
					late = true;
			m_targetLate.at(t) = late;
		}
		const std::array<Moved, g_maxModulatorConnections> before = m_moved;
		const size_t count = m_movedCount;
		m_movedCount = std::min(plan.targets.size(), m_moved.size());
		for (size_t i = 0; i < m_movedCount; ++i)
		{
			Moved& moved = m_moved.at(i);
			moved = {};
			moved.target = plan.targets[i];
			moved.base.set(moved.target.value, 0);
			// The one that only the plugin knows, or where its automation is.
			for (size_t old = 0; old < count && (!moved.target.reported || moved.target.automated); ++old)
				if (sameParameter(before.at(old).target, moved.target))
					moved.base = before.at(old).base;
		}
		// The new automation sends the values of the targets that aren't modulated any more, but not those that only
		// the plugin knows.
		std::array<bool, g_maxModulatorConnections> gone{};
		bool any = false;
		for (size_t i = 0; i < count; ++i)
		{
			const ModulationTarget& target = before.at(i).target;
			gone.at(i) = target.route != ModulationRoute::Fader &&
				std::none_of(plan.targets.begin(), plan.targets.end(),
					[&target](const ModulationTarget& each) { return sameParameter(each, target); });
			any = any || gone.at(i);
		}
		if (!any)
			return;
		for (const PlayedLane& lane : automation.lanes)
			for (size_t i = 0; i < count && lane.reported && lane.points.empty(); ++i)
			{
				const ModulationTarget& target = before.at(i).target;
				const int key = slotKey(target, slots);
				if (gone.at(i) && key >= 0 && lane.parameter == target.parameter && lane.target.slot == target.slot &&
					(lane.kind == PlayedLane::Kind::Plugin) == (target.route == ModulationRoute::Plugin))
					buffers.at(static_cast<size_t>(target.route))
						->add(parameterEvent(target, key, 0, lane.staticValue, 0));
			}
	}

	namespace
	{
		// The peak level of a bus over the frames of a step, as the audio input of an Envelope Follower or a
		// side-chained Sample & Hold.
		double peakLevel(const float* const* audio, int channels, uint32_t at, uint32_t frames) noexcept
		{
			double peak = 0.0;
			for (int c = 0; c < channels; ++c)
			{
				const float* channel = audio[c];
				for (uint32_t f = at; f < (at + frames); ++f)
				{
					peak = std::max(peak, std::abs(static_cast<double>(channel[f])));
				}
			}
			return peak;
		}

		// The audio input of a modulator for a step: its side-chain bus at its port, or the channel's own audio.
		double inputLevel(const PlayedModulator& modulator, const float* const* audio, int audioChannels,
			const graph::AudioBus* sideChain, int sideChainCount, uint32_t at, uint32_t frames) noexcept
		{
			if (modulator.sideChainPort >= 0)
			{
				if (modulator.sideChainPort < sideChainCount && sideChain != nullptr)
				{
					const graph::AudioBus& bus = sideChain[modulator.sideChainPort];
					return peakLevel(bus.audio, bus.channels, at, frames);
				}
				return 0.0;
			}
			return peakLevel(audio, audioChannels, at, frames);
		}
	}

	double ModulationPlayer::play(const PlayedModulator& modulator,
		const std::array<double, g_modulatorParameters>& values, State& state, const graph::TransportBlock& transport,
		uint32_t at, int64_t position, uint32_t frames, double sampleRate, double input) noexcept
	{
		using P = ModulatorParameter;
		const auto mode = static_cast<RetriggerMode>(std::lround(values[P::Retriggering]));
		const bool synced = mode == RetriggerMode::Sync;
		const bool oneShot = modulator.type == ModulatorType::Shaper && values[P::ShaperLoop] < 0.5;
		const bool retrigger = values[P::Retrigger] >= 0.5;
		const bool first = !state.started;
		bool starts = first || (retrigger && !state.triggering && !synced);
		state.triggering = retrigger;
		bool triggered = false;
		for (size_t s = 0; s < transport.segmentCount && mode == RetriggerMode::Midi; ++s)
		{
			// The notes that play in the step, also where the cycle jumps in it.
			const graph::TransportSegment& segment = transport.segments[s];
			const uint32_t begin = std::max(segment.offset, at);
			const uint32_t end = std::min(segment.offset + segment.frames, at + frames);
			if (begin >= end)
				continue;
			const int64_t from = segment.position + (begin - segment.offset);
			const auto next = std::lower_bound(modulator.triggers.begin(), modulator.triggers.end(), from);
			triggered = triggered || (next != modulator.triggers.end() && *next < from + (end - begin));
		}
		if (starts || triggered)
		{
			// An envelope that notes trigger waits for the first one at its end.
			const bool waits = first && !triggered && oneShot && mode == RetriggerMode::Midi;
			state.started = true;
			++state.starts;
			state.cycles.fill(waits ? 1.0 : 0.0);
			state.offset =
				values[P::RandomPhase] >= 0.5 ? randomAt(modulator.id, -int64_t{state.starts}) : values[P::Phase];
			state.cycle = -1;
			starts = true;
		}

		const double length = modulatorNoteLength(values[P::Note]);
		const double secondLength = modulator.type == ModulatorType::MorphLfo && values[P::MorphSyncNote] < 0.5
			? modulatorNoteLength(values[P::MorphNote2])
			: length;
		std::array<double, 2> cycles = state.cycles;
		double offset = state.offset;
		if (synced)
		{
			const double quarters = quartersAt(transport, position, sampleRate);
			cycles = {quarters / length, quarters / secondLength};
			offset = values[P::Phase];
		}
		const double seconds = static_cast<double>(frames) / sampleRate;
		const bool byNote = values[P::SyncMode] >= 0.5;
		state.cycles[0] += seconds * (byNote ? transport.tempo / 60.0 / length : values[P::Frequency]);
		state.cycles[1] += seconds * (byNote ? transport.tempo / 60.0 / secondLength : values[P::Frequency]);
		if (values[P::Hold] >= 0.5 && !first)
			return state.output;

		const double total = cycles[0] + offset;
		const double phase = total - std::floor(total);
		const auto cycle = static_cast<int64_t>(std::floor(total));
		const bool newCycle = starts || cycle != state.cycle;
		state.cycle = cycle;
		switch (modulator.type)
		{
		case ModulatorType::Lfo:
			return lfoWave(
				static_cast<int>(std::lround(values[P::LfoWave])), values[P::LfoShape], phase, cycle, modulator.id);
		case ModulatorType::Step:
			return stepLevel(values, cycles[0] + (offset * std::round(values[P::StepCount])));
		case ModulatorType::Random:
		{
			const auto model = static_cast<RandomModel>(std::lround(values[P::RandomModels]));
			if (model == RandomModel::Steps)
				return randomAt(modulator.id, cycle);
			const double glide = phase * phase * (3.0 - (2.0 * phase));
			if (model == RandomModel::Smooth)
				return lerp(randomAt(modulator.id, cycle), randomAt(modulator.id, cycle + 1), glide);
			if (newCycle) // the drift goes on from where it is, back in from its ends
			{
				state.from = state.to;
				const double next = state.to + ((randomAt(modulator.id, cycle) - 0.5) * 0.5);
				state.to = std::min(std::abs(next), 2.0 - std::abs(next));
			}
			return lerp(state.from, state.to, glide);
		}
		case ModulatorType::Shaper:
			return envelope(modulator.nodes, oneShot && !synced && total >= 1.0 ? 1.0 : phase);
		case ModulatorType::AttackDecay:
		{
			const double attack = std::clamp(values[P::AttackDecaySkew], 0.001, 0.999);
			const double curve = values[P::AttackDecayCurve];
			return automationBend(phase < attack ? phase / attack : (1.0 - phase) / (1.0 - attack), curve);
		}
		case ModulatorType::MorphLfo:
		{
			const double second =
				cycles[1] + (synced ? values[P::MorphPhase2] : (offset - values[P::Phase]) + values[P::MorphPhase2]);
			return lerp(morphWave(values[P::MorphCurve1], phase),
				morphWave(values[P::MorphCurve2], second - std::floor(second)), values[P::MorphAmount]);
		}
		case ModulatorType::WavefoldLfo:
			return wavefold(phase, values[P::FoldAmount], values[P::FoldShape]);
		case ModulatorType::Macro:
			return values[P::MacroValue];
		case ModulatorType::Crossfader:
			return lerp(values[P::CrossfaderInput2], values[P::CrossfaderInput1], values[P::CrossfaderFade]);
		case ModulatorType::SampleHold:
			// With a side-chain input, it takes the side-chain signal once per cycle; without one, its Input
			// parameter (reference manual p. 1062).
			if (newCycle)
				return modulator.sideChainPort >= 0 ? input : values[P::SampleHoldInput];
			return state.output;
		case ModulatorType::EnvelopeFollower:
		{
			// A control signal from the envelope of the audio input (reference manual pp. 1051-1052): only levels
			// above the threshold are processed, the attack and release smooth the rest, and the gain scales it.
			const double attack = std::max(values[P::EnvelopeAttack], 0.01) / 1000.0;   // s
			const double release = std::max(values[P::EnvelopeRelease], 0.01) / 1000.0; // s
			const double levelDb = 20.0 * std::log10(std::max(input, 1e-9));
			const double target = levelDb >= values[P::EnvelopeThreshold] ? std::min(input, 1.0) : 0.0;
			const double stepSeconds = static_cast<double>(frames) / sampleRate;
			const double rising = 1.0 - std::exp(-stepSeconds / attack);
			const double falling = 1.0 - std::exp(-stepSeconds / release);
			state.envelope += (target - state.envelope) * (target > state.envelope ? rising : falling);
			return state.envelope * values[P::EnvelopeGain];
		}
		}
		return 0.0;
	}

	const ModulationPlayer::Step& ModulationPlayer::step(size_t back) const noexcept
	{
		return m_steps[(m_stepCount - 1 - back) % m_steps.size()];
	}

	size_t ModulationPlayer::stepAt(int64_t frame) const noexcept
	{
		size_t newest = 0;
		size_t oldest = static_cast<size_t>(std::min<uint64_t>(m_stepCount, m_steps.size())) - 1;
		while (newest < oldest)
		{
			const size_t middle = (newest + oldest) / 2;
			if (step(middle).begin <= frame)
				oldest = middle;
			else
				newest = middle + 1;
		}
		return newest;
	}

	double ModulationPlayer::amount(const ModulationPlan& plan, size_t index, const Step& step) const noexcept
	{
		double sum = 0.0;
		for (const ModulationLink& link : plan.links)
			if (link.target == static_cast<int>(index))
			{
				const size_t running = m_running.at(link.modulator);
				const State& state = m_states.at(running);
				sum += link.amount *
					signal(step.begin < state.since ? state.first : step.outputs.at(running), link.bipolar);
			}
		const ModulationTarget& target = m_moved.at(index).target;
		return sum * (target.maximum - target.minimum);
	}

	void ModulationPlayer::run(const ModulationPlan& plan, const graph::TransportBlock& transport,
		const graph::AudioBus* sideChain, int sideChainCount, uint32_t frames, double sampleRate) noexcept
	{
		const size_t count = std::min(plan.modulators.size(), m_states.size());
		m_blockStep = m_stepCount;
		for (uint32_t at = 0; at < frames; at += g_modulationInterval)
		{
			const uint32_t length = std::min(g_modulationInterval, frames - at);
			const int64_t position = positionAt(transport, at, m_idle);
			m_idle = transport.segmentCount > 0 ? 0 : m_idle + length;
			Step& step = m_steps[m_stepCount++ % m_steps.size()];
			step.begin = m_end;
			step.frames = length;
			step.position = position;
			for (size_t i = 0; i < count; ++i)
			{
				if (m_late.at(i))
					continue; // it takes the track's own audio, which the source renders after this pass
				const PlayedModulator& played = plan.modulators[i];
				std::array<double, g_modulatorParameters> values = played.values;
				for (const ModulationLink& link : plan.links)
					if (link.target < 0 && link.modulated == i) // a later modulator's output is the last step's
					{
						const double output = m_states.at(m_running.at(link.modulator)).output;
						double& value = values.at(link.parameter);
						value = std::clamp(
							value + (link.amount * signal(output, link.bipolar) * (link.maximum - link.minimum)),
							link.minimum, link.maximum);
					}
				// The audio input of a side-chained Envelope Follower, or of a side-chained Sample & Hold.
				const double input = played.type == ModulatorType::EnvelopeFollower ||
						(played.type == ModulatorType::SampleHold && played.sideChainPort >= 0)
					? inputLevel(played, nullptr, 0, sideChain, sideChainCount, at, length)
					: 0.0;
				State& state = m_states.at(m_running.at(i));
				state.output = std::clamp(
					play(played, values, state, transport, at, position, length, sampleRate, input), 0.0, 1.0);
				if (step.begin == state.since)
					state.first = state.output;
				step.outputs.at(m_running.at(i)) = state.output;
			}
			m_end += length;
		}
	}

	void ModulationPlayer::runLate(const ModulationPlan& plan, const graph::TransportBlock& transport,
		const float* const* audio, int audioChannels, const graph::AudioBus* sideChain, int sideChainCount,
		uint32_t frames, double sampleRate) noexcept
	{
		const size_t count = std::min(plan.modulators.size(), m_states.size());
		uint64_t next = m_blockStep; // the first of the block's steps, which run made
		for (uint32_t at = 0; at < frames; at += g_modulationInterval)
		{
			const uint32_t length = std::min(g_modulationInterval, frames - at);
			Step& step = m_steps[next++ % m_steps.size()];
			for (size_t i = 0; i < count; ++i)
			{
				if (!m_late.at(i))
					continue;
				const PlayedModulator& played = plan.modulators[i];
				std::array<double, g_modulatorParameters> values = played.values;
				for (const ModulationLink& link : plan.links)
					if (link.target < 0 && link.modulated == i)
					{
						// As in run: a modulator that has run in this step already, one that ran before the
						// source or one before this one here, has its output in the step; a later one's is in
						// the step before.
						const size_t running = m_running.at(link.modulator);
						const Step& from = !m_late.at(link.modulator) || link.modulator < i
							? step
							: this->step(stepAt(step.begin - 1));
						const double output = from.outputs.at(running);
						double& value = values.at(link.parameter);
						value = std::clamp(
							value + (link.amount * signal(output, link.bipolar) * (link.maximum - link.minimum)),
							link.minimum, link.maximum);
					}
				// The audio input: the track's own audio, which the source rendered, or its side-chain bus.
				const double input = inputLevel(played, audio, audioChannels, sideChain, sideChainCount, at, length);
				State& state = m_states.at(m_running.at(i));
				state.output = std::clamp(
					play(played, values, state, transport, at, step.position, length, sampleRate, input), 0.0, 1.0);
				if (step.begin == state.since)
					state.first = state.output;
				step.outputs.at(m_running.at(i)) = state.output;
			}
		}
	}

	void ModulationPlayer::put(size_t index, int key, uint32_t offset, double value, uint32_t ramp) noexcept
	{
		Moved& moved = m_moved.at(index);
		moved.send = m_out.size() == m_out.capacity() || moved.settings == 0; // then in a later block
		if (moved.send)
			return;
		moved.sent = value;
		m_out.push_back({index, parameterEvent(moved.target, key, offset, value, ramp)});
	}

	void ModulationPlayer::move(const ModulationPlan& plan, size_t index, int key, const graph::EventBuffer& events,
		uint32_t frames, uint32_t delay) noexcept
	{
		Moved& moved = m_moved.at(index);
		const ModulationTarget& target = moved.target;
		const int64_t begin = m_end - frames - delay; // where the block is in the steps
		size_t back = stepAt(begin);
		for (uint32_t at = 0; at < frames;)
		{
			const Step& current = step(back);
			const int64_t end = current.begin + current.frames - begin;
			const auto until = static_cast<uint32_t>(std::min<int64_t>(end, frames));
			uint32_t offset = at;
			bool glides = target.glides && (!m_fresh || at != 0);
			for (const graph::ProcessEvent& event : events)
				if (event.offset >= at && event.offset < until && isFor(event, target, key))
				{
					// The automation jumps: so does the moved value, there.
					if (event.ramp == 0 && event.parameterValue != moved.base.value)
					{
						offset = event.offset;
						glides = false;
					}
					moved.base.set(event.parameterValue, event.ramp);
					moved.send = true; // a new processor may need it
				}
			double base = moved.base.value;
			for (uint32_t i = at; i < until && moved.base.length != 0; ++i)
				moved.base.next();
			double moves = amount(plan, index, current);
			if (target.glides)
			{
				// It arrives there at the end of the step, of which a late one may have only a part in the block.
				base = moved.base.value;
				if (end > until)
					moves = lerp(amount(plan, index, step(stepAt(current.begin - 1))), moves,
						1.0 - (static_cast<double>(end - until) / current.frames));
			}
			const double value = std::clamp(base + moves, target.minimum, target.maximum);
			if (moved.send || value != moved.sent)
				put(index, key, offset, value, glides ? until - at : 0);
			at = until;
			back = back > 0 ? back - 1 : 0;
		}
	}

	// The plugin goes straight from one event to the next, so a jump gets one at the frame before it, and what moves
	// between them one at the last frame of the step. After its last event a value stays.
	void ModulationPlayer::moveBreakpoints(const ModulationPlan& plan, size_t index, int key,
		const graph::EventBuffer& events, uint32_t frames, uint32_t delay) noexcept
	{
		Moved& moved = m_moved.at(index);
		const ModulationTarget& target = moved.target;
		const int64_t begin = m_end - frames - delay;
		size_t back = stepAt(begin);
		int64_t last = -1; // the frame of the last event put
		for (uint32_t at = 0; at < frames;)
		{
			const Step& current = step(back);
			const auto until = static_cast<uint32_t>(std::min<int64_t>(current.begin + current.frames - begin, frames));
			const double moves = amount(plan, index, current);
			const auto valueAt = [&](uint32_t frame) noexcept
			{
				return std::clamp(breakpointValue(events, target, key, moved.base.value, frame) + moves, target.minimum,
					target.maximum);
			};
			const auto inStep = [&](const graph::ProcessEvent& event) noexcept
			{ return event.offset >= at && event.offset < until && isFor(event, target, key); };
			const double from = valueAt(at);
			const double to = valueAt(until - 1);
			const bool plays = from != to || std::any_of(events.begin(), events.end(), inStep);
			if (plays || moved.send || from != moved.sent)
			{
				if (last + 1 < at && from != moved.sent && !moved.send)
					put(index, key, at - 1, moved.sent, 0);
				put(index, key, at, from, 0);
				last = at;
			}
			for (const graph::ProcessEvent& event : events)
				if (event.offset > last && inStep(event))
				{
					put(index, key, event.offset, valueAt(event.offset), 0);
					last = event.offset;
				}
			if (plays && last + 1 < until)
			{
				put(index, key, until - 1, to, 0);
				last = until - 1;
			}
			at = until;
			back = back > 0 ? back - 1 : 0;
		}
		moved.base.set(breakpointValue(events, target, key, moved.base.value, frames), 0);
	}

	void ModulationPlayer::process(const ChannelAutomation& automation, bool fresh,
		const graph::TransportBlock& transport, const graph::AudioBus* sideChain, int sideChainCount, uint32_t frames,
		double sampleRate, const std::vector<ObjectId>& slots, const std::vector<const graph::Processor*>& processors,
		const AutomationDelays& delays, graph::EventBuffer& source, graph::EventBuffer& fader,
		graph::EventBuffer& plugins) noexcept
	{
		const ModulationPlan& plan = automation.modulation;
		const Buffers buffers = {&fader, &source, &plugins};
		if (automation.revision != m_revision)
		{
			m_revision = automation.revision;
			take(automation, slots, buffers);
		}
		m_fresh = (m_fresh || fresh) && !plan.modulators.empty();
		if (plan.modulators.empty())
			return;
		m_out.clear();
		// Before the source renders: the modulators that don't take the track's own audio. The events they make for
		// the source go to it, which takes them in this block.
		run(plan, transport, sideChain, sideChainCount, frames, sampleRate);
		moveTargets(plan, buffers, slots, processors, delays, frames, source, false);
	}

	void ModulationPlayer::processLate(const ChannelAutomation& automation, const graph::TransportBlock& transport,
		const float* const* audio, int audioChannels, const graph::AudioBus* sideChain, int sideChainCount,
		uint32_t frames, double sampleRate, const std::vector<ObjectId>& slots,
		const std::vector<const graph::Processor*>& processors, const AutomationDelays& delays,
		const graph::EventBuffer& sourceEvents, graph::EventBuffer& source, graph::EventBuffer& fader,
		graph::EventBuffer& plugins) noexcept
	{
		const ModulationPlan& plan = automation.modulation;
		const Buffers buffers = {&fader, &source, &plugins};
		if (plan.modulators.empty())
		{
			m_fresh = m_fresh && frames == 0;
			return;
		}
		m_out.clear();
		// After the source rendered: the followers that take the track's own audio, together with what they move.
		runLate(plan, transport, audio, audioChannels, sideChain, sideChainCount, frames, sampleRate);
		moveTargets(plan, buffers, slots, processors, delays, frames, sourceEvents, true);
		m_fresh = m_fresh && frames == 0;
	}

	void ModulationPlayer::moveTargets(const ModulationPlan& plan, const Buffers& buffers,
		const std::vector<ObjectId>& slots, const std::vector<const graph::Processor*>& processors,
		const AutomationDelays& delays, uint32_t frames, const graph::EventBuffer& sourceEvents, bool late) noexcept
	{
		std::array<int, g_maxModulatorConnections> keys{};
		for (size_t t = 0; t < m_movedCount; ++t)
		{
			Moved& moved = m_moved.at(t);
			const int key = slotKey(moved.target, slots);
			keys.at(t) = key;
			if (m_targetLate.at(t) != late)
			{
				keys.at(t) = -1; // not this pass's: its events stay for the other one
				continue;
			}
			if (key < 0)
				continue; // the graph that plays doesn't have the plugin (yet, or any more)
			// The plugin has other values than the ones sent, or is another one.
			const size_t place = moved.target.route == ModulationRoute::Plugin ? static_cast<size_t>(key) + 1 : 0;
			const graph::Processor* processor =
				moved.target.route != ModulationRoute::Fader && place < processors.size() ? processors[place] : nullptr;
			const uint64_t settings = processor != nullptr ? processor->settingsSerial() : 1;
			moved.send = moved.send || settings != moved.settings;
			moved.settings = settings;
			// In the late pass the source has taken its events already, so its targets are moved around the ones it
			// got.
			const graph::EventBuffer& events = late && moved.target.route == ModulationRoute::Source
				? sourceEvents
				: *buffers.at(static_cast<size_t>(moved.target.route));
			const uint32_t delay = delayOf(delays, moved.target, key, late);
			if (frames == 0)
			{
				// Nothing plays yet, but these values are what the next block's move around.
				for (const graph::ProcessEvent& event : events)
					if (isFor(event, moved.target, key))
					{
						moved.base.set(event.parameterValue, event.ramp);
						moved.send = true;
					}
			}
			else if (moved.target.interpolates)
			{
				moveBreakpoints(plan, t, key, events, frames, delay);
			}
			else
			{
				move(plan, t, key, events, frames, delay);
			}
		}
		// By time, so that where they don't all fit no target loses all of its own.
		std::sort(m_out.begin(), m_out.end(), [](const Out& a, const Out& b) noexcept
			{ return std::tie(a.event.offset, a.target) < std::tie(b.event.offset, b.target); });
		for (size_t route = 0; route < buffers.size(); ++route)
		{
			graph::EventBuffer& buffer = *buffers.at(route);
			buffer.removeIf(
				[&](const graph::ProcessEvent& event)
				{
					for (size_t t = 0; t < m_movedCount; ++t)
						if (m_targetLate.at(t) == late && static_cast<size_t>(m_moved.at(t).target.route) == route &&
							keys.at(t) >= 0 && isFor(event, m_moved.at(t).target, keys.at(t)))
							return true;
					return false;
				});
			for (const Out& out : m_out)
				if (m_targetLate.at(out.target) == late &&
					static_cast<size_t>(m_moved.at(out.target).target.route) == route &&
					// Half of the buffer stays free for notes, as for the automation's ramps.
					(buffer.size() >= buffer.capacity() / 2 || !buffer.add(out.event)))
					m_moved.at(out.target).send = true;
		}
	}
}
