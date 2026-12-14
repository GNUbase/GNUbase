// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/schema.h"

#include <string>
#include <vector>

// What the mixers hide (#106, docs/features/mixer-window.md): the lower zone's mixer and the mixer windows each have
// their channel visibility and channel type filter, kept in the project as settings, not as undo steps.
namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// The mixer type of a channel (g_mixerChannelTypes) of the project: a bus's direction, or its track's type, where a
	// folder's group channel is a group channel. Empty for an id that is neither a channel nor a bus.
	std::string mixerChannelType(const Project& project, ObjectId id);

	// A mixer's view as mixer.get returns it: {mixer, hidden, hiddenTypes}, without the channels that are gone.
	Json mixerViewJson(const Project& project, const std::string& mixer);

	// A visibility change of the mixer from the view before (Undo Visibility Change, reference manual p. 457): kept
	// as its last of up to 10, and nothing to redo any more. Also for the views that follow the track list (#542).
	void recordMixerView(Project& project, const std::string& mixer, const MixerView& before);

	// Link Mixer Windows (reference manual p. 462): the windows linked to source take what it shares, what it hides,
	// its filter and its fader section's zoom, each as a visibility change of its own. Returns the windows whose view
	// changed. Also for the synced window's track list changes (#542).
	std::vector<std::string> shareLinkedView(Project& project, const std::string& source);

	// mixer.get and mixer.set, and the track visibility's commands (trackvisibility.h).
	void registerMixerCommands(ProjectModel& model, Engine& engine);
}
