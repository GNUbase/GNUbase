// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"

#include <functional>
#include <optional>

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// The load and peak of a slot's plugin, or none while it doesn't process: AudioEngine::slotLoad. A hosted
	// instrument's slot is its channel's id.
	using SlotLoad = std::function<std::optional<Json>(ObjectId slot)>;

	// plugin.performance (#3335, docs/features/performance.md): what each plugin of the project costs, with the names
	// that the performance monitor shows.
	void registerPluginPerformanceCommands(const ProjectModel& model, Engine& engine, SlotLoad load);
}
