// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// The empty project that After Export's Create New Project fills (reference manual p. 1485): with the tempo,
	// signatures and setup of project, as project.get has it. Returned the same way.
	Json mixdownProject(const Json& project);

	// mixdown.finishExport, the edit with which an export job takes its files into a project.
	void registerMixdownResultCommand(ProjectModel& model, Engine& engine);
}
