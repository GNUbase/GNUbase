// SPDX-License-Identifier: GPL-3.0-or-later
// The controller lanes' commands (#128, reference manual pp. 1157-1188): note.apply, the controller lane context
// menu's Apply MIDI Play Probability and Apply MIDI Velocity Variance (pp. 1171, 1173), controller.line, the line
// tool's modes on a lane (p. 1186), controller.transform, the controller event editor's smart controls (p. 1187), and
// controller.copy, controller.cut and controller.paste, the lane context menu's Cut, Copy, Paste and Paste at Origin
// (p. 1160), which also pastes copied notes as modulation (p. 1180). Like every command that changes the project, each
// is one undo step and changes nothing if it fails.
#include "engine/midi/controllerlanes.h"

#include "engine/audio/automation.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/midi/dynamics.h"
#include "engine/midi/functions.h"
#include "engine/midi/midivalues.h"
#include "engine/midi/noteclipboard.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace gnubase::engine::midi
{
	namespace
	{
		constexpr double g_pi = 3.14159265358979323846;
		// The most controller events one controller.line adds: a line over a long part at a density of a few ticks
		// would otherwise add millions.
		constexpr time::Ticks g_maxLineEvents = 65536;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		MidiPart& findPart(Project& project, const Json& parameters)
		{
			const auto id = parameters.at("part").get<ObjectId>();
			const auto found = project.midiParts.find(id);
			require(found != project.midiParts.end(), "no MIDI part " + std::to_string(id));
			return found->second;
		}

		// The notes the parameters name, or all of the part's.
		std::vector<ObjectId> namedNotes(const MidiPart& part, const Json& parameters)
		{
			std::vector<ObjectId> ids;
			if (!parameters.contains("notes"))
			{
				for (const auto& [id, note] : part.notes)
					ids.push_back(id);
				return ids;
			}
			for (const Json& id : parameters.at("notes"))
			{
				require(part.notes.count(id.get<ObjectId>()) != 0, "the part has no note " + id.dump());
				ids.push_back(id.get<ObjectId>());
			}
			return ids;
		}

		Json applyToNotes(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			MidiPart& part = findPart(project, parameters);
			const std::string what = parameters.at("what").get<std::string>();
			require(
				what == "probability" || what == "velocityVariance", "what must be probability or velocityVariance");
			Json changed = Json::array();
			std::vector<ObjectId> removed;
			for (const ObjectId id : namedNotes(part, parameters))
			{
				Note& note = part.notes.at(id);
				if (what == "probability")
				{
					if (!probabilityPlays(note, part.id))
					{
						removed.push_back(id);
					}
					else if (note.probability != 1.0)
					{
						note.probability = 1.0;
						changed.push_back(toJson(note));
					}
				}
				else if (note.velocityVariance != 0.0)
				{
					note.velocity = playedVelocity(note, part.id);
					note.velocityVariance = 0.0;
					changed.push_back(toJson(note));
				}
			}
			for (const ObjectId id : removed)
				part.notes.erase(id);
			if (!removed.empty())
				context.emit("note.removed", {{"part", part.id}, {"notes", removed}});
			if (!changed.empty())
				context.emit("note.changed", {{"part", part.id}, {"notes", changed}});
			return {{"notes", changed}, {"removed", removed}};
		}

		LinePoint pointFrom(const Json& parameters, const char* name, double minimum)
		{
			const Json& item = parameters.at(name);
			const LinePoint point{item.at("position").get<time::Ticks>(), item.at("value").get<double>()};
			require(point.position >= 0, std::string(name) + ".position must not be negative");
			require(point.value >= minimum && point.value <= 1.0,
				std::string(name) + ".value must be " + (minimum < 0.0 ? "-1" : "0") + " to 1");
			return point;
		}

		// Sets the field that a note lane shows on the notes in the shape's range.
		Json lineOnNotes(MidiPart& part, const std::string& lane, const LineShape& shape, const Json& parameters,
			CommandContext& context)
		{
			// The line tool's modifier keys can move the whole curve out of the lane's range: clamp there.
			const double minimum = lane == "velocityVariance" ? -1.0 : 0.0;
			Json changed = Json::array();
			for (const ObjectId id : namedNotes(part, parameters))
			{
				Note& note = part.notes.at(id);
				if (note.position < shape.from.position || note.position > shape.to.position)
					continue;
				const double value = std::clamp(shape.at(note.position), minimum, 1.0);
				if (lane == "velocity")
					note.velocity = static_cast<uint16_t>(std::lround(value * g_maxVelocity));
				else if (lane == "offVelocity")
					note.releaseVelocity = static_cast<uint16_t>(std::lround(value * g_maxVelocity));
				else if (lane == "probability")
					note.probability = value;
				else
					note.velocityVariance = value;
				changed.push_back(toJson(note));
			}
			if (!changed.empty())
				context.emit("note.changed", {{"part", part.id}, {"notes", changed}});
			return {{"notes", changed}, {"controllers", Json::array()}, {"removed", Json::array()}};
		}

		// A controller lane's number, default 0: 0-127, a registered or assignable controller's 0-16383.
		uint16_t laneNumber(const Json& lane, ControllerType type)
		{
			const int64_t number = lane.value("number", int64_t{0});
			const bool parameter = type == ControllerType::Registered || type == ControllerType::Assignable;
			const int64_t most = parameter ? g_maxParameterNumber : 127;
			require(number >= 0 && number <= most, "lane.number must be 0 to " + std::to_string(most));
			return static_cast<uint16_t>(number);
		}

		// Replaces the lane's controller events in the shape's range with events every density ticks and at its end.
		Json lineOnControllers(Project& project, MidiPart& part, const Json& lane, const LineShape& shape,
			time::Ticks density, CommandContext& context)
		{
			const std::optional<ControllerType> laneType = controllerTypeFromName(lane.at("type").get<std::string>());
			if (!laneType.has_value())
				throw CommandError("lane.type must be a controller lane type");
			const ControllerType type = *laneType;
			const uint16_t number = laneNumber(lane, type);
			const auto channel = static_cast<uint8_t>(lane.value("channel", 0));
			const bool numbered = lanePerNumber(type);
			std::vector<ObjectId> removed;
			for (const auto& [id, controller] : part.controllers)
				if (controller.type == type && controller.channel == channel &&
					(!numbered || controller.number == number) && controller.position >= shape.from.position &&
					controller.position <= shape.to.position)
					removed.push_back(id);
			for (const ObjectId id : removed)
				part.controllers.erase(id);
			std::vector<time::Ticks> positions;
			for (time::Ticks position = shape.from.position; position < shape.to.position; position += density)
				positions.push_back(position);
			positions.push_back(shape.to.position);
			Json added = Json::array();
			for (const time::Ticks position : positions)
			{
				Controller controller;
				controller.id = project.newId();
				controller.position = position;
				controller.type = type;
				controller.channel = channel;
				// The line tool's modifier keys can move the whole curve out of the lane's range: clamp there.
				const double value = std::clamp(shape.at(position), 0.0, 1.0);
				if (type == ControllerType::Program)
				{
					controller.number = static_cast<uint8_t>(std::lround(value * 127.0));
					controller.value = g_noBank;
				}
				else
				{
					controller.number = numbered ? number : 0;
					controller.value = static_cast<uint32_t>(std::llround(value * g_maxControllerValue));
				}
				// Snap Pitchbend Events (pp. 1173-1176): a pitchbend line snaps to the track's semitones grid.
				snapPitchbendValue(project, part, controller);
				part.controllers[controller.id] = controller;
				added.push_back(toJson(controller));
			}
			if (!removed.empty())
				context.emit("controller.removed", {{"part", part.id}, {"controllers", removed}});
			context.emit("controller.added", {{"part", part.id}, {"controllers", added}});
			return {{"notes", Json::array()}, {"controllers", added}, {"removed", removed}};
		}

		Json drawLine(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			MidiPart& part = findPart(project, parameters);
			const Json& lane = parameters.at("lane");
			const std::string type = lane.at("type").get<std::string>();
			require(isLaneType(type) && type != "sysEx" && type != "dynamics",
				"lane.type must be one of the lane types with values, not " + type);
			const auto channel = lane.value("channel", int64_t{0});
			laneNumber(lane, controllerTypeFromName(type).value_or(ControllerType::Control));
			require(channel >= 0 && channel <= 15, "lane.channel must be 0 to 15");
			const double minimum = type == "velocityVariance" ? -1.0 : 0.0;
			const LineShape shape{parameters.at("mode").get<std::string>(), pointFrom(parameters, "from", minimum),
				pointFrom(parameters, "to", minimum), parameters.value("reverse", false),
				parameters.value("period", project.quantize.grid.ticks()), parameters.value("exponent", 2.0),
				parameters.value("phase", 0.0), parameters.value("offset", 0.0), parameters.value("pulse", 0.5)};
			require(shape.from.position <= shape.to.position, "from.position must not be after to.position");
			const time::Ticks length = lengthInTicks(project, part);
			// Playback leaves out events from the part's end on.
			require(shape.to.position < length,
				"to.position must lie before the part's end, " + std::to_string(length) + " ticks");
			require(shape.period > 0, "period must be positive");
			require(shape.exponent > 0.0, "exponent must be positive");
			require(shape.offset >= -1.0 && shape.offset <= 1.0, "offset must be -1 to 1");
			require(shape.pulse > 0.0 && shape.pulse < 1.0, "pulse must be more than 0 and less than 1");
			if (isNoteLane(type))
				return lineOnNotes(part, type, shape, parameters, context);
			const time::Ticks density = parameters.value("density", project.quantize.grid.ticks());
			require(density > 0, "density must be positive");
			// An event every density ticks from the start, short of the end, and one at the end.
			const time::Ticks span = shape.to.position - shape.from.position;
			const time::Ticks events = (span / density) + (span % density != 0 ? 1 : 0) + 1;
			require(events <= g_maxLineEvents,
				"the line would add more than " + std::to_string(g_maxLineEvents) + " events: use a larger density");
			return lineOnControllers(project, part, lane, shape, density, context);
		}

		// An event's value from 0 to 1, or -1 for one that has none to convert: SysEx, articulation, dynamics and meta
		// events.
		double normalizedValue(const Controller& controller);

		// The controller events the parameters name, each of the part's.
		std::vector<ObjectId> namedControllers(const MidiPart& part, const Json& parameters);

		// The controller event editor's smart controls (p. 1187) over the named events of a range of the part: one
		// transform of their values or positions, as the editor's handle the user dragged does.
		Json transformControllers(Project& project, CommandContext& context)
		{
			static const std::array<const char*, 9> modes = {"tiltLeft", "compressLeft", "scaleVertical",
				"moveVertical", "compressRight", "tiltRight", "stretch", "scaleAbsolute", "scaleRelative"};
			const Json& parameters = context.parameters();
			MidiPart& part = findPart(project, parameters);
			const std::vector<ObjectId> ids = namedControllers(part, parameters);
			const std::string mode = parameters.at("mode").get<std::string>();
			require(std::find(modes.begin(), modes.end(), mode) != modes.end(),
				"mode must be one of tiltLeft, compressLeft, scaleVertical, moveVertical, compressRight, tiltRight, "
				"stretch, scaleAbsolute and scaleRelative");
			const int64_t from = parameters.at("from").get<int64_t>();
			const int64_t to = parameters.at("to").get<int64_t>();
			require(to >= from, "to must not be before from");
			const double delta = parameters.at("delta").get<double>();
			const bool moves = mode == "compressLeft" || mode == "compressRight" || mode == "stretch";
			if (moves)
			{
				if (mode == "compressLeft")
				{
					require(delta < 1.0, "delta must be less than 1 for compressLeft");
				}
				else
				{
					require(delta > -1.0, "delta must be more than -1 for a mode that moves events");
				}
			}
			const time::Ticks length = lengthInTicks(project, part);
			const auto rangeFrom = static_cast<double>(from);
			const auto rangeTo = static_cast<double>(to);
			const auto width = static_cast<double>(to - from);
			std::vector<Controller*> events;
			events.reserve(ids.size());
			double lowest = 1.0;
			double highest = 0.0;
			for (const ObjectId id : ids)
			{
				Controller& event = part.controllers.at(id);
				require(hasChannel(event.type), "a SysEx, articulation or meta event can't be transformed");
				require(event.position >= from && event.position <= to,
					"every named event must lie in the range from " + std::to_string(from) + " to " +
						std::to_string(to) + ", not at " + std::to_string(event.position));
				events.push_back(&event);
				const double value = normalizedValue(event);
				lowest = std::min(lowest, value);
				highest = std::max(highest, value);
			}
			// Scale Around Relative Center scales around the center given, or around the named events' own one.
			double center = (lowest + highest) / 2.0;
			if (parameters.contains("center"))
			{
				center = parameters.at("center").get<double>();
				require(center >= 0.0 && center <= 1.0, "center must be 0 to 1");
			}
			Json changed = Json::array();
			for (Controller* event : events)
			{
				const auto at = static_cast<double>(event->position);
				// Where the event lies in the range, 0 at its start to 1 at its end; one outside takes the edge's.
				const double x = width > 0.0 ? std::clamp((at - rangeFrom) / width, 0.0, 1.0) : 0.0;
				if (moves)
				{
					double position = 0.0;
					if (mode == "compressLeft") // the left part scales toward the range's end as the drag goes right
					{
						position = rangeTo - ((rangeTo - at) * (1.0 - delta));
					}
					else if (mode == "compressRight") // the right part scales around the range's start
					{
						position = rangeFrom + ((at - rangeFrom) * (1.0 + delta));
					}
					else // stretch: around the middle
					{
						const double middle = (rangeFrom + rangeTo) / 2.0;
						position = middle + ((at - middle) * (1.0 + delta));
					}
					const time::Ticks moved = std::llround(position);
					require(moved >= 0 && moved < length,
						"the mode would move an event outside the part, to " + std::to_string(moved) + " of " +
							std::to_string(length) + " ticks");
					event->position = moved;
				}
				else
				{
					const double value = normalizedValue(*event);
					const double result = [&]
					{
						if (mode == "moveVertical")
							return value + delta;
						if (mode == "scaleVertical")
							return value * (1.0 + delta);
						if (mode == "scaleAbsolute") // around the absolute center, 0.5
							return 0.5 + ((value - 0.5) * (1.0 + delta));
						if (mode == "scaleRelative") // around the center, the one given or the events' own
						{
							return center + ((value - center) * (1.0 + delta));
						}
						if (mode == "tiltLeft") // the left part tilts most
							return value + (delta * (1.0 - x));
						return value + (delta * x); // tiltRight: the right part tilts most
					}();
					const double clamped = std::clamp(result, 0.0, 1.0);
					if (event->type == ControllerType::Program)
					{
						event->number = static_cast<uint8_t>(std::lround(clamped * 127.0));
					}
					else
					{
						event->value = static_cast<uint32_t>(std::llround(clamped * g_maxControllerValue));
					}
				}
				changed.push_back(toJson(*event));
			}
			context.emit("controller.changed", {{"part", part.id}, {"controllers", changed}});
			return {{"controllers", changed}};
		}

		// The controller events the parameters name, each of the part's.
		std::vector<ObjectId> namedControllers(const MidiPart& part, const Json& parameters)
		{
			std::vector<ObjectId> ids;
			for (const Json& id : parameters.at("controllers"))
			{
				require(part.controllers.count(id.get<ObjectId>()) != 0, "the part has no controller " + id.dump());
				ids.push_back(id.get<ObjectId>());
			}
			require(!ids.empty(), "controllers must not be empty");
			return ids;
		}

		// The controller events the copies name, each of its part's, on the lane clipboard as controller.copy and
		// controller.cut do (p. 1160): with their positions in project ticks as they are now, so that a later paste
		// doesn't depend on the source part still existing or staying where it was. cut also removes them, announcing
		// what each part lost, and every id taken goes into taken. Everything is checked before anything changes.
		LaneClipboard clipboardOfControllers(
			Project& project, const Json& copies, bool cut, Json& taken, CommandContext* context)
		{
			std::vector<std::pair<MidiPart*, std::vector<ObjectId>>> named;
			for (const Json& copy : copies)
			{
				MidiPart& part = findPart(project, copy);
				named.emplace_back(&part, namedControllers(part, copy));
			}
			require(!named.empty(), "copies must not be empty");
			LaneClipboard clipboard;
			for (auto& [part, ids] : named)
			{
				const time::Ticks start = time::toTicks(part->position, project.tempo, project.sampleRate);
				Json lost = Json::array();
				for (const ObjectId id : ids)
				{
					Controller event = part->controllers.at(id);
					event.position += start;
					clipboard.controllers.push_back(event);
					taken.push_back(id);
					if (cut)
					{
						part->controllers.erase(id);
						lost.push_back(id);
					}
				}
				if (cut && !lost.empty() && context != nullptr)
					context->emit("controller.removed", {{"part", part->id}, {"controllers", lost}});
			}
			return clipboard;
		}

		// An event's value from 0 to 1, or -1 for one that has none to convert: SysEx, articulation, dynamics and meta
		// events.
		double normalizedValue(const Controller& controller)
		{
			switch (controller.type)
			{
			case ControllerType::Control:
			case ControllerType::PitchBend:
			case ControllerType::ChannelPressure:
			case ControllerType::PolyPressure:
			case ControllerType::Registered:
			case ControllerType::Assignable:
				return controller.value / g_maxControllerValue;
			case ControllerType::Program:
				return controller.number / 127.0;
			default:
				return -1.0;
			}
		}

		// Whether the lane shows controller events of a type that controller.paste can put on it.
		bool isControllerLane(const std::string& type)
		{
			return type == "controller" || type == "pitchBend" || type == "channelPressure" || type == "polyPressure" ||
				type == "program" || type == "registered" || type == "assignable" || type == "sysEx" ||
				type == "dynamics";
		}

		// The part a paste without part goes into: the one at the project cursor that starts latest, not locked.
		MidiPart* partAtCursor(Project& project, time::Ticks at)
		{
			MidiPart* found = nullptr;
			time::Ticks foundStart = 0;
			for (auto& [id, part] : project.midiParts)
			{
				if (isLocked(project, part))
					continue;
				const time::Ticks start = time::toTicks(part.position, project.tempo, project.sampleRate);
				if (at >= start && at < start + lengthInTicks(project, part) &&
					(found == nullptr || start >= foundStart))
				{
					found = &part;
					foundStart = start;
				}
			}
			return found;
		}

		// controller.paste: what lands on the lane, each source event or note as an event of the lane's type.
		Json pasteOnLane(Project& project, ProjectModel& model, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const Json& lane = parameters.at("lane");
			const std::string type = lane.at("type").get<std::string>();
			require(isControllerLane(type), "lane.type must be a controller lane type, not " + type);
			const std::optional<ControllerType> laneTypeOption = controllerTypeFromName(type);
			if (!laneTypeOption.has_value())
				throw CommandError("lane.type must be a controller lane type, not " + type);
			const ControllerType laneType = *laneTypeOption;
			const uint16_t number = laneNumber(lane, laneType);
			std::optional<int64_t> channel;
			if (lane.contains("channel"))
			{
				channel = lane.at("channel").get<int64_t>();
				require(*channel >= 0 && *channel <= 15, "lane.channel must be 0 to 15");
			}
			const bool origin = parameters.value("origin", false);
			require(model.laneClipboard() != nullptr, "nothing on the lane clipboard to paste");
			const LaneClipboard& clipboard = *model.laneClipboard();
			// What pastes: the controller events cut or copied on a lane, else the notes an editor copied, which paste
			// as modulation (p. 1180).
			const bool asNotes = clipboard.controllers.empty();
			require(!asNotes || !clipboard.midiParts.empty(), "nothing on the lane clipboard to paste");

			// Where the first source event or note lands, in project ticks: position, default the project cursor.
			time::Ticks at = parameters.value("position", int64_t{-1});
			if (at < 0)
				at = time::toTicks(
					{time::TimeBase::Linear, context.call("transport.get").at("position").get<time::Samples>()},
					project.tempo, project.sampleRate);
			// The part it lands in: the given one, else the one at the cursor that starts latest.
			MidiPart* found = parameters.contains("part") ? &findPart(project, parameters) : partAtCursor(project, at);
			require(found != nullptr, "no MIDI part at the project cursor to paste into");
			MidiPart& part = *found;
			const time::Ticks partStart = time::toTicks(part.position, project.tempo, project.sampleRate);
			const time::Ticks length = lengthInTicks(project, part);

			// Each source's position in project ticks, its value from 0 to 1 and its channel. On a lane whose events
			// have no value, SysEx or dynamics, the event itself, of the lane's type (p. 1189).
			struct Source
			{
				time::Ticks at = 0;
				double value = 0.0;
				int channel = 0;
				const Controller* event = nullptr;
			};
			std::vector<Source> sources;
			if (!hasChannel(laneType))
			{
				require(!asNotes &&
						std::all_of(clipboard.controllers.begin(), clipboard.controllers.end(),
							[&](const Controller& event) { return event.type == laneType; }),
					"only " + type + " events can be pasted onto a lane of them");
				for (const Controller& event : clipboard.controllers)
					sources.push_back({event.position, 0.0, 0, &event});
			}
			else if (!asNotes)
			{
				// The clipboard keeps the events' positions in project ticks as they were when copied.
				for (const Controller& event : clipboard.controllers)
				{
					const double value = normalizedValue(event);
					require(
						value >= 0.0, "a SysEx, articulation or dynamics event can't be pasted onto a lane of values");
					sources.push_back(
						{event.position, value, channel.has_value() ? static_cast<int>(*channel) : event.channel});
				}
			}
			else
			{
				for (const MidiPart& copied : clipboard.midiParts)
				{
					const time::Ticks copiedStart = time::toTicks(copied.position, project.tempo, project.sampleRate);
					for (const auto& [id, note] : copied.notes)
						sources.push_back({copiedStart + note.position, note.velocity / g_maxVelocity,
							channel.has_value() ? static_cast<int>(*channel) : note.channel});
				}
			}
			require(!sources.empty(), "nothing on the lane clipboard to paste");
			const time::Ticks first = std::min_element(sources.begin(), sources.end(),
				[](const Source& a, const Source& b)
				{ return a.at < b.at; })->at;
			// How far the sources move: to position, or not at all at origin, where they land where they were copied
			// from.
			const time::Ticks delta = origin ? 0 : at - first;

			// Where each lands in the part, checked before anything changes.
			const bool numbered = lanePerNumber(laneType);
			std::vector<time::Ticks> positions;
			positions.reserve(sources.size());
			std::set<int> channels;
			for (const Source& source : sources)
			{
				const time::Ticks position = source.at + delta - partStart;
				require(position >= 0 && position < length,
					"a pasted event would lie outside the part, at " + std::to_string(position) + " of " +
						std::to_string(length) + " ticks");
				positions.push_back(position);
				channels.insert(source.channel);
			}
			const time::Ticks spanFrom = *std::min_element(positions.begin(), positions.end());
			const time::Ticks spanTo = *std::max_element(positions.begin(), positions.end());

			// The lane's events in the pasted span go, replaced as Paste at Origin does (p. 1160).
			std::vector<ObjectId> removed;
			for (auto it = part.controllers.begin(); it != part.controllers.end();)
			{
				const Controller& event = it->second;
				if (event.type == laneType && (!numbered || event.number == number) &&
					channels.count(event.channel) != 0 && event.position >= spanFrom && event.position <= spanTo)
				{
					removed.push_back(it->first);
					it = part.controllers.erase(it);
				}
				else
				{
					++it;
				}
			}

			Json added = Json::array();
			for (size_t i = 0; i < sources.size(); ++i)
			{
				Controller event = sources[i].event != nullptr ? *sources[i].event : Controller();
				event.id = project.newId();
				event.position = positions[i];
				event.type = laneType;
				event.channel = static_cast<uint8_t>(sources[i].channel);
				if (sources[i].event != nullptr)
				{
					event.quantizeOrigin.reset(); // of the event it was copied from
				}
				else if (laneType == ControllerType::Program)
				{
					event.number = static_cast<uint8_t>(std::lround(sources[i].value * 127.0));
					event.value = g_noBank;
				}
				else
				{
					event.number = numbered ? number : 0;
					event.value = static_cast<uint32_t>(std::llround(sources[i].value * g_maxControllerValue));
				}
				part.controllers[event.id] = event;
				added.push_back(toJson(event));
			}
			if (!removed.empty())
				context.emit("controller.removed", {{"part", part.id}, {"controllers", removed}});
			context.emit("controller.added", {{"part", part.id}, {"controllers", added}});
			return {{"controllers", added}, {"removed", removed}};
		}
	}

	double LineShape::at(time::Ticks position) const
	{
		const double range = to.value - from.value;
		if (mode == "line" || mode == "parabola")
		{
			const double t = to.position == from.position
				? 0.0
				: static_cast<double>(position - from.position) / static_cast<double>(to.position - from.position);
			if (mode == "line")
				return from.value + (range * t) + offset;
			const double shaped = reverse ? 1.0 - std::pow(1.0 - t, exponent) : std::pow(t, exponent);
			return from.value + (range * shaped) + offset;
		}
		// The periodic modes go from the start value to the end value and back once a period, shifted by the phase
		// (Ctrl), which is a share of a period counted from the start.
		double at =
			std::fmod((static_cast<double>(position - from.position) / static_cast<double>(period)) + phase, 1.0);
		if (at < 0.0)
			at += 1.0;
		if (mode == "sine")
			return from.value + (range * (1.0 - std::cos(2.0 * g_pi * at)) / 2.0) + offset;
		if (mode == "triangle")
		{
			// The peak sits at the pulse (Shift+Ctrl), which makes a sawtooth.
			const double rise = at < pulse ? at / pulse : (1.0 - at) / (1.0 - pulse);
			return from.value + (range * rise) + offset;
		}
		return (at < pulse ? from.value : to.value) + offset; // square
	}

	bool isLaneType(const std::string& type)
	{
		return std::find(g_laneTypes.begin(), g_laneTypes.end(), type) != g_laneTypes.end();
	}

	double pitchbendSemitones(const PitchbendGrid& grid, double value)
	{
		// The lane's value 0-1 is the bend's share of its half: -1 at the bottom, +1 at the top, 0 in the middle.
		const double offset = std::clamp((value - 0.5) * 2.0, -1.0, 1.0);
		return offset >= 0.0 ? offset * grid.up : offset * -static_cast<double>(grid.down);
	}

	double pitchbendValueAtSemitone(const PitchbendGrid& grid, double semitones)
	{
		const double s = std::clamp(semitones, -96.0, 96.0);
		if (s >= 0.0)
			return std::clamp(0.5 + (s / (2.0 * grid.up)), 0.0, 1.0);
		const double low = -static_cast<double>(grid.down);
		return low > 0.0 ? std::clamp(0.5 + (s / (2.0 * low)), 0.0, 1.0) : 0.5;
	}

	double pitchbendSnap(const PitchbendGrid& grid, double value)
	{
		if (!grid.snap)
			return value;
		return pitchbendValueAtSemitone(grid, std::round(pitchbendSemitones(grid, value)));
	}

	uint32_t curveMidi1Value(ControllerType type, uint32_t value)
	{
		switch (type)
		{
		case ControllerType::PitchBend:
			return pitchBendToMidi1(value);
		case ControllerType::Registered:
		case ControllerType::Assignable:
			return scaleDown(value, 32, 14);
		default:
			return controllerToMidi1(value);
		}
	}

	namespace
	{
		// How strongly a bend of 1 curves, as in automationBend: the middle of the curve is at 0.5 + tanh(1.5 * bend) /
		// 2 of the travel. rampBend inverts that.
		constexpr double g_bendSteepness = 6.0;
	}

	double rampShare(double share, double bend, bool rising)
	{
		const double x = std::clamp(share, 0.0, 1.0);
		return rising ? automationBend(x, bend) : 1.0 - automationBend(1.0 - x, bend);
	}

	double rampBend(double offset)
	{
		const double bend = std::atanh(std::clamp(2.0 * offset, -0.999, 0.999)) / (g_bendSteepness / 4.0);
		return std::clamp(bend, -1.0, 1.0);
	}

	uint32_t rampValue(uint32_t from, uint32_t to, double share, double bend)
	{
		const double value = static_cast<double>(from) +
			((static_cast<double>(to) - static_cast<double>(from)) * rampShare(share, bend, to >= from));
		return static_cast<uint32_t>(std::llround(std::clamp(value, 0.0, g_maxControllerValue)));
	}

	void snapPitchbendValue(const Project& project, const MidiPart& part, Controller& event)
	{
		if (event.type != ControllerType::PitchBend)
			return;
		const auto found = project.trackById.find(part.track);
		if (found == project.trackById.end())
			return;
		const Track& track = found->second;
		if ((track.type != TrackType::Midi && track.type != TrackType::Instrument) || !track.pitchbendGrid.snap)
			return;
		event.value = controllerFromUnit(pitchbendSnap(track.pitchbendGrid, controllerToUnit(event.value)));
	}

	bool isNoteLane(const std::string& type)
	{
		return type == "velocity" || type == "offVelocity" || type == "probability" || type == "velocityVariance";
	}

	uint64_t rollSeed(ObjectId part, ObjectId note) noexcept
	{
		return (part * 0x9E3779B97F4A7C15ULL) ^ note;
	}

	double rollChance(uint64_t seed, uint64_t purpose, uint64_t pass) noexcept
	{
		uint64_t x = seed ^ (purpose * 0xD1B54A32D192ED03ULL) ^ (pass * 0xBF58476D1CE4E5B9ULL);
		x ^= x >> 30U;
		x *= 0xBF58476D1CE4E5B9ULL;
		x ^= x >> 27U;
		x *= 0x94D049BB133111EBULL;
		x ^= x >> 31U;
		return static_cast<double>(x >> 11U) / 9007199254740992.0; // 2^53
	}

	bool notePlays(const Note& note, ObjectId part, uint64_t pass)
	{
		return !note.mute && probabilityPlays(note, part, pass);
	}

	bool probabilityPlays(const Note& note, ObjectId part, uint64_t pass)
	{
		return note.probability >= 1.0 || rollChance(rollSeed(part, note.id), 1, pass) < note.probability;
	}

	uint16_t playedVelocity(const Note& note, ObjectId part, uint64_t pass)
	{
		if (note.velocityVariance == 0.0)
			return note.velocity;
		const double varied =
			note.velocity * (1.0 + (note.velocityVariance * rollChance(rollSeed(part, note.id), 2, pass)));
		return static_cast<uint16_t>(std::clamp<int64_t>(std::llround(varied), 0, static_cast<int64_t>(g_maxVelocity)));
	}

	PressedNotes::PressedNotes(const std::map<ObjectId, Note>& notes, bool anyChannel) : m_anyChannel(anyChannel)
	{
		for (const auto& [id, note] : notes)
			m_keys[keyOf(note.channel, note.pitch)].notes.push_back(&note);
		for (auto& [index, key] : m_keys)
		{
			std::stable_sort(key.notes.begin(), key.notes.end(),
				[](const Note* a, const Note* b) { return a->position < b->position; });
			key.ends.reserve(key.notes.size());
			for (const Note* note : key.notes)
				key.ends.push_back(std::max(note->position + note->length, key.ends.empty() ? 0 : key.ends.back()));
		}
	}

	const Note* PressedNotes::find(const Controller& pressure) const
	{
		const auto found = m_keys.find(keyOf(pressure.channel, static_cast<uint8_t>(pressure.number)));
		if (found == m_keys.end())
			return nullptr;
		const Key& key = found->second;
		// The notes started by then, the latest first, until none of those before can still sound.
		auto i = static_cast<size_t>(std::upper_bound(key.notes.begin(), key.notes.end(), pressure.position,
										 [](time::Ticks at, const Note* note) { return at < note->position; }) -
			key.notes.begin());
		while (i > 0 && key.ends[i - 1] > pressure.position)
		{
			--i;
			if (key.notes[i]->position + key.notes[i]->length > pressure.position)
				return key.notes[i];
		}
		return nullptr;
	}

	uint16_t PressedNotes::keyOf(uint8_t channel, uint8_t pitch) const noexcept
	{
		return static_cast<uint16_t>(((m_anyChannel ? 0 : channel % 16) * 128) + (pitch % 128));
	}

	void registerControllerLaneCommands(ProjectModel& model, Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		model.addEdit(engine,
			{"note.apply", 1,
				"Makes a MIDI part's notes play as they would (reference manual pp. 1171, 1173): what probability "
				"removes the notes that playback leaves out by their play probability and gives the others a "
				"probability of 1; velocityVariance gives notes the velocity playback varies them to and a variance of "
				"0. Playback's choices are fixed for each note, so this keeps what plays. notes: the notes, by default "
				"all of the part's. Returns the notes changed and the ids of those removed.",
				{{"type", "object"}, {"additionalProperties", false}, {"required", {"part", "what"}},
					{"properties",
						{{"part", integer}, {"notes", ids},
							{"what", {{"type", "string"}, {"enum", {"probability", "velocityVariance"}}}}}}},
				{{"type", "object"}, {"required", {"notes", "removed"}},
					{"properties", {{"notes", {{"type", "array"}}}, {"removed", ids}}}},
				false},
			"Apply note modifiers", applyToNotes);

		const Json point = {{"type", "object"}, {"additionalProperties", false}, {"required", {"position", "value"}},
			{"properties", {{"position", integer}, {"value", {{"type", "number"}}}}}};
		model.addEdit(engine,
			{"controller.line", 1,
				"Draws on a controller lane of a MIDI part as the line tool does (reference manual p. 1186). lane: "
				"type, one of velocity, offVelocity, probability and velocityVariance (properties of the notes) or "
				"controller, pitchBend, channelPressure, polyPressure, program, registered and assignable (controller "
				"events), number (the controller, 0-127 or a registered or assignable one's 0-16383, or the pitch of "
				"poly pressure) and channel 0-15, both default 0. from and to: positions "
				"from the part's start in ticks, to before the part's end, and values, 0-1 (velocityVariance "
				"-1 to 1; a program change's 0-1 is program 0-127). mode: line draws a straight line from the start to "
				"the end value; parabola a curve "
				"that starts slowly, with reverse fast; sine, triangle and square go from the start value to the end "
				"value and back once every period ticks (default the quantize grid's). The line tool's modifier keys "
				"(p. "
				"1186) shape the curve further: reverse (Ctrl) makes the parabola start fast; exponent (Shift) is the "
				"parabola's, default 2; phase (Ctrl) shifts the periodic modes' start by a share of a period; offset "
				"(Alt) moves the whole curve's values, -1 to 1; pulse (Shift+Ctrl) is where the triangle peaks and the "
				"square's pulse ends, as a share of a period, more than 0 and less than 1, default 0.5. Values clamp "
				"to "
				"the lane's range. On a note lane the notes "
				"starting in the range, or those of them named in notes, take the value at their position. On a "
				"controller "
				"lane the lane's events of the channel in the range go, and new ones come every density ticks (default "
				"the quantize grid's) and at the end, at most 65536. A pitchBend lane's values snap to the track's "
				"semitones grid (track.set pitchbendGrid) while the track has Snap Pitchbend Events on (reference "
				"manual pp. 1173-1176). Returns the notes changed, the controller events "
				"added and the ids of those "
				"removed.",
				{{"type", "object"}, {"additionalProperties", false},
					{"required", {"part", "lane", "mode", "from", "to"}},
					{"properties",
						{{"part", integer},
							{"lane",
								{{"type", "object"}, {"additionalProperties", false}, {"required", {"type"}},
									{"properties",
										{{"type", {{"type", "string"}}}, {"number", integer}, {"channel", integer}}}}},
							{"mode",
								{{"type", "string"}, {"enum", {"line", "parabola", "sine", "triangle", "square"}}}},
							{"from", point}, {"to", point}, {"reverse", {{"type", "boolean"}}}, {"period", integer},
							{"density", integer}, {"exponent", {{"type", "number"}}}, {"phase", {{"type", "number"}}},
							{"offset", {{"type", "number"}}}, {"pulse", {{"type", "number"}}}, {"notes", ids}}}},
				{{"type", "object"}, {"required", {"notes", "controllers", "removed"}},
					{"properties",
						{{"notes", {{"type", "array"}}}, {"controllers", {{"type", "array"}}}, {"removed", ids}}}},
				false},
			"Draw controller line", drawLine);

		const Json transformModes = {{"type", "string"},
			{"enum",
				{"tiltLeft", "compressLeft", "scaleVertical", "moveVertical", "compressRight", "tiltRight", "stretch",
					"scaleAbsolute", "scaleRelative"}}};
		model.addEdit(engine,
			{"controller.transform", 1,
				"Applies one of the controller event editor's smart controls (reference manual p. 1187) to the "
				"controller events named, all of the part's, in a range of it: controllers names them by id; from and "
				"to are the range's start and end in ticks from the part's start, which may lie outside the part, as "
				"the range only says where each event lies in it; every named event must lie between them. delta is "
				"the drag, in value units (0-1) for the modes that change values and as a share of the range's width "
				"for those that move events. mode tiltLeft adds delta * (1 - x) to each event's value, x its position "
				"in the range from 0 to 1, so the left part tilts most; tiltRight adds delta * x; moveVertical adds "
				"delta to every value; scaleVertical multiplies every value by 1 + delta; scaleAbsolute scales around "
				"0.5; scaleRelative around center, the center given (0-1) or, without it, the named events' own "
				"center, their lowest and highest values' middle. compressLeft moves the left part of the curve "
				"toward the range's end as the drag goes right, compressRight moves the right part away from the "
				"range's start as the drag goes right, and stretch scales the whole range around its middle, each by "
				"delta in position; an event that would leave the part refuses the command. Values clamp to 0-1; a "
				"program change's 0-1 is program 0-127. Snap Pitchbend Events is not effective here (p. 1174). One "
				"undo "
				"step. Returns the events changed.",
				{{"type", "object"}, {"additionalProperties", false},
					{"required", {"part", "controllers", "mode", "from", "to", "delta"}},
					{"properties",
						{{"part", integer}, {"controllers", ids}, {"mode", transformModes}, {"from", integer},
							{"to", integer}, {"delta", {{"type", "number"}}}, {"center", {{"type", "number"}}}}}},
				{{"type", "object"}, {"required", {"controllers"}},
					{"properties", {{"controllers", {{"type", "array"}}}}}},
				false},
			"Edit controller events", transformControllers);

		const Json controllerIds = {{"type", "array"}, {"items", integer}};
		const Json laneSchema = {{"type", "object"}, {"additionalProperties", false}, {"required", {"type"}},
			{"properties", {{"type", {{"type", "string"}}}, {"number", integer}, {"channel", integer}}}};
		const Json pastedResult = {{"type", "object"}, {"required", {"controllers", "removed"}},
			{"properties", {{"controllers", {{"type", "array"}}}, {"removed", controllerIds}}}};
		// The schema of one entry of the copies lists of controller.copy, controller.cut and note.copy: {part, ids}.
		const auto copyEntry = [&](const char* idsKey)
		{
			return Json{{"type", "object"}, {"additionalProperties", false},
				{"required", Json::array({"part", idsKey})}, {"properties", Json{{"part", integer}, {idsKey, ids}}}};
		};
		const auto copiesSchema = [&](const char* idsKey)
		{ return Json{{"type", "array"}, {"items", copyEntry(idsKey)}}; };
		const auto copiesParameters = [&](const char* idsKey)
		{
			return Json{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array({"copies"})},
				{"properties", Json{{"copies", copiesSchema(idsKey)}}}};
		};

		ProjectModel::addControl(engine,
			{"note.copy", 1,
				"Copies notes of MIDI parts to the lane clipboard, so that controller.paste on a controller lane "
				"pastes them as modulation, one event at each note's position with its velocity as the value "
				"(reference "
				"manual p. 1180). copies: {part, notes} each, the notes by id and default all of the part's. The "
				"clipboard holds whatever was copied last: these notes, or the controller events controller.copy "
				"copied. "
				"Changes nothing in the project. Returns how many notes it copied, which laneClipboard.changed "
				"announces.",
				copiesParameters("notes"),
				{{"type", "object"}, {"required", {"notes"}}, {"properties", {{"notes", integer}}}}, false},
			[&model](CommandContext& context)
			{
				LaneClipboard clipboard;
				int64_t count = 0;
				for (const Json& copy : context.parameters().at("copies"))
				{
					const MidiPart& part = findPart(model.project(), copy);
					MidiPart copied;
					copied.id = part.id;
					copied.track = part.track;
					copied.position = part.position; // the notes keep their project positions as copied
					copied.length = part.length;
					for (const ObjectId id : namedNotes(part, copy))
						copied.notes[id] = part.notes.at(id);
					count += static_cast<int64_t>(copied.notes.size());
					clipboard.midiParts.push_back(std::move(copied));
				}
				require(count > 0, "copies must not be empty");
				model.setLaneClipboard(std::make_shared<const LaneClipboard>(std::move(clipboard)));
				const Json result = {{"notes", count}};
				context.emit("laneClipboard.changed", result);
				return result;
			});

		ProjectModel::addControl(engine,
			{"controller.copy", 1,
				"Copies controller events of MIDI parts to the lane clipboard for controller.paste, as the controller "
				"lane context menu's Copy does (reference manual p. 1160): copies: {part, controllers} each, the "
				"events "
				"by id. They go on the clipboard with their positions in project ticks as they are now. The clipboard "
				"holds whatever was copied last: these events, or the notes range.copy copied, which paste as "
				"modulation. "
				"Changes nothing in the project. Returns how many events it copied, which laneClipboard.changed "
				"announces.",
				copiesParameters("controllers"),
				{{"type", "object"}, {"required", {"controllers"}}, {"properties", {{"controllers", integer}}}}, false},
			[&model](CommandContext& context)
			{
				Json taken = Json::array();
				const LaneClipboard clipboard =
					clipboardOfControllers(model.project(), context.parameters().at("copies"), false, taken, nullptr);
				model.setLaneClipboard(std::make_shared<const LaneClipboard>(clipboard));
				const Json result = {{"controllers", static_cast<int64_t>(taken.size())}};
				context.emit("laneClipboard.changed", result);
				return result;
			});

		model.addEdit(engine,
			{"controller.cut", 1,
				"Copies controller events of MIDI parts to the lane clipboard as controller.copy does, then removes "
				"them, as the controller lane context menu's Cut does (reference manual p. 1160). One undo step, "
				"however "
				"many parts. Returns how many events it copied and the ids of those it removed, which "
				"laneClipboard.changed and controller.removed announce.",
				copiesParameters("controllers"),
				{{"type", "object"}, {"required", {"controllers", "removed"}},
					{"properties", {{"controllers", integer}, {"removed", controllerIds}}}},
				false},
			"Cut",
			[&model](Project& project, CommandContext& context)
			{
				Json taken = Json::array();
				const LaneClipboard clipboard =
					clipboardOfControllers(project, context.parameters().at("copies"), true, taken, &context);
				model.setLaneClipboard(std::make_shared<const LaneClipboard>(clipboard));
				const Json result = {{"controllers", static_cast<int64_t>(taken.size())}, {"removed", taken}};
				context.emit("laneClipboard.changed", {{"controllers", static_cast<int64_t>(taken.size())}});
				return result;
			});

		model.addEdit(engine,
			{"controller.paste", 1,
				"Pastes the lane clipboard (controller.copy, controller.cut, or the notes range.copy copied) on a "
				"controller "
				"lane of a MIDI part, as the controller lane context menu's Paste and Paste at Origin do (reference "
				"manual "
				"pp. 1160, 1180). lane: type, one of controller, pitchBend, channelPressure, polyPressure, program, "
				"registered, assignable, sysEx and dynamics, number (the controller, 0-127 or a registered or "
				"assignable one's "
				"0-16383, or the pitch of poly pressure, default 0) and channel 0-15, which the pasted "
				"events "
				"take; without it they keep the channel they were copied with. The clipboard's controller events come "
				"as "
				"events of the lane's type, so data copies between different CC lanes (p. 1160) keeps its positions "
				"and "
				"values; the notes an editor copied come as events at their positions with their velocities as the "
				"values, "
				"as modulation (p. 1180); a sysEx or dynamics lane takes only events of its type. part: the MIDI part "
				"to paste into, default the one at the project cursor "
				"that "
				"starts latest. position: where the first copied event or note lands, in project ticks, default the "
				"project "
				"cursor; with origin (Paste at Origin) they land where they were copied from. The lane's events in the "
				"pasted span go, replaced. One undo step. Refuses a lane of a note property or articulations, an empty "
				"clipboard, events of another kind than the lane's where either has no value (SysEx, articulation and "
				"dynamics), and events that would land outside the part. Returns the "
				"controller events added and the ids of those removed.",
				{{"type", "object"}, {"additionalProperties", false}, {"required", {"lane"}},
					{"properties",
						{{"part", integer}, {"lane", laneSchema}, {"position", integer},
							{"origin", {{"type", "boolean"}}}}}},
				pastedResult, false},
			"Paste",
			[&model](Project& project, CommandContext& context) { return pasteOnLane(project, model, context); });

		engine.registerCommand(
			{"dynamics.levels", 1,
				"The levels that Initialize Dynamic Mapping of the Dynamics Mapping Setup starts with (reference "
				"manual p. "
				"1178), as track.set's dynamicsMapping.levels takes them: by symbol its velocity in percent, volume "
				"and "
				"controller value 0-127. range is pppp-ffff (the default), the whole dynamic range in even steps, or "
				"pp-ff, with which the extreme symbols have no effect of their own: pppp and ppp are as pp, fff and "
				"ffff as ff. symbols lists them from the softest to the loudest.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties", {{"range", {{"type", "string"}, {"enum", {"pppp-ffff", "pp-ff"}}}}}}},
				{{"type", "object"}, {"required", {"symbols", "levels"}},
					{"properties", {{"symbols", {{"type", "array"}}}, {"levels", {{"type", "object"}}}}}},
				true},
			[](CommandContext& context) -> Json
			{
				Json symbols = Json::array();
				for (size_t symbol = 0; symbol < g_dynamicsSymbols; ++symbol)
					symbols.push_back(dynamicsName(symbol));
				const bool whole = context.parameters().value("range", std::string("pppp-ffff")) == "pppp-ffff";
				return {{"symbols", symbols}, {"levels", dynamicsLevelsJson(initialDynamicsLevels(whole))}};
			});

		registerNoteClipboardCommands(model, engine);
	}
}
