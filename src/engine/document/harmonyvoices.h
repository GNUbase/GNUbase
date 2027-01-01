// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Harmony voices from monophonic audio (#184, reference manual pp. 690-691, docs/features/harmony-voices.md).
namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// event.generateHarmonyVoices as a cancellable job, and the internal event.applyHarmonyVoices it finishes with.
	void registerHarmonyVoiceCommands(ProjectModel& model, Engine& engine);
}
