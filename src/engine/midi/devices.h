// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"

#include <map>
#include <string>

namespace gnubase::engine
{
	class Engine;
}

// MIDI devices (#136, reference manual pp. 1108-1114, docs/features/midi-devices.md): representations of external
// instruments with their patches by name, kept in the user setting midi.devices.
namespace gnubase::engine::midi
{
	// The schema of midi.devices: devices by name, each with banks of patches ({name, program, bank, folder}).
	Json devicesSchema();

	// The output ports of the installed MIDI devices that have one, by device name, from midi.devices: a MIDI track
	// that names a device with an output plays there when it has no instrument or port of its own.
	std::map<std::string, std::string> deviceOutputs(const Json& devices);

	// Registers midiDevice.install, midiDevice.set, midiDevice.import and midiDevice.remove, which change
	// midi.devices, and midiDevice.export and midiDevice.readSetup for MIDI device setup files.
	void registerDeviceCommands(Engine& engine);
}
