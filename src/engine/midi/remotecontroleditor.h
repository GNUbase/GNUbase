// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;
}

// The Remote Control Editor (#194, reference manual pp. 1083-1087, docs/features/remote-control-editor.md): for each
// plugin, layouts that map the controls of a hardware controller type to the plugin's parameters, page by page, with
// the labels, control types and flags of their cells.
namespace gnubase::engine::midi
{
	// Registers remoteControlEditor.get, remoteControlEditor.set and remoteControlEditor.reset.
	void registerRemoteControlEditorCommands(ProjectModel& model, Engine& engine);
}
