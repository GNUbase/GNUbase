// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;
}

// Controller surfaces (#193, docs/features/controller-surfaces.md): MIDI controllers that a Lua script describes with
// their controls and mapping pages, whose controls change parameters and run commands and show the values they have.
namespace gnubase::engine::midi
{
	// At most as many as MidiPorts::setControllerSurfaceInputs has room for.
	inline constexpr size_t g_maxControllerSurfaces = 16;

	// Registers the controllerSurface commands. setInputs opens the MIDI input ports of the surfaces (keys
	// backend/in/id, empty for none) for their messages.
	void registerControllerSurfaceCommands(
		ProjectModel& model, Engine& engine, std::function<void(const std::vector<std::string>&)> setInputs);
}
