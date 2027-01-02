// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/projectrules.h"

#include "engine/document/projectmodel.h"
#include "engine/document/trackvisibility.h"
#include "engine/engine.h"
#include "engine/midi/ruleposition.h"
#include "engine/rulepresets.h"
#include "engine/settings/store.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		constexpr std::string_view g_presetsKey = "projectRules.presets";
		constexpr double g_logicalTick = static_cast<double>(time::g_ticksPerQuarter) / midi::g_logicalTicksPerQuarter;

		constexpr const char* g_targets[] = {
			"mediaType", "containerType", "name", "position", "length", "colorName", "property", "lastEvent"};
		constexpr const char* g_conditions[] = {"equal", "unequal", "bigger", "biggerOrEqual", "less", "lessOrEqual",
			"insideRange", "outsideRange", "insideBarRange", "outsideBarRange", "beforeCursor", "beyondCursor",
			"insideCycle", "outsideCycle", "insideTrackLoop", "exactlyMatchingCycle", "insideSelectedMarker",
			"allTypes", "propertyIsSet", "propertyIsNotSet", "contains", "containsNot", "everyOther"};
		constexpr const char* g_timeBases[] = {"ticks", "seconds", "samples", "frames"};
		constexpr const char* g_joins[] = {"and", "or"};
		constexpr const char* g_functions[] = {"delete", "transform", "select", "deselect"};
		constexpr const char* g_actionTargets[] = {"position", "length", "trackOperation", "name", "color", "trim"};
		constexpr const char* g_operations[] = {"add", "subtract", "multiplyBy", "divideBy", "roundBy", "setRandom",
			"setRelativeRandom", "setFixed", "moveToCursor", "replace", "append", "prepend", "generateName",
			"replaceSearchString", "eraseBefore", "eraseAfter", "eraseFrontCharacter", "eraseEndCharacter", "mute",
			"solo", "record", "monitor", "timeDomain", "hideTrack", "folder", "read", "write", "increment", "decrement",
			"incrementVolume", "decrementVolume"};
		constexpr const char* g_mediaTypes[] = {"audio", "midi", "automation", "marker", "tempo", "signature",
			"arranger", "transpose", "chord", "group", "effect", "vca"};
		constexpr const char* g_containerTypes[] = {"folder", "track", "part", "event"};
		constexpr const char* g_properties[] = {"isMuted", "isSelected", "isEmpty", "isHidden", "hasTrackVersion",
			"followsChordTrack", "isDisabled", "parentIsSelected"};
		constexpr const char* g_counters[] = {"eventCounter"};
		constexpr const char* g_switches[] = {"on", "off", "toggle"};
		constexpr const char* g_timeDomains[] = {"musical", "linear", "toggle"};
		constexpr const char* g_foldStates[] = {"open", "close", "toggle"};

		template <size_t N> std::vector<std::string> names(const char* const (&list)[N])
		{
			return {std::begin(list), std::end(list)};
		}

		template <size_t N> int indexOf(const char* const (&list)[N], const std::string& name, const std::string& what)
		{
			for (size_t i = 0; i < N; ++i)
				if (name == list[i])
					return static_cast<int>(i);
			throw std::invalid_argument(what + " " + name + " is unknown");
		}

		template <size_t N> bool isOneOf(const char* const (&list)[N], const std::string& name)
		{
			return std::any_of(std::begin(list), std::end(list), [&name](const char* item) { return name == item; });
		}

		void requireObject(const Json& item, const std::string& name)
		{
			if (!item.is_object())
				throw std::invalid_argument(name + " must be an object");
		}

		double number(const Json& item, const char* key, const std::string& name)
		{
			const auto found = item.find(key);
			if (found == item.end())
				return 0.0;
			if (!found->is_number())
				throw std::invalid_argument(name + "." + key + " must be a number");
			const double value = found->get<double>();
			if (!std::isfinite(value) || std::abs(value) > 1e12)
				throw std::invalid_argument(name + "." + key + " is out of range");
			return value;
		}

		std::string text(const Json& item, const char* key, const std::string& name, const char* fallback = "")
		{
			const auto found = item.find(key);
			if (found == item.end())
				return fallback;
			if (!found->is_string())
				throw std::invalid_argument(name + "." + key + " must be a string");
			return found->get<std::string>();
		}

		int brackets(const Json& item, const char* key, const std::string& name)
		{
			const double value = number(item, key, name);
			if (value != std::floor(value) || value < 0 || value > 3)
				throw std::invalid_argument(name + "." + key + " must be 0 to 3");
			return static_cast<int>(value);
		}

		bool isTextTarget(ProjectTarget target)
		{
			return target != ProjectTarget::Position && target != ProjectTarget::Length;
		}

		ProjectFilterLine filterFromJson(const Json& item, const std::string& name)
		{
			using C = ProjectCondition;
			using T = ProjectTarget;
			requireObject(item, name);
			ProjectFilterLine line;
			line.open = brackets(item, "open", name);
			line.close = brackets(item, "close", name);
			line.target = static_cast<T>(indexOf(g_targets, text(item, "target", name), "target"));
			line.condition = static_cast<C>(indexOf(g_conditions, text(item, "condition", name), "condition"));
			line.join = static_cast<midi::LogicalBool>(indexOf(g_joins, text(item, "join", name, "and"), "join"));
			const auto allow = [&](std::initializer_list<C> conditions)
			{
				if (std::find(conditions.begin(), conditions.end(), line.condition) == conditions.end())
					throw std::invalid_argument(name + ": " + g_targets[static_cast<size_t>(line.target)] +
						" has no condition " + g_conditions[static_cast<size_t>(line.condition)]);
			};
			if (isTextTarget(line.target))
			{
				line.text = text(item, "parameter1", name);
			}
			else
			{
				line.parameter1 = number(item, "parameter1", name);
				line.parameter2 = number(item, "parameter2", name);
			}
			switch (line.target)
			{
			case T::MediaType:
			case T::ContainerType:
				allow({C::Equal, C::Unequal, C::AllTypes});
				if (line.condition != C::AllTypes &&
					!(line.target == T::MediaType ? isOneOf(g_mediaTypes, line.text)
												  : isOneOf(g_containerTypes, line.text)))
					throw std::invalid_argument(name + ": " + line.text + " is no " +
						(line.target == T::MediaType ? "media type" : "container type"));
				break;
			case T::Name:
			case T::ColorName:
				allow({C::Equal, C::Unequal, C::Contains, C::ContainsNot});
				break;
			case T::Position:
				allow({C::Equal, C::Unequal, C::Bigger, C::BiggerOrEqual, C::Less, C::LessOrEqual, C::InsideRange,
					C::OutsideRange, C::InsideBarRange, C::OutsideBarRange, C::BeforeCursor, C::BeyondCursor,
					C::InsideCycle, C::OutsideCycle, C::InsideTrackLoop, C::ExactlyMatchingCycle,
					C::InsideSelectedMarker});
				break;
			case T::Length:
				allow({C::Equal, C::Unequal, C::Bigger, C::BiggerOrEqual, C::Less, C::LessOrEqual, C::InsideRange,
					C::OutsideRange});
				break;
			case T::Property:
				allow({C::PropertyIsSet, C::PropertyIsNotSet});
				if (!isOneOf(g_properties, line.text))
					throw std::invalid_argument(name + ": " + line.text + " is no property");
				break;
			case T::LastEvent:
				// Every other event counts the elements that reach the line: parameter 1 names the counter, and
				// parameter 2 is x, a whole number of at least 1 (reference manual pp. 1397, 1411, 1415).
				allow({C::EveryOther});
				if (!isOneOf(g_counters, line.text))
					throw std::invalid_argument(name + ": " + line.text + " is no counter");
				line.parameter2 = number(item, "parameter2", name);
				if (line.parameter2 < 1.0 || line.parameter2 != std::floor(line.parameter2))
					throw std::invalid_argument(name + ".parameter2 must be a whole number of at least 1");
				break;
			}
			line.timeBase = static_cast<midi::LogicalTimeBase>(
				indexOf(g_timeBases, text(item, "timeBase", name, "ticks"), "time base"));
			if (line.timeBase != midi::LogicalTimeBase::Ticks && line.target != T::Position && line.target != T::Length)
				throw std::invalid_argument(name + ": the time base is for the position and the length only");
			return line;
		}

		ProjectActionLine actionFromJson(const Json& item, const std::string& name)
		{
			using O = ProjectOperation;
			using T = ProjectActionTarget;
			requireObject(item, name);
			ProjectActionLine action;
			action.target = static_cast<T>(indexOf(g_actionTargets, text(item, "target", name), "target"));
			action.operation = static_cast<O>(indexOf(g_operations, text(item, "operation", name), "operation"));
			const auto in = [&action](O first, O last)
			{ return action.operation >= first && action.operation <= last; };
			bool fits = false;
			switch (action.target)
			{
			case T::Position:
			case T::Length:
				fits = in(O::Add, O::SetFixed) || (action.target == T::Position && action.operation == O::MoveToCursor);
				// Move to Cursor sets the position to the cursor, so it has no parameters of its own.
				if (action.operation != O::MoveToCursor)
				{
					action.parameter1 = number(item, "parameter1", name);
					action.parameter2 = number(item, "parameter2", name);
				}
				break;
			case T::Name:
				fits = in(O::Replace, O::EraseEndCharacter);
				action.text = text(item, "parameter1", name);
				if (action.operation == O::GenerateName)
					action.parameter2 = number(item, "parameter2", name);
				else if (action.operation == O::ReplaceSearchString)
					action.text2 = text(item, "parameter2", name);
				break;
			case T::TrackOperation:
				fits = in(O::Mute, O::Write);
				action.text = text(item, "parameter1", name,
					action.operation == O::TimeDomain || action.operation == O::Folder ? "toggle" : "on");
				if (action.operation == O::TimeDomain)
				{
					if (!isOneOf(g_timeDomains, action.text))
						throw std::invalid_argument(name + ".parameter1 must be musical, linear or toggle");
				}
				else if (action.operation == O::Folder)
				{
					if (!isOneOf(g_foldStates, action.text))
						throw std::invalid_argument(name + ".parameter1 must be open, close or toggle");
				}
				else if (!isOneOf(g_switches, action.text))
				{
					throw std::invalid_argument(name + ".parameter1 must be on, off or toggle");
				}
				break;
			case T::Trim:
				// Trim changes the values of automation points in dB, with five operations: add, subtract and set to
				// a fixed value, and the volume's increment and decrement, whose step in dB parameter 1 is too (p.
				// 1443). The others change no value, so they are refused rather than found and left as they are.
				fits = action.operation == O::Add || action.operation == O::Subtract ||
					action.operation == O::SetFixed || action.operation == O::IncrementVolume ||
					action.operation == O::DecrementVolume;
				if (fits)
					action.parameter1 = number(item, "parameter1", name);
				break;
			case T::Color:
				fits = action.operation == O::SetFixed || in(O::Increment, O::Decrement);
				if (action.operation == O::SetFixed)
				{
					action.text = text(item, "parameter1", name);
					if (action.text.empty())
						throw std::invalid_argument(name + ".parameter1 must name a color");
				}
				break;
			}
			if (!fits)
				throw std::invalid_argument(name + ": " + g_actionTargets[static_cast<size_t>(action.target)] +
					" has no operation " + g_operations[static_cast<size_t>(action.operation)]);
			return action;
		}

		std::vector<ProjectRuleCommand> commandsFromJson(const Json& json, const std::string& name)
		{
			std::vector<ProjectRuleCommand> commands;
			if (json.size() > g_maxRuleCommands)
				throw std::invalid_argument(name + " has at most 4 commands");
			for (size_t i = 0; i < json.size(); ++i)
			{
				const std::string where = name + "[" + std::to_string(i) + "]";
				requireObject(json[i], where);
				ProjectRuleCommand command{
					text(json[i], "command", where), json[i].value("parameters", Json::object())};
				if (command.command.empty())
					throw std::invalid_argument(where + ".command must name a key command");
				commands.push_back(std::move(command));
			}
			return commands;
		}

		Json filterJson(const ProjectFilterLine& line)
		{
			Json p1 = isTextTarget(line.target) ? Json(line.text) : Json(line.parameter1);
			return {{"open", line.open}, {"target", g_targets[static_cast<size_t>(line.target)]},
				{"condition", g_conditions[static_cast<size_t>(line.condition)]}, {"parameter1", std::move(p1)},
				{"parameter2", line.parameter2}, {"close", line.close},
				{"join", g_joins[static_cast<size_t>(line.join)]},
				{"timeBase", g_timeBases[static_cast<size_t>(line.timeBase)]}};
		}

		Json actionJson(const ProjectActionLine& action)
		{
			const bool numbers = action.target == ProjectActionTarget::Position ||
				action.target == ProjectActionTarget::Length || action.target == ProjectActionTarget::Trim;
			Json p2 = action.operation == ProjectOperation::ReplaceSearchString ? Json(action.text2)
																				: Json(action.parameter2);
			return {{"target", g_actionTargets[static_cast<size_t>(action.target)]},
				{"operation", g_operations[static_cast<size_t>(action.operation)]},
				{"parameter1", numbers ? Json(action.parameter1) : Json(action.text)}, {"parameter2", std::move(p2)}};
		}

		Json commandsJson(const std::vector<ProjectRuleCommand>& commands)
		{
			Json json = Json::array();
			for (const ProjectRuleCommand& command : commands)
				json.push_back({{"command", command.command}, {"parameters", command.parameters}});
			return json;
		}

		// Builders for the factory presets.
		ProjectFilterLine where(ProjectTarget target, ProjectCondition condition, std::string text,
			midi::LogicalBool join = midi::LogicalBool::And, int open = 0, int close = 0)
		{
			return {open, target, condition, std::move(text), 0.0, 0.0, close, join};
		}

		ProjectFilterLine is(
			const char* container, midi::LogicalBool join = midi::LogicalBool::And, int open = 0, int close = 0)
		{
			return where(ProjectTarget::ContainerType, ProjectCondition::Equal, container, join, open, close);
		}

		ProjectFilterLine has(const char* property)
		{
			return where(ProjectTarget::Property, ProjectCondition::PropertyIsSet, property);
		}

		ProjectActionLine change(ProjectActionTarget target, ProjectOperation operation, std::string text = {},
			double p1 = 0.0, double p2 = 0.0)
		{
			return {target, operation, std::move(text), {}, p1, p2};
		}

		// What the rules see of a track, part, event or automation point.
		enum class Kind : uint8_t
		{
			Track,
			AudioPart,
			MidiPart,
			AudioEvent,
			Marker,
			AutomationTrack, // a track's automation lane, as the automation tracks of the track list
			AutomationPoint,
		};

		struct Element
		{
			Kind kind = Kind::Track;
			ObjectId id = 0;
			const Track* track = nullptr; // its own, or the one it is on
			std::string mediaType;        // empty for none
			std::string container;
			std::string name;
			std::string color; // its own, else its track's
			bool timed = false;
			double position = 0.0; // logical ticks
			double length = 0.0;
			bool locked = false;
			ObjectId part = 0;  // the part it is, or the audio part it is in, for the track loop
			ObjectId lane = 0;  // the automation lane it is, or that an automation point is in
			double value = 0.0; // an automation point's value, in its target's unit
			std::set<std::string> properties;
		};

		double logicalTicks(const Project& project, const time::Position& position)
		{
			return static_cast<double>(time::toTicks(position, project.tempo, project.sampleRate)) / g_logicalTick;
		}

		std::string mediaTypeOf(TrackType type)
		{
			switch (type)
			{
			case TrackType::Audio:
				return "audio";
			case TrackType::Instrument:
			case TrackType::Midi:
				return "midi";
			case TrackType::Marker:
				return "marker";
			case TrackType::Tempo:
				return "tempo";
			case TrackType::Signature:
				return "signature";
			case TrackType::Arranger:
				return "arranger";
			case TrackType::Transpose:
				return "transpose";
			case TrackType::Chord:
				return "chord";
			case TrackType::Video:
				return "video";
			case TrackType::Group:
				return "group";
			case TrackType::Effect:
				return "effect";
			case TrackType::Vca:
				return "vca";
			case TrackType::Folder:
			case TrackType::Ruler:
			case TrackType::RackInstrument:
				break;
			}
			return {};
		}

		// The name an automation track has in the rules (reference manual p. 1438), as the automation panel lists the
		// lane it shows: its parameter's name, which automationLaneNames has for a track's lanes, such as Volume, Send 1
		// level or a plugin's. A lane that its channel's parameters don't list any more takes its kind and number.
		std::string automationTrackName(const AutomationLane& lane)
		{
			const auto numbered = [&lane](std::string name) { return name + " " + std::to_string(lane.target.number); };
			switch (lane.target.type)
			{
			case AutomationTargetType::Volume:
				return "Volume";
			case AutomationTargetType::Pan:
				return "Pan";
			case AutomationTargetType::PanLeft:
				return "Left";
			case AutomationTargetType::PanRight:
				return "Right";
			case AutomationTargetType::Mute:
				return "Mute";
			case AutomationTargetType::SendLevel:
				return numbered("Send Level");
			case AutomationTargetType::SendOn:
				return numbered("Send On");
			case AutomationTargetType::SendPreFader:
				return numbered("Send Pre-Fader");
			case AutomationTargetType::DirectRoute:
				return numbered("Direct Routing");
			case AutomationTargetType::Controller:
				return numbered("Controller");
			case AutomationTargetType::PitchBend:
				return "Pitch Bend";
			case AutomationTargetType::ChannelPressure:
				return "Channel Pressure";
			case AutomationTargetType::PolyPressure:
				return numbered("Poly Pressure");
			case AutomationTargetType::Instrument:
			case AutomationTargetType::Plugin:
			case AutomationTargetType::Strip:
			case AutomationTargetType::MidiEffect:
				return "Parameter " + std::to_string(lane.target.parameter);
			}
			return {};
		}

		// The automation lanes that are tracks of the project's list, and their points: a bus's lanes are no tracks,
		// so the rules leave them out.
		bool isAutomationTrackOf(const Project& project, const AutomationLane& lane)
		{
			return lane.track != 0 && project.trackById.count(lane.track) != 0;
		}

		// The project's elements: tracks from top to bottom, then audio and MIDI parts, audio events and markers, each
		// by id.
		std::vector<Element> elementsOf(const Project& project, const std::set<ObjectId>& selected)
		{
			std::vector<Element> elements;
			const auto onTrack = [&](Element element, ObjectId track, const std::string& color)
			{
				element.track = &project.trackById.at(track);
				element.color = color.empty() ? element.track->color : color;
				if (selected.count(element.id) != 0)
					element.properties.insert("isSelected");
				if (selected.count(track) != 0)
					element.properties.insert("parentIsSelected");
				elements.push_back(std::move(element));
			};
			const auto has = [](const auto& map, ObjectId track)
			{
				return std::any_of(
					map.begin(), map.end(), [track](const auto& entry) { return entry.second.track == track; });
			};
			const std::vector<ObjectId> hidden = hiddenTracks(project);
			const auto addTrack = [&](const auto& self, ObjectId id) -> void
			{
				const Track& track = project.trackById.at(id);
				Element element;
				element.id = id;
				element.name = track.name;
				element.mediaType = mediaTypeOf(track.type);
				element.container = track.type == TrackType::Folder ? "folder" : "track";
				std::set<std::string>& p = element.properties;
				const auto channel = project.channels.find(track.channel);
				// A folder without a group channel has a mute of its own (#2745).
				if ((channel != project.channels.end() && channel->second.mute) || track.mute)
					p.insert("isMuted");
				bool empty = false;
				switch (track.type)
				{
				case TrackType::Audio:
					empty = !has(project.audioEvents, id) && !has(project.audioParts, id);
					break;
				case TrackType::Instrument:
				case TrackType::Midi:
					empty = !has(project.midiParts, id);
					break;
				case TrackType::Marker:
					empty = !has(project.markers, id);
					break;
				case TrackType::Video:
					empty = !has(project.videoEvents, id);
					break;
				case TrackType::Folder:
					empty = track.children.empty();
					break;
				default:
					break;
				}
				if (empty)
					p.insert("isEmpty");
				if (std::binary_search(hidden.begin(), hidden.end(), id))
					p.insert("isHidden");
				// More than one version: a track's only one is no track version, also when it stores it to keep an ID
				// it shares, as imported tracks do (#1629).
				if (track.versions.size() > 1)
					p.insert("hasTrackVersion");
				if (const auto follow = project.chords.follow.find(id);
					follow != project.chords.follow.end() && follow->second.mode != "off")
					p.insert("followsChordTrack");
				if (!track.enabled)
					p.insert("isDisabled");
				onTrack(std::move(element), id, {});
				if (track.parent != 0 && selected.count(track.parent) != 0)
					elements.back().properties.insert("parentIsSelected");
				else
					elements.back().properties.erase("parentIsSelected"); // a track isn't its own parent
				for (const ObjectId child : track.children)
					self(self, child);
			};
			for (const ObjectId id : project.tracks)
				addTrack(addTrack, id);

			const auto part = [&](Kind kind, const auto& item, bool empty)
			{
				Element element;
				element.kind = kind;
				element.id = item.id;
				element.name = item.name;
				element.mediaType = kind == Kind::AudioPart ? "audio" : "midi";
				element.container = "part";
				element.timed = true;
				element.part = item.id;
				element.position = logicalTicks(project, item.position);
				element.length =
					logicalTicks(project, {item.position.base, item.position.value + item.length}) - element.position;
				element.locked = isLocked(project, item);
				if (item.mute)
					element.properties.insert("isMuted");
				if (empty)
					element.properties.insert("isEmpty");
				onTrack(std::move(element), item.track, item.color);
			};
			for (const auto& [id, item] : project.audioParts)
				part(Kind::AudioPart, item,
					std::none_of(project.audioEvents.begin(), project.audioEvents.end(),
						[id = id](const auto& entry) { return entry.second.part == id; }));
			for (const auto& [id, item] : project.midiParts)
				part(Kind::MidiPart, item,
					item.notes.empty() && item.controllers.empty() && item.hiddenNotes.empty() &&
						item.hiddenControllers.empty());
			for (const auto& [id, event] : project.audioEvents)
			{
				Element element;
				element.kind = Kind::AudioEvent;
				element.id = id;
				// Its own name, or its clip's when it has none, as event.get gives it (#1313).
				element.name = event.name.empty() ? project.clips.at(event.clip).name : event.name;
				element.mediaType = "audio";
				element.container = "event";
				element.timed = true;
				element.part = event.part;
				const EventSpan span = eventSpan(project, event);
				element.position =
					static_cast<double>(project.tempo.toTicks(span.start, project.sampleRate)) / g_logicalTick;
				element.length =
					(static_cast<double>(project.tempo.toTicks(span.end, project.sampleRate)) / g_logicalTick) -
					element.position;
				// A locked audio part keeps its events as they are, as a locked event keeps its part (holdingLocked).
				const auto holder = project.audioParts.find(event.part);
				element.locked =
					isLocked(project, event) || (holder != project.audioParts.end() && holder->second.lock);
				if (event.mute)
					element.properties.insert("isMuted");
				onTrack(std::move(element), event.track, event.color);
				if (event.part != 0 && selected.count(event.part) != 0)
					elements.back().properties.insert("parentIsSelected");
			}
			for (const auto& [id, marker] : project.markers)
			{
				Element element;
				element.kind = Kind::Marker;
				element.id = id;
				element.name = marker.name;
				element.mediaType = "marker";
				element.container = "event";
				element.timed = true;
				element.position = logicalTicks(project, marker.position);
				element.length = logicalTicks(project, marker.end) - element.position;
				onTrack(std::move(element), marker.track, marker.color);
			}
			// A track's automation lanes are automation tracks, and their points automation events (reference manual
			// pp. 1431-1432): a point has where it lies and no length, and its lane's track loops with the track.
			const auto lockedOf = [&project](const AutomationLane& lane) { return trackLocked(project, lane.track); };
			// Their names are their parameters', which the channel's parameters have once for all its lanes.
			const std::map<ObjectId, std::string> laneNames = automationLaneNames(project);
			for (const auto& [id, lane] : project.automation)
			{
				if (!isAutomationTrackOf(project, lane))
					continue;
				Element track;
				track.kind = Kind::AutomationTrack;
				track.id = id;
				track.name = laneNames.count(id) != 0 ? laneNames.at(id) : automationTrackName(lane);
				track.mediaType = "automation";
				track.container = "track";
				track.lane = id;
				track.locked = lockedOf(lane);
				onTrack(std::move(track), lane.track, {});
				for (const auto& [pointId, point] : lane.points)
				{
					Element element;
					element.kind = Kind::AutomationPoint;
					element.id = pointId;
					element.mediaType = "automation";
					element.container = "event";
					element.timed = true;
					element.lane = id;
					element.value = point.value;
					element.locked = lockedOf(lane);
					element.position = logicalTicks(project, point.position);
					onTrack(std::move(element), lane.track, {});
				}
			}
			return elements;
		}

		std::string colorName(const Project& project, const std::string& color)
		{
			for (const ProjectColor& each : project.colors)
				if (each.color == color)
					return each.name;
			return {};
		}

		bool contains(const std::string& text, const std::string& part)
		{
			return text.find(part) != std::string::npos;
		}

		bool test(const Project& project, const ProjectFilterLine& line, const Element& element,
			const midi::LogicalPositionContext& context)
		{
			using C = ProjectCondition;
			const auto compare = [&line](const std::string& value)
			{
				switch (line.condition)
				{
				case C::Equal:
					return value == line.text;
				case C::Unequal:
					return value != line.text;
				case C::Contains:
					return contains(value, line.text);
				case C::ContainsNot:
					return !contains(value, line.text);
				case C::AllTypes:
					return !value.empty();
				default:
					return false;
				}
			};
			// The positions and lengths, in the line's time base, with the conditions that need the transport. An
			// element between the grid's lines keeps its exact position, which rounding it to a tick of 480 to a
			// quarter note would move by up to 25 samples at 120 BPM.
			const midi::LogicalSpan span{element.position, element.length};
			const midi::LogicalCondition condition = logicalCondition(line.condition);
			switch (line.target)
			{
			case ProjectTarget::MediaType:
				return compare(element.mediaType);
			case ProjectTarget::ContainerType:
				return compare(element.container);
			case ProjectTarget::Name:
				return compare(element.name);
			case ProjectTarget::ColorName:
				return compare(colorName(project, element.color));
			case ProjectTarget::Position:
				return element.timed &&
					midi::matchesTime(condition, span, line.parameter1, line.parameter2, line.timeBase, context);
			case ProjectTarget::Length:
				// An automation point has no length, as a track has none.
				return element.timed && element.kind != Kind::AutomationPoint &&
					midi::matchesLength(condition, span, line.parameter1, line.parameter2, line.timeBase, context);
			case ProjectTarget::Property:
				return (element.properties.count(line.text) != 0) == (line.condition == C::PropertyIsSet);
			case ProjectTarget::LastEvent:
				// A last event line is true for every x-th element that reaches it, which find counts.
				return false;
			}
			return false;
		}

		double apply(const ProjectActionLine& action, double value, midi::LogicalRandom& random)
		{
			const double p1 = action.parameter1;
			const auto whole = [](double v) { return static_cast<int>(std::lround(std::clamp(v, -1e9, 1e9))); };
			switch (action.operation)
			{
			case ProjectOperation::Add:
				return value + p1;
			case ProjectOperation::Subtract:
				return value - p1;
			case ProjectOperation::MultiplyBy:
				return value * p1;
			case ProjectOperation::DivideBy:
				return p1 != 0.0 ? value / p1 : value;
			case ProjectOperation::RoundBy:
				return p1 != 0.0 ? std::round(value / p1) * p1 : value;
			case ProjectOperation::SetRandom:
				return random.between(whole(p1), whole(action.parameter2));
			case ProjectOperation::SetRelativeRandom:
				return value + random.between(whole(p1), whole(action.parameter2));
			case ProjectOperation::SetFixed:
				return p1;
			default:
				return value;
			}
		}

		std::string rename(const ProjectActionLine& action, std::string name, int64_t& counter)
		{
			const std::string& t = action.text;
			switch (action.operation)
			{
			case ProjectOperation::Replace:
				return t;
			case ProjectOperation::Append:
				return name + t;
			case ProjectOperation::Prepend:
				return t + name;
			case ProjectOperation::GenerateName:
				return t + std::to_string(counter++);
			case ProjectOperation::ReplaceSearchString:
				if (!t.empty())
					for (size_t at = name.find(t); at != std::string::npos; at = name.find(t, at + action.text2.size()))
						name.replace(at, t.size(), action.text2);
				return name;
			case ProjectOperation::EraseBefore:
				if (const size_t at = name.find(t); !t.empty() && at != std::string::npos)
					name.erase(0, at);
				return name;
			case ProjectOperation::EraseAfter:
				if (const size_t at = name.find(t); !t.empty() && at != std::string::npos)
					name.erase(at + t.size());
				return name;
			case ProjectOperation::EraseFrontCharacter:
				return name.empty() ? name : name.substr(1);
			case ProjectOperation::EraseEndCharacter:
				if (!name.empty())
					name.pop_back();
				return name;
			default:
				return name;
			}
		}

		std::string recolor(const Project& project, const ProjectActionLine& action, const std::string& color)
		{
			if (action.operation == ProjectOperation::SetFixed)
			{
				for (const ProjectColor& each : project.colors)
					if (each.name == action.text)
						return each.color;
				if (!isColor(action.text))
					throw CommandError("no project color " + action.text);
				return action.text;
			}
			const auto& colors = project.colors;
			const auto at = std::find_if(
				colors.begin(), colors.end(), [&color](const ProjectColor& each) { return each.color == color; });
			const auto count = static_cast<int64_t>(colors.size());
			int64_t index = at == colors.end() ? -1 : at - colors.begin();
			if (at == colors.end())
				index = action.operation == ProjectOperation::Increment ? -1 : 0;
			index += action.operation == ProjectOperation::Increment ? 1 : -1;
			return colors[static_cast<size_t>(((index % count) + count) % count)].color;
		}

		struct Found
		{
			std::vector<const Element*> elements;
			// How many automation points a Trim line found that it left as they were, as the result says.
			size_t unchanged = 0;
			Json json() const
			{
				Json tracks = Json::array();
				Json events = Json::array();
				Json markers = Json::array();
				for (const Element* element : elements)
				{
					if (element->kind == Kind::Track || element->kind == Kind::AutomationTrack)
						tracks.push_back(element->id);
					else if (element->kind == Kind::Marker)
						markers.push_back(element->id);
					else
						events.push_back(element->id);
				}
				return {{"tracks", std::move(tracks)}, {"events", std::move(events)}, {"markers", std::move(markers)},
					{"unchanged", unchanged}};
			}
		};

		Found find(const Project& project, const ProjectRules& rules, const std::vector<Element>& elements,
			const midi::LogicalPositionContext& position)
		{
			Found found;
			// A last event line counts the elements that reach it, from 1, each call starting at 0: one counter for
			// each filter line, which the lines before it in its And group let an element through to or stop, as the
			// lines are read from left to right (our reading, docs/features/project-rules.md).
			std::vector<uint64_t> counters(rules.filters.size(), 0);
			const auto reached = [&](const ProjectFilterLine& line)
			{
				const auto index = static_cast<size_t>(&line - rules.filters.data());
				const uint64_t count = ++counters[index];
				const auto every = static_cast<uint64_t>(line.parameter2);
				return line.condition == ProjectCondition::EveryOther && every >= 1 && count % every == 0;
			};
			for (const Element& element : elements)
			{
				// A track loop belongs to the parts of one track, so each element's own.
				midi::LogicalPositionContext context = position;
				midi::setRuleTrackLoop(project, element.part, context);
				if (midi::evaluateLines(rules.filters.data(), rules.filters.size(),
						[&](const ProjectFilterLine& line)
						{
							return line.target == ProjectTarget::LastEvent ? reached(line)
																		   : test(project, line, element, context);
						}))
					found.elements.push_back(&element);
			}
			return found;
		}

		using Commands = std::vector<std::pair<std::string, Json>>;

		bool hasEvents(TrackType type)
		{
			return type == TrackType::Audio || type == TrackType::Instrument || type == TrackType::Midi ||
				type == TrackType::Video;
		}

		// The audio parts that hold a locked event, which the rules neither delete, move nor shorten: a part goes and
		// moves with all its events, locked ones too, and plays only what lies inside it, so the event's lock keeps the
		// part where it is and at least as long. Its other changes apply.
		std::set<ObjectId> holdingLocked(const Project& project)
		{
			std::set<ObjectId> parts;
			for (const auto& [id, event] : project.audioEvents)
				if (event.lock && event.part != 0)
					parts.insert(event.part);
			return parts;
		}

		// The commands that delete what was found: events and markers on tracks that stay, then the tracks that no
		// folder found takes with it.
		Commands deleting(const Project& project, const Found& found)
		{
			const std::set<ObjectId> held = holdingLocked(project);
			std::set<ObjectId> tracks;
			std::set<ObjectId> parts;
			for (const Element* element : found.elements)
				if (element->kind == Kind::Track)
					tracks.insert(element->id);
				else if (element->kind == Kind::AudioPart && !element->locked && held.count(element->id) == 0)
					parts.insert(element->id);
			const auto removed = [&](ObjectId track)
			{
				for (ObjectId at = track; at != 0; at = project.trackById.at(at).parent)
					if (tracks.count(at) != 0)
						return true;
				return false;
			};
			// An automation track goes with automationLane.remove, and its points with it; the points of a lane that
			// stays go one command each, by lane, before the lanes. A locked track's automation track and points stay,
			// as a locked part and its events do, and so do those of a track that goes with its folder: the lock and
			// the folder's removal are checked for the points too.
			std::map<ObjectId, Json> points;
			std::set<ObjectId> lanes;
			for (const Element* element : found.elements)
				if (element->kind == Kind::AutomationTrack)
				{
					if (!element->locked && !removed(element->track->id))
						lanes.insert(element->id);
				}
				else if (element->kind == Kind::AutomationPoint && element->lane != 0 && !element->locked &&
					!removed(element->track->id) && lanes.count(element->lane) == 0)
					points[element->lane].push_back(element->id);
			Json events = Json::array();
			Json markers = Json::array();
			for (const Element* element : found.elements)
			{
				if (element->kind == Kind::Track || element->kind == Kind::AutomationTrack ||
					element->kind == Kind::AutomationPoint || element->locked || removed(element->track->id))
					continue;
				if (element->kind == Kind::Marker)
					markers.push_back(element->id);
				else if (element->kind == Kind::MidiPart ||
					(element->kind == Kind::AudioPart && parts.count(element->id) != 0) ||
					(element->kind == Kind::AudioEvent && parts.count(project.audioEvents.at(element->id).part) == 0))
					events.push_back(element->id);
			}
			Commands commands;
			if (!events.empty())
				commands.emplace_back("event.remove", Json{{"events", std::move(events)}});
			if (!markers.empty())
				commands.emplace_back("marker.remove", Json{{"markers", std::move(markers)}});
			for (const auto& [lane, ids] : points)
			{
				// A lane that goes takes its points with it, and one that was found away from its points keeps none
				// of them.
				if (lanes.count(lane) != 0)
					continue;
				commands.emplace_back("automationPoint.remove", Json{{"lane", lane}, {"points", ids}});
			}
			for (const ObjectId lane : lanes)
				commands.emplace_back("automationLane.remove", Json{{"lane", lane}});
			std::vector<ObjectId> top;
			for (const ObjectId track : tracks)
				if (project.trackById.at(track).parent == 0 || !removed(project.trackById.at(track).parent))
					top.push_back(track);
			// The active marker track goes last, as in track.removeEmpty, so that track.remove activates a marker track
			// that stays rather than one that goes next. Moving it to the end of the top tracks is enough: marker
			// tracks can't be inside a folder, so no folder that goes takes the active marker track along before the
			// other marker tracks.
			const auto active = std::find(top.begin(), top.end(), project.activeMarkerTrack);
			if (active != top.end())
				std::rotate(active, std::next(active), top.end());
			for (const ObjectId track : top)
				commands.emplace_back("track.remove", Json{{"track", track}});
			return commands;
		}

		bool switched(const std::string& how, bool now)
		{
			return how == "toggle" ? !now : how == "on";
		}

		// Where an automation point goes, in the time base of the track it is on: automationPoint.set takes positions
		// in that base, and the rules keep them in ticks of 480 to a quarter note.
		int64_t automationPointPosition(const Project& project, const Track& track, double logical)
		{
			const time::Position ticks{time::TimeBase::Musical, std::llround(logical * g_logicalTick)};
			return time::rebase(ticks, track.timeBase, project.tempo, project.sampleRate).value;
		}

		// Whether a lane's points are volumes in dB, which Trim changes: those of a volume and a send level lane
		// (reference manual pp. 1441-1443).
		bool isVolumeAutomation(const Project& project, ObjectId lane)
		{
			const auto found = project.automation.find(lane);
			if (found == project.automation.end())
				return false;
			return found->second.target.type == AutomationTargetType::Volume ||
				found->second.target.type == AutomationTargetType::SendLevel;
		}

		// What a Trim line makes of a point's value, in dB (reference manual p. 1443): the step that Increment and
		// Decrement Volume in dB take from parameter 1, as Add, Subtract and Set to Fixed Value do.
		double trimmed(const ProjectActionLine& action, double value)
		{
			switch (action.operation)
			{
			case ProjectOperation::Add:
			case ProjectOperation::IncrementVolume:
				return value + action.parameter1;
			case ProjectOperation::Subtract:
			case ProjectOperation::DecrementVolume:
				return value - action.parameter1;
			case ProjectOperation::SetFixed:
				return action.parameter1;
			default:
				return value;
			}
		}

		// The commands that change what was found by the actions. transport is where the cursor is, for Move to Cursor.
		Commands transforming(const Project& project, const ProjectRules& rules, Found& found, uint64_t seed,
			const midi::LogicalPositionContext& transport)
		{
			using O = ProjectOperation;
			using T = ProjectActionTarget;
			midi::LogicalRandom random{seed};
			std::vector<int64_t> counters;
			counters.reserve(rules.actions.size());
			for (const ProjectActionLine& action : rules.actions)
				counters.push_back(std::llround(action.parameter2));
			// An audio event in a part that moves too goes with it (place in eventedits.cpp) and keeps its place in it.
			const std::set<ObjectId> held = holdingLocked(project);
			std::set<ObjectId> parts;
			for (const Element* element : found.elements)
				if (element->kind == Kind::AudioPart && !element->locked && held.count(element->id) == 0)
					parts.insert(element->id);
			// Each action's result stops at the longest project, so that values stay finite and fit the ticks they
			// become. They may go below the project's start between two actions.
			const double longest = static_cast<double>(longestProjectTicks(project)) / g_logicalTick;
			const auto bounded = [longest](double value) { return std::clamp(value, -longest, longest); };
			// Where Move to Cursor moves an element to (reference manual p. 1443): the transport's cursor, in ticks of
			// 480 to a quarter note, as the rules see positions. A context without the project's maps has it at the
			// project's start.
			const double cursor = transport.tempo != nullptr
				? static_cast<double>(project.tempo.toTicks(std::llround(transport.cursor), project.sampleRate)) /
					g_logicalTick
				: 0.0;
			// Hide Track changes the project window's hidden tracks, which one command sets for all of them, after the
			// other changes: the tracks found, and how the actions leave each of them.
			std::map<ObjectId, bool> hidden;
			// Folder does the same with the track list's folded folders (trackLayout.set), and Read with the reading
			// of each automation lane of the tracks found (automationLane.set, one command per lane). Write is each
			// track's Write Automation (track.set), which turning on also turns its lanes' reading on.
			std::map<ObjectId, bool> folds;
			std::map<ObjectId, bool> reads;
			std::map<ObjectId, bool> writes;
			// The points that automationPoint.set changes, by lane: the curve a lane plays, not its trim curve.
			std::map<ObjectId, Json> points;
			// How many automation points Trim found and left as they were.
			size_t unchanged = 0;
			// The time base a marker track has once its track.set ran: tracks come first, and marker.set takes
			// positions in it.
			std::map<ObjectId, time::TimeBase> timeBases;
			Commands commands;
			for (const Element* element : found.elements)
			{
				double position = element->position;
				double length = element->length;
				double value = element->value;
				// Whether a Trim line found the point, and whether it changed it.
				bool trimmedFound = false;
				bool trimmedChanged = false;
				std::string name = element->name;
				// Locked parts and events stay as they are.
				const bool nameable = !element->locked;
				std::string color = element->color;
				Json channel = Json::object();
				Json track = Json::object();
				const bool isTrack = element->kind == Kind::Track;
				const Channel* own = nullptr;
				if (isTrack)
					if (const auto at = project.channels.find(element->track->channel); at != project.channels.end())
						own = &at->second;
				for (size_t i = 0; i < rules.actions.size(); ++i)
				{
					const ProjectActionLine& action = rules.actions[i];
					switch (action.target)
					{
					case T::Position:
						position = action.operation == O::MoveToCursor ? bounded(cursor)
																	   : bounded(apply(action, position, random));
						break;
					case T::Length:
						length = bounded(apply(action, length, random));
						break;
					case T::Name:
						if (nameable)
							name = rename(action, name, counters[i]);
						break;
					case T::Color:
						color = recolor(project, action, color);
						break;
					case T::Trim:
						// Trim changes the values of automation points in dB, and only those of volume and send level
						// lanes: the other lanes' points are found but stay as they are, as the result says, and a
						// point at silence (-infinity) stays too (reference manual pp. 1441-1443). A locked point stays
						// as it is too, and counts as unchanged with the others.
						if (element->kind != Kind::AutomationPoint)
							break;
						trimmedFound = true;
						if (!element->locked && isVolumeAutomation(project, element->lane) &&
							value != g_minChannelVolume)
						{
							value = std::clamp(trimmed(action, value), g_minChannelVolume, project.maxVolume);
							trimmedChanged = true;
						}
						break;
					case T::TrackOperation:
						if (!isTrack)
							break;
						if (action.operation == O::HideTrack)
						{
							// The track's visibility as the actions before left it, else as the project has it.
							const auto before = hidden.find(element->id);
							const bool now =
								before != hidden.end() ? before->second : element->properties.count("isHidden") != 0;
							hidden[element->id] = switched(action.text, now);
							break;
						}
						if (action.operation == O::TimeDomain)
						{
							if (!hasEvents(element->track->type) && element->track->type != TrackType::Marker)
								break;
							const bool linear = track.contains("timeBase")
								? track.at("timeBase") == "linear"
								: element->track->timeBase == time::TimeBase::Linear;
							const bool toLinear = action.text == "toggle" ? !linear : action.text == "linear";
							track["timeBase"] = toLinear ? "linear" : "musical";
							break;
						}
						if (action.operation == O::Folder)
						{
							// Only a folder track folds, as trackLayout.set wants them.
							if (element->track->type != TrackType::Folder)
								break;
							const auto before = folds.find(element->id);
							const bool closed = before != folds.end()
								? before->second
								: std::binary_search(project.trackLayout.folded.begin(),
									  project.trackLayout.folded.end(), element->id);
							folds[element->id] = action.text == "toggle" ? !closed : action.text == "close";
							break;
						}
						if (action.operation == O::Read)
						{
							// Every lane of the track reads, or none does, as its Read button switches it: nothing
							// for a track without lanes (reference manual p. 1443, track-list.md). The lanes start
							// from what the lines before this one left them, which a Write on turns on.
							bool any = false;
							bool all = true;
							for (const auto& [id, lane] : project.automation)
								if (lane.track == element->id)
								{
									any = true;
									const auto before = reads.find(id);
									all = all && (before != reads.end() ? before->second : lane.read);
								}
							if (!any)
								break;
							const bool to = switched(action.text, all);
							for (const auto& [id, lane] : project.automation)
								if (lane.track == element->id)
									reads[id] = to;
							break;
						}
						if (action.operation == O::Write)
						{
							// Write Automation (track.set): a track with a channel writes, and one without has none.
							if (element->track->channel == 0)
								break;
							const bool now = track.contains("writeAutomation") ? track.at("writeAutomation").get<bool>()
																			   : element->track->writeAutomation;
							const bool to = switched(action.text, now);
							track["writeAutomation"] = to;
							writes[element->id] = to;
							// Turning writing on turns the reading of the track's lanes on with it, so that a Read
							// line after it starts from that; Write off leaves them as they are.
							if (to)
								for (const auto& [id, lane] : project.automation)
									if (lane.track == element->id)
										reads[id] = true;
							break;
						}
						if (own == nullptr && element->track->type == TrackType::Folder &&
							(action.operation == O::Mute || action.operation == O::Solo))
						{
							// A folder without a group channel mutes and solos with its own buttons (track.set, #2745).
							const bool muting = action.operation == O::Mute;
							const char* key = muting ? "mute" : "solo";
							bool now = muting ? element->track->mute : element->track->solo;
							if (track.contains(key))
								now = track.at(key).get<bool>();
							track[key] = switched(action.text, now);
							break;
						}
						if (own == nullptr ||
							((action.operation == O::Record || action.operation == O::Monitor) &&
								!hasEvents(element->track->type)))
							break;
						{
							// The channel's button and its key in channel.set.
							const std::array<std::pair<const char*, bool>, 4> buttons{{{"mute", own->mute},
								{"solo", own->solo}, {"recordEnable", own->armed()}, {"monitor", own->monitor}}};
							const auto& [key, current] =
								buttons[static_cast<size_t>(action.operation) - static_cast<size_t>(O::Mute)];
							const bool now = channel.contains(key) ? channel.at(key).get<bool>() : current;
							channel[key] = switched(action.text, now);
						}
						break;
					}
				}
				const bool renamed = name != element->name;
				const bool recolored = color != element->color;
				switch (element->kind)
				{
				case Kind::Track:
					if (renamed)
						track["name"] = name;
					if (recolored)
						track["color"] = color;
					if (track.contains("timeBase"))
						timeBases[element->id] =
							track.at("timeBase") == "linear" ? time::TimeBase::Linear : time::TimeBase::Musical;
					if (!track.empty())
					{
						track["track"] = element->id;
						commands.emplace_back("track.set", std::move(track));
					}
					if (!channel.empty())
					{
						channel["channel"] = element->track->channel;
						commands.emplace_back("channel.set", std::move(channel));
					}
					break;
				case Kind::AudioPart:
				case Kind::MidiPart:
				case Kind::AudioEvent:
				{
					const Json events = Json::array({element->id});
					if (element->locked)
						break;
					Json set = Json::object();
					if (renamed)
						set["name"] = name;
					if (recolored)
						set["color"] = color;
					if (!set.empty())
					{
						set["events"] = events;
						commands.emplace_back("event.set", std::move(set));
					}
					const auto ticks = [](double logical)
					{ return std::llround(std::max(logical, 0.0) * g_logicalTick); };
					const bool withPart =
						element->kind == Kind::AudioEvent && parts.count(project.audioEvents.at(element->id).part) != 0;
					const bool stays = element->kind == Kind::AudioPart && held.count(element->id) != 0;
					if (const int64_t delta = ticks(position) - ticks(element->position);
						delta != 0 && !withPart && !stays)
						commands.emplace_back("event.move", Json{{"events", events}, {"ticks", delta}});
					if (stays)
						length = std::max(length, element->length);
					if (const int64_t delta = ticks(std::max(length, 1.0)) - ticks(element->length); delta != 0)
						commands.emplace_back(
							"event.resize", Json{{"events", events}, {"edge", "end"}, {"ticks", delta}});
					break;
				}
				case Kind::AutomationTrack:
					// An automation track's name, color and position are as they are: the track operations and the
					// actions of the other kinds change tracks, parts and events, and Write Automation the tracks'
					// channels, as before.
					break;
				case Kind::AutomationPoint:
				{
					if (trimmedFound && !trimmedChanged)
						++unchanged;
					if (element->locked)
						break;
					Json point = Json::object();
					point["id"] = element->id;
					if (value != element->value)
						point["value"] = value;
					// A point that moves before the project's start stays at it.
					const double moved = std::max(position, 0.0);
					if (moved != element->position)
						point["position"] = automationPointPosition(project, *element->track, moved);
					if (point.size() > 1)
						points[element->lane].push_back(std::move(point));
					break;
				}
				case Kind::Marker:
				{
					const Marker& marker = project.markers.at(element->id);
					Json set = Json::object();
					if (renamed)
						set["name"] = name;
					if (recolored)
						set["color"] = color;
					const auto newBase = timeBases.find(marker.track);
					const time::TimeBase base = newBase != timeBases.end() ? newBase->second : marker.position.base;
					const auto at = [&](double logical)
					{
						const time::Position ticks{
							time::TimeBase::Musical, std::llround(std::max(logical, 0.0) * g_logicalTick)};
						return time::rebase(ticks, base, project.tempo, project.sampleRate).value;
					};
					if (position != element->position || length != element->length)
					{
						// Stopped at the project's start, a cycle marker keeps its length, as a part does.
						// Positions and ends stop at the longest project, as marker.set wants them (#686).
						position = std::max(position, 0.0);
						const int64_t last = longestPosition(project, base);
						set["position"] = std::min(at(position), last);
						if (marker.type == MarkerType::Cycle)
						{
							// At least one sample long, as marker.set wants it, also on a musical track.
							Marker moved = marker;
							moved.position = {base, std::min(at(position), last)};
							moved.end = {base, std::min(at(position + std::max(length, 0.0)), last)};
							keepMinimumLength(project, moved);
							if (moved.end.value > last)
							{
								// At the longest project's end, the marker ends there and starts a sample before it.
								moved.end.value = last;
								const time::Samples end = time::toSamples(moved.end, project.tempo, project.sampleRate);
								moved.position = time::rebase(
									{time::TimeBase::Linear, end - 1}, base, project.tempo, project.sampleRate);
								while (!hasMinimumLength(project, moved))
									--moved.position.value;
								set["position"] = moved.position.value;
							}
							set["end"] = moved.end.value;
						}
					}
					if (!set.empty())
					{
						set["marker"] = element->id;
						commands.emplace_back("marker.set", std::move(set));
					}
					break;
				}
				}
			}
			if (!hidden.empty())
			{
				// Hide Track sets the whole list at once (trackVisibility.set): the tracks hidden before, without those
				// the actions found again, and those the actions hide. Tracks that are gone stay out, as it refuses
				// them.
				std::vector<ObjectId> all;
				for (const ObjectId id : project.trackVisibility.hidden)
					if (project.trackById.count(id) != 0 && hidden.count(id) == 0)
						all.push_back(id);
				for (const auto& [id, hide] : hidden)
					if (hide)
						all.push_back(id);
				commands.emplace_back("trackVisibility.set", Json{{"hidden", all}});
			}
			if (!folds.empty())
			{
				// Folder sets the whole list of folded folders at once (trackLayout.set): those folded before,
				// without those the actions open, and those they close.
				std::vector<ObjectId> all;
				for (const ObjectId id : project.trackLayout.folded)
				{
					const auto folder = folds.find(id);
					if (project.trackById.count(id) != 0 && (folder == folds.end() || folder->second))
						all.push_back(id);
				}
				for (const auto& [id, closed] : folds)
					if (closed && std::find(all.begin(), all.end(), id) == all.end())
						all.push_back(id);
				std::sort(all.begin(), all.end());
				if (all != project.trackLayout.folded)
					commands.emplace_back("trackLayout.set", Json{{"folded", all}});
			}
			for (const auto& [lane, changes] : points)
				commands.emplace_back("automationPoint.set", Json{{"lane", lane}, {"points", changes}});
			for (const auto& [id, read] : reads)
			{
				// Read switches each of the track's lanes (automationLane.set), as its Read button does. Write turns
				// the reading on before it (track.set): a rule that writes and reads compares with what its own
				// commands leave, so Read off is sent for a lane that didn't read before.
				const auto lane = project.automation.find(id);
				if (lane == project.automation.end())
					continue;
				const auto write = writes.find(lane->second.track);
				const bool before = lane->second.read || (write != writes.end() && write->second);
				if (before != read)
					commands.emplace_back("automationLane.set", Json{{"lane", id}, {"read", read}});
			}
			found.unchanged = unchanged;
			return commands;
		}

		using PresetLibrary = RulePresets<ProjectRulePreset>;

		ProjectRules rulesOf(const PresetLibrary& presets, const Json& parameters)
		{
			if (parameters.contains("rules") == parameters.contains("preset"))
				throw CommandError("give either rules or preset");
			if (parameters.contains("preset"))
				return presets.rulesOf(parameters.at("preset").get<std::string>());
			try
			{
				return projectRulesFromJson(parameters.at("rules"));
			}
			catch (const std::invalid_argument& error)
			{
				throw CommandError(error.what());
			}
		}

		std::set<ObjectId> selectedOf(const Json& parameters)
		{
			const auto ids = parameters.value("selected", std::vector<ObjectId>{});
			return {ids.begin(), ids.end()};
		}

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}
	}

	bool operator==(const ProjectRules& a, const ProjectRules& b)
	{
		return toJson(a) == toJson(b);
	}

	Json toJson(const ProjectRules& rules)
	{
		Json filters = Json::array();
		for (const ProjectFilterLine& line : rules.filters)
			filters.push_back(filterJson(line));
		Json actions = Json::array();
		for (const ProjectActionLine& action : rules.actions)
			actions.push_back(actionJson(action));
		return {{"filters", std::move(filters)}, {"function", g_functions[static_cast<size_t>(rules.function)]},
			{"actions", std::move(actions)}, {"pre", commandsJson(rules.pre)}, {"post", commandsJson(rules.post)}};
	}

	ProjectRules projectRulesFromJson(const Json& json)
	{
		requireObject(json, "rules");
		const std::string problem = validate(json, projectRulesSchema(), "rules");
		if (!problem.empty())
			throw std::invalid_argument(problem);
		ProjectRules rules;
		const Json filters = json.value("filters", Json::array());
		int depth = 0;
		for (size_t i = 0; i < filters.size(); ++i)
		{
			const ProjectFilterLine line = filterFromJson(filters[i], "rules.filters[" + std::to_string(i) + "]");
			depth += line.open;
			if (depth > midi::g_maxLogicalBrackets)
				throw std::invalid_argument("rules.filters: brackets nest at most 3 deep");
			depth -= line.close;
			if (depth < 0)
				throw std::invalid_argument("rules.filters: a bracket closes that wasn't opened");
			rules.filters.push_back(line);
		}
		if (depth != 0)
			throw std::invalid_argument("rules.filters: a bracket is opened and not closed");
		rules.function = static_cast<ProjectFunction>(
			indexOf(g_functions, json.value("function", std::string("transform")), "function"));
		const Json actions = json.value("actions", Json::array());
		for (size_t i = 0; i < actions.size(); ++i)
			rules.actions.push_back(actionFromJson(actions[i], "rules.actions[" + std::to_string(i) + "]"));
		rules.pre = commandsFromJson(json.value("pre", Json::array()), "rules.pre");
		rules.post = commandsFromJson(json.value("post", Json::array()), "rules.post");
		return rules;
	}

	Json projectRulesSchema()
	{
		const Json number = {{"type", "number"}};
		const Json value = {{"type", {"number", "string"}}};
		const Json bracket = {{"type", "integer"}, {"minimum", 0}, {"maximum", 3}};
		const auto choice = [](std::vector<std::string> values) { return Json{{"type", "string"}, {"enum", values}}; };
		const Json filter = {{"type", "object"}, {"additionalProperties", false}, {"required", {"target", "condition"}},
			{"properties",
				{{"open", bracket}, {"target", choice(names(g_targets))}, {"condition", choice(names(g_conditions))},
					{"parameter1", value}, {"parameter2", number}, {"close", bracket}, {"join", choice(names(g_joins))},
					{"timeBase", choice(names(g_timeBases))}}}};
		const Json action = {{"type", "object"}, {"additionalProperties", false}, {"required", {"target", "operation"}},
			{"properties",
				{{"target", choice(names(g_actionTargets))}, {"operation", choice(names(g_operations))},
					{"parameter1", value}, {"parameter2", value}}}};
		const Json command = {{"type", "object"}, {"additionalProperties", false}, {"required", {"command"}},
			{"properties", {{"command", {{"type", "string"}}}, {"parameters", {{"type", "object"}}}}}};
		const Json commands = {{"type", "array"}, {"items", command}, {"maxItems", g_maxRuleCommands}};
		return {{"type", "object"}, {"additionalProperties", false},
			{"properties",
				{{"filters", {{"type", "array"}, {"items", filter}}}, {"function", choice(names(g_functions))},
					{"actions", {{"type", "array"}, {"items", action}}}, {"pre", commands}, {"post", commands}}}};
	}

	const std::vector<ProjectRulePreset>& factoryProjectRulePresets()
	{
		using A = ProjectActionTarget;
		using C = ProjectCondition;
		using F = ProjectFunction;
		using O = ProjectOperation;
		using T = ProjectTarget;
		constexpr auto either = midi::LogicalBool::Or;
		const auto mediaIs = [](const char* type) { return where(T::MediaType, C::Equal, type); };
		static const std::vector<ProjectRulePreset> presets = {
			{"Init", {}},
			{"Delete/Empty parts", {{is("part"), has("isEmpty")}, F::Delete, {}, {}, {}}},
			{"Delete/Muted parts and events",
				{{is("part", either, 1), is("event", midi::LogicalBool::And, 0, 1), has("isMuted")}, F::Delete, {}, {},
					{}}},
			{"Delete/Empty tracks",
				{{is("track", either, 1), is("folder", midi::LogicalBool::And, 0, 1), has("isEmpty")}, F::Delete, {},
					{}, {}}},
			{"Select/MIDI parts", {{mediaIs("midi"), is("part")}, F::Select, {}, {}, {}}},
			{"Select/Audio events", {{mediaIs("audio"), is("event")}, F::Select, {}, {}, {}}},
			{"Select/Muted parts and events",
				{{is("part", either, 1), is("event", midi::LogicalBool::And, 0, 1), has("isMuted")}, F::Select, {}, {},
					{}}},
			{"Select/Tracks named Vocals",
				{{is("track"), where(T::Name, C::Contains, "Vocals")}, F::Select, {}, {}, {}}},
			{"Select/Parts of the selected tracks", {{is("part"), has("parentIsSelected")}, F::Select, {}, {}, {}}},
			{"Deselect/All", {{}, F::Deselect, {}, {}, {}}},
			{"Transform/Unmute all tracks",
				{{is("track")}, F::Transform, {change(A::TrackOperation, O::Mute, "off")}, {}, {}}},
			{"Transform/Mute the selected tracks",
				{{is("track"), has("isSelected")}, F::Transform, {change(A::TrackOperation, O::Mute, "on")}, {}, {}}},
			{"Transform/Number the selected tracks",
				{{is("track"), has("isSelected")}, F::Transform, {change(A::Name, O::GenerateName, "Track ", 0, 1)}, {},
					{}}},
			{"Transform/Selected parts a quarter note later",
				{{is("part"), has("isSelected")}, F::Transform, {change(A::Position, O::Add, {}, 480)}, {}, {}}},
			{"Transform/Selected parts to quarter notes",
				{{is("part"), has("isSelected")}, F::Transform, {change(A::Position, O::RoundBy, {}, 480)}, {}, {}}},
			{"Transform/Next color for the selected tracks",
				{{is("track"), has("isSelected")}, F::Transform, {change(A::Color, O::Increment)}, {}, {}}},
			{"Transform/Volume automation of the selected tracks 3 dB down",
				{{mediaIs("automation"), is("event"), has("parentIsSelected")}, F::Transform,
					{change(A::Trim, O::DecrementVolume, {}, 3.0)}, {}, {}}},
		};
		return presets;
	}

	const settings::Format& projectRulePresetsFormat()
	{
		static const settings::Format format{"project-rule-presets", 1,
			{{std::string(g_presetsKey), "The user's project rule presets.", Json{{"type", "array"}}, Json::array()}},
			{}};
		return format;
	}

	void registerProjectRuleCommands(ProjectModel& model, Engine& engine)
	{
		const auto presets = std::make_shared<PresetLibrary>(
			RulePresetKind<ProjectRulePreset>{std::string(g_presetsKey), &projectRulePresetsFormat(),
				"project rule preset", "projectRules.presetsChanged", &factoryProjectRulePresets(),
				[](const ProjectRules& rules) { return toJson(rules); }, projectRulesFromJson, "rules"},
			engine.settingsDirectory());
		const Json ids = {{"type", "array"}, {"items", {{"type", "integer"}}}};
		const Json stringSchema = {{"type", "string"}};
		const Json rulesSchema = projectRulesSchema();
		const std::string rulesText =
			" rules: filters, each {open, target, condition, parameter1, parameter2, close, join}: target mediaType "
			"(parameter1 audio, midi, automation, marker, tempo, signature, arranger, transpose, chord, group, "
			"effect or vca; condition equal, unequal or allTypes), containerType (folder, track, part or event, the "
			"same conditions), "
			"name or colorName (a color name of the project's colors; condition equal, unequal, contains or "
			"containsNot), position (condition equal, unequal, bigger, biggerOrEqual, less, lessOrEqual, "
			"insideRange or outsideRange with parameter2, or the conditions that need the transport: "
			"insideBarRange and outsideBarRange, parameter1 and parameter2 both included as offsets into the "
			"element's bar, beforeCursor, beyondCursor, insideCycle, outsideCycle, insideTrackLoop (of the part's "
			"track), exactlyMatchingCycle (the element starts and ends where the cycle does) or insideSelectedMarker "
			"(inside the cycle marker that marker names)), length (the same "
			"without those that need the transport; tracks have neither), property (isMuted, isSelected, isEmpty, "
			"isHidden, hasTrackVersion (more than one "
			"version), followsChordTrack, isDisabled or parentIsSelected; condition propertyIsSet or "
			"propertyIsNotSet) or lastEvent (everyOther, parameter1 eventCounter and parameter2 x, which is true for "
			"every x-th of the elements that reach the line, counted from 1 with each call over the elements in the "
			"order they are found: the lines before it in its And group let an element through or stop it, and the "
			"lines are read from left to right). Open and close brackets 0 to 3, which must match and nest at most 3 "
			"deep; join and or "
			"or to the next line, and binding more tightly than or. Positions and lengths of elements are in ticks "
			"of 480 to a quarter note from the project's start; a line whose target is one of them has a timeBase, "
			"ticks (the default) or seconds, samples and frames, that its parameter1 and parameter2 are in, and a "
			"length there is the element's end less its start, so a tempo change in between counts. "
			"function delete, transform, select or deselect. "
			"actions, each {target, operation, parameter1, parameter2} in order: position or length (add, subtract, "
			"multiplyBy, divideBy, roundBy, setRandom, setRelativeRandom or setFixed; moveToCursor, position only, "
			"which sets it to the transport's cursor), name (replace, append, prepend "
			"with parameter1; generateName: parameter1 and a number from parameter2, one up for each element renamed; "
			"replaceSearchString: parameter1 by parameter2; eraseBefore and eraseAfter parameter1; "
			"eraseFrontCharacter, eraseEndCharacter), trackOperation (mute, solo, record, monitor or hideTrack, with "
			"parameter1 on, off or toggle; timeDomain musical, linear or toggle; folder, parameter1 open, close or "
			"toggle; read and write, parameter1 on, off or toggle), color (setFixed: a project color's "
			"name or "
			"#rrggbb; increment, decrement: the next or previous project color) or trim (automation points only: "
			"add, subtract, setFixed, or incrementVolume and decrementVolume, which are the same with parameter1 as "
			"the step in dB; the points of volume and send level lanes change, the others stay, and the result's "
			"unchanged says how many of them there are). pre and post: up to 4 key commands "
			"each, {command, parameters}, that the UI runs before and after; the engine keeps them with the rules. "
			"Tracks are found from top to bottom, then parts, audio events and markers, then each track's automation "
			"tracks and their points (media type automation: the automation track as container track, its name its "
			"parameter's, such as Volume, and a point as container event, without a length). preset names a preset "
			"instead of rules. selected: the ids of the selected tracks, parts, events and markers, for isSelected "
			"and parentIsSelected. marker names the cycle marker that insideSelectedMarker tests, if any.";
		const Json properties = {{"rules", rulesSchema}, {"preset", stringSchema}, {"selected", ids},
			{"seed", {{"type", "integer"}}}, {"marker", {{"type", "integer"}}}};
		const Json foundSchema = {{"type", "object"},
			{"properties", {{"tracks", ids}, {"events", ids}, {"markers", ids}, {"unchanged", {{"type", "integer"}}}}},
			{"required", {"tracks", "events", "markers", "unchanged"}}};

		model.addEdit(engine,
			{"project.applyRules", 1,
				"Applies project rules to the project's tracks, audio and MIDI parts, audio events and markers, and "
				"to its automation tracks and points, in one undo step: delete removes what the filters find (a "
				"found folder takes its tracks with it, and an automation track its points), transform "
				"changes it by the actions through the commands that make such changes (event.move, event.resize, "
				"event.set, track.set, channel.set, marker.set, automationLane.set, automationPoint.set); hiding "
				"tracks is the project "
				"window's setting (trackVisibility.set), whose own undo is Undo Visibility Change "
				"(trackVisibility.undoVisibility, reference manual p. 456), so the undo of the edit leaves the hidden "
				"tracks as they are, and folding folders the track list's setting (trackLayout.set), which undo leaves "
				"as it is too. Locked parts "
				"and events stay as they are on tracks "
				"that stay, and so do the events in a locked audio part; an audio part that holds a locked event "
				"neither goes, moves nor gets shorter, while its other changes apply and the unlocked events found "
				"in it go or move alone. Renamed audio events get a name of their own, track operations change "
				"tracks only. Positions and lengths stop at the longest project. seed makes the random operations "
				"repeatable; without it each call gives new random values." +
					rulesText + " Use project.findByRules for select and deselect. Returns what the filters found.",
				objectSchema(properties), foundSchema, false},
			"Project Rule Editor",
			[&model, presets](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const ProjectRules rules = rulesOf(*presets, parameters);
				if (rules.function == ProjectFunction::Select || rules.function == ProjectFunction::Deselect)
					throw CommandError("project.findByRules selects and deselects");
				const std::vector<Element> elements = elementsOf(project, selectedOf(parameters));
				const midi::LogicalPositionContext position = midi::rulePositionContext(
					project, context.call("transport.get"), parameters.value("marker", ObjectId{0}));
				Found found = find(project, rules, elements, position);
				const Commands commands = rules.function == ProjectFunction::Delete
					? deleting(project, found)
					: transforming(project, rules, found,
						  parameters.contains("seed") ? parameters.at("seed").get<uint64_t>() : midi::nextLogicalSeed(),
						  position);
				const Json result = found.json();
				for (const auto& [command, commandParameters] : commands)
					model.runEdit(command, project, commandParameters, context);
				return result;
			});
		model.addEdit(engine,
			{"project.findByRules", 1,
				"Finds the tracks, audio and MIDI parts, audio events and markers that project rules' filters find, "
				"as select does, and changes nothing; the UI selects them, or for deselect deselects everything." +
					rulesText + " Returns what the filters found, by id.",
				objectSchema(properties), foundSchema, true},
			"",
			[presets](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const ProjectRules rules = rulesOf(*presets, parameters);
				const std::vector<Element> elements = elementsOf(project, selectedOf(parameters));
				const midi::LogicalPositionContext position = midi::rulePositionContext(
					project, context.call("transport.get"), parameters.value("marker", ObjectId{0}));
				return find(project, rules, elements, position).json();
			});

		engine.registerCommand(
			{"projectRules.presets", 1,
				"The project rule presets: the factory presets, named by category (such as \"Delete/Empty parts\" "
				"and \"Select/MIDI parts\"), and the user's, each with its rules as project.applyRules takes them. The "
				"user's presets are kept in the settings folder, so they come back when GNUbase starts again: file is "
				"where (null if they are kept in memory only), readOnly whether changes are saved, and problems what "
				"was wrong with it, such as presets that this GNUbase can't read and skips; they stay in the file.",
				objectSchema({}),
				{{"type", "object"},
					{"properties",
						{{"presets", {{"type", "array"}}}, {"file", {{"type", {"string", "null"}}}},
							{"readOnly", {{"type", "boolean"}}}, {"problems", {{"type", "array"}}}}},
					{"required", {"presets", "file", "readOnly", "problems"}}},
				true},
			[presets](CommandContext&) { return presets->toJson(); });
		engine.registerCommand(
			{"projectRules.savePreset", 1,
				"Saves rules (as project.applyRules takes them, with their pre and post commands) as a project rule "
				"preset named name, replacing the user's preset of that name. Factory presets can't be replaced. "
				"Presets belong to the user, not to the project: they are saved in the settings folder. "
				"projectRules.presetsChanged announces the user's presets' names.",
				objectSchema({{"name", stringSchema}, {"rules", rulesSchema}}, {"name", "rules"}),
				{{"type", "object"}, {"properties", {{"preset", {{"type", "object"}}}}}, {"required", {"preset"}}},
				false},
			[presets](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				ProjectRulePreset preset{parameters.at("name").get<std::string>(), {}};
				try
				{
					preset.rules = projectRulesFromJson(parameters.at("rules"));
				}
				catch (const std::invalid_argument& error)
				{
					throw CommandError(error.what());
				}
				presets->save(preset);
				presets->announce(context);
				return Json{{"preset", presets->presetJson(preset, false)}};
			});
		engine.registerCommand({"projectRules.removePreset", 1,
								   "Removes one of the user's project rule presets, and the presets of that name that "
								   "this GNUbase can't read (see projectRules.presets).",
								   objectSchema({{"name", stringSchema}}, {"name"}), Json::object(), false},
			[presets](CommandContext& context)
			{
				presets->remove(context.parameters().at("name").get<std::string>());
				presets->announce(context);
				return Json::object();
			});
	}
}
