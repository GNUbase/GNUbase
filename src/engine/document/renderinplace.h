// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/schema.h"

#include <map>
#include <string>
#include <vector>

// Render in place and freeze (docs/features/render-in-place.md); the commands are registered by the project model
// (ProjectModel::registerRenderCommands).
namespace gnubase::engine
{
	struct RenderSnapshot;

	// Whether a freeze keeps a channel's monitor and record enable buttons off: a frozen track's channel, whose input
	// would play past its freeze file, and a MIDI channel that plays a frozen instrument track, whose notes the freeze
	// file plays instead (reference manual p. 220: a frozen track's controls are locked).
	bool lockedByFreeze(const Project& project, const Channel& channel);

	// The complete signal path of a channel (reference manual pp. 1472-1473, 1484): the output bus that its output ends
	// in, through groups and child busses, or 0 (an output bus is its own), and the project with the channel soloed
	// alone, so that the bus plays only what the channel plays into it: channels that play into the channel, as send
	// or side-chain sources do, are heard through it alone. Without masterFx the top-level output busses have no
	// settings of their own: 0 dB, no EQ, no strip, no inserts and no automation. leftOutTracks gives the render
	// request's silentTracks and noteTracks: the tracks that don't play into the channel, whose own events aren't in
	// the render, and those of them whose MIDI parts are, as they play an instrument that the channel's audio goes
	// through.
	ObjectId signalPathBus(const Project& project, ObjectId channel);
	Json leftOutTracks(const Project& project, ObjectId channel);
	Project completeSignalPath(Project project, ObjectId channel, bool masterFx);

	// The MIDI output ports that external instruments and MIDI devices are connected to, by their names, from the user
	// settings audio.externalInstruments and midi.devices.
	struct HardwarePorts
	{
		std::map<std::string, std::string> instruments;
		std::map<std::string, std::string> devices;
	};
	HardwarePorts hardwarePorts(const Json& externalInstruments, const Json& midiDevices);

	// For a render of objects, channels or busses: what plays into the MIDI device of an external instrument past its
	// track (reference manual p. 50), by a MIDI track's output, a MIDI send or a drum sound's output, plays to the
	// instrument's track instead, which sends it to the same device. So the render holds it as it holds what plays any
	// other instrument (docs/features/external-hardware.md). Only for the instruments that the render holds. Returns
	// whether it changed the project. live: with it, tracks that are quiet there stay as they are, as an export follows
	// the solo state.
	bool playThroughInstruments(Project& project, const std::vector<ObjectId>& objects, const HardwarePorts& ports,
		const RenderSnapshot* live = nullptr);
}
