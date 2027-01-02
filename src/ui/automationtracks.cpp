// SPDX-License-Identifier: GPL-3.0-or-later
// Automation tracks (#121, reference manual pp. 870-880, docs/features/automation-tracks.md): the event display's
// lanes for a track's automation, their curves and static value lines, and the tools on them. Every edit goes to the
// engine as automationLane.* and automationPoint.* commands, one undo step each.
#include "ui/eventdisplay.h"
#include "ui/stringtable.h"

#include "engine/audio/automation.h"
#include "engine/document/automationtrim.h"
#include "engine/document/stripparameters.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Property.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <tuple>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		constexpr double g_pointReach = 5.0;    // dp around a point that a press takes
		constexpr double g_bendWidth = 20.0;    // dp between two points from which their segment has a Bézier handle
		constexpr double g_bendHeight = 4.0;    // and dp between their values: none on a level line
		constexpr double g_editorEdge = 6.0;    // dp either side of the automation event editor's borders
		constexpr double g_editorCorner = 12.0; // dp: its top corners tilt, the middle of its top scales
		constexpr double g_editorMargin = 10.0; // dp between the editor's box and the points in it
		constexpr double g_volumeFloor = -60.0; // dB at the bottom of a volume lane
		constexpr double g_reduction = 2.0;     // dp that a drawn curve may stray from the points it keeps
		constexpr int g_sinePoints = 16;        // points per period of the line tool's sine
		constexpr double g_pi = 3.14159265358979323846;

		Rml::Property dp(double value)
		{
			return {static_cast<float>(value), Rml::Unit::DP};
		}

		// What a track's automationLane.targets depend on in the project: the track, its channel, the channel's
		// plugins, the track's lanes, without their points, and a MIDI track's instrument channel (#639).
		std::string targetsKey(const Json& project, uint64_t track)
		{
			Json key = Json::array({project.value("maxVolume", Json())}); // volume's range
			uint64_t channel = 0;
			bool midi = false;
			for (const Json& each : project.at("tracks"))
				if (each.at("id") == track)
				{
					key.push_back(each);
					channel = each.value("channel", uint64_t{0});
					midi = each.value("type", "") == "midi";
				}
			Json slots = Json::array();
			uint64_t instrument = 0;
			for (const Json& each : project.at("channels"))
				if (each.at("id") == channel)
				{
					key.push_back(each);
					slots = each.value("slots", Json::array());
					if (midi)
						instrument = each.value("output", uint64_t{0});
				}
			for (const Json& each : project.at("channels"))
				if (instrument != 0 && each.at("id") == instrument)
					key.push_back(each);
			for (const Json& each : project.at("busses"))
				if (each.at("id") == track)
				{
					key.push_back(each);
					slots = each.value("slots", Json::array());
				}
			for (const Json& each : project.at("slots"))
				if (std::find(slots.begin(), slots.end(), each.at("id")) != slots.end())
					key.push_back(each);
			for (const Json& lane : project.at("automation"))
				if (lane.at("track") == track || lane.value("bus", uint64_t{0}) == track)
					key.push_back({lane.at("id"), lane.at("target")});
			return key.dump();
		}

		// Whether a VCA fader controls the track's channel, whose volume automation track then shows the curve it
		// plays through it (reference manual p. 519).
		bool underVca(const Json& project, uint64_t track)
		{
			uint64_t channel = 0;
			for (const Json& each : project.at("tracks"))
				if (each.at("id") == track)
					channel = each.value("channel", uint64_t{0});
			const Json groups = project.value("linkGroups", Json::array());
			return channel != 0 &&
				std::any_of(groups.begin(), groups.end(),
					[channel](const Json& group)
					{
						const Json& channels = group.at("channels");
						return group.value("vca", uint64_t{0}) != 0 &&
							std::find(channels.begin(), channels.end(), channel) != channels.end();
					});
		}

		bool has(const std::string& keys, const char* key)
		{
			return keys.find(key) != std::string::npos;
		}

		// Ramer-Douglas-Peucker: keeps the points of path from first to last that stray more than g_reduction from
		// the line between those kept (reference manual p. 873: the number of drawn events is reduced).
		void reduce(
			const std::vector<std::pair<double, double>>& path, size_t first, size_t last, std::vector<bool>& keep)
		{
			if (last <= first + 1)
				return;
			const auto [x0, y0] = path[first];
			const auto [x1, y1] = path[last];
			const double length = std::hypot(x1 - x0, y1 - y0);
			double farthest = 0.0;
			size_t at = first;
			for (size_t i = first + 1; i < last; ++i)
			{
				const auto [x, y] = path[i];
				const double distance = length > 0.0
					? std::abs(((x1 - x0) * (y0 - y)) - ((x0 - x) * (y1 - y0))) / length
					: std::hypot(x - x0, y - y0);
				if (distance > farthest)
				{
					farthest = distance;
					at = i;
				}
			}
			if (farthest <= g_reduction)
				return;
			keep[at] = true;
			reduce(path, first, at, keep);
			reduce(path, at, last, keep);
		}

		bool isVolume(const Json& info)
		{
			return info.at("target").at("type") == "volume";
		}

		// Whether the lane's ramps move the linear gain in a straight line, as the engine plays them: a volume, a send
		// level or the pre gain.
		bool playsAsGain(const Json& info)
		{
			const Json& target = info.at("target");
			const Json& type = target.at("type");
			return type == "volume" || type == "sendLevel" ||
				(type == "strip" && target.at("parameter") == engine::StripParameter::PreGain);
		}

		const char* shapeName(engine::AutomationShape shape)
		{
			switch (shape)
			{
			case engine::AutomationShape::Step:
				return "step";
			case engine::AutomationShape::Curve:
				return "curve";
			case engine::AutomationShape::Linear:
				break;
			}
			return "linear";
		}

		engine::AutomationShape shapeOf(const std::string& name)
		{
			if (name == "step")
				return engine::AutomationShape::Step;
			return name == "curve" ? engine::AutomationShape::Curve : engine::AutomationShape::Linear;
		}
	}

	// ponytail: a volume lane shows -60 dB to the maximum in a straight line; the mixer faders' scale
	// (widgets::volumePosition) when lanes should follow it.
	double EventDisplay::displayValue(const Json& info, double value)
	{
		if (!info.is_object())
			return 0.0;
		const double minimum = info.at("minimum").get<double>();
		const double maximum = info.at("maximum").get<double>();
		const double bottom = isVolume(info) ? g_volumeFloor : minimum;
		return maximum > bottom ? std::clamp((value - bottom) / (maximum - bottom), 0.0, 1.0) : 0.0;
	}

	double EventDisplay::targetValue(const Json& info, double value)
	{
		const double minimum = info.at("minimum").get<double>();
		const double maximum = info.at("maximum").get<double>();
		value = std::clamp(value, 0.0, 1.0);
		if (isVolume(info))
			return value <= 0.0 ? minimum : g_volumeFloor + (value * (maximum - g_volumeFloor));
		const double result = minimum + (value * (maximum - minimum));
		return info.value("stepped", false) ? std::round(result) : result;
	}

	// ponytail: a trim curve shows as many dB as the lane's curve does, half of them up and half down, so that both
	// move alike; a larger change shows at the edge, with a scale of its own if that isn't enough.
	double EventDisplay::shownValue(const AutomationView& lane, double value)
	{
		if (!lane.trims || !lane.info.is_object())
			return displayValue(lane.info, value);
		return 0.5 + (value / (lane.info.at("maximum").get<double>() - g_volumeFloor));
	}

	double EventDisplay::pointValue(const AutomationView& lane, double value)
	{
		if (!lane.trims)
			return targetValue(lane.info, value);
		const double maximum = lane.info.at("maximum").get<double>();
		const double span = maximum - lane.info.at("minimum").get<double>(); // the engine's limit of a change
		return std::clamp((value - 0.5) * (maximum - g_volumeFloor), -span, span);
	}

	bool EventDisplay::editsTrim(uint64_t lane) const
	{
		const auto found = m_automation.find(lane);
		return found != m_automation.end() && found->second.trims;
	}

	void EventDisplay::addAutomationActions()
	{
		// Delete removes the selected automation points rather than events (reference manual p. 878).
		const std::function<void()> deleteEvents = m_actions.at("edit.delete");
		m_actions["edit.delete"] = [this, deleteEvents]
		{
			if (m_automationRange)
			{
				// The curve in a range of an automation track: with virgin territory a gap (p. 881).
				const AutomationRange range = *m_automationRange;
				if (unaddedLane(range.lane) == nullptr)
					edit("automation.delete",
						{{"lanes", Json::array({range.lane})}, {"start", range.start}, {"end", range.end}});
				return;
			}
			if (m_selectedPoints.empty())
			{
				deleteEvents();
				return;
			}
			Json commands = Json::array();
			for (const auto& [lane, points] : m_selectedPoints)
				if (!points.empty())
					commands.push_back({{"command", "automationPoint.remove"},
						{"parameters",
							{{"lane", lane}, {"points", std::vector<uint64_t>(points.begin(), points.end())},
								{"trim", editsTrim(lane)}}}});
			selectPoints({});
			edit("history.transaction",
				{{"description", m_strings.text("undo.deleteAutomationPoints")}, {"commands", std::move(commands)}});
		};
		// Cut, Copy and Paste act on the selected points too, and on those in a range of an automation track, which Cut
		// takes out as Delete does (#2876). Of the points and what the range clipboard has, Paste takes what was copied
		// last.
		for (const auto& [action, command] :
			{std::pair{"edit.cut", "automationPoint.cut"}, std::pair{"edit.copy", "automationPoint.copy"}})
			m_actions[action] = [this, command = std::string(command), events = m_actions.at(action)]
			{
				if (!automationSelected())
					events();
				else if (Json lanes = selectedPointLanes(command == "automationPoint.cut");
					projectHasFocus() && !lanes.empty())
					edit(command, {{"lanes", std::move(lanes)}});
			};
		m_actions["edit.paste"] = [this, events = m_actions.at("edit.paste")]
		{
			if (m_copiedPoints.is_null())
				events();
			else
				pastePoints();
		};
		m_subscriptions.push_back(m_binding.on(
			"automationPoint.copied", [this](const engine::Event& event) { m_copiedPoints = event.data; }));
		for (const char* other : {"rangeClipboard.changed", "project.reset"})
			m_subscriptions.push_back(m_binding.on(other, [this](const engine::Event&) { m_copiedPoints = nullptr; }));
		// Virgin territory isn't an undo step: the curves show their gaps anew when the settings change. The Last
		// Touched Parameter setting comes with the same event (reference manual pp. 880, 894, #123).
		m_subscriptions.push_back(m_binding.on("automation.changed",
			[this](const engine::Event& event)
			{
				showAutomationSettings(event.data);
				requestProject();
			}));
		// The automation track of a lane that is written turns red (reference manual p. 872).
		m_subscriptions.push_back(m_binding.on("automation.writing",
			[this](const engine::Event& event)
			{
				const std::set<uint64_t> before = std::exchange(m_writingLanes, {});
				for (const Json& lane : event.data.at("writingLanes"))
				{
					const auto id = lane.get<uint64_t>();
					m_writingLanes.insert(id);
					// Reveal Parameter on Write (p. 894); not again while it writes, so that it can be hidden.
					if (m_revealOnWrite && before.count(id) == 0)
						m_toReveal.insert(id);
				}
				if (revealWritten())
					reload();
				else
					showAutomationLanes();
			}));
		// The last touched parameters: the parameter selector lists them at the top (p. 880), and Show at Top moves
		// the touched parameter's automation track to the top of the track's.
		m_subscriptions.push_back(m_binding.on("automation.touched",
			[this](const engine::Event& event)
			{
				m_touched = event.data.at("touched");
				if (m_lastTouchedParameter == "atTop")
					moveTouchedToTop();
			}));
		// The setting is the project's: another project brings its own.
		const auto readSettings = [this]
		{
			m_binding.send("automation.get", Json::object(),
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok())
						showAutomationSettings(result.value);
				});
		};
		m_subscriptions.push_back(m_binding.on("project.reset",
			[this, readSettings](const engine::Event&)
			{
				m_writingLanes.clear(); // the old project's write passes
				m_toReveal.clear();
				readSettings();
			}));
		readSettings();
		requestTouched();
	}

	void EventDisplay::showAutomationSettings(const Json& settings)
	{
		m_lastTouchedParameter = settings.value("lastTouchedParameter", m_lastTouchedParameter);
		m_followsEvents = settings.value("followsEvents", m_followsEvents);
		m_revealOnWrite = settings.value("revealOnWrite", m_revealOnWrite);
		const bool trim = settings.value("trim", m_trimAll);
		const bool data = settings.value("showDataOnTracks", m_dataOnTracks);
		// The volume lanes' tools edit the other curve, or the events show on the automation tracks or no longer.
		const bool changed = trim != m_trimAll || data != m_dataOnTracks;
		m_trimAll = trim;
		m_dataOnTracks = data;
		if (changed)
			reload();
		m_writeMode = settings.value("writeMode", m_writeMode);
		showAutomationMode();
	}

	void EventDisplay::requestTouched()
	{
		// The list is read anew with every project read too, e.g. after a project was loaded.
		m_binding.send("automation.touched", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_touched = result.value.at("touched");
				if (m_lastTouchedParameter == "atTop")
					moveTouchedToTop();
			});
	}

	void EventDisplay::addBusRows(Json& project)
	{
		// As the reference shows its input and output channels in the track list once they write automation (reference
		// manual p. 238), below the tracks; and as long as they have lanes.
		std::set<uint64_t> automated;
		for (Json& lane : project.at("automation"))
			if (const auto bus = lane.value("bus", uint64_t{0}); bus != 0)
			{
				lane["track"] = bus;
				automated.insert(bus);
			}
		for (const Json& bus : project.at("busses"))
			if (const auto id = bus.at("id").get<uint64_t>();
				automated.count(id) != 0 || bus.value("writeAutomation", false))
				project.at("tracks").push_back({{"id", id}, {"type", "bus"}, {"name", bus.at("name")},
					{"color", nullptr}, {"timeBase", "musical"}, {"parent", 0}, {"channel", 0}, {"enabled", true},
					{"frozen", nullptr}, {"writeAutomation", bus.value("writeAutomation", false)}});
	}

	bool EventDisplay::isBus(uint64_t track) const
	{
		if (!m_project.is_object())
			return false;
		const Json& tracks = m_project.at("tracks");
		return std::any_of(tracks.begin(), tracks.end(),
			[track](const Json& each) { return each.at("id") == track && each.at("type") == "bus"; });
	}

	void EventDisplay::readAutomation(const Json& project)
	{
		std::map<uint64_t, bool> linear;
		std::map<uint64_t, bool> trimming;
		for (const Json& track : project.at("tracks"))
		{
			linear[track.at("id").get<uint64_t>()] = track.at("timeBase") == "linear";
			trimming[track.at("id").get<uint64_t>()] = track.value("trimAutomation", false);
		}
		std::map<uint64_t, AutomationView> lanes;
		const auto readLane = [&](const Json& json)
		{
			AutomationView lane;
			lane.id = json.at("id").get<uint64_t>();
			lane.track = json.at("track").get<uint64_t>();
			lane.read = json.at("read").get<bool>();
			lane.linear = linear[lane.track];
			lane.target = json.at("target");
			lane.trims = lane.target.value("type", "") == "volume" && (m_trimAll || trimming[lane.track]);
			if (const auto targets = m_targets.find(lane.track); targets != m_targets.end())
				for (const Json& info : targets->second)
					if (info.at("target") == lane.target)
						lane.info = info;
			const Json& own = json.at("points");
			const Json trim = json.value("trim", Json::array());
			lane.used = !own.empty();
			const auto shown = [&](const Json& list, bool trims)
			{
				std::vector<CurvePoint> points;
				for (const Json& point : list)
				{
					const auto position = point.at("position").get<int64_t>();
					const auto value = point.at("value").get<double>();
					points.push_back({lane.linear ? static_cast<double>(position) / m_time.sampleRate
												  : m_time.tempo.toSeconds(position),
						trims ? shownValue(lane, value) : displayValue(lane.info, value),
						shapeOf(point.at("shape").get<std::string>()), point.value("curve", 0.0), false,
						!trims && point.value("terminator", false)}); // a trim curve has no gaps
				}
				return points;
			};
			lane.points = shown(lane.trims ? trim : own, lane.trims);
			for (const Json& point : lane.trims ? trim : own)
				lane.ids.push_back(point.at("id").get<uint64_t>());
			if (lane.trims)
				lane.own = shown(own, false);
			// The trimmed curve, as the engine plays it (reference manual p. 888).
			if ((lane.trims || !trim.empty()) && lane.info.is_object())
			{
				const auto curveOf = [](const Json& list)
				{
					std::map<engine::ObjectId, engine::AutomationPoint> curve;
					for (const Json& point : list)
					{
						engine::AutomationPoint& added = curve[point.at("id").get<engine::ObjectId>()];
						added.position.value = point.at("position").get<int64_t>();
						added.value = point.at("value").get<double>();
						added.shape = shapeOf(point.at("shape").get<std::string>());
						added.curve = point.value("curve", 0.0);
						added.terminator = point.value("terminator", false);
					}
					return curve;
				};
				lane.trimming = curveOf(own);
				lane.trimmed = trimmedBy(lane, curveOf(trim), project.value("virginTerritory", false));
			}
			lanes[lane.id] = std::move(lane);
		};
		for (const Json& json : project.at("automation"))
			readLane(json);
		// A lane that goes while it shows, as when the first points that added it are undone, leaves its automation
		// track shown without a lane; one that comes for an unadded lane's target, as with those points or their redo,
		// takes its place (#1918).
		for (auto& [track, open] : m_openAutomation)
			for (uint64_t& id : open)
			{
				if (lanes.count(id) != 0)
					continue;
				const uint64_t before = id;
				if (const auto gone = m_automation.find(id);
					gone != m_automation.end() && m_unadded.count(id) == 0 && linear.count(track) != 0)
					id = addUnaddedLane(track, gone->second.target);
				if (const auto unadded = m_unadded.find(id); unadded != m_unadded.end())
					for (const auto& [other, lane] : lanes)
						if (lane.track == track && lane.target == unadded->second.at("target"))
							id = other;
				if (id != before && m_laneReplaced) // it stays selected
					m_laneReplaced(before, id);
				keepAutomationHeight(before, id);
			}
		// The unadded lanes stay while they show, on tracks that are there and have their targets.
		for (auto unadded = m_unadded.begin(); unadded != m_unadded.end();)
		{
			const auto track = unadded->second.at("track").get<uint64_t>();
			const auto open = m_openAutomation.find(track);
			const bool shows = open != m_openAutomation.end() &&
				std::find(open->second.begin(), open->second.end(), unadded->first) != open->second.end();
			const auto targets = m_targets.find(track);
			const bool targeted = targets == m_targets.end() ||
				std::any_of(targets->second.begin(), targets->second.end(),
					[&](const Json& info) { return info.at("target") == unadded->second.at("target"); });
			if (!shows || linear.count(track) == 0 || !targeted)
			{
				if (open != m_openAutomation.end())
					open->second.erase(
						std::remove(open->second.begin(), open->second.end(), unadded->first), open->second.end());
				unadded = m_unadded.erase(unadded);
				continue;
			}
			readLane(unadded->second);
			++unadded;
		}
		m_automation = std::move(lanes);
		// Points that went leave the selection, also the one that Escape brings back.
		for (auto* selection : {&m_selectedPoints, &m_pointsBefore})
			for (auto& [lane, points] : *selection)
			{
				const auto found = m_automation.find(lane);
				std::set<uint64_t> ids;
				if (found != m_automation.end())
					ids.insert(found->second.ids.begin(), found->second.ids.end());
				for (auto point = points.begin(); point != points.end();)
					point = ids.count(*point) == 0 ? points.erase(point) : std::next(point);
			}
		for (auto lane = m_selectedPoints.begin(); lane != m_selectedPoints.end();)
			lane = lane->second.empty() ? m_selectedPoints.erase(lane) : std::next(lane);
		revealWritten();
		requestChangedTargets();
		requestTouched(); // the last touched parameters (#123)
	}

	bool EventDisplay::revealWritten()
	{
		bool revealed = false;
		for (auto id = m_toReveal.begin(); id != m_toReveal.end();)
		{
			const auto lane = m_automation.find(*id);
			if (lane == m_automation.end())
			{
				++id; // its writing began before the project with it was read
				continue;
			}
			std::vector<uint64_t>& open = m_openAutomation[lane->second.track];
			if (std::find(open.begin(), open.end(), *id) == open.end())
			{
				open.push_back(*id);
				revealed = true;
			}
			id = m_toReveal.erase(id);
		}
		return revealed;
	}

	void EventDisplay::requestChangedTargets()
	{
		std::set<uint64_t> rows;
		for (const Json& track : m_project.at("tracks"))
			rows.insert(track.at("id").get<uint64_t>());
		// A bus's row goes with its W or its last lane and comes back (#2761): with none of the automation tracks it
		// showed left, it comes back closed. Lanes that went with their row stay known, for an undo that brings both.
		for (auto open = m_openAutomation.begin(); open != m_openAutomation.end();)
		{
			const bool forget = rows.count(open->first) == 0 ? open->second.empty()
															 : !open->second.empty() && openLanes(open->first).empty();
			open = forget ? m_openAutomation.erase(open) : std::next(open);
		}
		// The names, ranges and static values may have changed with the track's channel, its plugins or its lanes,
		// also in a step that changed only channels, such as a fader drag's (#1881).
		for (const auto& [track, lanesShown] : m_openAutomation)
		{
			if (rows.count(track) == 0) // the engine would refuse it
				continue;
			if (std::string key = targetsKey(m_project, track); m_targetsKeys[track] != key)
			{
				m_targetsKeys[track] = std::move(key);
				requestTargets(track);
			}
		}
		requestCombined(); // a fader's move changes it too
	}

	void EventDisplay::requestCombined()
	{
		bool forgot = false;
		for (const auto& [track, lanesShown] : m_openAutomation)
		{
			if (!underVca(m_project, track))
			{
				forgot = m_combined.erase(track) != 0 || forgot;
				continue;
			}
			m_binding.send("automationLane.combined", {{"track", track}},
				[this, track = track, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (alive.expired() || !result.ok() || m_combined[track] == result.value.at("points"))
						return;
					m_combined[track] = result.value.at("points");
					showAutomationLanes();
				});
		}
		if (forgot)
			showAutomationLanes();
	}

	void EventDisplay::requestTargets(uint64_t track, std::function<void()> then)
	{
		m_binding.send("automationLane.targets", {{isBus(track) ? "bus" : "track", track}},
			[this, track, then = std::move(then), alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				const Json& targets = result.value.at("targets");
				const bool changed = m_targets[track] != targets;
				m_targets[track] = targets;
				if (changed && m_project.is_object())
					reload();
				if (then)
					then();
			});
	}

	const Json* EventDisplay::automationTargets(uint64_t track) const
	{
		const auto found = m_targets.find(track);
		return found == m_targets.end() ? nullptr : &found->second;
	}

	std::vector<uint64_t> EventDisplay::openLanes(uint64_t track) const
	{
		std::vector<uint64_t> lanes;
		const auto open = m_openAutomation.find(track);
		if (open == m_openAutomation.end())
			return lanes;
		for (const uint64_t lane : open->second)
		{
			const auto known = m_automation.find(lane);
			const auto unadded = m_unadded.find(lane);
			if ((known != m_automation.end() && known->second.track == track) ||
				(unadded != m_unadded.end() && unadded->second.at("track").get<uint64_t>() == track))
				lanes.push_back(lane);
		}
		return lanes;
	}

	void EventDisplay::reload()
	{
		showProject();
	}

	void EventDisplay::showAutomation(uint64_t track, bool shown)
	{
		if (!shown)
		{
			m_openAutomation.erase(track);
			reload();
			return;
		}
		std::vector<uint64_t> used;
		std::vector<uint64_t> all;
		for (const auto& [id, lane] : m_automation)
			if (lane.track == track)
			{
				all.push_back(id);
				if (lane.used)
					used.push_back(id);
			}
		if (used.empty() && !all.empty())
			used.push_back(all.front());
		m_openAutomation[track] = used;
		if (all.empty()) // its first parameter (reference manual p. 880), unadded
			requestTargets(track,
				[this, track]
				{
					const Json* targets = automationTargets(track);
					if (automationShown(track) && openLanes(track).empty() && targets != nullptr && !targets->empty())
					{
						m_openAutomation[track].push_back(addUnaddedLane(track, targets->at(0).at("target")));
						reload();
					}
				});
		else
			requestTargets(track);
		reload();
	}

	void EventDisplay::showUsedAutomation()
	{
		// The automation tracks that show stay, unused ones too.
		m_shownGroup.clear();
		for (const auto& [id, lane] : m_automation)
			if (lane.used)
				if (std::vector<uint64_t>& open = m_openAutomation[lane.track];
					std::find(open.begin(), open.end(), id) == open.end())
					open.push_back(id);
		for (const auto& [track, lanes] : m_openAutomation)
			requestTargets(track);
		reload();
	}

	void EventDisplay::showAutomationTargets(uint64_t track, const std::vector<Json>& targets)
	{
		if (targets.empty())
			return;
		std::vector<uint64_t>& open = m_openAutomation[track];
		for (const Json& target : targets)
		{
			const auto shows = [&](uint64_t lane)
			{
				const auto found = m_automation.find(lane);
				const Json* unadded = unaddedLane(lane);
				return found != m_automation.end() ? found->second.target == target
												   : unadded != nullptr && unadded->at("target") == target;
			};
			if (std::any_of(open.begin(), open.end(), shows))
				continue;
			uint64_t lane = 0;
			for (const auto& [id, known] : m_automation)
				if (known.track == track && known.target == target)
					lane = id;
			open.push_back(lane != 0 ? lane : addUnaddedLane(track, target));
		}
		requestTargets(track);
		reload();
	}

	void EventDisplay::hideAllAutomation()
	{
		m_shownGroup.clear();
		m_openAutomation.clear();
		reload();
	}

	void EventDisplay::showAutomationGroup(const std::string& group, bool usedOnly)
	{
		if (!m_project.is_object())
			return;
		// Every track's targets as the engine has them now; the last answer shows the group.
		std::vector<Json> requests;
		for (const Json& track : m_project.at("tracks"))
			if (track.at("type") == "bus")
				requests.push_back({{"bus", track.at("id")}});
			else if (track.value("channel", uint64_t{0}) != 0)
				requests.push_back({{"track", track.at("id")}});
		const auto open = std::make_shared<size_t>(requests.size());
		for (const Json& request : requests)
			m_binding.send("automationLane.targets", request,
				[this, group, usedOnly, open, track = request.front().get<uint64_t>(),
					alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (alive.expired())
						return;
					if (result.ok()) // refused for a track removed meanwhile
						m_targets[track] = result.value.at("targets");
					if (--*open == 0)
						openAutomationGroup(group, usedOnly);
				});
	}

	void EventDisplay::openAutomationGroup(const std::string& group, bool usedOnly)
	{
		struct Found
		{
			uint64_t track = 0;
			uint64_t lane = 0; // 0 for a parameter without one
			Json target;
		};
		std::map<uint64_t, std::vector<Found>> sets; // the group's, by number
		for (const Json& each : m_project.at("tracks"))
		{
			const auto track = each.at("id").get<uint64_t>();
			const Json* targets = automationTargets(track);
			if (targets == nullptr)
				continue;
			for (const Json& target : *targets)
			{
				if (target.at("parameterGroup") != group)
					continue;
				uint64_t lane = 0;
				bool used = false;
				for (const auto& [id, known] : m_automation)
					if (known.track == track && known.target == target.at("target"))
					{
						lane = id;
						used = known.used;
					}
				if (used || !usedOnly)
					sets[target.at("parameterSet").get<uint64_t>()].push_back({track, lane, target.at("target")});
			}
		}
		// The set after the one that shows, and after the last the first again.
		auto next = sets.begin();
		if (m_shownGroup == group)
			next = sets.upper_bound(m_shownSet);
		if (next == sets.end())
			next = sets.begin();
		m_shownGroup = next != sets.end() ? group : std::string(); // with nothing to show, it starts over next time
		m_openAutomation.clear();
		if (next != sets.end())
		{
			m_shownSet = next->first;
			for (const Found& found : next->second)
				m_openAutomation[found.track].push_back(
					found.lane != 0 ? found.lane : addUnaddedLane(found.track, found.target));
		}
		reload();
	}

	uint64_t EventDisplay::addUnaddedLane(uint64_t track, const Json& target)
	{
		const uint64_t id = m_nextUnadded++;
		m_unadded[id] = {{"id", id}, {"track", track}, {"target", target}, {"read", false}, {"points", Json::array()}};
		return id;
	}

	const Json* EventDisplay::unaddedLane(uint64_t lane) const
	{
		const auto found = m_unadded.find(lane);
		return found == m_unadded.end() ? nullptr : &found->second;
	}

	void EventDisplay::removeAutomationLane(uint64_t lane)
	{
		// Its automation track closes first, so that it doesn't stay without the lane.
		for (auto& [track, open] : m_openAutomation)
			open.erase(std::remove(open.begin(), open.end(), lane), open.end());
		if (unaddedLane(lane) == nullptr)
			m_binding.send("automationLane.remove", {{"lane", lane}});
		reload();
	}

	void EventDisplay::appendAutomation(uint64_t track)
	{
		const Json* targets = automationTargets(track);
		if (targets == nullptr)
		{
			requestTargets(track, [this, track] { appendAutomation(track); });
			return;
		}
		const std::vector<uint64_t> shown = openLanes(track);
		// Shows the target's automation track, with its lane or unadded. False if it shows already.
		const auto open = [&](const Json& target)
		{
			// By its target, not its lane's id: the targets may be newer than the project read that shows the
			// lanes, an unadded lane's id being one the project doesn't have yet.
			for (const uint64_t shownLane : shown)
			{
				uint64_t shownTrack = 0;
				Json shownTarget;
				if (const auto found = m_automation.find(shownLane); found != m_automation.end())
				{
					shownTrack = found->second.track;
					shownTarget = found->second.target;
				}
				else if (const Json* unadded = unaddedLane(shownLane); unadded != nullptr)
				{
					shownTrack = unadded->at("track").get<uint64_t>();
					shownTarget = unadded->at("target");
				}
				if (shownTrack == track && shownTarget == target.at("target"))
					return false;
			}
			auto lane = target.at("lane").get<uint64_t>();
			// Targets read before a lane was added still say it has none: the project's lanes know better.
			for (const auto& [id, known] : m_automation)
				if (lane == 0 && known.track == track && known.target == target.at("target"))
					lane = id;
			if (lane != 0 && m_automation.count(lane) != 0)
				m_openAutomation[track].push_back(lane);
			else
				m_openAutomation[track].push_back(addUnaddedLane(track, target.at("target")));
			reload();
			return true;
		};
		// Show on Next Automation Track (reference manual p. 894): the last touched parameter that no automation
		// track shows, instead of the next in automationLane.targets' order.
		if (m_lastTouchedParameter == "nextAutomationTrack")
			for (const Json& touched : touchedTargets(track))
				for (const Json& target : *targets)
					if (target.at("target") == touched && open(target))
						return;
		for (const Json& target : *targets)
			if (open(target))
				return;
	}

	std::vector<Json> EventDisplay::touchedTargets(uint64_t track) const
	{
		std::vector<Json> result;
		for (const Json& entry : m_touched)
			if (entry.value("track", uint64_t{0}) == track)
				result.push_back(entry.at("target"));
		return result;
	}

	void EventDisplay::moveTouchedToTop()
	{
		// Show at Top (reference manual p. 894): the last touched parameter's automation track goes to the top of
		// its track's.
		if (m_touched.empty())
			return;
		const Json& entry = m_touched.at(0);
		const auto track = entry.value("track", uint64_t{0});
		const auto open = m_openAutomation.find(track);
		if (open == m_openAutomation.end())
			return;
		for (const auto& [id, lane] : m_automation)
			if (lane.track == track && lane.target == entry.at("target"))
			{
				auto& lanes = open->second;
				const auto found = std::find(lanes.begin(), lanes.end(), id);
				if (found != lanes.end() && found != lanes.begin())
				{
					lanes.erase(found);
					lanes.insert(lanes.begin(), id);
					reload();
				}
				return;
			}
	}

	void EventDisplay::showOnlyPlugin(uint64_t lane)
	{
		const auto found = m_automation.find(lane);
		if (found == m_automation.end() || found->second.target.at("type") != "plugin")
			return;
		std::vector<uint64_t> lanes;
		for (const auto& [id, other] : m_automation)
			if (other.track == found->second.track && other.target.at("type") == "plugin" &&
				other.target.at("slot") == found->second.target.at("slot"))
				lanes.push_back(id);
		m_openAutomation[found->second.track] = std::move(lanes);
		reload();
	}

	void EventDisplay::setAutomationTarget(uint64_t lane, const Json& target)
	{
		const auto found = m_automation.find(lane);
		if (found == m_automation.end() || found->second.target == target)
			return;
		const uint64_t track = found->second.track;
		std::vector<uint64_t>& open = m_openAutomation[track];
		for (const auto& [id, other] : m_automation)
			if (other.track == track && other.target == target)
			{
				// The track has a lane for it: the automation track shows that one, wherever another showed it.
				open.erase(std::remove(open.begin(), open.end(), id), open.end());
				std::replace(open.begin(), open.end(), lane, id);
				keepAutomationHeight(lane, id);
				if (std::find(open.begin(), open.end(), id) == open.end())
					open.push_back(id);
				reload();
				return;
			}
		// It has none: the automation track shows the target unadded.
		if (const auto unadded = m_unadded.find(lane); unadded != m_unadded.end())
		{
			unadded->second["target"] = target;
		}
		else
		{
			const uint64_t added = addUnaddedLane(track, target);
			std::replace(open.begin(), open.end(), lane, added);
			keepAutomationHeight(lane, added);
		}
		reload();
	}

	void EventDisplay::removeUnusedAutomation(uint64_t track)
	{
		Json commands = Json::array();
		std::vector<uint64_t>& open = m_openAutomation[track];
		for (const auto& [id, lane] : m_automation)
			if (lane.track == track && !lane.used)
			{
				open.erase(std::remove(open.begin(), open.end(), id), open.end());
				if (unaddedLane(id) == nullptr)
					commands.push_back({{"command", "automationLane.remove"}, {"parameters", {{"lane", id}}}});
			}
		if (!commands.empty())
			m_binding.send("history.transaction",
				{{"description", m_strings.text("undo.removeUnusedParameters")}, {"commands", std::move(commands)}});
		reload();
	}

	void EventDisplay::selectPoints(std::map<uint64_t, std::set<uint64_t>> points)
	{
		for (auto lane = points.begin(); lane != points.end();)
			lane = lane->second.empty() ? points.erase(lane) : std::next(lane);
		m_selectedPoints = std::move(points);
		if (!m_selectedPoints.empty() && !m_selection.empty())
			select({});
		if (!m_selectedPoints.empty() && m_range) // Cut, Copy and Delete take one of them
			setRange(std::nullopt);
		if (!m_selectedPoints.empty() && m_automationRange)
			setAutomationRange(std::nullopt);
		showAutomationLanes();
	}

	void EventDisplay::selectFound(std::vector<uint64_t> ids)
	{
		// Which lane each of the project's points is in, and so which of the ids are points: the rules find a lane's
		// points as events of the media type automation (#3375).
		std::map<uint64_t, uint64_t> lanes;
		for (const auto& [lane, view] : m_automation)
			for (const uint64_t id : view.ids)
				lanes[id] = lane;
		std::map<uint64_t, std::set<uint64_t>> points;
		std::vector<uint64_t> events;
		for (const uint64_t id : ids)
			if (const auto lane = lanes.find(id); lane != lanes.end())
				points[lane->second].insert(id);
			else
				events.push_back(id);
		if (points.empty())
		{
			select(std::move(events));
			return;
		}
		// The project window selects events or points, and the points' own tools take them: a found point shows where it
		// lies, with its automation track shown if it was hidden.
		select({});
		selectPoints(std::move(points));
	}

	void EventDisplay::deselectHiddenPoints()
	{
		for (auto* selection : {&m_selectedPoints, &m_pointsBefore})
			for (auto lane = selection->begin(); lane != selection->end();)
				lane = showsLane(lane->first) ? std::next(lane) : selection->erase(lane);
	}

	void EventDisplay::selectAllPoints(const std::vector<uint64_t>& lanes)
	{
		std::map<uint64_t, std::set<uint64_t>> points;
		for (const uint64_t lane : lanes)
			if (const auto found = m_automation.find(lane); found != m_automation.end() && showsLane(lane))
				points[lane].insert(found->second.ids.begin(), found->second.ids.end());
		selectPoints(std::move(points));
	}

	bool EventDisplay::showsLane(uint64_t lane) const
	{
		return std::find(m_laneAutomation.begin(), m_laneAutomation.end(), lane) != m_laneAutomation.end();
	}

	std::map<uint64_t, std::set<uint64_t>> EventDisplay::pointsInRange() const
	{
		std::map<uint64_t, std::set<uint64_t>> points;
		const auto found = m_automationRange ? m_automation.find(m_automationRange->lane) : m_automation.end();
		if (found == m_automation.end())
			return points;
		const AutomationView& lane = found->second;
		const RangePoints range = rangePoints(lane);
		for (size_t i = 0; i < lane.points.size(); ++i)
			if (lane.points[i].position >= range.start && lane.points[i].position <= range.end)
				points[lane.id].insert(lane.ids[i]);
		return points;
	}

	Json EventDisplay::selectedPointLanes(bool cut) const
	{
		Json lanes = Json::array();
		for (const auto& [lane, points] : m_automationRange ? pointsInRange() : m_selectedPoints)
		{
			lanes.push_back({{"lane", lane}, {"points", points}, {"trim", editsTrim(lane)}});
			if (cut && m_automationRange)
			{
				lanes.back()["start"] = m_automationRange->start;
				lanes.back()["end"] = m_automationRange->end;
			}
		}
		return lanes;
	}

	std::optional<bool> EventDisplay::canRunOnPoints(const std::string& action) const
	{
		if ((action == "edit.cut" || action == "edit.copy") && automationSelected())
			return projectHasFocus() && (!m_automationRange || !pointsInRange().empty());
		return action == "edit.paste" && !m_copiedPoints.is_null() ? std::optional<bool>(true) : std::nullopt;
	}

	void EventDisplay::selectPasted(const Json& result)
	{
		std::map<uint64_t, std::set<uint64_t>> points;
		for (const Json& lane : result.at("lanes"))
			// Not on a hidden automation track, where Delete would take them unseen. Whether a lane that the paste
			// added shows is known once the project is read (deselectHiddenPoints).
			if (const auto id = lane.at("lane").get<uint64_t>(); showsLane(id) || m_automation.count(id) == 0)
				points[id] = lane.at("points").get<std::set<uint64_t>>();
		selectPoints(std::move(points));
	}

	void EventDisplay::pastePoints()
	{
		Json parameters = {{"position", m_cursorSample}};
		// Onto the selected automation track, if its parameter takes the points of the one lane they came from: a
		// step curve those of a step curve, a ramp curve those of a ramp curve and a volume lane a trim curve's.
		const std::vector<uint64_t> selected = m_laneSelection ? m_laneSelection() : std::vector<uint64_t>();
		const auto lane = selected.size() == 1 ? m_automation.find(selected.front()) : m_automation.end();
		if (lane != m_automation.end() && showsLane(lane->first) && lane->second.info.is_object() &&
			m_copiedPoints.at("lanes") == 1 &&
			(m_copiedPoints.at("trim").get<bool>()
					? isVolume(lane->second.info)
					: lane->second.info.value("stepped", false) == m_copiedPoints.at("stepped").get<bool>()))
		{
			if (unaddedLane(lane->first) == nullptr)
				parameters["lane"] = lane->first;
			else // the paste adds it
				parameters["target"] = {
					{isBus(lane->second.track) ? "bus" : "track", lane->second.track}, {"target", lane->second.target}};
		}
		m_binding.send("automationPoint.paste", std::move(parameters),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (result.ok())
					selectPasted(result.value);
				else
					showRefusal(result.error);
			});
	}

	void EventDisplay::setAutomationRange(std::optional<AutomationRange> range)
	{
		m_automationRange = range;
		if (m_automationRange)
		{
			m_selectedPoints.clear();
			if (!m_selection.empty())
				select({});
			if (m_range)
				setRange(std::nullopt);
		}
		showRange();
		showAutomationLanes();
	}

	void EventDisplay::deselectAutomation()
	{
		m_automationRange.reset();
		showRange();
		selectPoints({});
	}

	double EventDisplay::automationHeight(uint64_t lane) const
	{
		const auto height = m_automationHeights.find(lane);
		return height == m_automationHeights.end() ? g_trackHeight : height->second;
	}

	void EventDisplay::setAutomationHeight(uint64_t lane, double height)
	{
		m_automationHeights[lane] = std::clamp(height, g_minTrackHeight, g_maxTrackHeight);
		setLanes();
		setView(m_view);
	}

	void EventDisplay::keepAutomationHeight(uint64_t from, uint64_t to)
	{
		if (from == to)
			return;
		if (const auto height = m_automationHeights.find(from); height != m_automationHeights.end())
			m_automationHeights[to] = height->second;
		else
			m_automationHeights.erase(to); // from before, when it showed on an automation track of its own
	}

	const EventDisplay::AutomationView* EventDisplay::automationAt(size_t lane) const
	{
		if (lane >= m_laneAutomation.size() || m_laneAutomation[lane] == 0)
			return nullptr;
		const auto found = m_automation.find(m_laneAutomation[lane]);
		return found == m_automation.end() ? nullptr : &found->second;
	}

	void EventDisplay::showAutomationLanes()
	{
		if (!alive())
			return;
		// The range goes with its automation track.
		if (m_automationRange &&
			std::find(m_laneAutomation.begin(), m_laneAutomation.end(), m_automationRange->lane) ==
				m_laneAutomation.end())
		{
			m_automationRange.reset();
			showRange();
		}
		std::vector<size_t> shown;
		for (size_t i = 0; i < m_laneAutomation.size(); ++i)
			if (automationAt(i) != nullptr)
				shown.push_back(i);
		while (static_cast<size_t>(m_automationArea->GetNumChildren()) > shown.size())
			m_automationArea->RemoveChild(m_automationArea->GetLastChild());
		while (static_cast<size_t>(m_automationArea->GetNumChildren()) < shown.size())
		{
			Rml::ElementPtr lane = m_document->GetOwnerDocument()->CreateElement("div");
			lane->SetClass("automation-lane", true);
			lane->AppendChild(m_document->GetOwnerDocument()->CreateElement("curve"))->SetClass("static-value", true);
			lane->AppendChild(m_document->GetOwnerDocument()->CreateElement("curve"))
				->SetClass("automation-curve", true);
			lane->AppendChild(m_document->GetOwnerDocument()->CreateElement("curve"))->SetClass("trimmed-curve", true);
			lane->AppendChild(m_document->GetOwnerDocument()->CreateElement("curve"))->SetClass("combined-curve", true);
			lane->AppendChild(m_document->GetOwnerDocument()->CreateElement("curve"))->SetClass("trim-curve", true);
			m_automationArea->AppendChild(std::move(lane));
		}
		for (size_t k = 0; k < shown.size(); ++k)
		{
			const AutomationView& lane = *automationAt(shown[k]);
			Rml::Element* element = m_automationArea->GetChild(static_cast<int>(k));
			element->SetAttribute("lane", std::to_string(lane.id));
			element->SetClass("writing", m_writingLanes.count(lane.id) != 0); // red while a write pass runs (p. 872)
			element->SetClass("off", !lane.read);                // the curve is grayed out (reference manual p. 870)
			element->SetClass("trimmed", !lane.trimmed.empty()); // the curve lighter, the trimmed one darker (p. 888)
			element->SetClass("trimming", lane.trims);           // its tools edit the trim curve
			// The static value line: while the lane has no points or doesn't read.
			if (auto* line = dynamic_cast<Curve*>(element->GetChild(0)))
			{
				std::vector<CurvePoint> level;
				if (lane.info.is_object() && (!lane.used || !lane.read))
					level.push_back({0.0, displayValue(lane.info, lane.info.at("value").get<double>())});
				line->setPoints(std::move(level), false, true);
			}
			std::vector<CurvePoint> edited = lane.points;
			const auto selected = m_selectedPoints.find(lane.id);
			for (size_t i = 0; i < edited.size(); ++i)
				edited[i].selected = selected != m_selectedPoints.end() && selected->second.count(lane.ids[i]) != 0;
			if (m_automationRange && m_automationRange->lane == lane.id)
			{
				const RangePoints range = rangePoints(lane);
				for (CurvePoint& point : edited)
					point.selected = point.position >= range.start && point.position <= range.end;
			}
			if (auto* trim = dynamic_cast<Curve*>(element->GetChild(4)))
			{
				trim->setPoints(lane.trims ? edited : std::vector<CurvePoint>(), true);
				trim->setLevelBefore(lane.trims ? std::optional<double>(shownValue(lane, 0.0)) : std::nullopt);
			}
			if (auto* curve = dynamic_cast<Curve*>(element->GetChild(1)))
			{
				// Without handles while the tools edit the trim curve.
				curve->setPoints(lane.trims ? lane.own : edited, !lane.trims);
				curve->setVirginTerritory(m_project.is_object() && m_project.value("virginTerritory", false));
			}
			if (auto* trimmed = dynamic_cast<Curve*>(element->GetChild(2)))
			{
				trimmed->setPoints(lane.trimmed);
				trimmed->setVirginTerritory(m_project.is_object() && m_project.value("virginTerritory", false));
			}
			// A volume lane's curve through the VCA faders that control its channel (p. 519).
			if (auto* combined = dynamic_cast<Curve*>(element->GetChild(3)))
			{
				std::vector<CurvePoint> points;
				const auto found = m_combined.find(lane.track);
				if (found != m_combined.end() && lane.info.is_object() && lane.target.value("type", "") == "volume")
					for (const Json& point : found->second)
					{
						const auto position = point.at("position").get<int64_t>();
						points.push_back({lane.linear ? static_cast<double>(position) / m_time.sampleRate
													  : m_time.tempo.toSeconds(position),
							displayValue(lane.info, point.at("value").get<double>()),
							shapeOf(point.at("shape").get<std::string>()), point.value("curve", 0.0)});
					}
				combined->setPoints(std::move(points));
			}
		}
		showPointSelection();
		placeAutomation();
	}

	void EventDisplay::preview(size_t lane, std::vector<CurvePoint> points)
	{
		Curve* curve = automationCurve(lane);
		if (curve == nullptr)
			return;
		std::stable_sort(points.begin(), points.end(),
			[](const CurvePoint& a, const CurvePoint& b) { return a.position < b.position; });
		// With the trim curve, the curve that the lane plays follows.
		if (const AutomationView& view = *automationAt(lane); view.trims)
			if (auto* trimmed = dynamic_cast<Curve*>(curve->GetParentNode()->GetChild(2)))
				trimmed->setPoints(trimmedBy(view, trimCurveOf(view, points),
					m_project.is_object() && m_project.value("virginTerritory", false)));
		curve->setPoints(std::move(points), true);
	}

	std::vector<CurvePoint> EventDisplay::trimmedBy(const AutomationView& lane,
		const std::map<engine::ObjectId, engine::AutomationPoint>& trim, bool virginTerritory) const
	{
		std::vector<CurvePoint> points;
		for (const engine::AutomationPoint& point : engine::trimmedCurve(lane.trimming, trim, virginTerritory,
				 lane.info.at("minimum").get<double>(), lane.info.at("maximum").get<double>()))
			points.push_back({lane.linear ? static_cast<double>(point.position.value) / m_time.sampleRate
										  : m_time.tempo.toSeconds(point.position.value),
				displayValue(lane.info, point.value), point.shape, point.curve, false, point.terminator});
		return points;
	}

	std::map<engine::ObjectId, engine::AutomationPoint> EventDisplay::trimCurveOf(
		const AutomationView& lane, const std::vector<CurvePoint>& points) const
	{
		std::map<engine::ObjectId, engine::AutomationPoint> trim;
		for (size_t i = 0; i < points.size(); ++i)
		{
			engine::AutomationPoint& point = trim[i + 1];
			point.position.value = pointPosition(lane, points[i].position);
			point.value = pointValue(lane, points[i].value);
			point.shape = points[i].shape;
			point.curve = points[i].curve;
		}
		return trim;
	}

	bool EventDisplay::onTrimCurve(const AutomationView& lane, size_t index, double x, double y) const
	{
		if (!lane.trims)
			return false;
		const double value =
			engine::trimValueAt(trimCurveOf(lane, lane.points), pointPosition(lane, m_view.start + (x * m_view.scale)));
		return std::abs(automationY(index, shownValue(lane, value)) - y) <= g_pointReach;
	}

	std::vector<CurvePoint> EventDisplay::movedTrim(const AutomationView& lane, double y) const
	{
		std::vector<CurvePoint> points = lane.points;
		if (points.empty() || points.front().position > 0.0)
			points.insert(points.begin(), {0.0, shownValue(lane, 0.0), engine::AutomationShape::Step, 0.0});
		// As far as every point stays on the lane, so that the curve keeps its shape.
		const double height = m_laneTops[m_gestureLane + 1] - m_laneTops[m_gestureLane];
		double change = height > 0.0 ? (m_pressY - y) / height : 0.0;
		for (const CurvePoint& point : points)
			change = std::clamp(change, std::min(0.0, -point.value), std::max(0.0, 1.0 - point.value));
		for (CurvePoint& point : points)
			point.value += change;
		return points;
	}

	Curve* EventDisplay::automationCurve(size_t lane) const
	{
		const AutomationView* view = automationAt(lane);
		if (view == nullptr || !alive())
			return nullptr;
		for (int i = 0; i < m_automationArea->GetNumChildren(); ++i)
			if (const Rml::Element* element = m_automationArea->GetChild(i);
				element->GetAttribute<Rml::String>("lane", "") == std::to_string(view->id))
				return dynamic_cast<Curve*>(element->GetChild(view->trims ? 4 : 1)); // the one the tools edit
		return nullptr;
	}

	std::optional<size_t> EventDisplay::bendAt(
		const AutomationView& lane, size_t index, double x, double y, bool onHandle) const
	{
		for (size_t i = 0; i + 1 < lane.points.size(); ++i)
		{
			const CurvePoint& from = lane.points[i];
			const CurvePoint& to = lane.points[i + 1];
			const double x0 = (from.position - m_view.start) / m_view.scale;
			const double x1 = (to.position - m_view.start) / m_view.scale;
			if (x <= x0 || x >= x1)
				continue;
			if (from.shape == engine::AutomationShape::Step || from.terminator || x1 - x0 < g_bendWidth ||
				std::abs(automationY(index, to.value) - automationY(index, from.value)) < g_bendHeight)
				return std::nullopt;
			const auto lineY = [&](double at)
			{
				const double bend = engine::automationBend((at - x0) / (x1 - x0), from.curve);
				return automationY(index, from.value + ((to.value - from.value) * bend));
			};
			const double middle = (x0 + x1) / 2.0;
			// The distance from the line, by its slope there.
			const bool reached = onHandle
				? std::abs(x - middle) <= g_pointReach && std::abs(y - lineY(middle)) <= g_pointReach
				: std::abs(y - lineY(x)) <= g_pointReach * std::hypot(1.0, (lineY(x + 1.0) - lineY(x - 1.0)) / 2.0);
			return reached ? std::optional<size_t>(i) : std::nullopt;
		}
		return std::nullopt;
	}

	std::optional<std::pair<size_t, CurvePoint>> EventDisplay::bent(const AutomationView& lane, double y) const
	{
		const auto found = std::find(lane.ids.begin(), lane.ids.end(), m_dragEvent);
		const auto i = static_cast<size_t>(found - lane.ids.begin());
		if (i + 1 >= lane.points.size()) // the point or the one after it went
			return std::nullopt;
		CurvePoint point = lane.points[i];
		const double rise = lane.points[i + 1].value - point.value;
		const double height = m_laneTops[m_gestureLane + 1] - m_laneTops[m_gestureLane];
		if (rise == 0.0 || !(height > 0.0))
			return std::nullopt;
		// The handle, half way along the segment, moves with the mouse.
		const double moved = (m_pressY - y) / height;
		point.curve = engine::automationCurveAt(engine::automationBend(0.5, point.curve) + (moved / rise));
		point.shape = std::abs(point.curve) < 1e-9 ? engine::AutomationShape::Linear : engine::AutomationShape::Curve;
		return std::make_pair(i, point);
	}

	void EventDisplay::sendBend(const AutomationView& lane, const CurvePoint& point, uint64_t id)
	{
		const Json change = {{"id", id}, {"shape", shapeName(point.shape)}, {"curve", point.curve}};
		automationEdit(m_strings.text("undo.bendAutomationCurve"), lane,
			Json::array({{{"command", "automationPoint.set"},
				{"parameters", {{"lane", lane.id}, {"points", Json::array({change})}, {"trim", lane.trims}}}}}));
	}

	void EventDisplay::showAutomationHandle()
	{
		if (!alive())
			return;
		size_t lane = 0;
		std::optional<size_t> segment;
		std::optional<size_t> scaled; // the segment whose scaling handle shows
		if (m_drag == Drag::Automation &&
			(m_gesture == AutomationGesture::Bend || m_gesture == AutomationGesture::Scale))
		{
			lane = m_gestureLane;
			if (const AutomationView* view = automationAt(lane))
				if (const auto found = std::find(view->ids.begin(), view->ids.end(), m_dragEvent);
					found != view->ids.end())
					(m_gesture == AutomationGesture::Bend ? segment : scaled) =
						static_cast<size_t>(found - view->ids.begin());
		}
		else if (m_drag == Drag::None && m_mouse && m_tool == Tool::ObjectSelection &&
			m_mouse->second + m_view.top >= 0.0)
		{
			lane = laneAt(m_mouse->second + m_view.top);
			if (const AutomationView* view = automationAt(lane))
			{
				segment = bendAt(*view, lane, m_mouse->first, m_mouse->second, false);
				if (!segment)
					scaled = scaleAt(*view, lane, m_mouse->first, m_mouse->second, false);
			}
		}
		// At the top of the lane, over the segment's middle.
		std::optional<double> middle;
		if (const AutomationView* view = automationAt(lane);
			scaled && view != nullptr && *scaled + 1 < view->points.size())
			middle = (view->points[*scaled].position + view->points[*scaled + 1].position) / 2.0;
		m_scaleHandle->SetClass("shown", middle.has_value());
		if (middle)
		{
			m_scaleHandle->SetProperty(Rml::PropertyId::Left, dp((*middle - m_view.start) / m_view.scale));
			m_scaleHandle->SetProperty(Rml::PropertyId::Top, dp(m_laneTops[lane] - m_view.top));
		}
		const Curve* shown = segment ? automationCurve(lane) : nullptr;
		for (int i = 0; i < m_automationArea->GetNumChildren(); ++i)
			for (const int child : {1, 4}) // the lane's curve and its trim curve
				if (auto* curve = dynamic_cast<Curve*>(m_automationArea->GetChild(i)->GetChild(child)))
					curve->setBendHandle(curve == shown ? segment : std::nullopt);
	}

	bool EventDisplay::automationDoubleClick(double x, double y)
	{
		if (m_tool != Tool::ObjectSelection || y + m_view.top < 0.0)
			return false;
		const size_t index = laneAt(y + m_view.top);
		const AutomationView* lane = automationAt(index);
		if (lane == nullptr || pointAt(*lane, index, x, y))
			return false;
		const std::optional<size_t> segment = bendAt(*lane, index, x, y, true);
		if (!segment)
			return false;
		// A double click on the handle makes the segment linear again (reference manual p. 875).
		if (lane->points[*segment].shape == engine::AutomationShape::Curve)
		{
			CurvePoint point = lane->points[*segment];
			point.shape = engine::AutomationShape::Linear;
			point.curve = 0.0;
			sendBend(*lane, point, lane->ids[*segment]);
		}
		m_gesture = AutomationGesture::None;
		m_drag = Drag::None; // the second press's release does nothing more
		return true;
	}

	void EventDisplay::placeAutomation()
	{
		if (!alive())
			return;
		size_t k = 0;
		for (size_t i = 0; i < m_laneAutomation.size() && i + 1 < m_laneTops.size(); ++i)
		{
			if (automationAt(i) == nullptr || static_cast<int>(k) >= m_automationArea->GetNumChildren())
				continue;
			Rml::Element* element = m_automationArea->GetChild(static_cast<int>(k++));
			element->SetProperty(Rml::PropertyId::Top, dp(m_laneTops[i] - m_view.top));
			element->SetProperty(Rml::PropertyId::Height, dp(m_laneTops[i + 1] - m_laneTops[i]));
			for (int c = 0; c < element->GetNumChildren(); ++c)
			{
				element->GetChild(c)->SetAttribute("start", m_view.start);
				element->GetChild(c)->SetAttribute("scale", m_view.scale);
			}
		}
		showAutomationHandle(); // the zoom or the points decide whether a segment has one
		const std::optional<EditorBox> box = editorBox();
		m_editor->SetClass("shown", box.has_value());
		if (box)
		{
			m_editor->SetProperty(Rml::PropertyId::Left, dp(box->left));
			m_editor->SetProperty(Rml::PropertyId::Top, dp(box->top));
			m_editor->SetProperty(Rml::PropertyId::Width, dp(box->right - box->left));
			m_editor->SetProperty(Rml::PropertyId::Height, dp(box->bottom - box->top));
		}
	}

	void EventDisplay::showPointSelection()
	{
		if (!alive())
			return;
		std::string text;
		for (const auto& [lane, points] : m_selectedPoints)
			for (const uint64_t point : points)
				text += (text.empty() ? "" : " ") + std::to_string(lane) + ":" + std::to_string(point);
		if (m_root->GetAttribute<Rml::String>("automation-selection", "") != text)
			m_root->SetAttribute("automation-selection", text);
	}

	double EventDisplay::automationValue(size_t lane, double y) const
	{
		const double top = m_laneTops[lane] - m_view.top;
		const double height = m_laneTops[lane + 1] - m_laneTops[lane];
		return height > 0.0 ? std::clamp(1.0 - ((y - top) / height), 0.0, 1.0) : 0.0;
	}

	double EventDisplay::automationY(size_t lane, double value) const
	{
		return m_laneTops[lane] - m_view.top +
			((1.0 - std::clamp(value, 0.0, 1.0)) * (m_laneTops[lane + 1] - m_laneTops[lane]));
	}

	std::optional<size_t> EventDisplay::pointAt(const AutomationView& lane, size_t index, double x, double y) const
	{
		std::optional<size_t> found;
		double nearest = g_pointReach * 2.0;
		for (size_t i = 0; i < lane.points.size(); ++i)
		{
			const double dx = std::abs(((lane.points[i].position - m_view.start) / m_view.scale) - x);
			const double dy = std::abs(automationY(index, lane.points[i].value) - y);
			if (dx <= g_pointReach && dy <= g_pointReach && dx + dy < nearest)
			{
				nearest = dx + dy;
				found = i;
			}
		}
		return found;
	}

	int64_t EventDisplay::pointPosition(const AutomationView& lane, double seconds) const
	{
		seconds = std::max(seconds, 0.0);
		return lane.linear ? std::llround(seconds * m_time.sampleRate) : m_time.tempo.toTicks(seconds);
	}

	std::optional<EventDisplay::EditorBox> EventDisplay::editorBox() const
	{
		// Only for ramp curves (reference manual p. 876).
		const std::optional<EditorBox> box = selectionBox();
		const AutomationView* view = box ? automationAt(box->lane) : nullptr;
		return view != nullptr && view->info.is_object() && !view->info.value("stepped", false) ? box : std::nullopt;
	}

	std::optional<EventDisplay::EditorBox> EventDisplay::selectionBox() const
	{
		if (!m_automationRange && (m_selectedPoints.size() != 1 || m_selectedPoints.begin()->second.size() < 2))
			return std::nullopt;
		const auto lane = std::find(m_laneAutomation.begin(), m_laneAutomation.end(),
			m_automationRange ? m_automationRange->lane : m_selectedPoints.begin()->first);
		if (lane == m_laneAutomation.end())
			return std::nullopt;
		const auto index = static_cast<size_t>(lane - m_laneAutomation.begin());
		const AutomationView* view = automationAt(index);
		if (view == nullptr)
			return std::nullopt;
		std::vector<CurvePoint> points;
		double first = 0.0;
		double last = 0.0;
		if (m_automationRange)
		{
			RangePoints range = rangePoints(*view);
			points = std::move(range.points);
			first = range.start;
			last = range.end;
		}
		else
		{
			for (size_t i = 0; i < view->points.size(); ++i)
				if (m_selectedPoints.begin()->second.count(view->ids[i]) != 0)
					points.push_back(view->points[i]);
			if (!points.empty())
			{
				first = points.front().position;
				last = points.back().position;
			}
		}
		if (points.size() < 2)
			return std::nullopt;
		double low = 1.0;
		double high = 0.0;
		for (const CurvePoint& point : points)
		{
			low = std::min(low, point.value);
			high = std::max(high, point.value);
		}
		const double laneTop = m_laneTops[index] - m_view.top;
		const double laneBottom = m_laneTops[index + 1] - m_view.top;
		return EditorBox{index, (first - m_view.start) / m_view.scale,
			std::max(laneTop, automationY(index, high) - g_editorMargin), (last - m_view.start) / m_view.scale,
			std::min(laneBottom, automationY(index, low) + g_editorMargin)};
	}

	std::optional<EventDisplay::EditorControl> EventDisplay::editorControlAt(double x, double y, bool alt) const
	{
		const std::optional<EditorBox> box = editorBox();
		if (!box || x < box->left - g_editorEdge || x > box->right + g_editorEdge)
			return std::nullopt;
		if (std::abs(y - box->top) <= g_editorEdge)
		{
			// The smart controls along the top (reference manual p. 876).
			if (std::abs(x - ((box->left + box->right) / 2.0)) <= g_editorCorner)
				return EditorControl::ScaleVertically;
			if (x - box->left <= g_editorCorner)
				return alt ? EditorControl::CompressLeft : EditorControl::TiltLeft;
			if (box->right - x <= g_editorCorner)
				return alt ? EditorControl::CompressRight : EditorControl::TiltRight;
			return EditorControl::MoveVertically;
		}
		if (!m_automationRange && std::abs(y - box->bottom) <= g_editorEdge) // none with a range (p. 876)
			return EditorControl::Stretch;
		if (std::abs(x - box->right) <= g_editorEdge &&
			std::abs(y - ((box->top + box->bottom) / 2.0)) <= g_editorCorner)
			return alt ? EditorControl::ScaleRelativeCenter : EditorControl::ScaleAbsoluteCenter;
		return std::nullopt;
	}

	std::pair<double, double> EventDisplay::reshaped(const Reshape& reshape, double time, double value)
	{
		const auto& [control, first, last, low, high, dt, dv, absolute] = reshape;
		const double span = last - first;
		const double middle = (first + last) / 2.0;
		// Vertical scaling around a value: by as much as makes the height from the lowest to the highest point dv
		// larger, so the highest point goes dv only around the lowest one; level points all go dv.
		const auto scaled = [&, from = low, to = high, by = dv](double around)
		{ return to > from ? around + ((value - around) * (to + by - from) / (to - from)) : value + by; };
		switch (control)
		{
		case EditorControl::MoveVertically:
			return {time, value + dv};
		case EditorControl::ScaleVertically:
			return {time, scaled(low)}; // from the lowest point up
		case EditorControl::ScaleRelativeCenter:
			return {time, scaled((low + high) / 2.0)};
		case EditorControl::ScaleAbsoluteCenter:
			return {time, scaled(absolute)};
		case EditorControl::TiltLeft:
			return {time, value + (span > 0.0 ? dv * (last - time) / span : dv)};
		case EditorControl::TiltRight:
			return {time, value + (span > 0.0 ? dv * (time - first) / span : dv)};
		case EditorControl::CompressLeft:
			if (span > 0.0 && time < middle)
				time = middle + ((time - middle) * std::max(0.0, (middle - first - dt) / (middle - first)));
			return {time, value};
		case EditorControl::CompressRight:
			if (span > 0.0 && time > middle)
				time = middle + ((time - middle) * std::max(0.0, (last + dt - middle) / (last - middle)));
			return {time, value};
		case EditorControl::Stretch:
			if (span > 0.0)
				time = first + ((time - first) * std::max(0.0, span + dt) / span);
			return {time, value};
		}
		return {time, value};
	}

	std::optional<double> EventDisplay::valueBetween(const AutomationView& lane, double seconds) const
	{
		if (lane.trims) // before its first point a trim curve is 0
			return shownValue(lane, engine::trimValueAt(trimCurveOf(lane, lane.points), pointPosition(lane, seconds)));
		const auto next = std::lower_bound(lane.points.begin(), lane.points.end(), seconds,
			[](const CurvePoint& point, double position) { return point.position < position; });
		const bool virgin = m_project.is_object() && m_project.value("virginTerritory", false);
		if (lane.points.empty() || (virgin && (next == lane.points.begin() || next == lane.points.end())))
			return std::nullopt;
		if (next == lane.points.begin())
			return next->value;
		const CurvePoint& from = *std::prev(next);
		if (from.terminator)
			return std::nullopt;
		if (next == lane.points.end())
			return from.value;
		// Ramps play in time, also over tempo changes.
		const bool gain = playsAsGain(lane.info);
		const auto at = [&](double position) { return std::llround(position * m_time.sampleRate); };
		const auto played = [&](const CurvePoint& point)
		{
			const double value = pointValue(lane, point.value);
			return engine::RenderAutomationPoint{
				at(point.position), gain ? engine::volumeGain(value) : value, point.shape, point.curve};
		};
		double value = engine::automationValue({played(from), played(*next)}, at(seconds));
		if (gain)
			value = value > 0.0 ? 20.0 * std::log10(value) : lane.info.at("minimum").get<double>();
		return displayValue(lane.info, value);
	}

	EventDisplay::RangePoints EventDisplay::rangePoints(const AutomationView& lane) const
	{
		RangePoints range;
		if (!m_automationRange || !lane.info.is_object())
			return range;
		const double from = static_cast<double>(m_automationRange->start) / m_time.sampleRate;
		const double to = static_cast<double>(m_automationRange->end) / m_time.sampleRate;
		// A point in an edge's sample is at the edge, as a tick rarely is at a sample's start.
		const auto beside = [&](const CurvePoint& point, double edge)
		{ return std::abs(point.position - edge) < 1.0 / m_time.sampleRate; };
		const auto first = std::find_if(
			lane.points.begin(), lane.points.end(), [&](const CurvePoint& point) { return beside(point, from); });
		const auto last = std::find_if(
			lane.points.rbegin(), lane.points.rend(), [&](const CurvePoint& point) { return beside(point, to); });
		range.start = first == lane.points.end() ? from : first->position;
		range.end = last == lane.points.rend() ? to : last->position;
		if (!(range.end > range.start))
			return range;
		const bool virgin = !lane.trims && m_project.is_object() && m_project.value("virginTerritory", false);
		// The curve with a point at each edge that has none, unless the edge is in a gap.
		std::vector<CurvePoint> curve = lane.points;
		const auto split = [&](double at, bool starts)
		{
			const auto next = std::lower_bound(curve.begin(), curve.end(), at,
				[](const CurvePoint& point, double position) { return point.position < position; });
			if (next != curve.end() && next->position == at)
				return;
			const std::optional<double> value = valueBetween(lane, at);
			if (!value)
				return;
			// Before the lane's first point and after its last one the curve is level: a range that starts there ramps
			// from its start, and one that ends before the first point holds up to it, as a trim curve jumps there.
			using engine::AutomationShape;
			CurvePoint edge{at, *value, starts ? AutomationShape::Linear : AutomationShape::Step};
			if (next != curve.begin() && at < lane.points.back().position)
			{
				// Each part of a bent segment is automationBend's exponential again, with its share of the bend: of its
				// time, or of its ticks on a trim curve, as valueBetween() has them.
				CurvePoint& from = *std::prev(next);
				const auto place = [&](double seconds)
				{ return lane.trims ? static_cast<double>(pointPosition(lane, seconds)) : seconds; };
				const double share =
					(place(at) - place(from.position)) / (place(next->position) - place(from.position));
				edge.shape = from.shape;
				edge.curve = from.curve * (1.0 - share);
				from.curve *= share;
			}
			else if (next != curve.begin() && !starts)
			{
				edge.shape = std::prev(next)->shape;
				edge.curve = std::prev(next)->curve;
			}
			curve.insert(next, edge);
		};
		split(range.end, false);
		// A trim curve is 0 up to its first point, where it jumps: in the range, a point holds the 0 there.
		if (const double zero = shownValue(lane, 0.0); lane.trims && !lane.points.empty() &&
			lane.points.front().position > range.start && lane.points.front().position <= range.end &&
			lane.points.front().value != zero)
			curve.insert(curve.begin(), {lane.points.front().position, zero, engine::AutomationShape::Step});
		split(range.start, true);
		std::vector<CurvePoint> atEnd;
		std::vector<CurvePoint> inside;
		const CurvePoint* before = nullptr; // the last point before the range
		const CurvePoint* ending = nullptr; // the last one before its end
		for (const CurvePoint& point : curve)
		{
			if (point.position < range.start)
				before = &point;
			else if (point.position == range.start)
				range.before.push_back(point);
			else if (point.position < range.end)
				inside.push_back(point);
			else if (point.position == range.end)
				atEnd.push_back(point);
			if (point.position < range.end)
				ending = &point;
		}
		if (before != nullptr)
		{
			// Nothing was added before it, so that it is where it is in the lane.
			const auto index = static_cast<size_t>(before - curve.data());
			if (before->shape == engine::AutomationShape::Curve && before->curve != lane.points[index].curve)
				range.bend = {index, before->curve};
		}
		const bool goesOn = !lane.points.empty() && lane.points.back().position > range.end;
		// At the start: the last point there begins the range, unless a gap follows it; those before it stay, so that
		// the curve arrives as it did.
		std::optional<CurvePoint> starts;
		if (!range.before.empty() && !range.before.back().terminator &&
			(!virgin || lane.points.back().position > range.start))
		{
			starts = range.before.back();
			range.before.pop_back();
			range.newBefore = range.before.empty() && (before != nullptr ? !before->terminator : !virgin);
		}
		if (starts && range.newBefore && range.start > 0.0)
			range.before.push_back({range.start, starts->value, engine::AutomationShape::Step});
		else
			range.newBefore = false;
		// At the end: the first point there ends the range, unless a gap comes before it; the others stay, or a copy
		// of it from which the curve goes on.
		range.after = atEnd;
		std::optional<CurvePoint> ends;
		if (!atEnd.empty() && (ending != nullptr ? !ending->terminator : !virgin))
		{
			ends = atEnd.front();
			range.after.erase(range.after.begin());
			range.newAfter = atEnd.size() == 1 && !ends->terminator && (!virgin || goesOn);
		}
		if (ends && range.newAfter)
			range.after.push_back(*ends);
		if (starts)
			range.points.push_back(*starts);
		range.points.insert(range.points.end(), inside.begin(), inside.end());
		if (ends)
			range.points.push_back(*ends);
		// A step to a point of the same value plays as a line, which an edit can tilt. An edge's value may differ from
		// its neighbour's by rounding, as valueBetween() goes through the gain.
		for (size_t i = 0; i + 1 < range.points.size(); ++i)
			if (CurvePoint& point = range.points[i]; point.shape == engine::AutomationShape::Step &&
				!point.terminator && std::abs(point.value - range.points[i + 1].value) < 1e-9)
				point.shape = engine::AutomationShape::Linear;
		return range;
	}

	std::vector<CurvePoint> EventDisplay::withEdges(
		const RangePoints& range, const std::vector<std::pair<uint64_t, CurvePoint>>& points)
	{
		std::vector<CurvePoint> result;
		if (points.empty())
			return result;
		const auto same = [](const CurvePoint& a, const CurvePoint& b)
		{ return a.position == b.position && a.value == b.value; };
		if (!range.newBefore || !same(range.before.back(), points.front().second))
			result = range.before;
		for (const auto& [id, point] : points)
		{
			result.push_back(point);
			// ponytail: compressing a range's half outwards stops at its edge.
			result.back().position = std::clamp(point.position, range.start, range.end);
		}
		if (range.newAfter && same(range.after.front(), points.back().second))
			result.pop_back();
		result.insert(result.end(), range.after.begin(), range.after.end());
		return result;
	}

	std::vector<std::pair<uint64_t, CurvePoint>> EventDisplay::editedPoints(const AutomationView& lane) const
	{
		std::vector<std::pair<uint64_t, CurvePoint>> points;
		if (m_gesture == AutomationGesture::Scale)
		{
			const auto from =
				static_cast<size_t>(std::find(lane.ids.begin(), lane.ids.end(), m_dragEvent) - lane.ids.begin());
			if (from + 1 < lane.ids.size())
				points = {{lane.ids[from], lane.points[from]}, {lane.ids[from + 1], lane.points[from + 1]}};
			return points;
		}
		if (m_automationRange)
		{
			for (const CurvePoint& point : rangePoints(lane).points)
				points.emplace_back(0, point);
			return points;
		}
		if (const auto selected = m_selectedPoints.find(lane.id); selected != m_selectedPoints.end())
			for (size_t i = 0; i < lane.points.size(); ++i)
				if (selected->second.count(lane.ids[i]) != 0)
					points.emplace_back(lane.ids[i], lane.points[i]);
		return points;
	}

	bool EventDisplay::continuous(const AutomationView& lane, const std::set<uint64_t>& selected)
	{
		const auto in = [&](uint64_t id) { return selected.count(id) != 0; };
		const auto first = std::find_if(lane.ids.begin(), lane.ids.end(), in);
		const auto last = std::find_if(lane.ids.rbegin(), lane.ids.rend(), in).base();
		return first >= last || std::all_of(first, last, in);
	}

	std::optional<size_t> EventDisplay::scaleAt(
		const AutomationView& lane, size_t index, double x, double y, bool onHandle) const
	{
		if (y - (m_laneTops[index] - m_view.top) > g_editorEdge)
			return std::nullopt;
		for (size_t i = 0; i + 1 < lane.points.size(); ++i)
		{
			const CurvePoint& from = lane.points[i];
			const double x0 = (from.position - m_view.start) / m_view.scale;
			const double x1 = (lane.points[i + 1].position - m_view.start) / m_view.scale;
			if (x <= x0 || x >= x1)
				continue;
			if (from.shape == engine::AutomationShape::Step || from.terminator || x1 - x0 < g_bendWidth ||
				(onHandle && std::abs(x - ((x0 + x1) / 2.0)) > g_editorCorner))
				return std::nullopt;
			return i;
		}
		return std::nullopt;
	}

	std::vector<std::pair<uint64_t, CurvePoint>> EventDisplay::transformed(double x, double y) const
	{
		const AutomationView* lane = automationAt(m_gestureLane);
		if (lane == nullptr)
			return {};
		std::vector<std::pair<uint64_t, CurvePoint>> points = editedPoints(*lane);
		if (points.empty())
			return points;
		const double height = m_laneTops[m_gestureLane + 1] - m_laneTops[m_gestureLane];
		auto [dx, dy] = std::make_pair(x - m_pressX, y - m_pressY);
		const bool moves = m_gesture == AutomationGesture::Move || m_gesture == AutomationGesture::Copy;
		if (moves)
			std::tie(dx, dy) = restricted(dx, dy, has(m_pressed, "ctrl"));
		const double dv = height > 0.0 ? -dy / height : 0.0;
		// A move snaps the pressed point's time and keeps the others' distance to it; Ctrl with another modifier
		// turns snapping off (reference manual p. 877).
		double dt = dx * m_view.scale;
		const bool snapOff = has(m_pressed, "ctrl") && (has(m_pressed, "alt") || has(m_pressed, "shift"));
		if (moves && !snapOff)
		{
			const auto pressed = std::find(lane->ids.begin(), lane->ids.end(), m_dragEvent);
			if (pressed != lane->ids.end() && dx != 0.0)
			{
				const double from = lane->points[static_cast<size_t>(pressed - lane->ids.begin())].position;
				const time::Position to = snapAt(from + dt, from);
				dt = (static_cast<double>(time::toSamples(to, m_time.tempo, m_time.sampleRate)) / m_time.sampleRate) -
					from;
			}
		}
		// A selection with unselected points in it can't move past any other point (reference manual p. 878). Points at
		// one position play in the order of their ids, so where that is the other way round it stops one tick or sample
		// before the other point.
		const auto secondsAt = [&](int64_t position)
		{ return lane->linear ? static_cast<double>(position) / m_time.sampleRate : m_time.tempo.toSeconds(position); };
		if (const auto selected = m_selectedPoints.find(lane->id); m_gesture == AutomationGesture::Move &&
			selected != m_selectedPoints.end() && !continuous(*lane, selected->second))
			for (size_t i = 0; i + 1 < lane->points.size(); ++i)
			{
				const bool leftMoves = selected->second.count(lane->ids[i]) != 0;
				if (leftMoves == (selected->second.count(lane->ids[i + 1]) != 0))
					continue;
				const double left = lane->points[i].position;
				const double right = lane->points[i + 1].position;
				const int64_t apart = lane->ids[i] < lane->ids[i + 1] ? 0 : 1;
				if (leftMoves)
					dt = std::min(dt, std::max(0.0, secondsAt(pointPosition(*lane, right) - apart) - left));
				else
					dt = std::max(dt, std::min(0.0, secondsAt(pointPosition(*lane, left) + apart) - right));
			}
		// The lane's middle is its absolute center.
		Reshape reshape = {
			m_control, points.front().second.position, points.back().second.position, 1.0, 0.0, dt, dv, 0.5};
		for (const auto& [id, point] : points)
		{
			reshape.low = std::min(reshape.low, point.value);
			reshape.high = std::max(reshape.high, point.value);
		}
		for (auto& [id, point] : points)
		{
			const double from = point.value;
			if (moves)
			{
				point.position += dt;
				point.value += dv;
			}
			else
			{
				std::tie(point.position, point.value) = reshaped(reshape, point.position, point.value);
			}
			point.position = std::max(0.0, point.position);
			// On the lane, but a trim curve's point past its edge may stay there.
			point.value = std::clamp(point.value, std::min(0.0, from), std::max(1.0, from));
		}
		return points;
	}

	std::set<uint64_t> EventDisplay::covered(
		const AutomationView& lane, const std::vector<std::pair<uint64_t, CurvePoint>>& moved) const
	{
		std::set<uint64_t> result;
		const bool copies = m_gesture == AutomationGesture::Copy;
		if ((!copies && m_gesture != AutomationGesture::Move) || moved.empty())
			return result;
		std::set<uint64_t> ids;
		for (const auto& [id, point] : moved)
			ids.insert(id);
		size_t first = lane.ids.size();
		size_t last = 0;
		for (size_t i = 0; i < lane.ids.size(); ++i)
			if (ids.count(lane.ids[i]) != 0)
			{
				first = std::min(first, i);
				last = i;
			}
		// A move that keeps the times replaces nothing: the other point of a jump at the selection's edge stays.
		if (keepsTimes(lane, moved))
			return result;
		// A selection with unselected points in it replaces nothing: it stops at the other points (transformed).
		for (size_t i = first; !copies && i <= last && i < lane.ids.size(); ++i)
			if (ids.count(lane.ids[i]) == 0)
				return result;
		const auto [low, high] = std::minmax_element(moved.begin(), moved.end(),
			[](const auto& a, const auto& b) { return a.second.position < b.second.position; });
		for (size_t i = 0; i < lane.ids.size(); ++i)
			if ((copies || i < first || i > last) && lane.points[i].position >= low->second.position &&
				lane.points[i].position <= high->second.position)
				result.insert(lane.ids[i]);
		return result;
	}

	bool EventDisplay::keepsTimes(
		const AutomationView& lane, const std::vector<std::pair<uint64_t, CurvePoint>>& moved) const
	{
		// To half a sample, as a snap back gives them. The moved points are in the lane's order (transformed).
		auto at = lane.ids.begin();
		return std::all_of(moved.begin(), moved.end(),
			[&](const std::pair<uint64_t, CurvePoint>& each)
			{
				at = std::find(at, lane.ids.end(), each.first);
				return std::abs(each.second.position -
						   lane.points[static_cast<size_t>(at - lane.ids.begin())].position) <= 0.5 / m_time.sampleRate;
			});
	}

	std::vector<CurvePoint> EventDisplay::replaced(
		const AutomationView& lane, double start, double end, const std::vector<CurvePoint>& points)
	{
		std::vector<CurvePoint> result;
		for (const CurvePoint& point : lane.points)
			if (point.position < start || point.position > end)
				result.push_back(point);
		result.insert(result.end(), points.begin(), points.end());
		std::stable_sort(result.begin(), result.end(),
			[](const CurvePoint& a, const CurvePoint& b) { return a.position < b.position; });
		return result;
	}

	std::vector<CurvePoint> EventDisplay::linePoints(double x, double y) const
	{
		using engine::AutomationShape;
		const double t0 = m_view.start + (std::min(m_pressX, x) * m_view.scale);
		const double t1 = m_view.start + (std::max(m_pressX, x) * m_view.scale);
		// From left to right: the value where the drag started on its side.
		const bool rightwards = x >= m_pressX;
		const double v0 = automationValue(m_gestureLane, rightwards ? m_pressY : y);
		const double v1 = automationValue(m_gestureLane, rightwards ? y : m_pressY);
		std::vector<CurvePoint> points;
		if (!(t1 > t0))
			return points;
		switch (m_lineMode)
		{
		case LineMode::Line:
			return {{t0, v0, AutomationShape::Linear, 0.0}, {t1, v1, AutomationShape::Linear, 0.0}};
		case LineMode::Parabola:
			// Fast at first when drawn rightwards, slow at first when drawn leftwards (reference manual p. 873).
			return {{t0, v0, AutomationShape::Curve, rightwards ? 0.5 : -0.5}, {t1, v1, AutomationShape::Linear, 0.0}};
		case LineMode::Sine:
		case LineMode::Triangle:
		case LineMode::Square:
			break;
		}
		// Periods of the grid (reference manual p. 874), as zoom adapts it, between the start's value and the end's.
		const time::Ticks start = m_time.tempo.toTicks(t0);
		const double period =
			std::max(m_time.tempo.toSeconds(start + (snapGrid().zoomStep * m_linePeriods)) - t0, m_view.scale);
		const int steps = m_lineMode == LineMode::Sine ? g_sinePoints : 2;
		const double step = period / steps;
		for (int64_t i = 0; t0 + (static_cast<double>(i) * step) < t1; ++i)
		{
			const double at = t0 + (static_cast<double>(i) * step);
			const double phase = static_cast<double>(i % steps) / steps; // in its period
			double value = phase < 0.5 ? v0 : v1;
			AutomationShape shape = m_lineMode == LineMode::Square ? AutomationShape::Step : AutomationShape::Linear;
			if (m_lineMode == LineMode::Sine)
				value = v0 + ((v1 - v0) * (1.0 - std::cos(2.0 * g_pi * phase)) / 2.0);
			points.push_back({at, value, shape, 0.0});
		}
		points.push_back({t1, m_lineMode == LineMode::Square ? points.back().value : v1, AutomationShape::Linear, 0.0});
		return points;
	}

	void EventDisplay::automationEdit(const std::string& description, const AutomationView& lane, Json commands,
		std::function<void(const Json& result)> then)
	{
		// A refused edit is reported, and its preview goes.
		const auto refused = [this](const engine::Result& result)
		{
			if (result.ok())
				return false;
			showRefusal(result.error);
			showAutomationLanes();
			return true;
		};
		if (unaddedLane(lane.id) != nullptr && !commands.empty())
		{
			// The first points add the lane, which reads, in their undo step (#1918): its transaction, then theirs
			// with the same merge key, which joins that step once the lane's id is known.
			const std::string merge = "automation-lane-" + std::to_string(lane.id);
			const Json add = {{"command", "automationLane.add"},
				{"parameters", {{isBus(lane.track) ? "bus" : "track", lane.track}, {"target", lane.target}}}};
			m_binding.send("history.transaction",
				{{"description", description}, {"merge", merge}, {"commands", Json::array({add})}},
				[this, refused = refused, description = description, merge = merge, commands = std::move(commands),
					alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (alive.expired() || refused(result))
						return;
					Json points = commands;
					for (Json& command : points)
						command.at("parameters")["lane"] = result.value.at("results").at(0).at("lane").at("id");
					m_binding.send("history.transaction",
						{{"description", description}, {"merge", merge}, {"commands", std::move(points)}},
						[refused, alive](const engine::Result& added)
						{
							if (!alive.expired())
								refused(added);
						});
				});
			return;
		}
		// A click with a tool turns reading on (reference manual p. 873).
		if (!lane.read)
			commands.insert(commands.begin(),
				Json{{"command", "automationLane.set"}, {"parameters", {{"lane", lane.id}, {"read", true}}}});
		if (!commands.empty())
			m_binding.send("history.transaction", {{"description", description}, {"commands", std::move(commands)}},
				[refused, then = std::move(then), alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && !refused(result) && then)
						then(result.value.at("results").back());
				});
	}

	void EventDisplay::replacePoints(const AutomationView& lane, double start, double end,
		const std::vector<CurvePoint>& points, const std::string& description, Json commands)
	{
		std::vector<uint64_t> removed;
		for (size_t i = 0; i < lane.points.size(); ++i)
			if (lane.points[i].position >= start && lane.points[i].position <= end)
				removed.push_back(lane.ids[i]);
		if (!removed.empty())
			commands.push_back({{"command", "automationPoint.remove"},
				{"parameters", {{"lane", lane.id}, {"points", removed}, {"trim", lane.trims}}}});
		Json added = Json::array();
		for (const CurvePoint& point : points)
		{
			Json json = {{"position", pointPosition(lane, point.position)}, {"value", pointValue(lane, point.value)},
				{"shape", shapeName(point.shape)}};
			if (point.shape == engine::AutomationShape::Curve)
				json["curve"] = point.curve;
			if (point.terminator)
				json["terminator"] = true;
			added.push_back(std::move(json));
		}
		if (!added.empty())
			commands.push_back({{"command", "automationPoint.add"},
				{"parameters", {{"lane", lane.id}, {"points", std::move(added)}, {"trim", lane.trims}}}});
		automationEdit(description, lane, std::move(commands));
	}

	bool EventDisplay::automationDown(double x, double y)
	{
		const size_t index = laneAt(y + m_view.top);
		const AutomationView* lane = y + m_view.top < 0.0 ? nullptr : automationAt(index);
		if (lane == nullptr)
		{
			if (!m_selectedPoints.empty())
				selectPoints({});
			return false;
		}
		if (m_tool == Tool::Zoom || m_tool == Tool::Play) // as on the track's own lane
			return false;
		if (m_chooseLane) // so that Paste doesn't go to one selected before
			m_chooseLane(lane->id);
		m_clickSelectsPoint = false;
		m_drag = Drag::Automation;
		m_gestureLane = index;
		m_gesture = AutomationGesture::None;
		m_drawn.clear();
		m_linePeriods = 1;
		m_pointsBefore = m_selectedPoints;
		m_automationRangeBefore = m_automationRange;
		if (!m_selection.empty())
			select({});
		if (!lane->info.is_object())
			return true; // its range isn't known yet
		const bool add = has(m_pressed, "ctrl") || has(m_pressed, "shift");
		const bool alt = m_pressed == "alt"; // copies the selection, or draws (reference manual pp. 873, 878)
		const auto draw = [&]
		{
			m_gesture = AutomationGesture::Draw;
			m_drawn.push_back({m_view.start + (x * m_view.scale), automationValue(index, y)});
		};
		// With Alt, a drag from anywhere inside the box around the selected points copies them (p. 878), but from the
		// event editor's controls for Alt.
		const std::optional<EditorBox> selection =
			alt && m_tool == Tool::ObjectSelection && !m_automationRange ? selectionBox() : std::nullopt;
		const bool copies = selection && selection->lane == index && x >= selection->left && x <= selection->right &&
			y >= selection->top && y <= selection->bottom;
		const auto editor = [&]
		{
			// The box's borders reach into the lanes next to its own, where a press is on that lane.
			const std::optional<EditorBox> box = editorBox();
			const std::optional<EditorControl> control = editorControlAt(x, y, has(m_pressed, "alt"));
			if (!control || !box || box->lane != index ||
				(copies && *control != EditorControl::CompressLeft && *control != EditorControl::CompressRight &&
					*control != EditorControl::ScaleRelativeCenter))
				return false;
			m_control = *control;
			m_gesture = AutomationGesture::Editor;
			return true;
		};
		switch (m_tool)
		{
		case Tool::ObjectSelection:
			if (const std::optional<size_t> point = pointAt(*lane, index, x, y))
			{
				// A press selects the point (with Ctrl or Shift adds it, or released without moving takes it out) and
				// a drag moves the selection, as with events.
				const uint64_t id = lane->ids[*point];
				std::map<uint64_t, std::set<uint64_t>> points = m_selectedPoints;
				const bool selected = points[lane->id].count(id) != 0;
				m_dragToggles = add && selected;
				// Released without moving, a plain click selects only the point (reference manual p. 875).
				m_clickSelectsPoint = !add && selected && (points.size() > 1 || points[lane->id].size() > 1);
				if (add && !selected)
					points[lane->id].insert(id);
				else if (!selected)
					points = {{lane->id, {id}}};
				m_dragEvent = id;
				m_gesture = alt ? AutomationGesture::Copy : AutomationGesture::Move;
				selectPoints(std::move(points));
				return true;
			}
			if (const std::optional<size_t> segment = alt ? std::nullopt : bendAt(*lane, index, x, y, true))
			{
				m_dragEvent = lane->ids[*segment];
				m_gesture = AutomationGesture::Bend;
				return true;
			}
			if (editor())
				return true;
			if (copies)
			{
				const std::set<uint64_t>& points = m_selectedPoints.at(lane->id);
				const auto first = std::find_if(
					lane->ids.begin(), lane->ids.end(), [&](uint64_t id) { return points.count(id) != 0; });
				m_dragEvent = first == lane->ids.end() ? 0 : *first; // which snaps
				m_gesture = AutomationGesture::Copy;
				return true;
			}
			if (const std::optional<size_t> segment = alt || add ? std::nullopt : scaleAt(*lane, index, x, y, true))
			{
				m_dragEvent = lane->ids[*segment];
				m_control = EditorControl::ScaleVertically;
				m_gesture = AutomationGesture::Scale;
				return true;
			}
			// A click on an empty spot adds a point; without Ctrl or Shift it ends the selection first.
			m_pointsBase = add ? m_selectedPoints : std::map<uint64_t, std::set<uint64_t>>();
			if (!add && !m_selectedPoints.empty())
				selectPoints({});
			if (alt)
			{
				draw();
				return true;
			}
			// The trim curve is dragged up or down (p. 888).
			m_gesture = !add && onTrimCurve(*lane, index, x, y) ? AutomationGesture::Trim : AutomationGesture::Add;
			return true;
		case Tool::RangeSelection:
			// The event editor's controls on the range, or a new range (reference manual pp. 876-877).
			if (!editor())
			{
				m_gesture = AutomationGesture::Range;
				deselectAutomation();
				if (m_range)
					setRange(std::nullopt);
			}
			return true;
		case Tool::Draw:
			draw();
			return true;
		case Tool::Line:
			// Only on ramp curves (reference manual p. 874).
			if (!lane->info.value("stepped", false))
				m_gesture = AutomationGesture::Line;
			return true;
		case Tool::Erase:
			m_gesture = AutomationGesture::Erase;
			return true;
		default:
			return true;
		}
	}

	void EventDisplay::automationMove(double x, double y, bool shift)
	{
		const AutomationView* lane = automationAt(m_gestureLane);
		if (lane == nullptr)
			return;
		switch (m_gesture)
		{
		case AutomationGesture::Add:
		{
			// A rectangle selects the points in it, on the pressed lane.
			const double left = std::min(m_pressX, x);
			const double right = std::max(m_pressX, x);
			const double top = std::min(m_pressY, y);
			const double bottom = std::max(m_pressY, y);
			showRectangle(true, left, top, right, bottom);
			std::map<uint64_t, std::set<uint64_t>> points = m_pointsBase;
			for (size_t i = 0; i < lane->points.size(); ++i)
			{
				const double px = (lane->points[i].position - m_view.start) / m_view.scale;
				const double py = automationY(m_gestureLane, lane->points[i].value);
				if (px >= left && px <= right && py >= top && py <= bottom)
					points[lane->id].insert(lane->ids[i]);
			}
			selectPoints(std::move(points));
			break;
		}
		case AutomationGesture::Copy:
		{
			const std::vector<std::pair<uint64_t, CurvePoint>> copies = transformed(x, y);
			const std::set<uint64_t> replaced = covered(*lane, copies);
			std::vector<CurvePoint> points;
			for (size_t i = 0; i < lane->points.size(); ++i)
				if (replaced.count(lane->ids[i]) == 0)
					points.push_back(lane->points[i]);
			if (keepsTimes(*lane, copies))
				points = lane->points; // nothing is copied onto itself
			else
				for (const auto& [id, point] : copies)
					points.push_back(point);
			preview(m_gestureLane, std::move(points));
			break;
		}
		case AutomationGesture::Range:
		{
			const auto at = [this](double dpX)
			{
				return std::max<int64_t>(0,
					time::toSamples(
						snapAt(m_view.start + (dpX * m_view.scale), std::nullopt), m_time.tempo, m_time.sampleRate));
			};
			const auto [start, end] = std::minmax({at(m_pressX), at(x)});
			setAutomationRange(start < end ? std::optional<AutomationRange>({lane->id, start, end}) : std::nullopt);
			break;
		}
		case AutomationGesture::Move:
		case AutomationGesture::Editor:
		case AutomationGesture::Scale:
		{
			const std::vector<std::pair<uint64_t, CurvePoint>> moved = transformed(x, y);
			if (m_automationRange && m_gesture == AutomationGesture::Editor)
			{
				const RangePoints range = rangePoints(*lane);
				std::vector<CurvePoint> points = replaced(*lane, range.start, range.end, withEdges(range, moved));
				if (range.bend) // before the range, where the points stay as they are
					points[range.bend->first].curve = range.bend->second;
				preview(m_gestureLane, std::move(points));
				break;
			}
			const std::set<uint64_t> replaced = covered(*lane, moved);
			std::vector<CurvePoint> points;
			auto next = moved.begin(); // in the lane's order
			for (size_t i = 0; i < lane->points.size(); ++i)
				if (next != moved.end() && next->first == lane->ids[i])
					points.push_back((next++)->second);
				else if (replaced.count(lane->ids[i]) == 0)
					points.push_back(lane->points[i]);
			preview(m_gestureLane, std::move(points));
			break;
		}
		case AutomationGesture::Draw:
		{
			m_drawn.push_back({m_view.start + (x * m_view.scale), automationValue(m_gestureLane, y)});
			const auto [first, last] = std::minmax_element(m_drawn.begin(), m_drawn.end(),
				[](const CurvePoint& a, const CurvePoint& b) { return a.position < b.position; });
			preview(m_gestureLane, replaced(*lane, first->position, last->position, m_drawn));
			break;
		}
		case AutomationGesture::Line:
		{
			// With Shift the drag's length sets the period, in multiples of the grid, which stays when Shift goes up
			// (reference manual p. 874).
			if (shift)
			{
				const auto ticks = [this](double dpX)
				{ return m_time.tempo.toTicks(m_view.start + (dpX * m_view.scale)); };
				const double length = std::abs(static_cast<double>(ticks(x) - ticks(m_pressX)));
				m_linePeriods = std::max<int64_t>(1, std::llround(length / static_cast<double>(snapGrid().zoomStep)));
			}
			const std::vector<CurvePoint> points = linePoints(x, y);
			if (!points.empty())
				preview(m_gestureLane, replaced(*lane, points.front().position, points.back().position, points));
			break;
		}
		case AutomationGesture::Bend:
			if (const auto point = bent(*lane, y))
			{
				std::vector<CurvePoint> points = lane->points;
				points[point->first] = point->second;
				preview(m_gestureLane, std::move(points));
			}
			break;
		case AutomationGesture::Trim:
			preview(m_gestureLane, movedTrim(*lane, y));
			break;
		case AutomationGesture::Erase:
		case AutomationGesture::None:
			break;
		}
	}

	bool EventDisplay::cancelAutomation()
	{
		if (m_drag != Drag::Automation || !m_dragMoved)
			return false;
		m_drag = Drag::None;
		m_dragMoved = false;
		m_dragToggles = false;
		m_clickSelectsPoint = false;
		m_drawn.clear();
		showRectangle(false);
		const AutomationGesture gesture = std::exchange(m_gesture, AutomationGesture::None);
		if (gesture == AutomationGesture::Range)
			setAutomationRange(m_automationRangeBefore);
		if (gesture == AutomationGesture::Add || gesture == AutomationGesture::Trim ||
			gesture == AutomationGesture::Draw || (gesture == AutomationGesture::Range && !m_automationRange))
			selectPoints(m_pointsBefore); // the press ended it
		else
			showAutomationLanes(); // without the preview
		return true;
	}

	void EventDisplay::automationUp(double x, double y)
	{
		showRectangle(false);
		const AutomationGesture gesture = m_gesture; // transformed() reads it
		const AutomationView* lane = automationAt(m_gestureLane);
		if (lane == nullptr || !lane->info.is_object())
		{
			m_gesture = AutomationGesture::None;
			return;
		}
		const auto clicked = [&]
		{
			// A point where the click was, snapped (reference manual pp. 872-873).
			const time::Position at = snapAt(m_view.start + (m_pressX * m_view.scale), std::nullopt);
			const double seconds =
				static_cast<double>(time::toSamples(at, m_time.tempo, m_time.sampleRate)) / m_time.sampleRate;
			const CurvePoint point{seconds, automationValue(m_gestureLane, m_pressY)};
			replacePoints(*lane, seconds, seconds, {point});
		};
		switch (gesture)
		{
		case AutomationGesture::Add:
			if (!m_dragMoved)
				clicked();
			break;
		case AutomationGesture::Trim:
		{
			if (!m_dragMoved)
			{
				clicked();
				break;
			}
			const std::vector<CurvePoint> points = movedTrim(*lane, y);
			const size_t added = points.size() - lane->points.size(); // the point at the project start, or none
			if (points.back().value == (lane->points.empty() ? shownValue(*lane, 0.0) : lane->points.back().value))
			{
				showAutomationLanes(); // no higher or lower than before: without the previewed point at the start
				break;
			}
			Json commands = Json::array();
			Json changes = Json::array();
			for (size_t i = 0; i < lane->ids.size(); ++i)
				changes.push_back({{"id", lane->ids[i]}, {"value", pointValue(*lane, points[i + added].value)}});
			if (!changes.empty())
				commands.push_back({{"command", "automationPoint.set"},
					{"parameters", {{"lane", lane->id}, {"points", std::move(changes)}, {"trim", true}}}});
			if (added != 0)
			{
				const Json start = {
					{"position", 0}, {"value", pointValue(*lane, points.front().value)}, {"shape", "step"}};
				commands.push_back({{"command", "automationPoint.add"},
					{"parameters", {{"lane", lane->id}, {"points", Json::array({start})}, {"trim", true}}}});
			}
			automationEdit(m_strings.text("undo.moveTrimCurve"), *lane, std::move(commands));
			break;
		}
		case AutomationGesture::Draw:
		{
			if (!m_dragMoved || m_drawn.size() < 2)
			{
				clicked();
				break;
			}
			std::stable_sort(m_drawn.begin(), m_drawn.end(),
				[](const CurvePoint& a, const CurvePoint& b) { return a.position < b.position; });
			const double height = m_laneTops[m_gestureLane + 1] - m_laneTops[m_gestureLane];
			std::vector<std::pair<double, double>> path;
			path.reserve(m_drawn.size());
			for (const CurvePoint& point : m_drawn)
				path.emplace_back(point.position / m_view.scale, point.value * height);
			std::vector<bool> keep(path.size(), false);
			keep.front() = true;
			keep.back() = true;
			reduce(path, 0, path.size() - 1, keep);
			std::vector<CurvePoint> points;
			for (size_t i = 0; i < m_drawn.size(); ++i)
				if (keep[i])
					points.push_back(m_drawn[i]);
			replacePoints(*lane, points.front().position, points.back().position, points);
			break;
		}
		case AutomationGesture::Line:
		{
			const std::vector<CurvePoint> points = linePoints(x, y);
			if (m_dragMoved && !points.empty())
				replacePoints(*lane, points.front().position, points.back().position, points);
			break;
		}
		case AutomationGesture::Copy:
		{
			if (!m_dragMoved)
			{
				if (std::exchange(m_clickSelectsPoint, false))
					selectPoints({{lane->id, {m_dragEvent}}});
				break;
			}
			const std::vector<std::pair<uint64_t, CurvePoint>> copies = transformed(x, y);
			if (copies.empty() || keepsTimes(*lane, copies))
			{
				showAutomationLanes(); // without the preview
				break;
			}
			Json points = Json::array();
			auto from = lane->ids.begin(); // the copies are in the lane's order
			for (const auto& [id, point] : copies)
			{
				Json copy = {{"id", id}, {"position", pointPosition(*lane, point.position)}};
				from = std::find(from, lane->ids.end(), id);
				if (point.value != lane->points[static_cast<size_t>(from - lane->ids.begin())].value)
					copy["value"] = pointValue(*lane, point.value);
				points.push_back(std::move(copy));
			}
			automationEdit(m_strings.text("undo.copyAutomationPoints"), *lane,
				Json::array({{{"command", "automationPoint.duplicate"},
					{"parameters", {{"lane", lane->id}, {"points", std::move(points)}, {"trim", lane->trims}}}}}),
				[this, id = lane->id](const Json& result)
				{
					std::set<uint64_t> copied;
					for (const Json& point : result.at("points"))
						copied.insert(point.at("id").get<uint64_t>());
					selectPoints({{id, std::move(copied)}});
				});
			break;
		}
		case AutomationGesture::Range: // the last move set it
			break;
		case AutomationGesture::Move:
		case AutomationGesture::Editor:
		case AutomationGesture::Scale:
		{
			if (!m_dragMoved && gesture == AutomationGesture::Scale)
				clicked(); // on an empty spot
			if (!m_dragMoved && std::exchange(m_dragToggles, false))
			{
				std::map<uint64_t, std::set<uint64_t>> points = m_selectedPoints;
				points[lane->id].erase(m_dragEvent);
				selectPoints(std::move(points));
			}
			if (!m_dragMoved && std::exchange(m_clickSelectsPoint, false))
				selectPoints({{lane->id, {m_dragEvent}}});
			if (!m_dragMoved)
				break;
			const std::vector<std::pair<uint64_t, CurvePoint>> moved = transformed(x, y);
			if (moved.empty())
				break;
			if (m_automationRange && gesture == AutomationGesture::Editor)
			{
				const RangePoints range = rangePoints(*lane);
				Json commands = Json::array();
				if (range.bend)
					commands.push_back({{"command", "automationPoint.set"},
						{"parameters",
							{{"lane", lane->id},
								{"points",
									Json::array(
										{{{"id", lane->ids[range.bend->first]}, {"curve", range.bend->second}}})},
								{"trim", lane->trims}}}});
				replacePoints(*lane, range.start, range.end, withEdges(range, moved), "Edit Automation Points",
					std::move(commands));
				break;
			}
			Json commands = Json::array();
			if (const std::set<uint64_t> replaced = covered(*lane, moved); !replaced.empty())
				commands.push_back({{"command", "automationPoint.remove"},
					{"parameters", {{"lane", lane->id}, {"points", replaced}, {"trim", lane->trims}}}});
			Json changes = Json::array();
			for (const auto& [id, point] : moved)
				changes.push_back({{"id", id}, {"position", pointPosition(*lane, point.position)},
					{"value", pointValue(*lane, point.value)}});
			commands.push_back({{"command", "automationPoint.set"},
				{"parameters", {{"lane", lane->id}, {"points", changes}, {"trim", lane->trims}}}});
			automationEdit(m_strings.text(gesture == AutomationGesture::Move ? "undo.moveAutomationPoints"
																			 : "undo.editAutomationPoints"),
				*lane, std::move(commands));
			break;
		}
		case AutomationGesture::Bend:
			// The curve comes back from its middle only nearly: a drag to the height it started at sends nothing.
			if (const auto point = m_dragMoved ? bent(*lane, y) : std::nullopt;
				point && std::abs(point->second.curve - lane->points[point->first].curve) > 1e-9)
				sendBend(*lane, point->second, m_dragEvent);
			break;
		case AutomationGesture::Erase:
			if (const std::optional<size_t> point = pointAt(*lane, m_gestureLane, x, y))
				edit("automationPoint.remove",
					{{"lane", lane->id}, {"points", {lane->ids[*point]}}, {"trim", lane->trims}});
			break;
		case AutomationGesture::None:
			break;
		}
		m_gesture = AutomationGesture::None;
		m_drawn.clear();
	}
}
