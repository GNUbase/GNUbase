// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// The channel strip's presets (#3370, reference manual pp. 488-489, docs/features/channel-strip.md): the commands
	// channel.stripPresets, channel.saveStripPreset, channel.removeStripPreset and channel.loadStripPreset.
	void registerStripPresetCommands(ProjectModel& model, Engine& engine);
}
