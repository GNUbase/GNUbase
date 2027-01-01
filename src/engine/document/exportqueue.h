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
	// Project::lastExport of a saved project; empty for none or one that can't be read.
	std::string lastExportFromJson(const Json& json, double projectRate);
	void registerExportQueueCommands(ProjectModel& model, Engine& engine);
}
