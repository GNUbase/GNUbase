// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Bounce Selection (#2871, docs/features/bounce-selection.md): renders selected audio events and audio parts into new
// files, which can take their place.
namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// event.bounce, a cancellable job, and the internal event.finishBounce it ends with.
	void registerBounceCommands(ProjectModel& model, Engine& engine);
}
