// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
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
	// When mackieControl.refresh has to run: never, while the project cursor moves, or all the time.
	enum class RemoteDisplay : uint8_t
	{
		Off,
		Position,
		Always,
	};

	// Registers mackieControl.list, .add, .remove, .set, .reset, .select, .remoteInput, .refresh and the edit
	// mackieControl.setChannels. openInputs opens the MIDI input ports of the devices' inputs (keys backend/in/id,
	// empty for none) for the devices' messages; registering calls it with the saved devices' inputs. setDisplay says
	// when to run mackieControl.refresh from now on.
	void registerMackieControlCommands(ProjectModel& model, Engine& engine,
		const std::function<void(const std::vector<std::string>&)>& openInputs,
		const std::function<void(RemoteDisplay)>& setDisplay);
}
