// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/midifilter.h"

#include <algorithm>
#include <cstddef>
#include <string>

namespace gnubase::engine
{
	using EventType = graph::ProcessEvent::Type;

	MidiFilter MidiFilter::fromJson(const Json& json)
	{
		MidiFilter filter;
		for (const Json& type : json.value("types", Json::array()))
		{
			const auto index = static_cast<size_t>(
				std::find(g_midiFilterTypes.begin(), g_midiFilterTypes.end(), type.get<std::string>()) -
				g_midiFilterTypes.begin());
			if (index == 0)
				filter.types.set(static_cast<size_t>(EventType::NoteOn)).set(static_cast<size_t>(EventType::NoteOff));
			else if (index < g_midiFilterTypes.size())
				filter.types.set(index + 1);
		}
		for (const Json& channel : json.value("channels", Json::array()))
			if (const int number = channel.get<int>(); number >= 1 && number <= 16)
				filter.channels.set(static_cast<size_t>(number - 1));
		for (const Json& controller : json.value("controllers", Json::array()))
			if (const int number = controller.get<int>(); number >= 0 && number < 128)
				filter.controllers.set(static_cast<size_t>(number));
		return filter;
	}

	bool MidiFilter::passes(const graph::ProcessEvent& event) const noexcept
	{
		// Note expression is no MIDI message type: only its channel filters it. SysEx has no channel.
		const auto type = static_cast<size_t>(event.type);
		return (type >= types.size() || !types[type]) &&
			(event.type == EventType::SysEx || !channels[event.channel % 16U]) &&
			(event.type != EventType::Controller || !controllers[event.key % 128U]);
	}
}
