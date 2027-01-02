// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/functioncommands.h"

#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/midi/devices.h"
#include "engine/midi/drummaps.h"
#include "engine/midi/functions.h"
#include "engine/midi/quantizesettings.h"
#include "engine/midi/trackloop.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::midi
{
	namespace
	{
		using time::Ticks;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		void requireRange(int64_t value, int64_t min, int64_t max, const std::string& name)
		{
			require(
				value >= min && value <= max, name + " must be " + std::to_string(min) + " to " + std::to_string(max));
		}

		Json enumSchema(const std::vector<std::string>& values)
		{
			return {{"type", "string"}, {"enum", values}};
		}

		uint16_t velocity(const Json& parameters, const char* key)
		{
			const double value = parameters.at(key).get<double>();
			require(value >= 0.0 && value <= 1.0, std::string(key) + " must be 0 to 1");
			return static_cast<uint16_t>(std::lround(value * g_maxVelocity));
		}

		Ticks positiveTicks(const Json& parameters, const char* key)
		{
			const auto value = parameters.at(key).get<Ticks>();
			require(value > 0, std::string(key) + " must be positive");
			return value;
		}

		// The project gives a function the tempo and new ids.
		using PartFunction = std::function<void(Project& project, MidiPart& part, const NoteSelection& selection)>;
		using Prepare = std::function<PartFunction(const Json& parameters)>;

		// Checks the parameters, runs the function on every part and announces the parts it changed. A note function
		// leaves pattern events out, as they play their pattern's steps, not their notes; their controllers play.
		Json runOnParts(Project& project, CommandContext& context, const Prepare& prepare, bool notes)
		{
			const Json& parameters = context.parameters();
			const std::vector<MidiPart*> parts = partsOf(project, parameters);
			const NoteSelection selection = selectionOf(parts, parameters);
			const PartFunction function = prepare(parameters);
			Json changed = Json::array();
			for (MidiPart* part : parts)
			{
				if (notes && part->pattern != 0)
					continue;
				const MidiPart before = *part;
				function(project, *part, selection);
				if (part->notes != before.notes || part->controllers != before.controllers)
				{
					changed.push_back(part->id);
					context.emit("midiPart.changed", {{"part", toJson(*part)}});
				}
			}
			return {{"parts", changed}};
		}

		// Gives the tracks that a part-making function added the color new tracks get (newTrackColor), announces what
		// the function changed and returns it.
		Json announce(Project& project, const PartChanges& changes, CommandContext& context)
		{
			for (const ObjectId id : changes.tracks)
			{
				Track& track = project.trackById.at(id);
				const std::vector<ObjectId>& siblings =
					track.parent == 0 ? project.tracks : project.trackById.at(track.parent).children;
				const auto index =
					static_cast<size_t>(std::find(siblings.begin(), siblings.end(), id) - siblings.begin());
				track.color = newTrackColor(project, track.parent, index, context);
				context.emit(
					"track.added", {{"track", toJson(track)}, {"channel", toJson(project.channels.at(track.channel))}});
			}
			for (const ObjectId id : changes.removedParts)
				context.emit("midiPart.removed", {{"part", id}});
			for (const ObjectId id : changes.changedParts)
				context.emit("midiPart.changed", {{"part", toJson(project.midiParts.at(id))}});
			for (const ObjectId id : changes.addedParts)
				context.emit("midiPart.added", {{"part", toJson(project.midiParts.at(id))}});
			return {{"tracks", changes.tracks}, {"parts", changes.addedParts}, {"changedParts", changes.changedParts},
				{"removedParts", changes.removedParts}};
		}

		const Track& noteTrack(const Project& project, ObjectId id, const std::string& name)
		{
			const auto found = project.trackById.find(id);
			require(found != project.trackById.end(), "no track " + std::to_string(id));
			require(found->second.type == TrackType::Midi || found->second.type == TrackType::Instrument,
				name + " must be a MIDI or instrument track");
			return found->second;
		}

		Scale scaleOf(const Json& value, const std::string& name)
		{
			requireRange(value.at("root").get<int64_t>(), 0, 11, name + ".root");
			const std::optional<ScaleType> type = scaleTypeFromName(value.at("type").get<std::string>());
			if (!type.has_value())
				throw CommandError(name + ".type is not a scale type");
			return {value.at("root").get<int>(), *type};
		}

		PartFunction prepareTranspose(const Json& parameters)
		{
			TransposeSettings settings;
			settings.semitones = parameters.value("semitones", 0);
			requireRange(settings.semitones, -127, 127, "semitones");
			require(parameters.contains("fromScale") == parameters.contains("toScale"),
				"fromScale and toScale go together");
			if (parameters.contains("fromScale"))
			{
				settings.from = scaleOf(parameters.at("fromScale"), "fromScale");
				settings.to = scaleOf(parameters.at("toScale"), "toScale");
			}
			require(parameters.contains("lowest") == parameters.contains("highest"), "lowest and highest go together");
			if (parameters.contains("lowest"))
			{
				settings.keepInRange = true;
				settings.lowest = parameters.at("lowest").get<int>();
				settings.highest = parameters.at("highest").get<int>();
				requireRange(settings.lowest, 0, 127, "lowest");
				requireRange(settings.highest, 0, 127, "highest");
				require(settings.lowest <= settings.highest, "lowest must not be above highest");
			}
			return [settings](Project&, MidiPart& part, const NoteSelection& selection)
			{ transpose(part, selection, settings); };
		}

		PartFunction prepareDeleteNotes(const Json& parameters)
		{
			DeleteNotesSettings settings;
			require(parameters.contains("minimumLength") || parameters.contains("minimumVelocity"),
				"minimumLength or minimumVelocity is required");
			if (parameters.contains("minimumLength"))
				settings.minimumLength = positiveTicks(parameters, "minimumLength");
			if (parameters.contains("minimumVelocity"))
				settings.minimumVelocity = velocity(parameters, "minimumVelocity");
			settings.both = parameters.value("removeWhen", std::string("either")) == "both";
			return [settings](Project&, MidiPart& part, const NoteSelection& selection)
			{ deleteNotes(part, selection, settings); };
		}

		Json runMerge(Project& project, CommandContext& context, const Engine& engine)
		{
			const Json& parameters = context.parameters();
			MergeSettings settings;
			settings.start = parameters.at("start").get<time::Samples>();
			settings.end = parameters.at("end").get<time::Samples>();
			require(settings.start >= 0, "start must not be negative");
			require(settings.end > settings.start, "end must be after start");
			settings.midiDeviceOutputs = deviceOutputs(engine.setting("midi.devices"));
			for (const ObjectId id : parameters.value("tracks", std::vector<ObjectId>{}))
			{
				noteTrack(project, id, "track " + std::to_string(id));
				settings.tracks.push_back(id);
			}
			if (settings.tracks.empty())
			{
				settings.tracks = playingTracks(project, settings.midiDeviceOutputs);
				require(!settings.tracks.empty(), "no MIDI or instrument track plays");
			}
			settings.destination = parameters.value("destination", ObjectId{0});
			if (settings.destination != 0)
				noteTrack(project, settings.destination, "destination");
			settings.eraseDestination = parameters.value("eraseDestination", false);
			settings.includeChase = parameters.value("includeChase", false);
			settings.includeInserts = parameters.value("includeInserts", false);
			settings.includeSends = parameters.value("includeSends", false);
			settings.name = parameters.value("name", std::string());
			return announce(project, merge(project, settings), context);
		}

		Json runFreezeModifiers(Project& project, CommandContext& context)
		{
			PartChanges changes;
			std::set<ObjectId> tracks;
			for (const ObjectId id : context.parameters().at("tracks").get<std::vector<ObjectId>>())
			{
				noteTrack(project, id, "track " + std::to_string(id));
				const Track& track = project.trackById.at(id);
				require(tracks.insert(id).second, "track " + std::to_string(id) + " is named twice");
				require(!track.frozen, track.name + " is frozen: unfreeze it to freeze its MIDI modifiers");
			}
			require(!tracks.empty(), "tracks must name at least one track");
			for (const ObjectId id : tracks)
			{
				const Channel& channel = project.channels.at(project.trackById.at(id).channel);
				const Json before = toJson(channel);
				const PartChanges frozen = freezeModifiers(project, id);
				changes.changedParts.insert(
					changes.changedParts.end(), frozen.changedParts.begin(), frozen.changedParts.end());
				if (Json after = toJson(channel); after != before)
					context.emit("channel.changed", {{"channel", std::move(after)}});
			}
			return announce(project, changes, context);
		}

		Json runDissolve(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			std::vector<ObjectId> ids;
			for (const MidiPart* part : partsOf(project, parameters))
				ids.push_back(part->id);
			const DissolveBy by =
				parameters.at("by").get<std::string>() == "pitch" ? DissolveBy::Pitch : DissolveBy::Channel;
			const DissolveTo to =
				parameters.value("to", std::string("tracks")) == "lanes" ? DissolveTo::Lanes : DissolveTo::Tracks;
			const bool optimize = parameters.value("optimize", false);
			require(!optimize || to == DissolveTo::Tracks, "optimize works with to tracks only");
			return announce(project, dissolve(project, ids, by, optimize, to), context);
		}

		Json runBounce(Project& project, CommandContext& context)
		{
			std::vector<ObjectId> ids;
			ObjectId track = 0;
			for (const MidiPart* part : partsOf(project, context.parameters()))
			{
				require(track == 0 || part->track == track, "the parts must be on one track");
				track = part->track;
				ids.push_back(part->id);
			}
			return announce(project, bounce(project, ids), context);
		}

		Json runExtractAutomation(Project& project, CommandContext& context)
		{
			std::vector<ObjectId> ids;
			for (const MidiPart* part : partsOf(project, context.parameters()))
				ids.push_back(part->id);
			const AutomationChanges changes = extractAutomation(project, ids);
			for (const ObjectId id : changes.changedParts)
				context.emit("midiPart.changed", {{"part", toJson(project.midiParts.at(id))}});
			for (const ObjectId id : changes.addedLanes)
				context.emit("automationLane.added", {{"lane", toJson(project.automation.at(id))}});
			for (const ObjectId id : changes.changedLanes)
				context.emit("automationLane.changed", {{"lane", toJson(project.automation.at(id))}});
			return {
				{"parts", changes.changedParts}, {"lanes", changes.addedLanes}, {"changedLanes", changes.changedLanes}};
		}

		PartFunction prepareVelocity(const Json& parameters)
		{
			VelocitySettings settings;
			const std::string type = parameters.at("type").get<std::string>();
			const auto number = [&parameters](const char* key, double min, double max)
			{
				require(parameters.contains(key), std::string(key) + " is required");
				const double value = parameters.at(key).get<double>();
				require(value >= min && value <= max,
					std::string(key) + " must be " + std::to_string(static_cast<int>(min)) + " to " +
						std::to_string(static_cast<int>(max)));
				return value;
			};
			if (type == "add")
			{
				settings.type = VelocityChange::Add;
				settings.amount = number("amount", -1.0, 1.0);
			}
			else if (type == "compress")
			{
				settings.type = VelocityChange::Compress;
				settings.ratio = number("ratio", 0.0, 3.0);
			}
			else if (type == "limit")
			{
				settings.type = VelocityChange::Limit;
				settings.lower = number("lower", 0.0, 1.0);
				settings.upper = number("upper", 0.0, 1.0);
				require(settings.lower <= settings.upper, "lower must not be above upper");
			}
			else if (type == "fixed")
			{
				settings.type = VelocityChange::Fixed;
				settings.amount = number("amount", 0.0, 1.0);
			}
			else
			{
				settings.type = VelocityChange::Variance;
				settings.variance = number("variance", 0.0, 1.0);
			}
			return [settings](Project&, MidiPart& part, const NoteSelection& selection)
			{ changeVelocities(part, selection, settings); };
		}

		PartFunction prepareStrum(const Json& parameters)
		{
			StrumSettings settings;
			const Json& spacing = parameters.at("spacing");
			const char* message =
				"spacing must be a note value such as 1/16, 1/8T or 1/8., or a positive number of ticks";
			if (spacing.is_string())
			{
				const std::optional<NoteValue> value = noteValueFromString(spacing.get<std::string>());
				if (!value)
					throw CommandError(message);
				settings.spacing = value->ticks();
			}
			else
			{
				settings.spacing = spacing.get<Ticks>();
				require(settings.spacing > 0, message);
			}
			const std::string direction = parameters.value("direction", std::string("up"));
			require(direction == "up" || direction == "down" || direction == "alternating",
				"direction must be up, down or alternating");
			if (direction == "down")
				settings.direction = StrumDirection::Down;
			else if (direction == "alternating")
				settings.direction = StrumDirection::Alternating;
			else
				settings.direction = StrumDirection::Up;
			const double random = parameters.value("random", 0.0);
			require(random >= 0.0 && random <= 1.0, "random must be 0 to 1");
			settings.random = random;
			if (parameters.contains("minimumLength"))
				settings.minimumLength = positiveTicks(parameters, "minimumLength");
			settings.window = parameters.value("window", Ticks{time::g_ticksPerQuarter / 480});
			require(settings.window >= 0, "window must not be negative");
			settings.seed = parameters.value("seed", uint64_t{0});
			return [settings](Project&, MidiPart& part, const NoteSelection& selection)
			{ strum(part, selection, settings); };
		}

		Json runStretch(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<MidiPart*> parts = partsOf(project, parameters);
			const NoteSelection selection = selectionOf(parts, parameters);
			std::set<ObjectId> controllers;
			for (const ObjectId id : parameters.value("controllers", std::vector<ObjectId>{}))
			{
				require(std::any_of(parts.begin(), parts.end(),
							[id](const MidiPart* part) { return part->controllers.count(id) != 0; }),
					"no controller " + std::to_string(id) + " in the MIDI parts");
				controllers.insert(id);
			}
			require(
				parameters.contains("factor") != parameters.contains("length"), "one of factor or length is required");
			StretchSpan span{std::numeric_limits<Ticks>::max(), std::numeric_limits<Ticks>::min(), 0, 0,
				parameters.value("curve", 0.0)};
			require(span.curve >= -1.0 && span.curve <= 1.0, "curve must be -1 to 1");
			// The span of the selected notes, in project ticks; pattern events play their pattern, not their notes.
			const auto startOf = [&project](const MidiPart& part)
			{ return time::toTicks(part.position, project.tempo, project.sampleRate); };
			for (const MidiPart* part : parts)
				for (const auto& [id, note] : part->notes)
					if (part->pattern == 0 && selection.contains(id))
					{
						span.from = std::min(span.from, startOf(*part) + note.position);
						span.to = std::max(span.to, startOf(*part) + note.position + note.length);
					}
			if (span.from >= span.to)
				return {{"parts", Json::array()}};
			const double factor = parameters.value("factor", 1.0);
			require(factor > 0.0, "factor must be positive");
			const Ticks length = parameters.contains("length")
				? positiveTicks(parameters, "length")
				: std::max<Ticks>(std::llround(static_cast<double>(span.to - span.from) * factor), 1);
			const bool end = parameters.value("anchor", std::string("start")) == "end";
			span.newFrom = end ? span.to - length : span.from;
			span.newTo = span.newFrom + length;
			for (const MidiPart* part : parts)
				for (const auto& [id, note] : part->notes)
					require(part->pattern != 0 || !selection.contains(id) ||
							span.at(startOf(*part) + note.position) >= startOf(*part),
						"the stretch would move note " + std::to_string(id) + " before its part's start");
			Json changed = Json::array();
			for (MidiPart* part : parts)
			{
				if (part->pattern != 0)
					continue;
				const MidiPart before = *part;
				stretch(*part, startOf(*part), selection, controllers, span);
				if (part->notes != before.notes || part->controllers != before.controllers)
				{
					changed.push_back(part->id);
					context.emit("midiPart.changed", {{"part", toJson(*part)}});
				}
			}
			return {{"parts", changed}};
		}

		struct PartCommand
		{
			const char* name;
			const char* action;
			const char* description;
			Json properties;                   // besides parts and notes
			std::vector<std::string> required; // besides parts
			bool notes;                        // takes a note selection
			Prepare prepare;
			bool patterns = true; // without notes: changes the controllers of pattern events
		};
	}

	Json objectSchema(Json properties, const std::vector<std::string>& required)
	{
		return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
			{"additionalProperties", false}};
	}

	Json arraySchema(Json items)
	{
		return {{"type", "array"}, {"items", std::move(items)}};
	}

	std::vector<MidiPart*> partsOf(Project& project, const Json& parameters)
	{
		const auto ids = parameters.at("parts").get<std::vector<ObjectId>>();
		require(!ids.empty(), "parts must name at least one MIDI part");
		std::vector<MidiPart*> parts;
		for (const ObjectId id : ids)
		{
			const auto found = project.midiParts.find(id);
			require(found != project.midiParts.end(), "no MIDI part " + std::to_string(id));
			require(std::find(parts.begin(), parts.end(), &found->second) == parts.end(),
				"MIDI part " + std::to_string(id) + " is named twice");
			parts.push_back(&found->second);
		}
		return parts;
	}

	NoteSelection selectionOf(const std::vector<MidiPart*>& parts, const Json& parameters)
	{
		if (!parameters.contains("notes"))
			return {};
		std::set<ObjectId> notes;
		for (const ObjectId id : parameters.at("notes").get<std::vector<ObjectId>>())
		{
			require(std::any_of(
						parts.begin(), parts.end(), [id](const MidiPart* part) { return part->notes.count(id) != 0; }),
				"no note " + std::to_string(id) + " in the MIDI parts");
			notes.insert(id);
		}
		return NoteSelection(std::move(notes));
	}

	void registerFunctionCommands(ProjectModel& model, Engine& engine)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json integerSchema = {{"type", "integer"}};
		const Json numberSchema = {{"type", "number"}};
		const Json booleanSchema = {{"type", "boolean"}};
		const Json scale = objectSchema({{"root", integerSchema}, {"type", {{"type", "string"}}}}, {"root", "type"});
		const Json partsResult = {
			{"type", "object"}, {"properties", {{"parts", arraySchema(idSchema)}}}, {"required", {"parts"}}};
		const char* const selection = " notes limits it to these notes of the parts.";

		const std::vector<PartCommand> commands = {
			{"midi.transpose", "Transpose",
				"Transposes the notes of MIDI parts by semitones (-127 to 127). fromScale and toScale (a root 0-11, 0 "
				"is C, and a scale type, as midi.scales lists them) correct the notes from one scale to another: a "
				"note moves from its degree "
				"in fromScale to the same degree in toScale, and notes outside fromScale, or all of them when the "
				"scales have a different number of degrees, go to the closest note of toScale. lowest and highest "
				"(0-127) keep notes in range: a note that leaves it moves by octaves into it, or to the limit it "
				"crossed if no octave fits. Notes stay within 0-127 by octaves. Poly pressure follows when no notes "
				"are given.",
				{{"semitones", integerSchema}, {"fromScale", scale}, {"toScale", scale}, {"lowest", integerSchema},
					{"highest", integerSchema}},
				{}, true, prepareTranspose},
			{"midi.legato", "Legato",
				"Extends notes to the start of the next note on their MIDI channel, plus overlap in ticks (negative: "
				"a gap; default 0). With betweenSelected, to the next of the given notes. The last notes keep their "
				"length.",
				{{"overlap", integerSchema}, {"betweenSelected", booleanSchema}}, {}, true,
				[](const Json& parameters) -> PartFunction
				{
					const Ticks overlap = parameters.value("overlap", Ticks{0});
					const bool between = parameters.value("betweenSelected", false);
					return [=](Project&, MidiPart& part, const NoteSelection& notes)
					{ legato(part, notes, overlap, between); };
				}},
			{"midi.fixLengths", "Fixed lengths", "Sets the length of notes, in ticks.", {{"length", integerSchema}},
				{"length"}, true,
				[](const Json& parameters) -> PartFunction
				{
					const Ticks length = positiveTicks(parameters, "length");
					return [=](Project&, MidiPart& part, const NoteSelection& notes)
					{ fixLengths(part, notes, length); };
				}},
			{"midi.fixVelocities", "Fixed velocities", "Sets the velocity of notes, 0-1.", {{"velocity", numberSchema}},
				{"velocity"}, true,
				[](const Json& parameters) -> PartFunction
				{
					const uint16_t value = velocity(parameters, "velocity");
					return [=](Project&, MidiPart& part, const NoteSelection& notes)
					{ fixVelocities(part, notes, value); };
				}},
			{"midi.velocity", "Velocity",
				"Changes the velocity of notes (0-1) by type: add adds amount (-1 to 1); compress multiplies by ratio "
				"(0 to 3), below 1 compressing the differences between velocities, above 1 expanding them; limit "
				"keeps velocities from lower to upper (0-1); fixed sets them to amount (0-1); variance lowers each "
				"note by a random part of its velocity, up to variance (0-1), the same part for a note each time. "
				"Velocities stay within 0-1.",
				{{"type", enumSchema({"add", "compress", "limit", "fixed", "variance"})}, {"amount", numberSchema},
					{"ratio", numberSchema}, {"lower", numberSchema}, {"upper", numberSchema},
					{"variance", numberSchema}},
				{"type"}, true, prepareVelocity},
			{"midi.pedalToNoteLength", "Sustain pedal to note length",
				"Extends notes that end while the sustain pedal (controller 64) on their channel is down to where it "
				"is released (the part's end if never), but not past the next note of the same pitch, and removes "
				"the sustain pedal events of their channels.",
				Json::object(), {}, true,
				[](const Json&) -> PartFunction
				{
					return [](Project& project, MidiPart& part, const NoteSelection& notes)
					{ pedalToNoteLength(part, notes, lengthInTicks(project, part)); };
				}},
			{"midi.deleteOverlaps", "Delete overlaps",
				"Shortens notes so that none still sounds when the next one on its channel starts: in mode mono the "
				"next one of the same pitch, in mode poly of any pitch. Notes that start together don't overlap.",
				{{"mode", enumSchema({"mono", "poly"})}}, {"mode"}, true,
				[](const Json& parameters) -> PartFunction
				{
					const OverlapMode mode =
						parameters.at("mode").get<std::string>() == "poly" ? OverlapMode::Poly : OverlapMode::Mono;
					return [=](Project&, MidiPart& part, const NoteSelection& notes)
					{ deleteOverlaps(part, notes, mode); };
				}},
			{"midi.deleteDoubles", "Delete doubles",
				"Of notes with the same pitch, channel and position, keeps the longest (the first added on a tie).",
				Json::object(), {}, true, [](const Json&) -> PartFunction
				{ return [](Project&, MidiPart& part, const NoteSelection& notes) { deleteDoubles(part, notes); }; }},
			{"midi.repeatLoop", "Repeat loop",
				"Repeat Loop (reference manual p. 1123): repeats the events from start to end, project ticks such as "
				"editor.get's trackLoopStart and trackLoopEnd, up to the part's end, in place of those after end. The "
				"parts must end after end.",
				{{"start", integerSchema}, {"end", integerSchema}}, {"start", "end"}, false,
				[](const Json& parameters) -> PartFunction
				{
					const auto start = parameters.at("start").get<Ticks>();
					const auto end = parameters.at("end").get<Ticks>();
					if (start < 0 || end - start < g_minTrackLoop)
						throw CommandError(
							"the loop must be at least " + std::to_string(g_minTrackLoop) + " ticks long");
					return [=](Project& project, MidiPart& part, const NoteSelection&)
					{
						if (part.pattern != 0) // it plays its pattern's steps, which go on by themselves
							return;
						const Ticks from = time::toTicks(part.position, project.tempo, project.sampleRate);
						const Ticks length = lengthInTicks(project, part);
						if (from + length <= end)
							throw CommandError("MIDI part " + std::to_string(part.id) + " ends before the loop does");
						MidiPart filled = repeatedLoop(part, start - from, end - from, length);
						std::map<ObjectId, ObjectId> newIds; // the repeated notes', which controllers can follow
						part.notes.clear();
						for (auto& [id, note] : filled.notes)
						{
							if (id > g_lastEventId)
								note.id = newIds[id] = project.newId();
							part.notes[note.id] = std::move(note);
						}
						part.controllers.clear();
						for (auto& [id, controller] : filled.controllers)
						{
							if (id > g_lastEventId)
								controller.id = project.newId();
							followNote(controller, newIds);
							part.controllers[controller.id] = std::move(controller);
						}
					};
				},
				false},
			{"midi.oNoteConversion", "O-Note conversion",
				"O-Note Conversion (reference manual p. 1240): gives the notes of a track with a drum map their "
				"sound's O-note as their pitch (drumMap.set), so that they play the same sounds without the map. "
				"Notes of tracks without one stay.",
				Json::object(), {}, true,
				[](const Json&) -> PartFunction
				{
					return [](Project& project, MidiPart& part, const NoteSelection& notes)
					{
						if (const DrumMap* map = drumMapOf(project, part.track))
							for (auto& entry : part.notes)
								if (notes.contains(entry.first))
									entry.second.pitch = map->sounds.at(entry.second.pitch).oNote;
					};
				}},
			{"noteExpression.trim", "Trim note expression",
				"Trim Note Expression to Note Length (reference manual p. 1314): removes each note's expression points "
				"at "
				"or after its end, and, for a note with a release phase, at or after that phase's end, so that points "
				"that never play go; the note's other points stay.",
				Json::object(), {}, true,
				[](const Json&) -> PartFunction
				{
					return [](Project&, MidiPart& part, const NoteSelection& selection)
					{
						for (auto& [id, note] : part.notes)
						{
							if (!selection.contains(id))
								continue;
							const Ticks end = note.length + note.releaseLength;
							note.expressions.erase(
								std::remove_if(note.expressions.begin(), note.expressions.end(),
									[end](const ExpressionPoint& point) { return point.position >= end; }),
								note.expressions.end());
						}
					};
				}},
			{"noteExpression.remove", "Remove note expression",
				"Remove Note Expression (reference manual p. 1314): removes all expression points of the notes of the "
				"MIDI parts in parts, or of the notes named in notes.",
				Json::object(), {}, true,
				[](const Json&) -> PartFunction
				{
					return [](Project&, MidiPart& part, const NoteSelection& selection)
					{
						for (auto& [id, note] : part.notes)
							if (selection.contains(id))
								note.expressions.clear();
					};
				}},
			{"midi.deleteControllers", "Delete controllers",
				"Removes control changes, pitch bend, channel and poly pressure; program changes and SysEx stay.",
				Json::object(), {}, false, [](const Json&) -> PartFunction
				{ return [](Project&, MidiPart& part, const NoteSelection&) { deleteControllers(part); }; }},
			{"midi.deleteContinuousControllers", "Delete continuous controllers",
				"Removes the control changes of continuous controllers. Bank select, data entry, the switches 64-69 "
				"(such as the sustain pedal), data increment and decrement, NRPN, RPN and channel mode messages "
				"stay.",
				Json::object(), {}, false, [](const Json&) -> PartFunction
				{ return [](Project&, MidiPart& part, const NoteSelection&) { deleteContinuousControllers(part); }; }},
			{"midi.deleteNotes", "Delete notes",
				"Deletes notes shorter than minimumLength (ticks) or softer than minimumVelocity (0-1); at least one "
				"is required. removeWhen both deletes only notes below both minimums (default: either).",
				{{"minimumLength", integerSchema}, {"minimumVelocity", numberSchema},
					{"removeWhen", enumSchema({"either", "both"})}},
				{}, true, prepareDeleteNotes},
			{"midi.restrictPolyphony", "Restrict polyphony",
				"Shortens notes so that at most voices (1 or more) sound at once on each MIDI channel: a new note ends "
				"the one that started first, the lowest of notes that started together. A note that would lose its "
				"whole length is deleted.",
				{{"voices", integerSchema}}, {"voices"}, true,
				[](const Json& parameters) -> PartFunction
				{
					const int voices = parameters.at("voices").get<int>();
					require(voices >= 1, "voices must be at least 1");
					return [=](Project&, MidiPart& part, const NoteSelection& notes)
					{ restrictPolyphony(part, notes, voices); };
				}},
			{"midi.thinOut", "Thin out data",
				"Thins out continuous controllers, pitch bend and pressure, per controller and channel: removes events "
				"that repeat the value before them, and events closer than minimumDistance ticks (default a 64th note) "
				"to the event kept before them, unless the curve turns there, the next event is at least "
				"minimumDistance away or it is the last one. Bank select, data entry, the switches 64-69, NRPN, RPN "
				"and channel mode messages stay, like program changes and SysEx.",
				{{"minimumDistance", integerSchema}}, {}, false,
				[](const Json& parameters) -> PartFunction
				{
					const Ticks distance = parameters.contains("minimumDistance")
						? positiveTicks(parameters, "minimumDistance")
						: time::g_ticksPerQuarter / 16;
					return [=](Project&, MidiPart& part, const NoteSelection&) { thinOut(part, distance); };
				}},
			{"midi.reverse", "Reverse",
				"Reverses the order in which notes start, keeping their lengths: the last one starts where the first "
				"one started. Without notes, controllers with a value that holds (continuous controllers, the "
				"switches 64-69, pitch bend and pressure) play their values backwards, each held as long as before, "
				"and return to their last value where the range ends, or on the part's last tick if the range "
				"reaches its end; program changes, SysEx, bank select, data entry, NRPN, RPN and channel mode "
				"messages stay in place.",
				Json::object(), {}, true,
				[](const Json&) -> PartFunction
				{
					return [](Project& project, MidiPart& part, const NoteSelection& notes)
					{ reverse(part, notes, lengthInTicks(project, part), [&project] { return project.newId(); }); };
				}},
			{"midi.invert", "Invert",
				"Mirrors notes in time: each one starts where its mirror image ends. Without notes, controllers with a "
				"value that holds (continuous controllers, the switches 64-69, pitch bend and pressure) play their "
				"values backwards, each held as long as before, and return to their last value where the range ends, "
				"or on the part's last tick if the range reaches its end; program changes, SysEx, bank select, data "
				"entry, NRPN, RPN and channel mode messages stay in place.",
				Json::object(), {}, true,
				[](const Json&) -> PartFunction
				{
					return [](Project& project, MidiPart& part, const NoteSelection& notes)
					{ invert(part, notes, lengthInTicks(project, part), [&project] { return project.newId(); }); };
				}},
			{"midi.strum", "Strum",
				"Spreads the notes of each chord in time, so that a block chord sounds strummed. A chord is the notes "
				"that start within window ticks (default one tick of 480 to a quarter note) of the first of them, on "
				"one MIDI channel; single notes stay where they are. spacing (required) is the time between "
				"successive notes of a chord: a note value such as 1/16, or a positive number of ticks. The notes' "
				"starts move by their rank in the chord times spacing, and their ends stay, so a strummed chord still "
				"ends together; a note that would end up shorter than minimumLength ticks (default 1) keeps that "
				"minimum. direction up (the default) starts at the lowest note of each chord, down at the highest, "
				"alternating one chord up and the next down, in the order the chords start. random (0 to 1, default "
				"0) adds up to that part of spacing to each note's offset, drawn from seed (an integer, default 0: "
				"the part's and the notes' ids), so the same seed gives the same result. Results are in ticks, "
				"whatever the tempo, sample rate or block size.",
				{{"spacing", {{"type", {"string", "integer"}}}},
					{"direction", enumSchema({"up", "down", "alternating"})}, {"random", numberSchema},
					{"minimumLength", integerSchema}, {"window", integerSchema}, {"seed", integerSchema}},
				{"spacing"}, true, prepareStrum},
		};

		for (const PartCommand& command : commands)
		{
			Json properties = command.properties;
			properties["parts"] = arraySchema(idSchema);
			if (command.notes)
				properties["notes"] = arraySchema(idSchema);
			std::vector<std::string> required = command.required;
			required.insert(required.begin(), "parts");
			std::string description = command.description;
			description += command.notes ? " Works on the MIDI parts in parts;" + std::string(selection)
										 : " Works on the MIDI parts in parts.";
			description += command.notes || !command.patterns
				? " Pattern events (pattern.add), which play their pattern's steps, stay as they are."
				: " Pattern events (pattern.add) play their own controllers too, and the function changes them.";
			description += " Returns the parts it changed.";
			model.addEdit(engine,
				{command.name, 1, description, objectSchema(std::move(properties), required), partsResult, false},
				command.action,
				[prepare = command.prepare, notes = command.notes](Project& project, CommandContext& context)
				{ return runOnParts(project, context, prepare, notes); });
		}

		const Json ids = arraySchema(idSchema);
		const Json changesResult = {{"type", "object"},
			{"properties", {{"tracks", ids}, {"parts", ids}, {"changedParts", ids}, {"removedParts", ids}}},
			{"required", {"tracks", "parts", "changedParts", "removedParts"}}};
		const std::string returns = " Returns the tracks it added, the parts it added (parts), changed and removed.";
		model.addEdit(engine,
			{"midi.merge", 1,
				"Merges the notes and controllers that start between start and end (project samples, like the "
				"locators, compared in samples as playback does) on the MIDI and instrument tracks in tracks into a "
				"new part on the destination track from start, or from the first merged event if that is earlier, to "
				"end, named "
				"name (default: the track's name). Without tracks, the MIDI and instrument tracks that play, by "
				"playback's rules: neither their channel nor one it plays into is muted, silenced by a solo or on a "
				"disabled track, their output leads to a bus, or a MIDI track plays to a MIDI output port, its own or "
				"its MIDI device's output (sends aren't followed); it refuses if none does. Muted parts are left "
				"out. Notes keep their "
				"length, cut where their part ends, and get their parts' transpose and velocity as playback applies "
				"them, after their tracks' drum maps and the chord track, so they are written as played; a destination "
				"with a drum map or following the chord track gets a pitch that plays them, or if none does what "
				"played, "
				"which it then maps. Notes and controllers are written on the MIDI channel they played on: a drum "
				"sound's own, else their track's MIDI channel (channel.set midiChannel), else their own; a "
				"destination set to a MIDI channel plays every channel on it, so there they keep their own. The new "
				"part gets the root key and Global Transpose setting (midiPart.set "
				"rootKey and globalTranspose) the parts its notes come from share, or, when they differ, the project "
				"root key and follow; each note is written as it played, with its part's global transpose, less the "
				"new part's where it lands, so that it keeps the pitch it played with. A part that follows global "
				"transpose plays its transpose in the sum that Keep Transpose in Octave Range (transpose.setTrack "
				"keepInOctave) folds, so that what goes into a note can differ from the part's transpose. "
				"includeInserts also plays their tracks' MIDI modifiers into them (channel.set "
				"modifiers, with the random values playback draws, their note ranges on the pitch that plays, before "
				"the new part's global transpose comes off), leaving out notes they filter out or move out of the "
				"range; without it the modifiers stay on the track and play after the stored pitch, so only the "
				"difference of the two global transposes goes into a note. includeInserts also plays the notes of each "
				"track through its MIDI insert effects below the divider (channel.set midiInserts), and includeSends "
				"through each of its MIDI send effects (midiSends), before the modifiers and the inserts with pre, "
				"else after them, adding what they play; a send to another instrument track only where that track "
				"plays, and without includeInserts the sends get the notes without the modifiers. The effects run "
				"from the first note in the range on, with the slots' values and the tempo map, so that they play the "
				"same every time, with the notes' per-note expression played into them as the sequencer sends it. What "
				"they play is written as it played, with the expression that reaches each note and the attributes of "
				"the note whose note-on played it, less the new part's global transpose, or as "
				"it played in an Independent part of its own where that takes a pitch beyond 0-127; the own notes of "
				"a track whose notes no insert plays are written as those of a track without effects. What a part's "
				"notes can't hold stays on a "
				"new part of its own: a pitch that plays and that the new part's global transpose or the part's "
				"transpose takes beyond 0-127 (with includeInserts in an Independent part as it played, without in a "
				"part with the part's transpose and root key and Global Transpose setting, where the destination's "
				"modifiers bring it back; one they don't plays nowhere and is left out), and without includeInserts "
				"the part's velocity where the destination's modifiers compress the velocity first. The notes' play "
				"probability and velocity variance are applied as note.apply applies them: a note playback leaves out "
				"is left out, the others get the velocity playback varies them to. The first new part, with the "
				"controllers, is on the first lane: the one with the "
				"shared setting, else the one of the earliest source part; the others, in the order of their earliest "
				"source parts and with the articulation events only, on new lanes below the destination's parts; a "
				"part of its own that no note goes into is left out. "
				"Without destination a new MIDI track is added at the end, routed "
				"to the instrument of the first track merged, with the articulation map of the first merged track "
				"that has one and the color track.add gives tracks without one. eraseDestination first removes the "
				"destination's parts "
				"that lie between start and end, and the events of its other parts that start there, which leave "
				"their shared copies for it: their notes get new ids, so play probability, velocity variance and "
				"random MIDI modifier values draw anew. includeChase "
				"adds the last value of every controller and program before start at the new part's start. Either way "
				"the new part starts with the directions of the tracks' articulation maps in effect at start, and "
				"each part that starts after start with a reset of each group of its track's map in which a direction "
				"is in effect there, so that the notes play the same sound slots; every new part gets these, as "
				"playback resolves directions per part. The directions of several tracks "
				"with maps share the new part's one lane, so they can't all keep their slots: one track's direction "
				"also selects the other tracks' slots, and a reset where another track's part starts ends it." +
					returns,
				objectSchema({{"start", integerSchema}, {"end", integerSchema}, {"tracks", ids},
								 {"destination", idSchema}, {"eraseDestination", booleanSchema},
								 {"includeChase", booleanSchema}, {"includeInserts", booleanSchema},
								 {"includeSends", booleanSchema}, {"name", {{"type", "string"}}}},
					{"start", "end"}),
				changesResult, false},
			"Merge MIDI in loop",
			[&engine](Project& project, CommandContext& context) { return runMerge(project, context, engine); });
		model.addEdit(engine,
			{"midi.dissolve", 1,
				"Dissolves MIDI parts by MIDI channel or by pitch (by: channel or pitch): for each channel or pitch "
				"found in the parts of a track, the events of that channel or pitch are copied into parts at the same "
				"place, and the parts are muted. to tracks (the default) puts them on a new MIDI track after the "
				"track, named after it and the channel or pitch (middle C, 60, is C3) and routed to the same "
				"instrument; to lanes on a new lane of the track, below the lanes its parts are on, named after the "
				"part and the channel or pitch. Events of no channel or pitch (SysEx by channel, everything but notes "
				"and poly pressure by pitch) go with the first new part of their part; a part with nothing to "
				"separate stays as it is. New parts keep the part's mute, transpose, velocity, root key, Global "
				"Transpose setting and color; their events get new "
				"ids, so play probability and velocity variance draw anew. New tracks get the color track.add gives "
				"tracks without one and the track's MIDI modifiers "
				"(channel.set modifiers), so that the new parts play as the part did, and a MIDI channel: by "
				"channel each the channel it holds, on which it plays even where the track was set to one channel, "
				"by pitch the track's (channel.set midiChannel). optimize (to tracks only) "
				"shortens the new "
				"parts to the bars their events play in." +
					returns,
				objectSchema({{"parts", ids}, {"by", enumSchema({"channel", "pitch"})}, {"optimize", booleanSchema},
								 {"to", enumSchema({"tracks", "lanes"})}},
					{"parts", "by"}),
				changesResult, false},
			"Dissolve part", runDissolve);
		model.addEdit(engine,
			{"midi.bounce", 1,
				"Bounces MIDI parts on one track into one part, or one for each setting the notes can't hold (below), "
				"from the first one's start to the last one's end, named after the first and with its color, on the "
				"lowest lane they are on, with the root key and Global Transpose setting (midiPart.set) the parts with "
				"notes share, or, "
				"when they "
				"differ, the project root key and follow. Muted parts are removed and add nothing. Events keep their "
				"time; notes are cut where their part ended. The parts' transpose, their difference in global "
				"transpose and their velocity go into the notes as playback applies them, so that each keeps the "
				"pitch it played with; a note that plays nowhere, also with the global transpose and the track's MIDI "
				"modifiers' transpose and random pitch, stays transposed where the track's drum map or chord track "
				"make of that what they make of the note, a pitch beyond 0-127 is left out, and otherwise its part "
				"keeps the transpose. A part whose notes can't hold this (a pitch beyond 0-127 that plays, or one the "
				"track's "
				"drum map or chord track following, which map a note before the transpose and the global "
				"transposition, plays differently) keeps its root key and Global Transpose setting, with its "
				"transpose in the notes if they hold that, else on the part. A part that follows global transpose "
				"plays its transpose in the sum that Keep Transpose in Octave Range (transpose.setTrack keepInOctave) "
				"folds, so that what goes into a note can differ from the part's transpose. A part whose notes can't "
				"hold its velocity (which playback adds after the track's MIDI modifiers compress the notes' "
				"velocities and "
				"after a note's velocity variance) keeps it. Each setting makes a part of its own, on a lane where "
				"neither another new part nor a part that stays overlaps it. The copied notes get new ids, so play "
				"probability, velocity variance and the track's random MIDI modifier values draw anew." +
					returns,
				objectSchema({{"parts", ids}}, {"parts"}), changesResult, false},
			"Bounce MIDI", runBounce);
		model.addEdit(engine,
			{"midi.freezeModifiers", 1,
				"Freezes the MIDI modifiers of MIDI and instrument tracks: writes what their parts play into the "
				"parts' "
				"notes and controllers and sets back what played it, so that the parts sound the same, but for these "
				"cases: the inserts play with their slots' values, not their automation, MIDI sends with Pre get "
				"the frozen notes from then on, not the unmodified ones, a note on a track that follows the chord "
				"track can play another pitch where no stored pitch gives the old one, as after a delay across a chord "
				"change, and notes that a negative delay holds at the project's start all play with the last direction "
				"and dynamics event held there. What it writes is what the "
				"tracks' MIDI modifiers (channel.set modifiers, with the random values playback draws), their MIDI "
				"insert effects below the divider (midiInserts), which are switched off, their program and bank, which "
				"become a program change at the start of the first part that plays unless it plays one there on that "
				"channel, their delay (channel.set delay), the parts' transpose "
				"and velocity, and the notes' play probability and velocity variance. With a delay the parts move "
				"along with their events, not to before the project's start, and a part gets longer where notes that a "
				"negative delay holds there, or what the inserts play, would end past it; the delay of a layered "
				"instrument's layer stays, as the notes it "
				"plays are its source's. Notes and controllers are "
				"written as midi.merge writes them with includeInserts, with new ids; the parts keep their root keys "
				"and Global Transpose settings, but one whose transposed notes don't fit 0-127 becomes Independent. A "
				"pattern event becomes an ordinary part and a shared copy leaves its copies. Muted parts are frozen "
				"too and stay muted. Bypassed "
				"modifiers and inserts, MIDI sends and parts that play as they are stay as they are, and events that "
				"don't play, as they lie outside their part, are muted on a track with inserts or play a muted sound "
				"of the drum map, stay unchanged." +
					returns,
				objectSchema({{"tracks", ids}}, {"tracks"}), changesResult, false},
			"Freeze MIDI modifiers", runFreezeModifiers);
		model.addEdit(engine,
			{"midi.extractAutomation", 1,
				"Moves the continuous controllers of MIDI parts (as midi.deleteContinuousControllers takes them) into "
				"controller automation lanes of their tracks, one per controller and MIDI channel: each event becomes "
				"a step point where it plays, its value 0 to 1. A lane the track already has loses its points in the "
				"part's range first, except those an earlier part of the call added, and reads from then on. A shared "
				"copy leaves its copies, which keep their controllers; all its events get new ids, so the play "
				"probability, velocity variance and random MIDI modifier values of its notes draw anew. Pitch bend, "
				"pressure, switches "
				"such as the sustain pedal, events past a part's "
				"end and muted parts stay. Returns the parts it changed, the lanes it added (lanes) and the lanes it "
				"changed.",
				objectSchema({{"parts", ids}}, {"parts"}),
				{{"type", "object"}, {"properties", {{"parts", ids}, {"lanes", ids}, {"changedLanes", ids}}},
					{"required", {"parts", "lanes", "changedLanes"}}},
				false},
			"Extract MIDI automation", runExtractAutomation);
		model.addEdit(engine,
			{"midi.stretch", 1,
				"Stretches the notes of the MIDI parts in parts, or those in notes, as a whole (Sizing Applies Time "
				"Stretch and MIDI > Functions > Stretch, #1856): their span, from the first one's start to the last "
				"one's end in project ticks, gets length ticks or factor (above 0) times as long, from its start or "
				"with anchor end from its end; one of length and factor is required. The notes' starts and ends, their "
				"expression points and the controllers in the span move with it: those in controllers, or without "
				"notes every one of the parts. curve (-1 to 1, default 0: linear) bends the stretch: above 0 a "
				"ritardando, the events coming gradually further apart, below 0 an accelerando, each time x of the "
				"span (0 to 1) going to x + curve x (x - 1) of the new one. Notes that touch still do, each keeps one "
				"tick at least, and the rest stays. It refuses to move a note before its part's start. Results are in "
				"ticks, whatever the tempo, sample rate or block size. Pattern events (pattern.add) stay as they are. "
				"Returns the parts it changed.",
				objectSchema(
					{{"parts", ids}, {"notes", ids}, {"controllers", ids}, {"factor", numberSchema},
						{"length", integerSchema}, {"anchor", enumSchema({"start", "end"})}, {"curve", numberSchema}},
					{"parts"}),
				partsResult, false},
			"Stretch", runStretch);
	}
}
