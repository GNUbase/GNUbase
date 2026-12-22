// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Non-destructive offline processing of clips (#141, docs/features/offline-processing.md): a stack of built-in audio
// processes per clip that renders into a new media file while the original file stays as it is.
#include "engine/time/tempomap.h"

#include <string>

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// clip.addProcess, clip.setProcess, clip.removeProcess and clip.moveProcess as cancellable jobs,
	// clip.makeProcessingPermanent, and the internal clip.applyProcessing the jobs finish with.
	void registerOfflineProcessingCommands(ProjectModel& model, Engine& engine);

	// Whether type is a process this version renders; a project file from a later version can have others.
	bool isOfflineProcessType(const std::string& type);

	// A process's settings JSON text with defaults filled in and checked against audio with channels samples long;
	// throws CommandError when they don't fit. Project loading leaves out a process whose settings it refuses.
	std::string normalizedOfflineSettings(
		const std::string& type, const std::string& settings, int channels, time::Samples length);
}
