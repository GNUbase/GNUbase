// SPDX-License-Identifier: GPL-3.0-or-later
// Sending MIDI into tracks and receiving what instruments played, for tests and remote control (#29): MidiTap and the
// commands midi.inject and midi.capture.
#include "engine/audio/miditap.h"

#include "engine/audio/audioengine.h"
#include "engine/engine.h"
#include "engine/midi/midivalues.h"
#include "engine/midi/mpeinput.h"
#include "engine/settings/usersettings.h"
#include "platform/midi/port.h"
#include "plugin/events.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		using Type = graph::ProcessEvent::Type;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// A MIDI 1.0 channel message from a command's parameters; where names it in errors.
		audio::MidiMessage channelMessage(const Json& value, const std::string& where)
		{
			const auto bytes = value.get<std::vector<uint8_t>>();
			require(!bytes.empty() && bytes[0] >= 0x80 && bytes[0] < 0xF0,
				where + "not a MIDI 1.0 channel message, which starts with a status byte from 0x80 to 0xEF");
			const int size = gnubase::midi::messageSize(bytes[0]);
			require(bytes.size() == static_cast<size_t>(size),
				where + "a message with the status byte " + std::to_string(bytes[0]) + " has " + std::to_string(size) +
					" bytes");
			require(std::all_of(bytes.begin() + 1, bytes.end(), [](uint8_t data) { return data < 0x80; }),
				where + "data bytes must be below 0x80");
			audio::MidiMessage message;
			message.size = static_cast<uint8_t>(size);
			std::copy(bytes.begin(), bytes.end(), message.bytes.begin());
			return message;
		}

		// An event as MIDI 1.0 messages: none for SysEx and parameter changes, three for a program change with a bank
		// (bank select MSB and LSB, then the program change) and for a registered or assignable controller, one for the
		// others.
		size_t asMidi1(const graph::ProcessEvent& event, std::array<audio::MidiMessage, 3>& out) noexcept
		{
			size_t count = 0;
			const auto add = [&](uint32_t status, uint32_t data1, int size = 2, uint32_t data2 = 0)
			{
				audio::MidiMessage& message = out[count++];
				message.size = static_cast<uint8_t>(size);
				message.bytes = {static_cast<uint8_t>(status | (event.channel & 0x0FU)),
					static_cast<uint8_t>(data1 & 0x7FU), static_cast<uint8_t>(data2 & 0x7FU)};
			};
			switch (event.type)
			{
			case Type::NoteOn:
				add(0x90U, event.key, 3, midi::noteOnVelocityToMidi1(event.velocity));
				break;
			case Type::NoteOff:
				add(0x80U, event.key, 3, midi::velocityToMidi1(event.velocity));
				break;
			case Type::Controller:
				if (graph::isParameterController(event)) // but for the value's low 7 bits
				{
					const auto controls =
						midi::parameterControls(event.controllerKind == graph::ProcessEvent::ControllerKind::Registered,
							static_cast<uint16_t>(event.parameter), event.value);
					for (size_t i = 0; i < out.size(); ++i)
						add(0xB0U, controls.at(i).first, 3, controls.at(i).second);
					break;
				}
				add(0xB0U, event.key, 3, midi::controllerToMidi1(event.value));
				break;
			case Type::PitchBend:
			{
				const uint32_t bend = midi::pitchBendToMidi1(event.value);
				add(0xE0U, bend, 3, bend >> 7U);
				break;
			}
			case Type::ChannelPressure:
				add(0xD0U, midi::controllerToMidi1(event.value));
				break;
			case Type::PolyPressure:
				add(0xA0U, event.key, 3, midi::controllerToMidi1(event.value));
				break;
			case Type::Program:
				if (event.value <= g_maxBank)
				{
					add(0xB0U, 0, 3, event.value >> 7U); // bank select MSB
					add(0xB0U, 32, 3, event.value);      // and LSB
				}
				add(0xC0U, event.key);
				break;
			case Type::NoteExpression:
				// MPE on the note's channel (docs/features/note-expression.md); the other expressions have no MIDI
				// 1.0 message.
				if (event.parameter == plugin::expressionId(plugin::NoteExpression::Tuning))
				{
					const uint32_t bend =
						midi::pitchBendToMidi1(midi::semitonesToBend(event.parameterValue, midi::g_mpePitchRange));
					add(0xE0U, bend, 3, bend >> 7U);
				}
				else if (event.parameter == plugin::expressionId(plugin::NoteExpression::Pressure))
				{
					add(0xD0U, midi::controllerToMidi1(midi::controllerFromUnit(event.parameterValue)));
				}
				else if (event.parameter == plugin::expressionId(plugin::NoteExpression::Brightness))
				{
					add(0xB0U, 74, 3, midi::controllerToMidi1(midi::controllerFromUnit(event.parameterValue)));
				}
				break;
			case Type::SysEx:
			case Type::Parameter:
				break;
			}
			return count;
		}

		// Input that played in now starts a cycle lap after input that played in before: a cycle jump between
		// them, or a new playback pass when both passes played in cycle mode (reference manual p. 355: cycle
		// recording is input captured with cycle mode on, so linear passes are one lap).
		bool startsLap(const PlayedLap& before, const PlayedLap& now) noexcept
		{
			return now.pass != before.pass ? before.cycle && now.cycle : now.lap != before.lap;
		}
	}

	size_t MidiTap::toMidi1(const graph::ProcessEvent& event, std::array<audio::MidiMessage, 3>& out) noexcept
	{
		return asMidi1(event, out);
	}

	graph::ProcessEvent MidiTap::toEvent(const audio::MidiMessage& message, uint32_t offset) noexcept
	{
		const uint8_t data1 = message.bytes[1];
		const uint8_t data2 = message.bytes[2];
		graph::ProcessEvent event;
		event.offset = offset;
		event.channel = static_cast<uint8_t>(message.bytes[0] & 0x0FU);
		event.key = data1;
		switch (message.bytes[0] & 0xF0U)
		{
		case 0x80U:
			event.type = Type::NoteOff;
			event.velocity = midi::velocityFromMidi1(data2);
			break;
		case 0x90U:
			event.type = data2 == 0 ? Type::NoteOff : Type::NoteOn;
			event.velocity = midi::velocityFromMidi1(data2 == 0 ? 64 : data2);
			if (event.type == Type::NoteOn)
			{
				event.attributeType = message.attributeType;
				event.attributeData = message.attributeData;
			}
			break;
		case 0xA0U:
			event.type = Type::PolyPressure;
			event.value = midi::controllerFromMidi1(data2);
			break;
		case 0xB0U:
			event.type = Type::Controller;
			event.value = midi::controllerFromMidi1(data2);
			break;
		case 0xC0U:
			event.type = Type::Program;
			event.value = g_noBank;
			break;
		case 0xD0U:
			event.type = Type::ChannelPressure;
			event.key = 0;
			event.value = midi::controllerFromMidi1(data1);
			break;
		default: // 0xE0
			event.type = Type::PitchBend;
			event.key = 0;
			event.value = midi::pitchBendFromMidi1(static_cast<uint16_t>(data1 | (uint32_t{data2} << 7U)));
			break;
		}
		if (message.packet[0] != 0)
		{
			if (event.type == Type::NoteOn || event.type == Type::NoteOff)
				event.velocity = static_cast<uint16_t>(message.packet[1] >> 16U);
			else if (event.type != Type::Program)
				event.value = message.packet[1];
		}
		return event;
	}

	bool MidiTap::toExpression(const audio::MidiMessage& message, graph::ProcessEvent& event) noexcept
	{
		plugin::NoteExpression kind = plugin::NoteExpression::Tuning;
		if (!plugin::perNoteExpression(message.packet[0], message.packet[1], kind, event.parameterValue))
			return false;
		event.offset = message.offset;
		event.type = Type::NoteExpression;
		event.channel = static_cast<uint8_t>((message.packet[0] >> 16U) & 0x0FU);
		event.key = static_cast<uint8_t>((message.packet[0] >> 8U) & 0x7FU);
		event.parameter = plugin::expressionId(kind);
		return true;
	}

	std::array<uint32_t, 2> MidiTap::toPacket(const graph::ProcessEvent& event) noexcept
	{
		const auto packet = [&event](uint32_t status, uint32_t index, uint32_t value)
		{ return std::array<uint32_t, 2>{(0x4U << 28U) | ((status | (event.channel & 0x0FU)) << 16U) | index, value}; };
		const uint32_t key = (event.key & 0x7FU) << 8U;
		switch (event.type)
		{
		case Type::NoteOn:
			return packet(0x90U, key | event.attributeType, (uint32_t{event.velocity} << 16U) | event.attributeData);
		case Type::NoteOff:
			return packet(0x80U, key, uint32_t{event.velocity} << 16U);
		case Type::Controller:
			if (graph::isParameterController(event))
				return packet(event.controllerKind == graph::ProcessEvent::ControllerKind::Registered ? 0x20U : 0x30U,
					((event.parameter & 0x3F80U) << 1U) | (event.parameter & 0x7FU), event.value);
			return packet(0xB0U, key, event.value);
		case Type::PolyPressure:
			return packet(0xA0U, key, event.value);
		case Type::ChannelPressure:
			return packet(0xD0U, 0, event.value);
		case Type::PitchBend:
			return packet(0xE0U, 0, event.value);
		case Type::Program: // the bank's MSB and LSB, and the bit that says there is one
			return event.value <= g_maxBank
				? packet(0xC0U, 1, (key << 16U) | ((event.value >> 7U) << 8U) | (event.value & 0x7FU))
				: packet(0xC0U, 0, key << 16U);
		case Type::NoteExpression:
			if (event.parameter == plugin::expressionId(plugin::NoteExpression::Tuning))
				return packet(0x60U, key, midi::semitonesToBend(event.parameterValue, plugin::g_perNoteBendRange));
			if (event.parameter == plugin::expressionId(plugin::NoteExpression::Pressure))
				return packet(0xA0U, key, midi::controllerFromUnit(event.parameterValue));
			if (event.parameter == plugin::expressionId(plugin::NoteExpression::Brightness))
				return packet(0x00U, key | 74U, midi::controllerFromUnit(event.parameterValue));
			return {};
		default:
			return {};
		}
	}

	MidiTap::MidiTap() : m_waiting(g_size)
	{
	}

	bool MidiTap::inject(const std::vector<Message>& messages)
	{
		if (m_injected.space() < messages.size())
			return false;
		for (const Message& message : messages)
			m_injected.tryPush(message); // fits: the audio thread only makes room
		return true;
	}

	std::vector<MidiTap::Message> MidiTap::take(size_t& dropped)
	{
		std::vector<Message> result;
		Message message;
		while (m_captured.tryPop(message))
			result.push_back(message);
		dropped = m_dropped.exchange(0, std::memory_order_relaxed);
		return result;
	}

	void MidiTap::clear()
	{
		Message message;
		while (m_injected.tryPop(message))
		{
		}
		m_waitingCount = 0;
	}

	void MidiTap::deliver(
		uint64_t position, uint32_t frames, int64_t blockPosition, const Sequencers& sequencers) noexcept
	{
		while (m_waitingCount < m_waiting.size() && m_injected.tryPop(m_waiting[m_waitingCount]))
			++m_waitingCount;

		const uint64_t end = position + frames;
		size_t kept = 0;
		for (size_t i = 0; i < m_waitingCount; ++i)
		{
			const Message& message = m_waiting[i];
			bool wait = message.position >= end;
			if (!wait)
			{
				const auto found = std::lower_bound(sequencers.begin(), sequencers.end(), message.channel,
					[](const auto& entry, ObjectId channel) { return entry.first < channel; });
				const uint32_t offset =
					message.position > position ? static_cast<uint32_t>(message.position - position) : 0;
				graph::ProcessEvent event = toEvent(message.message, offset);
				event.drumSound = message.drumSound;
				event.attributeType = message.attributeType;
				event.attributeData = message.attributeData;
				if (found != sequencers.end() && found->first == message.channel)
					wait = !found->second->queueInjected(event, message.mpe, message.direct, blockPosition);
			}
			if (wait)
				m_waiting[kept++] = message;
		}
		m_waitingCount = kept;
	}

	void MidiTap::thru(const audio::MidiBuffer& input, const Sequencers& sequencers, const std::vector<uint8_t>& thru,
		int64_t blockPosition) noexcept
	{
		if (input.empty())
			return;
		for (size_t i = 0; i < sequencers.size() && i < thru.size(); ++i)
		{
			if (thru[i] == 0)
				continue;
			MidiSequencer& sequencer = *sequencers[i].second;
			sequencer.queuePadsBegin(blockPosition);
			for (const audio::MidiMessage& message : input)
				if (message.size == gnubase::midi::messageSize(message.bytes[0]) && message.bytes[0] >= 0x80 &&
					message.bytes[0] < 0xF0)
					sequencer.queuePadEvent(toEvent(message, message.offset), blockPosition);
		}
	}

	void MidiTap::thru(const graph::EventBuffer& input, const PortInputs& ports, const Sequencers& sequencers,
		const std::vector<uint8_t>& thru, int64_t blockPosition) noexcept
	{
		for (size_t i = 0; i < sequencers.size(); ++i)
		{
			const uint8_t from = i < thru.size() ? thru[i] : 0;
			// By the port's hash, not its index, which moves when other tracks change their input.
			MidiSequencer& sequencer = *sequencers[i].second;
			sequencer.queueThru(from != 0, from >= 2 ? ports.hashes.at(from - 2U) : 0, blockPosition);
			if (from == 0)
				continue;
			const graph::EventBuffer& events = from >= 2 ? ports.events.at(from - 2U) : input;
			for (const graph::ProcessEvent& event : events)
				sequencer.queueThruEvent(event, blockPosition);
		}
	}

	void MidiTap::capture(uint64_t position, const Played& instruments) noexcept
	{
		std::array<audio::MidiMessage, 3> messages;
		for (const auto& [channel, instrument] : instruments)
		{
			const auto keep = [&, channel = channel](const graph::ProcessEvent& event)
			{
				const size_t count = toMidi1(event, messages);
				for (size_t i = 0; i < count; ++i)
					if (!m_captured.tryPush(Message{channel, position + event.offset, messages[i]}))
						m_dropped.fetch_add(1, std::memory_order_relaxed);
			};
			// The expression of a note that starts at the same frame, which follows its note-on, as MPE before it:
			// its initial pitch bend, pressure and CC 74 (docs/features/note-expression.md).
			const graph::EventBuffer& played = *instrument;
			const auto initial = [&played](size_t expression, size_t noteOn)
			{
				const graph::ProcessEvent& a = played[expression];
				const graph::ProcessEvent& b = played[noteOn];
				return a.type == graph::ProcessEvent::Type::NoteExpression &&
					b.type == graph::ProcessEvent::Type::NoteOn && a.offset == b.offset && a.key == b.key &&
					a.channel == b.channel;
			};
			for (size_t i = 0; i < played.size(); ++i)
			{
				bool sent = false; // before its note-on
				for (size_t j = i; j > 0 && played[j - 1].offset == played[i].offset && !sent; --j)
					sent = initial(i, j - 1);
				if (sent)
					continue;
				for (size_t j = i + 1; j < played.size() && played[j].offset == played[i].offset; ++j)
					if (initial(j, i))
						keep(played[j]);
				keep(played[i]);
			}
		}
	}

	void AudioEngine::registerMidiTapCommands(Engine& engine)
	{
		engine.registerCommand(
			{"midi.reset", 1,
				"MIDI > Reset (reference manual p. 351): ends held instrument notes and sends All Notes Off (CC 123) "
				"and Reset All Controllers (CC 121) on all 16 MIDI channels to every instrument, at its next audio "
				"block, and every open MIDI output port, now. Held port notes get their own note-offs at the next "
				"block. Also clears MIDI effects' held notes, without changing "
				"their parameters, the project or the transport position. Bypasses track modifiers, effects and mute. "
				"The MIDI preference midi.resetOnStop does the same when playback stops.",
				CommandInfo{}.parameters, Json{{"type", "object"}}, false},
			[this](CommandContext&)
			{
				m_midi.reset();
				m_midiReset.store(true, std::memory_order_release);
				return Json::object();
			});
		engine.registerCommand(
			{"midi.inject", 1,
				"Plays MIDI 1.0 channel messages into a MIDI or instrument track's channel as if they came from the "
				"track's MIDI input: the track sends them on to its instrument, before the events of its parts, also "
				"while the transport stands. bytes: a status byte from 0x80 to 0xEF and its data bytes. position: the "
				"message's frame on the audio device, as audio.capture and midi.monitor count them; messages for "
				"frames the device has processed already play at the start of its next block, those for one frame in "
				"the order they came. They wait until the device processes their block, at most 4096 at a time, and "
				"are dropped when the device changes; a call whose messages don't all fit fails and injects none. "
				"drumSounds: on a track with a drum map, the notes' keys are drum sounds' pitches, not I-notes: they "
				"play their sounds as the track's notes do but are neither recorded nor kept for "
				"midi.insertRetrospective (the "
				"drum editor auditions sounds so; reference manual p. 1236). direct: the messages go straight to the "
				"track's instrument as they are, past its drum map, Live Input, its input transformer, its MIDI "
				"modifiers and its MIDI effects, and aren't recorded either (the drum machine panel plays a pad so, "
				"p. 942); with drumSounds too, no drum map maps their keys, but the notes reach the instrument marked "
				"as drum sounds' pitches. attribute, on a note-on's message: {type 16-31, data 0-65535}, the MIDI 2.0 "
				"note-on attribute of the orchestral articulation profile the note carries (bits 15-12 subclass, "
				"11-8 variation, 7-6 direction, 3 reset round robin, 2-0 string), as a MIDI 2.0 input sends it "
				"(#1862); a recording takes it into the track's articulation map. mpe: the messages play through this "
				"MPE "
				"input setup (midi.setPort mpe; what it leaves out has its default), as a MIDI input port with it "
				"plays them: on the notes' channels the messages of the setup's dimensions reach the track as its "
				"notes' per-note expression (docs/features/note-expression.md). The track keeps the state of those "
				"channels from one call to the next while the setup stays. direct and mpe together are refused. "
				"midi.capture returns what instruments played.",
				[]
				{
					Json schema = Json::parse(R"({"type": "object", "additionalProperties": false,
						"required": ["channel", "messages"],
						"properties": {"channel": {"type": "integer"}, "drumSounds": {"type": "boolean"},
						"direct": {"type": "boolean"},
						"messages": {"type": "array", "items": {
							"type": "object", "additionalProperties": false, "required": ["position", "bytes"],
							"properties": {"position": {"type": "integer", "minimum": 0}, "bytes": {"type": "array",
								"items": {"type": "integer", "minimum": 0, "maximum": 255}},
								"attribute": {"type": "object", "additionalProperties": false, "required": ["type", "data"],
									"properties": {"type": {"type": "integer", "minimum": 16, "maximum": 31},
										"data": {"type": "integer", "minimum": 0, "maximum": 65535}}}}}}}})");
					schema["properties"]["mpe"] = midi::mpeSchema();
					return schema;
				}(),
				Json::object(), false},
			[this](CommandContext& context)
			{
				require(m_device != nullptr, "there is no audio device; set one with audio.setDevice");
				const Json& parameters = context.parameters();
				const auto channel = parameters.at("channel").get<ObjectId>();
				require(m_sequencers.count(channel) != 0,
					"channel " + std::to_string(channel) + " is not a MIDI or instrument track's channel");
				const Json& messages = parameters.at("messages");
				require(messages.size() <= MidiTap::g_size, "at most 4096 messages at a time");
				const bool drumSounds = parameters.value("drumSounds", false);
				const bool direct = parameters.value("direct", false);
				require(!direct || !parameters.contains("mpe"),
					"direct messages skip the track's input, so they can't play through an MPE setup");
				const uint64_t mpe =
					parameters.contains("mpe") ? midi::MpeSetup::fromJson(parameters.at("mpe")).pack() : 0;
				std::vector<MidiTap::Message> injected;
				injected.reserve(messages.size());
				for (size_t i = 0; i < messages.size(); ++i)
				{
					const std::string where = "messages[" + std::to_string(i) + "]: ";
					const audio::MidiMessage message = channelMessage(messages[i].at("bytes"), where);
					uint8_t attributeType = 0;
					uint16_t attributeData = 0;
					if (messages[i].contains("attribute"))
					{
						const Json& attribute = messages[i].at("attribute");
						const auto type = attribute.at("type").get<int64_t>();
						const auto data = attribute.at("data").get<int64_t>();
						require(type >= 16 && type <= 31, where + "attribute.type must be 16 to 31");
						require(data >= 0 && data <= 65535, where + "attribute.data must be 0 to 65535");
						require((message.bytes[0] & 0xF0U) == 0x90U && message.bytes[2] > 0,
							where + "attribute applies only to a note-on");
						attributeType = static_cast<uint8_t>(type);
						attributeData = static_cast<uint16_t>(data);
					}
					injected.push_back({channel, messages[i].at("position").get<uint64_t>(), message, drumSounds,
						direct, mpe, attributeType, attributeData});
				}
				require(m_tap.inject(injected),
					"too many MIDI messages wait for the audio device; none were injected, try again later");
				return Json::object();
			});
		engine.registerCommand(
			{"midi.keyboard", 1,
				"Plays MIDI 1.0 channel messages from the on-screen keyboard, one of all MIDI inputs: they arrive now, "
				"as a MIDI input port's do, and the audio device places them in its next block. The MIDI and "
				"instrument tracks set to all MIDI inputs play them while they monitor or are record-enabled (MIDI "
				"thru), and the record-enabled ones record them. bytes: a status byte from 0x80 to 0xEF and its data "
				"bytes. The UI's on-screen keyboard window plays its notes through this. With chordPads they are the "
				"chord pads' notes instead (chordPads.trigger plays through this), of player (0 to 7, the chord pads' "
				"player whose voicings they are): they play into the tracks whose "
				"MIDI input is the chord pads, and with Chord Pad Output Mode on (chordPads.set outputMode) into "
				"those of all MIDI inputs too. If the input waiting for the audio device has no room left, the call "
				"fails and says how many of its messages were played.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["messages"],
					"properties": {"chordPads": {"type": "boolean"}, "player": {"type": "integer", "minimum": 0, "maximum": 7},
					"messages": {"type": "array", "items": {"type": "object",
						"additionalProperties": false, "required": ["bytes"], "properties": {"bytes": {"type": "array",
							"items": {"type": "integer", "minimum": 0, "maximum": 255}}}}}}})"),
				Json::object(), false},
			[this](CommandContext& context)
			{
				const Json& messages = context.parameters().at("messages");
				std::vector<audio::MidiMessage> played;
				played.reserve(messages.size());
				for (size_t i = 0; i < messages.size(); ++i)
					played.push_back(channelMessage(messages[i].at("bytes"), "messages[" + std::to_string(i) + "]: "));
				const bool pads = context.parameters().value("chordPads", false);
				const auto player = context.parameters().value("player", size_t{0});
				for (size_t i = 0; i < played.size(); ++i)
					require(pads ? m_midi.playPads(played[i], player) : m_midi.play(played[i]),
						"too much MIDI input waits for the audio device; " + std::to_string(i) +
							" of the messages were played");
				return Json::object();
			});
		engine.registerCommand(
			{"midi.capture", 1,
				"What instruments played since the last call, at most 4096 MIDI 1.0 messages, oldest first, each with "
				"its instrument track's channel, its frame position on the audio device and its bytes: the events of "
				"the track's parts, of the MIDI tracks routed to it and what midi.inject played into them, with "
				"controller automation and the note-offs of a stop. A program change with a bank comes as bank "
				"select MSB and LSB, then the program change; SysEx isn't captured. Per-note expression comes as MPE "
				"on the note's channel: tuning as pitch bend over 48 semitones, pressure as channel pressure, "
				"brightness as CC 74, a note's initial ones before its note-on; a note on a channel whose notes "
				"express one of them and that has no point of it at its start gets MPE's initial value (a centered "
				"bend, no pressure, CC 74 at 64). dropped counts the messages that didn't fit: while nobody reads, "
				"newer messages are dropped. start: true starts a fresh capture; it drops what was captured so far "
				"and returns nothing. Each call empties what it returns, so a repeated call doesn't return the same "
				"messages again.",
				Json::parse(R"({"type": "object", "additionalProperties": false,
					"properties": {"start": {"type": "boolean"}}})"),
				Json::parse(R"({"type": "object", "properties": {"captured": {"type": "array"},
					"dropped": {"type": "integer"}}, "required": ["captured", "dropped"]})"),
				true, true},
			[this](CommandContext& context)
			{
				size_t dropped = 0;
				std::vector<MidiTap::Message> messages = m_tap.take(dropped);
				if (context.parameters().value("start", false))
				{
					messages.clear();
					dropped = 0;
				}
				Json captured = Json::array();
				for (const MidiTap::Message& message : messages)
					captured.push_back({{"channel", message.channel}, {"position", message.position},
						{"bytes",
							std::vector<uint8_t>(
								message.message.bytes.begin(), message.message.bytes.begin() + message.message.size)}});
				return Json{{"captured", std::move(captured)}, {"dropped", dropped}};
			});

		// The channel of a MIDI or instrument track.
		const auto midiChannel = [this](const Json& track)
		{
			const auto id = track.get<ObjectId>();
			for (const RenderChannel& channel : m_snapshots.latest().channels)
				if (channel.track == id && (channel.type == TrackType::Midi || channel.type == TrackType::Instrument))
					return channel.id;
			throw CommandError("track " + std::to_string(id) + " is not a MIDI or instrument track");
		};
		engine.registerCommand(
			{"midi.insertRetrospective", 1,
				"Retrospective recording (reference manual pp. 353-355): inserts what the MIDI or instrument track's "
				"MIDI input played while it didn't record, which its retrospective buffer kept (at most the user "
				"setting midi.retrospectiveEvents, by default 10000 events), as one MIDI part, through recording.add "
				"with the new parts mode and the user settings midi.snapPartsToBars and midi.recordFilter. What "
				"came during playback goes where it played; what came in stop mode goes at the project cursor, with "
				"its timing; a note held across a cycle lap ends at the right locator. Input after an insert starts "
				"the buffer afresh (a failed insert keeps it), and so does input in stop mode while "
				"the buffer holds input in stop mode, when it comes over 30 s after the last input, from playback or "
				"not. On the next audio device, input in stop mode leaves out the earlier devices' input in stop "
				"mode, whose timing can't be placed against it, and keeps the input during playback. It is no "
				"recording of the chord track: it makes no chord events. cycle: Insert as Cycle Recording (p. 355): "
				"only the input from playback, as stacked parts on lanes of their own, one per cycle lap, all but the "
				"last muted (recording.add's cycleMode stacked); laps after the first start at the left locator, and "
				"those playback left end at the right one, as the locators were when the lap played. Each start of "
				"playback in cycle mode after a stop in cycle mode begins a lap too, where it starts, and the lap "
				"before it ends where playback stopped. It needs input from at least two laps. allInputs: Insert from "
				"All MIDI Inputs (p. 354): inserts into the track what came in at all MIDI inputs, which a buffer of "
				"its own keeps in the same way, whatever the tracks' MIDI inputs, monitor and record enable. part: "
				"Insert MIDI Retrospective Recording in Editor (p. 355): inserts into this MIDI part of the track, "
				"which "
				"grows to hold it and keeps what it has; refused with cycle and for a locked part. Returns "
				"what recording.add returns. Refused for a locked track (track.set lock).",
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["track"],
					"properties": {"track": {"type": "integer"}, "cycle": {"type": "boolean"},
						"allInputs": {"type": "boolean"}, "part": {"type": "integer"}}})"),
				Json::parse(R"({"type": "object", "properties": {"parts": {"type": "array"}},
					"required": ["parts"]})"),
				false},
			[this, midiChannel](CommandContext& context)
			{
				require(m_device != nullptr, "there is no audio device; set one with audio.setDevice");
				const Json& track = context.parameters().at("track");
				const ObjectId channel = midiChannel(track); // also for allInputs: a MIDI or instrument track
				// The buffer of all MIDI inputs is channel 0's (Recorder::process).
				const ObjectId buffer = context.parameters().value("allInputs", false) ? 0 : channel;
				const std::vector<RetrospectiveEvent> events = m_recorder.retrospective(buffer);
				const MidiFilter filter = MidiFilter::fromJson(m_settings.value("midi.recordFilter"));
				const double ratio = m_snapshots.latest().sampleRate / m_device->format().sampleRate;
				const time::Samples cursor = m_transport.position();
				const bool cycle = context.parameters().value("cycle", false);
				const bool edited = context.parameters().contains("part");
				require(!cycle || !edited, "Insert as Cycle Recording makes parts of its own: leave part out");
				std::vector<std::pair<time::Samples, time::Samples>> laps; // cycle: each lap's start and end
				MidiTakeBuilder builder;
				time::Samples start = -1;
				int64_t stopped = -1;      // the device frame of the first input in stop mode
				time::Samples played = -1; // where the last input during playback played
				int64_t playedFrame = 0;   // and its device frame
				PlayedLap playedLap;       // and its cycle lap and playback pass
				for (const RetrospectiveEvent& kept : events)
				{
					time::Samples at = kept.position;
					if (at < 0)
					{
						if (cycle)
							continue; // Insert as Cycle Recording inserts only the input from playback
						if (stopped < 0)
							stopped = static_cast<int64_t>(kept.deviceFrame);
						at = cursor +
							std::llround(static_cast<double>(static_cast<int64_t>(kept.deviceFrame) - stopped) * ratio);
					}
					else
					{
						// Playback jumped back, at a cycle lap or a locate: the notes held across it end where it
						// jumped from. The position advances one sample per device frame, so it jumped back also when
						// it advanced less than the device frames since the input before, as with a note held past the
						// lap's end. Only a jump that the audio thread marked as a cycle lap starts a lap (#2067), and
						// so does a new playback pass in cycle mode, but from where it starts. A new pass ends the
						// notes held where the pass before stopped, or at the right locator if it cycled after its last
						// input. The locators are the ones the lap jumped between, not the ones of now (#2096).
						const auto frame = static_cast<int64_t>(kept.deviceFrame);
						const bool pass = played >= 0 && kept.lap.pass != playedLap.pass;
						const bool back = pass || (played >= 0 && at - played < frame - playedFrame);
						const bool lap = played >= 0 && startsLap(playedLap, kept.lap);
						if (back)
						{
							time::Samples end = played;
							if (pass && kept.lap.stoppedLap != playedLap.lap && kept.lap.stoppedRight > played)
								end = kept.lap.stoppedRight; // it cycled after its last input, then stopped
							else if (pass && kept.lap.stopped > played)
								end = kept.lap.stopped;
							else if (!pass && lap && kept.lap.right > played)
								end = kept.lap.right;
							builder.endNotes(end);
							if (cycle)
								laps.back().second = std::max(laps.back().second, end);
						}
						if (cycle && (lap || laps.empty()))
						{
							builder.setTake(laps.size());
							const time::Samples begin =
								lap && !pass && kept.lap.left >= 0 && kept.lap.left < at ? kept.lap.left : at;
							laps.emplace_back(begin, at + 1);
						}
						if (cycle)
							laps.back().first = std::min(laps.back().first, at); // after a locate back in the lap
						played = at;
						playedFrame = frame;
						playedLap = kept.lap;
					}
					if (!filter.passes(kept.event))
						continue;
					start = start < 0 ? at : std::min(start, at);
					if (cycle)
						laps.back().second = std::max(laps.back().second, at + 1);
					builder.add(at, kept.input());
				}
				require(!cycle || laps.size() > 1,
					"Insert as Cycle Recording needs input from at least two cycle laps "
					"of playback in the track's retrospective buffer");
				require(!builder.empty(), "the track's retrospective buffer holds nothing to insert");
				Json takes = Json::array();
				if (cycle)
				{
					builder.endNotes(laps.back().second);
					for (const auto& [begin, end] : laps)
						takes.push_back({{"position", begin}, {"length", end - begin}});
				}
				else
				{
					builder.endNotes(builder.last() + 1);
					takes.push_back({{"position", start}, {"length", builder.last() - start + 1}});
				}
				Json recorded = {{"track", track}, {"takes", std::move(takes)}, {"notes", builder.notes()},
					{"controllers", builder.controllers()}};
				if (edited)
				{
					// recording.add would put it into a part of its own instead.
					const Json& part = recorded["part"] = context.parameters().at("part");
					const Json place = context.call("event.get", {{"events", Json::array({part})}}).at("events").at(0);
					require(place.at("kind") == "midi" && place.at("track") == track && !place.at("lock").get<bool>(),
						"part " + part.dump() + " isn't an unlocked MIDI part of track " + track.dump());
				}
				Json added = context.call("recording.add",
					{{"midiMode", edited ? "merge" : "newParts"},
						{"snapToBars", m_settings.get(settings::g_midiSnapPartsToBars)}, {"chordEvents", false},
						{"cycle", cycle}, {"cycleMode", "stacked"}, {"tracks", Json::array({std::move(recorded)})}});
				m_recorder.inserted(buffer, events.back().deviceFrame); // only now: a failed insert keeps the buffer
				return added;
			});
		engine.registerCommand(
			{"midi.clearRetrospective", 1,
				"Empties the retrospective buffer of a MIDI or instrument track, or without track every buffer, also "
				"that of all MIDI inputs (midi.insertRetrospective allInputs).",
				Json::parse(R"({"type": "object", "additionalProperties": false,
					"properties": {"track": {"type": "integer"}}})"),
				Json::object(), false},
			[this, midiChannel](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				m_recorder.clearRetrospective(parameters.contains("track") ? midiChannel(parameters.at("track")) : 0);
				return Json::object();
			});
		engine.registerCommand(
			{"midi.getRetrospective", 1,
				"What the retrospective buffer of a MIDI or instrument track holds (reference manual pp. 353-355): "
				"events, how many input events it kept, and cycleLaps, from how many cycle laps of playback its input "
				"came, as midi.insertRetrospective with cycle counts them: Insert as Cycle Recording needs two or "
				"more (p. 355). A locate back during playback starts no lap, nor does a start of playback after a stop "
				"unless both passes played in cycle mode.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["track"],
					"properties": {"track": {"type": "integer"}}})"),
				Json::parse(R"({"type": "object", "properties": {"events": {"type": "integer"},
					"cycleLaps": {"type": "integer"}}, "required": ["events", "cycleLaps"]})"),
				true},
			[this, midiChannel](CommandContext& context)
			{
				const std::vector<RetrospectiveEvent> events =
					m_recorder.retrospective(midiChannel(context.parameters().at("track")));
				size_t laps = 0;
				PlayedLap last;
				for (const RetrospectiveEvent& kept : events)
					if (kept.position >= 0)
					{
						laps += laps == 0 || startsLap(last, kept.lap) ? 1 : 0;
						last = kept.lap;
					}
				return Json{{"events", events.size()}, {"cycleLaps", laps}};
			});
	}
}
