// SPDX-License-Identifier: GPL-3.0-or-later
// Folder parts in the event display (#2910, reference manual p. 251): what a folder's lane shows of the tracks inside
// it, joined into parts that a press takes as one. A press selects what the part contains, so that the edits of the
// selection (eventediting.cpp) edit all of it. docs/features/folder-tracks.md describes them.
#include "engine/time/tempomap.h"
#include "ui/eventdisplay.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;
	}

	std::vector<const EventDisplay::Shown*> EventDisplay::selectable() const
	{
		std::vector<const Shown*> events;
		events.reserve(m_events.size() + m_hiddenEvents.size());
		for (const std::vector<Shown>* list : {&m_events, &m_hiddenEvents})
			for (const Shown& shown : *list)
				events.push_back(&shown);
		return events;
	}

	std::vector<const EventDisplay::Shown*> EventDisplay::selectedEvents() const
	{
		std::vector<const Shown*> events = selectable();
		events.erase(std::remove_if(events.begin(), events.end(), [this](const Shown* shown)
						 { return !std::binary_search(m_selection.begin(), m_selection.end(), shown->id); }),
			events.end());
		return events;
	}

	std::vector<uint64_t> EventDisplay::withoutVideo(std::vector<uint64_t> events) const
	{
		std::set<uint64_t> videos;
		for (const std::vector<Shown>* list : {&m_events, &m_hiddenEvents})
			for (const Shown& shown : *list)
				if (shown.video)
					videos.insert(shown.id);
		events.erase(
			std::remove_if(events.begin(), events.end(), [&videos](uint64_t id) { return videos.count(id) != 0; }),
			events.end());
		return events;
	}

	const EventDisplay::FolderPart* EventDisplay::folderPartAt(double x, double y) const
	{
		const std::optional<size_t> lane = visibleLaneAt(y);
		if (!lane)
			return nullptr;
		const double time = m_view.start + (x * m_view.scale);
		const auto found = std::find_if(m_folderParts.begin(), m_folderParts.end(), [lane, time](const FolderPart& part)
			{ return part.lane == *lane && time >= part.start && time < part.end; });
		return found == m_folderParts.end() ? nullptr : &*found;
	}

	EventDisplay::Shown EventDisplay::asEvent(const FolderPart& part)
	{
		Shown shown;
		shown.lane = part.lane;
		shown.start = part.start;
		shown.end = part.end;
		return shown;
	}

	std::vector<uint64_t> EventDisplay::pressedEvents() const
	{
		return m_pressedPart.empty() ? std::vector<uint64_t>{m_dragEvent} : m_pressedPart;
	}

	bool EventDisplay::pressedSelected() const
	{
		const std::vector<uint64_t> events = pressedEvents();
		return std::includes(m_selection.begin(), m_selection.end(), events.begin(), events.end());
	}

	std::optional<EventDisplay::Shown> EventDisplay::pressedEvent() const
	{
		const std::vector<uint64_t> events = pressedEvents();
		std::optional<Shown> pressed;
		for (const Shown* shown : selectable())
		{
			if (!std::binary_search(events.begin(), events.end(), shown->id))
				continue;
			if (m_pressedPart.empty())
				return *shown;
			if (!pressed)
			{
				pressed.emplace();
				pressed->start = shown->start;
			}
			pressed->start = std::min(pressed->start, shown->start);
			pressed->end = std::max(pressed->end, shown->end);
		}
		return pressed;
	}

	bool EventDisplay::folderPartDown(double x, double y, bool add)
	{
		const FolderPart* part = folderPartAt(x, y);
		if (part == nullptr)
			return false;
		m_pressedPart = part->events;
		m_dragEvent = 0;
		const int edge = cornerEdgeAt(asEvent(*part), x, y);
		// Slip Event Content (p. 273), as on an event.
		const bool slips = edge == 0 && modifiers("select.slipContent");
		m_resizeFrom = edge < 0 || slips ? part->start : part->end;
		const bool toolModifier = pressModifier(edge != 0);
		const bool selected = pressedSelected();
		m_drag = Drag::Events;
		if (add && !toolModifier)
		{
			// Ctrl or Shift and a click adds the part to the selection or, released without moving, takes it out.
			m_dragToggles = selected;
			if (!selected)
			{
				std::vector<uint64_t> events = m_selection;
				events.insert(events.end(), m_pressedPart.begin(), m_pressedPart.end());
				select(std::move(events));
			}
			return true;
		}
		m_clickToggles = add && !modifiers("select.setCursorPosition") && !modifiers("select.splitEvent");
		if (edge != 0)
			m_drag = edge < 0 ? Drag::ResizeStart : Drag::ResizeEnd;
		else if (slips)
			m_drag = Drag::Slip;
		if (!selected && !m_clickToggles)
			select(pressedEvents());
		else if (selected && !add)
			++m_selectionsMade;
		return true;
	}

	void EventDisplay::folderPartClick(double seconds)
	{
		const std::vector<uint64_t> events = pressedEvents();
		const std::optional<Shown> pressed = pressedEvent();
		if (!pressed)
			return;
		if (m_pressTool == Tool::Mute)
		{
			// Unmutes a part whose events are all muted. Video events can't be muted (#198).
			const std::vector<uint64_t> muteable = withoutVideo(events);
			if (muteable.empty())
				return;
			bool muted = true;
			for (const Shown* shown : selectable())
				muted = muted && (shown->mute || !std::binary_search(muteable.begin(), muteable.end(), shown->id));
			edit("event.set", {{"events", muteable}, {"mute", !muted}});
		}
		else if (m_pressTool == Tool::Color)
		{
			colorClick(events);
		}
		else if (m_pressTool == Tool::Erase)
		{
			// With Delete Later Events the folder parts after it go too, as on a track (reference manual p. 255).
			std::vector<uint64_t> erased = events;
			const auto own = std::find_if(m_folderParts.begin(), m_folderParts.end(),
				[&events](const FolderPart& part) { return part.events == events; });
			if (own != m_folderParts.end() && modifiers("erase.deleteLaterEvents"))
				for (const FolderPart& part : m_folderParts)
					if (part.lane == own->lane && part.start > own->start)
						erased.insert(erased.end(), part.events.begin(), part.events.end());
			edit("event.remove", {{"events", erased}});
		}
		else if (m_pressTool == Tool::Split)
		{
			// Snapped; Split Repeated cuts it into pieces that long (reference manual p. 269).
			const int64_t at = time::toSamples(snapAt(seconds, std::nullopt), m_time.tempo, m_time.sampleRate);
			const int64_t start = samples(pressed->start);
			const int64_t end = samples(pressed->end);
			if (at <= start || at >= end)
				return;
			Json positions = Json::array({at});
			if (modifiers("split.splitRepeated"))
				for (int64_t next = at + (at - start); next < end; next += at - start)
					positions.push_back(next);
			edit("event.split",
				{{"events", events}, {"positions", std::move(positions)}, {"zeroCrossing", m_snap.zeroCrossing}});
		}
	}

	void EventDisplay::openFolderPart(const FolderPart& part)
	{
		// What of a kind it contains, in the project's order.
		const auto contained = [this, &part](const char* kind)
		{
			std::vector<uint64_t> found;
			for (const Json& item : m_project.value(kind, Json::array()))
				if (const auto id = item.at("id").get<uint64_t>();
					std::binary_search(part.events.begin(), part.events.end(), id))
					found.push_back(id);
			return found;
		};
		// An editor shows several parts of one kind: the MIDI parts, or without any the audio parts. The sample editor
		// shows one audio event.
		std::vector<uint64_t> parts = contained("midiParts");
		if (parts.empty())
			parts = contained("audioParts");
		if (const std::vector<uint64_t> audio = contained("audioEvents"); !audio.empty())
		{
			if (m_openSampleEditor)
				m_openSampleEditor(audio.front());
			else
				m_binding.send("sampleEditor.open", {{"event", audio.front()}});
		}
		if (parts.empty())
			return;
		if (m_openEditor)
			m_openEditor(parts);
		else
			m_binding.send("editor.open", {{"editor", "window"}, {"parts", parts}});
	}
}
