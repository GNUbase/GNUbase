// SPDX-License-Identifier: GPL-3.0-or-later
// Changing the notes and controllers of a MIDI part (#27): note.set and controller.set, the key editor's split and
// glue tools (#1419): note.split and note.glue, its chord editing (#127): note.chord and note.voicing, and a track's
// note expression setup (#1513, #2120): noteExpression.set, and Convert to Note Expression (#1515):
// noteExpression.convert.
// Like every command that changes the project, each is one undo step and changes nothing if it fails
// (ProjectModel::add).
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/midi/articulationmaps.h"
#include "engine/midi/chords.h"
#include "engine/midi/controllerlanes.h"
#include "engine/midi/dynamics.h"
#include "engine/midi/expressionevent.h"
#include "engine/midi/mpeinput.h"
#include "plugin/events.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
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

		// The item's value for key, from minimum to maximum, or current if the item doesn't have it.
		template <typename T> T integer(
			const Json& item, const char* key, T current, int64_t minimum, int64_t maximum, const std::string& name)
		{
			if (!item.contains(key))
				return current;
			const auto value = item.at(key).get<int64_t>();
			require(value >= minimum && value <= maximum,
				name + "." + key + " must be " + std::to_string(minimum) + " to " + std::to_string(maximum));
			return static_cast<T>(value);
		}

		time::Ticks position(const Json& item, time::Ticks current, const std::string& name)
		{
			const auto value = item.value("position", current);
			require(value >= 0, name + ".position must not be negative");
			return value;
		}

		// A value from 0 to 1 scaled to maximum, or current if the item doesn't have it.
		template <typename T>
		T scaled(const Json& item, const char* key, T current, double maximum, const std::string& name)
		{
			if (!item.contains(key))
				return current;
			const double value = item.at(key).get<double>();
			require(value >= 0.0 && value <= 1.0, name + "." + key + " must be 0 to 1");
			return static_cast<T>(std::llround(value * maximum));
		}

		// Finds the object an item changes; the part must hold it.
		template <typename Map> auto& changed(Map& objects, const Json& item, const std::string& name, const char* what)
		{
			const auto id = item.at("id").template get<ObjectId>();
			const auto found = objects.find(id);
			require(found != objects.end(), name + ": the part has no " + what + " " + std::to_string(id));
			return found->second;
		}

		Json setNotes(Project& project, CommandContext& context)
		{
			MidiPart& part = findPart(project, context.parameters());
			const Json& items = context.parameters().at("notes");
			std::vector<Note> notes;
			for (size_t i = 0; i < items.size(); ++i)
			{
				const Json& item = items[i];
				const std::string name = "notes[" + std::to_string(i) + "]";
				Note note = changed(part.notes, item, name, "note");
				const time::Ticks end = note.position + note.length;
				const time::Ticks start = note.position;
				note.position = position(item, note.position, name);
				note.length = item.value("length", note.length);
				require(note.length > 0, name + ".length must be positive");
				const time::Ticks longest = longestProjectTicks(project); // so that the end can't overflow (#1906)
				require(note.position <= longest && note.length <= longest,
					name + ".position and length must be at most " + std::to_string(longest) + ", the longest project");
				// A start resized, its end where it was: the expression stays where it is too.
				if (note.position != start && note.position + note.length == end && !item.contains("expressions"))
					note.expressions = expressionsFrom(note.expressions, note.position - start);
				note.pitch = integer(item, "pitch", note.pitch, 0, 127, name);
				note.channel = integer(item, "channel", note.channel, 0, 15, name);
				note.velocity = scaled(item, "velocity", note.velocity, g_maxVelocity, name);
				note.releaseVelocity = scaled(item, "releaseVelocity", note.releaseVelocity, g_maxVelocity, name);
				note.probability = item.value("probability", note.probability);
				require(note.probability >= 0.0 && note.probability <= 1.0, name + ".probability must be 0 to 1");
				note.velocityVariance = item.value("velocityVariance", note.velocityVariance);
				require(std::abs(note.velocityVariance) <= 1.0, name + ".velocityVariance must be -1 to 1");
				note.voice = integer(item, "voice", note.voice, -1, 3, name);
				note.mute = item.value("mute", note.mute);
				note.articulations = item.value("articulations", note.articulations);
				note.mutedArticulations = mutedArticulationsFrom(item, note, name);
				// What its articulations mean musically stays with the note, also for a map that knows none of them
				// (#3381, pp. 1277-1278).
				note.articulationTechniques = item.value("articulationTechniques", note.articulationTechniques);
				midi::keepTechniques(note, midi::articulationMapOf(project, part.track));
				if (item.contains("lyric"))
					note.lyric = lyricFromJson(item.at("lyric"), name + ".lyric");
				if (item.contains("expressions"))
					note.expressions = expressionsFromJson(item.at("expressions"), name + ".expressions", longest);
				note.releaseLength = item.value("releaseLength", note.releaseLength);
				require(note.releaseLength >= 0 && note.releaseLength <= longest,
					name + ".releaseLength must be 0 to " + std::to_string(longest) + ", the longest project");
				notes.push_back(note);
			}
			// Changed only once every item is valid. ProjectModel::add would restore the project anyway.
			Json result = Json::array();
			for (const Note& note : notes)
			{
				part.notes[note.id] = note;
				result.push_back(toJson(note));
			}
			context.emit("note.changed", {{"part", part.id}, {"notes", result}});
			return {{"notes", result}};
		}

		// note.setArticulation (#3381, p. 1290): an attribute set on notes in place of its group's, or taken away,
		// which the editors' Articulations menus and the info line's field do. Absolute, so that a copy of the
		// project that a view is behind on changes nothing but which way the choice goes.
		Json setNotesArticulation(Project& project, CommandContext& context)
		{
			MidiPart& part = findPart(project, context.parameters());
			const Json& parameters = context.parameters();
			const std::string name = parameters.at("articulation").get<std::string>();
			require(!name.empty(), "articulation must not be empty");
			const bool on = parameters.value("on", true);
			// The attributes of the part's track's map, whose group's attribute gives way: a name the map doesn't have
			// as an attribute comes and goes alone, as one typed into a field may.
			const ArticulationMap* map = midi::articulationMapOf(project, part.track);
			const auto groupOf = [map](const std::string& each) -> std::optional<int>
			{
				if (map == nullptr)
					return std::nullopt;
				for (const Articulation& articulation : map->articulations)
					if (articulation.name == each && articulation.type == ArticulationType::Attribute)
						return articulation.group;
				return std::nullopt;
			};
			const std::optional<int> group = groupOf(name);
			Json changed = Json::array();
			for (const Json& id : parameters.at("notes"))
			{
				const auto number = id.get<ObjectId>();
				const auto found = part.notes.find(number);
				require(found != part.notes.end(), "the part has no note " + std::to_string(number));
				Note& note = found->second;
				const std::vector<std::string> before = note.articulations;
				std::vector<std::string>& names = note.articulations;
				if (on)
				{
					if (group)
						names.erase(std::remove_if(names.begin(), names.end(),
										[&groupOf, &group](const std::string& each) { return groupOf(each) == group; }),
							names.end());
					if (std::find(names.begin(), names.end(), name) == names.end())
						names.push_back(name);
				}
				else
				{
					names.erase(std::remove(names.begin(), names.end(), name), names.end());
				}
				if (names != before)
					changed.push_back(toJson(note));
			}
			if (!changed.empty())
				context.emit("note.changed", {{"part", part.id}, {"notes", changed}});
			return {{"notes", changed}};
		}

		// The channel of the MIDI or instrument track that the parameters' track names.
		Channel& noteExpressionChannel(Project& project, const Json& parameters)
		{
			const auto id = parameters.at("track").get<ObjectId>();
			const auto track = project.trackById.find(id);
			const bool midi = track != project.trackById.end() &&
				(track->second.type == TrackType::Midi || track->second.type == TrackType::Instrument);
			const auto channel = midi ? project.channels.find(track->second.channel) : project.channels.end();
			require(channel != project.channels.end(), "no MIDI or instrument track " + std::to_string(id));
			return channel->second;
		}

		// A MIDI or instrument track's note expression setup (#1513): its bypass and input assignments.
		Json setNoteExpression(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			Channel& channel = noteExpressionChannel(project, parameters);
			NoteExpressionSetup& setup = channel.noteExpression;
			const NoteExpressionSetup before = setup;
			setup = noteExpressionFromJson(parameters, setup, false);
			context.emit("channel.changed", {{"channel", toJson(channel)}});
			// The editors show the notes without the hidden expressions and in the parameter colors (#2120): not a
			// step of channels only, which they need not read the project for (ui::changedOnly).
			const Json& track = parameters.at("track");
			if (setup.hidden != before.hidden || setup.colors != before.colors)
				context.emit("noteExpression.changed", {{"track", track}, {"noteExpression", toJson(setup)}});
			return {{"track", track}, {"noteExpression", toJson(setup)}};
		}

		// Save Input Assignment (#2120, pp. 1302, 1304): the track's input assignments as a file, JSON
		// {"inputs": [...]} as project.get lists them.
		Json saveInputs(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const Json inputs = toJson(noteExpressionChannel(project, parameters).noteExpression).at("inputs");
			const std::string path = parameters.at("path").get<std::string>();
			std::ofstream out(std::filesystem::u8path(path), std::ios::binary | std::ios::trunc);
			out << Json{{"inputs", inputs}}.dump(1, '\t') << '\n';
			out.close();
			require(static_cast<bool>(out), "can't write " + path);
			return Json::object();
		}

		// Load Input Assignment: a file's input assignments replace the track's, read as a project file's are.
		Json loadInputs(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			Channel& channel = noteExpressionChannel(project, parameters);
			const std::string path = parameters.at("path").get<std::string>();
			std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
			require(static_cast<bool>(in), "can't open " + path);
			const Json file = Json::parse(in, nullptr, false);
			require(
				file.is_object() && file.value("inputs", Json()).is_array(), path + ": not an input assignment file");
			NoteExpressionSetup setup = channel.noteExpression;
			setup.inputs.clear();
			try
			{
				channel.noteExpression = noteExpressionFromJson({{"inputs", file.at("inputs")}}, setup, true);
			}
			catch (const std::exception& error)
			{
				throw CommandError(path + ": " + error.what());
			}
			context.emit("channel.changed", {{"channel", toJson(channel)}});
			return {{"track", parameters.at("track")}, {"noteExpression", toJson(channel.noteExpression)}};
		}

		// Convert to Note Expression (#1515, reference manual p. 1316): the part's controller events whose message the
		// track's setup assigns to an expression become points of it in the notes that sound there on their channel,
		// each the event's value over the expression's range, and leave the part. The notes that ended last before an
		// event that no note sounds at get a release phase up to it (p. 1313), so that nothing is lost; one before
		// every note stays.
		Json convertToExpression(Project& project, CommandContext& context)
		{
			MidiPart& part = findPart(project, context.parameters());
			const NoteExpressionSetup& setup =
				project.channels.at(project.trackById.at(part.track).channel).noteExpression;
			std::map<ObjectId, Note> notes; // the notes that get points, as they will be
			Json removed = Json::array();
			for (auto controller = part.controllers.begin(); controller != part.controllers.end();)
			{
				const Controller& event = controller->second;
				std::optional<uint8_t> message;
				if (event.type == ControllerType::Control)
					message = static_cast<uint8_t>(event.number);
				else if (event.type == ControllerType::PitchBend)
					message = midi::MpeSetup::g_pitchBend;
				else if (event.type == ControllerType::ChannelPressure)
					message = midi::MpeSetup::g_aftertouch;
				else if (event.type == ControllerType::PolyPressure)
					message = ExpressionInput::g_polyPressure;
				std::vector<std::pair<plugin::NoteExpression, ExpressionInput>> assigned;
				if (message)
					for (const auto& [type, input] : setup.inputs)
						if (input.message == message)
							assigned.emplace_back(type, input);
				// Record MIDI as Note Exp. takes the others as their own kind, as recording does.
				if (message && assigned.empty() && setup.recordMidi && midi::isExpressive(*message))
				{
					const plugin::NoteExpression own = midi::expressionOf(*message);
					const auto found = setup.inputs.find(own);
					assigned.emplace_back(
						own, found != setup.inputs.end() ? found->second : ExpressionInput::none(own));
				}
				// The notes that sound at it, or those that ended last before it.
				std::vector<ObjectId> takers;
				time::Ticks ended = -1;
				bool sounding = false;
				for (const auto& [id, note] : part.notes)
				{
					const time::Ticks end = note.position + note.length;
					if (note.channel != event.channel || event.position < note.position ||
						(event.type == ControllerType::PolyPressure && note.pitch != event.number))
						continue;
					const bool sounds = event.position < end;
					if ((sounding && !sounds) || (!sounding && !sounds && end < ended))
						continue;
					if ((sounds && !sounding) || (!sounds && end > ended))
						takers.clear();
					sounding = sounds;
					ended = end;
					takers.push_back(id);
				}
				const bool taken = !assigned.empty() && !takers.empty();
				if (taken)
					for (const ObjectId id : takers)
					{
						Note& note = notes.try_emplace(id, part.notes.at(id)).first->second;
						const time::Ticks at = event.position - note.position;
						for (const auto& [type, input] : assigned)
							note.expressions.push_back({plugin::expressionId(type), at,
								input.min + ((input.max - input.min) * (event.value / g_maxControllerValue))});
						if (!sounding)
							note.releaseLength = std::max(note.releaseLength, at - note.length + 1);
					}
				if (!taken)
				{
					++controller;
					continue;
				}
				removed.push_back(controller->first);
				controller = part.controllers.erase(controller);
			}
			Json changed = Json::array();
			for (auto& [id, note] : notes)
			{
				std::stable_sort(note.expressions.begin(), note.expressions.end(),
					[](const ExpressionPoint& a, const ExpressionPoint& b) { return a.position < b.position; });
				part.notes.at(id) = note;
				changed.push_back(toJson(note));
			}
			if (changed.empty())
			{
				context.markUnchanged();
				return {{"notes", changed}};
			}
			context.emit("note.changed", {{"part", part.id}, {"notes", changed}});
			context.emit("controller.removed", {{"part", part.id}, {"controllers", removed}});
			return {{"notes", changed}};
		}

		// The key editor's expression editor (#1512, #1795): each change replaces the note's points of one expression
		// from `from` to `to` with its points, so that an edit sent before the client saw the last one keeps it.
		Json replaceExpression(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			MidiPart& part = findPart(project, parameters);
			const auto typeName = parameters.at("type").get<std::string>();
			const std::optional<uint32_t> type = expressionFromName(typeName);
			require(type.has_value(), "there is no expression " + typeName);
			const Json& items = parameters.at("notes");
			std::map<ObjectId, Note> notes; // as the changes so far leave them, also a note named twice
			std::vector<ObjectId> order;
			for (size_t i = 0; i < items.size(); ++i)
			{
				const Json& item = items[i];
				const std::string name = "notes[" + std::to_string(i) + "]";
				const Note& current = changed(part.notes, item, name, "note");
				const auto from = item.at("from").get<time::Ticks>();
				const auto to = item.at("to").get<time::Ticks>();
				require(to >= from, name + ".to must not be before its from");
				Json points = Json::array();
				for (size_t j = 0; j < item.at("points").size(); ++j)
				{
					const Json& each = item.at("points")[j];
					const auto position = each.at("position").get<time::Ticks>();
					require(position >= from && position <= to,
						name + ".points[" + std::to_string(j) + "].position must be from " + std::to_string(from) +
							" to " + std::to_string(to));
					points.push_back({{"type", typeName}, {"position", position}, {"value", each.at("value")}});
				}
				const std::vector<ExpressionPoint> added =
					expressionsFromJson(points, name + ".points", longestProjectTicks(project));
				auto [found, inserted] = notes.try_emplace(current.id, current);
				if (inserted)
					order.push_back(current.id);
				std::vector<ExpressionPoint>& expressions = found->second.expressions;
				expressions.erase(
					std::remove_if(expressions.begin(), expressions.end(), [&](const ExpressionPoint& point)
						{ return point.type == *type && point.position >= from && point.position <= to; }),
					expressions.end());
				expressions.insert(expressions.end(), added.begin(), added.end());
				std::stable_sort(expressions.begin(), expressions.end(),
					[](const ExpressionPoint& a, const ExpressionPoint& b) { return a.position < b.position; });
			}
			// Changed only once every item is valid, and only the notes whose points changed.
			Json result = Json::array();
			for (const ObjectId id : order)
			{
				Note& note = part.notes.at(id);
				if (notes.at(id).expressions == note.expressions)
					continue;
				note.expressions = std::move(notes.at(id).expressions);
				result.push_back(toJson(note));
			}
			if (result.empty())
			{
				context.markUnchanged(); // no change, so no modified project without an undo step
				return {{"notes", result}};
			}
			context.emit("note.changed", {{"part", part.id}, {"notes", result}});
			return {{"notes", result}};
		}

		// The key editor's split tool (#1419, reference manual p. 1215): cuts the named notes that the position cuts.
		Json splitNotes(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			MidiPart& part = findPart(project, parameters);
			const auto at = parameters.at("position").get<time::Ticks>();
			std::vector<Note*> named;
			for (const Json& id : parameters.at("notes"))
			{
				const auto found = part.notes.find(id.get<ObjectId>());
				require(found != part.notes.end(), "the part has no note " + id.dump());
				named.push_back(&found->second);
			}
			Json changed = Json::array();
			Json added = Json::array();
			for (Note* note : named)
			{
				if (at <= note->position || at >= note->position + note->length) // also a note named twice, once cut
					continue;
				Note rest = splitNote(*note, at - note->position);
				rest.id = project.newId();
				part.notes[rest.id] = rest;
				changed.push_back(toJson(*note));
				added.push_back(toJson(rest));
			}
			if (added.empty())
			{
				context.markUnchanged(); // no change, so no modified project without an undo step (#1496)
				return {{"notes", added}};
			}
			context.emit("note.changed", {{"part", part.id}, {"notes", changed}});
			context.emit("note.added", {{"part", part.id}, {"notes", added}});
			return {{"notes", added}};
		}

		// points before cut, then from's moved to at. Of what points express and from doesn't start with (atStart
		// tells its points at its start), the join gets the default (defaultExpression), as the note that from belonged
		// to started with it. A point of the join whose value already plays there is left out: it changes nothing.
		template <typename AtStart> std::vector<ExpressionPoint> joined(const std::vector<ExpressionPoint>& points,
			time::Ticks cut, const std::vector<ExpressionPoint>& from, time::Ticks at, AtStart atStart)
		{
			std::vector<ExpressionPoint> result;
			std::map<uint32_t, std::optional<double>> playing; // by type, at the join
			for (const ExpressionPoint& point : points)
				if (point.position < cut)
				{
					result.push_back(point);
					playing[point.type] = point.value;
				}
			std::set<uint32_t> starts;
			for (const ExpressionPoint& point : from)
				if (atStart(point.position))
					starts.insert(point.type);
			for (const auto& [type, value] : playing)
			{
				const std::optional<double> initial = defaultExpression(type);
				if (value.has_value() && starts.count(type) == 0 && initial.has_value() && initial != value)
					result.push_back({type, at, *initial});
			}
			for (const ExpressionPoint& point : from)
			{
				std::optional<double>& value = playing[point.type];
				if (atStart(point.position) && value == point.value)
					continue;
				result.push_back({point.type, point.position + at, point.value});
				value = point.value;
			}
			return result;
		}

		// The key editor's glue tool (#1419, p. 1215): the note lasts to the next one's end, which it replaces.
		Json glueNotes(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			MidiPart& part = findPart(project, parameters);
			const auto noteNamed = [&part, &parameters](const char* key) -> Note&
			{
				const auto found = part.notes.find(parameters.at(key).get<ObjectId>());
				require(found != part.notes.end(), std::string("the part has no note ") + parameters.at(key).dump());
				return found->second;
			};
			Note& note = noteNamed("note");
			const Note& next = noteNamed("next");
			require(next.position > note.position, "next must start after note");
			// What played goes on playing: the note's points up to where the next one starts, or to its own end, then
			// the next one's up to its end, and after a next one that ends inside the note the note's own again. Points
			// at or past a note's end, e.g. after a trim, never played (#1496).
			const time::Ticks offset = next.position - note.position;
			const time::Ticks nextEnd = offset + next.length;
			std::vector<ExpressionPoint> played;
			std::copy_if(next.expressions.begin(), next.expressions.end(), std::back_inserter(played),
				[limit = next.length + (nextEnd >= note.length ? next.releaseLength : 0)](const ExpressionPoint& point)
				{ return point.position < limit; });
			// A point within the next note's first sample is one it starts with, as playback has it
			// (RenderNote::startsWith).
			const time::Ticks start = time::toTicks(part.position, project.tempo, project.sampleRate) + next.position;
			const time::Samples startSample = project.tempo.toSamples(start, project.sampleRate);
			const auto inFirstSample = [&project, start, startSample](time::Ticks position)
			{ return project.tempo.toSamples(start + position, project.sampleRate) == startSample; };
			std::vector<ExpressionPoint> points =
				joined(note.expressions, std::min(offset, note.length), played, offset, inFirstSample);
			if (nextEnd < note.length) // the first note's values there are points at 0
				points = joined(points, nextEnd, expressionsFrom(note.expressions, nextEnd), nextEnd,
					[](time::Ticks position) { return position == 0; });
			note.expressions = std::move(points);
			if (nextEnd >= note.length) // the one that ends last has the release phase
				note.releaseLength = next.releaseLength;
			note.length = std::max(next.position + next.length, note.position + note.length) - note.position;
			const ObjectId removed = next.id;
			part.notes.erase(removed); // next dangles from here on
			const Json glued = toJson(note);
			context.emit("note.changed", {{"part", part.id}, {"notes", Json::array({glued})}});
			context.emit("note.removed", {{"part", part.id}, {"notes", Json::array({removed})}});
			return {{"note", glued}};
		}

		// The notes the parameters name, moved to another part by the offsets, as a drag from one in-place editor to
		// another gives them (p. 1261): every note keeps its id and every field but its position and pitch.
		Json moveNotes(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			MidiPart& source = findPart(project, parameters);
			const auto targetId = parameters.at("target").get<ObjectId>();
			const auto target = project.midiParts.find(targetId);
			require(target != project.midiParts.end(), "no MIDI part " + std::to_string(targetId));
			require(source.id == targetId || source.shared == 0 || source.shared != target->second.shared,
				"can't move notes between shared copies of one group: they must stay equal");
			const auto ticks = parameters.value("ticks", time::Ticks{0});
			const time::Ticks longest = longestProjectTicks(project); // so that the sums can't overflow (#1906)
			require(ticks >= -longest && ticks <= longest,
				"ticks must be at most " + std::to_string(longest) + ", the longest project");
			const auto semitones = parameters.value("semitones", int64_t{0});
			const auto ids = parameters.at("notes").get<std::vector<ObjectId>>();
			// The offsets count on the project's timeline, while a note's position counts from its part's start:
			// the difference of the two starts goes into the positions, in whatever time base the parts are.
			const time::Ticks sourceStart = time::toTicks(source.position, project.tempo, project.sampleRate);
			const time::Ticks targetStart = time::toTicks(target->second.position, project.tempo, project.sampleRate);
			// Checked before anything moves. ProjectModel::add would restore the project anyway.
			std::vector<Note> notes;
			for (size_t i = 0; i < ids.size(); ++i)
			{
				const std::string name = "notes[" + std::to_string(i) + "]";
				const auto found = source.notes.find(ids[i]);
				require(found != source.notes.end(), name + ": the part has no note " + std::to_string(ids[i]));
				Note note = found->second;
				note.position = sourceStart + note.position + ticks - targetStart;
				require(note.position >= 0, name + " would land before the target part's start");
				require(note.position <= longest, name + " would land past the end of the longest project");
				const int64_t pitch = static_cast<int64_t>(note.pitch) + semitones;
				require(pitch >= 0 && pitch <= 127, name + " would land outside the pitches 0 to 127");
				note.pitch = static_cast<uint8_t>(pitch);
				notes.push_back(std::move(note));
			}
			// The selected controller events go along (p. 1188), shifted in time only. One that would land before the
			// target part's start lands at its start, as the key editor's move within a part keeps one at its start.
			const auto controllerIds = parameters.value("controllers", std::vector<ObjectId>{});
			std::vector<Controller> controllers;
			for (size_t i = 0; i < controllerIds.size(); ++i)
			{
				const auto found = source.controllers.find(controllerIds[i]);
				require(found != source.controllers.end(),
					"controllers[" + std::to_string(i) + "]: the part has no controller event " +
						std::to_string(controllerIds[i]));
				Controller controller = found->second;
				controller.position = std::max<time::Ticks>(sourceStart + controller.position + ticks - targetStart, 0);
				controller.quantizeOrigin.reset();
				controllers.push_back(std::move(controller));
			}
			Json added = Json::array();
			for (size_t i = 0; i < notes.size(); ++i)
			{
				source.notes.erase(ids[i]);
				added.push_back(toJson(target->second.notes[ids[i]] = std::move(notes[i])));
			}
			Json addedControllers = Json::array();
			for (size_t i = 0; i < controllers.size(); ++i)
			{
				source.controllers.erase(controllerIds[i]);
				addedControllers.push_back(toJson(target->second.controllers[controllerIds[i]] = controllers[i]));
			}
			if (!ids.empty())
			{
				context.emit("note.removed", {{"part", source.id}, {"notes", ids}});
				context.emit("note.added", {{"part", target->second.id}, {"notes", added}});
			}
			if (!controllerIds.empty())
			{
				context.emit("controller.removed", {{"part", source.id}, {"controllers", controllerIds}});
				context.emit("controller.added", {{"part", target->second.id}, {"controllers", addedControllers}});
			}
			return {{"notes", added}, {"controllers", addedControllers}};
		}

		// The part's notes that the parameters' notes name, in that order.
		std::vector<Note*> namedNotes(MidiPart& part, const Json& parameters)
		{
			std::vector<Note*> notes;
			for (const Json& id : parameters.at("notes"))
			{
				const auto found = part.notes.find(id.get<ObjectId>());
				require(found != part.notes.end(), "the part has no note " + id.dump());
				notes.push_back(&found->second);
			}
			require(!notes.empty(), "notes must name at least one note");
			return notes;
		}

		std::vector<int> pitchesOf(const std::vector<Note*>& notes)
		{
			std::vector<int> pitches;
			pitches.reserve(notes.size());
			for (const Note* note : notes)
				pitches.push_back(note->pitch);
			return pitches;
		}

		Json chordOf(Project& project, CommandContext& context)
		{
			MidiPart& part = findPart(project, context.parameters());
			const std::optional<midi::Chord> chord =
				midi::recognizeChord(pitchesOf(namedNotes(part, context.parameters())));
			if (!chord)
				return {{"chord", nullptr}};
			return {{"chord", {{"root", chord->root}, {"type", chord->type->name}, {"name", chord->name()}}}};
		}

		Json voiceNotes(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			MidiPart& part = findPart(project, parameters);
			const std::vector<Note*> notes = namedNotes(part, parameters);
			const std::vector<int> pitches = pitchesOf(notes);
			require(parameters.contains("chord") != parameters.contains("voicing"), "give either chord or voicing");
			std::vector<int> changed;
			if (parameters.contains("chord"))
			{
				const midi::ChordType* type = midi::chordType(parameters.at("chord").get<std::string>());
				require(type != nullptr, "no chord type " + parameters.at("chord").dump());
				changed = midi::fitChord(pitches, *type);
			}
			else
			{
				const std::optional<midi::Voicing> voicing =
					midi::voicingFromName(parameters.at("voicing").get<std::string>());
				if (!voicing)
					throw CommandError("no voicing " + parameters.at("voicing").dump());
				const std::optional<std::vector<int>> revoiced = midi::revoice(pitches, *voicing);
				if (!revoiced)
					throw CommandError("the notes can't take that voicing: too few, or out of range");
				changed = *revoiced;
			}
			Json result = Json::array();
			for (size_t i = 0; i < notes.size(); ++i)
				if (notes[i]->pitch != changed[i])
				{
					notes[i]->pitch = static_cast<uint8_t>(changed[i]);
					result.push_back(toJson(*notes[i]));
				}
			if (!result.empty())
				context.emit("note.changed", {{"part", part.id}, {"notes", result}});
			return {{"notes", result}};
		}

		// Whether controller events of the type have the field, besides id, position and type.
		bool uses(ControllerType type, const std::string& key)
		{
			if (key == "curve" || key == "bend")
				return canCurve(type);
			switch (type)
			{
			case ControllerType::Control:
			case ControllerType::PolyPressure:
			case ControllerType::Registered:
			case ControllerType::Assignable:
				return key == "number" || key == "value" || key == "channel";
			case ControllerType::PitchBend:
			case ControllerType::ChannelPressure:
				return key == "value" || key == "channel";
			case ControllerType::Program:
				return key == "number" || key == "bank" || key == "channel";
			case ControllerType::SysEx:
				return key == "data";
			case ControllerType::Articulation:
				return key == "articulation" || key == "reset";
			case ControllerType::Dynamics:
				return key == "dynamics" || key == "dynamicsSteps";
			case ControllerType::Text:
			case ControllerType::Lyrics:
				return key == "text";
			case ControllerType::Smf:
				return key == "number" || key == "data";
			}
			return false;
		}

		Json setControllers(Project& project, CommandContext& context)
		{
			MidiPart& part = findPart(project, context.parameters());
			const Json& items = context.parameters().at("controllers");
			std::vector<Controller> controllers;
			for (size_t i = 0; i < items.size(); ++i)
			{
				const Json& item = items[i];
				const std::string name = "controllers[" + std::to_string(i) + "]";
				const Controller& current = changed(part.controllers, item, name, "controller");
				// The event as it becomes, its fields with the changes, checked against its type as controller.add
				// checks a new one. A null bank removes it.
				Json merged = toJson(current);
				for (auto field = item.begin(); field != item.end(); ++field)
					merged[field.key()] = field.value();
				if (merged.contains("bank") && merged.at("bank").is_null())
					merged.erase("bank");
				if (const auto steps = item.find("dynamicsSteps"); steps != item.end())
				{
					require(!item.contains("dynamics"), name + " has both dynamics and dynamicsSteps");
					require(current.type == ControllerType::Dynamics,
						name + ".dynamicsSteps needs an event that is a dynamics one already");
					constexpr auto last = static_cast<int64_t>(g_dynamicsSymbols) - 1;
					const int64_t by = std::clamp<int64_t>(steps->get<int64_t>(), -last, last);
					merged["dynamics"] = midi::dynamicsName(
						static_cast<size_t>(std::clamp<int64_t>(int64_t{current.number} + by, 0, last)));
					merged.erase("dynamicsSteps");
				}
				const std::optional<ControllerType> type = controllerTypeFromName(merged.at("type").get<std::string>());
				if (type.has_value())
				{
					if (!canCurve(*type))
					{
						merged.erase("curve");
						merged.erase("bend");
					}
					for (auto field = item.begin(); field != item.end(); ++field)
						require(field.key() == "id" || field.key() == "position" || field.key() == "type" ||
								field.key() == "muted" || uses(*type, field.key()),
							name + "." + field.key() + " doesn't apply to " + controllerTypeName(*type) + " events");
				}
				Controller controller = controllerFrom(merged, name);
				controller.id = current.id;
				// A controller moved by hand is no longer where quantizing put it.
				if (item.contains("position"))
					controller.quantizeOrigin.reset();
				// Snap Pitchbend Events (pp. 1173-1176): a pitchbend event's new value snaps to the track's grid, as
				// does an event made a pitchbend one; a change of position or channel alone keeps the value.
				if (item.contains("value") || current.type != ControllerType::PitchBend)
					midi::snapPitchbendValue(project, part, controller);
				controllers.push_back(std::move(controller));
			}
			Json result = Json::array();
			bool same = true;
			for (const Controller& controller : controllers)
			{
				same = same && part.controllers[controller.id] == controller;
				part.controllers[controller.id] = controller;
				result.push_back(toJson(controller));
			}
			if (same)
				context.markUnchanged(); // such as dynamics already at the end of the list
			else
				context.emit("controller.changed", {{"part", part.id}, {"controllers", result}});
			return {{"controllers", result}};
		}

		// The part's notes in the order lyrics run over them (#1860): by start, then pitch, then id.
		void sortLyricOrder(std::vector<Note*>& notes)
		{
			std::sort(notes.begin(), notes.end(), [](const Note* a, const Note* b)
				{ return std::tie(a->position, a->pitch, a->id) < std::tie(b->position, b->pitch, b->id); });
		}

		std::vector<Note*> inLyricOrder(MidiPart& part)
		{
			std::vector<Note*> notes;
			notes.reserve(part.notes.size());
			for (auto& [id, note] : part.notes)
				notes.push_back(&note);
			sortLyricOrder(notes);
			return notes;
		}

		// The syllables of typed text, one per whitespace separated word or, inside a word, up to each hyphen: "a-b c
		// _" is "a-", "b", "c" and "_".
		std::vector<std::string> syllablesOf(const std::string& text)
		{
			std::vector<std::string> syllables;
			std::string word;
			const auto end = [&syllables, &word]
			{
				if (!word.empty())
					syllables.push_back(word);
				word.clear();
			};
			for (size_t i = 0; i < text.size(); ++i)
			{
				const char c = text[i];
				if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
				{
					end();
					continue;
				}
				word += c;
				const bool joins = c == '-' && word.size() > 1 && i + 1 < text.size() && text[i + 1] != ' ' &&
					text[i + 1] != '\t' && text[i + 1] != '\n' && text[i + 1] != '\r';
				if (joins)
					end();
			}
			end();
			return syllables;
		}

		// Announces the notes whose lyric changed, or marks the command unchanged.
		Json lyricsChanged(MidiPart& part, const std::vector<Note*>& changed, CommandContext& context)
		{
			Json result = Json::array();
			for (const Note* note : changed)
				result.push_back(toJson(*note));
			if (changed.empty())
				context.markUnchanged();
			else
				context.emit("note.changed", {{"part", part.id}, {"notes", result}});
			return {{"notes", result}};
		}

		// lyrics.set: each item names a note and types its syllable.
		Json setLyrics(Project& project, CommandContext& context)
		{
			MidiPart& part = findPart(project, context.parameters());
			const Json& items = context.parameters().at("lyrics");
			std::vector<std::pair<Note*, NoteLyric>> changes;
			for (size_t i = 0; i < items.size(); ++i)
			{
				const Json& item = items[i];
				const std::string name = "lyrics[" + std::to_string(i) + "]";
				const auto found = part.notes.find(item.at("note").get<ObjectId>());
				require(found != part.notes.end(), name + ": the part has no note " + item.at("note").dump());
				NoteLyric lyric = found->second.lyric;
				if (item.contains("text"))
					lyric = lyricFromTyped(item.at("text").get<std::string>(), lyric);
				if (item.contains("language"))
					lyric.language = item.at("language").get<std::string>();
				if (item.contains("phonemes"))
					lyric.phonemes = item.at("phonemes").get<std::string>();
				lyric = lyricFromJson(toJson(lyric), name); // within the limits
				changes.emplace_back(&found->second, lyric);
			}
			std::vector<Note*> changed;
			for (auto& [note, lyric] : changes)
				if (!(note->lyric == lyric))
				{
					note->lyric = lyric;
					changed.push_back(note);
				}
			return lyricsChanged(part, changed, context);
		}

		// lyrics.enter: typed text over the notes from one on, a syllable each, in the order of lyric entry.
		Json enterLyrics(Project& project, CommandContext& context)
		{
			MidiPart& part = findPart(project, context.parameters());
			const auto from = context.parameters().at("from").get<ObjectId>();
			require(part.notes.count(from) != 0, "the part has no note " + std::to_string(from));
			const std::vector<Note*> notes = inLyricOrder(part);
			const auto first =
				std::find_if(notes.begin(), notes.end(), [from](const Note* note) { return note->id == from; });
			const std::vector<std::string> syllables = syllablesOf(context.parameters().at("text").get<std::string>());
			require(!syllables.empty(), "text has no syllable");
			require(syllables.size() <= static_cast<size_t>(notes.end() - first),
				"the text has " + std::to_string(syllables.size()) + " syllables, but the part has only " +
					std::to_string(notes.end() - first) + " notes from the first one on");
			std::vector<Note*> changed;
			for (size_t i = 0; i < syllables.size(); ++i)
			{
				Note* note = *(first + static_cast<std::ptrdiff_t>(i));
				NoteLyric before;
				before.language = note->lyric.language; // a pronunciation belongs to its syllable
				const NoteLyric lyric = lyricFromTyped(syllables[i], before);
				if (lyric.text.size() > 256)
					throw CommandError("a syllable must be at most 256 bytes");
				if (!(note->lyric == lyric))
				{
					note->lyric = lyric;
					changed.push_back(note);
				}
			}
			Json result = lyricsChanged(part, changed, context);
			const auto after = first + static_cast<std::ptrdiff_t>(syllables.size());
			result["next"] = after == notes.end() ? Json() : Json((*after)->id);
			return result;
		}

		// The notes lyrics.clear and lyrics.get take: the ones named, else those that start from from up to to (the
		// part's start and end by default), in the order of lyric entry.
		std::vector<Note*> lyricRange(MidiPart& part, const Json& parameters)
		{
			std::vector<Note*> notes;
			if (parameters.contains("notes"))
			{
				for (const Json& id : parameters.at("notes"))
				{
					const auto found = part.notes.find(id.get<ObjectId>());
					require(found != part.notes.end(), "the part has no note " + id.dump());
					notes.push_back(&found->second);
				}
				sortLyricOrder(notes);
				return notes;
			}
			const auto from = parameters.value("from", std::numeric_limits<time::Ticks>::min());
			const auto to = parameters.value("to", std::numeric_limits<time::Ticks>::max());
			notes = inLyricOrder(part);
			notes.erase(std::remove_if(notes.begin(), notes.end(),
							[from, to](const Note* note) { return note->position < from || note->position >= to; }),
				notes.end());
			return notes;
		}

		Json clearLyrics(Project& project, CommandContext& context)
		{
			MidiPart& part = findPart(project, context.parameters());
			std::vector<Note*> changed;
			for (Note* note : lyricRange(part, context.parameters()))
				if (!note->lyric.empty())
				{
					note->lyric = {};
					changed.push_back(note);
				}
			return lyricsChanged(part, changed, context);
		}

		Json getLyrics(Project& project, CommandContext& context)
		{
			MidiPart& part = findPart(project, context.parameters());
			Json lyrics = Json::array();
			for (const Note* note : lyricRange(part, context.parameters()))
				if (!note->lyric.empty())
				{
					Json item = toJson(note->lyric);
					item["note"] = note->id;
					item["position"] = note->position;
					item["typed"] = lyricTyped(note->lyric);
					lyrics.push_back(std::move(item));
				}
			return {{"lyrics", lyrics}};
		}

		// {"part": id, key: [changes]}, each change {"id": id, and what changes}.
		Json changesSchema(const char* key, const Json& properties)
		{
			Json change = {
				{"type", "object"}, {"additionalProperties", false}, {"required", {"id"}}, {"properties", properties}};
			change["properties"]["id"] = {{"type", "integer"}};
			return {{"type", "object"}, {"additionalProperties", false}, {"required", {"part", key}},
				{"properties", {{"part", {{"type", "integer"}}}, {key, {{"type", "array"}, {"items", change}}}}}};
		}

		Json resultSchema(const char* key)
		{
			return {{"type", "object"}, {"required", {key}}, {"properties", {{key, {{"type", "array"}}}}}};
		}
	}

	void ProjectModel::registerMidiEditCommands(Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json number = {{"type", "number"}};
		add(engine,
			{"note.set", 1,
				"Changes notes of a MIDI part: each change names a note by id and gives what changes, position and "
				"length in ticks (each at most the longest project's end, see audioEvent.add), pitch 0-127, velocity "
				"0-1, release velocity 0-1, MIDI channel 0-15, play probability 0-1, velocity variance -1 to 1, "
				"voice -1 (none) to 3 (bass), mute "
				"(a muted note doesn't play), articulations, the attributes it has, mutedArticulations, those of them "
				"that are muted (an attribute that goes is no longer muted), lyric, which replaces its syllable (see "
				"note.add; lyrics.set types it), releaseLength, its release phase in ticks, or expressions, which "
				"replace its expression points (see note.add). "
				"The points move with the note's start, but for a start that moves while the end stays: then they stay "
				"where they are, and the values at the new start become its initial ones. Returns the changed notes.",
				changesSchema("notes",
					{{"position", integer}, {"length", integer}, {"pitch", integer}, {"velocity", number},
						{"releaseVelocity", number}, {"channel", integer}, {"probability", number},
						{"velocityVariance", number}, {"voice", integer}, {"mute", {{"type", "boolean"}}},
						{"articulations", {{"type", "array"}, {"items", {{"type", "string"}}}}},
						{"mutedArticulations", {{"type", "array"}, {"items", {{"type", "string"}}}}},
						{"lyric", lyricSchema()}, {"expressions", expressionsSchema()}, {"releaseLength", integer}}),
				resultSchema("notes"), false},
			setNotes);
		add(engine,
			{"note.setArticulation", 1,
				"Sets an attribute on notes of a MIDI part in place of its group's, or takes it away (reference manual "
				"p. 1290), as the editors' Articulations menus and the info line's field do: articulations are the "
				"note's attributes, by name, and their groups are those of the part's track's articulation map, whose "
				"attribute of the same group gives way; a name the map doesn't have as an attribute comes and goes "
				"alone. With on false the attribute goes. Returns the notes that changed, as one undo step.",
				{{"type", "object"}, {"additionalProperties", false}, {"required", {"part", "articulation", "notes"}},
					{"properties",
						{{"part", integer}, {"articulation", {{"type", "string"}}}, {"on", {{"type", "boolean"}}},
							{"notes", {{"type", "array"}, {"items", integer}}}}}},
				resultSchema("notes"), false},
			setNotesArticulation);
		const Json span = {{"type", "object"}, {"additionalProperties", false},
			{"required", {"id", "from", "to", "points"}},
			{"properties",
				{{"id", integer},
					{"from",
						{{"type", "integer"},
							{"description",
								"where the span starts, in ticks from the note's start, as the points' positions"}}},
					{"to",
						{{"type", "integer"},
							{"description", "where the span ends, included, in ticks from the note's start"}}},
					{"points",
						{{"type", "array"},
							{"items",
								{{"type", "object"}, {"additionalProperties", false},
									{"required", {"position", "value"}},
									{"properties", {{"position", integer}, {"value", number}}}}}}}}}};
		add(engine,
			{"note.replaceExpression", 1,
				"Replaces the points of one expression of notes of a MIDI part in a span, as the key editor's "
				"expression editor draws or erases them: each change names a note by id, and its points of type from "
				"from to to (in ticks from the note's start, both included) give way to the change's points, "
				"{position, value} each, within the span and in the expression's range (see note.add). The note's "
				"other points stay, so an edit made before its sender saw the last one keeps that one. The points "
				"end up sorted by position, a new one after the old ones at its position. A note named twice gets "
				"both changes in order. Refuses, changing nothing, a part or a note that doesn't exist, a span whose "
				"to is before its from and points outside it or out of range (see note.add). Changes that leave every "
				"note's points as they were change nothing, and the project doesn't count as modified, run on its "
				"own: in a history.transaction the transaction counts as a change. The changes are one undo step. "
				"MIDI kinds cc0-cc127, pitchBend, aftertouch and polyPressure take values 0-1, bend centered at 0.5. "
				"Returns the notes whose points changed.",
				{{"type", "object"}, {"additionalProperties", false}, {"required", {"part", "type", "notes"}},
					{"properties",
						{{"part", integer}, {"type", expressionTypeSchema()},
							{"notes", {{"type", "array"}, {"items", span}}}}}},
				resultSchema("notes"), false},
			replaceExpression);
		const Json expressionInput = {{"type", "object"}, {"additionalProperties", false}, {"required", {"type"}},
			{"properties",
				{{"type", {{"type", "string"}, {"enum", g_pointExpressionNames}}},
					{"input",
						{{"type", "string"},
							{"description",
								"none, pitchBend, aftertouch, polyPressure or a controller, cc0 to cc127"}}},
					{"min", number}, {"max", number}}}};
		const Json expressionColor = {{"type", "object"}, {"additionalProperties", false},
			{"required", {"type", "color"}},
			{"properties",
				{{"type", {{"type", "string"}, {"enum", g_pointExpressionNames}}},
					{"color", {{"type", "string"}, {"description", "#rrggbb, or empty for the theme's color"}}}}}};
		const Json setupResult = {{"type", "object"}, {"required", {"track", "noteExpression"}},
			{"properties", {{"track", integer}, {"noteExpression", {{"type", "object"}}}}}};
		addEdit(engine,
			{"noteExpression.set", 1,
				"Changes a MIDI or instrument track's note expression setup, as the inspector's Note Expression "
				"section does (reference manual pp. 1300-1302): bypass plays the track's notes without their "
				"expression points, and each of inputs sets an expression's input assignment, the MIDI message "
				"mapped to it (input: none, pitchBend, aftertouch, polyPressure or cc0 to cc127) and "
				"the range of the expression's values that it goes over, min and max in the expression's unit and "
				"range (see note.add), min above max for a reversed one. Inputs support the common expressions and "
				"MIDI expression kinds cc0-cc127, pitchBend, aftertouch and polyPressure, whose values are 0-1. "
				"Poly pressure input addresses only its key's held note. hidden lists the expressions the "
				"inspector's visibility hides from the key editor's note expression editor and its notes (all of "
				"them visible by default). colors gives expressions their Parameter Colors (p. 1301), #rrggbb, "
				"which "
				"the key editor draws their points in, or an empty color for the theme's. recordMidi is Record MIDI as "
				"Note Exp. (p. 1302): MIDI messages that no expression is assigned to are taken as the expression of "
				"their own MIDI kind while a note is held, but for controllers 0, 6, 32, 38, 64, 66, 69, 96 to 101 and "
				"120 to "
				"127, which are none of a note. overdub is Overdub Note Exp. (p. 1307): recording on the track records "
				"only the assigned messages, into the notes of its parts that play, which they play in too. "
				"latchBuffer is the Latch Buffer, which keeps the latest value of each assigned expression (not poly "
				"pressure's) for the notes that start while the track overdubs; noteExpression.resetLatchBuffer "
				"empties it, and so does the end of a recorded cycle. What a call leaves out stays as it was. "
				"The setup belongs to the track and is saved with the project; project.get lists it as the "
				"channel's noteExpression, whose inputs are the expressions that have a message or a range other "
				"than the whole one. Refuses, changing nothing, a track that is no MIDI or instrument track, unknown "
				"expressions and messages and values out of range. Emits channel.changed, and noteExpression.changed "
				"with the track and its setup when hidden or colors change. Returns the track and its "
				"setup.",
				{{"type", "object"}, {"additionalProperties", false}, {"required", {"track"}},
					{"properties",
						{{"track", integer}, {"bypass", {{"type", "boolean"}}}, {"recordMidi", {{"type", "boolean"}}},
							{"overdub", {{"type", "boolean"}}}, {"latchBuffer", {{"type", "boolean"}}},
							{"inputs", {{"type", "array"}, {"items", expressionInput}}},
							{"hidden",
								{{"type", "array"}, {"items", {{"type", "string"}, {"enum", g_pointExpressionNames}}}}},
							{"colors", {{"type", "array"}, {"items", expressionColor}}}}}},
				setupResult, false},
			"Change note expression setup", setNoteExpression);
		const Json fileSchema = {{"type", "object"}, {"additionalProperties", false}, {"required", {"track", "path"}},
			{"properties", {{"track", integer}, {"path", {{"type", "string"}}}}}};
		addEdit(engine,
			{"noteExpression.saveInputs", 1,
				"Save Input Assignment (reference manual pp. 1302, 1304): saves a MIDI or instrument track's input "
				"assignments (noteExpression.set inputs) as a file at path, which noteExpression.loadInputs reads, "
				"for later use with the same MIDI device: JSON {inputs}, as project.get lists them; the inspector "
				"names it .neinput. Changes nothing in the project.",
				fileSchema, Json::object(), true, false, true},
			"", saveInputs);
		addEdit(engine,
			{"noteExpression.loadInputs", 1,
				"Load Input Assignment (reference manual pp. 1302, 1304): a file that noteExpression.saveInputs "
				"saved gives a MIDI or instrument track its input assignments, in place of the ones it has; its "
				"bypass, hidden expressions and colors stay. Values out of range load clamped, unknown messages as "
				"none and unknown expressions not at all, as in a project file. Refuses a file that can't be read or "
				"isn't one, changing nothing. Emits channel.changed. Returns the track and its setup.",
				fileSchema, setupResult, false},
			"Load input assignment", loadInputs);
		addEdit(engine,
			{"noteExpression.convert", 1,
				"Convert to Note Expression (reference manual p. 1316): the controller events of a MIDI part whose "
				"message its track's note expression setup assigns to an expression (noteExpression.set inputs: a "
				"controller, pitch bend, aftertouch or poly pressure) become points of that expression in the notes "
				"that sound at "
				"their position on their MIDI channel, every such note getting the same one, the event's value over "
				"the expression's range, and are removed from the part. Poly pressure addresses only its key's notes. "
				"MIDI expression kinds use the same assignments as common expressions (see noteExpression.set). "
				"An event that no note sounds at goes to the notes there that ended last before it, which get a "
				"release phase up to it (releaseLength, see note.add), so that nothing is lost; one before every note "
				"stays. With the setup's recordMidi, the messages that no expression is assigned to become points of "
				"their own MIDI kind, but for the controllers it leaves out (noteExpression.set). Refuses a "
				"part that doesn't exist. Emits note.changed and controller.removed; with nothing to convert it "
				"changes nothing. Returns the notes that got points.",
				{{"type", "object"}, {"additionalProperties", false}, {"required", {"part"}},
					{"properties", {{"part", integer}}}},
				resultSchema("notes"), false},
			"Convert to note expression", convertToExpression);
		const Json noteMove = {{"type", "object"}, {"additionalProperties", false},
			{"required", {"part", "notes", "target"}},
			{"properties",
				{{"part", integer}, {"notes", {{"type", "array"}, {"items", integer}}}, {"target", integer},
					{"ticks",
						{{"type", "integer"},
							{"description", "how far the notes move on the project's timeline, in ticks"}}},
					{"semitones",
						{{"type", "integer"}, {"description", "how far the notes move in pitch, in semitones"}}},
					{"controllers",
						{{"type", "array"}, {"items", integer},
							{"description", "controller events of the part that move along, in time only"}}}}}};
		add(engine,
			{"note.move", 1,
				"Moves notes of a MIDI part to another part, as dragging them from one in-place editor to another does "
				"(reference manual p. 1261): each note keeps its id and every field but its position and pitch. ticks "
				"moves the notes on the project's timeline, to at most the longest project's end (see audioEvent.add), "
				"and semitones in pitch; the command converts the timeline shift to the target part's own positions, "
				"wherever the two parts start on the timeline and whatever their time bases. The source part and the "
				"target part may be the same. The move is one undo step, and the shared copies of both parts follow "
				"it. A note may reach past the target part's end, as note.add and note.set allow. Refuses, changing "
				"nothing, a part or a note that doesn't exist, a note that would land on the timeline before the "
				"target part's start or outside the pitches 0 to 127, and a move between shared copies of one group, "
				"which must stay equal. Emits note.removed for the source part and note.added for the target part. "
				"controllers names controller events of the source part that go along, as the key editor moves the "
				"selected ones with the notes (p. 1188): each keeps its id and every field, ticks shifts it and "
				"semitones doesn't, and one that would land before the target part's start lands at its start; a "
				"controller event that doesn't exist refuses the move. notes may then be empty; the undo step is "
				"\"Move notes\" also then. Emits controller.removed and controller.added for them, and the note events "
				"only when notes names any. Returns the moved notes and controller events, as the target part has "
				"them.",
				noteMove,
				{{"type", "object"}, {"required", {"notes", "controllers"}},
					{"properties", {{"notes", {{"type", "array"}}}, {"controllers", {{"type", "array"}}}}}},
				false},
			moveNotes);
		add(engine,
			{"controller.set", 1,
				"Changes controller events of a MIDI part: each change names a controller event by id and gives what "
				"changes: position in ticks, type, and the fields of the type as controller.add takes them (number, "
				"value, channel, bank, data, articulation, reset, dynamics, text, curve, bend), and muted, which every "
				"type has. "
				"A "
				"field the "
				"type "
				"doesn't have is an error, such as value on a program change; a null bank removes it. curve is step or "
				"ramp, for a control change, pitch bend, channel pressure, poly pressure or registered or assignable "
				"controller event; bend (-1 to 1) bends its ramp into a curve. A new type keeps "
				"the fields it shares with the old one and needs the others. dynamicsSteps moves a dynamics event "
				"through "
				"the list of symbols instead, by that many steps toward the louder ones, or if negative the softer "
				"ones, "
				"up to the list's end. A pitchBend event's new value, or the "
				"value of an event made a pitchBend one, snaps to its "
				"track's semitones grid (track.set pitchbendGrid) while the track has Snap Pitchbend Events on "
				"(reference manual pp. 1173-1176); a change without a value keeps a pitchBend event's value. Returns "
				"the changed controller events.",
				changesSchema("controllers",
					{{"position", integer},
						{"type",
							{{"type", "string"},
								{"enum",
									{"controller", "pitchBend", "channelPressure", "polyPressure", "program", "sysEx",
										"articulation", "registered", "assignable", "text", "lyrics", "smf",
										"dynamics"}}}},
						{"number", integer}, {"value", number}, {"channel", integer},
						{"bank", {{"type", {"integer", "null"}}}}, {"data", {{"type", "array"}, {"items", integer}}},
						{"articulation", {{"type", "string"}}}, {"reset", {{"type", "boolean"}}},
						{"dynamics", {{"type", "string"}}}, {"dynamicsSteps", integer}, {"text", {{"type", "string"}}},
						{"muted", {{"type", "boolean"}}}, {"curve", {{"type", "string"}, {"enum", {"step", "ramp"}}}},
						{"bend", number}}),
				resultSchema("controllers"), false},
			setControllers);

		add(engine,
			{"note.split", 1,
				"Splits notes of a MIDI part at a position in ticks from the part's start, as the key editor's split "
				"tool does: each named note that the position cuts ends there, and its rest, a new note with the same "
				"values, starts there; the others stay as they are. The expression points before the cut stay with "
				"the note, the rest starts with the values at the cut and goes on with the later points (see "
				"note.set). Both pieces lose their quantize origin, as the notes that event.split cuts with splitNotes "
				"do: quantize.reset no longer moves them. A position that cuts none of them changes nothing, and the "
				"project doesn't count as modified. Returns the rests.",
				{{"type", "object"}, {"additionalProperties", false}, {"required", {"part", "notes", "position"}},
					{"properties",
						{{"part", integer}, {"notes", {{"type", "array"}, {"items", integer}}},
							{"position", {{"type", "integer"}, {"minimum", 0}}}}}},
				resultSchema("notes"), false},
			splitNotes);
		add(engine,
			{"note.glue", 1,
				"Glues a note of a MIDI part to a later one, as the key editor's glue tool does: note then lasts to "
				"the later of their ends and keeps its values, and next is removed. Its expression points go on "
				"playing: note keeps its own up to next's start, then has next's up to next's end, and after a next "
				"that ends inside note its own again. Where one note's points give way to the other's, an expression "
				"that the first one has and the other has no point of at its start (within its first sample, as "
				"playback has it) goes back to its default, as the other note started with it: no tuning, no "
				"pressure, brightness 0.5, volume 1 and pan 0.5; vibrato and expression keep their value. A point "
				"there whose value already plays is left out.",
				{{"type", "object"}, {"additionalProperties", false}, {"required", {"part", "note", "next"}},
					{"properties", {{"part", integer}, {"note", integer}, {"next", integer}}}},
				{{"type", "object"}, {"required", {"note"}}, {"properties", {{"note", {{"type", "object"}}}}}}, false},
			glueNotes);

		Json chordTypes = Json::array();
		for (const midi::ChordType& type : midi::chordTypes())
			chordTypes.push_back(type.name);
		const Json notesOfPart = {{"type", "object"}, {"additionalProperties", false}, {"required", {"part", "notes"}},
			{"properties", {{"part", integer}, {"notes", {{"type", "array"}, {"items", integer}}}}}};
		add(engine,
			{"note.chord", 1,
				"The chord that notes of a MIDI part make, in any octave and order (arpeggiated notes too), as the key "
				"editor's Chord Editing section shows it: chord {root, the pitch class (0 is C), type, as note.voicing "
				"takes it, and name, such as Cm7}, or null if they make none of the chord types exactly. Of several "
				"roots that fit, the lowest note's.",
				notesOfPart,
				{{"type", "object"}, {"required", {"chord"}},
					{"properties", {{"chord", {{"type", {"object", "null"}}}}}}},
				true},
			chordOf);
		Json voicingSchema = notesOfPart;
		voicingSchema["properties"]["chord"] = {{"type", "string"}, {"enum", chordTypes}};
		voicingSchema["properties"]["voicing"] = {
			{"type", "string"}, {"enum", {"invertUp", "invertDown", "drop2", "drop3", "drop24"}}};
		add(engine,
			{"note.voicing", 1,
				"Transposes notes of a MIDI part as the key editor's Chord Editing section does (reference manual pp. "
				"1215-1217). chord fits them to a chord type (major, minor, diminished, augmented, sus2, sus4; major7, "
				"minor7, dominant7, halfDiminished7, diminished7, minorMajor7) on the root of the chord they make, or "
				"else of the lowest note: from the lowest up, each moves to the nearest pitch of a chord tone that no "
				"lower note took since every tone last had one, down on a tie. voicing changes the voicing: invertUp "
				"moves the lowest note up by octaves until it is the highest, invertDown the highest down until it is "
				"the lowest, drop2, drop3 and drop24 move the second, the third, or the second and fourth highest "
				"notes down an octave. Give chord or voicing. Returns the notes that changed.",
				voicingSchema, resultSchema("notes"), false},
			voiceNotes);

		const Json rangeProperties = {
			{"part", integer}, {"notes", {{"type", "array"}, {"items", integer}}}, {"from", integer}, {"to", integer}};
		const Json lyricItem = {{"type", "object"}, {"additionalProperties", false}, {"required", {"note"}},
			{"properties",
				{{"note", integer}, {"text", {{"type", "string"}}}, {"language", {{"type", "string"}}},
					{"phonemes", {{"type", "string"}}}}}};
		add(engine,
			{"lyrics.set", 1,
				"Types the lyrics of notes of a MIDI part (#1860): each item names a note and gives text, its syllable "
				"as it is typed (a trailing \"-\" joins it to the next syllable of the word, \"_\" alone holds an "
				"earlier syllable over the note, empty text takes the syllable away), and optionally language (such "
				"as \"en\") and phonemes, its pronunciation for a vocal synthesis instrument. What an item leaves out "
				"stays. Returns the notes that changed.",
				{{"type", "object"}, {"additionalProperties", false}, {"required", {"part", "lyrics"}},
					{"properties", {{"part", integer}, {"lyrics", {{"type", "array"}, {"items", lyricItem}}}}}},
				resultSchema("notes"), false},
			setLyrics);
		add(engine,
			{"lyrics.enter", 1,
				"Types lyrics over notes of a MIDI part, one syllable per note from the note from on, in the order of "
				"their starts (then pitches): text is split at spaces and after hyphens inside a word, so that "
				"\"hel-lo world _\" is \"hel-\", \"lo\", \"world\" and an extender. It fails if the text has more "
				"syllables than the part has notes from there on. A note's language stays, its pronunciation goes. "
				"Returns the notes that changed and next, the note after the last that got a syllable, or null.",
				{{"type", "object"}, {"additionalProperties", false}, {"required", {"part", "from", "text"}},
					{"properties", {{"part", integer}, {"from", integer}, {"text", {{"type", "string"}}}}}},
				{{"type", "object"}, {"required", {"notes", "next"}},
					{"properties", {{"notes", {{"type", "array"}}}, {"next", {{"type", {"integer", "null"}}}}}}},
				false},
			enterLyrics);
		const Json clearSchema = {{"type", "object"}, {"additionalProperties", false}, {"required", {"part"}},
			{"properties", rangeProperties}};
		add(engine,
			{"lyrics.clear", 1,
				"Takes the lyrics away from notes of a MIDI part: the notes named, else those that start from from "
				"(ticks from the part's start, default the start) up to but not including to (default the end). "
				"Returns the notes that changed.",
				clearSchema, resultSchema("notes"), false},
			clearLyrics);
		add(engine,
			{"lyrics.get", 1,
				"The lyrics of notes of a MIDI part, in the order of their starts: the notes named, else those that "
				"start from from (ticks from the part's start, default the start) up to but not including to "
				"(default the end). Each is {note, position, typed, text, hyphen, extender, language, phonemes}, "
				"typed the syllable as lyrics.set takes it; notes without lyrics are left out.",
				clearSchema, resultSchema("lyrics"), true},
			getLyrics);
	}
}
