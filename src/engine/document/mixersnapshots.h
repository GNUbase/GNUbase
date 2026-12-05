// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Mixer snapshots (#542, docs/features/mixer-snapshots.md): mixer.saveSnapshot, mixer.updateSnapshot,
// mixer.setSnapshot, mixer.recallSnapshot and mixer.snapshots.
namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	void registerMixerSnapshotCommands(ProjectModel& model, Engine& engine);
}
