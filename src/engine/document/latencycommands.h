// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"

#include <cstdint>

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// What latency constraining does with a plugin in a slot of a channel on a live path (reference manual p. 994):
	// a plugin with a low-latency mode gets it turned on, so its latency drops; one without, or that refused it
	// (hasLowLatency false for both), is turned off, so its latency doesn't delay the live path. A plugin whose latency
	// is at or below the threshold (in samples) is left as it is, and so is one already in its low-latency mode, even
	// if that still reports more than the threshold: it keeps playing (p. 499: such a plugin gets its mode switched on,
	// not turned off).
	enum class Constrained : uint8_t
	{
		Keep,
		LowLatency,
		Off,
	};

	Constrained constrainDecision(uint32_t latency, uint32_t threshold, bool hasLowLatency, bool alreadyLowLatency);

	// The channel latency overview (#119, reference manual pp. 498-499, docs/features/latency-and-monitoring.md):
	// channel.latency reads the latency each of a channel's insert slots, strip modules and panner adds.
	void registerLatencyCommands(ProjectModel& model, Engine& engine);
}
