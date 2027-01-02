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
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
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

		// One event of a run, with where it lies, in the order the events sound (docs/features/midi-rules.md).
		struct RuleEvent
		{
			MidiPart* part = nullptr;
			ObjectId id = 0;
			bool note = true;
			Ticks position = 0;  // from the project's start
			int pitch = 0;       // a note's, which orders the notes that start together
			size_t track = 0;    // the place of the event's track in the track list
			Ticks partStart = 0; // where the event's part starts, which orders two parts of one track
		};

		// The events the rules test in the order they sound (docs/features/midi-rules.md): notes by position, then
		// pitch, then id, and controllers by position, then id, the two merged by position, a note before a controller
		// that starts where it does; and over the parts, by position, then by the place of the event's track in the
		// track list, then by the position and id of the part it is in, then in the part's own order. The notes of the
		// selection, and the controllers the rules see when the selection takes them all, which a last event line
		// counts.
		std::vector<RuleEvent> timeOrder(
			const Project& project, const std::vector<MidiPart*>& parts, const NoteSelection& selection)
		{
			const std::vector<ObjectId> tracks = project.trackOrder();
			std::vector<RuleEvent> order;
			for (MidiPart* part : parts)
			{
				const auto place = std::find(tracks.begin(), tracks.end(), part->track);
				const size_t track = static_cast<size_t>(place - tracks.begin());
				const Ticks start = time::toTicks(part->position, project.tempo, project.sampleRate);
				std::vector<RuleEvent> notes;
				std::vector<RuleEvent> controllers;
				for (const auto& [id, note] : part->notes)
					if (selection.contains(id))
						notes.push_back({part, id, true, start + note.position, note.pitch, track, start});
				if (selection.all())
					for (const auto& [id, controller] : part->controllers)
					{
						LogicalEvent seen;
						if (controllerEvent(controller, start, seen))
							controllers.push_back({part, id, false, start + controller.position, 0, track, start});
					}
				std::sort(notes.begin(), notes.end(), [](const RuleEvent& a, const RuleEvent& b)
					{ return std::tie(a.position, a.pitch, a.id) < std::tie(b.position, b.pitch, b.id); });
				std::sort(controllers.begin(), controllers.end(), [](const RuleEvent& a, const RuleEvent& b)
					{ return std::tie(a.position, a.id) < std::tie(b.position, b.id); });
				std::merge(notes.begin(), notes.end(), controllers.begin(), controllers.end(),
					std::back_inserter(order),
					[](const RuleEvent& a, const RuleEvent& b) { return a.position < b.position; });
			}
			// Two parts of one track that have an event at the same position go by their own position, then their id,
			// so that the count doesn't depend on the order the call names the parts in.
			std::stable_sort(order.begin(), order.end(),
				[](const RuleEvent& a, const RuleEvent& b)
				{
					if (a.position != b.position)
						return a.position < b.position;
					if (a.track != b.track)
						return a.track < b.track;
					if (a.partStart != b.partStart)
						return a.partStart < b.partStart;
					return a.part->id < b.part->id;
				});
			return order;
		}

		// One run of the rules over the parts a command names (reference manual pp. 1411-1422): the events go through
		// it in the parts' own order, or in the order they sound when a last event line counts them
		// (docs/features/midi-rules.md), and it keeps what it did to each part.
		class RuleApplier
		{
		public:
			// Whether an event stays in its part, goes, or is one the rules don't see.
			enum class Outcome : uint8_t
			{
				Stays,
				Goes,
				Unseen, // SysEx, articulations, dynamics and meta events, which the rules don't see
			};

			RuleApplier(const Project& project, const NoteSelection& selection, const LogicalRules& rules,
				LogicalRandom& random, const NewId& newId, LogicalPositionContext position, LogicalCounters* counters)
				: m_project(project), m_selection(selection), m_rules(rules), m_random(random), m_newId(newId),
				  m_position(position), m_counters(counters), m_function(rules.function),
				  m_changes(rules.function != LogicalFunction::Select),
				  m_extracts(rules.function == LogicalFunction::ExtractToTrack ||
					  rules.function == LogicalFunction::ExtractToLanes),
				  m_transforms(rules.function == LogicalFunction::Transform ||
					  rules.function == LogicalFunction::Insert || rules.function == LogicalFunction::InsertExclusive ||
					  makesNewPart(rules.function)),
				  m_longest(static_cast<double>(longestProjectTicks(project)) / g_ticksPerLogicalTick),
				  m_cursor(position.tempo != nullptr
						  ? toLogicalTicks(project.tempo.toTicks(std::llround(position.cursor), project.sampleRate))
						  : 0.0)
			{
			}

			// Every part's events in the part's own order.
			void applyParts(const std::vector<MidiPart*>& parts)
			{
				for (MidiPart* part : parts)
				{
					enter(*part);
					for (auto it = part->notes.begin(); it != part->notes.end();)
					{
						if (!m_selection.contains(it->first))
						{
							++it;
							continue;
						}
						if (applyNote(*part, it->second) == Outcome::Goes)
							it = part->notes.erase(it);
						else
							++it;
					}
					if (!m_selection.all())
						continue;
					for (auto it = part->controllers.begin(); it != part->controllers.end();)
					{
						if (applyController(*part, it->second) == Outcome::Goes)
							it = part->controllers.erase(it);
						else
							++it;
					}
				}
			}

			// The events in the order they sound, over every part.
			void applyInOrder(const std::vector<RuleEvent>& order)
			{
				for (const RuleEvent& event : order)
				{
					MidiPart& part = *event.part;
					enter(part);
					if (event.note)
					{
						const auto found = part.notes.find(event.id);
						if (found == part.notes.end())
							continue;
						if (applyNote(part, found->second) == Outcome::Goes)
							part.notes.erase(found);
					}
					else
					{
						const auto found = part.controllers.find(event.id);
						if (found == part.controllers.end())
							continue;
						if (applyController(part, found->second) == Outcome::Goes)
							part.controllers.erase(found);
					}
				}
			}

			// Insert's copies, once every event of the run has gone through, so that no rules test them.
			void finish()
			{
				for (auto& [id, notes] : m_added)
					for (const Note& note : notes)
						m_parts.at(id)->notes[note.id] = note;
				for (auto& [id, controllers] : m_copies)
					for (const Controller& controller : controllers)
						m_parts.at(id)->controllers[controller.id] = controller;
			}

			// What the rules found or took out of a part, and whether it changed.
			LogicalResult resultOf(ObjectId part) const
			{
				const auto found = m_results.find(part);
				return found == m_results.end() ? LogicalResult{} : found->second;
			}

		private:
			// The part's start and its track's loop, which the rules' positions read, once for each part.
			void enter(MidiPart& part)
			{
				if (m_entered && m_part == part.id)
					return;
				m_entered = true;
				m_part = part.id;
				m_parts[part.id] = &part;
				m_start = time::toTicks(part.position, m_project.tempo, m_project.sampleRate);
				// A track loop belongs to one track's parts, so the part's own.
				setRuleTrackLoop(m_project, part.id, m_position);
			}

			LogicalResult& resultOf(MidiPart& part) { return m_results[part.id]; }

			bool found(const LogicalEvent& event)
			{
				return matches(m_rules.filters.data(), m_rules.filters.size(), event, m_position, m_counters);
			}

			// Whether the event stays, after changing it if it is found. Positions and lengths stop at the longest
			// project.
			bool apply(bool isFound, LogicalEvent& event)
			{
				if (!isFound)
					return m_function != LogicalFunction::InsertExclusive;
				if (m_function == LogicalFunction::Delete)
					return false;
				if (!m_transforms)
					return true;
				const bool kept = transform(m_rules.actions.data(), m_rules.actions.size(), event, m_random, m_cursor);
				event.position = std::min(event.position, m_longest);
				event.length = std::min(event.length, m_longest);
				return kept;
			}

			// In parts, notes don't turn into other events or the other way round, and registered or assignable
			// controllers only into each other: such an event stays as it is, and insert adds no copy of it.
			static bool refused(const LogicalEvent& changed, const LogicalEvent& original)
			{
				return (changed.type == LogicalType::Note) != (original.type == LogicalType::Note) ||
					isParameterType(changed.type) != isParameterType(original.type);
			}

			Outcome applyNote(MidiPart& part, Note& note)
			{
				LogicalEvent original = noteEvent(note, m_start);
				original.properties = noteProperties(note, part);
				const bool isFound = found(original);
				if (isFound)
					resultOf(part).notes.insert(note.id);
				if (!m_changes || (!isFound && m_function != LogicalFunction::InsertExclusive))
					return Outcome::Stays;
				LogicalEvent changed = original;
				const bool keep = apply(isFound, changed);
				if (refused(changed, original))
					return Outcome::Stays;
				if (m_function == LogicalFunction::Insert)
				{
					if (keep)
					{
						Note copy = note;
						copy.id = m_newId();
						copy.origin.reset();
						writeNote(copy, changed, original, m_start);
						m_added[part.id].push_back(copy);
					}
					return Outcome::Stays;
				}
				if (makesNewPart(m_function))
				{
					if (keep)
					{
						Note copy = note;
						copy.origin.reset();
						writeNote(copy, changed, original, m_start);
						resultOf(part).extractedNotes.push_back(copy);
					}
					return m_extracts ? Outcome::Goes : Outcome::Stays;
				}
				if (!keep)
					return Outcome::Goes;
				writeNote(note, changed, original, m_start);
				return Outcome::Stays;
			}

			Outcome applyController(MidiPart& part, Controller& controller)
			{
				LogicalEvent original;
				if (!controllerEvent(controller, m_start, original))
					return Outcome::Unseen;
				original.properties = controllerProperties(controller, part);
				const bool isFound = found(original);
				if (isFound)
					resultOf(part).controllers.insert(controller.id);
				if (!m_changes || (!isFound && m_function != LogicalFunction::InsertExclusive))
					return Outcome::Stays;
				LogicalEvent changed = original;
				const bool keep = apply(isFound, changed);
				if (refused(changed, original))
					return Outcome::Stays;
				if (m_function == LogicalFunction::Insert)
				{
					if (keep)
					{
						Controller copy = controller;
						copy.id = m_newId();
						writeController(copy, changed, original, m_start);
						m_copies[part.id].push_back(copy);
					}
					return Outcome::Stays;
				}
				if (makesNewPart(m_function))
				{
					if (keep)
					{
						Controller copy = controller;
						writeController(copy, changed, original, m_start);
						resultOf(part).extractedControllers.push_back(copy);
					}
					return m_extracts ? Outcome::Goes : Outcome::Stays;
				}
				if (!keep)
					return Outcome::Goes;
				writeController(controller, changed, original, m_start);
				return Outcome::Stays;
			}

			const Project& m_project;
			const NoteSelection& m_selection;
			const LogicalRules& m_rules;
			LogicalRandom& m_random;
			const NewId& m_newId;
			LogicalPositionContext m_position;
			LogicalCounters* const m_counters;
			const LogicalFunction m_function;
			const bool m_changes;
			const bool m_extracts;
			const bool m_transforms;
			const double m_longest;
			const double m_cursor;
			Ticks m_start = 0; // the part being applied, its start in project ticks
			ObjectId m_part = 0;
			bool m_entered = false;
			std::map<ObjectId, MidiPart*> m_parts;
			std::map<ObjectId, LogicalResult> m_results;
			std::map<ObjectId, std::vector<Note>> m_added;
			std::map<ObjectId, std::vector<Controller>> m_copies;
		};
	}

	// Whether the rules count the events, which only a last event line does: then the parts' events go in the order
	// they sound, and a rule without one costs nothing more.
	bool countsEvents(const LogicalRules& rules)
	{
		return std::any_of(rules.filters.begin(), rules.filters.end(),
			[](const FilterLine& line) { return line.target == LogicalTarget::LastEvent; });
	}

	std::vector<LogicalResult> applyLogical(const Project& project, const std::vector<MidiPart*>& parts,
		const NoteSelection& selection, const LogicalRules& rules, LogicalRandom& random, const NewId& newId,
		LogicalPositionContext position, LogicalCounters* counters)
	{
		RuleApplier applier(project, selection, rules, random, newId, position, counters);
		if (counters != nullptr)
			applier.applyInOrder(timeOrder(project, parts, selection));
		else
			applier.applyParts(parts);
		applier.finish();
		std::vector<LogicalResult> results;
		results.reserve(parts.size());
		for (const MidiPart* part : parts)
			results.push_back(applier.resultOf(part->id));
		return results;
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
			"eventCounter and whose parameter2 is x: it finds every x-th of the events that reach the line. Each last "
			"event line has a counter of its own, counting the events that come to it, from 1, in the order they "
			"sound over every part the call names (by position, then by the place of the event's track in the track "
			"list, then by the position and id of the part it is in, then in the part's own order, where notes go by "
			"position, pitch and id and controllers by position and id, and a note comes before a controller that "
			"starts where it does): the lines before it in its And "
			"group let an event through or stop it, the lines being read from left to right, so Type is Note and then "
			"every 2nd event is every second note over any number of parts, while a last event line before Type is "
			"Note counts the controllers too. In an Or each side counts on its own, and a side after an Or is read "
			"even when the one before it holds. "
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
				// A last event line counts the events that reach it, which the run goes through in the order they
				// sound over every part: only then does the run order them, and the other rules cost nothing more.
				std::optional<LogicalCounters> counters;
				if (countsEvents(rules))
					counters.emplace(rules.filters.size());
				// The parts as the rules find them, which the parts they changed are the others of.
				std::vector<MidiPart> before;
				before.reserve(parts.size());
				for (const MidiPart* part : parts)
					before.push_back(*part);
				const std::vector<LogicalResult> results = applyLogical(
					project, parts, selection, rules, random, [&project] { return project.newId(); }, position,
					counters ? &*counters : nullptr);
				// The parts of one track that something was found in go to one new track or lane.
				std::map<ObjectId, RulePartPlace> places;
				for (size_t index = 0; index < parts.size(); ++index)
				{
					const MidiPart& part = *parts[index];
					const LogicalResult& result = results[index];
					found += result.notes.size() + result.controllers.size();
					if (makesNewPart(rules.function) &&
						(!result.extractedNotes.empty() || !result.extractedControllers.empty()))
						added.push_back(
							newRulePart(model, project, context, rules.function, part, result, places[part.track]));
					if (part.notes != before[index].notes || part.controllers != before[index].controllers)
					{
						changed.push_back(part.id);
						context.emit("midiPart.changed", {{"part", toJson(part)}});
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
				// A last event line counts the events that reach it, over the parts together, as midi.applyRules
				// does.
				std::optional<LogicalCounters> counters;
				if (countsEvents(rules))
					counters.emplace(rules.filters.size());
				const std::vector<LogicalResult> results = applyLogical(
					project, parts, selection, rules, random, [&project] { return project.newId(); }, position,
					counters ? &*counters : nullptr);
				for (const LogicalResult& result : results)
				{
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
				"insertExclusive. Live events have no position or length, so rules with those are refused. Its last "
				"event lines count from when the modules are published, each with a counter of its own: switching a "
				"module off and on, or changing the modules, starts them again." +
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
