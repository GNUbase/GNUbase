// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/noteconverter.h"

#include "platform/midi/ump.h"

#include <algorithm>
#include <cmath>

namespace gnubase::pluginhost
{
	namespace
	{
		using Dialect = plugin::NotePortInfo::Dialect;
		using plugin::Event;
		using plugin::EventType;
		using plugin::NoteExpression;

		constexpr uint32_t g_midi2Voice = 0x4U;
		constexpr uint32_t g_midi1Packet = 0x2U; // a MIDI 1.0 channel voice message in a packet

		// A copy of the event that keeps its place, flags and port and says nothing else.
		Event message(const Event& at, EventType type) noexcept
		{
			Event event;
			event.offset = at.offset;
			event.type = type;
			event.flags = at.flags;
			event.port = at.port;
			return event;
		}

		void pushMidi1(const Event& at, uint32_t status, uint32_t channel, uint32_t data1, uint32_t data2,
			plugin::EventList& out) noexcept
		{
			Event event = message(at, EventType::Midi);
			event.data[0] = status | channel | (data1 << 8U) | (data2 << 16U);
			out.push(event);
		}

		void pushMidi2(const Event& at, uint32_t status, uint32_t channel, uint32_t index, uint32_t value,
			plugin::EventList& out) noexcept
		{
			Event event = message(at, EventType::Midi2);
			event.data[0] = (g_midi2Voice << 28U) | ((status | channel) << 16U) | index;
			event.data[1] = value;
			out.push(event);
		}

		// 0-1 as a whole number up to the maximum.
		uint32_t scaled(double value, double maximum) noexcept
		{
			return static_cast<uint32_t>(std::llround(std::clamp(value, 0.0, 1.0) * maximum));
		}

		uint32_t scaled7(double value) noexcept
		{
			return scaled(value, 127.0);
		}

		uint32_t scaled32(double value) noexcept
		{
			return scaled(value, 4294967295.0);
		}

		uint32_t bend32(double semitones) noexcept
		{
			constexpr double center = 2147483648.0;
			return static_cast<uint32_t>(
				std::llround(std::clamp(center + (semitones / g_perNoteBendRange * center), 0.0, 4294967295.0)));
		}

		bool matches(int32_t wanted, int32_t actual) noexcept
		{
			return wanted < 0 || wanted == actual;
		}
	}

	Dialect noteDialect(uint32_t dialects, Dialect preferred) noexcept
	{
		if ((dialects & Dialect::Notes) != 0)
			return Dialect::Notes;
		for (const Dialect dialect : {preferred, Dialect::Midi2, Dialect::MidiMpe, Dialect::Midi})
			if ((dialects & dialect) != 0)
				return dialect;
		return Dialect::Notes;
	}

	bool limitExpression(Event& event) noexcept
	{
		if (!std::isfinite(event.value))
			return false;
		if (event.expression > plugin::expressionId(NoteExpression::Pressure))
			return true;
		switch (static_cast<NoteExpression>(event.expression))
		{
		case NoteExpression::Volume:
			event.value = std::clamp(event.value, 0.0, 4.0);
			break;
		case NoteExpression::Tuning:
			event.value = std::clamp(event.value, -120.0, 120.0);
			break;
		default:
			event.value = std::clamp(event.value, 0.0, 1.0);
			break;
		}
		return true;
	}

	bool expressionFromPacket(const Event& packet, Event& expression) noexcept
	{
		const uint32_t word = packet.data[0];
		if (packet.type != EventType::Midi2 || (word >> 28U) != g_midi2Voice)
			return false;
		const uint32_t status = (word >> 16U) & 0xF0U;
		double value = packet.data[1] / 4294967295.0;
		NoteExpression kind = NoteExpression::Tuning;
		if (status == 0x60U) // per-note pitch bend, centered at 0x80000000
		{
			value = ((packet.data[1] / 2147483648.0) - 1.0) * g_perNoteBendRange;
		}
		else if (status == 0x00U) // registered per-note controller
		{
			switch (word & 0xFFU)
			{
			case 7: // MIDI's volume is the square root of a gain
				kind = NoteExpression::Volume;
				value *= value;
				break;
			case 10:
				kind = NoteExpression::Pan;
				break;
			case 11:
				kind = NoteExpression::Expression;
				break;
			case 74:
				kind = NoteExpression::Brightness;
				break;
			case 77:
				kind = NoteExpression::Vibrato;
				break;
			default:
				return false;
			}
		}
		else
		{
			return false;
		}
		expression = message(packet, EventType::NoteExpression);
		expression.expression = plugin::expressionId(kind);
		expression.channel = static_cast<int16_t>((word >> 16U) & 0x0FU);
		expression.key = static_cast<int16_t>((word >> 8U) & 0x7FU);
		expression.value = value;
		return true;
	}

