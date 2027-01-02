// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// The channel strip's and the equalizer's presets (#3370, reference manual pp. 481, 488-489,
	// docs/features/channel-strip.md): the commands channel.stripPresets, channel.saveStripPreset,
	// channel.removeStripPreset and channel.loadStripPreset, and the same with Eq.
	void registerStripPresetCommands(ProjectModel& model, Engine& engine);
}
