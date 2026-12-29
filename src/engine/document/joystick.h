// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;
}

// Joystick input for the surround panner (#194, docs/features/joystick.md, reference manual pp. 831, 1087): the
// connected joysticks that the app reports, each one's Studio Setup switch and the focused track whose surround
// panner the joystick's axes move while its trigger is held.
namespace gnubase::engine
{
	// Registers joystick.list, joystick.devices, joystick.set, joystick.focus and the edit joystick.input.
	void registerJoystickCommands(ProjectModel& model, Engine& engine);
}