	void NoteConverter::reset() noexcept
	{
		m_voiceCount = 0;
		m_lastUse.fill(0);
		m_uses = 0;
		m_zoneSent = false;
		m_rangesSent = 0;
	}

	void NoteConverter::convert(const Event& event, plugin::EventList& out) noexcept
	{
		if (event.space != plugin::g_coreEventSpace)
			return;
		if (m_dialect == Dialect::MidiMpe && !m_zoneSent)
		{
			// MPE's configuration message, RPN 6 on the manager channel: a lower zone of all 15 member channels.
			pushMidi1(event, 0xB0, 0, 101, 0, out);
			pushMidi1(event, 0xB0, 0, 100, 6, out);
			pushMidi1(event, 0xB0, 0, 6, 15, out);
			m_zoneSent = true;
		}
		switch (event.type)
		{
		case EventType::NoteOn:
			noteOn(event, out);
			break;
		case EventType::NoteOff:
		case EventType::NoteChoke: // MIDI can't end one voice without its release
			noteOff(event, out);
			break;
		case EventType::NoteExpression:
			expression(event, out);
			break;
		case EventType::Midi:
			midi1(event, out);
			break;
		case EventType::Midi2:
			midi2(event, out);
			break;
		default:
			break;
		}
	}

	void NoteConverter::noteOn(const Event& event, plugin::EventList& out, bool fromPacket) noexcept
	{
		if (event.key < 0 || event.key > 127)
			return;
		Voice voice;
		voice.noteId = event.noteId;
		voice.channel = std::max<int16_t>(event.channel, 0); // MIDI has no note without a channel
		voice.key = event.key;
		voice.midiKey = static_cast<uint8_t>(event.key);
		voice.midiChannel =
			m_dialect == Dialect::MidiMpe ? memberChannel() : static_cast<uint8_t>(voice.channel & 0x0F);
		for (size_t i = 0; i < m_voiceCount; ++i)
		{
			if (m_voices[i].midiChannel == voice.midiChannel && m_voices[i].midiKey == voice.midiKey)
			{
				endVoice(i, event, 0.0, out);
				break; // there is never more than one
			}
		}
		if (m_voiceCount == m_voices.size())
			endVoice(0, event, 0.0, out);
		m_voices[m_voiceCount++] = voice;

		if (m_dialect == Dialect::Midi2)
		{
			if (!fromPacket)
			{
				const uint32_t channelBit = 1U << voice.midiChannel;
				if ((m_rangesSent & channelBit) == 0)
				{
					// Registered controller 0/7, the sensitivity of per-note pitch bend: semitones in the top 7 bits.
					pushMidi2(event, 0x20, voice.midiChannel, 7, g_perNoteBendRange << 25U, out);
					m_rangesSent |= channelBit;
				}
				// Per-note management, detach and reset: the key may still have the expression of its last note, whose
				// release keeps it.
				pushMidi2(event, 0xF0, voice.midiChannel, (uint32_t{voice.midiKey} << 8U) | 3U, 0, out);
			}
			// The orchestral articulation attribute goes along (#1862).
			pushMidi2(event, 0x90, voice.midiChannel,
				(uint32_t{voice.midiKey} << 8U) | plugin::noteAttributeType(event),
				(scaled(event.value, 65535.0) << 16U) | plugin::noteAttributeData(event), out);
			return;
		}
		if (m_dialect == Dialect::MidiMpe)
		{
			// The channel may still have the expression of its last note.
			pushMidi1(event, 0xE0, voice.midiChannel, 0, 64, out);
			pushMidi1(event, 0xD0, voice.midiChannel, 0, 0, out);
			pushMidi1(event, 0xB0, voice.midiChannel, 74, 64, out);
		}
		// Velocity 0 would be a note-off.
		pushMidi1(event, 0x90, voice.midiChannel, voice.midiKey, std::max(scaled7(event.value), 1U), out);
	}

