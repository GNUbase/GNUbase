// SPDX-License-Identifier: GPL-3.0-or-later
// Editing parts and events in the event display (#85, reference manual pp. 245-277): the selection, the mouse
// gestures of the object selection tool and the edit commands, all sent to the engine as event.* commands.
// docs/features/parts-and-events.md describes them.
#include "engine/time/tempomap.h"
#include "platform/log.h"
#include "ui/eventdisplay.h"
#include "ui/localization.h"
#include "ui/widgets.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/Property.h>
#include <RmlUi/Core/SystemInterface.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		constexpr double g_edge = 6.0; // dp at an event's left and right edge that resize it at its lower corner
		constexpr double g_dragThreshold = 3.0; // dp the mouse moves before a press becomes a drag
		constexpr double g_magnet = 8.0;        // dp from which events, markers and the cursor attract
		constexpr double g_minGridWidth = 12.0; // dp: adapt to zoom's finest note value is at least this wide
		// Lanes this high repeat events by dragging (reference manual p. 271: at least two rows): twice a track's
		// height, as GNUbase has track heights in dp, not rows.
		constexpr double g_repeatHeight = 2.0 * g_trackHeight;
		constexpr int g_maxRepeats = 1000; // as the Repeat Events dialog

		bool held(Rml::Event& event, const char* key)
		{
			return event.GetParameter<int>(key, 0) != 0;
		}

		// Modifiers as the user setting ui.toolModifiers writes them: ctrl (Ctrl, Cmd on macOS), alt and shift,
		// joined with +.
		std::string joinedKeys(bool ctrl, bool alt, bool shift)
		{
			std::string keys;
			const auto add = [&keys](bool on, const char* key)
			{
				if (on)
					keys += (keys.empty() ? "" : "+") + std::string(key);
			};
			add(ctrl, "ctrl");
			add(alt, "alt");
			add(shift, "shift");
			return keys;
		}

		// The modifier a key is for joinedKeys: 1 Ctrl (also Cmd, Meta and Win), 2 Alt, 3 Shift, 0 for other keys.
		size_t modifierRole(int key)
		{
			switch (key)
			{
			case Rml::Input::KI_LCONTROL:
			case Rml::Input::KI_RCONTROL:
			case Rml::Input::KI_LMETA:
			case Rml::Input::KI_RMETA:
			case Rml::Input::KI_LWIN:
			case Rml::Input::KI_RWIN:
				return 1;
			case Rml::Input::KI_LMENU:
			case Rml::Input::KI_RMENU:
				return 2;
			case Rml::Input::KI_LSHIFT:
			case Rml::Input::KI_RSHIFT:
				return 3;
			default:
				return 0;
			}
		}

		// The modifiers held.
		std::string modifiersOf(Rml::Event& event)
		{
			return joinedKeys(
				held(event, "ctrl_key") || held(event, "meta_key"), held(event, "alt_key"), held(event, "shift_key"));
		}

		// The modifiers a tool modifier or the keys held name: ctrl, alt and shift.
		std::array<bool, 3> modifierFlags(const std::string& keys)
		{
			std::array<bool, 3> flags{};
			size_t start = 0;
			while (start < keys.size())
			{
				const size_t end = keys.find('+', start);
				const std::string_view token =
					std::string_view(keys).substr(start, end == std::string::npos ? std::string::npos : end - start);
				if (token == "ctrl")
					flags[0] = true;
				else if (token == "alt")
					flags[1] = true;
				else if (token == "shift")
					flags[2] = true;
				if (end == std::string::npos)
					break;
				start = end + 1;
			}
			return flags;
		}

		// The modifiers without those a tool modifier names.
		std::string withoutKeys(const std::string& keys, const std::string& removed)
		{
			std::array<bool, 3> flags = modifierFlags(keys);
			const std::array<bool, 3> drop = modifierFlags(removed);
			for (size_t i = 0; i < flags.size(); ++i)
				flags[i] = flags[i] && !drop[i];
			return joinedKeys(flags[0], flags[1], flags[2]);
		}

		// RmlUi's clock, in seconds.
		double now()
		{
			Rml::SystemInterface* system = Rml::GetSystemInterface();
			return system != nullptr ? system->GetElapsedTime() : 0.0;
		}

	}

	int64_t EventDisplay::samples(double seconds) const
	{
		return positionSamples(seconds, m_time.sampleRate);
	}

	std::optional<int64_t> EventDisplay::selectionStart() const
	{
		if (m_range)
			return m_time.tempo.toTicks(m_range->start, m_time.sampleRate);
		std::optional<double> start;
		for (const Shown* shown : selectedEvents())
			start = std::min(start.value_or(shown->start), shown->start);
		if (!start)
			return std::nullopt;
		return m_time.tempo.toTicks(*start);
	}

	std::optional<SelectionBounds> EventDisplay::selectionBounds() const
	{
		if (m_range && (rangeHasLength() || m_selection.empty()))
			return SelectionBounds{m_range->start, m_range->end, m_range->tracks};
		std::optional<double> start;
		double end = 0.0;
		std::vector<uint64_t> tracks;
		for (const Shown* shown : selectedEvents())
		{
			start = std::min(start.value_or(shown->start), shown->start);
			end = std::max(end, shown->end);
			tracks.push_back(shown->track);
		}
		if (!start)
			return std::nullopt;
		std::sort(tracks.begin(), tracks.end());
		tracks.erase(std::unique(tracks.begin(), tracks.end()), tracks.end());
		const auto clampPosition = [](int64_t position)
		{ return std::clamp<int64_t>(position, 0, time::g_maxPosition); };
		return SelectionBounds{clampPosition(samples(*start)), clampPosition(samples(end)), std::move(tracks)};
	}

	void EventDisplay::sendSelection()
	{
		if (!alive())
			return;
		int64_t start = -1;
		int64_t end = -1;
		std::vector<uint64_t> tracks;
		if (const std::optional<SelectionBounds> bounds = selectionBounds())
		{
			start = bounds->start;
			end = std::max(start, bounds->end);
			tracks = bounds->tracks;
		}
		if (start == m_sentSelectionStart && end == m_sentSelectionEnd && tracks == m_sentSelectionTracks)
			return;
		m_sentSelectionStart = start;
		m_sentSelectionEnd = end;
		m_sentSelectionTracks = tracks;
		Json parameters = {{"tracks", std::move(tracks)}};
		if (start >= 0)
		{
			parameters["start"] = start;
			parameters["end"] = end;
		}
		else
		{
			parameters["start"] = nullptr;
			parameters["end"] = nullptr;
		}
		m_binding.sendState("transport.setSelection", std::move(parameters));
	}

	engine::SnapGrid EventDisplay::snapGrid(std::optional<engine::GridFormat> format) const
	{
		const engine::GridFormat of = format.value_or(
			engine::gridFormatFromName(timeFormatName(m_format)).value_or(engine::GridFormat::BarsBeats));
		engine::SnapGrid grid;
		grid.tempo = m_time.tempo;
		grid.signatures = m_time.signatures;
		grid.sampleRate = m_time.sampleRate;
		grid.quantize = m_quantize;
		grid.frameRate = of == engine::GridFormat::UserFrames
			? time::FrameRate{m_time.userFramesPerSecond, false, false}
			: m_time.frameRate;
		grid.startTime = m_time.startTime;
		// Adapt to zoom (reference manual p. 107): the finest note value, down to a 64th, at least g_minGridWidth wide
		// at the tempo at the left edge; zoomed out, bars.
		const double quarter = 60.0 / m_time.tempo.bpmAt(m_time.tempo.toTicks(m_view.start)); // seconds
		for (time::Ticks step = 2 * time::g_ticksPerQuarter; step >= time::g_ticksPerQuarter / 16; step /= 2)
			if (static_cast<double>(step) / static_cast<double>(time::g_ticksPerQuarter) * quarter / m_view.scale >=
				g_minGridWidth)
				grid.zoomStep = step;
		return grid;
	}

	// The primary time format, the project setup's (project.get's timeFormat, reference manual p. 317).
	engine::GridFormat EventDisplay::primaryFormat() const
	{
		if (m_project.is_object())
			if (const auto format = engine::gridFormatFromName(m_project.value("timeFormat", std::string())); format)
				return *format;
		return m_snap.format;
	}

	engine::GridFormat EventDisplay::nudgeFormat() const
	{
		return engine::nudgeFormat(m_nudge, m_snap, primaryFormat());
	}

	engine::GridType EventDisplay::nudgeGridType() const
	{
		return engine::nudgeGrid(m_nudge, m_snap, primaryFormat());
	}

	time::Position EventDisplay::snapAt(
		double seconds, std::optional<double> from, const std::vector<time::Samples>& magnets) const
	{
		engine::SnapTarget target;
		target.position = samples(seconds);
		if (from)
			target.from = samples(*from);
		target.cursor = m_cursorSample;
		target.range = samples(g_magnet * m_view.scale);
		for (const Shown& shown : m_events)
		{
			if (std::binary_search(m_selection.begin(), m_selection.end(), shown.id))
				continue;
			target.magnets.push_back(samples(shown.start));
			target.magnets.push_back(samples(shown.end));
			if (shown.snapPoint)
				target.magnets.push_back(samples(*shown.snapPoint));
		}
		target.magnets.insert(target.magnets.end(), m_markers.begin(), m_markers.end());
		target.magnets.insert(target.magnets.end(), magnets.begin(), magnets.end());
		return engine::snap(m_snap, snapGrid(), target);
	}

	double EventDisplay::snapped(
		double seconds, std::optional<double> from, const std::vector<time::Samples>& magnets) const
	{
		return static_cast<double>(time::toSamples(snapAt(seconds, from, magnets), m_time.tempo, m_time.sampleRate)) /
			m_time.sampleRate;
	}

	double EventDisplay::gridLineBefore(double seconds) const
	{
		const engine::SnapGrid grid = snapGrid();
		const time::Samples at = samples(seconds);
		time::Position line = engine::nearestGridLine(m_snap.grid(), grid, at);
		if (time::toSamples(line, m_time.tempo, m_time.sampleRate) > at)
			line.value -= engine::gridStep(m_snap.grid(), grid, at).value;
		return static_cast<double>(time::toSamples(line, m_time.tempo, m_time.sampleRate)) / m_time.sampleRate;
	}

	int64_t EventDisplay::clampMove(time::TimeBase base, int64_t shift) const
	{
		for (const Shown* shown : selectedEvents())
		{
			const int64_t start =
				base == time::TimeBase::Musical ? m_time.tempo.toTicks(shown->start) : samples(shown->start);
			shift = std::max(shift, -start);
		}
		return shift;
	}

	std::pair<Json, double> EventDisplay::shiftTo(const time::Position& to, double from, bool moving) const
	{
		const std::vector<const Shown*> selected = selectedEvents();
		const bool musical = to.base == time::TimeBase::Musical &&
			std::none_of(selected.begin(), selected.end(), [](const Shown* shown) { return shown->linear; });
		if (musical)
		{
			const int64_t origin = m_time.tempo.toTicks(from);
			const int64_t shift = moving ? clampMove(time::TimeBase::Musical, to.value - origin) : to.value - origin;
			return {{{"ticks", shift}}, m_time.tempo.toSeconds(origin + shift) - from};
		}
		const int64_t sample = time::toSamples(to, m_time.tempo, m_time.sampleRate);
		const int64_t shift =
			moving ? clampMove(time::TimeBase::Linear, sample - samples(from)) : sample - samples(from);
		return {{{"delta", shift}}, static_cast<double>(shift) / m_time.sampleRate};
	}

	bool EventDisplay::toolModifier(const char* action, Rml::Event& event) const
	{
		return modifiers(action, modifiersOf(event));
	}

	std::map<uint64_t, uint64_t> EventDisplay::editGroups() const
	{
		std::map<uint64_t, uint64_t> groups;
		if (!m_project.is_object())
			return groups;
		std::map<uint64_t, uint64_t> parents;
		std::set<uint64_t> grouping;
		for (const Json& track : m_project.value("tracks", Json::array()))
		{
			const auto id = track.at("id").get<uint64_t>();
			parents[id] = track.value("parent", uint64_t{0});
			if (track.value("groupEditing", false))
				grouping.insert(id);
		}
		if (grouping.empty())
			return groups;
		for (const auto& [track, parent] : parents)
			for (uint64_t folder = parent; folder != 0; folder = parents[folder])
				if (grouping.count(folder) != 0)
					groups[track] = folder;
		return groups;
	}

	std::vector<uint64_t> EventDisplay::withEditGroups(std::vector<uint64_t> events) const
	{
		const std::map<uint64_t, uint64_t> groups = editGroups();
		// The others of the events' own groups (#2908, reference manual p. 274): Group Editing overrides them on the
		// tracks of an edit group (p. 275).
		const auto ownGroup = [this, &groups](const Shown& shown)
		{
			const auto group = m_eventGroups.find(shown.id);
			return group == m_eventGroups.end() || groups.count(shown.track) != 0 ? 0 : group->second;
		};
		std::set<uint64_t> own;
		for (const Shown* shown : selectable())
			if (const uint64_t group = ownGroup(*shown);
				group != 0 && std::find(events.begin(), events.end(), shown->id) != events.end())
				own.insert(group);
		// Those that a folded folder hides only while a folder part has them selected (#2910), so that they also leave
		// the selection with their group: the edits take them along in any case (edit), and with them the selection
		// couldn't be dragged onto other tracks.
		if (!own.empty())
			for (const Shown* shown : selectable())
				if (own.count(ownGroup(*shown)) != 0 &&
					(shown->track == m_laneTracks[shown->lane] ||
						std::binary_search(m_selection.begin(), m_selection.end(), shown->id)))
					events.push_back(shown->id);
		// Each once: an event comes with its own group, and is shown twice where its track's lanes show.
		const auto once = [](std::vector<uint64_t> ids)
		{
			std::sort(ids.begin(), ids.end());
			ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
			return ids;
		};
		if (groups.empty() || events.empty())
			return once(std::move(events));
		// The lane on its track that each event and part plays on: where events overlap, the playback priority.
		std::map<uint64_t, int> lanes;
		for (const char* kind : {"audioEvents", "midiParts", "audioParts"})
			for (const Json& item : m_project.value(kind, Json::array()))
				lanes[item.at("id").get<uint64_t>()] = item.value("lane", 0);
		// The events of the edit groups, also those that a folded folder hides, by group, start and end (to the sample)
		// and lane, once: after Slice every slice of a multi-track recording is selected (#1668).
		using Place = std::tuple<uint64_t, int64_t, int64_t, int>;
		const auto placeOf = [&](const Shown& shown, uint64_t group)
		{
			return Place{group, std::llround(shown.start * m_time.sampleRate),
				std::llround(shown.end * m_time.sampleRate), lanes[shown.id]};
		};
		std::map<Place, std::vector<const Shown*>> places;
		std::vector<std::pair<const Shown*, uint64_t>> selected; // with its group
		const std::set<uint64_t> wanted(events.begin(), events.end());
		for (const Shown* shown : selectable())
		{
			const auto group = groups.find(shown->track);
			if (group == groups.end())
				continue;
			places[placeOf(*shown, group->second)].push_back(shown);
			if (wanted.count(shown->id) != 0)
				selected.emplace_back(shown, group->second);
		}
		std::vector<uint64_t> grouped = events;
		for (const auto& [one, group] : selected)
			for (const Shown* other : places.at(placeOf(*one, group)))
				if (other->track != one->track)
					grouped.push_back(other->id);
		return once(std::move(grouped));
	}

	std::vector<uint64_t> EventDisplay::withEditGroupTracks(const std::vector<uint64_t>& tracks) const
	{
		const std::map<uint64_t, uint64_t> groups = editGroups();
		std::set<uint64_t> folders;
		for (const uint64_t track : tracks)
			if (const auto found = groups.find(track); found != groups.end())
				folders.insert(found->second);
		if (folders.empty())
			return tracks;
		std::vector<uint64_t> all;
		for (const Json& track : m_project.value("tracks", Json::array()))
		{
			const auto id = track.at("id").get<uint64_t>();
			const auto found = groups.find(id);
			if (std::find(tracks.begin(), tracks.end(), id) != tracks.end() ||
				(found != groups.end() && folders.count(found->second) != 0))
				all.push_back(id);
		}
		return all;
	}

	void EventDisplay::select(std::vector<uint64_t> events)
	{
		++m_selectionsMade;
		m_selection = withEditGroups(std::move(events));
		if (!m_selection.empty())
		{
			m_selectedPoints.clear(); // events or automation points (#121); setLanes shows it
			m_automationRange.reset();
		}
		if (!std::binary_search(m_selection.begin(), m_selection.end(), m_curveEvent))
			m_curvePoints.clear(); // the selected curve points go with their event
		setLanes();
		showSelection();
	}

	std::vector<const Json*> EventDisplay::eventsPlaying(const std::vector<uint64_t>& clips) const
	{
		std::vector<const Json*> events;
		if (!m_project.is_object())
			return events;
		std::set<uint64_t> linear;
		for (const Json& track : m_project.at("tracks"))
			if (track.at("timeBase") == "linear")
				linear.insert(track.at("id").get<uint64_t>());
		std::vector<std::pair<double, const Json*>> found;
		for (const Json& event : m_project.at("audioEvents"))
			if (std::find(clips.begin(), clips.end(), event.at("clip").get<uint64_t>()) != clips.end())
			{
				const auto position = event.at("position").get<int64_t>();
				found.emplace_back(linear.count(event.at("track").get<uint64_t>()) != 0
						? static_cast<double>(position) / m_time.sampleRate
						: m_time.tempo.toSeconds(position),
					&event);
			}
		std::stable_sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		events.reserve(found.size());
		for (const auto& [start, event] : found)
			events.push_back(event);
		return events;
	}

	void EventDisplay::selectWhere(const std::function<bool(const Shown&)>& selected)
	{
		std::vector<uint64_t> events;
		for (const Shown* shown : selectable())
			if (selected(*shown))
				events.push_back(shown->id);
		select(std::move(events));
	}

	void EventDisplay::showSelection()
	{
		if (!alive())
			return;
		std::string ids;
		for (const uint64_t id : m_selection)
			ids += (ids.empty() ? "" : " ") + std::to_string(id);
		m_root->SetAttribute("selection", ids);
		for (const std::function<void()>& listener : m_selectionListeners)
			listener();
		sendSelection();
	}

	void EventDisplay::showRefusal(const std::string& error)
	{
		logging::warning("An edit of events failed: {}", error);
		if (m_refusal != nullptr && alive())
			m_refusal->SetAttribute("text", error);
	}

	void EventDisplay::edit(const std::string& command, Json parameters, bool selectResult,
		std::function<void(const engine::Json& result)> done)
	{
		// What the reference lists as group edits (#2908, manual p. 274) take the whole groups along, with the events
		// on hidden tracks, which can't be selected.
		static const std::set<std::string> groupEdits = {"event.move", "event.copy", "event.duplicate",
			"event.fillLoop", "event.resize", "event.slip", "event.split", "event.remove"};
		if (parameters.contains("events") &&
			(groupEdits.count(command) != 0 ||
				(command == "event.set" && (parameters.contains("mute") || parameters.contains("lock")))))
			parameters["wholeGroups"] = true;
		m_binding.send(command, std::move(parameters),
			[this, selectResult, done = std::move(done),
				slices = command == "event.closeGaps" || command == "event.bounce",
				alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (!result.ok())
				{
					showRefusal(result.error);
				}
				else if (slices && result.value.contains("job"))
				{
					const auto job = result.value.at("job").at("id").get<uint64_t>();
					m_sliceJobs.insert(job);
					// The job can finish before its command's result reaches the UI.
					m_binding.send("job.get", {{"job", job}},
						[this, alive](const engine::Result& status)
						{
							if (!alive.expired() && status.ok())
								finishSliceJob(status.value.at("job"));
						});
				}
				else if (selectResult)
				{
					select(result.value.at("events").get<std::vector<uint64_t>>());
				}
				if (result.ok() && done)
					done(result.value);
			});
	}

	void EventDisplay::repeat(int count, bool shared)
	{
		if (!m_selection.empty())
			edit("event.duplicate", {{"events", m_selection}, {"count", count}, {"shared", shared}}, true);
	}

	void EventDisplay::addEditActions()
	{
		// An event command for the selection, if there is one.
		const auto onSelection = [this](const char* command, const Json& parameters, bool selectResult = false)
		{
			return [this, command, parameters, selectResult]
			{
				if (m_selection.empty())
					return;
				Json withEvents = parameters;
				withEvents["events"] = m_selection;
				edit(command, std::move(withEvents), selectResult);
			};
		};
		// The selection's earliest start or latest end, in seconds; none while the display doesn't show it yet.
		const auto edge = [this](bool end)
		{
			std::optional<double> result;
			for (const Shown* shown : selectedEvents())
			{
				const double at = end ? shown->end : shown->start;
				if (!result)
					result = at;
				else
					result = end ? std::max(*result, at) : std::min(*result, at);
			}
			return result;
		};
		// Without a selection, a split cuts every event at the positions (reference manual p. 268).
		const auto split = [this](Json positions)
		{
			Json parameters = {{"positions", std::move(positions)}, {"zeroCrossing", m_snap.zeroCrossing}};
			if (!m_selection.empty())
				parameters["events"] = m_selection;
			edit("event.split", std::move(parameters));
		};
		// A grid step of a grid type at a time format from a position, never before the start.
		const auto stepOf = [this](engine::GridType gridType, engine::GridFormat format, int64_t from, int direction)
		{
			const engine::SnapGrid grid = snapGrid(format);
			const time::Position step = engine::gridStep(gridType, grid, from);
			if (step.base == time::TimeBase::Linear)
				return std::max<int64_t>(0, from + (direction * step.value));
			return grid.tempo.toSamples(
				std::max<time::Ticks>(0, grid.tempo.toTicks(from, grid.sampleRate) + (direction * step.value)),
				grid.sampleRate);
		};
		// The cursor's steps are the snap grid's (reference manual p. 300), the nudges' the nudge grid's (p. 258).
		const auto stepped = [this, stepOf](int64_t from, int direction)
		{ return stepOf(m_snap.grid(), m_snap.format, from, direction); };
		const auto nudgeStepped = [this, stepOf](int64_t from, int direction)
		{ return stepOf(nudgeGridType(), nudgeFormat(), from, direction); };
		// Nudging moves and resizes by a step of the nudge grid at the selection's start (reference manual pp. 258,
		// 266-267), snap on or off. A selection range moves without its contents, or its edges move, the start never
		// past the end (pp. 289-290).
		const auto nudgeEvents = [this, edge](const char* edgeName, int direction)
		{
			if (m_selection.empty())
				return;
			// A selection the display doesn't show yet takes the step at the project's start.
			const time::Position step =
				engine::gridStep(nudgeGridType(), snapGrid(nudgeFormat()), samples(edge(false).value_or(0.0)));
			Json parameters = {{"events", m_selection},
				{step.base == time::TimeBase::Musical ? "ticks" : "delta", direction * step.value}};
			if (edgeName == nullptr)
				parameters[step.base == time::TimeBase::Musical ? "ticks" : "delta"] =
					clampMove(step.base, direction * step.value);
			if (edgeName != nullptr)
				parameters["edge"] = edgeName;
			edit(edgeName == nullptr ? "event.move" : "event.resize", std::move(parameters));
		};
		// Slip Event Content Left and Right (p. 274): the selected events' content by a step of the nudge grid.
		const auto slip = [this, edge](int direction)
		{
			return [this, edge, direction]
			{
				if (m_selection.empty())
					return;
				const time::Position step =
					engine::gridStep(nudgeGridType(), snapGrid(nudgeFormat()), samples(edge(false).value_or(0.0)));
				edit("event.slip",
					{{"events", m_selection},
						{step.base == time::TimeBase::Musical ? "ticks" : "delta", direction * step.value}});
			};
		};
		const auto nudge = [this, nudgeStepped, nudgeEvents](const char* edgeName, int direction)
		{
			return [this, nudgeStepped, nudgeEvents, edgeName, direction]
			{
				if (m_range)
				{
					RangeSelection range = *m_range;
					const int64_t length = range.end - range.start;
					if (edgeName == nullptr)
					{
						range.start = nudgeStepped(range.start, direction);
						range.end = range.start + length;
					}
					else if (std::string_view(edgeName) == "start")
					{
						range.start = std::min(nudgeStepped(range.start, direction), range.end);
					}
					else
					{
						range.end = std::max(nudgeStepped(range.end, direction), range.start);
					}
					setRange(std::move(range));
					return;
				}
				nudgeEvents(edgeName, direction);
			};
		};
		// Nudge Cursor Left and Right: a grid step from the cursor (reference manual p. 300), never before the start.
		const auto nudgeCursor = [this, stepped](int direction)
		{
			return [this, stepped, direction]
			{
				// The next nudge goes on from here, even before transport.changed says so.
				setCursor(stepped(m_cursorSample, direction));
				m_nudged = m_binding.send("transport.locate", {{"position", m_cursorSample}});
			};
		};
		// A range command for the selection range, if there is one (reference manual pp. 287-294), with a length
		// unless it splits.
		const auto onRange = [this](const char* command, const Json& parameters, bool needsLength = true)
		{
			return [this, command, parameters, needsLength]
			{
				if (!m_range || (needsLength && m_range->end <= m_range->start))
					return;
				Json withRange = parameters;
				withRange["start"] = m_range->start;
				withRange["end"] = m_range->end;
				withRange["tracks"] = m_range->tracks;
				edit(command, std::move(withRange));
			};
		};
		// An action that only edits the selection range: menus and keys disable it while there is none (canRun).
		const auto rangeAction =
			[this, onRange](const char* action, const char* command, const Json& parameters, bool needsLength = true)
		{
			m_rangeActions[action] = needsLength;
			return std::make_pair(
				std::string(action), std::function<void()>(onRange(command, parameters, needsLength)));
		};
		// A range command for the selection range, or without one for the selected events while the project window
		// has the focus.
		const auto rangeOrSelection = [this, onRange, onSelection](const char* command)
		{
			return [this, range = onRange(command, Json::object()), events = onSelection(command, Json::object())]
			{
				if (m_range)
					range();
				else if (projectHasFocus())
					events();
			};
		};
		// Paste goes to the range's start and first track, or to the project cursor, where it selects what it
		// pasted: Paste onto the first selected track, an audio event with its snap point there (reference manual
		// p. 270), Paste Time onto the tracks it was copied from.
		const auto ontoRange = [this](Json& parameters)
		{
			if (m_range && !m_range->tracks.empty() &&
				!isBus(m_range->tracks.front())) // a bus's automation goes back onto the bus
				parameters["track"] = m_range->tracks.front();
		};
		const auto paste = [this, ontoRange](bool time)
		{
			return [this, ontoRange, time]
			{
				Json parameters = {{"position", m_range ? m_range->start : m_cursorSample}, {"time", time}};
				ontoRange(parameters);
				if (!m_range && !time)
				{
					pasteOntoSelectedTrack(parameters, true);
				}
				edit("range.paste", std::move(parameters), !m_range);
			};
		};
		// Fill Range from Clipboard (reference manual p. 273): copies of the clipboard from the range's start to its
		// end, onto its first track and those below, as Paste.
		const auto fillRange = [this, ontoRange]
		{
			if (!m_range || m_range->end <= m_range->start)
				return;
			Json parameters = {{"start", m_range->start}, {"end", m_range->end}};
			ontoRange(parameters);
			edit("range.fill", std::move(parameters));
		};
		m_rangeActions["edit.fillRange"] = true;
		// Cut Head and Cut Tail (reference manual p. 269): everything left or right of the range on its tracks goes, or
		// without one what is left or right of the project cursor: of the selected events, or without any, as a split
		// at the cursor cuts, everything.
		const auto cutSide = [this](bool tail)
		{
			return [this, tail]
			{
				const char* command = tail ? "range.cutTail" : "range.cutHead";
				if (m_range)
				{
					edit(command, {{"position", tail ? m_range->end : m_range->start}, {"tracks", m_range->tracks}});
					return;
				}
				Json parameters = {{"position", m_cursorSample}};
				if (!m_selection.empty())
					parameters["events"] = m_selection;
				edit(command, std::move(parameters), !m_selection.empty());
			};
		};
		// Left and Right Selection Side to Cursor (reference manual p. 255): a side of the range moves to the project
		// cursor; past the other side it becomes that one, as dragging it does (p. 288).
		const auto sideToCursor = [this](const char* action, bool left)
		{
			m_rangeActions[action] = false;
			return std::make_pair(std::string(action),
				std::function<void()>(
					[this, left]
					{
						if (!m_range)
							return;
						RangeSelection range = *m_range;
						const int64_t other = left ? range.end : range.start;
						range.start = std::min(m_cursorSample, other);
						range.end = std::max(m_cursorSample, other);
						setRange(std::move(range));
					}));
		};
		// The top and bottom nudges take the track above or below the range in, or its top or bottom track out, as
		// long as one stays (reference manual p. 289).
		const auto nudgeTracks = [this](const char* action, bool top, bool in)
		{
			m_rangeActions[action] = false;
			return std::make_pair(std::string(action),
				std::function<void()>(
					[this, top, in]
					{
						if (!m_range || m_range->tracks.empty())
							return;
						RangeSelection range = *m_range;
						if (!in)
						{
							if (range.tracks.size() > 1)
								range.tracks.erase(top ? range.tracks.begin() : std::prev(range.tracks.end()));
						}
						else
						{
							const std::vector<uint64_t> order = shownTracks();
							const auto edgeTrack =
								std::find(order.begin(), order.end(), top ? range.tracks.front() : range.tracks.back());
							if (edgeTrack == order.end() ||
								(top ? edgeTrack == order.begin() : edgeTrack + 1 == order.end()))
								return;
							if (top)
								range.tracks.insert(range.tracks.begin(), *(edgeTrack - 1));
							else
								range.tracks.push_back(*(edgeTrack + 1));
						}
						setRange(std::move(range));
					}));
		};
		// With Range Tool Splits Partly Selected Events, on a selection range with a length: an edit of what lies in
		// it, cut at its edges (reference manual pp. 259-260, 277, 293, 1595); otherwise as without the preference.
		const auto splitsRangeOr = [this](std::function<void()> range, std::function<void()> otherwise)
		{
			return [this, range = std::move(range), otherwise = std::move(otherwise)]
			{
				if (m_rangeSplits && m_range && m_range->end > m_range->start)
					range();
				else
					otherwise();
			};
		};
		// Event Start and Event End to Cursor (p. 259): the selected events move so that their start or end is there.
		const auto selectionToCursor = [this, edge](bool end)
		{
			return [this, edge, end]
			{
				if (const std::optional<double> at = edge(end))
					edit("event.move",
						{{"events", m_selection},
							{"delta", clampMove(time::TimeBase::Linear, m_cursorSample - samples(*at))}});
			};
		};
		// What lies in the range moves to start, onto tracks, and the range goes with it (range.move).
		const auto moveRangeTo = [this](int64_t start, std::vector<uint64_t> tracks)
		{
			if (!m_range || tracks.empty())
				return;
			const RangeSelection from = *m_range;
			if (start == from.start && tracks == from.tracks)
				return;
			Json parameters = {{"start", from.start}, {"end", from.end}, {"tracks", from.tracks}, {"position", start}};
			if (tracks != from.tracks)
			{
				// Where the range's top track goes: range.move names the tracks from the top.
				const std::vector<uint64_t> order = shownTracks();
				size_t top = 0;
				for (size_t i = 1; i < from.tracks.size(); ++i)
					if (std::find(order.begin(), order.end(), from.tracks[i]) <
						std::find(order.begin(), order.end(), from.tracks[top]))
						top = i;
				parameters["track"] = tracks[top];
			}
			setRange(RangeSelection{start, start + (from.end - from.start), std::move(tracks)});
			// Refused, e.g. audio onto a MIDI track, the range goes back to its contents, unless it moved since.
			const RangeSelection shown = m_range.value_or(from);
			m_binding.send("range.move", std::move(parameters),
				[this, from, shown, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (alive.expired() || result.ok())
						return;
					showRefusal(result.error);
					if (m_range && m_range->start == shown.start && m_range->end == shown.end &&
						m_range->tracks == shown.tracks)
						setRange(from);
				});
		};
		// Range Start and Range End to Cursor (p. 259): what lies in the range moves there, and the range with it.
		const auto rangeToCursor = [this, moveRangeTo](bool end)
		{
			return [this, moveRangeTo, end]
			{
				if (!m_range)
					return;
				const int64_t length = m_range->end - m_range->start;
				moveRangeTo(end ? std::max<int64_t>(0, m_cursorSample - length) : m_cursorSample, m_range->tracks);
			};
		};
		// Mod+clicking the toolbar's Move Left or Move Right (p. 257): what lies in the range moves a step of the nudge
		// grid, or without the preference the selected events do.
		const auto nudgeContents = [this, nudgeStepped, nudgeEvents, moveRangeTo](int direction)
		{
			return [this, nudgeStepped, nudgeEvents, moveRangeTo, direction]
			{
				if (m_rangeSplits && m_range && m_range->end > m_range->start)
					moveRangeTo(nudgeStepped(m_range->start, direction), m_range->tracks);
				else
					nudgeEvents(nullptr, direction);
			};
		};
		// Event/Range to Selected Track (pp. 259-260): the selected events, or what lies in the range, onto the
		// tracks from the first selected one on, as many apart as they are, where they are.
		const auto toSelectedTrack = [this, moveRangeTo]
		{
			// The tracks moved so that the first of them lands on the selected track; none past the last track.
			const auto shifted = [this](const std::vector<uint64_t>& from) -> std::optional<std::vector<uint64_t>>
			{
				const std::vector<uint64_t> selected = m_trackSelection ? m_trackSelection() : std::vector<uint64_t>();
				const std::vector<uint64_t> order = movableTracks();
				const auto index = [&order](uint64_t track)
				{ return static_cast<size_t>(std::find(order.begin(), order.end(), track) - order.begin()); };
				if (selected.empty() || from.empty() || index(selected.front()) == order.size())
					return std::nullopt;
				size_t top = order.size();
				for (const uint64_t track : from)
				{
					if (index(track) == order.size()) // a track the lanes don't show, or a bus
						return std::nullopt;
					top = std::min(top, index(track));
				}
				std::vector<uint64_t> to;
				for (const uint64_t track : from)
				{
					const size_t at = index(track) + index(selected.front()) - top;
					if (at >= order.size())
						return std::nullopt;
					to.push_back(order[at]);
				}
				return to;
			};
			return [this, shifted, moveRangeTo]
			{
				if (m_rangeSplits && m_range && m_range->end > m_range->start)
				{
					if (const auto to = shifted(m_range->tracks))
						moveRangeTo(m_range->start, *to);
					return;
				}
				// Not what a folded folder hides: its tracks aren't among the lanes.
				const std::vector<const Shown*> all = selectedEvents();
				if (std::any_of(all.begin(), all.end(),
						[this](const Shown* shown) { return shown->track != m_laneTracks[shown->lane]; }))
					return;
				std::vector<uint64_t> from;
				std::vector<std::vector<uint64_t>> events;
				for (const Shown& shown : m_events)
					if (std::binary_search(m_selection.begin(), m_selection.end(), shown.id))
					{
						const uint64_t track = m_laneTracks[shown.lane];
						const auto at = static_cast<size_t>(std::find(from.begin(), from.end(), track) - from.begin());
						if (at == from.size())
						{
							from.push_back(track);
							events.emplace_back();
						}
						events[at].push_back(shown.id);
					}
				const auto to = shifted(from);
				if (!to || *to == from)
					return;
				std::map<uint64_t, std::vector<uint64_t>> byTrack;
				for (size_t i = 0; i < from.size(); ++i)
					byTrack[(*to)[i]] = events[i];
				moveOnto({{"delta", 0}}, byTrack, false);
			};
		};
		const std::map<std::string, std::function<void()>> actions = {
			{"edit.delete",
				[this, range = onRange("range.delete", Json::object()),
					events = onSelection("event.remove", Json::object())]
				{
					if (m_range)
						range();
					else
						events();
				}},
			// Without a range, Cut and Copy take the selected events (#1910).
			{"edit.cut", rangeOrSelection("range.cut")},
			{"edit.copy", rangeOrSelection("range.copy")},
			{"edit.paste", paste(false)},
			rangeAction("edit.cutTime", "range.cut", {{"time", true}}),
			rangeAction("edit.deleteTime", "range.delete", {{"time", true}}),
			{"edit.pasteTime", paste(true)},
			// Paste at Origin (reference manual p. 270): where it was copied from, onto the tracks it came from.
			{"edit.pasteAtOrigin", [this] { edit("range.paste", {{"origin", true}}, !m_range); }},
			// Paste Relative to Cursor (p. 270): as far from the cursor as it was when copied.
			{"edit.pasteRelative",
				[this]
				{
					Json parameters = {{"relative", true}};
					pasteOntoSelectedTrack(parameters, false);
					edit("range.paste", std::move(parameters), !m_range);
				}},
			rangeAction("edit.insertSilence", "range.insertSilence", Json::object()),
			rangeAction("edit.splitRange", "range.split", Json::object(), false),
			rangeAction("edit.cropRange", "range.crop", Json::object()),
			{"edit.globalCopy", [this] { edit("range.copy", Json::object()); }},
			{"edit.fillRange", fillRange},
			{"edit.cutHead", cutSide(false)},
			{"edit.cutTail", cutSide(true)},
			sideToCursor("edit.leftSelectionSideToCursor", true),
			sideToCursor("edit.rightSelectionSideToCursor", false),
			{"edit.mute",
				[this, onRange]
				{
					if (m_rangeSplits && m_range && m_range->end > m_range->start)
					{
						onRange("range.set", {{"mute", true}})();
						return;
					}
					const std::vector<uint64_t> events = withoutVideo(m_selection);
					if (!events.empty())
						edit("event.set", {{"events", events}, {"mute", true}});
				}},
			{"edit.unmute",
				[this, onRange]
				{
					if (m_rangeSplits && m_range && m_range->end > m_range->start)
					{
						onRange("range.set", {{"mute", false}})();
						return;
					}
					const std::vector<uint64_t> events = withoutVideo(m_selection);
					if (!events.empty())
						edit("event.set", {{"events", events}, {"mute", false}});
				}},
			// Invert Phase On/Off (reference manual pp. 276-277, #2178): one toggle, under the same preference as Mute,
			// which takes the phase of the first audio event it reaches, as the info line shows it, and gives every
			// event it reaches the other one.
			{"audio.invertPhase",
				[this, onRange]
				{
					const bool inRange = m_rangeSplits && m_range && m_range->end > m_range->start;
					const double start = inRange ? static_cast<double>(m_range->start) / m_time.sampleRate : 0.0;
					const double end = inRange ? static_cast<double>(m_range->end) / m_time.sampleRate : 0.0;
					std::optional<uint64_t> first;
					double earliest = 0.0;
					for (const Shown* shown : inRange ? selectable() : selectedEvents())
					{
						if (!shown->audio)
							continue;
						if (inRange &&
							(shown->start >= end || shown->end <= start ||
								std::find(m_range->tracks.begin(), m_range->tracks.end(), shown->track) ==
									m_range->tracks.end()))
							continue;
						if (!first || shown->start < earliest)
						{
							first = shown->id;
							earliest = shown->start;
						}
					}
					if (!first)
						return;
					bool inverted = false;
					for (const Json& event : m_project.value("audioEvents", Json::array()))
						if (event.at("id").get<uint64_t>() == *first)
							inverted = event.value("invertPhase", false);
					if (inRange)
					{
						onRange("range.set", Json{{"invertPhase", !inverted}})();
					}
					else
					{
						const std::vector<uint64_t> events = withoutVideo(m_selection);
						if (!events.empty())
							edit("event.set", {{"events", events}, {"invertPhase", !inverted}});
					}
				}},
			{"edit.lock", onSelection("event.set", {{"lock", true}})},
			{"edit.unlock", onSelection("event.set", {{"lock", false}})},
			{"edit.splitAtCursor", [this, split] { split(Json::array({m_cursorSample})); }},
			{"edit.splitLoop", [this, split] { split(Json::array({m_left, m_right})); }},
			{"edit.glue",
				[this]
				{
					const std::vector<uint64_t> events = withoutVideo(m_selection);
					if (events.size() > 1)
						edit("event.glue", {{"events", events}});
				}},
			// With a selection range its contents, copied to its end, where the range goes (reference manual p. 291).
			{"edit.duplicate",
				[this]
				{
					if (!m_range || m_range->end <= m_range->start)
					{
						repeat(1, false);
						return;
					}
					const RangeSelection from = *m_range;
					edit("range.move",
						{{"start", from.start}, {"end", from.end}, {"tracks", from.tracks}, {"position", from.end},
							{"copy", true}});
					setRange(RangeSelection{from.end, from.end + (from.end - from.start), from.tracks});
				}},
			{"edit.repeat",
				[this]
				{
					if (!m_selection.empty())
						openDialog("repeat-events.rml");
				}},
			{"edit.fillLoop", onSelection("event.fillLoop", Json::object())},
			// Tempo detection (reference manual pp. 1460-1461) of the first selected audio event or MIDI part.
			{"tempo.detection",
				[this]
				{
					const std::vector<uint64_t> parts = selectedMidi();
					const std::vector<uint64_t> audio = selectedAudio();
					if (audio.empty() && parts.empty())
						return;
					openFadeDialog("tempo-detection.rml",
						{{"event", std::to_string(audio.empty() ? parts.front() : audio.front())}});
				}},
			{"edit.toRealCopy", onSelection("event.toRealCopy", Json::object())},
			// Group and Ungroup (reference manual p. 274).
			{"edit.group",
				[this]
				{
					const std::vector<uint64_t> events = withoutVideo(m_selection);
					if (events.size() > 1)
						edit("event.group", {{"events", events}});
				}},
			{"edit.ungroup",
				[this]
				{
					const std::vector<uint64_t> events = withoutVideo(m_selection);
					if (!events.empty())
						edit("event.ungroup", {{"events", events}});
				}},
			// Audio parts (reference manual p. 250): the selected audio events into a part, the selected audio parts
			// back into events.
			{"audio.eventsToPart",
				[this]
				{
					if (const std::vector<uint64_t> events = selectedAudio(); !events.empty())
						edit("event.toPart", {{"events", events}}, true);
				}},
			{"audio.dissolvePart",
				[this]
				{
					if (const std::vector<uint64_t> parts = selectedAudioParts(); !parts.empty())
						edit("event.dissolvePart", {{"events", parts}}, true);
				}},
			// Bounce Selection (reference manual p. 246): the dialog asks whether to replace them (dialogEvent).
			{"audio.bounceSelection",
				[this]
				{
					if (canRun("audio.bounceSelection"))
						openDialog("bounce-selection.rml");
				}},

			{"locate.nudgeCursorLeft", nudgeCursor(-1)},
			{"locate.nudgeCursorRight", nudgeCursor(1)},
			{"edit.slipContentLeft", slip(-1)},
			{"edit.slipContentRight", slip(1)},
			{"edit.nudgeLeft", nudge(nullptr, -1)},
			{"edit.nudgeRight", nudge(nullptr, 1)},
			{"edit.nudgeStartLeft", nudge("start", -1)},
			{"edit.nudgeStartRight", nudge("start", 1)},
			{"edit.nudgeEndLeft", nudge("end", -1)},
			{"edit.nudgeEndRight", nudge("end", 1)},
			nudgeTracks("edit.nudgeTopUp", true, true),
			nudgeTracks("edit.nudgeTopDown", true, false),
			nudgeTracks("edit.nudgeBottomUp", false, false),
			nudgeTracks("edit.nudgeBottomDown", false, true),
			{"edit.snap", [this] { setSnap({{"on", !m_snap.on}}); }},
			// Snap Point to Cursor (reference manual p. 105): the selected audio events that the cursor is in, not
			// audio parts, which have no snap point.
			{"edit.snapPointToCursor",
				[this]
				{
					std::vector<uint64_t> events;
					for (const Shown* shown : selectedEvents())
						if (m_fades.count(shown->id) != 0 && shown->start <= m_cursor && m_cursor < shown->end)
							events.push_back(shown->id);
					if (!events.empty())
						edit("event.setSnapPoint", {{"events", events}, {"position", m_cursorSample}});
				}},
			{"edit.moveStartToCursor", splitsRangeOr(rangeToCursor(false), selectionToCursor(false))},
			{"edit.moveEndToCursor", splitsRangeOr(rangeToCursor(true), selectionToCursor(true))},
			{"edit.toSelectedTrack", toSelectedTrack()},
			// Events to Front and Events to Back (reference manual p. 260).
			{"edit.toFront",
				[this]
				{
					const std::vector<uint64_t> events = withoutVideo(m_selection);
					if (!events.empty())
						edit("event.toFront", {{"events", events}});
				}},
			{"edit.toBack",
				[this]
				{
					const std::vector<uint64_t> events = withoutVideo(m_selection);
					if (!events.empty())
						edit("event.toBack", {{"events", events}});
				}},
			{"edit.nudgeContentsLeft", nudgeContents(-1)},
			{"edit.nudgeContentsRight", nudgeContents(1)},
			// The select submenu (reference manual pp. 254-255).
			{"edit.selectAll", [this] { selectWhere([](const Shown&) { return true; }); }},
			{"edit.selectNone", [this] { select({}); }},
			{"edit.invertSelection",
				[this]
				{
					selectWhere([this](const Shown& shown)
						{ return !std::binary_search(m_selection.begin(), m_selection.end(), shown.id); });
				}},
			{"edit.selectInLoop",
				[this]
				{
					const double left = static_cast<double>(m_left) / m_time.sampleRate;
					const double right = static_cast<double>(m_right) / m_time.sampleRate;
					selectWhere([left, right](const Shown& shown) { return shown.end > left && shown.start < right; });
				}},
			{"edit.locatorsToSelection",
				[this]
				{
					if (const std::optional<SelectionBounds> bounds = selectionBounds(); bounds && hasSelection())
						m_binding.send("transport.set", {{"left", bounds->start}, {"right", bounds->end}});
				}},
			{"edit.selectFromStartToCursor",
				[this] { selectWhere([this](const Shown& shown) { return shown.end <= m_cursor; }); }},
			{"edit.selectFromCursorToEnd",
				[this] { selectWhere([this](const Shown& shown) { return shown.start >= m_cursor; }); }},
			{"edit.selectUnderCursor",
				[this]
				{
					// On the selected tracks (p. 255), or without any on every track.
					const std::set<uint64_t> tracks = selectedTracks();
					selectWhere(
						[this, &tracks](const Shown& shown)
						{
							return shown.start <= m_cursor && shown.end > m_cursor &&
								(tracks.empty() || tracks.count(shown.track) != 0);
						});
				}},
			{"edit.selectOnSelectedTracks",
				[this]
				{
					const std::set<uint64_t> tracks = selectedTracks();
					selectWhere([&tracks](const Shown& shown) { return tracks.count(shown.track) != 0; });
				}},
			{"edit.selectPrevious", [this] { selectNeighbour(-1); }},
			{"edit.selectNext", [this] { selectNeighbour(1); }},
		};
		m_actions.insert(actions.begin(), actions.end());
	}

	bool EventDisplay::projectHasFocus() const
	{
		// The innermost focus zone around the focused element: Mod+X and Mod+C pressed in the lower zone's editors or
		// an in-place editor reach the project window's binding too.
		Rml::Context* context = alive() ? m_root->GetContext() : nullptr;
		for (const Rml::Element* element = context == nullptr ? nullptr : context->GetFocusElement();
			element != nullptr; element = element->GetParentNode())
			if (element->HasAttribute("focuszone"))
				return element->GetAttribute<Rml::String>("focuszone", "") == "project";
		return true;
	}

	std::vector<uint64_t> EventDisplay::tracksOfSelection() const
	{
		if (m_selection.empty())
			return {};
		std::set<uint64_t> tracks;
		size_t found = 0;
		if (m_project.is_object())
			for (const char* kind : {"audioEvents", "audioParts", "midiParts", "videoEvents"})
				for (const Json& item : m_project.at(kind))
					if (std::binary_search(m_selection.begin(), m_selection.end(), item.at("id").get<uint64_t>()))
					{
						tracks.insert(item.at("track").get<uint64_t>());
						++found;
					}
		if (found != m_selection.size())
			return {};
		return {tracks.begin(), tracks.end()};
	}

	std::set<uint64_t> EventDisplay::selectedTracks() const
	{
		std::set<uint64_t> tracks;
		if (!m_trackSelection)
			return tracks;
		const std::vector<uint64_t> selected = m_trackSelection();
		tracks.insert(selected.begin(), selected.end());
		if (!m_project.is_object())
			return tracks;
		// In the project's order a folder comes before the tracks inside it.
		for (const Json& track : m_project.at("tracks"))
			if (tracks.count(track.value("parent", uint64_t{0})) != 0)
				tracks.insert(track.at("id").get<uint64_t>());
		return tracks;
	}

	void EventDisplay::pasteOntoSelectedTrack(engine::Json& parameters, bool snap) const
	{
		if (m_trackSelection)
			if (const std::vector<uint64_t> tracks = m_trackSelection(); !tracks.empty())
				parameters["selectedTrack"] = tracks.front();
		if (snap)
			parameters["snap"] = true;
	}

	bool EventDisplay::canRun(const std::string& action) const
	{
		if (action == "audio.closeGapsCrossfade" || action == "audio.closeGapsTimeStretch" ||
			action == "audio.deleteOverlaps")
		{
			if (!selectedAudio().empty())
				return true;
			if (m_project.contains("audioEvents"))
				for (const Json& event : m_project.at("audioEvents"))
				{
					const auto part = event.value("part", uint64_t{0});
					if (part != 0 && std::binary_search(m_selection.begin(), m_selection.end(), part))
						return true;
				}
			return false;
		}
		if (const std::optional<bool> points = canRunOnPoints(action))
			return *points;
		if (action == "audio.bounceSelection")
			return !selectedAudio().empty() || !selectedAudioParts().empty();
		if (action == "edit.paste" || action == "edit.pasteTime" || action == "edit.pasteAtOrigin" ||
			action == "edit.pasteRelative")
			return m_copied;
		if (action == "zoom.toSelection" || action == "zoom.toSelectionHorizontally")
			return hasSelection();
		if (action == "zoom.undo")
			return !m_undo.empty();
		if (action == "zoom.redo")
			return !m_redo.empty();
		if (action == "edit.fillRange" && !m_copied)
			return false;
		if (action == "edit.cut" || action == "edit.copy")
			return m_range ? m_range->end > m_range->start : !m_selection.empty() && projectHasFocus();
		if (action == "edit.group")
			return withoutVideo(m_selection).size() > 1;
		if (action == "edit.ungroup")
			return std::any_of(
				m_selection.begin(), m_selection.end(), [this](uint64_t id) { return m_grouped.count(id) != 0; });
		const auto found = m_rangeActions.find(action);
		return found == m_rangeActions.end() || (m_range && (!found->second || m_range->end > m_range->start));
	}

	void EventDisplay::selectNeighbour(int direction)
	{
		// From the last selected event in time going right, the first going left.
		const auto key = [](const Shown& shown) { return std::make_pair(shown.start, shown.id); };
		const auto before = [direction, &key](const Shown& a, const Shown& b)
		{ return direction < 0 ? key(a) < key(b) : key(a) > key(b); };
		const Shown* from = nullptr;
		for (const Shown& shown : m_events)
			if (std::binary_search(m_selection.begin(), m_selection.end(), shown.id) &&
				(from == nullptr || before(shown, *from)))
				from = &shown;
		if (from == nullptr)
			return;
		const Shown* to = nullptr;
		for (const Shown& shown : m_events)
			if (shown.lane == from->lane && before(shown, *from) && (to == nullptr || before(*to, shown)))
				to = &shown;
		if (to != nullptr)
		{
			select({to->id});
			revealEvent(to->id);
		}
	}

	void EventDisplay::selectFirstOn(uint64_t track)
	{
		const auto lane = std::find(m_laneTracks.begin(), m_laneTracks.end(), track);
		if (lane == m_laneTracks.end())
			return;
		const auto index = static_cast<size_t>(lane - m_laneTracks.begin());
		const Shown* first = nullptr;
		for (const Shown& shown : m_events)
			if (shown.lane == index &&
				(first == nullptr || std::make_pair(shown.start, shown.id) < std::make_pair(first->start, first->id)))
				first = &shown;
		if (first != nullptr)
		{
			select({first->id});
			revealEvent(first->id);
		}
	}

	void EventDisplay::revealEvent(uint64_t id)
	{
		const auto found =
			std::find_if(m_events.begin(), m_events.end(), [id](const Shown& shown) { return shown.id == id; });
		if (found == m_events.end() || !alive())
			return;
		const Shown& shown = *found;
		TimelineView view = m_view;
		const double across = visibleLength();
		if (across > 0.0)
		{
			if (shown.start < view.start)
				view.start = shown.start;
			else if (shown.end > view.start + across)
				view.start = std::max(shown.start, shown.end - across);
		}
		const double down = height();
		if (down > 0.0 && shown.lane + 1 < m_laneTops.size())
		{
			const double top = m_laneTops[shown.lane];
			const double bottom = m_laneTops[shown.lane + 1];
			if (top < view.top)
				view.top = top;
			else if (bottom > view.top + down)
				view.top = std::min(top, bottom - down);
		}
		if (view.start != m_view.start || view.top != m_view.top)
			setView(view);
	}

	size_t EventDisplay::laneAt(double y) const
	{
		if (y < 0.0)
			return 0;
		return static_cast<size_t>(std::upper_bound(m_laneTops.begin(), m_laneTops.end(), y) - m_laneTops.begin()) - 1;
	}

	const EventDisplay::Shown* EventDisplay::eventAt(double x, double y) const
	{
		if (y + m_view.top < 0.0)
			return nullptr;
		const size_t lane = laneAt(y + m_view.top);
		const double time = m_view.start + (x * m_view.scale);
		const Shown* found = nullptr; // the last one is drawn on top
		for (const Shown& shown : m_events)
			if (shown.lane == lane && time >= shown.start && time < shown.end)
				found = &shown;
		return found;
	}

	std::optional<size_t> EventDisplay::visibleLaneAt(double y) const
	{
		const size_t lane = laneAt(y + m_view.top);
		if (y + m_view.top < 0.0 || lane >= m_laneTracks.size())
			return std::nullopt;
		return lane;
	}

	bool EventDisplay::inLowerHalf(size_t lane, double y) const
	{
		return y + m_view.top >= (m_laneTops[lane] + m_laneTops[lane + 1]) * 0.5;
	}

	int EventDisplay::edgeAt(const Shown& shown, double x) const
	{
		const double left = (shown.start - m_view.start) / m_view.scale;
		const double right = (shown.end - m_view.start) / m_view.scale;
		if (right - left <= 3.0 * g_edge) // too narrow to have edges
			return 0;
		if (x - left <= g_edge)
			return -1;
		return right - x <= g_edge ? 1 : 0;
	}

	int EventDisplay::cornerEdgeAt(const Shown& shown, double x, double y) const
	{
		return inLowerHalf(shown.lane, y) ? edgeAt(shown, x) : 0;
	}

	bool EventDisplay::repeatHandleAt(const Shown& shown, double x, double y, const std::string& keys) const
	{
		const double top = m_laneTops[shown.lane];
		const double height = m_laneTops[shown.lane + 1] - top;
		if (height < g_repeatHeight || edgeAt(shown, x) <= 0)
			return false;
		const double into = y + m_view.top - top;
		if (keys.empty() || keys == "shift") // between the fade handle at the top and the lower corner
			return into >= height / 4.0 && into < height / 2.0;
		if ((keys != "alt" && keys != "alt+shift") || into < height / 2.0 ||
			!std::binary_search(m_selection.begin(), m_selection.end(), shown.id))
			return false;
		return std::none_of(m_events.begin(), m_events.end(), [this, &shown](const Shown& other)
			{ return other.end > shown.end && std::binary_search(m_selection.begin(), m_selection.end(), other.id); });
	}

	std::optional<TimeSpan> EventDisplay::selectionBlock() const
	{
		std::optional<TimeSpan> block;
		for (const Shown* shown : selectedEvents())
		{
			const double start = block ? std::min(block->start, shown->start) : shown->start;
			const double end = block ? std::max(block->end(), shown->end) : shown->end;
			block = TimeSpan{start, end - start};
		}
		return block;
	}

	int EventDisplay::repeatCount(double dx) const
	{
		const std::optional<TimeSpan> block = selectionBlock();
		if (!block || block->length <= 0.0)
			return 0;
		const double to = snapped(block->end() + (dx * m_view.scale), block->end());
		return std::clamp(static_cast<int>(std::floor(((to - block->end()) / block->length) + 0.5)), 0, g_maxRepeats);
	}

	void EventDisplay::areaRightDown(Rml::Event& event, double x, double y)
	{
		const bool modified =
			held(event, "ctrl_key") || held(event, "meta_key") || held(event, "shift_key") || held(event, "alt_key");
		if (modified != m_toolboxOnRightClick) // the toolbox, which chooses a tool and leaves the selection
			return;
		showToFrontMenu(x, y);
		showRegionMenu(x, y);
		// A right click on an automation track selects it, for Select All Events and Paste, and one elsewhere none
		// (#2876).
		const std::optional<size_t> lane = visibleLaneAt(y);
		const AutomationView* automation = lane ? automationAt(*lane) : nullptr;
		const std::vector<uint64_t> selected = m_laneSelection ? m_laneSelection() : std::vector<uint64_t>();
		if (m_chooseLane && // one that is selected keeps the others too, as on its row
			(automation == nullptr || std::find(selected.begin(), selected.end(), automation->id) == selected.end()))
			m_chooseLane(automation != nullptr ? automation->id : 0);
		if (automation != nullptr)
			return;
		// Where a press selects a range, the context menu acts on the range: an event selected too would show beside
		// it.
		if (toolAt(y) == Tool::RangeSelection)
			return;
		const Shown* shown = eventAt(x, y);
		const FolderPart* part = folderPartAt(x, y);
		if (shown == nullptr && part == nullptr)
			return;
		// As a press there does, it ends a range (with the tools combined), which the menu would act on instead.
		setRange(std::nullopt);
		const std::vector<uint64_t> events = shown != nullptr ? std::vector<uint64_t>{shown->id} : part->events;
		if (!std::includes(m_selection.begin(), m_selection.end(), events.begin(), events.end()))
			select(events);
		else
			++m_selectionsMade;
	}

	// The tool modifiers for a press on an event (Set Cursor Position, Split Event, Copy, Shared Copy, Disable Snapping
	// at an edge and Slip Event Content elsewhere) act on it, whatever keys they are set to; so does a copy's with the
	// constraint modifier, a restricted copy. A drag's tool modifiers that are Ctrl or Shift do so only when the press
	// becomes a drag (#474).
	bool EventDisplay::pressModifier(bool atEdge) const
	{
		return modifiers("select.setCursorPosition") || modifiers("select.splitEvent") || copyKeys(m_pressed) ||
			copyKeys(withoutModifier("dragDrop.constraintDirection", m_pressed)) ||
			modifiers(atEdge ? "sizeObjects.disableSnapping" : "select.slipContent");
	}

	void EventDisplay::areaDown(Rml::Event& event, double x, double y)
	{
		m_dragMoved = false;
		m_dragStarted = false;
		m_dragToggles = false;
		m_clickToggles = false;
		m_compTakes.clear();
		m_takeHandle = false;
		m_pressTime = now();
		m_pressedPart.clear();
		m_dragDx = 0.0;
		m_dragLanes = 0;
		m_dragLaneY = y + m_view.top;
		m_pressX = x;
		m_pressY = y;
		m_pressed = modifiersOf(event);
		if (automationDown(x, y))
		{
			showAutomationHandle(); // only a handle's drag keeps it
			return;
		}
		if (toolDown(x, y))
			return;
		const bool add = held(event, "ctrl_key") || held(event, "meta_key") || held(event, "shift_key");
		if (folderPartDown(x, y, add))
			return;
		const Shown* shown = eventAt(x, y);
		// The tool modifier Split Event (Alt) and a drag on an empty spot draws a part (reference manual p. 250).
		if (shown == nullptr && modifiers("select.splitEvent"))
		{
			if (const std::optional<size_t> lane = visibleLaneAt(y); lane && takesParts(*lane))
			{
				m_drag = Drag::DrawPart;
				return;
			}
		}
		if (shown == nullptr)
		{
			// A rectangle selects what it touches (with Ctrl or Shift, adds it); a click selects nothing.
			if (!add)
				select({});
			m_drag = Drag::Rectangle;
			return;
		}
		m_dragEvent = shown->id;
		const bool selected = std::binary_search(m_selection.begin(), m_selection.end(), shown->id);
		if (selected && !add)
			++m_selectionsMade;
		if (repeatHandleAt(*shown, x, y, m_pressed))
		{
			if (!selected)
				select({shown->id});
			m_repeatCount = 0;
			m_repeatShared = m_pressed.find("shift") != std::string::npos;
			m_drag = Drag::Repeat;
			return;
		}
		const int edge = cornerEdgeAt(*shown, x, y);
		const bool atStart = edge < 0;
		const bool atEnd = edge > 0;
		const bool clickModifier = modifiers("select.setCursorPosition") || modifiers("select.splitEvent");
		// Slip Event Content (p. 273), but at an edge, which a drag sizes.
		const bool slips = edge == 0 && modifiers("select.slipContent");
		const bool toolModifier = pressModifier(atStart || atEnd);
		m_takeHandle = !add && !toolModifier && takeHandleAt(x, y) != nullptr;
		// A fade handle (reference manual p. 383), or the event volume control (p. 401).
		if (!add && !toolModifier && (fadeDown(*shown, x, y) || volumeDown(*shown, x, y)))
			return;
		// A smart control of the volume curve editor, if it shows at x and y (reference manual pp. 400-401), or a
		// rectangle onto the volume curve, which selects the curve points in it (p. 400).
		if (!slips && (curveEditorDown(x, y) || curveRectangleDown(*shown, x, y)))
			return;
		if (add && !toolModifier)
		{
			// Ctrl or Shift and a click adds an event to the selection or, released without moving, takes it out; a
			// drag moves the selection with it.
			if (selected)
			{
				m_dragToggles = true;
			}
			else
			{
				std::vector<uint64_t> events = m_selection;
				events.push_back(shown->id);
				select(std::move(events));
			}
			m_drag = Drag::Events;
			return;
		}
		// Keys that are Ctrl or Shift and only a drag's tool modifier: released without a drag, the press adds the
		// event to the selection or takes it out, as without them (#474). Until the drag starts the selection stays
		// as it is (narrowToPressed).
		m_clickToggles = add && !clickModifier;
		if (!selected && !m_clickToggles)
			select({shown->id});
		// A crossfade's zone, where its events overlap (reference manual p. 389): dragged out of the event, it
		// removes the crossfade (p. 396); dragged across, it moves the event as a press outside the zone does.
		if (edge == 0 && !add && !toolModifier && crossfadeDown(*shown, x))
			return;
		if (atStart)
			m_drag = Drag::ResizeStart;
		else if (atEnd)
			m_drag = Drag::ResizeEnd;
		else
			m_drag = slips ? Drag::Slip : Drag::Events;
		m_resizeFrom = atStart || slips ? shown->start : shown->end;
	}

	std::string EventDisplay::pointerAt(double x, double y, const std::string& keys) const
	{
		const std::optional<size_t> lane = visibleLaneAt(y);
		if (lane && automationAt(*lane) != nullptr) // a press edits points with the tool chosen, combined or not
			return toolName(m_tool);
		const Tool tool = toolAt(y);
		if (scrubEdgeAt(x, y) != 0) // the play tool in scrub mode resizes at an audio event's lower corners
			return "resize";
		if (tool == Tool::RangeSelection && keys.find("shift") == std::string::npos)
		{
			const RangeEdge edge = rangeEdgeAt(x, y); // a press there drags the edge
			if (edge == RangeEdge::Start || edge == RangeEdge::End)
				return "resize";
			if (edge != RangeEdge::None)
				return "resizeVertical";
			// A press inside the range on one of its tracks drags its contents (reference manual p. 291), which the
			// copy tool modifier copies: the copy pointer.
			const int64_t at = samples(m_view.start + (x * m_view.scale));
			if (lane && m_range && m_range->start <= at && at < m_range->end &&
				std::find(m_range->tracks.begin(), m_range->tracks.end(), m_laneTracks[*lane]) !=
					m_range->tracks.end() &&
				(copyKeys(keys) || copyKeys(withoutModifier("dragDrop.constraintDirection", keys))))
				return "copy";
		}
		if (tool == Tool::Comp)
			return compPointer(x, y, keys);
		if (tool != Tool::ObjectSelection)
			return toolName(tool);
		// What a press with the object selection tool and the keys does (areaDown, areaUp).
		const bool split = modifiers("select.splitEvent", keys);
		const Shown* shown = eventAt(x, y);
		Shown folderPart;
		if (const FolderPart* part = folderPartAt(x, y); shown == nullptr && part != nullptr)
		{
			folderPart = asEvent(*part);
			shown = &folderPart;
		}
		if (shown == nullptr) // with the tool modifier Split Event, draws a part (reference manual p. 250)
			return split && lane && takesParts(*lane) ? toolName(Tool::Draw) : toolName(tool);
		if (shown != &folderPart && repeatHandleAt(*shown, x, y, keys)) // a pointing hand, as in the reference (p. 271)
			return "repeat";
		const int edge = cornerEdgeAt(*shown, x, y);
		const bool add = keys.find("ctrl") != std::string::npos || keys.find("shift") != std::string::npos;
		const bool toolModifier = modifiers("select.setCursorPosition", keys) || split || copyKeys(keys) ||
			copyKeys(withoutModifier("dragDrop.constraintDirection", keys)) ||
			(edge == 0 && modifiers("select.slipContent", keys)) ||
			(edge != 0 && modifiers("sizeObjects.disableSnapping", keys));
		if (add && !toolModifier) // adds the event to the selection or takes it out
			return toolName(tool);
		if (keys.empty() && takeHandleAt(x, y) != nullptr) // a pointing hand, as the repeat handle's
			return "repeat";
		if (edge != 0) // resizes it, unless the press drags a fade
			return toolModifier || fadeHandleAt(*shown, x, y) == 0 ? "resize" : toolName(tool);
		if (modifiers("select.slipContent", keys)) // a drag slips its content across (p. 273)
			return "resize";
		// A press drags the event, and with the copy tool modifier the drag copies it (reference manual p. 270): the
		// copy pointer wins over Split Event's where the same keys are both, as a press drags.
		if (copyKeys(keys) || copyKeys(withoutModifier("dragDrop.constraintDirection", keys)))
			return "copy";
		// A click with the tool modifier Split Event splits the event there (reference manual p. 268).
		return split ? toolName(Tool::Split) : toolName(tool);
	}

	void EventDisplay::heldKeys(Rml::Event& event)
	{
		std::array<bool, 4> roles = {false, held(event, "ctrl_key") || held(event, "meta_key"), held(event, "alt_key"),
			held(event, "shift_key")};
		// A modifier key going down or up itself, whether or not the key event's modifiers say so yet. One going up
		// leaves its modifier held while another key of it is down: the other Shift key, or Cmd for Ctrl.
		const bool keyEvent = event.GetId() == Rml::EventId::Keydown || event.GetId() == Rml::EventId::Keyup;
		const int key = keyEvent ? event.GetParameter<int>("key_identifier", 0) : 0;
		if (const size_t role = modifierRole(key); role != 0)
		{
			if (event.GetId() == Rml::EventId::Keydown)
				m_modifierKeys.insert(key);
			else
				m_modifierKeys.erase(key);
			roles.at(role) = std::any_of(m_modifierKeys.begin(), m_modifierKeys.end(),
				[role](int other) { return modifierRole(other) == role; });
		}
		// A key that went up where the display didn't see it, e.g. in another window: the modifiers say it's not held.
		for (auto pressed = m_modifierKeys.begin(); pressed != m_modifierKeys.end();)
			pressed = roles.at(modifierRole(*pressed)) ? std::next(pressed) : m_modifierKeys.erase(pressed);
		std::string keys = joinedKeys(roles[1], roles[2], roles[3]);
		if (keys == m_held)
			return;
		m_held = std::move(keys);
		showPointer();
	}

	void EventDisplay::areaMove(Rml::Event& event, double dx, double dy)
	{
		if (!m_dragMoved && std::abs(dx) < g_dragThreshold && std::abs(dy) < g_dragThreshold)
			return;
		m_dragMoved = true;
		m_dragMouse = {m_pressX + dx, m_pressY + dy};
		const bool constrained = restricts(event);
		if (m_drag == Drag::Automation)
		{
			automationMove(m_pressX + dx, m_pressY + dy, held(event, "shift_key"));
			return;
		}
		if (m_drag == Drag::Volume)
		{
			volumeMove(dy, event.GetParameter<int>("shift_key", 0) != 0);
			return;
		}
		if (m_drag == Drag::RangeVolume)
		{
			rangeVolumeMove(dy, event.GetParameter<int>("shift_key", 0) != 0);
			return;
		}
		if (m_drag == Drag::FadeIn || m_drag == Drag::FadeOut)
		{
			m_dragDx = dx;
			m_dragDy = dy;
			showFades();
			return;
		}
		// A crossfade dragged across its zone moves the event, as a press outside the zone does; dragged up or
		// down, it can be dragged out of the event to remove it (reference manual p. 396).
		if (m_drag == Drag::Crossfade && std::abs(dx) > std::abs(dy))
			m_drag = Drag::Events;
		if (m_drag == Drag::Crossfade)
		{
			m_dragDx = dx;
			m_dragDy = dy;
			return;
		}
		if (m_drag == Drag::ResizeStart || m_drag == Drag::ResizeEnd)
		{
			// The selection shows the size the release gives it, with the keys held now (#732).
			m_pressed = modifiersOf(event);
			m_resizeDx = dx;
			narrowToPressed();
			previewResize(resizeParameters(dx, m_drag));
			showDragInfo(); // at the mouse also while the preview's size stays the same
			return;
		}
		if (m_drag == Drag::Slip)
		{
			narrowToPressed();
			previewResize(slipParameters(dx));
			return;
		}
		if (m_drag == Drag::Repeat)
		{
			if (const int count = repeatCount(dx); count != m_repeatCount)
			{
				m_repeatCount = count;
				setLanes();
			}
			return;
		}
		if (m_drag != Drag::Events)
		{
			toolMove(m_pressX + dx, m_pressY + dy);
			return;
		}
		// The drag delay (reference manual p. 256): events move once the press is held that long.
		if (!m_dragStarted && now() - m_pressTime < m_dragDelay)
			return;
		m_dragStarted = true;
		narrowToPressed();
		const std::pair<double, double> shift = restricted(dx, dy, constrained);
		const bool vertical = constrained && shift.first == 0.0;
		const auto moved = moveShift(vertical ? 0.0 : shift.first);
		m_dragDx = vertical ? 0.0 : moved.second / m_view.scale;
		m_dragTicks = moved.first.contains("ticks") && !vertical
			? std::optional<int64_t>(moved.first.at("ticks").get<int64_t>())
			: std::nullopt;
		m_dragLanes = laneShift(shift.second);
		setLanes();
	}

	// A press that left the selection as it was for a click (m_clickToggles) drags the pressed event, as a press
	// without the keys does, unless it is selected (#1018).
	void EventDisplay::narrowToPressed()
	{
		if (!m_compTakes.empty())
			select(std::exchange(m_compTakes, {}));
		if (std::exchange(m_clickToggles, false) && !pressedSelected())
		{
			const std::vector<uint64_t> events = pressedEvents();
			selectWhere(
				[&events](const Shown& shown) { return std::binary_search(events.begin(), events.end(), shown.id); });
		}
	}

	// The Constraint Direction modifier keeps a drag across or up and down, whichever it went further (reference
	// manual pp. 256, 271).
	std::pair<double, double> EventDisplay::restricted(double dx, double dy, bool constrained)
	{
		if (!constrained)
			return {dx, dy};
		return std::abs(dx) >= std::abs(dy) ? std::make_pair(dx, 0.0) : std::make_pair(0.0, dy);
	}

	// Events only go onto tracks of their type (reference manual p. 256): audio events onto audio tracks, MIDI parts
	// onto MIDI and instrument tracks.
	int EventDisplay::laneShift(double dy) const
	{
		// A folder part's contents keep their tracks, and so does a selection with events that a folded folder hides.
		// The comp tool moves takes across only.
		if (m_laneTracks.empty() || !m_pressedPart.empty() || m_pressTool == Tool::Comp ||
			std::any_of(m_hiddenEvents.begin(), m_hiddenEvents.end(), [this](const Shown& shown)
				{ return std::binary_search(m_selection.begin(), m_selection.end(), shown.id); }))
			return 0;
		const auto lane = [this](double y) { return static_cast<int>(std::min(laneAt(y), m_laneTracks.size() - 1)); };
		const int lanes = lane(m_dragLaneY + dy) - lane(m_dragLaneY);
		if (lanes == 0)
			return 0;
		for (const Shown& shown : m_events)
		{
			if (!std::binary_search(m_selection.begin(), m_selection.end(), shown.id))
				continue;
			const int64_t target = static_cast<int64_t>(shown.lane) + lanes;
			if (target < 0 || target >= static_cast<int64_t>(m_laneTracks.size()))
				return 0;
			const std::string& to = m_laneTypes[static_cast<size_t>(target)];
			const std::string& from = m_laneTypes[shown.lane];
			bool fits = to == "midi" || to == "instrument";
			if (from == "video")
				fits = to == "video";
			else if (from == "audio")
				fits = to == "audio";
			if (!fits)
				return 0;
		}
		return lanes;
	}

	// Where a drag dx dp across moves the selection: the pressed event's snap point, or its start, snaps (reference
	// manual p. 105), and the others keep their distance to it. Shuffle moves them unsnapped, as event.shuffle
	// places them.
	std::pair<Json, double> EventDisplay::moveShift(double dx) const
	{
		const std::optional<Shown> pressed = pressedEvent();
		const double from = pressed ? pressed->snapPoint.value_or(pressed->start) : 0.0;
		return shiftTo(snapAt(from + (dx * m_view.scale), from), from, true);
	}

	// A drag of events released outside the window, where RmlUi sends no mouseup: the event area's RmlUi drag ends
	// with dragend instead. The event is not moved; another window under the mouse may take it (onDropEventElsewhere).
	// A drag of the locators, the ruler's, ends there too: they stay where it brought them.
	void EventDisplay::dragEndedOutside(Rml::Event& event)
	{
		if (m_drag == Drag::LocatorLeft || m_drag == Drag::LocatorRight || m_drag == Drag::LocatorRange ||
			m_drag == Drag::LocatorMove)
		{
			m_drag = Drag::None;
			m_dragMoved = false;
			return;
		}
		if (m_drag != Drag::Events)
			return;
		const Rml::Context* context = m_root.get() == nullptr ? nullptr : m_root->GetContext();
		const Rml::Vector2i size = context != nullptr ? context->GetDimensions() : Rml::Vector2i(0, 0);
		const auto x = event.GetParameter<float>("mouse_x", 0.0F);
		const auto y = event.GetParameter<float>("mouse_y", 0.0F);
		if (x >= 0.0F && y >= 0.0F && x < static_cast<float>(size.x) && y < static_cast<float>(size.y))
			return;
		const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
		const bool moved = m_dragMoved || std::abs(x - m_dragX) >= static_cast<float>(g_dragThreshold) * ratio ||
			std::abs(y - m_dragY) >= static_cast<float>(g_dragThreshold) * ratio;
		const bool started = m_dragStarted || now() - m_pressTime >= m_dragDelay;
		if (moved && started)
			narrowToPressed();
		m_dragMoved = false;
		m_dragStarted = false;
		m_dragToggles = false;
		m_clickToggles = false;
		m_drag = Drag::None;
		m_dragDx = 0.0;
		m_dragLanes = 0;
		setLanes();
		if (moved && started && m_dropEventElsewhere && m_pressedPart.empty())
			m_dropEventElsewhere(m_dragEvent, x, y);
		showPointer();
	}

	void EventDisplay::areaUp(Rml::Event& event)
	{
		const Drag drag = m_drag;
		if (!alive())
			return;
		if (drag == Drag::Automation) // with the keys held at the press, as its preview has them
		{
			automationUp(dpFrom(*m_lanes, event.GetParameter<float>("mouse_x", 0.0F)),
				(event.GetParameter<float>("mouse_y", 0.0F) - m_lanes->GetAbsoluteTop()) / dpRatio());
			m_dragMoved = false;
			m_drag = Drag::None;
			return;
		}
		m_pressed = modifiersOf(event); // what is held now decides, e.g. whether a drag copies
		if (std::exchange(m_resizeScrubs, false))
		{
			m_binding.send("audition.stop", Json::object());
			// A click of the play tool: no tool modifier's click of the object selection tool (Split Event, Set
			// Cursor Position).
			if (!m_dragMoved)
			{
				m_drag = Drag::None;
				return;
			}
		}
		if (drag == Drag::Rectangle || drag == Drag::Range || drag == Drag::RangeMove || drag == Drag::RangeEdge ||
			drag == Drag::RangeVolume || drag == Drag::DrawPart || drag == Drag::Comp || drag == Drag::Play ||
			drag == Drag::Click || drag == Drag::VolumePoint || drag == Drag::CurveEditor || drag == Drag::TimeWarp)
		{
			toolUp(dpFrom(*m_lanes, event.GetParameter<float>("mouse_x", 0.0F)),
				(event.GetParameter<float>("mouse_y", 0.0F) - m_lanes->GetAbsoluteTop()) / dpRatio());
			m_dragMoved = false;
			m_drag = Drag::None;
			return;
		}
		if (drag == Drag::Crossfade)
		{
			if (m_dragMoved)
				crossfadeUp((event.GetParameter<float>("mouse_y", 0.0F) - m_lanes->GetAbsoluteTop()) / dpRatio());
			m_dragMoved = false;
			m_drag = Drag::None;
			return;
		}
		if (drag == Drag::FadeIn || drag == Drag::FadeOut || drag == Drag::Volume)
		{
			if (m_dragMoved)
			{
				if (drag == Drag::Volume)
					volumeUp();
				else
					fadeUp();
			}
			m_drag = Drag::None;
			return;
		}
		if (drag == Drag::Repeat) // one undo step, as the Repeat Events dialog's
		{
			const int count = std::exchange(m_repeatCount, 0);
			m_dragMoved = false;
			m_drag = Drag::None;
			setLanes();
			if (count > 0)
				repeat(count, m_repeatShared);
			return;
		}
		if (drag != Drag::Events && drag != Drag::ResizeStart && drag != Drag::ResizeEnd && drag != Drag::Slip)
			return;
		const bool moved = std::exchange(m_dragMoved, false);
		const bool started = std::exchange(m_dragStarted, false) || now() - m_pressTime >= m_dragDelay;
		const bool toggles = std::exchange(m_dragToggles, false);
		// A drag released after the drag delay with no move since: it moves the pressed event, as areaMove would.
		if (drag == Drag::Events && moved && started)
			narrowToPressed();
		const bool clicked = std::exchange(m_clickToggles, false);
		m_drag = Drag::None;
		m_dragDx = 0.0;
		m_dragLanes = 0;
		setLanes(); // without the drag's preview
		// A click with Ctrl or Shift on a selected event, also one that moved a little before the drag delay.
		// Taken out with Group Editing, its whole edit group goes (#1668): select() would bring it back through the
		// others.
		const auto withGroup = [this]
		{
			std::vector<uint64_t> group = withEditGroups(pressedEvents());
			std::sort(group.begin(), group.end());
			return group;
		};
		if (toggles && (!moved || (drag == Drag::Events && !started)))
		{
			const std::vector<uint64_t> group = withGroup();
			std::vector<uint64_t> events = m_selection;
			events.erase(std::remove_if(events.begin(), events.end(),
							 [&group](uint64_t id) { return std::binary_search(group.begin(), group.end(), id); }),
				events.end());
			select(std::move(events));
			return;
		}
		if (clicked && (!moved || (drag == Drag::Events && !started)))
		{
			// From the selection as it is now, of the events still there (#1018).
			const bool selected = pressedSelected();
			const std::vector<uint64_t> group = selected ? withGroup() : pressedEvents();
			selectWhere(
				[this, selected, &group](const Shown& shown)
				{
					return std::binary_search(group.begin(), group.end(), shown.id)
						? !selected
						: std::binary_search(m_selection.begin(), m_selection.end(), shown.id);
				});
			return;
		}
		if (!moved && (m_pressTool == Tool::Comp || m_takeHandle))
		{
			if (m_takeHandle)
				takeHandleClick();
			else if (drag != Drag::Slip)
				compClick(m_pressX);
			return;
		}
		if (!moved)
		{
			const double at = m_view.start + (dpFrom(*m_lanes, m_dragX) * m_view.scale);
			// The tool modifier Set Cursor Position moves the project cursor there.
			if (modifiers("select.setCursorPosition"))
			{
				m_binding.send("transport.locate", {{"position", samples(at)}});
				return;
			}
			// The tool modifier Split Event (Alt) and a click splits the event there (reference manual p. 268),
			// snapped.
			if (modifiers("select.splitEvent"))
			{
				const time::Position snapped = snapAt(at, std::nullopt);
				edit("event.split",
					{{"events", pressedEvents()},
						{"positions", {time::toSamples(snapped, m_time.tempo, m_time.sampleRate)}},
						{"zeroCrossing", m_snap.zeroCrossing}});
			}
			return;
		}
		const double dx = (event.GetParameter<float>("mouse_x", 0.0F) - m_dragX) / dpRatio();
		const double dy = (event.GetParameter<float>("mouse_y", 0.0F) - m_dragY) / dpRatio();
		if (drag != Drag::Events)
		{
			// Not if the pressed event went meanwhile: the selection's edges move as far as its edge.
			if (!pressedEvent())
			{
				endResize();
				showProject();
				return;
			}
			resizeUp(drag == Drag::Slip ? slipParameters(dx) : resizeParameters(dx, drag));
			return;
		}
		// Released before the drag delay: neither a move nor a click.
		if (!started)
			return;
		// Dropped outside the display on what takes the event instead (onDropEvent).
		if (Rml::Element* target = event.GetTargetElement(); m_dropEvent && m_pressedPart.empty() &&
			target != nullptr && !inside(target, m_root.get()) && m_dropEvent(m_dragEvent, *target))
			return;
		if (const auto drop =
				trackAt(event.GetParameter<float>("mouse_x", 0.0F), event.GetParameter<float>("mouse_y", 0.0F));
			drop && m_dropOnChordTrack && m_pressedPart.empty())
			if (const auto lane = std::find(m_laneTracks.begin(), m_laneTracks.end(), drop->first);
				m_laneTypes[static_cast<size_t>(lane - m_laneTracks.begin())] == "chord")
			{
				m_dropOnChordTrack();
				return;
			}
		const bool constrained = restricts(event);
		if (constrained)
			m_pressed = withoutModifier("dragDrop.constraintDirection", m_pressed);
		const std::pair<double, double> shift = restricted(dx, dy, constrained);
		const int lanes = laneShift(shift.second);
		const bool comps = m_pressTool == Tool::Comp; // its modifier keys do other things (compDown)
		const bool shared = !comps && modifiers("dragDrop.sharedCopy");
		const bool copy = !comps && (shared || modifiers("dragDrop.copy"));
		if (constrained && shift.first == 0.0)
		{
			// Up or down only: onto other tracks at the same time, or nowhere. A copy that stays on its track, or
			// points at a track of its type's wrong kind, makes no copy on top of the original.
			if (lanes != 0)
				moveSelection({{"delta", 0}}, lanes, copy, shared);
			return;
		}
		// Shuffle (reference manual p. 106): the selection trades places with the events it is dragged among. Video
		// events don't shuffle (#198).
		if (m_snap.on && m_snap.type == engine::SnapType::Shuffle && !copy && !comps && lanes == 0 &&
			withoutVideo(m_selection).size() == m_selection.size())
		{
			double start = 1e300;
			for (const Shown* shown : selectedEvents())
				start = std::min(start, shown->start);
			edit("event.shuffle",
				{{"events", m_selection}, {"position", samples(start + (shift.first * m_view.scale))}});
			return;
		}
		moveSelection(moveShift(shift.first).first, lanes, copy, shared);
	}

	// The pressed event's edge snaps, unless the tool modifier Disable Snapping is held; the selection's edges move as
	// far.
	Json EventDisplay::resizeParameters(double dx, Drag drag) const
	{
		const double to = m_resizeFrom + (dx * m_view.scale);
		Json parameters =
			shiftTo(modifiers("sizeObjects.disableSnapping") ? time::Position{time::TimeBase::Linear, samples(to)}
															 : snapAt(to, m_resizeFrom),
				m_resizeFrom)
				.first;
		parameters["events"] = m_selection;
		parameters["edge"] = drag == Drag::ResizeStart ? "start" : "end";
		const bool takes = m_pressTool == Tool::Comp;
		parameters["takes"] = takes;
		parameters["mode"] = g_sizingModes.at(takes ? 0 : static_cast<size_t>(m_sizing));
		parameters["zeroCrossing"] = m_snap.zeroCrossing;
		parameters["wholeGroups"] = true;
		return parameters;
	}

	Json EventDisplay::slipParameters(double dx) const
	{
		const double distance = std::abs(dx) * m_view.scale;
		Json parameters = {{"events", m_selection}, {"wholeGroups", true}};
		const int64_t sign = dx < 0.0 ? -1 : 1;
		const engine::SnapType type = m_snap.type;
		if (!m_snap.on ||
			(type != engine::SnapType::Grid && type != engine::SnapType::GridRelative &&
				type != engine::SnapType::GridCursor && type != engine::SnapType::EventsGridCursor))
		{
			parameters["delta"] = sign * samples(distance);
			return parameters;
		}
		const time::Position step = engine::gridStep(m_snap.grid(), snapGrid(), samples(m_resizeFrom));
		const bool musical = step.base == time::TimeBase::Musical;
		const int64_t by = musical ? m_time.tempo.toTicks(m_resizeFrom + distance) - m_time.tempo.toTicks(m_resizeFrom)
								   : samples(distance);
		parameters[musical ? "ticks" : "delta"] = sign * ((by + (step.value / 2)) / step.value) * step.value;
		return parameters;
	}

	void EventDisplay::previewResize(Json parameters)
	{
		m_resizeWanted = std::move(parameters);
		askResizePreview();
	}

	// One preview on its way at a time; when it is in, the latest one wanted, if that's another.
	void EventDisplay::askResizePreview()
	{
		if (m_resizeAsking || m_resizeWanted.is_null() || m_resizeWanted == m_resizeAsked)
			return;
		m_resizeAsked = m_resizeWanted;
		m_resizeAsking = true;
		m_binding.send(m_resizeAsked.contains("edge") ? "event.previewResize" : "event.previewSlip", m_resizeAsked,
			[this, gesture = m_resizeGesture, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_resizeAsking = false;
				if (gesture == m_resizeGesture)
				{
					// One that fails, e.g. for a locked event, shows the events as they are, as the release leaves
					// them.
					m_resizePreview = result.ok() ? result.value : Json();
					// The play tool's resize in scrub mode scrubs what the event plays at the edge the release
					// gives it (reference manual p. 268).
					if (m_resizeScrubs && result.ok())
						for (const Json& event : result.value.at("audioEvents"))
							if (event.at("id") == m_dragEvent)
								scrubEdge(event.at("clip").get<uint64_t>(), event.at("offset").get<int64_t>(),
									event.at("length").get<int64_t>());
					showProject();
				}
				askResizePreview();
			});
	}

	void EventDisplay::resizeProjectChanged()
	{
		if (m_resizeLanded)
		{
			// The first project after a release's resize shows it: its preview has done its part.
			m_resizeLanded = false;
			m_releasedPreview = Json();
		}
		if (!m_resizeWanted.is_null())
		{
			// Changed during the drag (an undo, another client's edit): the preview is asked again.
			m_resizeAsked = Json();
			askResizePreview();
		}
	}

	void EventDisplay::resizeKeysChanged()
	{
		if ((m_drag != Drag::ResizeStart && m_drag != Drag::ResizeEnd) || !m_dragMoved || m_held == m_pressed)
			return;
		m_pressed = m_held; // e.g. Disable Snapping, without the mouse moving
		previewResize(resizeParameters(m_resizeDx, m_drag));
	}

	void EventDisplay::endResize()
	{
		++m_resizeGesture;
		m_resizeWanted = Json();
		m_resizeAsked = Json();
		m_resizePreview = Json();
	}

	void EventDisplay::resizeUp(Json parameters)
	{
		// The preview stays until a project answer after the resize shows it, which then looks the same. If the
		// resize fails, or the preview shown isn't the release's, the project is asked for: a resize that changes
		// nothing announces nothing.
		// A drag that starts meanwhile has its own preview over this one, and the engine resizes from where this
		// release leaves the events.
		const bool previewed = !m_resizeAsking && parameters == m_resizeAsked && !m_resizePreview.is_null();
		if (!m_resizePreview.is_null())
			m_releasedPreview = m_resizePreview;
		endResize();
		m_resizeLanded = false;
		const char* command = parameters.contains("edge") ? "event.resize" : "event.slip";
		m_binding.send(command, std::move(parameters),
			[this, previewed, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (!result.ok())
					showRefusal(result.error);
				// Its preview goes with the next project. A client gets its answers in order, and a later release's
				// preview is asked after this resize, so this answer can't come after a later release's preview.
				m_resizeLanded = true;
				if (!result.ok() || !previewed)
					requestProject();
			});
	}

	bool EventDisplay::cancelResize()
	{
		if (m_drag != Drag::ResizeStart && m_drag != Drag::ResizeEnd && m_drag != Drag::Slip)
			return false;
		m_drag = Drag::None;
		m_dragMoved = false;
		if (std::exchange(m_resizeScrubs, false))
			m_binding.send("audition.stop", Json::object());
		const bool shown = !m_resizePreview.is_null();
		endResize();
		if (shown)
			showProject();
		showPointer();
		showDragInfo();
		return true;
	}

	bool EventDisplay::cancelMove()
	{
		if (m_drag != Drag::Events || !m_dragMoved || !m_dragStarted)
			return false;
		m_drag = Drag::None;
		m_dragMoved = false;
		m_dragStarted = false;
		m_dragToggles = false;
		m_clickToggles = false;
		m_dragDx = 0.0;
		m_dragTicks.reset();
		m_dragLanes = 0;
		setLanes(); // without the drag's preview and its info tip
		return true;
	}

	void EventDisplay::showDragInfo()
	{
		if (m_dragInfo == nullptr)
			return;
		const bool moving = m_drag == Drag::Events && m_dragMoved && m_dragStarted;
		const bool resizing = (m_drag == Drag::ResizeStart || m_drag == Drag::ResizeEnd) && m_dragMoved;
		const std::optional<Shown> pressed = moving || resizing ? pressedEvent() : std::nullopt;
		m_dragInfo->SetClass("shown", pressed.has_value());
		if (!pressed)
			return;
		// A resize's events are already the preview's; a move's are where they are, and show where it takes them.
		const TimeSpan span = movedSpan(*pressed);
		const double start = span.start;
		const double end = span.start + span.length;
		// The positions are the user's data, as the pseudo localization sees them.
		const std::array<std::pair<const char*, std::string>, 3> rows = {{
			{"start",
				localizedRml(m_strings, "eventDisplay.dragStart", {{"position", formatTime(m_format, start, m_time)}})},
			{"end", localizedRml(m_strings, "eventDisplay.dragEnd", {{"position", formatTime(m_format, end, m_time)}})},
			{"length",
				localizedRml(
					m_strings, "eventDisplay.dragLength", {{"length", formatLength(m_format, start, end, m_time)}})},
		}};
		for (const auto& [row, rml] : rows)
			if (Rml::Element* element = m_dragInfo->QuerySelector(std::string(".") + row);
				element != nullptr && element->GetInnerRML() != rml)
				element->SetInnerRML(rml);
		// At the mouse, on the sides of it with more room: below and right of it in the lanes' upper left quarter,
		// above it in their lower half and left of it in their right half. Within the lanes, also when the mouse is
		// dragged out of them.
		const double x = std::clamp(m_dragMouse.first, 0.0, std::max(0.0, width()));
		const double y = std::clamp(m_dragMouse.second, 0.0, std::max(0.0, height()));
		const bool before = x > width() / 2.0;
		const bool above = y > height() / 2.0;
		m_dragInfo->SetClass("before", before);
		m_dragInfo->SetClass("above", above);
		const auto dp = [](double at) { return Rml::Property(static_cast<float>(at), Rml::Unit::DP); };
		m_dragInfo->RemoveProperty(before ? Rml::PropertyId::Left : Rml::PropertyId::Right);
		m_dragInfo->RemoveProperty(above ? Rml::PropertyId::Top : Rml::PropertyId::Bottom);
		if (before)
			m_dragInfo->SetProperty(Rml::PropertyId::Right, dp(width() - x));
		else
			m_dragInfo->SetProperty(Rml::PropertyId::Left, dp(x));
		if (above)
			m_dragInfo->SetProperty(Rml::PropertyId::Bottom, dp(height() - y));
		else
			m_dragInfo->SetProperty(Rml::PropertyId::Top, dp(y));
	}

	bool EventDisplay::copyKeys(const std::string& keys) const
	{
		const auto copies = {"dragDrop.copy", "dragDrop.sharedCopy"};
		return std::any_of(copies.begin(), copies.end(),
			[this, &keys](const char* action)
			{
				const auto found = m_toolModifiers.find(action);
				return found != m_toolModifiers.end() && !found->second.empty() && found->second == keys;
			});
	}

	bool EventDisplay::holdsModifier(const char* action, const std::string& keys) const
	{
		const auto found = m_toolModifiers.find(action);
		if (found == m_toolModifiers.end() || found->second.empty())
			return false;
		const std::array<bool, 3> held = modifierFlags(keys);
		const std::array<bool, 3> wanted = modifierFlags(found->second);
		bool any = false;
		for (size_t i = 0; i < held.size(); ++i)
			if (wanted[i])
			{
				if (!held[i])
					return false;
				any = true;
			}
		return any;
	}

	std::string EventDisplay::withoutModifier(const char* action, const std::string& keys) const
	{
		const auto found = m_toolModifiers.find(action);
		if (found == m_toolModifiers.end() || found->second.empty())
			return keys;
		return withoutKeys(keys, found->second);
	}

	// The Constraint Direction tool modifier restricts a drag of events, unless the keys held are a copy's tool
	// modifier.
	bool EventDisplay::restricts(Rml::Event& event) const
	{
		const std::string keys = modifiersOf(event);
		return holdsModifier("dragDrop.constraintDirection", keys) && !copyKeys(keys);
	}

	void EventDisplay::moveSelection(Json shift, int lanes, bool copy, bool shared)
	{
		// The tool modifiers Copy (Alt) and Shared Copy (Alt and Shift) copy (reference manual pp. 270-271).
		const char* command = copy ? "event.copy" : "event.move";
		if (copy)
			shift["shared"] = shared;
		if (lanes == 0)
		{
			shift["events"] = m_selection;
			edit(command, std::move(shift), copy);
			return;
		}
		// Onto other tracks, each event as many lanes down as the drag went.
		std::map<uint64_t, std::vector<uint64_t>> byTrack;
		for (const Shown& shown : m_events)
			if (std::binary_search(m_selection.begin(), m_selection.end(), shown.id))
				byTrack[m_laneTracks[static_cast<size_t>(static_cast<int64_t>(shown.lane) + lanes)]].push_back(
					shown.id);
		moveOnto(std::move(shift), byTrack, copy);
	}

	void EventDisplay::moveOnto(Json shift, const std::map<uint64_t, std::vector<uint64_t>>& byTrack, bool copy)
	{
		const char* command = copy ? "event.copy" : "event.move";
		if (byTrack.empty())
			return;
		// Each event onto its own track, in one command, so that copies of a group stay one (#2908).
		shift["events"] = Json::array();
		shift["tracks"] = Json::array();
		for (const auto& [track, events] : byTrack)
			for (const uint64_t event : events)
			{
				shift["events"].push_back(event);
				shift["tracks"].push_back(track);
			}
		std::map<uint64_t, Json> extensions;
		for (const Json& track : m_project.at("tracks"))
			extensions[track.at("id").get<uint64_t>()] = track.at("extension");
		// The places in events of those that leave a track with an extension, which the result keeps.
		std::vector<size_t> leaving;
		for (const Json& event : m_project.at("audioEvents"))
		{
			const auto& events = shift.at("events");
			const auto found = std::find(events.begin(), events.end(), event.at("id"));
			if (found == events.end() || event.value("part", uint64_t{0}) != 0)
				continue;
			const auto place = static_cast<size_t>(found - events.begin());
			const Json& extension = extensions[event.at("track").get<uint64_t>()];
			if (!extension.is_null() && extensions[shift.at("tracks").at(place).get<uint64_t>()] != extension)
				leaving.push_back(place);
		}
		edit(command, std::move(shift), copy,
			[this, leaving = std::move(leaving)](const Json& result)
			{
				std::vector<uint64_t> left;
				left.reserve(leaving.size());
				for (const size_t place : leaving)
					left.push_back(result.at("events").at(place).get<uint64_t>());
				if (!left.empty() && m_leftExtension)
					m_leftExtension(std::move(left));
			});
	}

	void EventDisplay::doubleClick(Rml::Event& event)
	{
		if (!alive() || !inside(event.GetTargetElement(), m_area))
			return;
		const double x = dpFrom(*m_lanes, event.GetParameter<float>("mouse_x", 0.0F));
		const double y = (event.GetParameter<float>("mouse_y", 0.0F) - m_lanes->GetAbsoluteTop()) / dpRatio();
		m_pressed = modifiersOf(event);
		if (automationDoubleClick(x, y))
			return;
		if (m_pressTool != Tool::ObjectSelection)
		{
			if (toolDoubleClick(x, y))
				m_drag = Drag::None; // the second press's release does nothing more
			return;
		}
		if (m_takeHandle) // two clicks on a take's handle toggle it (reference manual p. 228)
			return;
		if (const Shown* shown = eventAt(x, y); shown != nullptr)
		{
			// Outside a crossfade, an audio event opens in the sample editor (reference manual p. 613), an audio part
			// in the audio part editor (p. 692), a MIDI part in its MIDI editor (p. 87).
			if (!openCrossfadeAt(*shown, m_view.start + (x * m_view.scale)))
			{
				for (const Json& audio : m_project.value("audioEvents", Json::array()))
					if (audio.at("id") == shown->id)
					{
						if (m_openSampleEditor)
							m_openSampleEditor(shown->id);
						else
							m_binding.send("sampleEditor.open", {{"event", shown->id}});
					}
				for (const char* type : {"audioParts", "midiParts"})
					for (const Json& part : m_project.value(type, Json::array()))
						if (part.at("id") == shown->id)
						{
							if (m_openEditor)
								m_openEditor({shown->id});
							else
								m_binding.send("editor.open", {{"editor", "window"}, {"parts", {shown->id}}});
						}
			}
			return;
		}
		if (const FolderPart* part = folderPartAt(x, y))
		{
			openFolderPart(*part);
			return;
		}
		if (y + m_view.top < 0.0)
			return;
		const std::optional<size_t> found = visibleLaneAt(y);
		// Below the tracks, a new MIDI track, or what onAddTrack's listener adds (reference manual p. 198).
		if (!found)
		{
			if (m_addTrack)
				m_addTrack();
			else
				m_binding.send("track.add", {{"type", "midi"}});
			return;
		}
		const size_t lane = *found;
		if (!takesParts(lane))
			return;
		// A one-bar part where the click is (reference manual p. 251), or one between the locators; on audio tracks
		// only that (p. 250).
		const double seconds = m_view.start + (x * m_view.scale);
		const int64_t sample = samples(seconds);
		time::Ticks start = 0;
		time::Ticks end = 0;
		if (m_left < m_right && sample >= m_left && sample < m_right)
		{
			start = m_time.tempo.toTicks(m_left, m_time.sampleRate);
			end = m_time.tempo.toTicks(m_right, m_time.sampleRate);
		}
		else if (m_laneTypes[lane] == "audio")
		{
			return;
		}
		else
		{
			const int64_t bar = m_time.signatures.toBarsBeats(m_time.tempo.toTicks(seconds)).bar;
			start = m_time.signatures.barStart(bar);
			end = m_time.signatures.barStart(bar + 1);
		}
		m_drag = Drag::None;
		addPart(lane, start, end);
	}

	bool EventDisplay::takesParts(size_t lane) const
	{
		const std::string& type = m_laneTypes[lane];
		return type == "audio" || type == "midi" || type == "instrument";
	}

	void EventDisplay::addPart(size_t lane, time::Ticks start, time::Ticks end)
	{
		int64_t position = start;
		int64_t length = end - start;
		if (m_laneLinear[lane])
		{
			position = m_time.tempo.toSamples(start, m_time.sampleRate);
			length = m_time.tempo.toSamples(end, m_time.sampleRate) - position;
		}
		// On a lane of a track whose lanes show, on that lane (#99); a pattern event on a track whose Event Type is
		// Pattern Event (reference manual p. 251, #1122).
		const bool audio = m_laneTypes[lane] == "audio";
		engine::Json parameters = {{"track", m_laneTracks[lane]}, {"position", position}, {"length", length},
			{"lane", std::max(m_laneTakes[lane], 0)}};
		if (!audio)
			parameters["byEventType"] = true;
		m_binding.send(audio ? "audioPart.add" : "midiPart.add", parameters,
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					select({result.value.at("part").at("id").get<uint64_t>()});
			});
	}
}
