// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/mpeoutput.h"

#include "engine/midi/midivalues.h"

#include <algorithm>
#include <string>
#include <tuple>

namespace gnubase::engine::midi
{
	namespace
	{
		using Type = graph::ProcessEvent::Type;
		using Mode = MpeOutputSetup::Mode;

		constexpr std::array<const char*, 4> g_modes = {"off", "lower", "upper", "both"};
		constexpr uint8_t g_timbreController = 74;
		// A note's expression until it has its own: no bend, no pressure and CC 74 at 64.
		constexpr std::array<uint32_t, 3> g_neutral = {0x80000000U, 0, 0x80000000U};

		graph::ProcessEvent message(Type type, uint8_t channel, uint32_t offset, uint8_t key, uint32_t value) noexcept
		{
			graph::ProcessEvent event;
			event.offset = offset;
			event.type = type;
			event.channel = channel;
			event.key = key;
			event.value = value;
			return event;
		}

		// A registered parameter, whose value is its data entry's MSB alone: in MIDI 2.0 the top 7 bits (M2-104-UM,
		// 7.4.7.1).
		bool registered(uint8_t channel, uint8_t number, int value, MpeOutput::Sink& sink) noexcept
		{
			graph::ProcessEvent event = message(Type::Controller, channel, 0, 0, static_cast<uint32_t>(value) << 25U);
			event.controllerKind = graph::ProcessEvent::ControllerKind::Registered;
			event.parameter = number;
			return sink.play(event);
		}

		// No registered parameter, so that a track's own data entry changes nothing of the zone.
		bool noParameter(uint8_t channel, MpeOutput::Sink& sink) noexcept
		{
			const uint32_t none = controllerFromMidi1(127);
			return sink.play(message(Type::Controller, channel, 0, 101, none)) &&
				sink.play(message(Type::Controller, channel, 0, 100, none));
		}

		int rankOf(Type type) noexcept
		{
			if (type == Type::NoteOff)
				return 0;
			return type == Type::NoteOn ? 2 : 1;
		}
	}

	MpeOutputSetup MpeOutputSetup::fromJson(const Json& json)
	{
		MpeOutputSetup setup;
		const auto name = json.value("mode", std::string());
		for (size_t i = 0; i < g_modes.size(); ++i)
			if (name == g_modes.at(i))
				setup.mode = static_cast<Mode>(i);
		// Both zones share 14 channels: the upper one keeps its own and the lower one gets at most the rest, as with
		// MPE input (MpeSetup::fromJson).
		setup.upperChannels = std::clamp(json.value("upperChannels", setup.upperChannels), 1, 13);
		const int most = setup.mode == Mode::Both ? 14 - setup.upperChannels : 15;
		setup.channels = std::clamp(json.value("channels", setup.channels), 1, most);
		setup.pitchRange = std::clamp(json.value("pitchRange", setup.pitchRange), 1, 96);
		return setup;
	}

	Json MpeOutputSetup::toJson() const
	{
		return {{"mode", g_modes.at(static_cast<size_t>(mode))}, {"channels", channels},
			{"upperChannels", upperChannels}, {"pitchRange", pitchRange}};
	}

	uint32_t MpeOutputSetup::pack() const noexcept
	{
		// Off is 0 whatever the rest, as nothing changes on the port then.
		if (mode == Mode::Off)
			return 0;
		return static_cast<uint32_t>(mode) | (static_cast<uint32_t>(channels) << 2U) |
			(static_cast<uint32_t>(pitchRange) << 6U) | (static_cast<uint32_t>(upperChannels) << 13U);
	}

	MpeOutputSetup MpeOutputSetup::unpack(uint32_t packed) noexcept
	{
		MpeOutputSetup setup;
		if (packed == 0)
			return setup;
		setup.mode = static_cast<Mode>(packed & 3U);
		setup.channels = static_cast<int>((packed >> 2U) & 15U);
		setup.pitchRange = static_cast<int>((packed >> 6U) & 127U);
		setup.upperChannels = static_cast<int>((packed >> 13U) & 15U);
		return setup;
	}

