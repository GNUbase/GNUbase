// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/plugins/effectevents.h"

#include "engine/plugins/pluginslot.h"

#include <algorithm>

namespace gnubase::engine::plugins
{
	namespace
	{
		constexpr uint32_t g_messageType = 0xF0000000U;
		constexpr uint32_t g_midi2Voice = 0x40000000U;
		constexpr uint32_t g_registered = 0x20U; // the status nibbles of the two controllers
		constexpr uint32_t g_assignable = 0x30U;
	}

	void convertEffectEvent(const graph::ProcessEvent& event, uint32_t frames, plugin::EventList& out) noexcept
	{
		if (!graph::isParameterController(event))
		{
			convertEvent(event, frames, out, true);
			return;
		}
		plugin::Event converted;
		converted.type = plugin::EventType::Midi2;
		converted.offset = std::min(event.offset, frames - 1);
		converted.output = event.output;
		converted.port = 0;
		converted.channel = event.channel;
		converted.key = -1;
		const uint32_t status =
			event.controllerKind == graph::ProcessEvent::ControllerKind::Registered ? g_registered : g_assignable;
		converted.data[0] = g_midi2Voice | ((status | (event.channel & 0x0FU)) << 16) |
			(((event.parameter >> 7U) & 0x7FU) << 8) | (event.parameter & 0x7FU);
		converted.data[1] = event.value;
		out.push(converted);
	}

	bool toGraphEffectEvent(
		const plugin::Event& event, const plugin::EventList& list, graph::ProcessEvent& out) noexcept
	{
		const uint32_t word = event.data[0];
		const uint32_t status = (word >> 16) & 0xF0U;
		if (event.type != plugin::EventType::Midi2 || (word & g_messageType) != g_midi2Voice ||
			(status != g_registered && status != g_assignable))
			return toGraphEvent(event, list, out);
		out = graph::ProcessEvent();
		out.offset = event.offset;
		out.output = event.output;
		out.type = graph::ProcessEvent::Type::Controller;
		out.controllerKind = status == g_registered ? graph::ProcessEvent::ControllerKind::Registered
													: graph::ProcessEvent::ControllerKind::Assignable;
		out.channel = static_cast<uint8_t>((word >> 16) & 0x0FU);
		out.parameter = (((word >> 8) & 0x7FU) << 7U) | (word & 0x7FU);
		out.value = event.data[1];
		return true;
	}
}
