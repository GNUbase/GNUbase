// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/schema.h"

#include <cstdint>
#include <string>
#include <vector>

// The Scale Assistant (#183, reference manual pp. 661, 671-673, 677-679): docs/features/pitch-editing.md describes
// it. The editor scale and the other settings are view state shared by the sample editor and the MIDI editors.
namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	struct ScaleAssistantState
	{
		bool useEditorScale = false;
		int scaleRoot = 0; // pitch class: 0 is C, 11 is B
		std::string scaleType = "major";
		bool useChordTrack = false;
		// What the chord track contributes: chords, scales, or chordsAndScales, both.
		std::string chordTrackMode = "chordsAndScales";
		bool showScaleNoteGuides = false;
		bool snapPitchEditing = false;
		uint64_t project = 0; // the project it belongs to (ProjectModel::openedRevision)
	};

	// The state as the opened project has it: back to its defaults once another project is opened.
	ScaleAssistantState currentScaleAssistant(const ScaleAssistantState& stored, uint64_t project);

	// The shared settings as editor.get, editor.set and sampleEditor.get take and return them.
	Json scaleAssistantJson(const ScaleAssistantState& state);
	Json scaleAssistantProperties();
	std::vector<std::string> scaleAssistantRequired();

	// Reads the settings given in parameters into state, leaving the others as they are, and sets changed when any
	// differs. Throws CommandError for values that don't fit.
	void applyScaleAssistant(const Json& parameters, ScaleAssistantState& state, bool& changed);

	// Whether the Scale Assistant uses a scale or the chord track.
	bool scaleAssistantActive(const ScaleAssistantState& state);

	// The pitch classes of a scale, 0 to 11, from C, sorted; empty for an unknown scale type.
	std::vector<int> scalePitchClasses(int root, const std::string& type);

	// The pitch closest to pitch whose pitch class is in classes: the lower one on a tie. With relative, the
	// distance in cents of pitch from the semitone nearest to it is kept, as the Pitch Snap Mode's Relative does.
	double snappedPitch(double pitch, const std::vector<int>& classes, bool relative);

	// Suggested scales for pitches: those whose notes hold as many of the pitches as any scale does, the ones that
	// hold all of them first, in the order of the scale types and roots, at most twelve. Each has its root, type and
	// name.
	Json scaleSuggestionsJson(const std::vector<double>& pitches);

	// A stretch of an audio event, in clip frames, with the pitch classes the Scale Assistant allows there.
	struct ScaleGuideSpan
	{
		time::Samples start = 0;
		time::Samples end = 0;
		std::vector<int> notes; // pitch classes, 0 to 11
	};

	// The Scale Assistant's notes over an audio event's clip frames from from to to: the editor scale throughout, or
	// the chord track's chord or scale events, each at its place. Empty while the Scale Assistant uses neither.
	std::vector<ScaleGuideSpan> scaleGuideSpans(const Project& project, const AudioEvent& event,
		const ScaleAssistantState& state, time::Samples from, time::Samples to);

	// scaleAssistant.suggestions (a query).
	void registerScaleAssistantCommands(ProjectModel& model, Engine& engine);
}
