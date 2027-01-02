// SPDX-License-Identifier: GPL-3.0-or-later
// The comp tool in the event display (#3371, reference manual pp. 228-229) and the handle at a take's lower border that
// brings it to the front with the object selection tool. docs/features/comping.md describes them. A drag on a lane and
// what takes moved or sized share with every tool are in eventtools.cpp and eventediting.cpp.
#include "ui/eventdisplay.h"
#include "ui/widgets.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		// The handle in the middle of a take's lower border, in dp: to either side of the middle, and up.
		constexpr double g_handleSide = 8.0;
		constexpr double g_handleHeight = 12.0;

		Rml::Property dp(double value)
		{
			return {static_cast<float>(value), Rml::Unit::DP};
		}
	}

	bool EventDisplay::ownLane(size_t lane) const
	{
		return m_laneAutomation[lane] == 0 && m_laneTakes[lane] < 0;
	}

	std::vector<uint64_t> EventDisplay::takesWith(const Shown& take) const
	{
		const auto same = [this](double a, double b) { return std::abs(samples(a) - samples(b)) <= 3; };
		std::vector<uint64_t> takes = {take.id};
		for (const Shown& shown : m_events)
			if (shown.track == take.track && ownLane(shown.lane) && shown.id != take.id &&
				m_locked.count(shown.id) == 0 && same(shown.start, take.start) && same(shown.end, take.end))
				takes.push_back(shown.id);
		return takes;
	}

	bool EventDisplay::compDown(double x, double y)
	{
		const std::optional<size_t> lane = visibleLaneAt(y);
		const Shown* shown = eventAt(x, y);
		// Shift and a click selects a take.
		if (m_pressed == "shift")
		{
			if (shown != nullptr || !m_pressedPart.empty())
				select(pressedEvents());
			return true;
		}
		// Ctrl/Cmd auditions from the click on while the button is held: the comp on the track's lane, and on a lane
		// the take there. Auditioning MIDI waits, as with the play tool.
		if (m_pressed == "ctrl")
		{
			if (!lane || m_laneTypes[*lane] != "audio" || (!ownLane(*lane) && (shown == nullptr || !shown->audio)))
				return true;
			m_auditioned = m_laneTracks[*lane];
			Json parameters = {{"track", m_auditioned},
				{"position", std::max<int64_t>(0, samples(m_view.start + (x * m_view.scale)))}};
			if (!ownLane(*lane))
				parameters["events"] = {shown->id};
			m_drag = Drag::Play;
			m_binding.send("audition.start", std::move(parameters));
			return true;
		}
		const int edge = shown != nullptr && ownLane(shown->lane) ? edgeAt(*shown, x) : 0;
		if (compSlips(m_pressed))
		{
			if (shown == nullptr)
				return true;
			m_drag = Drag::Slip;
			m_resizeFrom = shown->start;
		}
		else if (shown == nullptr || !ownLane(shown->lane) || modifiers("select.splitEvent"))
		{
			m_drag = Drag::Comp; // a click, or a drag on a lane that comps the range
			return true;
		}
		else if (edge != 0)
		{
			m_drag = edge < 0 ? Drag::ResizeStart : Drag::ResizeEnd;
			m_resizeFrom = edge < 0 ? shown->start : shown->end;
		}
		else
		{
			m_drag = Drag::Events;
		}
		m_compTakes = takesWith(*shown); // selected once the drag starts
		return true;
	}

	bool EventDisplay::compSlips(const std::string& keys) const
	{
		return keys == "alt+shift" || modifiers("select.slipContent", keys);
	}

	void EventDisplay::compClick(double x)
	{
		const std::optional<size_t> lane = visibleLaneAt(m_pressY);
		if (!lane)
			return;
		// Alt and a click splits every take there, snapped.
		if (modifiers("select.splitEvent"))
		{
			const int64_t at = time::toSamples(
				snapAt(m_view.start + (x * m_view.scale), std::nullopt), m_time.tempo, m_time.sampleRate);
			if (eventAt(x, m_pressY) != nullptr)
				edit("range.split", {{"tracks", {m_laneTracks[*lane]}}, {"start", at}, {"end", at}});
			return;
		}
		const auto pressed = std::find_if(m_events.begin(), m_events.end(),
			[this, &lane](const Shown& shown) { return shown.id == m_dragEvent && shown.lane == *lane; });
		if (pressed != m_events.end())
			bringTakeToFront(*pressed);
	}

	void EventDisplay::bringTakeToFront(const Shown& take)
	{
		if (take.video) // video events don't stack (#198)
			return;
		// On a lane, a click on a take that is in front already sends it back.
		if (!ownLane(take.lane))
		{
			bool overlaps = false; // another take
			bool inFront = !take.mute;
			for (const Shown& other : m_events)
			{
				if (other.track != take.track || other.midi != take.midi || ownLane(other.lane) ||
					other.lane == take.lane || other.start >= take.end || other.end <= take.start)
					continue;
				overlaps = true;
				inFront = inFront && (take.midi ? other.mute : other.place < take.place);
			}
			if (overlaps && inFront)
			{
				if (take.midi)
					edit("event.set", {{"events", {take.id}}, {"mute", true}});
				else
					edit("event.toBack", {{"events", {take.id}}});
				return;
			}
		}
		edit("event.toFront", {{"events", {take.id}}});
	}

	std::string EventDisplay::compPointer(double x, double y, const std::string& keys) const
	{
		const Shown* shown = eventAt(x, y);
		if (keys == "ctrl")
			return toolName(Tool::Play);
		if (shown == nullptr || keys == "shift")
			return toolName(Tool::Comp);
		if (compSlips(keys))
			return "resize";
		if (modifiers("select.splitEvent", keys))
			return toolName(Tool::Split);
		return ownLane(shown->lane) && edgeAt(*shown, x) != 0 ? "resize" : toolName(Tool::Comp);
	}

	const EventDisplay::Shown* EventDisplay::takeHandleAt(double x, double y) const
	{
		const Shown* take = eventAt(x, y);
		if (take == nullptr || m_laneTops[take->lane + 1] - m_view.top - y > g_handleHeight)
			return nullptr;
		const double middle = (((take->start + take->end) / 2.0) - m_view.start) / m_view.scale;
		return std::abs(x - middle) <= g_handleSide && hasTakeHandle(*take) ? take : nullptr;
	}

	bool EventDisplay::hasTakeHandle(const Shown& take) const
	{
		if (take.video || (take.end - take.start) / m_view.scale < 6.0 * g_handleSide)
			return false;
		// On its track's lane, where it is one of several (reference manual p. 226).
		const double middle = (take.start + take.end) / 2.0;
		return !ownLane(take.lane) ||
			std::any_of(m_events.begin(), m_events.end(),
				[&take, middle](const Shown& other)
				{
					return other.id != take.id && other.lane == take.lane && other.start <= middle &&
						middle < other.end;
				});
	}

	void EventDisplay::showTakeHandle()
	{
		const Shown* take =
			m_mouse && m_drag == Drag::None && m_held.empty() && toolAt(m_mouse->second) == Tool::ObjectSelection
			? eventAt(m_mouse->first, m_mouse->second)
			: nullptr;
		const bool shown = take != nullptr && hasTakeHandle(*take);
		m_takeHandleMark->SetClass("shown", shown);
		if (!shown)
			return;
		// Over the middle of the take's lower border.
		const double middle = (((take->start + take->end) / 2.0) - m_view.start) / m_view.scale;
		m_takeHandleMark->SetProperty(Rml::PropertyId::Left, dp(middle - g_handleSide));
		m_takeHandleMark->SetProperty(
			Rml::PropertyId::Top, dp(m_laneTops[take->lane + 1] - m_view.top - g_handleHeight));
	}

	void EventDisplay::takeHandleClick()
	{
		const Shown* take = takeHandleAt(m_pressX, m_pressY);
		if (take == nullptr)
			return;
		if (!ownLane(take->lane))
		{
			bringTakeToFront(*take);
			return;
		}
		Rml::Element* menu = m_document->GetElementById("to-front-menu");
		if (menu != nullptr && fillToFrontMenu(*menu, m_pressX, m_pressY))
			openMenu(*menu,
				{m_lanes->GetAbsoluteLeft() + static_cast<float>(m_pressX * dpRatio()),
					m_lanes->GetAbsoluteTop() + static_cast<float>(m_pressY * dpRatio())});
	}
}
