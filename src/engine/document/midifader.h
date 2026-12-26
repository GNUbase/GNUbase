// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/schema.h"

#include <optional>

namespace gnubase::engine
{
	// A MIDI channel's volume or pan as a remote control moves and shows it (#3084). They are MIDI controllers (0 to
	// 127) that channel.set changes, not parameters: parameter.list names what automation lanes can have, and theirs
	// are the lanes of CC 7 and CC 10.
	struct MidiFader
	{
		const char* key = nullptr; // channel.set's
		std::optional<int> Channel::* value = nullptr;
		int unset = 0; // what the control shows while the channel sends none

		int of(const Channel& channel) const { return (channel.*value).value_or(unset); }
	};
	inline constexpr int g_midiFaderMaximum = 127;
	inline constexpr int g_midiFaderCenter = 64;

	// The one that a parameter target names on the channel; nullopt for another target or a channel that isn't MIDI.
	inline std::optional<MidiFader> midiFader(const Project& project, const Channel& channel, const Json& target)
	{
		const auto track = project.trackById.find(channel.track);
		if (track == project.trackById.end() || track->second.type != TrackType::Midi)
			return std::nullopt;
		if (target == Json{{"type", "volume"}})
			return MidiFader{"midiVolume", &Channel::midiVolume, g_midiFaderMaximum};
		if (target == Json{{"type", "pan"}})
			return MidiFader{"midiPan", &Channel::midiPan, g_midiFaderCenter};
		return std::nullopt;
	}
}
