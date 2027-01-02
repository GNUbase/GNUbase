// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/logicalcommands.h"

#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/midi/functioncommands.h"
#include "engine/midi/midivalues.h"
#include "engine/rulepresets.h"
#include "engine/schema.h"
#include "engine/settings/store.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gnubase::engine::midi
{
	namespace
	{
		using time::Ticks;

		constexpr std::string_view g_presetsKey = "midiRules.presets";
		constexpr double g_ticksPerLogicalTick =
			static_cast<double>(time::g_ticksPerQuarter) / g_logicalTicksPerQuarter;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		using PresetLibrary = RulePresets<LogicalPreset>;

		// The rules given, or a preset's.
		LogicalRules rulesOf(const PresetLibrary& presets, const Json& parameters)
		{
			require(parameters.contains("rules") != parameters.contains("preset"), "give either rules or preset");
			if (parameters.contains("preset"))
			{
				return presets.rulesOf(parameters.at("preset").get<std::string>());
			}
			try
			{
				return logicalRulesFromJson(parameters.at("rules"));
			}
			catch (const std::invalid_argument& error)
			{
				throw CommandError(error.what());
			}
		}

		double toLogicalTicks(Ticks ticks)
		{
			return static_cast<double>(ticks) / g_ticksPerLogicalTick;
		}

		Ticks fromLogicalTicks(double ticks)
		{
			return static_cast<Ticks>(std::llround(ticks * g_ticksPerLogicalTick));
		}

		// The properties the rules find in a part (reference manual p. 1411): an event of a muted part doesn't play, a
		// note's own Mute mutes that one, and quantizing moved the event, or it has articulations and expression
		// points of its own. Live input is in no part, so the input transformers have none of these.
		LogicalProperties noteProperties(const Note& note, const MidiPart& part)
		{
			LogicalProperties properties = 0;
			if (note.mute || part.mute)
				properties |= propertyBit(LogicalProperty::IsMuted);
			if (note.origin)
				properties |= propertyBit(LogicalProperty::IsQuantized);
			if (!note.articulations.empty())
				properties |= propertyBit(LogicalProperty::HasArticulation);
			if (!note.expressions.empty())
				properties |= propertyBit(LogicalProperty::HasExpression);
			return properties;
		}

		LogicalProperties controllerProperties(const Controller& controller, const MidiPart& part)
		{
			LogicalProperties properties = 0;
			if (part.mute)
				properties |= propertyBit(LogicalProperty::IsMuted);
			if (controller.quantizeOrigin)
				properties |= propertyBit(LogicalProperty::IsQuantized);
			return properties;
		}

		LogicalEvent noteEvent(const Note& note, Ticks start)
		{
			LogicalEvent event;
			event.type = LogicalType::Note;
			event.channel = note.channel + 1;
			event.subtype = note.pitch;
			event.mainValue = noteOnVelocityToMidi1(note.velocity);
			event.secondaryValue = velocityToMidi1(note.releaseVelocity);
			event.position = toLogicalTicks(start + note.position);
			event.length = toLogicalTicks(note.length);
			return event;
		}

		// False for SysEx, articulations, dynamics and meta events, which the rules don't see.
		bool controllerEvent(const Controller& controller, Ticks start, LogicalEvent& event)
		{
			LogicalType type = LogicalType::Controller;
			switch (controller.type)
			{
			case ControllerType::Control:
				break;
			case ControllerType::PolyPressure:
				type = LogicalType::PolyPressure;
				break;
			case ControllerType::Program:
				type = LogicalType::Program;
				break;
			case ControllerType::ChannelPressure:
				type = LogicalType::Aftertouch;
				break;
			case ControllerType::PitchBend:
				type = LogicalType::PitchBend;
				break;
			case ControllerType::Registered:
				type = LogicalType::Registered;
				break;
			case ControllerType::Assignable:
				type = LogicalType::Assignable;
				break;
			case ControllerType::SysEx:
			case ControllerType::Articulation:
			case ControllerType::Text:
			case ControllerType::Lyrics:
			case ControllerType::Smf:
			case ControllerType::Dynamics:
				return false;
			}
			event = LogicalEvent{};
			event.channel = controller.channel + 1;
			event.position = toLogicalTicks(start + controller.position);
			setLogicalValues(type, controller.number, controller.value, event);
			return true;
		}

		Ticks positionIn(const LogicalEvent& changed, const LogicalEvent& original, Ticks old, Ticks start)
		{
			if (changed.position == original.position)
				return old;
			return std::max<Ticks>(0, fromLogicalTicks(changed.position) - start);
		}

		// Writes what the rules changed back into the note; values they left keep their full resolution.
		void writeNote(Note& note, const LogicalEvent& changed, const LogicalEvent& original, Ticks start)
		{
			note.position = positionIn(changed, original, note.position, start);
			if (changed.length != original.length)
				note.length = std::max<Ticks>(1, fromLogicalTicks(changed.length));
			note.pitch = static_cast<uint8_t>(changed.subtype);
			if (changed.mainValue != original.mainValue)
				note.velocity = velocityFromMidi1(static_cast<uint8_t>(std::max(changed.mainValue, 1)));
			note.channel = static_cast<uint8_t>(changed.channel - 1);
			if (changed.secondaryValue != original.secondaryValue)
				note.releaseVelocity = velocityFromMidi1(static_cast<uint8_t>(changed.secondaryValue));
		}

		void writeController(
			Controller& controller, const LogicalEvent& changed, const LogicalEvent& original, Ticks start)
		{
			controller.position = positionIn(changed, original, controller.position, start);
			controller.channel = static_cast<uint8_t>(changed.channel - 1);
			uint16_t number = controller.number;
			logicalValues(changed, original, number, controller.value);
			controller.number = number;
			switch (changed.type)
			{
			case LogicalType::Controller:
				controller.type = ControllerType::Control;
				break;
			case LogicalType::PolyPressure:
				controller.type = ControllerType::PolyPressure;
				break;
			case LogicalType::Program:
				controller.type = ControllerType::Program;
				break;
			case LogicalType::Aftertouch:
				controller.type = ControllerType::ChannelPressure;
				break;
			case LogicalType::PitchBend:
				controller.type = ControllerType::PitchBend;
				break;
			case LogicalType::Registered:
				controller.type = ControllerType::Registered;
				break;
			case LogicalType::Assignable:
				controller.type = ControllerType::Assignable;
				break;
			case LogicalType::Note: // not reached: parts refuse the change (applyLogical)
				break;
			}
		}

		// Where Copy and the two extracts put the parts that something was found in: one new MIDI track right below
		// the events' track for Copy and Extract to Track, or one new lane of their track for Extract to Lanes, which
		// the first part of a track that needs it makes, so that all the parts of that track go to the same place
		// (reference manual pp. 1419-1420).
		struct RulePartPlace
		{
			ObjectId track = 0; // the new track, 0 before it is made
			int lane = -1;      // the new lane, -1 before it is made
		};

		// The part that Copy and the two extracts put their events into (reference manual p. 1419): on the new MIDI
		// track that place names, or on its new lane. It lies where the part the events came from lies and is as long,
		// in that track's time base, keeps that part's settings and shows its name. Returns the new part's id.
		ObjectId newRulePart(ProjectModel& model, Project& project, CommandContext& context, LogicalFunction function,
			const MidiPart& source, const LogicalResult& result, RulePartPlace& place)
		{
			const auto run = [&model, &project, &context](const char* command, const Json& parameters)
			{ return model.runEdit(command, project, parameters, context); };
			ObjectId track = source.track;
			if (function == LogicalFunction::ExtractToLanes)
			{
				// A lane after the track's highest (#98), one for every part of the track that something was found in.
				if (place.lane < 0)
				{
					place.lane = 0;
					for (const auto& [id, part] : project.midiParts)
						if (part.track == track)
							place.lane = std::max(place.lane, part.lane + 1);
				}
			}
			else if (place.track == 0)
			{
				const Track& sourceTrack = project.trackById.at(source.track);
				const std::vector<ObjectId>& among =
					sourceTrack.parent == 0 ? project.tracks : project.trackById.at(sourceTrack.parent).children;
				Json parameters = {{"type", "midi"}, {"name", sourceTrack.name},
					{"timeBase", sourceTrack.timeBase == time::TimeBase::Musical ? "musical" : "linear"}};
				if (sourceTrack.parent != 0)
					parameters["parent"] = sourceTrack.parent;
				if (const auto at = std::find(among.begin(), among.end(), source.track); at != among.end())
					parameters["index"] = static_cast<int64_t>(at - among.begin()) + 1;
				place.track = run("track.add", parameters).at("track").at("id").get<ObjectId>();
				// The new track plays its notes as the events' track does: with the same drum map, articulation map
				// and name list.
				Json maps = {{"track", place.track}};
				if (sourceTrack.drumMap != 0)
					maps["drumMap"] = sourceTrack.drumMap;
				if (sourceTrack.articulationMap != 0)
					maps["articulationMap"] = sourceTrack.articulationMap;
				if (sourceTrack.nameList != "none")
					maps["nameList"] = sourceTrack.nameList;
				if (maps.size() > 1)
					run("track.set", maps);
			}
			track = place.track != 0 ? place.track : track;
			Json parameters = {{"track", track}, {"position", source.position.value}, {"length", source.length}};
			if (!source.name.empty())
				parameters["name"] = source.name;
			if (place.lane >= 0)
				parameters["lane"] = place.lane;
			const ObjectId part = run("midiPart.add", parameters).at("part").at("id").get<ObjectId>();
			if (!result.extractedNotes.empty())
			{
				Json notes = Json::array();
				for (const Note& note : result.extractedNotes)
				{
					Json json = toJson(note);
					json.erase("id");
					json.erase("origin");
					notes.push_back(std::move(json));
				}
				run("note.add", {{"part", part}, {"notes", std::move(notes)}});
			}
			if (!result.extractedControllers.empty())
			{
				Json controllers = Json::array();
				for (const Controller& controller : result.extractedControllers)
				{
					Json json = toJson(controller);
					json.erase("id");
					json.erase("quantizeOrigin");
					controllers.push_back(std::move(json));
				}
				run("controller.add", {{"part", part}, {"controllers", std::move(controllers)}});
			}
			// The new part plays what the part it came from plays: its transpose and velocity, its root key, its
			// global transposition, its mute and its color (reference manual pp. 414-421, 1107).
			Json settings = {{"part", part}};
			if (source.transpose != 0)
				settings["transpose"] = source.transpose;
			if (source.velocity != 0)
				settings["velocity"] = source.velocity;
			if (source.rootKey >= 0)
				settings["rootKey"] = rootKeyName(source.rootKey);
			if (source.independent)
				settings["globalTranspose"] = "independent";
			if (settings.size() > 1)
				run("midiPart.set", settings);
			if (source.mute || !source.color.empty())
			{
				Json events = {{"events", Json::array({part})}};
				if (source.mute)
					events["mute"] = true;
				if (!source.color.empty())
					events["color"] = source.color;
				run("event.set", events);
			}
			return part;
		}
	}

	LogicalResult applyLogical(const Project& project, MidiPart& part, const NoteSelection& selection,
		const LogicalRules& rules, LogicalRandom& random, const NewId& newId, LogicalPositionContext position,
		uint64_t& counter)
	{
		const Ticks start = time::toTicks(part.position, project.tempo, project.sampleRate);
		const LogicalFunction function = rules.function;
		const bool changes = function != LogicalFunction::Select;
		const bool extracts =
			function == LogicalFunction::ExtractToTrack || function == LogicalFunction::ExtractToLanes;
		const bool transforms = function == LogicalFunction::Transform || function == LogicalFunction::Insert ||
			function == LogicalFunction::InsertExclusive || makesNewPart(function);
		LogicalResult result;
		// A track loop belongs to one track's parts, so the part's own.
		setRuleTrackLoop(project, part.id, position);
		const auto found = [&rules, &position](const LogicalEvent& event)
		{ return matches(rules.filters.data(), rules.filters.size(), event, position); };
		const double longest = static_cast<double>(longestProjectTicks(project)) / g_ticksPerLogicalTick;
		// Where Move to Cursor moves positions to (reference manual p. 1422): the transport's cursor, in ticks of 480
		// to a quarter note, as the rules see positions. A context without the project's maps has it at the start.
		const double cursor = position.tempo != nullptr
			? toLogicalTicks(project.tempo.toTicks(std::llround(position.cursor), project.sampleRate))
			: 0.0;
		// Whether the event stays, after changing it if it is found. Positions and lengths stop at the longest project.
		const auto apply = [&](bool isFound, LogicalEvent& event)
		{
			if (!isFound)
				return function != LogicalFunction::InsertExclusive;
			if (function == LogicalFunction::Delete)
				return false;
			if (!transforms)
				return true;
			const bool kept = transform(rules.actions.data(), rules.actions.size(), event, random, cursor);
			event.position = std::min(event.position, longest);
			event.length = std::min(event.length, longest);
			return kept;
		};
		// In parts, notes don't turn into other events or the other way round, and registered or assignable controllers
		// only into each other: such an event stays as it is, and insert adds no copy of it.
		const auto refused = [](const LogicalEvent& changed, const LogicalEvent& original)
		{
			return (changed.type == LogicalType::Note) != (original.type == LogicalType::Note) ||
				isParameterType(changed.type) != isParameterType(original.type);
		};

		std::vector<Note> added;
		for (auto it = part.notes.begin(); it != part.notes.end();)
		{
			Note& note = it->second;
			if (!selection.contains(note.id))
			{
				++it;
				continue;
			}
			LogicalEvent original = noteEvent(note, start);
			original.properties = noteProperties(note, part);
			// Its place in the run, which a last event line reads, is the events this call tests so far.
			original.counter = ++counter;
			const bool isFound = found(original);
			if (isFound)
				result.notes.insert(note.id);
			if (!changes || (!isFound && function != LogicalFunction::InsertExclusive))
			{
				++it;
				continue;
			}
			LogicalEvent changed = original;
			const bool keep = apply(isFound, changed);
			if (refused(changed, original))
			{
				++it;
				continue;
			}
			if (function == LogicalFunction::Insert)
			{
				if (keep)
				{
					Note copy = note;
					copy.id = newId();
					copy.origin.reset();
					writeNote(copy, changed, original, start);
					added.push_back(copy);
				}
				++it;
				continue;
			}
			if (makesNewPart(function))
			{
				if (keep)
				{
					Note copy = note;
					copy.origin.reset();
					writeNote(copy, changed, original, start);
					result.extractedNotes.push_back(copy);
				}
				if (extracts)
				{
					it = part.notes.erase(it);
					continue;
				}
				++it;
				continue;
			}
			if (!keep)
			{
				it = part.notes.erase(it);
				continue;
			}
			writeNote(note, changed, original, start);
			++it;
		}
		for (const Note& note : added)
			part.notes[note.id] = note;

		if (!selection.all())
			return result;
		std::vector<Controller> copies;
		for (auto it = part.controllers.begin(); it != part.controllers.end();)
		{
			Controller& controller = it->second;
			LogicalEvent original;
			if (!controllerEvent(controller, start, original))
			{
				++it;
				continue;
			}
			original.properties = controllerProperties(controller, part);
			original.counter = ++counter;
			const bool isFound = found(original);
			if (isFound)
				result.controllers.insert(controller.id);
			if (!changes || (!isFound && function != LogicalFunction::InsertExclusive))
			{
				++it;
				continue;
			}
			LogicalEvent changed = original;
			const bool keep = apply(isFound, changed);
			if (refused(changed, original))
			{
				++it;
				continue;
			}
			if (function == LogicalFunction::Insert)
			{
				if (keep)
				{
					Controller copy = controller;
					copy.id = newId();
					writeController(copy, changed, original, start);
					copies.push_back(copy);
				}
				++it;
				continue;
			}
			if (makesNewPart(function))
			{
				if (keep)
				{
					Controller copy = controller;
					writeController(copy, changed, original, start);
					result.extractedControllers.push_back(copy);
				}
				if (extracts)
				{
					it = part.controllers.erase(it);
					continue;
				}
				++it;
				continue;
			}
			if (!keep)
			{
				it = part.controllers.erase(it);
				continue;
			}
			writeController(controller, changed, original, start);
			++it;
		}
		for (const Controller& controller : copies)
			part.controllers[controller.id] = controller;
		return result;
	}

	const settings::Format& logicalPresetsFormat()
	{
		static const settings::Format format{"midi-rule-presets", 1,
			{{std::string(g_presetsKey), "The user's rule editor and input transformer presets.",
				Json{{"type", "array"}}, Json::array()}},
			{}};
		return format;
	}

	void registerLogicalCommands(ProjectModel& model, Engine& engine)
	{
		const auto presets = std::make_shared<PresetLibrary>(
			RulePresetKind<LogicalPreset>{std::string(g_presetsKey), &logicalPresetsFormat(), "MIDI rule preset",
				"midiRules.presetsChanged", &factoryLogicalPresets(),
				[](const LogicalRules& rules) { return toJson(rules); }, logicalRulesFromJson, "rules"},
			engine.settingsDirectory());
		const Json idSchema = {{"type", "integer"}};
		const Json stringSchema = {{"type", "string"}};
		const Json ids = arraySchema(idSchema);
		const Json rulesSchema = logicalRulesSchema();
		const std::string rulesText =
			" rules: filters, each {open, target, condition, parameter1, parameter2, close, join, timeBase} (target "
			"position, length, subtype, mainValue, channel, type, secondaryValue, property or lastEvent; condition "
			"equal, unequal, bigger, biggerOrEqual, less, lessOrEqual, insideRange, outsideRange, insideBarRange, "
			"outsideBarRange, beforeCursor, beyondCursor, insideCycle, outsideCycle, insideTrackLoop, "
			"exactlyMatchingCycle, insideSelectedMarker, noteIsEqualTo, propertyIsSet, propertyIsNotSet or "
			"everyOther; open and close brackets 0 to 3, which must match and nest at most 3 deep; join and or or to "
			"the next line, and binding more tightly than or). The conditions from insideBarRange to "
			"insideSelectedMarker are for the position only: the bar ranges test how deep into its bar the event lies, "
			"parameter1 and parameter2, both included, and the others where it lies by the transport: before or "
			"beyond the cursor, inside or outside the locators, inside the track loop of its part's track, where the "
			"cycle starts and ends (exactlyMatchingCycle), or inside the cycle marker that marker names "
			"(insideSelectedMarker). A line whose target is property has propertyIsSet or propertyIsNotSet, and "
			"names the event's property in parameter1: isMuted (an event of a muted part, or a note's own Mute, "
			"doesn't play), isQuantized (quantizing moved it), hasArticulation (a note has an attribute of its "
			"track's articulation map) or hasExpression (a note has note expression points). The rule editor reads "
			"them out of the part an event is in, and live input is in no part, so the input transformers have none "
			"of these and take no property line. A last event line's condition is everyOther, whose parameter1 is "
			"eventCounter (the events the call tests, counted from 1 in the order it finds them: part by part and, "
			"in a part, its notes and then its controllers) and whose parameter2 is x: it finds every x-th of them. "
			"A line whose target is a position or a length has a timeBase, "
			"ticks (the default) or seconds, samples and frames, that its parameter1 and parameter2 are in; a length "
			"there is the element's end less its start, so a tempo change in between counts. function "
			"(delete, transform, insert, insertExclusive, copy, extractToTrack, extractToLanes or select) and actions, "
			"each {target, "
			"operation, parameter1, parameter2} (operation add, subtract, multiplyBy, divideBy, roundBy, setRandom, "
			"setFixed, setRelativeRandom, useSubtype, useMainValue, mirror, transposeToScale, addLength or "
			"moveToCursor, which sets a position to the transport's cursor), applied in "
			"order. Values are MIDI 1.0's (registered and assignable controllers' 14-bit ones: 0 to 16383), channels "
			"1 to 16, positions and lengths in ticks of 480 to a quarter note from the project's start; the type's "
			"parameter1 is note, polyPressure, controller, program, aftertouch, pitchBend, registered or assignable, "
			"and transposeToScale's parameter2 a scale type, its parameter1 the root (0 is C). Subtype and main value "
			"are a note's pitch and velocity, poly pressure's pitch and pressure, a controller's number and value, a "
			"program change's program, aftertouch's pressure (subtype), pitch bend's low and high 7 bits and a "
			"registered or assignable controller's parameter number and value, each 0 to 16383; in parts such "
			"controllers turn only into each other, and live input has none (an input transformer leaves an event "
			"that a rule would turn into one as it is); the secondary value is a note's note-off velocity. preset "
			"names a preset instead of rules.";
		const Json targetProperties = {{"parts", ids}, {"notes", ids}, {"rules", rulesSchema}, {"preset", stringSchema},
			{"seed", idSchema}, {"marker", idSchema}};

		model.addEdit(engine,
			{"midi.applyRules", 1,
				"Applies rule editor rules to the notes of MIDI parts (all of them, or those in notes) and, "
				"without notes, to their controllers, registered and assignable controllers, pressure, pitch bend and "
				"program changes (not SysEx): delete "
				"removes the events the filters find, transform changes them by the actions, insert adds changed "
				"copies, insertExclusive changes them and removes the others, copy leaves them where they are and puts "
				"changed copies into a new part on a new MIDI track, and extractToTrack and extractToLanes change them "
				"and move them to a new part on a new MIDI track or on a new lane of their part's track (reference "
				"manual pp. 1419-1420): one new track or lane takes every part of one track that something was found "
				"in, and each new part lies where its part does, is as long, and has its name and its settings "
				"(transpose, velocity, root key, global transposition, mute and color), the new track its track's drum "
				"map, articulation map and name list. Pitches leaving 0 to 127 delete notes, "
				"velocities stay from 1 to 127, events don't move before their part's start and notes don't turn "
				"into other events or the other way round (such events stay as they are). Positions and lengths stop "
				"at the "
				"longest project. seed makes the random operations repeatable; without it each call gives new random "
				"values." +
					rulesText +
					" marker names the cycle marker that insideSelectedMarker tests, if any. Use "
					"midi.findByRules for select. Returns the parts it changed, how many events "
					"it found, and the parts it added for copy and the extracts.",
				objectSchema(targetProperties, {"parts"}),
				{{"type", "object"}, {"properties", {{"parts", ids}, {"found", idSchema}, {"added", ids}}},
					{"required", {"parts", "found", "added"}}},
				false},
			"Rule editor",
			[presets, &model](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const LogicalRules rules = rulesOf(*presets, parameters);
				require(rules.function != LogicalFunction::Select, "midi.findByRules selects");
				const std::vector<MidiPart*> parts = partsOf(project, parameters);
				const NoteSelection selection = selectionOf(parts, parameters);
				const LogicalPositionContext position = rulePositionContext(
					project, context.call("transport.get"), parameters.value("marker", ObjectId{0}));
				LogicalRandom random{
					parameters.contains("seed") ? parameters.at("seed").get<uint64_t>() : nextLogicalSeed()};
				Json changed = Json::array();
				Json added = Json::array();
				size_t found = 0;
				// The events the rules test, from 1, which a last event line reads: the run counts them over every
				// part it goes through.
				uint64_t counter = 0;
				// The parts of one track that something was found in go to one new track or lane.
				std::map<ObjectId, RulePartPlace> places;
				for (MidiPart* part : parts)
				{
					const MidiPart before = *part;
					const LogicalResult result = applyLogical(
						project, *part, selection, rules, random, [&project] { return project.newId(); }, position,
						counter);
					found += result.notes.size() + result.controllers.size();
					if (makesNewPart(rules.function) &&
						(!result.extractedNotes.empty() || !result.extractedControllers.empty()))
						added.push_back(
							newRulePart(model, project, context, rules.function, *part, result, places[before.track]));
					if (part->notes != before.notes || part->controllers != before.controllers)
					{
						changed.push_back(part->id);
						context.emit("midiPart.changed", {{"part", toJson(*part)}});
					}
				}
				return Json{{"parts", std::move(changed)}, {"found", found}, {"added", std::move(added)}};
			});
		model.addEdit(engine,
			{"midi.findByRules", 1,
				"Finds the events of MIDI parts that rule editor rules' filters find, as the select function "
				"does, and changes nothing: the notes (all of them, or of those in notes) and, without notes, the "
				"controllers, registered and assignable controllers, pressure, pitch bend and program changes." +
					rulesText +
					" marker names the cycle marker that insideSelectedMarker tests, if any. Returns "
					"the notes and controllers found, by id.",
				objectSchema(targetProperties, {"parts"}),
				{{"type", "object"}, {"properties", {{"notes", ids}, {"controllers", ids}}},
					{"required", {"notes", "controllers"}}},
				true},
			"",
			[presets](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				LogicalRules rules = rulesOf(*presets, parameters);
				rules.function = LogicalFunction::Select;
				// Select changes nothing.
				const std::vector<MidiPart*> parts = partsOf(project, parameters);
				const NoteSelection selection = selectionOf(parts, parameters);
				const LogicalPositionContext position = rulePositionContext(
					project, context.call("transport.get"), parameters.value("marker", ObjectId{0}));
				LogicalRandom random;
				Json notes = Json::array();
				Json controllers = Json::array();
				uint64_t counter = 0;
				for (MidiPart* part : parts)
				{
					const LogicalResult result = applyLogical(
						project, *part, selection, rules, random, [&project] { return project.newId(); }, position,
						counter);
					for (const ObjectId id : result.notes)
						notes.push_back(id);
					for (const ObjectId id : result.controllers)
						controllers.push_back(id);
				}
				return Json{{"notes", std::move(notes)}, {"controllers", std::move(controllers)}};
			});
		model.addEdit(engine,
			{"midi.setInputTransformer", 1,
				"Sets the project input transformer's modules, which the MIDI and instrument tracks whose input "
				"transformer is in project mode (channel.set inputTransformer) apply to what their MIDI input "
				"plays: modules, an array of at most four, each {on, rules} with what changes (the first given "
				"changes module 1, and so on). The modules that are on apply in order, before the track plays and "
				"records; their functions are delete (which filters events out), transform, insert and "
				"insertExclusive. Live events have no position or length and no event counter, so rules for those "
				"are refused." +
					rulesText.substr(0, rulesText.find(" preset names")) +
					" Returns the modules, as project.get has them in inputTransformer.",
				objectSchema({{"modules", {{"type", "array"}}}}, {"modules"}),
				{{"type", "object"}, {"properties", {{"modules", {{"type", "array"}}}}}, {"required", {"modules"}}},
				false},
			"Change project input transformer",
			[](Project& project, CommandContext& context)
			{
				try
				{
					project.inputTransformer =
						inputTransformerModulesFromJson(context.parameters().at("modules"), project.inputTransformer);
				}
				catch (const std::invalid_argument& error)
				{
					throw CommandError(error.what());
				}
				const Json modules = toJson(project.inputTransformer);
				context.emit("project.inputTransformerChanged", {{"modules", modules}});
				return Json{{"modules", modules}};
			});

		engine.registerCommand(
			{"midiRules.presets", 1,
				"The rule editor and input transformer presets: the factory presets, named by category (such as "
				"\"Delete/Short notes\" and \"Transform/Octave up\"), and the user's, each with its rules as "
				"midi.applyRules takes them. The user's presets are kept in the settings folder, so they come back "
				"when GNUbase starts again: file is where (null if they are kept in memory only), readOnly whether "
				"changes are saved, and problems what was wrong with it, such as presets that this GNUbase can't "
				"read and skips; they stay in the file.",
				objectSchema({}),
				{{"type", "object"},
					{"properties",
						{{"presets", {{"type", "array"}}}, {"file", {{"type", {"string", "null"}}}},
							{"readOnly", {{"type", "boolean"}}}, {"problems", {{"type", "array"}}}}},
					{"required", {"presets", "file", "readOnly", "problems"}}},
				true},
			[presets](CommandContext&) { return presets->toJson(); });
		engine.registerCommand(
			{"midiRules.savePreset", 1,
				"Saves rules (as midi.applyRules takes them) as a MIDI rule preset named name, replacing the user's "
				"preset of that name. Factory presets can't be replaced. Presets belong to the user, not to the "
				"project: they are saved in the settings folder. midiRules.presetsChanged announces the user's "
				"presets' names.",
				objectSchema({{"name", stringSchema}, {"rules", rulesSchema}}, {"name", "rules"}),
				{{"type", "object"}, {"properties", {{"preset", {{"type", "object"}}}}}, {"required", {"preset"}}},
				false},
			[presets](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				LogicalPreset preset{parameters.at("name").get<std::string>(), {}};
				try
				{
					preset.rules = logicalRulesFromJson(parameters.at("rules"));
				}
				catch (const std::invalid_argument& error)
				{
					throw CommandError(error.what());
				}
				presets->save(preset);
				presets->announce(context);
				return Json{{"preset", presets->presetJson(preset, false)}};
			});
		engine.registerCommand({"midiRules.removePreset", 1,
								   "Removes one of the user's MIDI rule presets, and the presets of that name that "
								   "this GNUbase can't read (see midiRules.presets).",
								   objectSchema({{"name", stringSchema}}, {"name"}), Json::object(), false},
			[presets](CommandContext& context)
			{
				presets->remove(context.parameters().at("name").get<std::string>());
				presets->announce(context);
				return Json::object();
			});
	}
}
