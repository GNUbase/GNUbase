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

	// Applies rules to a part's notes, or the selected ones, and, with every note selected, its controllers besides
	// SysEx; select only finds. Type changes between notes and other events, and pitches beyond 0 to 127 of notes
	// that stay, are left out; insert gives the copies new ids (newId). Copy and the two extracts hand the events they
	// take to the caller in the result, which puts them into a part of their own; the extracts take them out of this
	// part. position is what the rules' position conditions read, with the part's track loop (ruleposition.h); counter
	// is how many events the run has tested so far, which grows by each event this part's rules test, so that a last
	// event line counts over every part the caller's run goes through.
	LogicalResult applyLogical(const Project& project, MidiPart& part, const NoteSelection& selection,
		const LogicalRules& rules, LogicalRandom& random, const NewId& newId, LogicalPositionContext position,
		uint64_t& counter);

	// midi-rule-presets.json in the settings folder: the user's rule editor and input transformer presets, the
	// setting midiRules.presets, as a list of {name, rules}. Factory presets aren't in it.
	const settings::Format& logicalPresetsFormat();

	// Registers the rule editor's and the input transformers' commands (#178): midiRules.presets,
	// midiRules.savePreset, midiRules.removePreset, midi.applyRules, midi.findByRules and midi.setInputTransformer.
	void registerLogicalCommands(ProjectModel& model, Engine& engine);
}
