// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Tidying up lanes after comping (#2894, docs/features/comping.md): track.cleanUpLanes and track.fromLanes.
namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	void registerLaneCommands(ProjectModel& model, Engine& engine);
}
