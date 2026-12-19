// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/graph/events.h"
#include "plugin/events.h"

#include <cstdint>

namespace gnubase::engine::plugins
{
	// convertEvent for a MIDI effect's note port (midi2 set), which also takes a registered or assignable controller as
	// one MIDI 2.0 packet of its own (message type 4, status 2 or 3; #737), where convertEvent has only its control
	// changes. Real-time safe.
	void convertEffectEvent(const graph::ProcessEvent& event, uint32_t frames, plugin::EventList& out) noexcept;

	// toGraphEvent that also reads those packets back as registered and assignable controllers. Real-time safe.
	bool toGraphEffectEvent(
		const plugin::Event& event, const plugin::EventList& list, graph::ProcessEvent& out) noexcept;
}
