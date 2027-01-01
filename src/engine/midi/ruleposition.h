// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/midi/logical.h"
#include "engine/schema.h"

#include <cstdint>

namespace gnubase::engine
{
	struct Project;

	using ObjectId = uint64_t;

	namespace midi
	{
		// What the position conditions of the rule editors need (#3375, reference manual pp. 1414-1415, 1436): the
		// project's tempo, signatures, sample rate and frame rate, and where the transport is. transport is a
		// transport.get result; marker is the cycle marker whose zone insideSelectedMarker tests, or 0. Command thread.
		LogicalPositionContext rulePositionContext(const Project& project, const Json& transport, ObjectId marker);

		// The track loop that holds the part, if one does: a track's loop covers the parts it lists. part is a MIDI
		// part or an audio part, or 0 for none. Command thread.
		void setRuleTrackLoop(const Project& project, ObjectId part, LogicalPositionContext& context);
	}
}
