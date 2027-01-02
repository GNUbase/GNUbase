// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/midi/functions.h"
#include "engine/midi/logical.h"
#include "engine/midi/ruleposition.h"

#include <set>
#include <vector>

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;
}

namespace gnubase::engine::settings
{
	struct Format;
}

namespace gnubase::engine::midi
{
	// What the rule editor found in a part, and the events Copy and the two extracts put into a part of their own
	// (taken out of this one by the extracts).
	struct LogicalResult
	{
		std::set<ObjectId> notes;
		std::set<ObjectId> controllers;
		std::vector<Note> extractedNotes;
		std::vector<Controller> extractedControllers;
	};

	// Applies rules to the notes of MIDI parts, or the selected ones, and, with every note selected, their
	// controllers besides SysEx; select only finds. Type changes between notes and other events, and pitches beyond 0
	// to 127 of notes that stay, are left out; insert gives the copies new ids (newId). Copy and the two extracts hand
	// the events they take to the caller in the result, which puts them into a part of their own; the extracts take
	// them out of this part. position is what the rules' position conditions read, with the part's track loop
	// (ruleposition.h). counters, if given, holds one counter for each of the rules' filter lines, which a last event
	// line reads: the run then goes through the events of the parts in the order they sound (midi.applyRules and
	// midi.findByRules make them, docs/features/midi-rules.md), and goes part by part otherwise. Returns one result for
	// each part, in the parts' order.
	std::vector<LogicalResult> applyLogical(const Project& project, const std::vector<MidiPart*>& parts,
		const NoteSelection& selection, const LogicalRules& rules, LogicalRandom& random, const NewId& newId,
		LogicalPositionContext position, LogicalCounters* counters);

	// Whether the rules count the events, which only a last event line does: then the parts' events go in the order
	// they sound, and other rules cost nothing more.
	bool countsEvents(const LogicalRules& rules);

	// midi-rule-presets.json in the settings folder: the user's rule editor and input transformer presets, the
	// setting midiRules.presets, as a list of {name, rules}. Factory presets aren't in it.
	const settings::Format& logicalPresetsFormat();

	// Registers the rule editor's and the input transformers' commands (#178): midiRules.presets,
	// midiRules.savePreset, midiRules.removePreset, midi.applyRules, midi.findByRules and midi.setInputTransformer.
	void registerLogicalCommands(ProjectModel& model, Engine& engine);
}
