// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

#include <string>
#include <vector>

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// Each saved definition is JSON text: settings and the project sample rate that gives its range meaning.
	Json exportQueueJson(const std::vector<std::string>& entries);
	std::vector<std::string> exportQueueFromJson(const Json& json);
	void registerExportQueueCommands(ProjectModel& model, Engine& engine);
}
