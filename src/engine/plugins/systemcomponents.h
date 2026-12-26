// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// Registers the System Component Information window's commands (#117, reference manual pp. 572-574,
	// docs/features/plugin-manager.md): system.components, system.setComponentActive and system.exportComponents. The
	// model must outlive the engine's commands.
	void registerSystemComponentCommands(Engine& engine, const ProjectModel& model);
}
