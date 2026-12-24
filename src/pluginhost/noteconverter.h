// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/events.h"
#include "plugin/extensions.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace gnubase::pluginhost
{
	// How a note port with these dialects (NotePortInfo::Dialect bits) gets its notes: as notes if it takes them, else
	// in the dialect it prefers, else in the richest it takes. Notes for a port that names none.
	plugin::NotePortInfo::Dialect noteDialect(uint32_t dialects, plugin::NotePortInfo::Dialect preferred) noexcept;

	// Semitones of MIDI 2.0's per-note pitch bend each way: MPE's default for member channels.
	inline constexpr uint32_t g_perNoteBendRange = 48;

	// Brings a NoteExpression event's value into the range of its common expression (plugin::NoteExpression). A
	// plugin's own expressions have ranges only the plugin knows, so their values stay. False for a value that isn't a
	// finite number, which no plugin should get. Real-time safe.
	bool limitExpression(plugin::Event& event) noexcept;

	// Reads a MIDI 2.0 packet with a per-note pitch bend, over g_perNoteBendRange, or with a registered per-note
	// controller that NoteConverter sends for a common expression (7, 10, 11, 74 and 77) as that expression, addressed
	// by channel and key. False for every other packet, also poly pressure, which is a message of its own in every
	// format. Real-time safe.
	bool expressionFromPacket(const plugin::Event& packet, plugin::Event& expression) noexcept;

	// Turns one note port's events into MIDI for a plugin that takes no notes, for every format's adapter
	// (docs/plugin-api.md, "Events and notes"): MIDI 1.0, MPE's lower zone or MIDI 2.0. Memory is part of the object,
	// so converting is real-time safe.
	//
	// - The voices it holds give a note-off or an expression, which name a note by its id, port, channel or key, their
	//   channel and key in MIDI. A note that starts on a key and channel that already sound ends that voice first,
	//   since MIDI can't tell the two apart.
	// - MIDI 1.0: a note's pressure is poly pressure. Its other expressions would change every note of the channel, so
	//   they are dropped.
	// - MPE: each voice has one of the 15 member channels to itself while there are enough, and its tuning, pressure
	//   and brightness are pitch bend over 48 semitones, channel pressure and CC 74 there. Messages for a whole channel
	//   go to the zone's manager channel, 1.
	// - MIDI 2.0: pressure is poly pressure, tuning is per-note pitch bend over 48 semitones and the other expressions
	//   are registered per-note controllers. MIDI 1.0 messages are scaled up. Registered controller 0/7 sets the bend's
	//   range before the first note on each channel. What is per note in MIDI 2.0 belongs to the key and outlasts the
	//   note, so each note first detaches its key's last one and resets the key's controllers. Notes that come as
	//   MIDI 2.0 packets pass as they are, since their source may have set their controllers ahead of them.
	class NoteConverter
	{
	public:
		static constexpr size_t g_maxVoices = 128;
		// The most events convert() makes of one: a note for each voice, or a zone's setup and a note's start.
		static constexpr size_t g_maxOutputs = g_maxVoices + 8;

		explicit NoteConverter(plugin::NotePortInfo::Dialect dialect) noexcept : m_dialect(dialect) {}

		// [audio] Forgets every voice, as the plugin did. MPE's zone and MIDI 2.0's bend ranges are then set up again.
		void reset() noexcept;

		// [audio] Appends what the plugin gets for a note, expression, MIDI or MIDI 2.0 event; nothing for others.
		void convert(const plugin::Event& event, plugin::EventList& out) noexcept;

	private:
		struct Voice
		{
			int32_t noteId = -1;
			int16_t channel = -1; // as the note-on had them
			int16_t key = -1;
			uint8_t midiChannel = 0;
			uint8_t midiKey = 0;
		};

		// fromPacket: the note came as a MIDI 2.0 packet.
		void noteOn(const plugin::Event& event, plugin::EventList& out, bool fromPacket = false) noexcept;
		void noteOff(const plugin::Event& event, plugin::EventList& out) noexcept;
		void expression(plugin::Event event, plugin::EventList& out) const noexcept;
		void midi1(const plugin::Event& event, plugin::EventList& out) noexcept;
		void midi2(const plugin::Event& event, plugin::EventList& out) noexcept;
		// Ends the voice at the index in the plugin and forgets it.
		void endVoice(size_t index, const plugin::Event& at, double velocity, plugin::EventList& out) noexcept;
		uint8_t memberChannel() noexcept;

		plugin::NotePortInfo::Dialect m_dialect;
		std::array<Voice, g_maxVoices> m_voices{}; // the first m_voiceCount, oldest first
		size_t m_voiceCount = 0;
		std::array<uint32_t, 16> m_lastUse{}; // MPE: when a note last started on each channel
		uint32_t m_uses = 0;
		bool m_zoneSent = false;
		uint32_t m_rangesSent = 0; // MIDI 2.0: a bit for each channel whose per-note bend range is set
	};
}