	void NoteConverter::noteOff(const Event& event, plugin::EventList& out) noexcept
	{
		size_t i = 0;
		while (i < m_voiceCount)
		{
			const Voice& voice = m_voices[i];
			if (matches(event.noteId, voice.noteId) && matches(event.channel, voice.channel) &&
				matches(event.key, voice.key))
				endVoice(i, event, event.value, out);
			else
				++i;
		}
	}

	void NoteConverter::endVoice(size_t index, const Event& at, double velocity, plugin::EventList& out) noexcept
	{
		const Voice voice = m_voices[index];
		std::copy(m_voices.begin() + static_cast<std::ptrdiff_t>(index) + 1,
			m_voices.begin() + static_cast<std::ptrdiff_t>(m_voiceCount),
			m_voices.begin() + static_cast<std::ptrdiff_t>(index));
		--m_voiceCount;
		if (m_dialect == Dialect::Midi2)
			pushMidi2(
				at, 0x80, voice.midiChannel, uint32_t{voice.midiKey} << 8U, scaled(velocity, 65535.0) << 16U, out);
		else
			pushMidi1(at, 0x80, voice.midiChannel, voice.midiKey, scaled7(velocity), out);
	}

	uint8_t NoteConverter::memberChannel() noexcept
	{
		std::array<uint32_t, 16> voices{};
		for (size_t i = 0; i < m_voiceCount; ++i)
			++voices[m_voices[i].midiChannel];
		// The one with the fewest voices, and of those the one unused for longest, so that releases can ring out.
		uint8_t best = 1;
		for (uint8_t channel = 2; channel < 16; ++channel)
		{
			if (voices[channel] < voices[best] ||
				(voices[channel] == voices[best] && m_lastUse[channel] < m_lastUse[best]))
				best = channel;
		}
		m_lastUse[best] = ++m_uses;
		return best;
	}

	void NoteConverter::expression(Event event, plugin::EventList& out) const noexcept
	{
		if (event.expression > plugin::expressionId(NoteExpression::Pressure) || !limitExpression(event))
			return; // GNUbase's MIDI expressions, plugins' own, and values that are no numbers
		const auto kind = static_cast<NoteExpression>(event.expression);
		for (size_t i = 0; i < m_voiceCount; ++i)
		{
			const Voice& voice = m_voices[i];
			if (!matches(event.noteId, voice.noteId) || !matches(event.channel, voice.channel) ||
				!matches(event.key, voice.key))
				continue;
			const uint32_t channel = voice.midiChannel;
			const uint32_t key = voice.midiKey;
			if (m_dialect == Dialect::Midi)
			{
				if (kind == NoteExpression::Pressure)
					pushMidi1(event, 0xA0, channel, key, scaled7(event.value), out);
				continue;
			}
			if (m_dialect == Dialect::MidiMpe)
			{
				if (kind == NoteExpression::Tuning)
				{
					const uint32_t bend = bend32(event.value) >> 18U;
					pushMidi1(event, 0xE0, channel, bend & 0x7FU, bend >> 7U, out);
				}
				else if (kind == NoteExpression::Pressure)
				{
					pushMidi1(event, 0xD0, channel, scaled7(event.value), 0, out);
				}
				else if (kind == NoteExpression::Brightness)
				{
					pushMidi1(event, 0xB0, channel, 74, scaled7(event.value), out);
				}
				continue;
			}
			// Registered per-note controllers (status 0) have the numbers of MIDI 1.0's controllers.
			const auto controller = [&](uint32_t number, double value)
			{ pushMidi2(event, 0x00, channel, (key << 8U) | number, scaled32(value), out); };
			switch (kind)
			{
			case NoteExpression::Volume: // MIDI's volume is the square root of a gain, and has none above 1
				controller(7, std::sqrt(std::clamp(event.value, 0.0, 1.0)));
				break;
			case NoteExpression::Pan:
				controller(10, event.value);
				break;
			case NoteExpression::Tuning:
				pushMidi2(event, 0x60, channel, key << 8U, bend32(event.value), out);
				break;
			case NoteExpression::Vibrato:
				controller(77, event.value);
				break;
			case NoteExpression::Expression:
				controller(11, event.value);
				break;
			case NoteExpression::Brightness:
				controller(74, event.value);
				break;
			default:
				pushMidi2(event, 0xA0, channel, key << 8U, scaled32(event.value), out);
				break;
			}
		}
	}

