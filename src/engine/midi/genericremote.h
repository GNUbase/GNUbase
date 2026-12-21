// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <functional>
#include <string>

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;
}

// The generic remote (#194, reference manual pp. 1091-1095, docs/features/generic-remote.md): any MIDI controller
// drives the mixer's parameters and the engine's commands through a global setup of controls and banks of assignments.
namespace gnubase::engine::midi
{
	// Registers genericRemote.setup, genericRemote.set, genericRemote.focus, genericRemote.learn,
	// genericRemote.remoteInput and genericRemote.setParameters. setInput opens the MIDI input port with the given key
	// (backend/in/id, "" for none) for the remote's messages; registering calls it with the saved setup's input.
	void registerGenericRemoteCommands(
		ProjectModel& model, Engine& engine, const std::function<void(const std::string& key)>& setInput);
}
