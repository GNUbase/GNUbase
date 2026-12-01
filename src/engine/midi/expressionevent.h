// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/graph/events.h"
#include "engine/midi/midivalues.h"
#include "plugin/events.h"

#include <cstdint>

namespace gnubase::engine::midi
{
	// A stored expression as playback and offline MIDI effects receive it: common expressions as plugin
	// expressions, MIDI kinds as ordinary messages on the note's played channel and, for poly pressure, key.
	inline graph::ProcessEvent expressionEvent(
		plugin::NoteExpression type, double value, uint8_t channel, uint8_t pitch, uint32_t offset = 0)
	{
		using Expression = plugin::NoteExpression;
		using Type = graph::ProcessEvent::Type;
		graph::ProcessEvent event;
		event.offset = offset;
		event.channel = channel;
		event.key = pitch;
		const uint32_t id = plugin::expressionId(type);
		if (id >= plugin::expressionId(Expression::MidiPitchBend) &&
			id <= plugin::expressionId(Expression::MidiControlLast))
		{
			event.value = controllerFromUnit(value);
			switch (type)
			{
			case Expression::MidiPitchBend:
				event.type = Type::PitchBend;
				event.key = 0;
				break;
			case Expression::MidiAftertouch:
				event.type = Type::ChannelPressure;
				event.key = 0;
				break;
			case Expression::MidiPolyPressure:
				event.type = Type::PolyPressure;
				break;
			default:
				event.type = Type::Controller;
				event.key = static_cast<uint8_t>(id - plugin::expressionId(Expression::MidiControlFirst));
				break;
			}
		}
		else
		{
			event.type = Type::NoteExpression;
			event.channel %= 16;
			event.key %= 128;
			event.parameter = id;
			event.parameterValue = value;
		}
		return event;
	}
}