	Json mpeOutputSchema()
	{
		return Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
			"mode": {"type": "string", "enum": ["off", "lower", "upper", "both"]},
			"channels": {"type": "integer", "minimum": 1, "maximum": 15},
			"upperChannels": {"type": "integer", "minimum": 1, "maximum": 13},
			"pitchRange": {"type": "integer", "minimum": 1, "maximum": 96}}})");
	}

	void MpeOutput::set(const MpeOutputSetup& setup) noexcept
	{
		// Only the command thread writes it.
		const uint64_t before = m_wanted.load(std::memory_order_relaxed);
		m_wanted.store((before & 0xFFFFFFFF00000000U) | setup.pack(), std::memory_order_relaxed);
	}

	void MpeOutput::configureAgain() noexcept
	{
		m_wanted.fetch_add(uint64_t{1} << 32U, std::memory_order_relaxed);
	}

	bool MpeOutput::takeSetup() noexcept
	{
		m_taken = m_wanted.load(std::memory_order_relaxed);
		const MpeOutputSetup to = MpeOutputSetup::unpack(static_cast<uint32_t>(m_taken));
		for (uint8_t channel = 0; channel < 16; ++channel)
			if (to.controlChannel(channel) != m_setup.controlChannel(channel))
				return true;
		return false;
	}

	void MpeOutput::follow(Sink& sink) noexcept
	{
		if (m_taken == m_applied && m_configured)
			return;
		m_configured = false;
		for (size_t i = 0; i < m_voiceCount; ++i)
			m_voices.at(i).ending = true;
		endVoices(0, sink);
		const MpeOutputSetup to = MpeOutputSetup::unpack(static_cast<uint32_t>(m_taken));
		if (m_voiceCount > 0 || !configure(to, sink))
			return; // no room: all of it again in the next block
		m_setup = to;
		m_applied = m_taken;
		m_members = {};
		m_configured = true;
	}

	bool MpeOutput::configure(const MpeOutputSetup& to, Sink& sink) noexcept
	{
		// The channels that had notes go back to rest: a receiver that knows no MPE keeps their last bend otherwise.
		for (size_t channel = 0; channel < m_members.size(); ++channel)
		{
			if (m_members.at(channel).lastOff == 0)
				continue;
			Voice rest;
			rest.member = static_cast<uint8_t>(channel);
			rest.values = g_neutral;
			for (const int dimension : {Bend, Pressure, Timbre})
				if (!sendValue(rest, dimension, 0, sink))
					return false;
		}
		constexpr std::array<uint8_t, 2> managers = {0, MpeOutputSetup::g_upperManager};
		for (const uint8_t manager : managers)
			if (m_setup.membersOf(manager) > 0 && to.membersOf(manager) == 0 &&
				(!registered(manager, 6, 0, sink) || !noParameter(manager, sink)))
				return false;
		// A device takes the channels that a zone's message claims from the other zone (2.1). With both, the second
		// message brings the other zone to its own number again, and as they fit together, takes none from the first.
		for (const uint8_t manager : managers)
		{
			const int members = to.membersOf(manager);
			if (members == 0)
				continue;
			if (!registered(manager, 6, members, sink) || !noParameter(manager, sink))
				return false;
			// The configuration message sets the member channels' range to 48, but not on every device.
			for (int i = 0; i < members; ++i)
				if (!registered(MpeOutputSetup::memberChannel(manager, i), 0, to.pitchRange, sink))
					return false;
		}
		return true;
	}

	void MpeOutput::process(std::vector<Source>& sources, Sink& sink) noexcept
	{
		if (!on() || !m_configured)
			return;
		endVoices(0, sink); // that found no room in the block before
		for (size_t i = 0; i < m_voiceCount; ++i)
			m_voices.at(i).initialEnd = 0;
		for (Source& source : sources)
			source.next = 0;
		for (;;)
		{
			Source* first = nullptr;
			for (Source& source : sources)
			{
				const graph::EventBuffer& events = *source.events;
				while (source.next < events.size() && source.onlyOutput >= 0 &&
					events[source.next].output != static_cast<uint32_t>(source.onlyOutput))
					++source.next;
				if (source.next == events.size())
					continue;
				const auto order = [](const Source& of)
				{
					const graph::ProcessEvent& event = (*of.events)[of.next];
					return std::pair(event.offset, rankOf(event.type));
				};
				if (first == nullptr || order(source) < order(*first))
					first = &source;
			}
			if (first == nullptr)
				return;
			play(*first, first->next++, sink);
		}
	}

	void MpeOutput::release(const void* source, Sink& sink) noexcept
	{
		for (size_t i = 0; i < m_voiceCount; ++i)
			if (m_voices.at(i).source == source)
				m_voices.at(i).ending = true;
		endVoices(0, sink);
	}

	bool MpeOutput::matches(const Voice& voice, const void* source, const graph::ProcessEvent& event) noexcept
	{
		return !voice.ending && voice.source == source && voice.channel == event.channel && voice.key == event.key;
	}

	MpeOutput::Voice* MpeOutput::find(const void* source, const graph::ProcessEvent& event) noexcept
	{
		for (size_t i = 0; i < m_voiceCount; ++i)
			if (matches(m_voices.at(i), source, event))
				return &m_voices.at(i); // there is never more than one
		return nullptr;
	}

	int MpeOutput::take(Voice& voice, const graph::ProcessEvent& event) const noexcept
	{
		using plugin::NoteExpression;
		if (event.type == Type::PolyPressure)
		{
			voice.values[Pressure] = event.value;
			return Pressure;
		}
		if (event.type != Type::NoteExpression)
			return -1;
		if (event.parameter == plugin::expressionId(NoteExpression::Tuning))
		{
			voice.values[Bend] = semitonesToBend(event.parameterValue, m_setup.pitchRange);
			return Bend;
		}
		if (event.parameter == plugin::expressionId(NoteExpression::Pressure))
		{
			voice.values[Pressure] = controllerFromUnit(event.parameterValue);
			return Pressure;
		}
		if (event.parameter == plugin::expressionId(NoteExpression::Brightness))
		{
			voice.values[Timbre] = controllerFromUnit(event.parameterValue);
			return Timbre;
		}
		return -1; // MPE has no message for the others
	}

	void MpeOutput::play(const Source& source, size_t index, Sink& sink) noexcept
	{
		const graph::ProcessEvent& event = (*source.events)[index];
		switch (event.type)
		{
		case Type::NoteOn:
			noteOn(source, index, sink);
			break;
		case Type::NoteOff:
			if (Voice* voice = find(source.id, event))
			{
				voice->ending = true;
				voice->offVelocity = event.velocity;
				endVoices(event.offset, sink);
			}
			break;
		case Type::NoteExpression:
		case Type::PolyPressure:
		{
			Voice* voice = find(source.id, event);
			if (voice == nullptr || index < voice->initialEnd)
				break;
			const int dimension = take(*voice, event);
			if (dimension >= 0 && leads(*voice))
				sendValue(*voice, dimension, event.offset, sink);
			break;
		}
		case Type::Controller:
		case Type::PitchBend:
		case Type::ChannelPressure:
		case Type::Program:
		{
			graph::ProcessEvent zone = event;
			zone.channel = controlChannel(event.channel);
			sink.play(zone);
			break;
		}
		case Type::SysEx:
		case Type::Parameter:
			break;
		}
	}

	void MpeOutput::noteOn(const Source& source, size_t index, Sink& sink) noexcept
	{
		const graph::EventBuffer& events = *source.events;
		graph::ProcessEvent note = events[index];
		if (Voice* sounding = find(source.id, note))
		{
			sounding->ending = true; // its note-off would end both
			endVoices(note.offset, sink);
		}
		const uint8_t member = memberFor(note.key, controlChannel(note.channel));
		// One channel can't hold a key twice.
		for (size_t i = 0; i < m_voiceCount; ++i)
			if (m_voices.at(i).member == member && m_voices.at(i).key == note.key)
				m_voices.at(i).ending = true;
		if (m_voiceCount == m_voices.size())
			m_voices.front().ending = true;
		endVoices(note.offset, sink);
		for (size_t i = 0; i < m_voiceCount; ++i)
			if (m_voices.at(i).ending)
				return; // no room for a note-off, which could end this note when it comes

		Voice voice;
		voice.source = source.id;
		voice.channel = note.channel;
		voice.key = note.key;
		voice.member = member;
		voice.values = g_neutral;
		// Its expression at its start follows it, but MPE has it before the note-on.
		voice.initialEnd = index + 1;
		for (size_t i = index + 1; i < events.size() && events[i].offset == note.offset; ++i)
		{
			const graph::ProcessEvent& next = events[i];
			if ((source.onlyOutput >= 0 && next.output != static_cast<uint32_t>(source.onlyOutput)) ||
				!matches(voice, source.id, next))
				continue;
			if (next.type == Type::NoteOn || next.type == Type::NoteOff)
				break;
			if (take(voice, next) >= 0)
				voice.initialEnd = i + 1;
		}
		note.channel = member;
		// Without room for all of it the note ends in the next block, which gives the channel's other notes their
		// expression back.
		voice.ending = !(sendValue(voice, Bend, note.offset, sink) && sendValue(voice, Pressure, note.offset, sink) &&
			sendValue(voice, Timbre, note.offset, sink) && sink.play(note));
		m_voices.at(m_voiceCount++) = voice;
	}

	uint8_t MpeOutput::memberFor(uint8_t key, uint8_t manager) const noexcept
	{
		std::array<size_t, 16> notes{};
		std::array<bool, 16> holdsKey{};
		for (size_t i = 0; i < m_voiceCount; ++i)
		{
			const Voice& voice = m_voices.at(i);
			if (voice.ending)
				continue;
			++notes.at(voice.member);
			holdsKey.at(voice.member) = holdsKey.at(voice.member) || voice.key == key;
		}
		// Never a second note of the key while there is another way. Then the fewest notes, the channel where the key
		// played last, so that repeated notes don't stack, and the one whose last note ended first.
		const auto order = [&](uint8_t channel)
		{
			const Member& member = m_members.at(channel);
			const bool repeats = notes.at(channel) == 0 && member.lastKey == key;
			return std::tuple(
				holdsKey.at(channel), notes.at(channel), !repeats, repeats ? ~member.lastOff : member.lastOff);
		};
		uint8_t best = MpeOutputSetup::memberChannel(manager, 0);
		for (int i = 1; i < m_setup.membersOf(manager); ++i)
			if (const uint8_t channel = MpeOutputSetup::memberChannel(manager, i); order(channel) < order(best))
				best = channel;
		return best;
	}

	bool MpeOutput::leads(const Voice& voice) const noexcept
	{
		for (size_t i = m_voiceCount; i > 0; --i)
			if (m_voices.at(i - 1).member == voice.member && !m_voices.at(i - 1).ending)
				return &m_voices.at(i - 1) == &voice;
		return false;
	}

	bool MpeOutput::sendValue(const Voice& voice, int dimension, uint32_t offset, Sink& sink) noexcept
	{
		const uint32_t value = voice.values.at(static_cast<size_t>(dimension));
		switch (dimension)
		{
		case Bend:
			return sink.play(message(Type::PitchBend, voice.member, offset, 0, value));
		case Pressure:
			return sink.play(message(Type::ChannelPressure, voice.member, offset, 0, value));
		default:
			return sink.play(message(Type::Controller, voice.member, offset, g_timbreController, value));
		}
	}

	void MpeOutput::endVoices(uint32_t offset, Sink& sink) noexcept
	{
		std::array<bool, 16> ended{};
		size_t kept = 0;
		for (size_t i = 0; i < m_voiceCount; ++i)
		{
			const Voice voice = m_voices.at(i);
			graph::ProcessEvent off = message(Type::NoteOff, voice.member, offset, voice.key, 0);
			off.velocity = voice.offVelocity;
			if (!voice.ending || !sink.play(off))
			{
				m_voices.at(kept++) = voice;
				continue;
			}
			m_members.at(voice.member) = {++m_offs, voice.key};
			// Whether it had the channel's expression: no later note there.
			const auto later = [this, &voice](size_t at)
			{ return m_voices.at(at).member == voice.member && !m_voices.at(at).ending; };
			bool led = true;
			for (size_t j = i + 1; j < m_voiceCount && led; ++j)
				led = !later(j);
			ended.at(voice.member) = ended.at(voice.member) || led;
		}
		m_voiceCount = kept;
		// The notes that have their channel's expression again.
		for (size_t i = 0; i < m_voiceCount; ++i)
			if (const Voice& voice = m_voices.at(i); ended.at(voice.member) && leads(voice))
				for (const int dimension : {Bend, Pressure, Timbre})
					sendValue(voice, dimension, offset, sink);
	}
}
