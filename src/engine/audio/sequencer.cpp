// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/sequencer.h"

#include "engine/audio/automation.h"
#include "engine/document/layered.h"
#include "engine/graph/graph.h"
#include "engine/metronome/metronome.h"
#include "engine/midi/articulationmaps.h"
#include "engine/midi/expressionevent.h"
#include "engine/midi/hermode.h"
#include "engine/midi/midivalues.h"
#include "engine/plugins/effectevents.h"
#include "engine/plugins/pluginslot.h"
#include "platform/log.h"
#include "platform/rt/realtime.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <string_view>
#include <tuple>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		// Live Input (#933): the pitch class set playing at position, the nearest pitch of it, down on a tie.
		int liveInputPitch(const std::vector<LiveHarmony>& harmonies, int64_t position, int pitch) noexcept
		{
			const auto after = std::upper_bound(harmonies.begin(), harmonies.end(), position,
				[](int64_t at, const LiveHarmony& harmony) { return at < harmony.start; });
			if (after == harmonies.begin() || std::prev(after)->classes == 0)
				return pitch;
			const uint16_t classes = std::prev(after)->classes;
			for (int distance = 0; distance < 12; ++distance)
				for (const int candidate : {pitch - distance, pitch + distance})
					if (candidate >= 0 && candidate <= 127 && ((classes >> (candidate % 12)) & 1U) != 0)
						return candidate;
			return pitch;
		}

		constexpr int64_t g_never = std::numeric_limits<int64_t>::max();
		constexpr int64_t g_now = std::numeric_limits<int64_t>::min(); // the end of a note to end at once

		// MidiChase as the flags the audio thread reads.
		constexpr uint8_t g_chaseNotes = 1;
		constexpr uint8_t g_chaseControllers = 2;
		constexpr uint8_t g_chasePrograms = 4;
		constexpr uint8_t g_chasePitchBend = 8;
		constexpr uint8_t g_chaseBeyondParts = 16;
		constexpr uint8_t g_neverReset = 32;
		constexpr uint8_t g_chaseControllerEvents = g_chaseControllers | g_chasePrograms | g_chasePitchBend;

		// A registered or assignable parameter's key in the slots map that makeChaseTrack builds.
		struct ParameterKey
		{
			bool registered = false;
			uint8_t channel = 0;
			uint16_t number = 0;
			bool operator<(const ParameterKey& other) const
			{
				return std::tie(registered, channel, number) < std::tie(other.registered, other.channel, other.number);
			}
		};
		using ParameterSlots = std::map<ParameterKey, uint32_t>; // parameter -> its slot, while the index is built

		// A controller event's kind for chasing (ChaseLane::kind), or -1 if it isn't chased. A registered or assignable
		// parameter's kind is g_notes + 32 + its slot in the sequence's parameters, or -1 if it has no slot there.
		int chaseKind(const RenderController& controller, const ParameterSlots& slots)
		{
			const int channel = controller.channel % 16;
			switch (controller.type)
			{
			case ControllerType::Control:
			{
				// Data entry and the parameter numbers only mean something in the order they came in (#177): a
				// control change of one of them on its own isn't chased.
				const int number = controller.number % 128;
				if (number == 6 || number == 38 || (number >= 98 && number <= 101))
					return -1;
				return (channel * 128) + number;
			}
			case ControllerType::Program:
				return static_cast<int>(MidiSequencer::g_notes) + channel;
			case ControllerType::PitchBend:
				return static_cast<int>(MidiSequencer::g_notes) + 16 + channel;
			case ControllerType::Registered:
			case ControllerType::Assignable:
			{
				// Chased by number, as the four control changes the event plays as (#2331).
				const auto found = slots.find({controller.type == ControllerType::Registered, controller.channel,
					static_cast<uint16_t>(controller.number % (g_maxParameterNumber + 1))});
				return found == slots.end() ? -1 : static_cast<int>(MidiSequencer::g_notes + 32 + found->second);
			}
			case ControllerType::ChannelPressure:
			case ControllerType::PolyPressure:
			case ControllerType::SysEx:
			case ControllerType::Articulation:
			case ControllerType::Text:
			case ControllerType::Lyrics:
			case ControllerType::Smf:
			case ControllerType::Dynamics:
				return -1;
			}
			return -1;
		}

		int chaseKind(const RenderController& controller)
		{
			return chaseKind(controller, {});
		}

		bool chases(uint32_t kind, uint8_t chase)
		{
			if (kind < MidiSequencer::g_notes)
				return (chase & g_chaseControllers) != 0;
			if (kind < MidiSequencer::g_notes + 16)
				return (chase & g_chasePrograms) != 0;
			if (kind < MidiSequencer::g_notes + 32)
				return (chase & g_chasePitchBend) != 0;
			return (chase & g_chaseControllers) != 0; // a registered or assignable parameter
		}

		// How the track is heard again in this block (ChaseTrack::heardAgain).
		HeardAgain heard(const ChaseTrack& track) noexcept
		{
			return track.heardAgain ? track.heardAgain->load(std::memory_order_relaxed) : HeardAgain::No;
		}

		// Whether the track is muted at the position playback lands: by its mute lane, or else by its mute button as
		// the automation of the block has it (ChaseTrack).
		bool mutedAt(const ChaseTrack& track, int64_t position) noexcept
		{
			if (!track.muteLane.empty())
				return automationValue(track.muteLane, position) >= 0.5;
			return track.buttonMuted && track.buttonMuted->load(std::memory_order_relaxed);
		}

		bool raised(const ChaseTrack& track) noexcept
		{
			return heard(track) != HeardAgain::No;
		}

		// Indexes events by kind: order gets the indices of those with a kind, by kind and then in their order, lanes
		// the runs of one kind.
		template <typename Event, typename KindOf> void indexByKind(const std::vector<Event>& events, KindOf kindOf,
			std::vector<uint32_t>& order, std::vector<ChaseLane>& lanes)
		{
			order.clear();
			lanes.clear();
			for (size_t i = 0; i < events.size(); ++i)
				if (kindOf(events[i]) >= 0)
					order.push_back(static_cast<uint32_t>(i));
			std::stable_sort(order.begin(), order.end(),
				[&](uint32_t a, uint32_t b) { return kindOf(events[a]) < kindOf(events[b]); });
			for (size_t i = 0; i < order.size(); ++i)
			{
				const auto kind = static_cast<uint32_t>(kindOf(events[order[i]]));
				if (lanes.empty() || lanes.back().kind != kind)
					lanes.push_back({kind, static_cast<uint32_t>(i), static_cast<uint32_t>(i)});
				lanes.back().last = static_cast<uint32_t>(i + 1);
			}
		}

		// Sorts controller events (by position) by kind and finds the runs of one kind.
		template <typename KindOf> void index(ChaseIndex& index, KindOf kindOf)
		{
			std::stable_sort(index.controllers.begin(), index.controllers.end(),
				[&](const RenderController& a, const RenderController& b) { return kindOf(a) < kindOf(b); });
			index.lanes.clear();
			for (size_t i = 0; i < index.controllers.size(); ++i)
			{
				const auto kind = static_cast<uint32_t>(kindOf(index.controllers[i]));
				if (index.lanes.empty() || index.lanes.back().kind != kind)
					index.lanes.push_back({kind, static_cast<uint32_t>(i), static_cast<uint32_t>(i)});
				index.lanes.back().last = static_cast<uint32_t>(i + 1);
			}
		}

		// The last of a lane's events before a position, or nullptr.
		template <typename Event, typename PositionOf> const Event* lastBefore(const std::vector<Event>& events,
			const std::vector<uint32_t>& order, const ChaseLane& lane, int64_t position, PositionOf positionOf)
		{
			const auto first = order.begin() + lane.first;
			const auto found = std::lower_bound(first, order.begin() + lane.last, position,
				[&](uint32_t i, int64_t at) { return positionOf(events[i]) < at; });
			return found == first ? nullptr : &events[*std::prev(found)];
		}

		// The first of the expression kinds (MidiSequence::expressionLanes) of a note, or, with pitch 0, of its
		// channel.
		uint32_t expressionKinds(uint32_t output, uint8_t channel, uint8_t pitch, uint32_t count) noexcept
		{
			return ((((output * 16) + (channel % 16U)) * 128) + (pitch % 128U)) * count;
		}

		// Whether an expression is a MIDI message for its whole channel, not for its note alone.
		bool isChannelWide(uint32_t type) noexcept
		{
			return type >= plugin::expressionId(plugin::NoteExpression::MidiPitchBend) &&
				type <= plugin::expressionId(plugin::NoteExpression::MidiControlLast) &&
				type != plugin::expressionId(plugin::NoteExpression::MidiPolyPressure);
		}

		// The MIDI expression that plays the same message as a controller event of the parts, if any.
		std::optional<uint32_t> sameMessage(const RenderController& controller)
		{
			switch (controller.type)
			{
			case ControllerType::Control:
				return plugin::expressionId(plugin::NoteExpression::MidiControlFirst) + (controller.number % 128U);
			case ControllerType::PitchBend:
				return plugin::expressionId(plugin::NoteExpression::MidiPitchBend);
			case ControllerType::ChannelPressure:
				return plugin::expressionId(plugin::NoteExpression::MidiAftertouch);
			case ControllerType::PolyPressure:
				return plugin::expressionId(plugin::NoteExpression::MidiPolyPressure);
			default:
				return std::nullopt;
			}
		}

		// Command thread: MidiSequence::chasedExpressions and expressionLanes.
		void indexExpressions(MidiSequence& sequence)
		{
			sequence.chasedExpressions.clear();
			sequence.expressionLanes.clear();
			std::vector<uint32_t> types;
			types.reserve(sequence.expressions.size());
			for (const RenderExpression& point : sequence.expressions)
				types.push_back(point.type);
			std::sort(types.begin(), types.end());
			types.erase(std::unique(types.begin(), types.end()), types.end());
			sequence.expressionTypeCount = static_cast<uint32_t>(std::max<size_t>(types.size(), 1));
			if (types.empty())
				return;
			const auto typeIndex = [&types](uint32_t type)
			{ return static_cast<uint32_t>(std::lower_bound(types.begin(), types.end(), type) - types.begin()); };
			const auto hasType = [&types](uint32_t type)
			{ return std::binary_search(types.begin(), types.end(), type); };
			std::vector<std::pair<uint32_t, ChasedExpression>> found;
			const auto add = [&](uint32_t output, uint8_t channel, uint8_t pitch, const ChasedExpression& chased)
			{
				const uint32_t first = expressionKinds(
					output, channel, isChannelWide(chased.type) ? uint8_t{0} : pitch, sequence.expressionTypeCount);
				found.emplace_back(first + typeIndex(chased.type), chased);
			};
			// At one position the parts' events play before the notes' expression.
			for (const RenderController& controller : sequence.controllers)
				if (const std::optional<uint32_t> type = sameMessage(controller); type && hasType(*type))
					add(controller.output, controller.channel, static_cast<uint8_t>(controller.number),
						{controller.position, 0.0, *type, true});
			for (const RenderExpression& point : sequence.expressions)
			{
				// Data entry and the parameter numbers only mean something in their order, as in chaseKind.
				const uint32_t first = plugin::expressionId(plugin::NoteExpression::MidiControlFirst);
				const uint32_t last = plugin::expressionId(plugin::NoteExpression::MidiControlLast);
				if (point.type >= first && point.type <= last)
				{
					const uint32_t number = point.type - first;
					if (number == 6 || number == 38 || (number >= 98 && number <= 101))
						continue;
				}
				add(point.output, point.channel, point.pitch, {point.position, point.value, point.type, false});
			}
			std::stable_sort(found.begin(), found.end(), [](const auto& a, const auto& b)
				{ return std::tie(a.first, a.second.position) < std::tie(b.first, b.second.position); });
			sequence.chasedExpressions.reserve(found.size());
			for (const auto& [kind, chased] : found)
			{
				const auto at = static_cast<uint32_t>(sequence.chasedExpressions.size());
				if (sequence.expressionLanes.empty() || sequence.expressionLanes.back().kind != kind)
					sequence.expressionLanes.push_back({kind, at, at});
				sequence.expressionLanes.back().last = at + 1;
				sequence.chasedExpressions.push_back(chased);
			}
		}

		// The expression lanes of a note, or, with pitch 0, of its channel.
		std::pair<const ChaseLane*, const ChaseLane*> lanesOf(
			const MidiSequence& sequence, const RenderNote& note, uint8_t pitch) noexcept
		{
			const uint32_t count = std::max(sequence.expressionTypeCount, 1U);
			const uint32_t kind = expressionKinds(note.output, note.channel, pitch, count);
			const ChaseLane* const first = sequence.expressionLanes.data();
			const ChaseLane* const last = first + sequence.expressionLanes.size();
			const auto before = [](const ChaseLane& lane, uint32_t wanted) { return lane.kind < wanted; };
			const ChaseLane* const from = std::lower_bound(first, last, kind, before);
			return {from, std::lower_bound(from, last, kind + count, before)};
		}

		graph::ProcessEvent noteEvent(graph::ProcessEvent::Type type, uint16_t index, uint32_t offset)
		{
			graph::ProcessEvent event;
			event.offset = offset;
			event.type = type;
			event.channel = static_cast<uint8_t>(index / 128);
			event.key = static_cast<uint8_t>(index % 128);
			return event;
		}

		// Follows the events' notes in held, by channel * 128 + pitch.
		void holdNotes(const graph::EventBuffer& events, std::array<bool, MidiSequencer::g_notes>& held) noexcept
		{
			for (const graph::ProcessEvent& event : events)
				if (event.output == 0 &&
					(event.type == graph::ProcessEvent::Type::NoteOn ||
						event.type == graph::ProcessEvent::Type::NoteOff))
					held[((event.channel % 16) * 128) + (event.key % 128)] =
						event.type == graph::ProcessEvent::Type::NoteOn;
		}

		void holdRoutedNotes(const graph::EventBuffer& events, graph::EventBuffer& held) noexcept
		{
			for (graph::ProcessEvent event : events)
			{
				if (event.output == 0 ||
					(event.type != graph::ProcessEvent::Type::NoteOn &&
						event.type != graph::ProcessEvent::Type::NoteOff))
					continue;
				held.removeIf([&](const graph::ProcessEvent& note)
					{ return note.output == event.output && graph::noteKey(note) == graph::noteKey(event); });
				if (event.type == graph::ProcessEvent::Type::NoteOn)
				{
					event.offset = 0;
					held.add(event);
				}
			}
		}

		void endRoutedNotes(graph::EventBuffer& held, graph::EventBuffer& out) noexcept
		{
			held.removeIf(
				[&](graph::ProcessEvent event)
				{
					event.type = graph::ProcessEvent::Type::NoteOff;
					event.velocity = 0;
					return out.addEnd(event);
				});
		}

		// The factory of the built-in MIDI effects, which every sequencer shares: it holds their descriptors only.
		std::shared_ptr<plugin::Factory> builtinEffects()
		{
			static const std::shared_ptr<plugin::Factory> factory = std::make_shared<processors::BuiltinFactory>();
			return factory;
		}

		graph::ProcessEvent controllerEvent(
			ControllerType type, uint8_t channel, uint8_t number, uint32_t value, uint32_t offset)
		{
			using Type = graph::ProcessEvent::Type;
			graph::ProcessEvent event;
			event.offset = offset;
			event.channel = channel;
			event.key = number;
			event.value = value;
			switch (type)
			{
			case ControllerType::Control:
				event.type = Type::Controller;
				break;
			case ControllerType::PitchBend:
				event.type = Type::PitchBend;
				event.key = 0;
				break;
			case ControllerType::ChannelPressure:
				event.type = Type::ChannelPressure;
				event.key = 0;
				break;
			case ControllerType::PolyPressure:
				event.type = Type::PolyPressure;
				break;
			case ControllerType::Program:
				event.type = Type::Program;
				break;
			case ControllerType::SysEx:
			case ControllerType::Articulation: // never rendered: directions play through the slots' output events
			case ControllerType::Registered:   // controllerEvent(RenderController) makes their events
			case ControllerType::Assignable:
			case ControllerType::Text: // never rendered: meta events play nothing
			case ControllerType::Lyrics:
			case ControllerType::Smf:
			case ControllerType::Dynamics: // never rendered: they play as their track's mapping says
				event.type = Type::SysEx;
				event.channel = 0;
				event.key = 0;
				event.value = 0;
				break;
			}
			return event;
		}

		// A registered or assignable controller as one event for the MIDI effects (process expands it as it leaves).
		graph::ProcessEvent parameterEvent(
			bool registered, uint8_t channel, uint32_t number, uint32_t value, uint32_t offset)
		{
			graph::ProcessEvent event = controllerEvent(ControllerType::Control, channel, 0, value, offset);
			event.controllerKind = registered ? graph::ProcessEvent::ControllerKind::Registered
											  : graph::ProcessEvent::ControllerKind::Assignable;
			event.parameter = number % (g_maxParameterNumber + 1);
			return event;
		}

		graph::ProcessEvent controllerEvent(const RenderController& controller, uint32_t offset)
		{
			if (controller.type == ControllerType::Registered || controller.type == ControllerType::Assignable)
			{
				graph::ProcessEvent event = parameterEvent(controller.type == ControllerType::Registered,
					controller.channel, controller.number, controller.value, offset);
				event.output = controller.output;
				return event;
			}
			graph::ProcessEvent event = controllerEvent(
				controller.type, controller.channel, static_cast<uint8_t>(controller.number), controller.value, offset);
			event.output = controller.output;
			if (controller.type == ControllerType::SysEx)
			{
				event.data = controller.data.data();
				event.size = static_cast<uint32_t>(controller.data.size());
			}
			return event;
		}

		// The event of a chase kind below the parameters, with the chased value: a control change, program or pitch
		// bend, as the kind says.
		graph::ProcessEvent chasedEvent(uint32_t kind, uint8_t number, uint32_t value, uint32_t offset) noexcept
		{
			graph::ProcessEvent event = chaseKindEvent(kind);
			event.key = number;
			event.value = value;
			event.offset = offset;
			return event;
		}
		// The chase's controller events: a registered or assignable controller is one event of its own, but the
		// recorded or imported ones are four control changes, which are grouped into one event here, of its
		// parameter's kind (chaseKind), which a chase sends as one event again (#2331). A data entry or a parameter
		// number that stands alone keeps its own kind: it isn't chased.
		std::vector<RenderController> parameterEvents(const std::vector<RenderController>& controllers)
		{
			std::vector<RenderController> result;
			result.reserve(controllers.size());
			for (size_t i = 0; i < controllers.size(); ++i)
			{
				const RenderController& msb = controllers[i];
				const bool numberMsb = msb.type == ControllerType::Control && (msb.number == 101 || msb.number == 99);
				if (numberMsb && i + 3 < controllers.size())
				{
					const RenderController& lsb = controllers[i + 1];
					const RenderController& entryMsb = controllers[i + 2];
					const RenderController& entryLsb = controllers[i + 3];
					const int lsbNumber = msb.number == 101 ? 100 : 98;
					const bool group = lsb.type == ControllerType::Control && lsb.number == lsbNumber &&
						entryMsb.type == ControllerType::Control && entryMsb.number == 6 &&
						entryLsb.type == ControllerType::Control && entryLsb.number == 38 &&
						lsb.position == msb.position && entryMsb.position == msb.position &&
						entryLsb.position == msb.position && lsb.channel == msb.channel &&
						entryMsb.channel == msb.channel && entryLsb.channel == msb.channel && lsb.part == msb.part &&
						entryMsb.part == msb.part && entryLsb.part == msb.part;
					if (group)
					{
						RenderController grouped = msb;
						grouped.type = msb.number == 101 ? ControllerType::Registered : ControllerType::Assignable;
						grouped.number = static_cast<uint16_t>(
							(midi::controllerToMidi1(msb.value) << 7U) | midi::controllerToMidi1(lsb.value));
						grouped.value =
							midi::scaleUp(static_cast<uint32_t>((midi::controllerToMidi1(entryMsb.value) << 7U) |
											  midi::controllerToMidi1(entryLsb.value)),
								14, 32);
						result.push_back(grouped);
						i += 3;
						continue;
					}
				}
				result.push_back(msb);
			}
			return result;
		}
	}

	ChaseTrack makeChaseTrack(
		const std::vector<RenderController>& controllers, const std::vector<RenderPart>& parts, MidiSequence& sequence)
	{
		// Number the distinct registered and assignable parameters the sequence has, so the sequencer's chase needs a
		// slot per parameter it has, not one per MIDI channel and number (#2331): slot i's kind is g_notes + 32 + i.
		ParameterSlots slots;
		// The parameters the sequence already has, so one on two of its chase tracks (an instrument's and a routed
		// track's) keeps its one slot and kind.
		for (size_t i = 0; i < sequence.parameters.size(); ++i)
			slots[{sequence.parameters[i].registered, sequence.parameters[i].channel, sequence.parameters[i].number}] =
				static_cast<uint32_t>(i);
		const std::vector<RenderController> grouped = parameterEvents(controllers);
		for (const RenderController& controller : grouped)
			if (controller.type == ControllerType::Registered || controller.type == ControllerType::Assignable)
			{
				const ParameterKey key{controller.type == ControllerType::Registered, controller.channel,
					static_cast<uint16_t>(controller.number % (g_maxParameterNumber + 1))};
				if (slots.count(key) == 0)
				{
					slots[key] = static_cast<uint32_t>(sequence.parameters.size());
					sequence.parameters.push_back({key.registered, key.channel, key.number});
				}
			}
		const auto kindOf = [&slots](const RenderController& controller) { return chaseKind(controller, slots); };
		ChaseTrack track;
		track.parts.resize(parts.size());
		for (size_t i = 0; i < parts.size(); ++i)
			track.parts[i].range = parts[i];
		for (const RenderController& controller : grouped)
		{
			if (kindOf(controller) < 0) // SysEx among them, or a parameter without a slot, so no data is copied
				continue;
			track.all.controllers.push_back(controller);
			if (controller.part >= 0 && static_cast<size_t>(controller.part) < parts.size())
				track.parts[static_cast<size_t>(controller.part)].index.controllers.push_back(controller);
			else if (controller.part == g_soundSlotPart)
				track.slots.controllers.push_back(controller);
		}
		index(track.all, kindOf);
		index(track.slots, kindOf);
		for (ChasePart& part : track.parts)
			index(part.index, kindOf);
		return track;
	}

	std::vector<uint32_t> channelChaseKinds(const RenderChannel& channel)
	{
		std::vector<RenderController> sent;
		const auto add = [&sent](ControllerType type, uint8_t number, uint8_t midiChannel)
		{
			RenderController controller;
			controller.type = type;
			controller.number = number;
			controller.channel = midiChannel;
			sent.push_back(controller);
		};
		// The channel's own values go out on its MIDI channel (channelAutomation).
		const uint8_t own = channel.midiChannel;
		if (channel.program)
			add(ControllerType::Program, 0, own);
		if (channel.program && channel.bank)
		{
			add(ControllerType::Control, 0, own);
			add(ControllerType::Control, 32, own);
		}
		if (channel.midiVolume)
			add(ControllerType::Control, 7, own);
		if (channel.midiPan)
			add(ControllerType::Control, 10, own);
		for (const RenderAutomationLane& lane : channel.automation)
			if (lane.target.type == AutomationTargetType::Controller)
				add(ControllerType::Control, lane.target.number, lane.target.channel);
			else if (lane.target.type == AutomationTargetType::PitchBend)
				add(ControllerType::PitchBend, 0, lane.target.channel);
		std::vector<uint32_t> kinds;
		kinds.reserve(sent.size());
		for (const RenderController& controller : sent)
			kinds.push_back(static_cast<uint32_t>(chaseKind(controller)));
		return kinds;
	}

	graph::ProcessEvent chaseKindEvent(uint32_t kind) noexcept
	{
		graph::ProcessEvent event;
		if (kind < MidiSequencer::g_notes)
		{
			event.type = graph::ProcessEvent::Type::Controller;
			event.channel = static_cast<uint8_t>(kind / 128);
			event.key = static_cast<uint8_t>(kind % 128);
			return event;
		}
		const size_t after = kind - MidiSequencer::g_notes;
		if (after < 32)
		{
			event.type = after < 16 ? graph::ProcessEvent::Type::Program : graph::ProcessEvent::Type::PitchBend;
			event.channel = static_cast<uint8_t>(after % 16);
			return event;
		}
		// A parameter slot: sendChased sends it as its four control changes, so only its kind matters here.
		event.type = graph::ProcessEvent::Type::Controller;
		event.key = 6;
		return event;
	}

	MidiEffectInstance::MidiEffectInstance(std::unique_ptr<plugin::Plugin> plugin)
		: m_plugin(std::move(plugin)), m_params(plugin::extension<plugin::Params>(*m_plugin))
	{
	}

	MidiEffectInstance::~MidiEffectInstance()
	{
		// No block processes it any more.
		deactivate();
	}

	void MidiEffectInstance::deactivate()
	{
		rt::assertNotRealtime("MidiEffectInstance::deactivate");
		if (m_started)
			m_plugin->stopProcessing();
		if (m_active)
			m_plugin->deactivate();
		m_started = false;
		m_active = false;
	}

	void MidiEffectInstance::activate(double sampleRate, uint32_t maxFrames)
	{
		deactivate();
		m_active = m_plugin->activate(sampleRate, 1, maxFrames);
	}

	plugin::ProcessStatus MidiEffectInstance::process(const plugin::Process& process) noexcept
	{
		if (m_active && !m_started)
			m_started = m_plugin->startProcessing();
		return m_started ? m_plugin->process(process) : plugin::ProcessStatus::Error;
	}

	void MidiEffectInstance::startAfresh() noexcept
	{
		if (m_started)
			(*m_plugin).reset(); // the plugin's reset, not the pointer's
	}

	MidiSequencer::MidiSequencer(std::shared_ptr<plugin::Factory> effects)
		: m_factory(effects ? std::move(effects) : builtinEffects()),
		  m_sequence(std::make_unique<const MidiSequence>()), m_input(graph::g_maxEventsPerBlock),
		  m_direct(graph::g_maxEventsPerBlock), m_playedInput(graph::g_maxEventsPerBlock),
		  m_switches(graph::g_maxEventsPerBlock),
		  m_stripChase(std::make_shared<graph::EventBuffer>(graph::g_maxEventsPerBlock)),
		  m_live(std::make_shared<LiveControls>()), m_overdubbed(graph::g_maxEventsPerBlock)
	{
		m_inputTo.fill(static_cast<uint16_t>(g_notes));
		m_liveHermode.fill(std::numeric_limits<double>::quiet_NaN());
		m_liveHermodeLast.fill(std::numeric_limits<double>::quiet_NaN());
		for (graph::EventBuffer& held : m_routedEffectHeld)
			held = graph::EventBuffer(g_notes);
	}

	namespace
	{
		constexpr size_t g_effectSysexBytes = 65536;

		// Command thread: an instance of a slot's built-in MIDI effect through the plugin API, initialized, with the
		// slot's parameter values and chords.
		std::shared_ptr<MidiEffectInstance> makeEffect(
			plugin::Factory& factory, const midi::EffectSlot& slot, plugin::Host& host)
		{
			const std::vector<double>& parameters = slot.parameters;
			std::unique_ptr<plugin::Plugin> effect = factory.create("builtin:" + slot.effect, host);
			if (!effect || !effect->init())
				return nullptr;
			if (auto* chords = plugin::extension<processors::KeyChords>(*effect); chords != nullptr)
				chords->setKeyChords(slot.chords);
			plugin::EventList values(parameters.size(), 0, 0);
			plugin::EventList ignored;
			for (size_t parameter = 0; parameter < parameters.size(); ++parameter)
			{
				plugin::Event value;
				value.type = plugin::EventType::ParamValue;
				value.param = static_cast<uint32_t>(parameter);
				value.value = parameters[parameter];
				values.push(value);
			}
			auto instance = std::make_shared<MidiEffectInstance>(std::move(effect));
			if (instance->params() != nullptr)
				instance->params()->flushParams(values, ignored);
			return instance;
		}
	}

	void MidiSequencer::setSequence(std::unique_ptr<MidiSequence> sequence, rt::BlockGenerations blocks)
	{
		// Notes of no length don't play, so they don't take the place of an earlier note of their pitch either.
		indexByKind(
			sequence->notes,
			[](const RenderNote& note)
			{
				return note.end > note.start ? static_cast<int>((note.output * g_notes) +
												   (size_t{note.channel % 16U} * 128) + (note.pitch % 128))
											 : -1;
			},
			sequence->noteOrder, sequence->noteLanes);
		indexExpressions(*sequence);

		// The chase's scratch holds the kinds the chase tracks use, its parameter slots included: sized by the
		// sequence, not a fixed table in the sequencer.
		size_t kinds = 0;
		const auto include = [&kinds](const ChaseIndex& index)
		{
			for (const ChaseLane& lane : index.lanes)
				kinds = std::max(kinds, static_cast<size_t>(lane.kind) + 1);
		};
		for (const ChaseTrack& track : sequence->chase)
		{
			include(track.all);
			for (const ChasePart& part : track.parts)
				include(part.index);
			include(track.slots);
			for (const uint32_t kind : track.channelKinds)
				kinds = std::max(kinds, static_cast<size_t>(kind) + 1);
		}
		sequence->chaseScratch = ChaseScratch();
		sequence->chaseScratch.chased.resize(kinds);
		sequence->chaseScratch.order.resize(kinds);
		sequence->chaseScratch.resent.resize(kinds);
		sequence->chaseScratch.expressed.resize(sequence->expressionLanes.size());

		// An effect that stops playing loses its state: one that plays again starts afresh, and so does one that
		// moves above or below the divider or to another output, or a send whose events come from elsewhere (the
		// inserts', the track's own or the sequencer's without the modifiers), whose notes end where they sounded.
		// So does one after an effect in its chain that is new or gone: an insert after any such insert, a send
		// without Pre after any such insert, one with Pre after such an insert above the divider (#1157).
		const midi::Modifiers& modifiers = sequence->modifiers;
		const bool modified = !modifiers.bypass && !(modifiers == midi::Modifiers());
		// 0: the inserts', 1: the track's own, 2: the sequencer's without the modifiers.
		const auto sendSource = static_cast<uint8_t>(int{sequence->sends.pre} + int{sequence->sends.pre && modified});
		bool insertsNew = false; // an insert so far is new or gone
		bool inputNew = false;   // an insert above the divider so far is new or gone, or was there
		for (size_t index = 0; index < m_slots.size(); ++index)
		{
			const bool sends = index >= midi::g_effectSlots;
			const midi::EffectRack& rack = sends ? sequence->sends : sequence->inserts;
			const size_t number = index % midi::g_effectSlots;
			const midi::EffectSlot& slot = rack.slots[number];
			SlotEffect& kept = m_slots[index];
			const processors::BuiltinInfo* info = processors::findMidiEffect(slot.effect);
			sequence->slotEffects[index] = info;
			const bool before = (sends && sequence->sends.pre) ? inputNew : insertsNew;
			const bool wasInput = kept.effect && kept.input;
			if (rack.bypass || !slot.on || info == nullptr)
			{
				insertsNew = insertsNew || (!sends && kept.effect);
				inputNew = inputNew || wasInput;
				kept = SlotEffect();
				continue;
			}
			const uint64_t output = sends ? sequence->sendOutputs[number] : 0;
			const std::string port = sends ? slot.port : std::string();
			const bool input = !sends && number < rack.divider;
			const uint8_t source = sends ? sendSource : 0;
			if (!kept.effect || kept.id != slot.effect || kept.output != output || kept.port != port ||
				kept.input != input || kept.source != source || !(kept.chords == slot.chords) || before)
			{
				// The slot's values, not on the audio thread yet. Later the lanes of its automation carry them, which
				// they send again only when they change (#992); the audio thread gives it the last ones they sent.
				kept.effect = makeEffect(*m_factory, slot, m_host);
				if (!kept.effect)
				{
					kept = SlotEffect();
					continue;
				}
				kept.id = slot.effect;
				kept.serial = ++m_effectSerial;
				kept.output = output;
				kept.port = port;
				kept.input = input;
				kept.source = source;
				kept.chords = slot.chords;
				if (m_sampleRate > 0.0)
					kept.effect->activate(m_sampleRate, m_maxFrames);
				insertsNew = insertsNew || !sends;
				inputNew = inputNew || input || wasInput;
			}
			sequence->effects.push_back({kept.effect, info, kept.serial, number, output != 0 || !port.empty(), sends});
			sequence->insertCount += sends ? 0 : 1;
			sequence->inputCount += input ? 1 : 0;
		}
		if (!sequence->effects.empty() && m_own.capacity() == 0)
		{
			m_own = graph::EventBuffer(graph::g_maxEventsPerBlock);
			m_chainA = graph::EventBuffer(graph::g_maxEventsPerBlock);
			m_chainB = graph::EventBuffer(graph::g_maxEventsPerBlock);
			m_effectEvents = graph::EventBuffer(graph::g_maxEventsPerBlock);
			m_effectIn = graph::EventBuffer(graph::g_maxEventsPerBlock);
			// No places kept for ends: the effects give note-offs room themselves, as the graph's buffers do.
			m_pluginIn = plugin::EventList(graph::g_maxEventsPerBlock, g_effectSysexBytes, 0);
			for (plugin::EventList& out : m_pluginOut)
				out = plugin::EventList(graph::g_maxEventsPerBlock, g_effectSysexBytes, 0);
			m_pluginTransport.resize(plugins::g_maxTransportSegments);
			m_automatedIn = plugin::EventList(g_automated, 0, 0);
		}
		// The buffers stay once they are there: the audio thread may use them as long as it has a sequence that
		// says so. A MidiSendTap reads them for every send with an output, also one that doesn't play.
		const bool elsewhere = std::any_of(sequence->sendOutputs.begin(), sequence->sendOutputs.end(),
								   [](uint64_t output) { return output != 0; }) ||
			std::any_of(sequence->sends.slots.begin(), sequence->sends.slots.end(),
				[](const midi::EffectSlot& slot) { return !slot.port.empty(); });
		if (elsewhere && m_sendOut[0].capacity() == 0)
			for (graph::EventBuffer& buffer : m_sendOut)
				buffer = graph::EventBuffer(graph::g_maxEventsPerBlock);
		sequence->sendBuffers = m_sendOut[0].capacity() != 0;
		sequence->assignsExpression = std::any_of(sequence->expressionInputs.begin(), sequence->expressionInputs.end(),
			[](const ExpressionInput& input) { return input.message.has_value(); });
		if ((sequence->assignsExpression || sequence->expressesMidi) && m_assigned.capacity() == 0)
			m_assigned = graph::EventBuffer(graph::g_maxEventsPerBlock);

		// Sends before modifiers that change notes play what a sequencer without them plays (p. 1106).
		const bool preSends = sequence->sends.pre && sequence->insertCount < sequence->effects.size() && modified;
		if (!preSends)
		{
			m_pre = nullptr;
		}
		else
		{
			if (!m_pre)
			{
				m_pre = std::make_shared<MidiSequencer>(m_factory);
				m_pre->m_expandsParameters = false; // the sends before the modifiers see them as events too
				m_pre->m_takesQueued = false;       // its track fills its input
				m_pre->setChase(m_chaseSetting);
				// Its sequences' slotsSerial is this one's, so that it keeps the sound slot it takes (takeSlot).
				m_pre->m_mapId = m_mapId;
				m_pre->m_mapSlots = m_mapSlots;
				m_pre->m_slotsSerial = m_slotsSerial;
				if (m_sampleRate > 0.0)
					m_pre->prepareFor(m_sampleRate, m_maxFrames);
			}
			if (m_preOut.capacity() == 0)
				m_preOut = graph::EventBuffer(graph::g_maxEventsPerBlock);
			auto unmodified = std::make_unique<MidiSequence>();
			unmodified->generation = sequence->generation;
			unmodified->notes = sequence->preNotes;
			unmodified->expressions = sequence->preExpressions;
			unmodified->controllers = sequence->preCompiled ? sequence->preControllers : sequence->controllers;
			unmodified->chase = sequence->chase;
			unmodified->parameters = sequence->parameters;
			// The input on the track's MIDI channel, through the drum map's input mapping or Live Input and the
			// articulation map's remote triggers, as the parts' notes in preNotes go through both maps.
			unmodified->inputChannel = sequence->inputChannel;
			unmodified->liveInput = sequence->liveInput;
			unmodified->drumInput = sequence->drumInput;
			unmodified->articulations = sequence->articulations;
			unmodified->thruFilter = sequence->thruFilter;
			unmodified->thruOff = sequence->thruOff;
			m_pre->setSequence(std::move(unmodified), blocks);
			sequence->pre = m_pre;
		}
		if (!sequence->feed)
		{
			m_feeder = nullptr;
		}
		else
		{
			if (!m_feeder)
			{
				m_feeder = std::make_shared<MidiSequencer>(m_factory);
				m_feeder->m_expandsParameters = false; // this one does as it ends
				m_feeder->m_feeds = true;
				m_feeder->m_takesQueued = false; // the layer's sequencer fills its input
				m_feeder->setChase(m_chaseSetting);
				// It gets the source's map with every sequence, so its slotsSerial stays the one of the source's
				// sequencer, whose sound slot it takes (takeSlot).
				if (const MidiSequencer* const source = sequence->layerSource.get(); source != nullptr)
				{
					m_feeder->m_mapId = source->m_mapId;
					m_feeder->m_mapSlots = source->m_mapSlots;
					m_feeder->m_slotsSerial = source->m_slotsSerial;
				}
				if (m_sampleRate > 0.0)
					m_feeder->prepareFor(m_sampleRate, m_maxFrames);
			}
			if (m_feedOut.capacity() == 0)
			{
				m_feedOut = graph::EventBuffer(graph::g_maxEventsPerBlock);
				m_feedEvents = graph::EventBuffer(graph::g_maxEventsPerBlock);
			}
			m_feeder->setSequence(std::move(sequence->feed), blocks);
			sequence->feeder = m_feeder;
		}
		// Only what plays from the input counts: a slot renamed or recolored in the setup stays selected.
		const auto plays = [](const SoundSlot& slot)
		{
			return std::tie(slot.trigger, slot.outputs, slot.channel, slot.transpose, slot.velocity, slot.addOn,
				slot.minPitch, slot.maxPitch, slot.minVelocity, slot.maxVelocity);
		};
		const std::vector<SoundSlot>& slots = sequence->articulations.slots;
		if (sequence->articulations.id != m_mapId ||
			!std::equal(slots.begin(), slots.end(), m_mapSlots.begin(), m_mapSlots.end(),
				[&plays](const SoundSlot& a, const SoundSlot& b) { return plays(a) == plays(b); }))
		{
			m_mapId = sequence->articulations.id;
			m_mapSlots = sequence->articulations.slots;
			++m_slotsSerial;
		}
		sequence->slotsSerial = m_slotsSerial;
		sequence->serial = ++m_sequenceSerial;
		m_sequence.publish(std::move(sequence), blocks);
	}

	void MidiSequencer::prepare(double sampleRate, uint32_t maxFrames)
	{
		m_sampleRate = sampleRate;
		m_maxFrames = maxFrames;
		for (const SlotEffect& slot : m_slots)
			if (slot.effect)
				slot.effect->activate(sampleRate, maxFrames);
		if (m_pre)
			m_pre->prepareFor(sampleRate, maxFrames);
		if (m_feeder)
			m_feeder->prepareFor(sampleRate, maxFrames);
	}

	void MidiSequencer::setChase(const MidiChase& chase) noexcept
	{
		m_chaseSetting = chase;
		if (m_pre)
			m_pre->setChase(chase);
		if (m_feeder)
			m_feeder->setChase(chase);
		const auto flag = [](bool on, uint8_t value) { return on ? value : uint8_t{0}; };
		m_chase.store(
			static_cast<uint8_t>(flag(chase.notes, g_chaseNotes) | flag(chase.controllers, g_chaseControllers) |
				flag(chase.programs, g_chasePrograms) | flag(chase.pitchBend, g_chasePitchBend) |
				flag(chase.beyondParts, g_chaseBeyondParts) | flag(chase.neverReset, g_neverReset)),
			std::memory_order_relaxed);
	}

	bool MidiSequencer::keepsControls() const noexcept
	{
		return (m_chase.load(std::memory_order_relaxed) & g_neverReset) != 0;
	}

	bool MidiSequencer::chasesKindOf(const graph::ProcessEvent& event) const noexcept
	{
		const uint8_t chase = m_chase.load(std::memory_order_relaxed);
		switch (event.type)
		{
		case graph::ProcessEvent::Type::Controller:
			return (chase & g_chaseControllers) != 0;
		case graph::ProcessEvent::Type::Program:
			return (chase & g_chasePrograms) != 0;
		case graph::ProcessEvent::Type::PitchBend:
			return (chase & g_chasePitchBend) != 0;
		case graph::ProcessEvent::Type::NoteOn:
		case graph::ProcessEvent::Type::NoteOff:
		case graph::ProcessEvent::Type::PolyPressure:
		case graph::ProcessEvent::Type::ChannelPressure:
		case graph::ProcessEvent::Type::SysEx:
		case graph::ProcessEvent::Type::Parameter:
		case graph::ProcessEvent::Type::NoteExpression:
			return false;
		}
		return false;
	}

	void MidiSequencer::reset() noexcept
	{
		resetState(m_sequence.held());
	}

	void MidiSequencer::resetState(const MidiSequence& sequence) noexcept
	{
		m_soundingCount = 0;
		m_routedLive.fill(false);
		m_inputHeld.fill(false);
		m_inputEnds.fill(false);
		m_inputEnding = false;
		m_liveHermode.fill(std::numeric_limits<double>::quiet_NaN());
		m_liveHermodeOwn.fill(0.0);
		m_liveHermodeLast.fill(std::numeric_limits<double>::quiet_NaN());
		m_liveTuningDirty.fill(false);
		m_liveTuningDirtyCount = 0;
		m_liveHermodePrevious.fill(0.0);
		m_inputDown.fill(false);
		m_inputKeys.fill(0);
		m_inputTo.fill(static_cast<uint16_t>(g_notes));
		m_inputOutput.fill(0);
		m_inputPlayed.fill(false);
		m_thruDown.fill(false);
		m_thruPedals.fill(false);
		m_thruHolds = false;
		m_live->clear();
		m_layerPlayed = {};
		m_layerDirect = {};
		m_layerFed = {};
		m_fedPedals = {};
		m_layerPedals = {};
		m_injectedMpe.reset();
		for (auto& held : m_assignedHeld)
			held.reset();
		m_inputGo = false;
		m_chaseNotes = false;
		sequence.chaseScratch.sent = sequence.chaseScratch.count;
		m_chasePending = false;
		m_resetChase = true;
		m_insertsHeld.fill(false);
		for (auto& held : m_sendHeld)
			held.fill(false);
		for (graph::EventBuffer& held : m_routedEffectHeld)
			held.clear();
		for (const RunningEffect& effect : sequence.effects)
			effect.effect->startAfresh();
		if (sequence.pre)
			(*sequence.pre).reset();
		if (sequence.feeder)
			(*sequence.feeder).reset();
	}

	namespace
	{
		// Plays the registered and assignable controllers among the events as their four control changes, which is
		// all that the instruments and outputs know (midi::parameterControls).
		void expandParameters(graph::EventBuffer& events) noexcept
		{
			events.expand(
				[](const graph::ProcessEvent& event, std::array<graph::ProcessEvent, 4>& made) noexcept -> size_t
				{
					if (!graph::isParameterController(event))
						return 0;
					const bool registered = event.controllerKind == graph::ProcessEvent::ControllerKind::Registered;
					size_t count = 0;
					for (const auto& [control, byte] :
						midi::parameterControls(registered, static_cast<uint16_t>(event.parameter), event.value))
					{
						graph::ProcessEvent& each = made[count++];
						each = event;
						each.controllerKind = graph::ProcessEvent::ControllerKind::Control;
						each.parameter = 0;
						each.key = control;
						each.value = midi::controllerFromMidi1(byte);
					}
					return count;
				});
		}
	}

	bool MidiSequencer::queueInjected(
		const graph::ProcessEvent& event, uint64_t mpe, bool direct, int64_t position) noexcept
	{
		QueuedInput item;
		item.event = event;
		item.event.injected = true;
		item.value = mpe;
		item.position = position;
		if (direct)
			item.kind = QueuedInput::Kind::Direct;
		else if (mpe != 0)
			item.kind = QueuedInput::Kind::Mpe;
		else
			item.kind = QueuedInput::Kind::Injected;
		return m_queued.tryPush(item);
	}

	void MidiSequencer::queueThru(bool on, uint64_t port, int64_t position) noexcept
	{
		QueuedInput item;
		item.kind = QueuedInput::Kind::Thru;
		item.value = port;
		item.position = position;
		item.on = on;
		m_queued.tryPush(item);
	}

	void MidiSequencer::queueThruEvent(const graph::ProcessEvent& event, int64_t position) noexcept
	{
		QueuedInput item;
		item.kind = QueuedInput::Kind::ThruEvent;
		item.event = event;
		item.position = position;
		m_queued.tryPush(item);
	}

	void MidiSequencer::queuePadsBegin(int64_t position) noexcept
	{
		QueuedInput item;
		item.kind = QueuedInput::Kind::PadsBegin;
		item.position = position;
		m_queued.tryPush(item);
	}

	void MidiSequencer::queuePadEvent(const graph::ProcessEvent& event, int64_t position) noexcept
	{
		QueuedInput item;
		item.kind = QueuedInput::Kind::PadEvent;
		item.event = event;
		item.position = position;
		m_queued.tryPush(item);
	}

	void MidiSequencer::discardQueued() noexcept
	{
		QueuedInput item;
		while (m_queued.tryPop(item))
		{
		}
	}

	bool MidiSequencer::applyQueued(const QueuedInput& item, bool sameBlock, bool startSource, bool& touched) noexcept
	{
		using Type = graph::ProcessEvent::Type;
		constexpr std::array<uint8_t, 3> pedals = {64, 66, 69};
		touched = false;
		switch (item.kind)
		{
		case QueuedInput::Kind::Injected:
			if (m_input.size() >= m_input.capacity())
				return false;
			if (startSource)
				m_input.nextSource();
			m_input.add(item.event);
			touched = true;
			return true;
		case QueuedInput::Kind::Direct:
			if (m_direct.size() >= m_direct.capacity())
				return false;
			m_direct.add(item.event);
			return true;
		case QueuedInput::Kind::Mpe:
			if (m_input.size() + m_injectedMpe.maxEvents(item.event) > m_input.capacity())
				return false;
			if (startSource)
				m_input.nextSource();
			injectMpe(item.value, item.event);
			touched = true;
			return true;
		case QueuedInput::Kind::Thru:
			if (m_thruHolds && (!item.on || item.value != m_thruPort))
			{
				releaseThru(sameBlock);
				touched = true;
			}
			m_thruPort = item.value;
			return true;
		case QueuedInput::Kind::ThruEvent:
			if (startSource)
				m_input.nextSource();
			if (graph::endsNotes(item.event))
				m_input.addEnd(item.event);
			else
				m_input.add(item.event);
			if (item.event.type == Type::NoteOn || item.event.type == Type::NoteOff)
				m_thruDown[((item.event.channel % 16) * 128) + (item.event.key % 128)] =
					item.event.type == Type::NoteOn;
			else if (item.event.type == Type::Controller && graph::holdsNotes(item.event.key))
				m_thruPedals[(size_t{item.event.channel % 16U} * 3) +
					static_cast<size_t>(std::find(pedals.begin(), pedals.end(), item.event.key) - pedals.begin())] =
					!graph::endsNotes(item.event);
			m_thruHolds = true;
			touched = true;
			return true;
		case QueuedInput::Kind::PadsBegin:
			return true;
		case QueuedInput::Kind::PadEvent:
			if (startSource)
				m_input.nextSource();
			m_input.add(item.event);
			touched = true;
			return true;
		}
		return true;
	}

	void MidiSequencer::takeQueued(const MidiSequence& sequence, const graph::ProcessContext& context) noexcept
	{
		m_input.clear();
		m_direct.clear();
		m_overdubbed.clear();
		bool touched = false;
		int64_t touchedAt = 0;
		bool earlier = false;       // an earlier device block put events in the input
		bool pendingSource = false; // a source of this device block starts with its next event
		int64_t pendingAt = 0;
		for (;;)
		{
			const QueuedInput* queued = m_queued.peek();
			if (queued == nullptr)
				break;
			QueuedInput item = *queued;
			if (pendingSource && item.position != pendingAt)
				pendingSource = false; // the block ended before the source put anything in the input
			const bool currentBlock = item.position == context.transport.position;
			const bool sameBlock = touched && item.position == touchedAt;
			const bool event = item.kind == QueuedInput::Kind::Injected || item.kind == QueuedInput::Kind::Mpe ||
				item.kind == QueuedInput::Kind::ThruEvent || item.kind == QueuedInput::Kind::PadEvent;
			const bool startSource = event && pendingSource && item.position == pendingAt;
			if (!currentBlock || context.frames == 0)
				item.event.offset = 0;
			else if (item.event.offset >= context.frames)
				item.event.offset = context.frames - 1;
			bool itemTouched = false;
			if (!applyQueued(item, sameBlock, startSource, itemTouched))
				break;
			QueuedInput done;
			m_queued.tryPop(done);
			if (startSource && itemTouched)
				pendingSource = false;
			if (itemTouched)
			{
				touched = true;
				touchedAt = item.position;
				earlier = earlier || !currentBlock;
			}
			if (currentBlock && !earlier && sameBlock &&
				((item.kind == QueuedInput::Kind::Thru && item.on) || item.kind == QueuedInput::Kind::PadsBegin))
			{
				pendingSource = true;
				pendingAt = item.position;
			}
		}
		if (sequence.inputTransformer)
			sequence.inputTransformer->process(
				m_input, sequence.inputTransformerRules, sequence.inputTransformerCounters);
	}

	bool MidiSequencer::playsThru(const MidiSequence& sequence, const graph::ProcessEvent& event) const noexcept
	{
		// ponytail: the MIDI inserts above the divider don't pass injected on, so what they play for an injected note
		// is filtered too; a flag of plugin::Event as drumSound has would keep it.
		if (event.injected || event.drumSound || (!sequence.thruOff && sequence.thruFilter.passes(event)))
			return true;
		if (event.type == graph::ProcessEvent::Type::NoteOff)
			return m_inputDown[((event.channel % 16) * 128) + (event.key % 128)];
		const int control = graph::endsNotes(event) ? controlIndex(event) : -1;
		return control >= 0 && m_live->held().at(static_cast<size_t>(control)) != 0;
	}

	void MidiSequencer::process(const graph::ProcessContext& context) noexcept
	{
		processEvents(context);
		expandParameters(*m_stripChase);
		if (!m_expandsParameters)
			return;
		expandParameters(context.eventsOut);
		for (graph::EventBuffer& buffer : m_sendOut)
			expandParameters(buffer);
	}

	void MidiSequencer::processEvents(const graph::ProcessContext& context) noexcept
	{
		// The sequence stays in use until the next block, so SysEx data lives as long as the events pointing at it.
		const MidiSequence& sequence = m_sequence.acquire(context.transport.generation);
		if (m_resetRequested.exchange(false, std::memory_order_acquire))
			resetState(sequence);
		if (m_takesQueued)
			takeQueued(sequence, context);
		const bool sequenceChanged = sequence.serial != m_serial;
		// The parameter events of the effects' automation go to the effects, not on.
		if (!sequence.effects.empty())
			m_effectEvents.clear();
		if (sequence.feeder)
			m_feedEvents.clear();
		constexpr uint32_t feedEvents = midi::g_effectEvents + (uint32_t{midi::g_feedSlots} * 256);
		for (const graph::ProcessEvent& event : context.eventsIn)
		{
			if (event.type == graph::ProcessEvent::Type::Parameter && event.parameter >= feedEvents &&
				event.parameter < feedEvents + (midi::g_effectSlots * 256))
			{
				graph::ProcessEvent parameter = event;
				parameter.parameter -= uint32_t{midi::g_feedSlots} * 256;
				if (sequence.feeder)
					m_feedEvents.add(parameter);
				continue;
			}
			const bool effects = event.type == graph::ProcessEvent::Type::Parameter &&
				event.parameter >= midi::g_effectEvents && event.parameter < midi::g_effectEvents + (8 * 256);
			if (!effects)
				context.eventsOut.add(event);
			else if (!sequence.effects.empty())
				m_effectEvents.add(event);
		}
		m_playedInput.clear();
		m_switches.clear();
		takeLayerInput(sequence);
		context.eventsOut.nextSource();
		context.eventsOut.merge(m_direct);
		context.eventsOut.nextSource();
		if (sequence.sendBuffers)
			for (graph::EventBuffer& buffer : m_sendOut)
				buffer.clear();
		if (sequenceChanged)
			takeEffects(sequence, context.eventsOut);
		remember(sequence, context.eventsIn);
		assignExpression(sequence, context.transport);
		if (sequence.effects.empty())
		{
			playOwn(sequence, context, context.eventsOut, sequenceChanged);
			takeFeed(sequence, context, context.eventsOut);
			holdRoutedNotes(context.eventsOut, m_routedEffectHeld[0]);
			return;
		}
		if (sequence.inputCount > 0)
			runInputEffects(sequence, context);
		// The sends before the modifiers get what the track plays without them: its input, which that sequencer plays
		// through the drum map's input mapping or Live Input and the remote triggers, from the sound slot this one's
		// triggers selected before it played.
		if (sequence.pre)
		{
			if (!sequence.pre->m_tookSlot)
				sequence.pre->takeSlot(*this);
			graph::EventBuffer& input = sequence.pre->input();
			input.clear();
			for (const graph::ProcessEvent& event : m_input)
				if (!sequence.expressionBypass || event.type != graph::ProcessEvent::Type::NoteExpression)
					input.add(event);
			m_preOut.clear();
			sequence.pre->process({nullptr, 0, context.frames, m_none, m_preOut, context.transport});
		}
		m_own.clear();
		playOwn(sequence, context, m_own, sequenceChanged);
		takeFeed(sequence, context, m_own);
		runEffects(sequence, context, context.eventsOut);
	}

	namespace
	{
		// The latch buffer is reset at the end of each lap of a recorded cycle (p. 1308), also between a punch out and
		// the next punch in.
		bool resetsLatch(const graph::TransportSegment& segment) noexcept
		{
			return segment.lap && (segment.recording || segment.punchedOut);
		}
	}

	void MidiSequencer::assignExpression(const MidiSequence& sequence, const graph::TransportBlock& transport) noexcept
	{
		using Type = graph::ProcessEvent::Type;
		m_overdubbed.clear();
		m_playsLatched = sequence.overdubs && sequence.latches && !sequence.expressionBypass;
		const bool reset = m_resetLatch.exchange(false, std::memory_order_acquire);
		if (reset || !sequence.latches)
			m_latched.fill(std::nullopt);
		const auto addReset = [this](uint32_t offset)
		{
			graph::ProcessEvent event;
			event.type = Type::NoteExpression;
			event.offset = offset;
			event.parameter = g_latchReset;
			m_overdubbed.add(event);
		};
		if (reset && sequence.latches)
			addReset(0);
		for (size_t s = 0; sequence.latches && s < transport.segmentCount; ++s)
			if (resetsLatch(transport.segments[s])) // before the input that comes at it
				addReset(transport.segments[s].offset);
		if (!sequence.assignsExpression && !sequence.expressesMidi)
		{
			m_assignedHeld.fill({}); // not followed meanwhile
			return;
		}
		m_assigned.clear();
		bool assigned = false;
		for (const graph::ProcessEvent& event : m_input)
		{
			std::bitset<128>& held = m_assignedHeld.at(event.channel % 16U);
			if (event.type == Type::NoteOn || event.type == Type::NoteOff)
				held.set(event.key % 128U, event.type == Type::NoteOn);
			// The message as the setup names it (midi::MpeSetup's messages), or none.
			int message = -1;
			if (event.type == Type::Controller)
				message = event.key % 128;
			else if (event.type == Type::PitchBend)
				message = midi::MpeSetup::g_pitchBend;
			else if (event.type == Type::ChannelPressure)
				message = midi::MpeSetup::g_aftertouch;
			else if (event.type == Type::PolyPressure)
				message = ExpressionInput::g_polyPressure;
			bool consumed = false;
			const auto express = [&](size_t type, const ExpressionInput& input)
			{
				consumed = true;
				graph::ProcessEvent expression = event;
				expression.type = Type::NoteExpression;
				expression.parameter = plugin::expressionId(static_cast<plugin::NoteExpression>(type));
				expression.parameterValue = input.min +
					((input.max - input.min) *
						(event.value / static_cast<double>(std::numeric_limits<uint32_t>::max())));
				for (size_t key = 0; key < held.size(); ++key)
					if (held.test(key) && (event.type != Type::PolyPressure || key == event.key % 128U))
					{
						expression.key = static_cast<uint8_t>(key);
						m_assigned.add(expression);
					}
				if (sequence.overdubs || sequence.latches)
				{
					expression.key =
						event.type == Type::PolyPressure ? static_cast<uint8_t>(event.key % 128U) : g_anyKey;
					m_overdubbed.add(expression);
				}
				if (sequence.latches && event.type != Type::PolyPressure)
					m_latched.at(type) = expression;
			};
			for (size_t type = 0; message >= 0 && type < sequence.expressionInputs.size(); ++type)
				if (const ExpressionInput& input = sequence.expressionInputs.at(type);
					input.message == static_cast<uint8_t>(message))
					express(type, input);
			// Record MIDI as Note Exp.: as the message's own kind. With no note to take it, it stays a message, so that
			// nothing is lost.
			if (message >= 0 && !consumed && sequence.expressesMidi &&
				midi::isExpressive(static_cast<uint8_t>(message)) &&
				(sequence.overdubs || (event.type == Type::PolyPressure ? held.test(event.key % 128U) : held.any())))
			{
				const auto type = static_cast<size_t>(midi::expressionOf(static_cast<uint8_t>(message)));
				express(type, sequence.expressionInputs.at(type));
			}
			// A full block drops expression rather than what ends notes, which held has already let go of.
			if (!consumed && graph::endsNotes(event))
				m_assigned.addEnd(event);
			else if (!consumed)
				m_assigned.add(event);
			assigned = assigned || consumed;
		}
		if (!assigned)
			return;
		m_input.clear();
		m_input.merge(m_assigned);
	}

	void MidiSequencer::runInputEffects(const MidiSequence& sequence, const graph::ProcessContext& context) noexcept
	{
		// They play the input as it comes, which the track then records and plays.
		const graph::EventBuffer* played = &m_input;
		bool changes = false; // one started to fail or processes again
		for (size_t i = 0; i < sequence.inputCount; ++i)
		{
			graph::EventBuffer& to = played == &m_chainA ? m_chainB : m_chainA;
			if (changes)
				sequence.effects[i].effect->startAfresh();
			changes = runEffect(sequence.effects[i], *played, to, context.frames, context.transport) || changes;
			played = &to;
		}
		// The notes they played end where the track records and plays, ahead of the parts' notes, which never
		// passed them, and the inserts below the divider get the note-offs.
		m_input.clear();
		if (changes || m_inputGo)
			endHeld(m_inputPlayed, m_input, false);
		m_inputGo = false;
		m_input.merge(*played);
		holdNotes(m_input, m_inputPlayed);
	}

	bool MidiSequencer::runEffect(const RunningEffect& running, const graph::EventBuffer& in, graph::EventBuffer& to,
		uint32_t frames, const graph::TransportBlock& transport) noexcept
	{
		const uint32_t first =
			midi::g_effectEvents + (static_cast<uint32_t>((running.send ? 4 : 0) + running.slot) * 256);
		const graph::EventBuffer* input = &in;
		for (const graph::ProcessEvent& event : m_effectEvents)
		{
			if (event.parameter < first || event.parameter >= first + 256)
				continue;
			if (input != &m_effectIn)
			{
				m_effectIn.clear();
				for (const graph::ProcessEvent& each : in)
					m_effectIn.add(each);
				m_effectIn.nextSource();
				input = &m_effectIn;
			}
			graph::ProcessEvent parameter = event;
			parameter.parameter -= first;
			m_effectIn.add(parameter);
		}
		to.clear();
		m_pluginIn.clear();
		for (const graph::ProcessEvent& event : *input)
			plugins::convertEffectEvent(event, frames, m_pluginIn);
		const size_t slot = ((running.send ? midi::g_effectSlots : 0) + running.slot) % m_pluginOut.size();
		plugin::EventList& out = m_pluginOut[slot];
		out.clear();
		if (frames == 0)
			return false;
		m_host.setTempoMap(transport.tempoMap);
		const plugin::Process process{frames, -1, plugin::ProcessMode::Realtime, nullptr, 0, nullptr, 0, m_pluginIn,
			out, m_pluginTransport.data(), plugins::convertTransport(transport, m_sampleRate, m_pluginTransport)};
		const bool failed = m_failing[slot] == running.serial;
		if (failed)
			running.effect->startAfresh();
		const plugin::ProcessStatus status = running.effect->process(process);
		const std::string_view id = running.info != nullptr ? std::string_view(running.info->id) : std::string_view();
		const std::string_view section = running.send ? "send" : "insert";
		// Logged once while it lasts, so that a steady overload doesn't fill the logger's queue.
		const size_t dropped = m_pluginIn.dropped() + out.dropped();
		if (dropped > 0 && m_dropping[slot] != running.serial)
			logging::warning("The MIDI effect {} in MIDI {} {} dropped events that didn't fit its event lists: {} in a "
							 "block; its drops aren't logged again until a block drops none",
				id, section, running.slot + 1, dropped);
		m_dropping[slot] = dropped > 0 ? running.serial : 0;
		if (status == plugin::ProcessStatus::Error)
		{
			const bool starts = m_failing[slot] != running.serial;
			if (starts)
				logging::warning("The MIDI effect {} in MIDI {} {} failed a block: {} until it processes again", id,
					section, running.slot + 1, running.send ? "it plays nothing" : "its events pass it as they come");
			m_failing[slot] = running.serial;
			if (!running.send)
				for (const graph::ProcessEvent& event : in)
					to.add(event);
			return starts;
		}
		m_failing[slot] = 0;
		graph::ProcessEvent played;
		for (const plugin::Event& event : out)
			if (plugins::toGraphEffectEvent(event, out, played))
				to.add(played);
		return failed;
	}

	void MidiSequencer::takeEffects(const MidiSequence& sequence, graph::EventBuffer& out) noexcept
	{
		m_serial = sequence.serial;
		std::array<uint64_t, midi::g_effectSlots> inserts{};
		size_t insertCount = 0;
		std::array<uint64_t, midi::g_effectSlots> sends{};
		std::array<bool, midi::g_effectSlots> elsewhere{};
		for (const RunningEffect& running : sequence.effects)
		{
			if (running.send)
			{
				sends[running.slot % sends.size()] = running.serial;
				elsewhere[running.slot % sends.size()] = running.elsewhere;
			}
			else if (insertCount < inserts.size())
			{
				inserts[insertCount++] = running.serial;
			}
			// A new instance plays the values the automation sent its slot last, which it doesn't send again.
			const size_t slot = ((running.send ? midi::g_effectSlots : 0) + running.slot) % m_automated.size();
			plugin::Params* const params = running.effect->params();
			if (running.serial > m_newest && m_automatedEffect[slot] == running.info && params != nullptr)
			{
				m_automatedIn.clear();
				for (size_t id = 0; id < g_automated; ++id)
				{
					if (std::isnan(m_automated[slot][id]))
						continue;
					plugin::Event value;
					value.type = plugin::EventType::ParamValue;
					value.param = static_cast<uint32_t>(id);
					value.value = m_automated[slot][id];
					m_automatedIn.push(value);
				}
				m_automatedOut.clear();
				params->flushParams(m_automatedIn, m_automatedOut);
			}
		}
		for (const RunningEffect& running : sequence.effects)
			m_newest = std::max(m_newest, running.serial);
		// Without effects, the track's own events went to the output: they were the inserts' output.
		if (!m_effects)
		{
			for (uint16_t index = 0; index < g_notes; ++index)
				m_insertsHeld[index] = sounds(index) || m_inputHeld[index];
			for (size_t key = 0; key < g_notes; ++key)
				if (m_layerFed.to[key] != g_notes && !m_fedEnded[key])
					m_insertsHeld[m_layerFed.to[key]] = true;
		}
		const bool insertsGo = insertCount != m_insertCount ||
			!std::equal(inserts.begin(), inserts.begin() + static_cast<std::ptrdiff_t>(insertCount), m_inserts.begin());
		if (insertsGo)
			endRoutedNotes(m_routedEffectHeld[0], out);
		std::array<bool, midi::g_effectSlots> sendsGo{};
		for (size_t slot = 0; slot < sends.size(); ++slot)
			sendsGo[slot] = m_sends[slot] != 0 && m_sends[slot] != sends[slot];
		// The notes stay where they are in m_sounding, m_inputHeld and m_layerFed: their note-offs follow as usual.
		for (uint16_t index = 0; index < g_notes; ++index)
		{
			bool goes = insertsGo && m_insertsHeld[index];
			bool stays = !insertsGo && m_insertsHeld[index];
			for (size_t slot = 0; slot < sends.size(); ++slot)
				if (!m_sendElsewhere[slot] && m_sendHeld[slot][index])
					(sendsGo[slot] ? goes : stays) = true;
			if (goes && !stays)
				out.add(noteEvent(graph::ProcessEvent::Type::NoteOff, index, 0));
		}
		out.nextSource();
		if (insertsGo || sequence.effects.empty())
			m_insertsHeld.fill(false);
		// Wherever the sends play now: if not where they played, the instrument there ends them as they go.
		for (size_t slot = 0; slot < sends.size(); ++slot)
		{
			if (!sendsGo[slot])
				continue;
			if (m_sendElsewhere[slot] && sequence.sendBuffers)
				for (uint16_t index = 0; index < g_notes; ++index)
					if (m_sendHeld[slot][index])
						m_sendOut[slot].add(noteEvent(graph::ProcessEvent::Type::NoteOff, index, 0));
			m_sendHeld[slot].fill(false);
			endRoutedNotes(m_routedEffectHeld[1 + slot], m_sendElsewhere[slot] ? m_sendOut[slot] : out);
		}
		// The notes the inserts above the divider played end in the track's input when one of them goes, so that the
		// track records their note-offs: at once without inserts there any more, else after those, which are new
		// (runInputEffects). At once, they come first at their offset: a key the block's input presses at offset 0,
		// where late input comes, sounds although it plays a pitch that ends.
		const bool inputGoes = sequence.inputCount != m_inputCount ||
			!std::equal(
				inserts.begin(), inserts.begin() + static_cast<std::ptrdiff_t>(m_inputCount), m_inserts.begin());
		if (sequence.inputCount == 0)
		{
			m_input.nextSource();
			endHeld(m_inputPlayed, m_input, false);
		}
		else
		{
			m_inputGo = inputGoes;
		}
		m_inputCount = sequence.inputCount;
		m_inserts = inserts;
		m_insertCount = insertCount;
		m_sends = sends;
		m_sendElsewhere = elsewhere;
		m_effects = !sequence.effects.empty();
	}

	void MidiSequencer::remember(const MidiSequence& sequence, const graph::EventBuffer& events) noexcept
	{
		for (const graph::ProcessEvent& event : events)
		{
			if (event.type != graph::ProcessEvent::Type::Parameter || event.parameter < midi::g_effectEvents ||
				event.parameter >= midi::g_effectEvents + (8 * 256))
				continue;
			const size_t slot = (event.parameter - midi::g_effectEvents) / 256;
			const size_t id = (event.parameter - midi::g_effectEvents) % 256;
			if (m_automatedEffect[slot] != sequence.slotEffects[slot])
			{
				m_automatedEffect[slot] = sequence.slotEffects[slot];
				m_automated[slot].fill(std::numeric_limits<double>::quiet_NaN());
			}
			if (id < g_automated)
				m_automated[slot][id] = event.parameterValue;
		}
	}

	bool MidiSequencer::holds(uint16_t index) const noexcept
	{
		if (m_inputHeld[index] || m_insertsHeld[index] || sounds(index))
			return true;
		for (size_t slot = 0; slot < m_sendHeld.size(); ++slot)
			if (!m_sendElsewhere[slot] && m_sendHeld[slot][index])
				return true;
		for (size_t key = 0; m_layerFed.any && key < g_notes; ++key)
			if (m_layerFed.to[key] == index && !m_fedEnded[key])
				return true;
		return false;
	}

	void MidiSequencer::forgetEffects() noexcept
	{
		m_insertsHeld.fill(false);
		for (size_t slot = 0; slot < m_sendHeld.size(); ++slot)
			if (!m_sendElsewhere[slot])
				m_sendHeld[slot].fill(false);
	}

	void MidiSequencer::endHeld(std::array<bool, g_notes>& held, graph::EventBuffer& out, bool shared) noexcept
	{
		for (uint16_t index = 0; index < g_notes; ++index)
		{
			if (!held[index])
				continue;
			held[index] = false;
			bool stays = shared && m_insertsHeld[index];
			for (size_t slot = 0; slot < m_sendHeld.size() && shared && !stays; ++slot)
				stays = !m_sendElsewhere[slot] && m_sendHeld[slot][index];
			if (!stays)
				out.addEnd(noteEvent(graph::ProcessEvent::Type::NoteOff, index, 0));
		}
		out.nextSource();
	}

	void MidiSequencer::runEffects(
		const MidiSequence& sequence, const graph::ProcessContext& context, graph::EventBuffer& out) noexcept
	{
		const auto run = [this, &context](
							 const RunningEffect& running, const graph::EventBuffer& in, graph::EventBuffer& to)
		{ return runEffect(running, in, to, context.frames, context.transport); };
		graph::EventBuffer* played = &m_own;
		// The key switches go past the inserts, which would make chords of them or arpeggiate them.
		const bool switches = sequence.inputCount < sequence.insertCount &&
			std::any_of(m_own.begin(), m_own.end(), [](const graph::ProcessEvent& event) { return event.keySwitch; });
		if (switches)
		{
			m_chainA.clear();
			m_chainA.merge(m_own);
			m_chainA.removeIf([](const graph::ProcessEvent& event) { return event.keySwitch; });
			played = &m_chainA;
		}
		bool changes = false; // an insert started to fail or processes again: those after it start afresh
		for (size_t i = sequence.inputCount; i < sequence.insertCount; ++i)
		{
			graph::EventBuffer& to = played == &m_chainA ? m_chainB : m_chainA;
			if (changes)
				sequence.effects[i].effect->startAfresh();
			changes = run(sequence.effects[i], *played, to) || changes;
			played = &to;
		}
		if (switches)
		{
			// Before the notes at one sample, as in m_own.
			graph::EventBuffer& to = played == &m_chainA ? m_chainB : m_chainA;
			to.clear();
			to.merge(m_own);
			to.removeIf([](const graph::ProcessEvent& event) { return !event.keySwitch; });
			to.merge(*played);
			played = &to;
		}
		if (changes)
		{
			endHeld(m_insertsHeld, out, true);
			endRoutedNotes(m_routedEffectHeld[0], out);
		}
		holdRoutedNotes(*played, m_routedEffectHeld[0]);
		holdNotes(*played, m_insertsHeld);
		out.merge(*played);
		if (sequence.insertCount == sequence.effects.size())
			return;
		// What they take is played already, so it can change.
		graph::EventBuffer* const unmodified = sequence.pre ? &m_preOut : &m_own;
		graph::EventBuffer& source = sequence.sends.pre ? *unmodified : *played;
		graph::EventBuffer& sent = played == &m_chainA ? m_chainB : m_chainA;
		// A routed track's chase isn't among its own events (MidiSequence::chaseIntoStrip), but among those that the
		// sequencer without the modifiers plays.
		if (&source != &m_preOut)
			source.merge(*m_stripChase);
		// The sends after the inserts start afresh with the effects after an insert that changed.
		const bool afresh = changes && !sequence.sends.pre;
		// Sends to other instrument tracks get every event: the controllers, pitch bend and sustain too.
		for (size_t i = sequence.insertCount; i < sequence.effects.size(); ++i)
		{
			const RunningEffect& running = sequence.effects[i];
			if (!running.elsewhere)
				continue;
			if (afresh)
				running.effect->startAfresh();
			if (run(running, source, sent) || afresh)
				endHeld(m_sendHeld[running.slot], m_sendOut[running.slot], false);
			m_sendOut[running.slot].nextSource();
			for (graph::ProcessEvent event : sent)
			{
				event.output = 0;
				if (graph::endsNotes(event))
					m_sendOut[running.slot].addEnd(event);
				else
					m_sendOut[running.slot].add(event);
			}
			holdNotes(m_sendOut[running.slot], m_sendHeld[running.slot]);
		}
		// Those to the track's own output get the notes only, with their expression, so the track's other events
		// reach it once.
		source.removeIf(
			[](const graph::ProcessEvent& event)
			{
				return event.type != graph::ProcessEvent::Type::NoteOn &&
					event.type != graph::ProcessEvent::Type::NoteOff &&
					event.type != graph::ProcessEvent::Type::PolyPressure &&
					event.type != graph::ProcessEvent::Type::NoteExpression;
			});
		for (size_t i = sequence.insertCount; i < sequence.effects.size(); ++i)
		{
			const RunningEffect& running = sequence.effects[i];
			if (running.elsewhere)
				continue;
			if (afresh)
				running.effect->startAfresh();
			if (run(running, source, sent) || afresh)
			{
				endHeld(m_sendHeld[running.slot], out, true);
				endRoutedNotes(m_routedEffectHeld[1 + running.slot], out);
			}
			holdRoutedNotes(sent, m_routedEffectHeld[1 + running.slot]);
			holdNotes(sent, m_sendHeld[running.slot]);
			out.merge(sent);
		}
	}

	void MidiSequencer::playOwn(const MidiSequence& sequence, const graph::ProcessContext& context,
		graph::EventBuffer& out, bool sequenceChanged) noexcept
	{
		const graph::TransportBlock& transport = context.transport;
		const bool resetChase = std::exchange(m_resetChase, false);
		if (!transport.playing && m_jumps.playing()) // a stop: the instrument ends what the input held
		{
			m_inputHeld.fill(false);
			m_liveHermode.fill(std::numeric_limits<double>::quiet_NaN());
			m_liveHermodeOwn.fill(0.0);
			m_liveHermodeLast.fill(std::numeric_limits<double>::quiet_NaN());
			m_liveTuningDirty.fill(false);
			m_liveTuningDirtyCount = 0;
			for (size_t i = 0; i < g_notes; ++i)
				if (m_routedLive[i] && !noteOff(static_cast<uint16_t>(g_notes + i), 0, out))
				{
					m_routedLive[i] = false;
					m_ends[g_notes + i] = g_now;
				}
		}
		// Another map, or other slots: the slot selected before isn't the one of that index now, whose on events
		// didn't go out.
		if (sequence.slotsSerial != m_inputSlotsSerial)
		{
			m_inputSlotsSerial = sequence.slotsSerial;
			m_inputSlot = -1;
			m_inputSlotHeld = -1;
			m_inputAddOnCount = 0;
		}
		// The track set to another MIDI channel: the selected slot's off events on the channel its on events went to,
		// and its on events on the new one, as the track's patch goes out again there.
		if (sequence.inputChannel != m_inputSlotTrack)
		{
			m_inputSlotTrack = sequence.inputChannel;
			m_live->clear(); // their releases go to the new channel: a jump lets go of them on the old one
			const std::vector<SoundSlot>& slots = sequence.articulations.slots;
			if (m_inputSlot >= 0 && static_cast<size_t>(m_inputSlot) < slots.size())
			{
				const SoundSlot& selected = slots[static_cast<size_t>(m_inputSlot)];
				const auto to =
					static_cast<uint8_t>(sequence.inputChannel >= 0 ? sequence.inputChannel : m_inputSlotTrigger);
				if (selected.channel < 0 && to != m_inputSlotChannel)
					selectSlot(sequence.articulations, m_inputSlot, to, 0, out, true);
			}
			moveAddOns(sequence.articulations, sequence.inputChannel, 0, out);
		}
		if (m_inputEnding)
		{
			m_inputEnding = false;
			for (uint16_t index = 0; index < g_notes; ++index)
				if (std::exchange(m_inputEnds[index], false) && m_inputHeld[index])
					endInput(index, 0, out);
		}
		uint32_t hermodeOffset = 0;
		bool hermodeHaveOffset = false;
		bool hermodePending = false;
		const uint32_t tuningId = plugin::expressionId(plugin::NoteExpression::Tuning);
		const auto flushHermode = [&]()
		{
			if (!hermodeHaveOffset)
				return;
			if (hermodePending)
			{
				liveHermode(sequence, hermodeOffset, out);
				hermodePending = false;
			}
			for (size_t k = 0; k < m_liveTuningDirtyCount; ++k)
			{
				const uint16_t key = m_liveTuningDirtyKeys[k];
				m_liveTuningDirty[key] = false;
				const double offsetCents = std::isnan(m_liveHermode[key]) ? 0.0 : m_liveHermode[key];
				const double total = m_liveHermodeOwn[key] + (offsetCents / 100.0);
				if (!std::isnan(m_liveHermodeLast[key]) && m_liveHermodeLast[key] == total)
					continue;
				m_liveHermodeLast[key] = total;
				graph::ProcessEvent event;
				event.type = graph::ProcessEvent::Type::NoteExpression;
				event.offset = hermodeOffset;
				event.channel = static_cast<uint8_t>(key / 128);
				event.key = static_cast<uint8_t>(key % 128);
				event.parameter = tuningId;
				event.parameterValue = total;
				event.output = m_liveTuningOutput[key];
				out.add(event);
			}
			m_liveTuningDirtyCount = 0;
		};
		for (graph::ProcessEvent event : m_input)
		{
			if (!playsThru(sequence, event))
				continue;
			if (!hermodeHaveOffset || event.offset != hermodeOffset)
			{
				flushHermode();
				hermodeOffset = event.offset;
				hermodeHaveOffset = true;
			}
			// The bypass leaves out the input's expression where it plays; the track still records it.
			if (sequence.expressionBypass && event.type == graph::ProcessEvent::Type::NoteExpression)
				continue;
			if (triggerSlot(sequence, event, out))
			{
				// The trigger's note-on gives its channel to a new note, which plays nothing: no expression.
				if (event.type == graph::ProcessEvent::Type::NoteOn)
					forgetReleased(event.channel);
				continue;
			}
			auto ends = static_cast<uint16_t>(g_notes);
			uint32_t endOutput = 0;
			const bool plays = modifyInput(sequence, transport.position + event.offset, event, ends, endOutput);
			if (ends != g_notes)
				endInput(ends, event.offset, out, endOutput);
			if (!plays)
				continue;
			if (event.output != 0 && event.type == graph::ProcessEvent::Type::NoteOn)
			{
				noteOn({0, g_never, event.key, event.velocity, event.channel, false, 0, event.output}, event.offset,
					out, true);
				continue;
			}
			if (event.output != 0 && event.type == graph::ProcessEvent::Type::NoteOff)
			{
				endInput(static_cast<uint16_t>((event.channel * 128) + event.key), event.offset, out, event.output);
				continue;
			}
			if (event.type == graph::ProcessEvent::Type::NoteExpression &&
				event.parameter >= plugin::expressionId(plugin::NoteExpression::MidiPitchBend) &&
				event.parameter <= plugin::expressionId(plugin::NoteExpression::MidiControlLast))
			{
				const uint32_t output = event.output;
				event = midi::expressionEvent(
					event.parameter, event.parameterValue, event.channel, event.key, event.offset);
				event.output = output;
			}
			if (event.type == graph::ProcessEvent::Type::NoteExpression && event.parameter == tuningId)
			{
				const size_t index = ((event.channel % 16) * 128) + (event.key % 128);
				m_liveHermodeOwn[index] = event.parameterValue;
				if (liveHermodeActive(sequence))
				{
					if (!m_liveTuningDirty[index])
					{
						m_liveTuningDirty[index] = true;
						if (m_liveTuningDirtyCount < m_liveTuningDirtyKeys.size())
							m_liveTuningDirtyKeys[m_liveTuningDirtyCount++] = static_cast<uint16_t>(index);
					}
					m_liveTuningOutput[index] = event.output;
					if (graph::endsNotes(event))
						m_playedInput.addEnd(event);
					else
						m_playedInput.add(event);
					continue;
				}
			}
			out.add(event);
			if (graph::endsNotes(event))
				m_playedInput.addEnd(event);
			else
				m_playedInput.add(event);
			m_live->follow(event);
			if (event.type != graph::ProcessEvent::Type::NoteOn && event.type != graph::ProcessEvent::Type::NoteOff)
				continue;
			const size_t index = ((event.channel % 16) * 128) + (event.key % 128);
			if (event.type == graph::ProcessEvent::Type::NoteOn)
			{
				m_inputHeld[index] = true;
				m_liveHermode[index] = std::numeric_limits<double>::quiet_NaN();
				m_liveHermodeOwn[index] = 0.0;
				m_liveHermodeLast[index] = std::numeric_limits<double>::quiet_NaN();
				hermodePending = true;
			}
			else
			{
				m_inputHeld[index] = false;
				m_liveHermode[index] = std::numeric_limits<double>::quiet_NaN();
				m_liveHermodeOwn[index] = 0.0;
				m_liveHermodeLast[index] = std::numeric_limits<double>::quiet_NaN();
			}
		}
		flushHermode();
		out.nextSource();
		m_heldLive = m_live->held();
		for (const MidiSequence::LiveSource& source : sequence.liveSources)
			source.controls->addTo(m_heldLive, source.throughStrip);

		const uint8_t chase = m_chase.load(std::memory_order_relaxed);
		// A chase still to send in the old sequence is found again in the new one, its parameters left out (#2331).
		// So are the values that a layer didn't get while its source was muted, the pedals above all.
		const bool rechase = sequenceChanged && (m_chasePending || (m_layerMuted && !sequence.layerMuted));
		// A routed MIDI track's chase goes to its strip alone (MidiSequence::chaseIntoStrip), at the jump's offset,
		// or the rest of it that didn't fit at the start of the next block.
		m_stripChase->clear();
		const bool intoStrip = sequence.chaseIntoStrip;
		// A jump and a stop put the pedals to rest where the events arrive (ControlReset). With a feeder takeFeed
		// follows that.
		const auto restPedals = [this, &sequence]
		{
			if (!sequence.feeder && !keepsControls())
				m_fedPedals = {};
		};
		if (!transport.playing)
		{
			endAll(0, out);
			m_chaseNotes = false;
			const bool stops = m_jumps.playing();
			const bool located = m_jumps.stopped(transport.position); // a locate while stopped
			if (stops || located)
				restPedals();
			// Return to Start may move the cursor on stop: a chase here must not undo MIDI > Reset.
			if (!resetChase)
			{
				if (located)
					findChased(sequence, transport.position, chase, true);
				else if (rechase)
					findChased(sequence, transport.position, chase, true, false, true);
				else
					chaseHeardAgain(sequence, transport.position, chase, true);
			}
			sendChased(sequence, 0, intoStrip ? *m_stripChase : out);
			m_chasePending = sequence.chaseScratch.sent < sequence.chaseScratch.count;
			return;
		}
		if (intoStrip)
			sendChased(sequence, 0, *m_stripChase);
		for (size_t s = 0; s < transport.segmentCount; ++s)
		{
			const graph::TransportSegment& segment = transport.segments[s];
			if (resetsLatch(segment))
			{
				m_latched.fill(std::nullopt);
				for (const graph::ProcessEvent& event : m_overdubbed) // what came since stays
					if (event.offset >= segment.offset && event.key == g_anyKey && event.parameter < m_latched.size())
						m_latched.at(event.parameter) = event;
			}
			if (m_jumps.plays(segment)) // a start, a locate or a cycle jump
			{
				endAll(segment.offset, out);
				restPedals();
				m_ended.fill(-1); // no release phase plays without its note
				m_pass = segment.lap ? m_pass + 1 : 0;
				findChased(sequence, segment.position, chase, false);
				m_chaseNotes = (chase & g_chaseNotes) != 0;
				if (intoStrip)
					sendChased(sequence, segment.offset, *m_stripChase);
			}
			else if (s == 0)
			{
				if (rechase)
					findChased(sequence, segment.position, chase, false, false, true);
				else
					chaseHeardAgain(sequence, segment.position, chase, false);
				if (intoStrip)
					sendChased(sequence, segment.offset, *m_stripChase);
			}
			play(sequence, segment, out);
		}
		m_chasePending = sequence.chaseScratch.sent < sequence.chaseScratch.count;
	}

	void MidiSequencer::play(
		const MidiSequence& sequence, const graph::TransportSegment& segment, graph::EventBuffer& out) noexcept
	{
		const int64_t begin = segment.position;
		const int64_t end = begin + segment.frames;
		auto note = std::lower_bound(sequence.notes.begin(), sequence.notes.end(), begin,
			[](const RenderNote& n, int64_t at) { return n.start < at; });
		auto controller = std::lower_bound(sequence.controllers.begin(), sequence.controllers.end(), begin,
			[](const RenderController& c, int64_t at) { return c.position < at; });
		auto expression = std::lower_bound(sequence.expressions.begin(), sequence.expressions.end(), begin,
			[](const RenderExpression& e, int64_t at) { return e.position < at; });
		// What the input overdubs, last of all at a sample. Several sources may give it out of order.
		const auto within = [&segment](const graph::ProcessEvent& event)
		{ return event.offset >= segment.offset && event.offset - segment.offset < segment.frames; };
		const auto* const overdubEnd = m_overdubbed.end();
		const auto* overdub = sequence.overdubs && !sequence.expressionBypass
			? std::find_if(m_overdubbed.begin(), overdubEnd, within)
			: overdubEnd;
		int64_t last = begin;

		// Event by event in time order; at one sample note-offs, then controller events, then note-ons, then the
		// expression of the notes that sound (#176), which needs their note-ons. A chase
		// takes place at the segment's start: its controller events before those at that position, its notes before
		// the notes that start there. When the buffer is full, the rest of the segment is skipped.
		for (;;)
		{
			int64_t ending = g_never;
			for (size_t i = 0; i < m_soundingCount; ++i)
				ending = std::min(ending, std::max(m_ends[m_sounding[i]], begin));
			const int64_t starting = note != sequence.notes.end() ? note->start : g_never;
			const int64_t changing = controller != sequence.controllers.end() ? controller->position : g_never;
			const int64_t expressing = expression != sequence.expressions.end() ? expression->position : g_never;
			const bool chased =
				sequence.chaseScratch.sent < sequence.chaseScratch.count && !sequence.chaseIntoStrip; // still to send
			const int64_t chasing = chased || m_chaseNotes ? begin : g_never;
			const int64_t overdubbing =
				overdub != overdubEnd ? std::max(begin + (overdub->offset - segment.offset), last) : g_never;
			const int64_t at = std::min({ending, starting, changing, expressing, chasing, overdubbing});
			if (at >= end)
				return;
			last = at;
			const auto offset = segment.offset + static_cast<uint32_t>(at - begin);
			if (ending == at)
			{
				for (size_t i = 0; i < m_soundingCount;)
				{
					const uint16_t index = m_sounding[i];
					if (m_ends[index] > at)
						++i;
					else if (!noteOff(index, offset, out)) // removes it from m_sounding
						return;
				}
			}
			else if (chased)
			{
				if (!sendChased(sequence, offset, out))
					return;
			}
			else if (changing == at)
			{
				const graph::ProcessEvent event = controllerEvent(*controller, offset);
				if (!out.add(event))
					return;
				if (controller->layered)
					followPedal(event);
				++controller;
			}
			else if (m_chaseNotes)
			{
				if (!chaseNotes(sequence, begin, offset, out))
					return;
				m_chaseNotes = false;
			}
			else if (starting == at)
			{
				uint16_t velocity = 0;
				if (note->end > note->start && note->playsOn(m_pass, velocity))
				{
					RenderNote played = *note;
					played.velocity = velocity;
					if (!noteOn(played, offset, out))
						return;
				}
				++note;
			}
			else if (expressing != at)
			{
				playOverdubbed(*overdub, offset, out);
				overdub = std::find_if(overdub + 1, overdubEnd, within);
			}
			else
			{
				const auto key = static_cast<uint16_t>(((expression->channel % 16) * 128) + (expression->pitch % 128));
				const uint16_t index = expression->output == 0 ? key : routedIndex(key, expression->output);
				// A release phase plays while its note was the last one there. ponytail: not on a drum map's other
				// outputs, whose voices are given away as notes end.
				const bool plays = expression->releaseOf < 0
					? index < 2 * g_notes && sounds(index)
					: expression->output == 0 && !sounds(key) && m_ended[key] == expression->releaseOf;
				const bool latched = m_playsLatched && expression->type < m_latched.size() &&
					m_latched.at(static_cast<size_t>(expression->type)).has_value();
				if (plays && !latched)
				{
					graph::ProcessEvent event = midi::expressionEvent(
						expression->type, expression->value, expression->channel, expression->pitch, offset);
					event.output = expression->output;
					if (!out.add(event))
						return;
				}
				++expression;
			}
		}
	}

	void MidiSequencer::chaseHeardAgain(
		const MidiSequence& sequence, int64_t position, uint8_t chase, bool stopped) noexcept
	{
		if (std::any_of(sequence.chase.begin(), sequence.chase.end(), raised))
			findChased(sequence, position, chase, stopped, sequence.chaseScratch.sent == sequence.chaseScratch.count);
	}

	void MidiSequencer::findChased(const MidiSequence& sequence, int64_t position, uint8_t chase, bool stopped,
		bool heardAgain, bool skipParameters) noexcept
	{
		ChaseScratch& scratch = sequence.chaseScratch;
		for (size_t i = 0; i < scratch.touched; ++i) // what the last chase left, sent or not: chased again whole
			scratch.chased[scratch.order[i]] = ChasedController();
		scratch.touched = 0;
		scratch.count = 0;
		scratch.sent = 0;
		if ((chase & g_chaseControllerEvents) == 0)
			return;
		if (heardAgain)
		{
			std::fill(scratch.resent.begin(), scratch.resent.end(), 0);
			for (const ChaseTrack& track : sequence.chase)
				if (raised(track) && !mutedAt(track, position))
					for (const uint32_t kind : track.channelKinds)
						if (kind < scratch.resent.size())
							scratch.resent[kind] = 1;
		}
		for (size_t t = 0; t < sequence.chase.size(); ++t)
		{
			const ChaseTrack& track = sequence.chase[t];
			if (mutedAt(track, position))
				continue;
			const auto index = static_cast<uint16_t>(t);
			if ((chase & g_chaseBeyondParts) != 0)
			{
				consider(scratch, track.all, index, position, chase, stopped, skipParameters);
				continue;
			}
			for (const ChasePart& part : track.parts) // those under the position
			{
				if (part.range.start > position)
					break;
				if (part.range.end > position)
					consider(scratch, part.index, index, position, chase, stopped, skipParameters);
			}
			// The sound slot the track sent last, wherever the part that sent it is (#1521); after the parts' events,
			// as it plays after them at one position.
			consider(scratch, track.slots, index, position, chase, stopped, skipParameters);
		}

		// The kinds found, in time order; at one position by track, then kind, so a bank select precedes its program.
		// Per MIDI channel, the earlier bank select (CC 0 or CC 32) chased for tracks heard again, known by the time
		// its program comes: the controllers' kinds come before the programs', so the touched kinds go in kind order.
		std::sort(scratch.order.begin(), scratch.order.begin() + static_cast<std::ptrdiff_t>(scratch.touched));
		std::array<const ChasedController*, 16> bank{};
		for (size_t t = 0; t < scratch.touched; ++t)
		{
			const uint32_t kind = scratch.order[t];
			const ChasedController& found = scratch.chased[kind];
			// Heard again: the parts of a track that was soloed out or disabled, and the kinds the channels sent.
			const bool none = found.played || found.position == std::numeric_limits<int64_t>::min();
			bool skipped = !none && heardAgain && heard(sequence.chase[found.track]) != HeardAgain::Quiet &&
				scratch.resent[kind] == 0;
			const bool program = kind >= g_notes && kind < g_notes + 16;
			// Another track's program change on that MIDI channel after the bank select, or after the earlier of CC 0
			// and CC 32, follows it, as at a jump; the instrument would keep that program in the bank it had otherwise.
			// An earlier one a jump sends before the bank select, which changes nothing until the next program change:
			// it isn't sent again.
			if (const ChasedController* select = program ? bank[kind - g_notes] : nullptr; skipped &&
				select != nullptr && std::tie(found.position, found.track) > std::tie(select->position, select->track))
				skipped = false;
			if (none || skipped)
			{
				scratch.chased[kind] = ChasedController();
				continue;
			}
			const auto number = static_cast<uint8_t>(kind % 128);
			if (heardAgain && kind < g_notes && (number == 0 || number == 32))
			{
				const ChasedController*& select = bank[kind / 128];
				if (select == nullptr ||
					std::tie(found.position, found.track) < std::tie(select->position, select->track))
					select = &scratch.chased[kind];
			}
			scratch.order[scratch.count++] = kind;
		}
		std::sort(scratch.order.begin(), scratch.order.begin() + static_cast<std::ptrdiff_t>(scratch.count),
			[&scratch](uint32_t a, uint32_t b)
			{
				return std::tie(scratch.chased[a].position, scratch.chased[a].track, a) <
					std::tie(scratch.chased[b].position, scratch.chased[b].track, b);
			});
	}

	void MidiSequencer::consider(ChaseScratch& scratch, const ChaseIndex& index, uint16_t track, int64_t position,
		uint8_t chase, bool stopped, bool skipParameters) noexcept
	{
		for (const ChaseLane& lane : index.lanes)
		{
			if (skipParameters && lane.kind >= g_notes + 32)
				continue;
			if (!chases(lane.kind, chase))
				continue;
			if (lane.kind >= scratch.chased.size())
				continue;
			const auto first = index.controllers.begin() + lane.first;
			const auto last = index.controllers.begin() + lane.last;
			// Playing, the events at the position play there, after the chase: their kind isn't chased. Stopped,
			// nothing plays them, so they are chased with the others.
			const auto found = stopped ? std::upper_bound(first, last, position,
											 [](int64_t at, const RenderController& c) { return at < c.position; })
									   : std::lower_bound(first, last, position,
											 [](const RenderController& c, int64_t at) { return c.position < at; });
			ChasedController& chased = scratch.chased[lane.kind];
			const bool empty = chased.position == std::numeric_limits<int64_t>::min() && !chased.played;
			if (!stopped && found != last && found->position == position)
				chased.played = true;
			if (found == first)
			{
				if (empty && chased.played && scratch.touched < scratch.order.size())
					scratch.order[scratch.touched++] = lane.kind;
				continue;
			}
			const RenderController& controller = *std::prev(found);
			if (controller.position < chased.position) // at one position the later track wins
				continue;
			if (empty && scratch.touched < scratch.order.size())
				scratch.order[scratch.touched++] = lane.kind;
			chased = {controller.position, controller.value, track, static_cast<uint8_t>(controller.number),
				chased.played, controller.layered};
		}
	}

	bool MidiSequencer::sendChased(const MidiSequence& sequence, uint32_t offset, graph::EventBuffer& out) noexcept
	{
		ChaseScratch& scratch = sequence.chaseScratch;
		const size_t slots = g_notes + 32; // where the parameter slots' kinds start (chaseKind)
		size_t extra = 0; // the events that the parameters in out will have grown by; 0: not counted yet
		for (; scratch.sent < scratch.count; ++scratch.sent)
		{
			const uint32_t kind = scratch.order[scratch.sent];
			if (kind >= scratch.chased.size())
				continue;
			const ChasedController& chased = scratch.chased[kind];
			if (kind >= slots) // a registered or assignable parameter: one event, as a lane's event is (#2331, #737)
			{
				const ChaseParameter& parameter = sequence.parameters[kind - slots];
				// It plays as four events when the block's events leave (process), which must all fit then: the
				// rest of the chase waits for the next block, as it does when the buffer is full.
				if (extra == 0)
					extra =
						3 * static_cast<size_t>(std::count_if(out.begin(), out.end(), graph::isParameterController));
				if (out.size() + extra + 4 > out.capacity())
					return false;
				extra += 3;
				if (!out.add(parameterEvent(
						parameter.registered, parameter.channel, parameter.number, chased.value, offset)))
					return false;
			}
			else
			{
				const graph::ProcessEvent event = chasedEvent(kind, chased.number, chased.value, offset);
				if (!out.add(event))
					return false;
				if (chased.layered)
					followPedal(event);
			}
			scratch.chased[kind] = ChasedController();
		}
		scratch.count = 0;
		scratch.sent = 0;
		return true;
	}

	size_t MidiSequencer::chaseExpression(const MidiSequence& sequence, const RenderNote& note, int64_t position,
		uint8_t chase, uint32_t offset, graph::EventBuffer* out) noexcept
	{
		size_t count = 0;
		const auto send = [&](const ChaseLane& lane) noexcept
		{
			uint8_t& sent =
				sequence.chaseScratch.expressed[static_cast<size_t>(&lane - sequence.expressionLanes.data())];
			if (sent != 0) // a channel's message, with an earlier note
				return;
			const auto first = sequence.chasedExpressions.begin() + lane.first;
			const auto last = sequence.chasedExpressions.begin() + lane.last;
			const auto found = std::lower_bound(
				first, last, position, [](const ChasedExpression& each, int64_t at) { return each.position < at; });
			if (found == first || (found != last && found->position == position)) // none yet, or one plays there
				return;
			const ChasedExpression& chased = *std::prev(found);
			if (chased.own || chased.position < note.start)
				return;
			graph::ProcessEvent event =
				midi::expressionEvent(chased.type, chased.value, note.channel, note.pitch, offset);
			if ((event.type == graph::ProcessEvent::Type::Controller && (chase & g_chaseControllers) == 0) ||
				(event.type == graph::ProcessEvent::Type::PitchBend && (chase & g_chasePitchBend) == 0))
				return;
			++count;
			if (out == nullptr)
				return;
			event.output = note.output;
			out->add(event);
			sent = 1;
		};
		const auto [first, last] = lanesOf(sequence, note, note.pitch);
		std::for_each(first, last, send);
		if (note.pitch % 128 == 0) // the channel's are among them
			return count;
		const auto [channelFirst, channelLast] = lanesOf(sequence, note, 0);
		for (const ChaseLane* lane = channelFirst; lane != channelLast; ++lane)
			if (isChannelWide(sequence.chasedExpressions[lane->first].type))
				send(*lane);
		return count;
	}

	bool MidiSequencer::chaseNotes(
		const MidiSequence& sequence, int64_t position, uint32_t offset, graph::EventBuffer& out) noexcept
	{
		// Of each pitch the last note that started before the position, if it still sounds there or is a key switch
		// (#175), in their order: the instrument gets the articulation it would have had, then the notes. A key switch
		// that ended plays for a sample.
		size_t count = 0;
		for (const ChaseLane& lane : sequence.noteLanes)
		{
			const RenderNote* note = lastBefore(
				sequence.notes, sequence.noteOrder, lane, position, [](const RenderNote& n) { return n.start; });
			if (note != nullptr && (note->end > position || note->keySwitch) && count < m_chasedNotes.size())
				m_chasedNotes[count++] = static_cast<uint32_t>(note - sequence.notes.data());
		}
		std::sort(m_chasedNotes.begin(), m_chasedNotes.begin() + static_cast<std::ptrdiff_t>(count));
		std::vector<uint8_t>& sent = sequence.chaseScratch.expressed;
		std::fill(sent.begin(), sent.end(), uint8_t{0});
		const uint8_t chase = m_chase.load(std::memory_order_relaxed);
		for (size_t i = 0; i < count; ++i)
		{
			RenderNote note = sequence.notes[m_chasedNotes[i]];
			uint16_t velocity = 0;
			if (!note.playsOn(m_pass, velocity))
				continue;
			const bool sounding = note.end > position; // else a key switch
			note.velocity = velocity;
			note.end = std::max(note.end, position + 1);
			const auto index = static_cast<uint16_t>(((note.channel % 16) * 128) + (note.pitch % 128));
			if (note.output == 0 ? sounds(index) : routedIndex(index, note.output) < 2 * g_notes)
				continue; // chased in an earlier block
			// The note comes with its whole expression or in a later block.
			const size_t expressed =
				sounding && !sent.empty() ? chaseExpression(sequence, note, position, chase, offset, nullptr) : 0;
			if ((expressed > 0 && out.size() + expressed + 1 > out.capacity()) || !noteOn(note, offset, out))
				return false;
			if (expressed > 0)
				chaseExpression(sequence, note, position, chase, offset, &out);
		}
		return true;
	}

	bool MidiSequencer::liveHermodeActive(const MidiSequence& sequence) noexcept
	{
		return sequence.hmtType != midi::HmtType::None && sequence.hmtDepth > 0 && !sequence.modifiers.bypass &&
			sequence.modifiers.applyTuning && sequence.modifiers.useForAnalysis;
	}

	void MidiSequencer::liveHermode(const MidiSequence& sequence, uint32_t offset, graph::EventBuffer& out) noexcept
	{
		if (!liveHermodeActive(sequence))
			return;
		std::array<midi::HmtNote, 12> notes{};
		std::array<int, 12> classes{};
		size_t count = 0;
		uint16_t present = 0;
		for (size_t index = 0; index < g_notes; ++index)
			if (m_inputHeld[index])
			{
				const int pitchClass = static_cast<int>((index % 128) % 12);
				if ((present & (1u << pitchClass)) != 0)
					continue;
				present = static_cast<uint16_t>(present | (1u << pitchClass));
				classes[count] = pitchClass;
				notes[count] = {60 + pitchClass, true, true};
				++count;
			}
		if (count == 0)
			return;
		std::array<double, 12> cents{};
		midi::hermodeOffsets(notes.data(), count, sequence.hmtType, sequence.hmtDepth,
			sequence.hmtType == midi::HmtType::Baroque ? m_liveHermodePrevious.data() : nullptr, cents.data());
		if (sequence.hmtType == midi::HmtType::Baroque)
		{
			const double depth = static_cast<double>(std::clamp(sequence.hmtDepth, 0, midi::g_hmtMaxDepth)) / 100.0;
			for (size_t i = 0; i < count; ++i)
			{
				const double raw = cents[i] / depth;
				for (int pitch = classes[i]; pitch < 128; pitch += 12)
					m_liveHermodePrevious[static_cast<size_t>(pitch)] = raw;
			}
		}
		std::array<double, 12> byClass{};
		for (size_t i = 0; i < count; ++i)
			byClass.at(static_cast<size_t>(classes[i])) = cents[i];
		const uint32_t tuning = plugin::expressionId(plugin::NoteExpression::Tuning);
		for (size_t index = 0; index < g_notes; ++index)
		{
			if (!m_inputHeld[index])
				continue;
			const double centsNow = byClass.at(static_cast<size_t>((index % 128) % 12));
			const bool fresh = std::isnan(m_liveHermode[index]);
			if (!fresh && m_liveHermode[index] == centsNow)
				continue;
			m_liveHermode[index] = centsNow;
			const double total = m_liveHermodeOwn[index] + (centsNow / 100.0);
			if (!std::isnan(m_liveHermodeLast[index]) && m_liveHermodeLast[index] == total)
				continue;
			m_liveHermodeLast[index] = total;
			graph::ProcessEvent event;
			event.type = graph::ProcessEvent::Type::NoteExpression;
			event.offset = offset;
			event.channel = static_cast<uint8_t>(index / 128);
			event.key = static_cast<uint8_t>(index % 128);
			event.parameter = tuning;
			event.parameterValue = total;
			out.add(event);
		}
	}

	bool MidiSequencer::modifyInput(const MidiSequence& sequence, int64_t position, graph::ProcessEvent& event,
		uint16_t& ends, uint32_t& endOutput) noexcept
	{
		const midi::Modifiers& modifiers = sequence.modifiers;
		using Type = graph::ProcessEvent::Type;
		// The track's MIDI channel plays them on it (reference manual p. 351); the keys stay where they came in. Poly
		// pressure and a note's expression follow the note its key plays, as MPE input's does (#1514), and go nowhere
		// for a key whose note-on didn't reach the track or didn't play (#1625). A note's expression still follows it
		// after its note-off, while it fades, until the next note-on on its channel (MPE's release, #1618).
		if (event.type != Type::NoteOn && event.type != Type::NoteOff && event.type != Type::PolyPressure &&
			event.type != Type::NoteExpression)
		{
			if (sequence.inputChannel >= 0 &&
				(event.type == Type::Controller || event.type == Type::PitchBend ||
					event.type == Type::ChannelPressure || event.type == Type::Program))
				event.channel = static_cast<uint8_t>(sequence.inputChannel);
			return true;
		}
		const size_t from = ((event.channel % 16) * 128) + (event.key % 128);
		// Whether the key is a drum sound's pitch (midi.inject drumSounds): past here the note is what plays, so the
		// flag means nothing downstream.
		const bool drumSound = std::exchange(event.drumSound, false);
		// The key no longer holds the note it played (a second note-on, or its note-off).
		const auto letGo = [this, from]
		{
			const uint16_t to = m_inputTo[from];
			if (m_inputDown[from] && m_inputOutput[from] == 0 && to != g_notes && m_inputKeys[to] > 0)
				--m_inputKeys[to];
		};
		const auto anotherKeyHolds = [this, from](uint16_t to, uint32_t output)
		{
			for (size_t key = 0; key < g_notes; ++key)
				if (key != from && m_inputDown[key] && m_inputTo[key] == to && m_inputOutput[key] == output)
					return true;
			return false;
		};
		if (event.type == Type::NoteOn)
		{
			const uint16_t before = m_inputTo[from];
			const uint32_t beforeOutput = m_inputOutput[from];
			letGo();
			forgetReleased(event.channel);
			// A drum map plays the sound's O-note on its channel (MIDI thru, p. 1239), else Live Input moves it.
			int channel = sequence.inputChannel >= 0 ? sequence.inputChannel : event.channel % 16;
			bool plays = true;
			uint8_t pitch = 0;
			m_inputOutput[from] = 0;
			if (sequence.drumInput.size() == 2 * static_cast<size_t>(g_drumSounds))
			{
				// The I-notes' sounds, or with drumSounds the sounds themselves (the second 128).
				const LiveDrumNote& drum = sequence.drumInput[(drumSound ? g_drumSounds : 0) + (event.key % 128)];
				pitch = drum.key;
				m_inputOutput[from] = drum.output;
				channel = drum.channel >= 0 ? drum.channel : channel;
				plays = !drum.mute;
			}
			else
			{
				pitch = static_cast<uint8_t>(liveInputPitch(sequence.liveInput, position, event.key % 128));
			}
			// The sound slot a matching MIDI 2.0 attribute selects (#1862, #2777), else the one its remote triggers
			// selected, or the default one, plays it with its MIDI modifiers but the length, before the track's (#175).
			// An attribute no slot sends plays as a plain note, as in a recording.
			const std::vector<SoundSlot>& slots = sequence.articulations.slots;
			int selected = m_inputSlot >= 0 && static_cast<size_t>(m_inputSlot) < slots.size() ? m_inputSlot : 0;
			if (event.attributeType != 0)
			{
				const int matched =
					midi::slotWithAttribute(sequence.articulations, event.attributeType, event.attributeData);
				if (matched >= 0)
				{
					selected = matched;
				}
				else
				{
					event.attributeType = 0;
					event.attributeData = 0;
				}
			}
			if (!slots.empty())
			{
				const SoundSlot& slot = slots[static_cast<size_t>(selected)];
				pitch = static_cast<uint8_t>(std::clamp(pitch + slot.transpose, slot.minPitch, slot.maxPitch));
				event.velocity = midi::slotVelocity(slot, event.velocity);
				if (slot.channel >= 0)
					channel = slot.channel;
				if (event.attributeType == 0)
				{
					const midi::NoteAttribute attribute = midi::slotAttribute(slot);
					event.attributeType = attribute.type;
					event.attributeData = attribute.data;
				}
			}
			m_inputTo[from] = plays && midi::modifyNote(modifiers, midi::noteSeed(0, ++m_random), pitch, event.velocity)
				? static_cast<uint16_t>((channel * 128) + pitch)
				: static_cast<uint16_t>(g_notes);
			// The key is held and its note goes elsewhere this time: the key's one note-off can end only one of them,
			// so the first ends now, unless another held key plays it too.
			if (m_inputDown[from] && before != g_notes &&
				(before != m_inputTo[from] || beforeOutput != m_inputOutput[from]) &&
				(beforeOutput != 0 ? !anotherKeyHolds(before, beforeOutput)
								   : (m_inputHeld[before] && m_inputKeys[before] == 0)))
			{
				ends = before;
				endOutput = beforeOutput;
			}
			if (m_inputTo[from] != g_notes)
			{
				if (m_inputOutput[from] == 0)
					++m_inputKeys[m_inputTo[from]];
				// The released keys of other channels whose note this one starts again lose it, as their release has
				// ended: their expression would change the new note (#1685).
				for (size_t key = 0; key < g_notes; ++key)
					if (key != from && !m_inputDown[key] && m_inputTo[key] == m_inputTo[from] &&
						m_inputOutput[key] == m_inputOutput[from])
						m_inputTo[key] = static_cast<uint16_t>(g_notes);
			}
			m_inputDown[from] = true;
		}
		// A note-off of a key that isn't held, e.g. since before the track got the input, passes as it came.
		const uint16_t to =
			event.type == Type::NoteOff && !m_inputDown[from] ? static_cast<uint16_t>(from) : m_inputTo[from];
		if (event.type == Type::NoteOff)
		{
			letGo();
			m_inputDown[from] = false; // its m_inputTo stays, for its expression
			// Two held keys play the same note (Live Input moved one onto the other's): it ends with the last.
			if (to != g_notes &&
				(m_inputOutput[from] == 0 ? m_inputKeys[to] > 0 : anotherKeyHolds(to, m_inputOutput[from])))
				return false;
		}
		else if (event.type == Type::PolyPressure && !m_inputDown[from])
		{
			return false;
		}
		if (to == g_notes)
			return false;
		event.key = static_cast<uint8_t>(to % 128);
		event.channel = static_cast<uint8_t>(to / 128);
		event.output = m_inputOutput[from];
		return true;
	}

	bool MidiSequencer::injectMpe(uint64_t setup, const graph::ProcessEvent& event) noexcept
	{
		if (setup != m_injectedMpeSetup)
		{
			m_injectedMpeSetup = setup;
			m_injectedMpe.reset();
		}
		// Room for all it adds, one point per note of the channel: else the event waits for the next block (#1685).
		if (m_input.size() + m_injectedMpe.maxEvents(event) > m_input.capacity())
			return false;
		m_injectedMpe.process(midi::MpeSetup::unpack(setup), event, m_input);
		return true;
	}

	void MidiSequencer::forgetReleased(uint8_t channel) noexcept
	{
		const size_t first = size_t{channel % 16U} * 128U;
		for (size_t key = first; key < first + 128; ++key)
			if (!m_inputDown[key])
				m_inputTo[key] = static_cast<uint16_t>(g_notes);
	}

	bool MidiSequencer::triggerSlot(
		const MidiSequence& sequence, const graph::ProcessEvent& event, graph::EventBuffer& out) noexcept
	{
		using Type = graph::ProcessEvent::Type;
		const ArticulationMap& map = sequence.articulations;
		const bool trigger = map.programTriggers ? event.type == Type::Program
												 : event.type == Type::NoteOn || event.type == Type::NoteOff;
		if (!trigger)
			return false;
		const auto found = std::find_if(
			map.slots.begin(), map.slots.end(), [&event](const SoundSlot& slot) { return slot.trigger == event.key; });
		if (found == map.slots.end())
			return false;
		const auto slot = static_cast<int>(found - map.slots.begin());
		// The track's MIDI channel, as for the notes after it, else the trigger's.
		const auto channel = static_cast<uint8_t>(sequence.inputChannel >= 0 ? sequence.inputChannel : event.channel);
		// A key whose note-on played, before the map came or the key became a trigger: its note-off ends that note.
		if (event.type == Type::NoteOff && m_inputDown[((event.channel % 16) * 128) + (event.key % 128)])
			return false;
		// An add-on slot (#1113) sends its on events besides the selected slot, on the channel the notes play on, as
		// the notes' add-ons go in playback, and ends the add-on slots on of its groups (#1667); without latch it ends
		// where the key is released, on the channel its on events went to. Pressed again on another channel while it
		// is on, it goes off there first (#1718).
		if (found->addOn)
		{
			// Where its entry is, looked up after endAddOns, which moves entries (#1744).
			const auto entry = [this, slot]
			{
				size_t at = 0;
				while (at < m_inputAddOnCount && m_inputAddOns[at].slot != slot)
					++at;
				return at;
			};
			if (event.type == Type::NoteOff)
			{
				if (const size_t at = entry(); !map.latch && at < m_inputAddOnCount)
				{
					sendSlotEvents(*found, true, m_inputAddOns[at].channel, event.offset, out);
					m_inputAddOns[at] = m_inputAddOns[--m_inputAddOnCount];
				}
				return true;
			}
			endAddOns(map, *found, event.offset, out);
			const size_t at = entry();
			const bool on = at < m_inputAddOnCount;
			const uint8_t to = notesChannel(map, channel);
			const InputAddOn added{slot, to, static_cast<uint8_t>(event.channel % 16)};
			if (on)
			{
				if (m_inputAddOns[at].channel != to)
					sendSlotEvents(*found, true, m_inputAddOns[at].channel, event.offset, out);
				m_inputAddOns[at] = added;
			}
			else if (m_inputAddOnCount < m_inputAddOns.size())
			{
				m_inputAddOns[m_inputAddOnCount++] = added;
			}
			sendSlotEvents(*found, false, to, event.offset, out);
			return true;
		}
		if (event.type == Type::NoteOff)
		{
			// Without latch the default slot comes back where the key is released, unless another came since. It ends
			// no add-on slot: one whose key is still held keeps its groups, as in a recording (#1718).
			if (slot == m_inputSlotHeld)
			{
				m_inputSlotHeld = -1;
				if (m_inputSlot != 0)
					m_inputSlotTrigger = event.channel % 16;
				selectSlot(map, 0, channel, event.offset, out);
			}
			return true;
		}
		m_inputSlotHeld = event.type == Type::NoteOn && !map.latch ? slot : -1;
		if (slot != m_inputSlot)
			m_inputSlotTrigger = event.channel % 16;
		endAddOns(map, *found, event.offset, out);
		selectSlot(map, slot, channel, event.offset, out);
		return true;
	}

	void MidiSequencer::endAddOns(
		const ArticulationMap& map, const SoundSlot& slot, uint32_t offset, graph::EventBuffer& out) noexcept
	{
		for (size_t i = 0; i < m_inputAddOnCount;)
		{
			const auto index = static_cast<size_t>(m_inputAddOns[i].slot);
			if (index >= map.slots.size() || &map.slots[index] == &slot ||
				!midi::shareGroup(map, map.slots[index], slot))
			{
				++i;
				continue;
			}
			sendSlotEvents(map.slots[index], true, m_inputAddOns[i].channel, offset, out);
			m_inputAddOns[i] = m_inputAddOns[--m_inputAddOnCount];
		}
	}

	uint8_t MidiSequencer::notesChannel(const ArticulationMap& map, uint8_t channel) const noexcept
	{
		if (m_inputSlot >= 0)
			return m_inputSlotChannel;
		if (!map.slots.empty() && map.slots.front().channel >= 0)
			return static_cast<uint8_t>(map.slots.front().channel);
		return channel;
	}

	void MidiSequencer::moveAddOns(
		const ArticulationMap& map, int track, uint32_t offset, graph::EventBuffer& out) noexcept
	{
		for (size_t i = 0; i < m_inputAddOnCount; ++i)
		{
			InputAddOn& addOn = m_inputAddOns[i];
			const auto index = static_cast<size_t>(addOn.slot);
			const uint8_t to = notesChannel(map, track >= 0 ? static_cast<uint8_t>(track) : addOn.trigger);
			if (index >= map.slots.size() || to == addOn.channel)
				continue;
			sendSlotEvents(map.slots[index], true, addOn.channel, offset, out);
			addOn.channel = to;
			sendSlotEvents(map.slots[index], false, to, offset, out);
		}
	}

	void MidiSequencer::takeSlot(const MidiSequencer& track) noexcept
	{
		m_tookSlot = true;
		m_inputSlot = track.m_inputSlot;
		m_inputSlotChannel = track.m_inputSlotChannel;
		m_inputSlotHeld = track.m_inputSlotHeld;
		m_inputSlotsSerial = track.m_inputSlotsSerial;
		m_inputSlotTrack = track.m_inputSlotTrack;
		m_inputSlotTrigger = track.m_inputSlotTrigger;
		m_inputAddOns = track.m_inputAddOns;
		m_inputAddOnCount = track.m_inputAddOnCount;
	}

	void MidiSequencer::selectSlot(const ArticulationMap& map, int slot, uint8_t channel, uint32_t offset,
		graph::EventBuffer& out, bool again) noexcept
	{
		if (slot == m_inputSlot && !again)
			return;
		// As in playback (rendersnapshot.cpp): the off events on the channel the slot's on events went to, the on
		// events on the slot's channel or else the given one (the track's or the trigger's).
		if (m_inputSlot >= 0 && static_cast<size_t>(m_inputSlot) < map.slots.size())
			sendSlotEvents(map.slots[static_cast<size_t>(m_inputSlot)], true, m_inputSlotChannel, offset, out);
		const SoundSlot& next = map.slots[static_cast<size_t>(slot)];
		m_inputSlot = slot;
		m_inputSlotChannel =
			next.channel >= 0 ? static_cast<uint8_t>(next.channel) : static_cast<uint8_t>(channel % 16);
		sendSlotEvents(next, false, m_inputSlotChannel, offset, out);
		moveAddOns(map, -1, offset, out); // to the selected slot's channel, whatever the track's is
	}

	void MidiSequencer::sendSlotEvents(
		const SoundSlot& slot, bool off, uint8_t channel, uint32_t offset, graph::EventBuffer& out) noexcept
	{
		const auto send = [this, &out](const graph::ProcessEvent& event)
		{
			m_switches.add(event);
			if (!m_feeds)
				out.add(event);
		};
		// A key switch is a note-on and its note-off.
		for (const OutputEvent& output : slot.outputs)
		{
			if (output.off != off)
				continue;
			if (output.status == OutputStatus::Note)
			{
				graph::ProcessEvent note = noteEvent(graph::ProcessEvent::Type::NoteOn,
					static_cast<uint16_t>((channel * 128) + (output.data1 % 128)), offset);
				note.keySwitch = true;
				note.velocity = midi::velocityFromMidi1(static_cast<uint8_t>(output.data2));
				send(note);
				note.type = graph::ProcessEvent::Type::NoteOff;
				note.velocity = 0;
				send(note);
			}
			else if (output.status == OutputStatus::Controller)
			{
				send(controllerEvent(ControllerType::Control, channel, output.data1,
					midi::controllerFromMidi1(static_cast<uint8_t>(output.data2)), offset));
			}
			else if (output.status == OutputStatus::Program)
			{
				send(controllerEvent(ControllerType::Program, channel, output.data1, g_noBank, offset));
			}
		}
	}

	bool MidiSequencer::sounds(uint16_t index) const noexcept
	{
		return std::binary_search(soundingBegin(), soundingEnd(), index);
	}

	uint16_t MidiSequencer::routedIndex(uint16_t key, uint32_t output) const noexcept
	{
		for (size_t i = 0; i < m_soundingCount; ++i)
		{
			const uint16_t index = m_sounding[i];
			if (index < g_notes)
				continue;
			const RoutedNote& note = m_routed[index - g_notes];
			if (note.output == output && (note.channel * 128) + note.pitch == key)
				return index;
		}
		return static_cast<uint16_t>(2 * g_notes);
	}

	graph::ProcessEvent MidiSequencer::soundingEvent(
		graph::ProcessEvent::Type type, uint16_t index, uint32_t offset) const noexcept
	{
		graph::ProcessEvent event = noteEvent(type, index < g_notes ? index : uint16_t{0}, offset);
		if (index >= g_notes)
		{
			const RoutedNote& note = m_routed[index - g_notes];
			event = noteEvent(type, static_cast<uint16_t>((note.channel * 128) + note.pitch), offset);
			event.output = note.output;
		}
		event.keySwitch = m_keySwitches[index];
		return event;
	}

	bool MidiSequencer::noteOn(const RenderNote& note, uint32_t offset, graph::EventBuffer& out, bool live) noexcept
	{
		auto index = static_cast<uint16_t>(((note.channel % 16) * 128) + (note.pitch % 128));
		if (note.output != 0)
		{
			index = routedIndex(index, note.output);
			if (index == 2 * g_notes)
			{
				index = static_cast<uint16_t>(g_notes);
				while (index < 2 * g_notes && sounds(index))
					++index;
				if (index == 2 * g_notes)
					return false;
			}
		}
		if (!noteOff(index, offset, out))
			return false;
		if (note.output != 0)
			m_routed[index - g_notes] = {note.output, note.pitch, note.channel};
		m_keySwitches[index] = note.keySwitch;
		m_layeredNotes[index] = note.layered;
		graph::ProcessEvent event = soundingEvent(graph::ProcessEvent::Type::NoteOn, index, offset);
		event.velocity = note.velocity;
		event.attributeType = note.attributeType;
		event.attributeData = note.attributeData;
		if (!out.add(event))
			return false;
		if (index >= g_notes)
			m_routedLive[index - g_notes] = live;
		uint16_t* const first = m_sounding.data();
		uint16_t* const last = first + m_soundingCount;
		uint16_t* const position = std::lower_bound(first, last, index);
		std::move_backward(position, last, last + 1);
		*position = index;
		++m_soundingCount;
		m_ends[index] = note.end;
		if (m_playsLatched && !live && !note.keySwitch)
			for (const std::optional<graph::ProcessEvent>& latched : m_latched)
				if (latched)
					out.add(overdubbedOn(event, *latched, offset));
		return true;
	}

	graph::ProcessEvent MidiSequencer::overdubbedOn(
		const graph::ProcessEvent& note, const graph::ProcessEvent& event, uint32_t offset) noexcept
	{
		graph::ProcessEvent expression =
			midi::expressionEvent(event.parameter, event.parameterValue, note.channel, note.key, offset);
		expression.output = note.output;
		return expression;
	}

	void MidiSequencer::playOverdubbed(
		const graph::ProcessEvent& event, uint32_t offset, graph::EventBuffer& out) noexcept
	{
		if (event.parameter == g_latchReset)
			return;
		for (size_t i = 0; i < m_soundingCount; ++i)
		{
			const uint16_t index = m_sounding[i];
			if (index >= g_notes && m_routedLive[index - g_notes])
				continue;
			const graph::ProcessEvent note = soundingEvent(graph::ProcessEvent::Type::NoteOn, index, offset);
			if (event.key == g_anyKey || event.key == note.key)
				out.add(overdubbedOn(note, event, offset));
		}
	}

	bool MidiSequencer::noteOff(uint16_t index, uint32_t offset, graph::EventBuffer& out) noexcept
	{
		uint16_t* const first = m_sounding.data();
		uint16_t* const last = first + m_soundingCount;
		uint16_t* const position = std::lower_bound(first, last, index);
		if (position == last || *position != index)
			return true;
		if (!out.add(soundingEvent(graph::ProcessEvent::Type::NoteOff, index, offset)))
			return false;
		std::move(position + 1, last, position);
		--m_soundingCount;
		if (index >= g_notes)
			m_routedLive[index - g_notes] = false;
		else
			m_ended[index] = m_ends[index];
		return true;
	}

	void MidiSequencer::endInput(uint16_t index, uint32_t offset, graph::EventBuffer& out, uint32_t output) noexcept
	{
		if (output != 0)
		{
			const uint16_t voice = routedIndex(index, output);
			if (voice < 2 * g_notes && !noteOff(voice, offset, out))
			{
				m_ends[voice] = g_now;
				m_routedLive[voice - g_notes] = false;
			}
			return;
		}
		m_playedInput.addEnd(noteEvent(graph::ProcessEvent::Type::NoteOff, index, offset));
		if (out.add(noteEvent(graph::ProcessEvent::Type::NoteOff, index, offset)))
		{
			m_inputHeld[index] = false;
			m_liveHermode[index] = std::numeric_limits<double>::quiet_NaN();
			m_liveHermodeOwn[index] = 0.0;
			m_liveHermodeLast[index] = std::numeric_limits<double>::quiet_NaN();
			return;
		}
		// No room: still held, it ends in the next block, as endAll's notes do (#870).
		m_inputEnds[index] = true;
		m_inputEnding = true;
	}

	void MidiSequencer::endAll(uint32_t offset, graph::EventBuffer& out) noexcept
	{
		size_t kept = 0;
		for (size_t i = 0; i < m_soundingCount; ++i)
		{
			const uint16_t index = m_sounding[i];
			if (index >= g_notes && m_routedLive[index - g_notes])
			{
				m_sounding[kept++] = index;
				continue;
			}
			if (out.add(soundingEvent(graph::ProcessEvent::Type::NoteOff, index, offset)))
				continue;
			m_ends[index] = g_now; // wherever playback goes on
			m_sounding[kept++] = index;
		}
		m_soundingCount = kept;
	}

	void MidiSequencer::endLayered(uint32_t offset, graph::EventBuffer& out) noexcept
	{
		for (size_t i = 0; i < m_soundingCount;)
		{
			const uint16_t index = m_sounding[i];
			if (m_layeredNotes[index] && noteOff(index, offset, out)) // removes it from m_sounding
				continue;
			if (m_layeredNotes[index])
				m_ends[index] = g_now; // no room: in the next block
			++i;
		}
	}

	InstrumentChannel::InstrumentChannel(
		std::shared_ptr<MidiSequencer> sequencer, std::shared_ptr<graph::Processor> instrument, uint64_t serial)
		: m_sequencer(std::move(sequencer)), m_instrument(std::move(instrument)), m_serial(serial),
		  m_events(graph::g_maxEventsPerBlock)
	{
	}

	void InstrumentChannel::prepare(double sampleRate, uint32_t maxFrames)
	{
		m_sequencer->prepareFor(sampleRate, maxFrames);
		if (m_instrument)
			m_instrument->prepareFor(sampleRate, maxFrames);
	}

	template <typename Departed> void InstrumentChannel::release(const Departed& departed,
		const std::vector<std::shared_ptr<MidiSequencer>>& staying,
		const std::vector<std::shared_ptr<MidiSendTap>>& stayingSends,
		const std::vector<std::shared_ptr<SoundTap>>& stayingSounds, const std::vector<PassedNotes>& passed,
		const PassedNotes& delivered) noexcept
	{
		// Whether a staying track holds the note here.
		const auto stays = [this, &staying, &passed](uint16_t index) noexcept
		{
			for (size_t i = 0; i < staying.size(); ++i)
				if (staying[i]->playsOn() == m_serial &&
					(i < passed.size() && passed[i] ? passed[i]->held[index] : staying[i]->holds(index)))
					return true;
			return false;
		};
		for (uint16_t index = 0; index < MidiSequencer::g_notes; ++index)
		{
			const bool held = delivered ? delivered->held[index] : departed.holds(index);
			if (!held || m_sequencer->holds(index) || stays(index) ||
				std::any_of(stayingSounds.begin(), stayingSounds.end(),
					[index](const std::shared_ptr<SoundTap>& sound) { return sound->holds(index); }))
				continue;
			m_others.notes[index] = false; // at most a send holds it now
			if (!m_held[index] || m_ending[index] ||
				std::any_of(stayingSends.begin(), stayingSends.end(),
					[index](const std::shared_ptr<MidiSendTap>& send) { return send->holds(index); }))
				continue;
			m_ending[index] = true;
			++m_endingCount;
		}
	}

	void MidiSequencer::thru(const graph::EventBuffer& events, bool on, uint64_t port) noexcept
	{
		using Type = graph::ProcessEvent::Type;
		constexpr std::array<uint8_t, 3> pedals = {64, 66, 69};
		if (m_thruHolds && (!on || port != m_thruPort))
			releaseThru();
		m_thruPort = port;
		if (!on)
			return;
		m_input.merge(events);
		for (const graph::ProcessEvent& event : events)
			if (event.type == Type::NoteOn || event.type == Type::NoteOff)
				m_thruDown[((event.channel % 16) * 128) + (event.key % 128)] = event.type == Type::NoteOn;
			else if (event.type == Type::Controller && graph::holdsNotes(event.key))
				m_thruPedals[(size_t{event.channel % 16U} * 3) +
					static_cast<size_t>(std::find(pedals.begin(), pedals.end(), event.key) - pedals.begin())] =
					!graph::endsNotes(event);
		m_thruHolds = m_thruHolds || !events.empty();
	}

	void MidiSequencer::releaseThru(bool newSource) noexcept
	{
		using Type = graph::ProcessEvent::Type;
		constexpr std::array<uint8_t, 3> pedals = {64, 66, 69};
		// Turned off or moved to another source while a key or pedal is held: its release would never come. Across
		// device blocks it stays in the same source, after the events of the blocks before it.
		if (newSource)
			m_input.nextSource();
		graph::ProcessEvent release;
		release.injected = true; // whatever the thru filter leaves out now
		release.type = Type::NoteOff;
		for (size_t index = 0; index < m_thruDown.size(); ++index)
			if (m_thruDown[index])
			{
				release.channel = static_cast<uint8_t>(index / 128);
				release.key = static_cast<uint8_t>(index % 128);
				m_input.addEnd(release);
			}
		release.type = Type::Controller;
		for (size_t index = 0; index < m_thruPedals.size(); ++index)
			if (m_thruPedals[index])
			{
				release.channel = static_cast<uint8_t>(index / 3);
				release.key = pedals[index % 3];
				m_input.addEnd(release);
			}
		m_thruDown.fill(false);
		m_thruPedals.fill(false);
		m_thruHolds = false;
		// Modulation and pitch bend stay where they are until a jump or a stop, as nothing holds them any more.
		m_live->clear();
	}

	void InstrumentChannel::releaseNotesOf(MidiSequencer& departed,
		const std::vector<std::shared_ptr<MidiSequencer>>& staying,
		const std::vector<std::shared_ptr<MidiSendTap>>& stayingSends, const std::vector<PassedNotes>& passed,
		const std::vector<std::shared_ptr<SoundTap>>& stayingSounds, const PassedNotes& delivered) noexcept
	{
		release(departed, staying, stayingSends, stayingSounds, passed, delivered);
		departed.forget();
	}

	void InstrumentChannel::releaseNotesOf(MidiSendTap& departed,
		const std::vector<std::shared_ptr<MidiSequencer>>& staying,
		const std::vector<std::shared_ptr<MidiSendTap>>& stayingSends, const std::vector<PassedNotes>& passed,
		const std::vector<std::shared_ptr<SoundTap>>& stayingSounds) noexcept
	{
		release(departed, staying, stayingSends, stayingSounds, passed);
		departed.forget();
	}

	void InstrumentChannel::releaseNotesOf(SoundTap& departed,
		const std::vector<std::shared_ptr<MidiSequencer>>& staying,
		const std::vector<std::shared_ptr<MidiSendTap>>& stayingSends, const std::vector<PassedNotes>& passed,
		const std::vector<std::shared_ptr<SoundTap>>& stayingSounds) noexcept
	{
		release(departed, staying, stayingSends, stayingSounds, passed);
		departed.forget();
	}

	void InstrumentChannel::releaseNotesOf(metronome::Metronome& departed,
		const std::vector<std::shared_ptr<MidiSequencer>>& staying,
		const std::vector<std::shared_ptr<MidiSendTap>>& stayingSends, const std::vector<PassedNotes>& passed,
		const std::vector<std::shared_ptr<SoundTap>>& stayingSounds) noexcept
	{
		// Forgotten only where it played: rerouted elsewhere and back within one block, the program's release is for
		// an instrument that never got the note, and the note-off must still reach the one that holds it.
		const uint16_t index = departed.noteIndex();
		const bool here = index < m_held.size() && m_held[index] && departed.holds(index);
		release(departed, staying, stayingSends, stayingSounds, passed);
		if (here)
			departed.forget();
	}

	void MidiHolds::follow(const graph::ProcessEvent& event) noexcept
	{
		if (event.type == graph::ProcessEvent::Type::NoteOn || event.type == graph::ProcessEvent::Type::NoteOff)
		{
			notes[static_cast<size_t>(graph::noteKey(event))] = event.type == graph::ProcessEvent::Type::NoteOn;
		}
		else
		{
			graph::ProcessEvent at = event;
			if (graph::endsNotes(event)) // pressed less than half, a pedal holds nothing
				at.value = 0;
			followControl(controls, at);
		}
	}

	bool MidiHolds::holds(const graph::ProcessEvent& event) const noexcept
	{
		if (event.type == graph::ProcessEvent::Type::NoteOff)
			return notes[static_cast<size_t>(graph::noteKey(event))];
		const int control = controlIndex(event);
		return control >= 0 && (controls.at(static_cast<size_t>(control)) & (1U << (event.channel & 15U))) != 0;
	}

	void MidiHolds::rest(const ControlBits& live) noexcept
	{
		for (size_t control = 0; control < controls.size(); ++control)
			controls.at(control) = static_cast<uint16_t>(controls.at(control) & live.at(control));
	}

	void MidiSequencer::takeLayerInput(const MidiSequence& sequence) noexcept
	{
		if (sequence.layerSource.get() != m_layerSource)
		{
			releaseLayer(m_layerPlayed, m_input);
			releaseLayer(m_layerDirect, m_direct);
			m_layerSource = sequence.layerSource.get();
		}
		if (sequence.feeder.get() != m_fedBy)
		{
			// The pedals that the one that goes holds, or its mute released, are up (takeFeed). One that the source's
			// parts pressed in this sequence stays down, for the one that comes to release.
			for (size_t channel = 0; channel < m_fedPedals.size(); ++channel)
				for (size_t control = 0; control < m_fedPedals.at(channel).size(); ++control)
					if (m_fedMuted || m_layerFed.pedals.test((channel * 128) + controlAtRest(control, 0, 0).key))
						m_fedPedals.at(channel).at(control) = 0;
			if (sequence.feeder)
			{
				releaseLayer(m_layerPlayed, m_input);
				sequence.feeder->m_jumps = m_jumps; // it plays on where this one is, without a jump to chase after
				// After the mute button it chases what went on meanwhile (playOwn's rechase).
				sequence.feeder->m_chasePending = m_layerMuted && !sequence.layerMuted;
			}
		}
		if (sequence.layerMuted)
		{
			// The source's button mutes its automation lanes too, which leave the pedals as they are: those go up once,
			// past the inserts as the lanes play them. The chase then sends where the layer's own parts have them.
			m_direct.nextSource();
			for (uint8_t channel = 0; channel < 16; ++channel)
				for (size_t control = 0; control < m_layerPedals.size(); ++control)
					if ((m_layerPedals.at(control) & (1U << channel)) != 0)
					{
						m_direct.addEnd(controlAtRest(control, channel, 0));
						m_chasePending = true;
					}
		}
		m_layerPedals = sequence.layerPedals;
		if (m_layerSource == nullptr)
			return;
		if (!sequence.feeder) // else what is played into the source comes through it
			passLayer(sequence.layer, m_layerSource->playedInput(), m_layerPlayed, m_input);
		passLayer(sequence.layer, m_layerSource->m_direct, m_layerDirect, m_direct);
		// The key switches go straight to the instrument, past everything but the filter's MIDI channels.
		m_direct.nextSource();
		for (const graph::ProcessEvent& event : m_layerSource->m_switches)
			if (passesChannel(sequence.layer, event.channel))
				m_direct.add(event);
	}

	void MidiSequencer::followPedal(const graph::ProcessEvent& event) noexcept
	{
		std::array<uint32_t, 3>& pedals = m_fedPedals.at(event.channel & 15U);
		if (const int control = controlIndex(event); control >= 0 && control < static_cast<int>(pedals.size()))
			pedals.at(static_cast<size_t>(control)) = event.value;
	}

	void MidiSequencer::takeFeed(
		const MidiSequence& sequence, const graph::ProcessContext& context, graph::EventBuffer& out) noexcept
	{
		if (sequence.feeder.get() != m_fedBy)
		{
			releaseLayer(m_layerFed, out); // the one that goes can't end them
			m_fedBy = sequence.feeder.get();
			m_fedMuted = false;
		}
		m_layerMuted = sequence.layerMuted;
		if (m_layerMuted)
		{
			// The source's button mutes it: what its parts hold here goes, as on a MIDI track's strip.
			out.nextSource();
			endLayered(0, out);
			for (uint8_t channel = 0; channel < 16; ++channel)
				for (size_t control = 0; control < m_fedPedals.at(channel).size(); ++control)
					if (std::exchange(m_fedPedals.at(channel).at(control), 0U) != 0)
						out.addEnd(controlAtRest(control, channel, 0));
		}
		if (!sequence.feeder)
			return;
		const graph::TransportBlock& transport = context.transport;
		MidiSequencer& feeder = *sequence.feeder;
		if (!feeder.m_tookSlot && m_layerSource != nullptr)
			feeder.takeSlot(*m_layerSource);
		TransportJumps jumps = feeder.m_jumps; // as the last block left them
		feeder.m_input.clear();
		if (m_layerSource != nullptr)
			feeder.m_input.merge(m_layerSource->m_input);
		m_feedOut.clear();
		feeder.process({nullptr, 0, context.frames, m_feedEvents, m_feedOut, transport});

		out.nextSource();
		const auto* next = m_feedOut.begin();
		const auto passUntil = [&](uint32_t offset)
		{
			for (; next != m_feedOut.end() && next->offset < offset; ++next)
			{
				const bool starts = next->type == graph::ProcessEvent::Type::NoteOn;
				const int control = controlIndex(*next);
				const bool pedal = control >= 0 && control < static_cast<int>(m_fedPedals[0].size());
				if (pedal && (graph::endsNotes(*next) || passesChannel(sequence.layer, next->channel)))
					followPedal(*next);
				if (m_fedMuted && (starts || pedal))
					continue;
				if (starts)
					m_fedEnded.reset(static_cast<size_t>(graph::noteKey(*next)));
				passEvent(sequence.layer, *next, m_layerFed, out, &sequence.modifiers,
					starts ? midi::noteSeed(0, ++m_random) : 0);
			}
		};
		// Where the source's mute lane mutes, the notes end, and none start until it lets them. The pedals go up, and
		// where it unmutes down again to where the source left them meanwhile.
		const std::vector<RenderAutomationPoint>& lane = sequence.feedMute;
		const auto muteAt = [&](uint32_t offset, int64_t position)
		{
			passUntil(offset);
			const bool muted = !lane.empty() && automationValue(lane, position) >= 0.5;
			if (muted == m_fedMuted)
				return;
			m_fedMuted = muted;
			if (muted)
			{
				releaseLayerNotes(m_layerFed, offset, out);
				// Those from before the feeder came. ponytail: one whose own end is in this block, after the mute,
				// has its note-off there already, so it ends up to a block late.
				endLayered(offset, out);
			}
			for (uint8_t channel = 0; channel < 16; ++channel)
				for (size_t control = 0; control < m_fedPedals.at(channel).size(); ++control)
					if (const uint32_t value = m_fedPedals.at(channel).at(control); midi::controllerToMidi1(value) != 0)
					{
						graph::ProcessEvent event = controlAtRest(control, channel, offset);
						if (!muted)
							event.value = value;
						passEvent(sequence.layer, event, m_layerFed, out);
					}
		};
		// A jump and a stop put the pedals to rest where the events arrive (ControlReset), but those that the source's
		// input holds: unmuting presses none that was down before it.
		const auto restPedals = [this]
		{
			const ControlBits live = m_layerSource != nullptr ? m_layerSource->liveControls()->held() : ControlBits{};
			for (size_t channel = 0; channel < m_fedPedals.size(); ++channel)
				for (size_t control = 0; control < m_fedPedals.at(channel).size(); ++control)
					if ((live.at(control) & (1U << channel)) == 0)
						m_fedPedals.at(channel).at(control) = 0;
		};
		if (!transport.playing)
		{
			const bool stops = jumps.playing();
			if (stops)
				m_fedEnded.set(); // the instrument ends what sounds
			const bool moved = jumps.stopped(transport.position);
			if ((stops || moved) && !keepsControls())
				restPedals();
			muteAt(0, transport.position);
		}
		else
		{
			for (size_t s = 0; s < transport.segmentCount; ++s)
			{
				const graph::TransportSegment& segment = transport.segments[s];
				passUntil(segment.offset);
				if (jumps.plays(segment) && (m_fedMuted || !keepsControls()))
					restPedals();
				muteAt(segment.offset, segment.position);
				for (auto point = std::upper_bound(lane.begin(), lane.end(), segment.position,
						 [](int64_t position, const RenderAutomationPoint& each) { return position < each.position; });
					point != lane.end() && point->position < segment.position + segment.frames; ++point)
					muteAt(segment.offset + static_cast<uint32_t>(point->position - segment.position), point->position);
			}
		}
		passUntil(std::numeric_limits<uint32_t>::max());
	}

	void MidiSequencer::passLayer(const InstrumentLayer& layer, const graph::EventBuffer& from, LayerHolds& holds,
		graph::EventBuffer& to) noexcept
	{
		to.nextSource();
		for (graph::ProcessEvent event : from)
		{
			event.injected = true; // the source's thru filter let it pass
			passEvent(layer, event, holds, to);
		}
	}

	void MidiSequencer::passEvent(const InstrumentLayer& layer, graph::ProcessEvent event, LayerHolds& holds,
		graph::EventBuffer& to, const midi::Modifiers* modifiers, uint64_t seed) noexcept
	{
		using Type = graph::ProcessEvent::Type;
		constexpr auto nowhere = static_cast<uint16_t>(g_notes);
		const int note = graph::noteKey(event);
		if (note < 0)
		{
			const bool passes = event.type == Type::SysEx || passesChannel(layer, event.channel);
			const bool pedal = event.type == Type::Controller && graph::holdsNotes(event.key);
			const size_t held = (size_t{event.channel % 16U} * 128) + (event.key % 128U);
			if (pedal && graph::endsNotes(event))
			{
				// A pedal's release passes every filter (layerPassesController).
				holds.pedals.reset(held);
				to.addEnd(event);
			}
			else if (passes)
			{
				if (pedal)
					holds.pedals.set(held);
				holds.any = holds.any || pedal;
				to.add(event);
			}
			return;
		}
		uint16_t& target = holds.to[static_cast<size_t>(note)];
		const auto send = [&event, &target, &to](bool ends)
		{
			event.channel = static_cast<uint8_t>(target / 128);
			event.key = static_cast<uint8_t>(target % 128);
			return ends ? to.addEnd(event) : to.add(event);
		};
		// Whether another of the source's keys plays the target too, as the modifiers moved both there: it ends with
		// the last of them.
		const auto shared = [&holds, &target, modifiers]
		{ return modifiers != nullptr && std::count(holds.to.begin(), holds.to.end(), target) > 1; };
		if (event.type == Type::NoteOn)
		{
			const int key = event.key + layer.transpose;
			bool passes = layerPasses(layer, event.key, midi::velocityToMidi1(event.velocity), event.channel % 16) &&
				key >= 0 && key <= 127;
			auto pitch = static_cast<uint8_t>(passes ? key : 0);
			if (passes && modifiers != nullptr)
				passes = midi::modifyNote(*modifiers, seed, pitch, event.velocity);
			const auto next = passes ? static_cast<uint16_t>((int{event.channel % 16} * 128) + pitch) : nowhere;
			// Played again before its note-off, through another filter: the first one ends.
			if (target != nowhere && target != next && !shared())
			{
				graph::ProcessEvent end = event;
				end.type = Type::NoteOff;
				end.channel = static_cast<uint8_t>(target / 128);
				end.key = static_cast<uint8_t>(target % 128);
				to.addEnd(end);
			}
			target = next;
			if (next != nowhere && !send(false))
				target = nowhere; // no room: it doesn't play, so nothing has to end
			holds.any = holds.any || target != nowhere;
		}
		else if (target != nowhere)
		{
			if (event.type != Type::NoteOff || !shared())
				send(event.type == Type::NoteOff);
			if (event.type == Type::NoteOff)
				target = nowhere;
		}
	}

	void MidiSequencer::releaseLayerNotes(LayerHolds& holds, uint32_t offset, graph::EventBuffer& to) noexcept
	{
		for (uint16_t& note : holds.to)
			if (note != g_notes)
			{
				to.addEnd(noteEvent(graph::ProcessEvent::Type::NoteOff, note, offset));
				note = static_cast<uint16_t>(g_notes);
			}
	}

	void MidiSequencer::releaseLayer(LayerHolds& holds, graph::EventBuffer& to) noexcept
	{
		if (!holds.any)
			return;
		to.nextSource();
		releaseLayerNotes(holds, 0, to);
		graph::ProcessEvent release;
		release.type = graph::ProcessEvent::Type::Controller;
		for (size_t pedal = 0; pedal < holds.pedals.size(); ++pedal)
			if (holds.pedals.test(pedal))
			{
				release.channel = static_cast<uint8_t>(pedal / 128);
				release.key = static_cast<uint8_t>(pedal % 128);
				to.addEnd(release);
			}
		holds = {};
	}

	MidiSendTap::MidiSendTap(std::shared_ptr<MidiSequencer> source, size_t slot, uint32_t id)
		: m_source(std::move(source)), m_slot(slot), m_id(id)
	{
	}

	ControlBits MidiSendTap::live() const noexcept
	{
		ControlBits bits{};
		m_source->liveControls()->addTo(bits, true);
		return bits;
	}

	void MidiSendTap::process(const graph::ProcessContext& context) noexcept
	{
		for (const graph::ProcessEvent& event : m_source->sendOutput(m_slot))
			if (event.type != graph::ProcessEvent::Type::NoteOff)
				context.eventsOut.add(event);
			else
				context.eventsOut.addEnd(event);
		context.eventsOut.comesFrom(m_id, false);
	}

	SoundTap::SoundTap(std::shared_ptr<const SoundPortEvents> source, uint32_t output)
		: m_source(std::move(source)), m_output(output)
	{
	}

	void SoundTap::process(const graph::ProcessContext& context) noexcept
	{
		for (const graph::ProcessEvent& event : m_source->events)
		{
			if (event.output != m_output)
				continue;
			// The routing is done: the event plays here, on the instrument this tap leads to.
			graph::ProcessEvent routed = event;
			routed.output = 0;
			if (routed.type != graph::ProcessEvent::Type::NoteOff ? !context.eventsOut.add(routed)
																  : !context.eventsOut.addEnd(routed))
				continue;
			if (routed.type == graph::ProcessEvent::Type::NoteOn || routed.type == graph::ProcessEvent::Type::NoteOff)
				m_held[((routed.channel % 16) * 128) + (routed.key % 128)] =
					routed.type == graph::ProcessEvent::Type::NoteOn;
		}
	}

	void InstrumentChannel::playsSends(
		std::vector<std::shared_ptr<MidiSendTap>> sends, uint64_t generation, rt::BlockGenerations blocks)
	{
		auto next = std::make_unique<Sends>();
		next->taps = std::move(sends);
		next->generation = generation;
		m_sends.publish(std::move(next), blocks);
	}

	namespace
	{
		// The graph delivered the whole block before the instrument processes it. End the notes it held before
		// this block, so a live note delivered after the stop begins still belongs to its route.
		void endPreviousRoutedNotes(const graph::ProcessContext& context) noexcept
		{
			if (context.routedMidiNotes != nullptr)
				for (graph::RoutedMidiNotes* notes : *context.routedMidiNotes)
					notes->held &= notes->started;
		}
	}

	void InstrumentChannel::followHolds(const graph::ProcessContext& context) noexcept
	{
		const graph::TransportBlock& transport = context.transport;
		const std::vector<std::shared_ptr<MidiSendTap>>& sends = m_sends.acquire(transport.generation).taps;
		// Where ControlReset puts the controls back to rest, no source holds a pedal any more but MIDI input.
		const auto rest = [this, &sends]() noexcept
		{
			if (m_sequencer->keepsControls())
				return;
			m_others.rest(m_sequencer->heldLive());
			for (const std::shared_ptr<MidiSendTap>& send : sends)
				send->held().rest(send->live());
		};
		if (!transport.playing)
		{
			const bool stops = m_jumps.playing();
			if (stops) // every note ends
			{
				endPreviousRoutedNotes(context);
				m_others.notes.fill(false);
				for (const std::shared_ptr<MidiSendTap>& send : sends)
					send->held().notes.fill(false);
			}
			if (m_jumps.stopped(transport.position) || stops)
				rest();
		}
		size_t segment = 0;
		const auto jumpsUntil = [this, &transport, &rest, &segment](uint32_t offset) noexcept
		{
			for (;
				transport.playing && segment < transport.segmentCount && transport.segments[segment].offset <= offset;
				++segment)
				if (m_jumps.plays(transport.segments[segment]))
					rest();
		};
		m_events.removeIf(
			[this, &sends, &jumpsUntil](const graph::ProcessEvent& event) noexcept
			{
				jumpsUntil(event.offset);
				if (resetsControls(event)) // for the whole instrument
				{
					followControl(m_others.controls, event);
					for (const std::shared_ptr<MidiSendTap>& send : sends)
						followControl(send->held().controls, event);
					return false;
				}
				MidiHolds* source = &m_others;
				if (event.send != 0)
					for (const std::shared_ptr<MidiSendTap>& send : sends)
						if (send->id() == event.send)
							source = &send->held();
				source->follow(event);
				return event.endsSendOnly &&
					(m_others.holds(event) ||
						std::any_of(sends.begin(), sends.end(),
							[&event](const std::shared_ptr<MidiSendTap>& send) { return send->held().holds(event); }));
			});
		jumpsUntil(UINT32_MAX);
	}

	void InstrumentChannel::process(const graph::ProcessContext& context) noexcept
	{
		m_events.clear();
		if (m_resetMidi.exchange(false, std::memory_order_acquire))
		{
			endPreviousRoutedNotes(context);
			for (size_t note = 0; note < m_held.size(); ++note)
				if (m_held[note])
					m_events.addEnd(noteEvent(graph::ProcessEvent::Type::NoteOff, static_cast<uint16_t>(note), 0));
			m_held.fill(false);
			m_ending.fill(false);
			m_endingCount = 0;
			m_controls.clear();
			m_others = {};
			if (m_instrument)
				(*m_instrument).reset();
			for (uint8_t channel = 0; channel < 16; ++channel)
				for (const uint8_t controller : {uint8_t{123}, uint8_t{121}})
				{
					graph::ProcessEvent event;
					event.type = graph::ProcessEvent::Type::Controller;
					event.channel = channel;
					event.key = controller;
					m_events.add(event);
				}
			m_events.nextSource();
		}
		m_sequencer->process(
			{context.audio, context.channels, context.frames, context.eventsIn, m_events, context.transport});

		// The channel's drum sounds that play on an output of their own leave for it here, before its instrument
		// gets them: a MIDI output port through the strip, another instrument through a SoundTap.
		if (m_soundPorts)
		{
			SoundPortEvents& sounds = *m_soundPorts;
			sounds.events.clear();
			const auto elsewhere = [](const graph::ProcessEvent& event) noexcept { return event.output != 0; };
			for (const graph::ProcessEvent& event : m_events)
				if (elsewhere(event))
					sounds.events.add(event); // as large as m_events
			m_events.removeIf(elsewhere);
		}

		followHolds(context);

		// At a stop every note ends, also those whose source can't end them any more.
		if (m_playing && !context.transport.playing)
			for (size_t index = 0; index < m_held.size(); ++index)
				if (m_held[index] && !m_ending[index])
				{
					m_ending[index] = true;
					++m_endingCount;
				}
		m_playing = context.transport.playing;

		for (const graph::ProcessEvent& event : m_events)
		{
			if (event.type != graph::ProcessEvent::Type::NoteOn && event.type != graph::ProcessEvent::Type::NoteOff)
				continue;
			const size_t index = ((event.channel % 16) * 128) + (event.key % 128);
			m_held[index] = event.type == graph::ProcessEvent::Type::NoteOn;
			if (m_ending[index]) // ended here, or started again
			{
				m_ending[index] = false;
				--m_endingCount;
			}
		}
		m_events.nextSource();
		for (size_t index = 0; m_endingCount > 0 && index < m_ending.size(); ++index)
		{
			if (!m_ending[index])
				continue;
			if (!m_events.add(noteEvent(graph::ProcessEvent::Type::NoteOff, static_cast<uint16_t>(index), 0)))
				break; // the next block
			m_held[index] = false;
			m_ending[index] = false;
			--m_endingCount;
		}

		// The pedals, modulation and pitch bend that a jump or a stop leaves stuck go back to rest.
		m_controls.follow(m_events, context.transport, m_sequencer->heldLive(), m_sequencer->keepsControls());
		m_controls.addTo(m_events);

		if (m_instrument)
			m_instrument->process({context.audio, context.channels, context.frames, m_events, context.eventsOut,
				context.transport, context.sideChain, context.sideChainCount});
		if (m_playsToPort.load(std::memory_order_relaxed) && !m_events.empty())
		{
			context.eventsOut.nextSource();
			for (const graph::ProcessEvent& event : m_events)
				context.eventsOut.add(event);
		}
	}
}