	void NoteConverter::midi1(const Event& event, plugin::EventList& out) noexcept
	{
		const uint32_t status = event.data[0] & 0xF0U;
		const uint32_t channel = event.data[0] & 0x0FU;
		const uint32_t data1 = (event.data[0] >> 8U) & 0x7FU;
		const uint32_t data2 = (event.data[0] >> 16U) & 0x7FU;
		if (status == 0x80U || status == 0x90U || (status == 0xA0U && m_dialect == Dialect::MidiMpe))
		{
			// Notes go the way of the engine's own, so that later events find their voices.
			Event note = message(event, EventType::NoteOff);
			note.channel = static_cast<int16_t>(channel);
			note.key = static_cast<int16_t>(data1);
			note.value = midi::scaleUp(data2, 7, 16) / 65535.0;
			if (status == 0x90U && data2 > 0)
			{
				noteOn(note, out);
			}
			else if (status != 0xA0U)
			{
				noteOff(note, out);
			}
			else
			{
				note.expression = plugin::expressionId(NoteExpression::Pressure);
				expression(note, out);
			}
			return;
		}
		if (m_dialect == Dialect::Midi || (m_dialect == Dialect::MidiMpe && status == 0xF0U))
		{
			out.push(event);
			return;
		}
		if (m_dialect == Dialect::MidiMpe)
		{
			pushMidi1(event, status, 0, data1, data2, out);
			return;
		}
		// ponytail: controllers one by one, so bank selects and (N)RPNs stay controllers instead of becoming a
		// program's bank and MIDI 2.0's registered controllers; collect them per channel if a plugin with only this
		// dialect needs them.
		switch (status)
		{
		case 0xA0U:
		case 0xB0U:
			pushMidi2(event, status, channel, data1 << 8U, midi::scaleUp(data2, 7, 32), out);
			break;
		case 0xC0U:
			pushMidi2(event, status, channel, 0, data1 << 24U, out);
			break;
		case 0xD0U:
			pushMidi2(event, status, channel, 0, midi::scaleUp(data1, 7, 32), out);
			break;
		case 0xE0U:
			pushMidi2(event, status, channel, 0, midi::scaleUp((data2 << 7U) | data1, 14, 32), out);
			break;
		default:
			break; // system messages
		}
	}

	void NoteConverter::midi2(const Event& event, plugin::EventList& out) noexcept
	{
		const uint32_t type = event.data[0] >> 28U;
		if (type == g_midi1Packet)
		{
			Event bytes = message(event, EventType::Midi);
			bytes.data[0] =
				((event.data[0] >> 16U) & 0xFFU) | (event.data[0] & 0xFF00U) | ((event.data[0] & 0xFFU) << 16U);
			midi1(bytes, out);
			return;
		}
		const uint32_t status = (event.data[0] >> 16U) & 0xF0U;
		if (type == g_midi2Voice && (status == 0x80U || status == 0x90U))
		{
			Event note = message(event, status == 0x90U ? EventType::NoteOn : EventType::NoteOff);
			note.channel = static_cast<int16_t>((event.data[0] >> 16U) & 0x0FU);
			note.key = static_cast<int16_t>((event.data[0] >> 8U) & 0x7FU);
			note.value = (event.data[1] >> 16U) / 65535.0;
			note.data[0] = plugin::packNoteAttribute(
				static_cast<uint8_t>(event.data[0] & 0xFFU), static_cast<uint16_t>(event.data[1] & 0xFFFFU));
			if (status == 0x90U)
				noteOn(note, out, true);
			else
				noteOff(note, out);
			return;
		}
		if (m_dialect == Dialect::Midi2)
		{
			out.push(event);
			return;
		}
		if (type != g_midi2Voice)
			return;
		if (Event perNote; expressionFromPacket(event, perNote))
		{
			expression(perNote, out); // on the note's channel in MPE; MIDI 1.0 has no message for these
			return;
		}
		std::array<audio::MidiMessage, 4> messages{};
		const size_t count = midi::decodeMidi2Voice(event.data[0], event.data[1], messages);
		for (size_t i = 0; i < count; ++i)
		{
			Event bytes = message(event, EventType::Midi);
			bytes.data[0] =
				messages[i].bytes[0] | (uint32_t{messages[i].bytes[1]} << 8U) | (uint32_t{messages[i].bytes[2]} << 16U);
			midi1(bytes, out);
		}
	}
}
