// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The mixer Functions menu's items that change channels (#542, docs/features/mixer-window.md, reference manual
// pp. 461-463): mixer.resetChannels (Reset Mixer Channels) and mixer.saveChannels and mixer.loadChannels (Save and
// Load Selected Channels). Scroll to Selected Channel changes no channel: it is view-only, in the UI.
namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	void registerMixerFunctionCommands(ProjectModel& model, Engine& engine);
}
