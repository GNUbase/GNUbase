// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

#include <array>
#include <string>

namespace gnubase::engine
{
	class Engine;
}

// Custom names for MIDI controllers (#1870, docs/features/controller-names.md): CC 0-127 and the registered (RPN) and
// assignable (NRPN) controllers 0-16383 (bank * 128 + index) as an instrument or hardware device calls them, saved in
// the user setting midi.controllerNames and with each MIDI device (midi.devices, controllerNames).
namespace gnubase::engine::midi
{
	// The kinds of controllers that have names, as controller.add names the types.
	inline constexpr std::array<const char*, 3> g_controllerNameKinds = {"controller", "registered", "assignable"};

	// The most a kind's numbers go up to.
	int maxControllerNumber(const std::string& kind);

	// The schema of midi.controllerNames and of a device's controllerNames: for each kind an object of names by
	// number, written as a decimal string.
	Json controllerNamesSchema();

	// The name the MIDI specification or the common use gives the controller, such as "Modulation" for CC 1, or empty
	// for those without one.
	std::string standardControllerName(const std::string& kind, int number);

	// The name of a controller: that in deviceNames, the names of a MIDI device (null for none), else that in names,
	// the global ones, else the standard name (unless standard is false), empty if there is none. Both are as
	// controllerNamesSchema has them; a value that isn't such a name is ignored, so that settings from other versions
	// can't break a lookup.
	std::string controllerName(
		const Json& names, const Json* deviceNames, const std::string& kind, int number, bool standard = true);

	// The text a lane's header, the controller menus and lists show for a controller: its name and number, such as
	// "Vibrato (CC 1)" or "Pitch Bend Sensitivity (RPN 0/0)", and only the number, "CC 5" or "NRPN 1/20", without a
	// name.
	std::string controllerLabel(
		const Json& names, const Json* deviceNames, const std::string& kind, int number, bool standard = true);

	// The names of the MIDI device by its name in midi.devices, null if it has none or isn't installed.
	const Json* deviceControllerNames(const Json& devices, const std::string& device);

	// Registers midiController.names, midiController.setName and midiController.resetName.
	void registerControllerNameCommands(Engine& engine);
}
