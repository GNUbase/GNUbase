// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/schema.h"

#include <vector>

// Tidying up lanes after comping (#2894, docs/features/comping.md): track.cleanUpLanes, track.fromLanes and
// track.moveLanes.
namespace gnubase::engine
{
	class CommandContext;
	class Engine;
	class ProjectModel;

	// Delete Overlaps for takes on several lanes (reference manual p. 227): puts audio events of one track, or of one
	// audio part, onto the first of their lanes and removes what the others of them in front hide. Returns {events:
	// those changed and new, removed}.
	Json mergeLanes(
		ProjectModel& model, Project& project, const std::vector<ObjectId>& events, CommandContext& context);
	void registerLaneCommands(ProjectModel& model, Engine& engine);
}
