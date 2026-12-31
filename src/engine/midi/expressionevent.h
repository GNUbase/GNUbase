// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/graph/events.h"
#include "engine/midi/midivalues.h"
#include "plugin/events.h"

#include <cstdint>

namespace gnubase::engine::midi
{
	// The MIDI expression kind of a message as the input assignments name it: a controller (0-127), pitch bend,
	// aftertouch (MpeSetup's) or poly pressure (ExpressionInput::g_polyPressure).
	constexpr plugin::NoteExpression expressionOf(uint8_t message) noexcept
	{
		using Expression = plugin::NoteExpression;
		const uint32_t first =
			plugin::expressionId(message < 128 ? Expression::MidiControlFirst : Expression::MidiPitchBend);
		return static_cast<Expression>(first + (message < 128 ? message : message - 128U));
	}

	// Whether Record MIDI as Note Exp. takes the message (#1515): not the controllers that are no expression of a
	// note, the pedals that hold notes, bank select, data entry with its parameter numbers and the channel mode
	// messages.
	constexpr bool isExpressive(uint8_t message) noexcept
	{
		return message >= 128 ||
			(!graph::holdsNotes(message) && message != 0 && message != 6 && message != 32 && message != 38 &&
				(message < 96 || message > 101) && message < 120);
	}

	// A stored expression as playback and offline MIDI effects receive it: common and the plugin's own expressions
	// as plugin expressions, MIDI kinds as ordinary messages on the note's played channel and, for poly pressure, key.
	inline graph::ProcessEvent expressionEvent(
		uint32_t id, double value, uint8_t channel, uint8_t pitch, uint32_t offset = 0)
	{
		using Expression = plugin::NoteExpression;
		using Type = graph::ProcessEvent::Type;
		graph::ProcessEvent event;
		event.offset = offset;
		event.channel = channel;
		event.key = pitch;
		const uint32_t firstBend = plugin::expressionId(Expression::MidiPitchBend);
		const uint32_t lastControl = plugin::expressionId(Expression::MidiControlLast);
		if (id >= firstBend && id <= lastControl)
		{
			event.value = controllerFromUnit(value);
			if (id == plugin::expressionId(Expression::MidiPitchBend))
			{
				event.type = Type::PitchBend;
				event.key = 0;
			}
			else if (id == plugin::expressionId(Expression::MidiAftertouch))
			{
				event.type = Type::ChannelPressure;
				event.key = 0;
			}
			else if (id == plugin::expressionId(Expression::MidiPolyPressure))
			{
				event.type = Type::PolyPressure;
			}
			else
			{
				event.type = Type::Controller;
				event.key = static_cast<uint8_t>(id - plugin::expressionId(Expression::MidiControlFirst));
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

	inline graph::ProcessEvent expressionEvent(
		plugin::NoteExpression type, double value, uint8_t channel, uint8_t pitch, uint32_t offset = 0)
	{
		return expressionEvent(plugin::expressionId(type), value, channel, pitch, offset);
	}
}
