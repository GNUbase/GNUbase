// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/nudge.h"
#include "engine/document/snap.h"
#include "engine/engine.h"
#include "ui/timeformat.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

// What the key, drum and list editor (ui/keyeditor.h, ui/listeditor.h) share to edit the events of MIDI parts.
namespace gnubase::ui
{
	class EngineBinding;

	// An event of a MIDI part.
	struct MidiEvent
	{
		uint64_t part = 0;
		uint64_t id = 0;
		bool note = true; // or a controller event
	};

	// Which events a command of Edit > Select takes, by their start and end in project ticks and whether they are
	// selected (reference manual p. 1138).
	using EventFilter = std::function<bool(int64_t start, int64_t end, bool selected)>;

	// Of the events in their order, the one that Right Arrow (next) or Left Arrow selects (p. 1137): the one after the
	// last selected, or before the first; without a selection the first or the last. None at the end.
	std::optional<size_t> neighbourOf(const std::vector<bool>& selected, bool next);

	// Copies of events, to be sent with sendCopies: a note.add and a controller.add per part. Each has every field of
	// the project's event but its id and its quantize origin, the original's timing before a quantize, and a step stays
	// one whatever midi.newControllerEvents makes new events; place gives it its part, position and pitch.
	engine::Json copiesOf(const engine::Json& project, const std::vector<MidiEvent>& events,
		const std::function<void(uint64_t& part, engine::Json& event)>& place);
	// Duplicate and Repeat (p. 1141): count copies of the events one after the other behind them, each length ticks
	// after the one before.
	engine::Json repeatsOf(
		const engine::Json& project, const std::vector<MidiEvent>& events, int64_t length, int64_t count);
	// Adds the copies in one undo step and selects them in the editor view.
	void sendCopies(
		EngineBinding& binding, const std::string& editor, const std::string& description, engine::Json commands);

	// The grid of a time format in the project, whose settings at gives as ui::projectTime does.
	engine::SnapGrid gridOf(const engine::Json& project, const TimeContext& time, engine::GridFormat format);
	// The project's primary time format, or else the snap grid's.
	engine::GridFormat primaryFormatOf(const engine::Json& project, const engine::SnapSettings& snap);
	// A step of the nudge grid (pp. 62, 258) at a time, in ticks.
	int64_t nudgeTicks(const engine::Json& project, const TimeContext& time, const engine::SnapSettings& snap,
		const engine::NudgeSettings& nudge, int64_t at);

	// Starts a note on a track's channel as if from its MIDI input (midi.inject), or ends it with velocity 0. Without
	// an audio device or an instrument nothing sounds, which is no error to report. drumSounds: with a drum map on the
	// track the pitch is a sound's own, not an I-note.
	void injectNote(EngineBinding& binding, uint64_t channel, int pitch, int velocity, bool drumSounds);
}
