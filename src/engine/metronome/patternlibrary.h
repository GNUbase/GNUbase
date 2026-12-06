// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/metronome/metronomesettings.h"

#include <filesystem>
#include <vector>

namespace gnubase::engine
{
	class Engine;
}

namespace gnubase::engine::metronome
{
	void registerPatternLibrary(Engine& engine);
	// Nonstandard defaults copied into a new empty project, from the library query's validated result.
	std::vector<ClickPattern> patternDefaults(const Json& library);
	// The engine's first project needs the same defaults as project.new. Only used during engine construction.
	bool hasPatternDefaults(const std::filesystem::path& directory);
}
