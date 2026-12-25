// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/modulation.h"

#include "engine/audio/automation.h"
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

		bool isFor(const graph::ProcessEvent& event, const ModulationTarget& target, int key) noexcept
		{
			return event.type == graph::ProcessEvent::Type::Parameter && event.parameter == target.parameter &&
				(target.route != ModulationRoute::Plugin || event.key == key);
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

		bool sameParameter(const ModulationTarget& a, const ModulationTarget& b) noexcept
		{
			return std::tie(a.route, a.parameter, a.slot) == std::tie(b.route, b.parameter, b.slot);
		}

		auto fields(const PlayedModulator& m)
		{
			return std::tie(m.id, m.type, m.values, m.nodes, m.triggers);
		}
		// Not a reported value, which changes by itself (PlayedLane::operator==).
		auto fields(const ModulationTarget& t)
		{
			return std::tuple(
				t.route, t.parameter, t.slot, t.reported ? 0.0 : t.value, t.minimum, t.maximum, t.glides, t.reported);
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

	bool ModulationPlan::operator==(const ModulationPlan& other) const
	{
		return same(modulators, other.modulators) && same(targets, other.targets) && same(links, other.links);
	}

	ModulationPlayer::ModulationPlayer()
	{
		m_out.reserve(3 * graph::g_maxEventsPerBlock);
	}

	void ModulationPlayer::take(const ModulationPlan& plan, const std::vector<ObjectId>& slots,
		const std::array<graph::EventBuffer*, 3>& buffers) noexcept
	{
		std::array<State, g_maxModulators> states{};
		for (size_t i = 0; i < plan.modulators.size() && i < states.size(); ++i)
		{
			const ObjectId id = plan.modulators[i].id;
			for (const State& old : m_states)
				if (old.id == id)
					states.at(i) = old;
			states.at(i).id = id;
		}
		m_states = states;

		const std::array<Moved, g_maxModulatorConnections> before = m_moved;
		const size_t count = m_movedCount;
		m_movedCount = std::min(plan.targets.size(), m_moved.size());
		for (size_t i = 0; i < m_movedCount; ++i)
		{
			Moved& moved = m_moved.at(i);
			moved = {};
			moved.base.set(plan.targets[i].value, 0);
			for (size_t old = 0; old < count; ++old)
				if (sameParameter(before.at(old).target, plan.targets[i]))
					moved.base = before.at(old).base; // where its automation is
			moved.target = plan.targets[i];
		}
		// The new automation sends the values of the targets that aren't modulated any more, but not those that only
		// the plugin knows.
		for (size_t i = 0; i < count; ++i)
		{
			const ModulationTarget& target = before.at(i).target;
			const int key = slotKey(target, slots);
			if (target.reported && key >= 0 &&
				std::none_of(plan.targets.begin(), plan.targets.end(),
					[&target](const ModulationTarget& each) { return sameParameter(each, target); }))
				buffers.at(static_cast<size_t>(target.route))
					->add(parameterEvent(target, key, 0, before.at(i).base.value, 0));
		}
	}

	double ModulationPlayer::play(const PlayedModulator& modulator,
		const std::array<double, g_modulatorParameters>& values, State& state, const graph::TransportBlock& transport,
		int64_t position, uint32_t frames, double sampleRate) noexcept
	{
		using P = ModulatorParameter;
		const auto mode = static_cast<RetriggerMode>(std::lround(values[P::Retriggering]));
		const bool synced = mode == RetriggerMode::Sync;
		const bool oneShot = modulator.type == ModulatorType::Shaper && values[P::ShaperLoop] < 0.5;
		const bool retrigger = values[P::Retrigger] >= 0.5;
		bool starts = !state.started || (retrigger && !state.triggering && !synced);
		state.triggering = retrigger;
		bool triggered = false;
		if (mode == RetriggerMode::Midi && transport.segmentCount > 0)
		{
			const auto next = std::lower_bound(modulator.triggers.begin(), modulator.triggers.end(), position);
			triggered = next != modulator.triggers.end() && *next < position + static_cast<int64_t>(frames);
		}
		if (starts || triggered)
		{
			// An envelope that notes trigger waits for the first one at its end.
			const bool waits = !state.started && !triggered && oneShot && mode == RetriggerMode::Midi;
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
		if (values[P::Hold] >= 0.5 && !starts)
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
			return newCycle ? values[P::SampleHoldInput] : state.output;
		}
		return 0.0;
	}

	void ModulationPlayer::process(const ModulationPlan& plan, uint64_t revision, bool fresh,
		const graph::TransportBlock& transport, uint32_t frames, double sampleRate, const std::vector<ObjectId>& slots,
		graph::EventBuffer& source, graph::EventBuffer& fader, graph::EventBuffer& plugins) noexcept
	{
		const std::array<graph::EventBuffer*, 3> buffers = {&fader, &source, &plugins};
		if (revision != m_revision)
		{
			m_revision = revision;
			take(plan, slots, buffers);
		}
		if (plan.modulators.empty())
			return;
		m_out.clear();
		const size_t count = std::min(plan.modulators.size(), m_states.size());
		std::array<int, g_maxModulatorConnections> keys{};
		for (size_t t = 0; t < m_movedCount; ++t)
			keys.at(t) = slotKey(m_moved.at(t).target, slots);
		for (uint32_t at = 0; at < frames; at += g_modulationInterval)
		{
			const uint32_t length = std::min(g_modulationInterval, frames - at);
			const int64_t position = positionAt(transport, at, m_idle);
			m_idle = transport.segmentCount > 0 ? 0 : m_idle + length;
			for (size_t i = 0; i < count; ++i)
			{
				std::array<double, g_modulatorParameters> values = plan.modulators[i].values;
				for (const ModulationLink& link : plan.links)
					if (link.target < 0 && link.modulated == i) // a later modulator's output is the last step's
					{
						double& value = values.at(link.parameter);
						value = std::clamp(value +
								(link.amount * signal(m_states.at(link.modulator).output, link.bipolar) *
									(link.maximum - link.minimum)),
							link.minimum, link.maximum);
					}
				State& state = m_states.at(i);
				state.output = std::clamp(
					play(plan.modulators[i], values, state, transport, position, length, sampleRate), 0.0, 1.0);
			}
			for (size_t t = 0; t < m_movedCount; ++t)
			{
				Moved& moved = m_moved.at(t);
				const ModulationTarget& target = moved.target;
				if (keys.at(t) < 0)
					continue; // the graph that plays doesn't have the plugin (yet, or any more)
				uint32_t offset = at;
				bool glides = target.glides && (!fresh || at != 0);
				for (const graph::ProcessEvent& event : *buffers.at(static_cast<size_t>(target.route)))
					if (event.offset >= at && event.offset < at + length && isFor(event, target, keys.at(t)))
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
				for (uint32_t i = 0; i < length && moved.base.length != 0; ++i)
					moved.base.next();
				if (target.glides) // it arrives there at the end of the step
					base = moved.base.value;
				double amount = 0.0;
				for (const ModulationLink& link : plan.links)
					if (link.target == static_cast<int>(t))
						amount += link.amount * signal(m_states.at(link.modulator).output, link.bipolar);
				const double value =
					std::clamp(base + (amount * (target.maximum - target.minimum)), target.minimum, target.maximum);
				if ((!moved.send && value == moved.sent) || m_out.size() == m_out.capacity())
					continue;
				moved.send = false;
				moved.sent = value;
				m_out.push_back({t, parameterEvent(target, keys.at(t), offset, value, glides ? length : 0)});
			}
		}
		for (size_t route = 0; route < buffers.size(); ++route)
		{
			graph::EventBuffer& buffer = *buffers.at(route);
			buffer.removeIf(
				[&](const graph::ProcessEvent& event)
				{
					for (size_t t = 0; t < m_movedCount; ++t)
						if (static_cast<size_t>(m_moved.at(t).target.route) == route && keys.at(t) >= 0 &&
							isFor(event, m_moved.at(t).target, keys.at(t)))
							return true;
					return false;
				});
			for (const Out& out : m_out)
				if (static_cast<size_t>(m_moved.at(out.target).target.route) == route &&
					// Half of the buffer stays free for notes, as for the automation's ramps.
					(buffer.size() >= buffer.capacity() / 2 || !buffer.add(out.event)))
					m_moved.at(out.target).send = true;
		}
	}
}
