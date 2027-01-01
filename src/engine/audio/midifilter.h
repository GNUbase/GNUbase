// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/graph/events.h"
#include "engine/schema.h"

#include <array>
#include <bitset>

namespace gnubase::engine
{
	// The MIDI messages that MIDI recording or MIDI thru leaves out (the user settings midi.recordFilter and
	// midi.thruFilter, reference manual p. 1613): by type, by MIDI channel and by controller number.
	struct MidiFilter
	{
		std::bitset<10> types;    // by graph::ProcessEvent::Type
		std::bitset<16> channels; // by MIDI channel, 0-15
		std::bitset<128> controllers;

		// From midi.recordFilter: {types: [...], channels: [1-16, ...], controllers: [0-127, ...]}.
		static MidiFilter fromJson(const Json& json);
		bool passes(const graph::ProcessEvent& event) const noexcept;
		bool operator==(const MidiFilter& other) const
		{
			return types == other.types && channels == other.channels && controllers == other.controllers;
		}
	};

	// The type names of the filters, by graph::ProcessEvent::Type; note-ons and note-offs are both notes.
	inline constexpr std::array<const char*, 7> g_midiFilterTypes = {
		"notes", "controllers", "pitchBend", "channelPressure", "polyPressure", "programs", "sysEx"};
}
