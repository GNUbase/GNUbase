// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;
}

// The Mackie Control protocol's devices (#194, docs/features/mackie-control.md): control surfaces with eight motor
// faders, V-pot encoders and channel buttons that drive the mixer's channels in a channel set of banks of eight, plus
// transport buttons. Several devices (a main unit and extenders) form one continuous surface.
namespace gnubase::engine::midi
{
	// Registers mackieControl.list, .add, .remove, .set, .reset, .select, mackieControl.remoteInput and the edit
	// mackieControl.setChannels. setInputs opens the MIDI input ports of the devices' inputs (keys backend/in/id,
	// empty for none) for the devices' messages; registering calls it with the saved devices' inputs.
	void registerMackieControlCommands(
		ProjectModel& model, Engine& engine, const std::function<void(const std::vector<std::string>&)>& setInputs);
}
