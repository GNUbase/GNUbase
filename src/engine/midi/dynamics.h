// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/document/serialize.h"

#include <optional>
#include <string>

// The dynamics symbols on the controller lanes and a track's dynamics mapping (#737, reference manual pp. 1177-1179):
// docs/features/controller-lanes.md describes them.
namespace gnubase::engine::midi
{
	// A dynamics event's symbol, pppp (0) to ffff (g_dynamicsSymbols - 1), as controller.add names it.
	const char* dynamicsName(size_t symbol);
	std::optional<uint16_t> dynamicsFromName(const std::string& name);

	// A mapping as project.get lists it and track.set takes it: changes gives the fields that change, whose values are
	// checked: std::invalid_argument names the field that is out of range.
	Json dynamicsMappingJson(const DynamicsMapping& mapping);
	Json dynamicsLevelsJson(const DynamicsLevels& levels);
	DynamicsMapping changedDynamicsMapping(DynamicsMapping mapping, const Json& changes);

	// The part as it plays through its track's dynamics mapping, or nothing if it plays as it is: the mapping is off
	// or the part has no dynamics that play. Each symbol holds until the part's next one. The velocities of the notes
	// that start in it change by its percentage, the volume goes out as a control change or, as note expression, on
	// the notes, and the controller as a control change; the dynamics events themselves are gone. The control changes
	// go on the MIDI channels of the part's notes, since dynamics have none.
	std::optional<MidiPart> playedDynamics(const Project& project, const MidiPart& part);
}
