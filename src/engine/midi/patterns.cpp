// SPDX-License-Identifier: GPL-3.0-or-later
// Patterns of the pattern editor (#181, reference manual pp. 895-937): the pattern.* commands, pattern presets and
// the notes pattern events play. Like every command that changes the project, each is one undo step and changes
// nothing if it fails (ProjectModel::addEdit). Playback (rendersnapshot.cpp) plays a pattern event's patternNotes.
#include "engine/midi/patterns.h"

#include "engine/document/drumtrack.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/dsp/dsp.h"
#include "engine/engine.h"
#include "engine/midi/drummaps.h"
#include "engine/midi/midivalues.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr std::array<const char*, 3> g_modes = {"drum", "mono", "poly"};
		constexpr std::array<const char*, 3> g_directions = {"forward", "backward", "alternating"};

		Json toJson(const PatternStep& step)
		{
			return {{"index", step.index}, {"length", step.length}, {"velocity", step.velocity},
				{"repeats", step.repeats}, {"offset", step.offset}, {"probability", step.probability},
				{"velocityVariance", step.velocityVariance}, {"gate", step.gate}};
		}

		Json toJson(const PatternLane& lane)
		{
			Json steps = Json::array();
			for (const PatternStep& step : lane.steps)
				steps.push_back(toJson(step));
			return {{"pitch", lane.pitch}, {"name", lane.name}, {"mute", lane.mute}, {"solo", lane.solo},
				{"length", lane.length},
				{"resolution", lane.resolution ? Json(midi::toString(*lane.resolution)) : Json(nullptr)},
				{"direction", g_directions.at(static_cast<size_t>(lane.direction))}, {"swing", lane.swing},
				{"offset", lane.offset}, {"steps", std::move(steps)}};
		}
	}

	Json toJson(const Pattern& pattern)
	{
		Json lanes = Json::array();
		for (const PatternLane& lane : pattern.lanes)
			lanes.push_back(toJson(lane));
		return {{"id", pattern.id}, {"track", pattern.track}, {"name", pattern.name},
			{"mode", g_modes.at(static_cast<size_t>(pattern.mode))}, {"length", pattern.length},
			{"resolution", midi::toString(pattern.resolution)},
			{"direction", g_directions.at(static_cast<size_t>(pattern.direction))}, {"swing", pattern.swing},
			{"lanes", std::move(lanes)}};
	}
}

namespace gnubase::engine::midi
{
	namespace
	{
		void check(bool condition, const std::string& message)
		{
			if (!condition)
				throw std::invalid_argument(message);
		}

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		template <size_t N>
		size_t indexOf(const std::array<const char*, N>& names, const Json& json, const std::string& name)
		{
			const auto text = json.get<std::string>();
			for (size_t i = 0; i < N; ++i)
				if (text == names.at(i))
					return i;
			std::string list;
			for (const char* each : names)
				list += (list.empty() ? "" : ", ") + std::string(each);
			throw std::invalid_argument(name + " must be one of " + list);
		}

		double number(
			const Json& json, const char* key, double fallback, double low, double high, const std::string& name)
		{
			const double value = json.value(key, fallback);
			check(value >= low && value <= high,
				name + key + " must be " + std::to_string(low) + " to " + std::to_string(high));
			return value;
		}

		int whole(const Json& json, const char* key, int fallback, int low, int high, const std::string& name)
		{
			const int value = json.value(key, fallback);
			check(value >= low && value <= high,
				name + key + " must be " + std::to_string(low) + " to " + std::to_string(high));
			return value;
		}

		NoteValue resolutionFrom(const Json& json, const std::string& name)
		{
			const std::optional<NoteValue> value = noteValueFromString(json.get<std::string>());
			check(value.has_value() && value->denominator <= 64,
				name + " must be a note value from 1/1 to 1/64, such as 1/16, 1/8T or 1/4.");
			return value.value_or(NoteValue{});
		}

		PatternStep stepFromJson(const Json& json, const std::string& name)
		{
			PatternStep step;
			step.index = whole(json, "index", 0, 0, g_maxPatternSteps - 1, name);
			step.length = whole(json, "length", 1, 1, g_maxPatternSteps, name);
			step.velocity = whole(json, "velocity", step.velocity, 1, 127, name);
			step.repeats = whole(json, "repeats", 1, 1, 10, name);
			step.offset = number(json, "offset", 0.0, -0.5, 0.5, name);
			step.probability = number(json, "probability", 1.0, 0.0, 1.0, name);
			step.velocityVariance = number(json, "velocityVariance", 0.0, 0.0, 1.0, name);
			step.gate = number(json, "gate", 1.0, 0.01, 1.0, name);
			return step;
		}

		PatternLane laneFromJson(const Json& json, const std::string& name)
		{
			PatternLane lane;
			lane.pitch = whole(json, "pitch", lane.pitch, 0, 127, name);
			lane.name = json.value("name", std::string());
			lane.mute = json.value("mute", false);
			lane.solo = json.value("solo", false);
			lane.length = whole(json, "length", 0, 0, g_maxPatternSteps, name);
			if (json.contains("resolution") && !json.at("resolution").is_null())
				lane.resolution = resolutionFrom(json.at("resolution"), name + "resolution");
			if (json.contains("direction"))
				lane.direction =
					static_cast<PlayDirection>(indexOf(g_directions, json.at("direction"), name + "direction"));
			lane.swing = number(json, "swing", 0.0, -1.0, 1.0, name);
			lane.offset = number(json, "offset", 0.0, -1.0, 1.0, name);
			const Json steps = json.value("steps", Json::array());
			for (size_t i = 0; i < steps.size(); ++i)
				lane.steps.push_back(stepFromJson(steps[i], name + "steps[" + std::to_string(i) + "]."));
			std::sort(lane.steps.begin(), lane.steps.end(),
				[](const PatternStep& a, const PatternStep& b) { return a.index < b.index; });
			return lane;
		}

		int laneLength(const Pattern& pattern, const PatternLane& lane)
		{
			return lane.length > 0 ? lane.length : pattern.length;
		}

		// Each lane once, its steps on it and one at each index; in mono mode at most one step at each position,
		// counting the steps tied to it, and the lanes as long as the pattern.
		void checkPattern(const Pattern& pattern)
		{
			std::set<int> pitches;
			std::vector<bool> taken(static_cast<size_t>(pattern.length), false);
			for (size_t i = 0; i < pattern.lanes.size(); ++i)
			{
				const PatternLane& lane = pattern.lanes[i];
				const std::string name = "lanes[" + std::to_string(i) + "].";
				check(pitches.insert(lane.pitch).second,
					name + "pitch " + std::to_string(lane.pitch) + " has a lane already");
				check(pattern.mode != PatternMode::Mono || (lane.length == 0 && !lane.resolution),
					name + "length and resolution are the pattern's in mono mode");
				const int length = laneLength(pattern, lane);
				for (size_t s = 0; s < lane.steps.size(); ++s)
				{
					const PatternStep& step = lane.steps[s];
					check(step.index < length && step.length <= length,
						name + "steps[" + std::to_string(s) + "] must lie on the lane's " + std::to_string(length) +
							" steps");
					check(s == 0 || lane.steps[s - 1].index != step.index,
						name + "steps[" + std::to_string(s) + "]: a step starts at " + std::to_string(step.index) +
							" already");
					if (pattern.mode != PatternMode::Mono)
						continue;
					for (int cell = step.index; cell < step.index + step.length; ++cell)
					{
						auto at = taken.at(static_cast<size_t>(cell % length));
						check(!at, name + "steps[" + std::to_string(s) + "]: mono mode plays one step at a time");
						taken.at(static_cast<size_t>(cell % length)) = true;
					}
				}
			}
		}

		// Poly to mono mode (p. 913): the lowest step at each position stays, harmonic voices and overlapping steps
		// go, and so do the lane controls' settings.
		void toMono(Pattern& pattern)
		{
			std::sort(pattern.lanes.begin(), pattern.lanes.end(),
				[](const PatternLane& a, const PatternLane& b) { return a.pitch < b.pitch; });
			std::vector<bool> taken(static_cast<size_t>(pattern.length), false);
			for (PatternLane& lane : pattern.lanes)
			{
				lane.length = 0;
				lane.resolution.reset();
				lane.direction = PlayDirection::Forward;
				lane.swing = 0.0;
				lane.offset = 0.0;
				std::vector<PatternStep> kept;
				for (PatternStep step : lane.steps)
				{
					if (step.index >= pattern.length)
						continue;
					step.length = std::min(step.length, pattern.length);
					bool free = true;
					for (int cell = step.index; cell < step.index + step.length; ++cell)
						free = free && !taken.at(static_cast<size_t>(cell % pattern.length));
					if (!free)
						continue;
					for (int cell = step.index; cell < step.index + step.length; ++cell)
						taken.at(static_cast<size_t>(cell % pattern.length)) = true;
					kept.push_back(step);
				}
				lane.steps = std::move(kept);
			}
		}

		std::vector<Pattern*> patternsOf(Project& project, ObjectId track)
		{
			std::vector<Pattern*> patterns;
			for (auto& [id, pattern] : project.patterns)
				if (pattern.track == track)
					patterns.push_back(&pattern);
			return patterns;
		}

		Pattern& findPattern(Project& project, ObjectId id)
		{
			const auto found = project.patterns.find(id);
			require(found != project.patterns.end(), "no pattern " + std::to_string(id));
			return found->second;
		}

		// What check throws as a command's error.
		template <typename Function> auto commandChecked(Function function)
		{
			try
			{
				return function();
			}
			catch (const std::invalid_argument& error)
			{
				throw CommandError(error.what());
			}
		}

		const Track& patternTrack(const Project& project, ObjectId id)
		{
			const auto found = project.trackById.find(id);
			require(found != project.trackById.end(), "no track " + std::to_string(id));
			require(found->second.type == TrackType::Midi || found->second.type == TrackType::Instrument,
				"patterns are on MIDI and instrument tracks");
			return found->second;
		}

		void change(Pattern& pattern, const Json& parameters)
		{
			pattern = commandChecked([&] { return patternFromJson(parameters, pattern); });
		}

		Json announce(const Pattern& pattern, const char* event, CommandContext& context)
		{
			Json result = {{"pattern", toJson(pattern)}};
			context.emit(event, result);
			return result;
		}

		// A new pattern of the track (New Pattern, p. 899). Drum mode starts with the lanes of a kick, a snare and
		// closed and open hi-hats, named after the track's drum map's sounds, or General MIDI's; on a drum track with
		// the lanes of the pads that play.
		Pattern newPattern(const Project& project, ObjectId track, PatternMode mode)
		{
			Pattern pattern;
			pattern.track = track;
			pattern.mode = mode;
			int count = 1;
			for (const auto& [id, other] : project.patterns)
				count += other.track == track ? 1 : 0;
			pattern.name = "Pattern " + std::to_string(count);
			if (mode != PatternMode::Drum)
				return pattern;
			// A drum track's: a lane per pad that plays, named after it (#182).
			if (const Channel* drums = drumChannelOf(project, track))
			{
				const std::vector<int> pads = playingDrumPads(*drums);
				for (const int pad : pads)
				{
					PatternLane lane;
					lane.pitch = pad;
					lane.name = drumPadName(project, *drums, pad);
					pattern.lanes.push_back(std::move(lane));
				}
				if (!pads.empty())
					return pattern;
			}
			const DrumMap* map = drumMapOf(project, track);
			const DrumMap gm = gmDrumMap();
			for (const int pitch : {36, 38, 42, 46})
			{
				PatternLane lane;
				lane.pitch = pitch;
				lane.name = (map != nullptr ? *map : gm).sounds.at(static_cast<size_t>(pitch)).name;
				pattern.lanes.push_back(std::move(lane));
			}
			return pattern;
		}

		Json addPattern(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			MidiPart* part = nullptr;
			if (parameters.contains("part"))
			{
				const auto found = project.midiParts.find(parameters.at("part").get<ObjectId>());
				require(found != project.midiParts.end(), "no MIDI part " + parameters.at("part").dump());
				part = &found->second;
			}
			ObjectId track = 0;
			if (parameters.contains("track"))
				track = parameters.at("track").get<ObjectId>();
			else if (part != nullptr)
				track = part->track;
			Pattern pattern;
			if (parameters.contains("copy"))
			{
				pattern = findPattern(project, parameters.at("copy").get<ObjectId>());
				pattern.name += " Copy";
				track = track != 0 ? track : pattern.track;
			}
			else
			{
				require(track != 0, "pattern.add needs a track, a part or a copy");
				const Json mode = parameters.value("mode", Json("drum"));
				pattern = newPattern(project, track,
					commandChecked([&mode] { return static_cast<PatternMode>(indexOf(g_modes, mode, "mode")); }));
			}
			pattern.track = track;
			patternTrack(project, pattern.track);
			Json changes = parameters;
			for (const char* key : {"copy", "track", "part", "id"})
				changes.erase(key);
			if (parameters.contains("copy"))
			{
				change(pattern, changes);
			}
			else
			{
				changes.erase("mode"); // newPattern made it in that mode
				change(pattern, changes);
			}
			pattern.id = project.newId();
			project.patterns[pattern.id] = pattern;
			Json result = announce(pattern, "pattern.added", context);
			if (part != nullptr)
			{
				part->pattern = pattern.id;
				part->patternOffset = 0; // the new pattern plays from the part's start
				context.emit("midiPart.changed", {{"part", toJson(*part)}});
			}
			return result;
		}

		Json setPattern(Project& project, CommandContext& context)
		{
			Json changes = context.parameters();
			Pattern& pattern = findPattern(project, changes.at("pattern").get<ObjectId>());
			for (const char* key : {"pattern", "id", "track"})
				changes.erase(key);
			change(pattern, changes);
			return announce(pattern, "pattern.changed", context);
		}

		Json removePattern(Project& project, CommandContext& context)
		{
			const ObjectId id = findPattern(project, context.parameters().at("pattern").get<ObjectId>()).id;
			project.patterns.erase(id);
			for (auto it = project.midiParts.begin(); it != project.midiParts.end();)
			{
				if (it->second.pattern != id)
				{
					++it;
					continue;
				}
				context.emit("midiPart.removed", {{"part", it->first}});
				it = project.midiParts.erase(it);
			}
			context.emit("pattern.removed", {{"pattern", id}});
			return Json::object();
		}

		time::Ticks partTicks(const Project& project, const MidiPart& part)
		{
			const time::Position end{part.position.base, part.position.value + part.length};
			return time::toTicks(end, project.tempo, project.sampleRate) -
				time::toTicks(part.position, project.tempo, project.sampleRate);
		}

		// Convert Pattern Event to MIDI Part (p. 937): the part gets the notes it played and plays them from then on.
		Json convertPattern(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const auto found = project.midiParts.find(parameters.at("part").get<ObjectId>());
			require(found != project.midiParts.end(), "no MIDI part " + parameters.at("part").dump());
			MidiPart& part = found->second;
			require(part.pattern != 0, "the part isn't a pattern event");
			findPattern(project, part.pattern);
			const std::map<ObjectId, Note> played = playedNotes(project, part);
			part.notes.clear();
			part.hiddenNotes.clear();
			for (auto [index, note] : played)
			{
				note.id = project.newId();
				part.notes[note.id] = note;
			}
			part.pattern = 0;
			part.patternOffset = 0;
			Json result = {{"part", toJson(part)}};
			context.emit("midiPart.changed", result);
			return result;
		}

		// A pattern preset (p. 932): the track's patterns, in a JSON file.
		Json exportPatterns(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const ObjectId track = patternTrack(project, parameters.at("track").get<ObjectId>()).id;
			Json patterns = Json::array();
			for (const Pattern* pattern : patternsOf(project, track))
			{
				Json json = toJson(*pattern);
				json.erase("id");
				json.erase("track");
				patterns.push_back(std::move(json));
			}
			require(!patterns.empty(), "the track has no patterns");
			const std::string path = parameters.at("path").get<std::string>();
			std::ofstream out(std::filesystem::u8path(path), std::ios::binary | std::ios::trunc);
			out << Json{{"patternPreset", 1}, {"patterns", patterns}}.dump(1, '\t');
			out.close();
			require(static_cast<bool>(out), "can't write " + path);
			return Json::object();
		}

		Json importPatterns(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const ObjectId track = patternTrack(project, parameters.at("track").get<ObjectId>()).id;
			const std::string path = parameters.at("path").get<std::string>();
			std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
			require(static_cast<bool>(in), "can't open " + path);
			const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
			const Json file = Json::parse(text, nullptr, false);
			require(file.is_object() && file.contains("patternPreset") && file.value("patterns", Json()).is_array(),
				path + ": the file isn't a pattern preset");
			std::vector<Pattern> loaded;
			for (const Json& item : file.at("patterns"))
			{
				Pattern pattern;
				pattern.mode = PatternMode::Drum;
				try
				{
					// The mode first, so that the lanes are the file's, not cleared by switching modes.
					if (item.contains("mode"))
						pattern.mode = static_cast<PatternMode>(indexOf(g_modes, item.at("mode"), "mode"));
					Json fields = item;
					fields.erase("id");
					fields.erase("track");
					fields.erase("mode");
					pattern = patternFromJson(fields, pattern);
				}
				catch (const std::exception& error)
				{
					throw CommandError(path + ": " + error.what());
				}
				loaded.push_back(std::move(pattern));
			}
			Json result = {{"patterns", Json::array()}};
			for (Pattern& pattern : loaded)
			{
				pattern.track = track;
				pattern.id = project.newId();
				project.patterns[pattern.id] = pattern;
				result.at("patterns").push_back(announce(pattern, "pattern.added", context).at("pattern"));
			}
			return result;
		}
	}

	std::map<ObjectId, Note> patternNotes(const Pattern& pattern, time::Ticks from, time::Ticks length)
	{
		std::map<ObjectId, Note> notes;
		const bool solo =
			std::any_of(pattern.lanes.begin(), pattern.lanes.end(), [](const PatternLane& lane) { return lane.solo; });
		const time::Ticks to = from + length;
		for (const PatternLane& lane : pattern.lanes)
		{
			if (lane.mute || (solo && !lane.solo))
				continue;
			const int steps = laneLength(pattern, lane);
			const time::Ticks step = lane.resolution.value_or(pattern.resolution).ticks();
			const time::Ticks cycle = steps * step;
			const double swing = std::clamp(pattern.swing + lane.swing, -1.0, 1.0);
			const PlayDirection direction =
				lane.direction == PlayDirection::Forward ? pattern.direction : lane.direction;
			// Swing and offsets move a step by less than two steps, and the sub-steps of a tie that wraps past the
			// lane's end play up to its length into the next cycle: the repeats whose notes can fall between from and
			// to. Before the pattern's start (from below 0: a start sized earlier) its repeats go on.
			int longest = 1;
			for (const PatternStep& each : lane.steps)
				longest = std::max(longest, each.length);
			const time::Ticks low = from - ((longest + 1) * step);
			int64_t repeat = low >= 0 ? low / cycle : 0;
			if (from < 0)
				repeat = ((low + 1) / cycle) - 1; // rounded down
			for (; repeat * cycle < to + (2 * step); ++repeat)
			{
				const bool backward = direction == PlayDirection::Backward ||
					(direction == PlayDirection::Alternating && ((repeat % 2) + 2) % 2 == 1);
				for (const PatternStep& each : lane.steps)
				{
					// Backward, a step with the steps tied to it plays where the last of them is forward.
					const int slot =
						backward ? (((steps - each.index - each.length) % steps) + steps) % steps : each.index;
					auto start = static_cast<double>((repeat * cycle) + (slot * step));
					if (slot % 2 == 1)
						start += swing * static_cast<double>(step) / 2.0;
					start += (lane.offset + each.offset) * static_cast<double>(step);
					const double sub = static_cast<double>(each.length * step) / each.repeats;
					for (int r = 0; r < each.repeats; ++r)
					{
						time::Ticks position = std::llround(start + (r * sub));
						// A pattern that starts with the event plays a step moved before it at its start.
						if (from >= 0)
							position = std::max<time::Ticks>(position, 0);
						if (position < from || position >= to)
							continue;
						Note note;
						note.id = notes.size() + 1;
						note.position = position - from;
						note.length = std::max<time::Ticks>(std::llround(sub * each.gate), 1);
						note.pitch = static_cast<uint8_t>(lane.pitch);
						note.velocity = velocityFromMidi1(static_cast<uint8_t>(each.velocity));
						note.probability = each.probability;
						note.velocityVariance = each.velocityVariance;
						notes[note.id] = note;
					}
				}
			}
		}
		return notes;
	}

	std::map<ObjectId, Note> playedNotes(const Project& project, const MidiPart& part)
	{
		const auto pattern = project.patterns.find(part.pattern);
		if (part.pattern == 0 || pattern == project.patterns.end())
			return part.notes;
		return patternNotes(pattern->second, part.patternOffset, partTicks(project, part));
	}

	void adoptPatterns(Project& project, CommandContext& context)
	{
		std::map<std::pair<ObjectId, ObjectId>, ObjectId> copies; // by the track and the pattern copied
		for (auto& [id, part] : project.midiParts)
		{
			const auto found = project.patterns.find(part.pattern);
			if (part.pattern == 0 || found == project.patterns.end() || found->second.track == part.track)
				continue;
			const ObjectId source = found->second.track;
			if (copies.count({part.track, part.pattern}) == 0)
			{
				const bool own = std::any_of(project.midiParts.begin(), project.midiParts.end(),
					[&project, track = part.track](const auto& each)
					{
						const auto played = project.patterns.find(each.second.pattern);
						return each.second.track == track && played != project.patterns.end() &&
							played->second.track == track;
					});
				std::vector<Pattern> copied;
				for (const Pattern* each : patternsOf(project, source))
					if (each->id == part.pattern || (!own && copies.count({part.track, each->id}) == 0))
						copied.push_back(*each);
				for (Pattern& copy : copied)
				{
					const ObjectId original = copy.id;
					const ObjectId origin = copy.copiedFrom;
					copy.track = part.track;
					copy.copiedFrom = original;
					// A copy of it that the track has already, from a copy before and unchanged since, plays it again,
					// as does the pattern it is a copy of, on its way back (#1347); an equal pattern that isn't its
					// copy doesn't.
					const auto same = std::find_if(project.patterns.begin(), project.patterns.end(),
						[&copy, origin](const auto& each)
						{
							Pattern other = each.second;
							other.id = copy.id;
							if (origin != 0 && each.first == origin)
								other.copiedFrom = copy.copiedFrom;
							return other == copy;
						});
					if (same != project.patterns.end())
					{
						copies[{part.track, original}] = same->first;
						continue;
					}
					copy.id = project.newId();
					project.patterns[copy.id] = copy;
					copies[{part.track, original}] = copy.id;
					announce(copy, "pattern.added", context);
				}
			}
			part.pattern = copies.at({part.track, part.pattern});
			context.emit("midiPart.changed", {{"part", toJson(part)}});
		}
		for (auto it = project.patterns.begin(); it != project.patterns.end();)
		{
			if (project.trackById.count(it->second.track) != 0)
			{
				++it;
				continue;
			}
			context.emit("pattern.removed", {{"pattern", it->first}});
			it = project.patterns.erase(it);
		}
	}

	Pattern patternFromJson(const Json& json, Pattern pattern)
	{
		pattern.id = json.value("id", pattern.id);
		pattern.track = json.value("track", pattern.track);
		pattern.name = json.value("name", pattern.name);
		if (json.contains("mode"))
		{
			const auto mode = static_cast<PatternMode>(indexOf(g_modes, json.at("mode"), "mode"));
			// Drum and melodic mode don't convert: switching clears the pattern (p. 913).
			if ((mode == PatternMode::Drum) != (pattern.mode == PatternMode::Drum))
				pattern.lanes.clear();
			pattern.mode = mode;
			if (mode == PatternMode::Mono)
				toMono(pattern);
		}
		const int before = pattern.length;
		pattern.length = whole(json, "length", pattern.length, 1, g_maxPatternSteps, "");
		// A shorter Number of Steps drops the steps that no longer fit on the lanes that follow it and ends the ties
		// of the others at the lanes' end; lanes given with it must fit it.
		if (pattern.length < before && !json.contains("lanes"))
			for (PatternLane& lane : pattern.lanes)
			{
				if (lane.length > 0)
					continue;
				const int length = pattern.length;
				lane.steps.erase(std::remove_if(lane.steps.begin(), lane.steps.end(),
									 [length](const PatternStep& step) { return step.index >= length; }),
					lane.steps.end());
				for (PatternStep& step : lane.steps)
					step.length = std::min(step.length, length - step.index);
			}
		if (json.contains("resolution"))
			pattern.resolution = resolutionFrom(json.at("resolution"), "resolution");
		if (json.contains("direction"))
			pattern.direction = static_cast<PlayDirection>(indexOf(g_directions, json.at("direction"), "direction"));
		pattern.swing = number(json, "swing", pattern.swing, -1.0, 1.0, "");
		if (json.contains("lanes"))
		{
			pattern.lanes.clear();
			const Json& lanes = json.at("lanes");
			for (size_t i = 0; i < lanes.size(); ++i)
				pattern.lanes.push_back(laneFromJson(lanes[i], "lanes[" + std::to_string(i) + "]."));
		}
		checkPattern(pattern);
		return pattern;
	}

	std::vector<std::pair<int, int>> patternStepInput(
		Pattern& pattern, const std::vector<std::pair<int, int>>& notes, int index, int length)
	{
		check(!notes.empty(), "step input needs a note");
		check(index >= 0 && index < pattern.length, "the step input cursor isn't within the pattern");
		check(length >= 1 && length <= pattern.length, "step length must be 1 to the pattern's length");
		std::vector<std::pair<int, int>> inserted;
		std::vector<std::pair<int, int>> chosen = notes;
		if (pattern.mode == PatternMode::Mono)
			chosen.resize(1);
		for (const auto& [pitch, velocity] : chosen)
		{
			check(pitch >= 0 && pitch <= 127, "pitch must be 0 to 127");
			check(velocity >= 1 && velocity <= 127, "velocity must be 1 to 127");
			PatternLane* target = nullptr;
			for (PatternLane& each : pattern.lanes)
				if (each.pitch == pitch)
				{
					target = &each;
					break;
				}
			if (target == nullptr)
			{
				pattern.lanes.push_back(PatternLane{});
				target = &pattern.lanes.back();
				target->pitch = pitch;
			}
			const int laneLen = laneLength(pattern, *target);
			check(index < laneLen, "the step doesn't fit the lane's length");
			const int span = std::min(length, laneLen);
			const auto overlaps = [laneLen](int start, int span, int otherStart, int otherSpan)
			{
				for (int offset = 0; offset < span; ++offset)
				{
					const int cell = (((start + offset) % laneLen) + laneLen) % laneLen;
					const int at = (((cell - otherStart) % laneLen) + laneLen) % laneLen;
					if (at < otherSpan)
						return true;
				}
				return false;
			};
			const auto covered = [&](const PatternStep& step)
			{ return overlaps(index, span, step.index, std::min(step.length, laneLen)); };
			if (pattern.mode == PatternMode::Mono)
				for (PatternLane& each : pattern.lanes)
					each.steps.erase(std::remove_if(each.steps.begin(), each.steps.end(), covered), each.steps.end());
			else
				target->steps.erase(
					std::remove_if(target->steps.begin(), target->steps.end(), covered), target->steps.end());
			PatternStep step;
			step.index = index;
			step.length = span;
			step.velocity = velocity;
			target->steps.push_back(step);
			std::sort(target->steps.begin(), target->steps.end(),
				[](const PatternStep& a, const PatternStep& b) { return a.index < b.index; });
			inserted.emplace_back(pitch, index);
		}
		checkPattern(pattern);
		return inserted;
	}

	namespace
	{
		// The generators in the inspector (reference manual pp. 905-912, docs/features/pattern-editor.md):
		// pattern.generate.
		constexpr std::array<const char*, 8> g_instruments = {
			"kick", "snare", "lowTom", "midTom", "highTom", "cymbal", "openHiHat", "closedHiHat"};

		constexpr std::array<const char*, 8> g_shapes = {
			"up", "down", "upDown", "downUp", "zigzag", "steps", "peak", "valley"};

		// A shape's contour value for step i of count, in intervals of pitchSpread.
		int shapeOffset(const std::string& shape, int i, int count)
		{
			if (shape == "up")
				return i;
			if (shape == "down")
				return -i;
			if (shape == "upDown")
				return std::min(i, count - i);
			if (shape == "downUp")
				return -std::min(i, count - i);
			if (shape == "zigzag")
				return i + (i % 2) - (i / 2);
			if (shape == "steps")
				return 2 * (i / 2);
			const int steep = std::min(2 * i, 2 * (count - 1 - i));
			return shape == "peak" ? steep : -steep;
		}

		void sortSteps(PatternLane& lane)
		{
			std::sort(lane.steps.begin(), lane.steps.end(),
				[](const PatternStep& a, const PatternStep& b) { return a.index < b.index; });
		}

		void sortLanes(Pattern& pattern)
		{
			std::stable_sort(pattern.lanes.begin(), pattern.lanes.end(),
				[](const PatternLane& a, const PatternLane& b) { return a.pitch < b.pitch; });
		}

		PatternStep newStep(int index)
		{
			PatternStep step;
			step.index = index;
			return step;
		}

		PatternLane& laneFor(std::vector<PatternLane>& lanes, int pitch)
		{
			for (PatternLane& lane : lanes)
				if (lane.pitch == pitch)
					return lane;
			PatternLane lane;
			lane.pitch = pitch;
			lanes.push_back(std::move(lane));
			return lanes.back();
		}

		PatternLane& selectedLane(Pattern& pattern, const Json& parameters)
		{
			int pitch = pattern.lanes.empty() ? -1 : pattern.lanes.front().pitch;
			if (parameters.contains("lane"))
				pitch = parameters.at("lane").get<int>();
			require(pitch >= 0, "the pattern has no step lane; give lane");
			for (PatternLane& lane : pattern.lanes)
				if (lane.pitch == pitch)
					return lane;
			throw CommandError("no step lane at pitch " + std::to_string(pitch));
		}

		std::vector<std::pair<int, int>> selectedSteps(const Json& parameters)
		{
			std::vector<std::pair<int, int>> selected;
			if (!parameters.contains("selection"))
				return selected;
			const Json& list = parameters.at("selection");
			check(list.is_array(), "selection must be an array of {pitch, index}");
			for (size_t i = 0; i < list.size(); ++i)
			{
				const Json& one = list[i];
				const std::string name = "selection[" + std::to_string(i) + "].";
				check(one.is_object(), name + " must be an object");
				selected.emplace_back(
					whole(one, "pitch", 60, 0, 127, name), whole(one, "index", 0, 0, g_maxPatternSteps - 1, name));
			}
			return selected;
		}

		dsp::Random randomFor(const Json& parameters)
		{
			if (parameters.contains("seed"))
			{
				const int64_t seed = parameters.at("seed").get<int64_t>();
				check(seed >= 0 && seed <= 0xFFFFFFFFLL, "seed must be 0 to 4294967295");
				return dsp::Random(static_cast<uint32_t>(seed));
			}
			std::random_device device;
			const uint32_t seed = (static_cast<uint32_t>(device()) << 16) ^ static_cast<uint32_t>(device());
			return dsp::Random(seed);
		}

		double chance(dsp::Random& random)
		{
			return random.uniform();
		}

		int between(dsp::Random& random, int low, int high)
		{
			const int span = high - low + 1;
			return low + (span > 0 ? static_cast<int>(random.next() % static_cast<uint32_t>(span)) : 0);
		}

		using StepPlace = std::pair<int, int>; // pitch and index

		bool laneHasStep(const PatternLane* lane, int index)
		{
			return lane != nullptr &&
				std::any_of(lane->steps.begin(), lane->steps.end(),
					[index](const PatternStep& step) { return step.index == index; });
		}

		void dropEmptyLanes(Pattern& pattern)
		{
			if (pattern.mode == PatternMode::Drum)
				return;
			pattern.lanes.erase(std::remove_if(pattern.lanes.begin(), pattern.lanes.end(),
									[](const PatternLane& lane) { return lane.steps.empty(); }),
				pattern.lanes.end());
		}

		PatternLane* findLane(std::vector<PatternLane>& lanes, int pitch);
		bool monoFreeAt(const std::vector<PatternLane>& lanes, int index, int length);

		void everySteps(Pattern& pattern, const Json& parameters)
		{
			PatternLane& lane = selectedLane(pattern, parameters);
			const int every = whole(parameters, "every", 4, 2, g_maxPatternSteps, "");
			const int length = laneLength(pattern, lane);
			lane.steps.clear();
			for (int index = 0; index < length; index += every)
				lane.steps.push_back(newStep(index));
		}

		// Euclidean (pp. 905, 911): pulses distributed as evenly as possible over the lane, rotated by rotation; with
		// no pulses given, rotation rotates the lane's steps.
		void euclideanSteps(Pattern& pattern, const Json& parameters)
		{
			PatternLane& lane = selectedLane(pattern, parameters);
			const int length = laneLength(pattern, lane);
			const int rotation = whole(parameters, "rotation", 0, -(g_maxPatternSteps - 1), g_maxPatternSteps - 1, "");
			const int turn = ((rotation % length) + length) % length;
			if (!parameters.contains("pulses"))
			{
				for (PatternStep& step : lane.steps)
					step.index = (step.index + turn) % length;
				sortSteps(lane);
				return;
			}
			const int pulses = std::min(whole(parameters, "pulses", 4, 1, g_maxPatternSteps, ""), length);
			lane.steps.clear();
			std::set<int> indexes;
			for (int i = 0; i < pulses; ++i)
			{
				const int position = static_cast<int>(std::floor(i * static_cast<double>(length) / pulses));
				indexes.insert((position + turn) % length);
			}
			for (const int index : indexes)
				lane.steps.push_back(newStep(index));
		}

		void nudgeSteps(Pattern& pattern, const Json& parameters, std::vector<StepPlace>* after)
		{
			const std::string direction = parameters.value("direction", std::string("left"));
			check(direction == "left" || direction == "right", "direction must be left or right");
			const int by = whole(parameters, "by", 1, 1, g_maxPatternSteps - 1, "");
			const int delta = direction == "right" ? by : -by;
			const auto selected = selectedSteps(parameters);
			const bool chosen = !selected.empty();
			const std::set<std::pair<int, int>> selection(selected.begin(), selected.end());
			if (pattern.mode == PatternMode::Mono)
			{
				// Mono mode plays the lanes together: all steps move and wrap at the pattern's end.
				for (PatternLane& lane : pattern.lanes)
				{
					for (PatternStep& step : lane.steps)
					{
						const int before = step.index;
						step.index = (((step.index + delta) % pattern.length) + pattern.length) % pattern.length;
						if (after != nullptr && chosen && selection.count({lane.pitch, before}) != 0)
							after->emplace_back(lane.pitch, step.index);
					}
					sortSteps(lane);
				}
				return;
			}
			const bool oneLane = parameters.contains("lane");
			const int lanePitch = oneLane ? parameters.at("lane").get<int>() : -1;
			if (oneLane)
				selectedLane(pattern, parameters);
			for (PatternLane& lane : pattern.lanes)
			{
				if (oneLane && lane.pitch != lanePitch)
					continue;
				const int length = laneLength(pattern, lane);
				std::vector<PatternStep> kept;
				std::vector<std::pair<int, PatternStep>> moved;
				for (const PatternStep& step : lane.steps)
				{
					if (chosen && selection.count({lane.pitch, step.index}) == 0)
					{
						kept.push_back(step);
						continue;
					}
					PatternStep copy = step;
					const int before = copy.index;
					copy.index = (((step.index + delta) % length) + length) % length;
					if (after != nullptr && chosen && selection.count({lane.pitch, before}) != 0)
						after->emplace_back(lane.pitch, copy.index);
					moved.emplace_back(copy.index, copy);
				}
				if (moved.empty())
					continue;
				// A moved step replaces the step at its destination.
				for (const auto& entry : moved)
				{
					const int index = entry.first;
					kept.erase(std::remove_if(kept.begin(), kept.end(),
								   [index](const PatternStep& each) { return each.index == index; }),
						kept.end());
					kept.push_back(entry.second);
				}
				lane.steps = std::move(kept);
				sortSteps(lane);
			}
		}

		double instrumentScale(const Json& parameters)
		{
			const std::string instrument = parameters.value("instrument", std::string("kick"));
			size_t found = g_instruments.size();
			for (size_t i = 0; i < g_instruments.size(); ++i)
				if (instrument == g_instruments[i])
				{
					found = i;
					break;
				}
			check(found < g_instruments.size(),
				"instrument must be one of kick, snare, lowTom, midTom, highTom, cymbal, openHiHat, closedHiHat");
			// How many steps the density creates changes with the sound (p. 906).
			static constexpr std::array<double, 8> scales = {1.0, 0.8, 0.7, 0.7, 0.7, 0.4, 0.5, 1.0};
			return scales.at(found);
		}

		void randomizeDrum(Pattern& pattern, const Json& parameters, dsp::Random& random)
		{
			const double density = number(parameters, "density", 0.5, 0.0, 1.0, "") * instrumentScale(parameters);
			const auto selected = selectedSteps(parameters);
			if (!selected.empty())
			{
				const std::set<std::pair<int, int>> selection(selected.begin(), selected.end());
				for (PatternLane& lane : pattern.lanes)
				{
					std::vector<PatternStep> kept;
					for (const PatternStep& step : lane.steps)
					{
						if (selection.count({lane.pitch, step.index}) == 0)
							kept.push_back(step);
						else if (chance(random) < density)
							kept.push_back(newStep(step.index));
					}
					lane.steps = std::move(kept);
				}
				return;
			}
			PatternLane& lane = selectedLane(pattern, parameters);
			const int length = laneLength(pattern, lane);
			lane.steps.clear();
			for (int index = 0; index < length; ++index)
				if (chance(random) < density)
					lane.steps.push_back(newStep(index));
		}

		// Randomization in melodic mode (pp. 909, 918): steps from the start, each with a pitch from the Jumps range
		// around pitch (or the previous pitch with the Repeats chance) and a length of tieMin or tieMax (the Ties
		// chance); the selected steps only when given.
		void randomizeMelodic(
			Pattern& pattern, const Json& parameters, dsp::Random& random, std::vector<StepPlace>* after)
		{
			require(pattern.mode != PatternMode::Drum, "randomize in melodic mode needs a mono or poly pattern");
			const int length = pattern.length;
			const double density = number(parameters, "density", 1.0, 0.0, 1.0, "");
			const double ties = number(parameters, "ties", 0.0, 0.0, 1.0, "");
			const int tieMax = std::min(whole(parameters, "tieMax", 1, 1, g_maxPatternSteps, ""), length);
			const int tieMin = std::min(whole(parameters, "tieMin", 1, 1, g_maxPatternSteps, ""), tieMax);
			const double repeats = number(parameters, "repeats", 0.0, 0.0, 1.0, "");
			const int jumps = whole(parameters, "jumps", 4, 0, 24, "");
			const int base = whole(parameters, "pitch", 60, 0, 127, "");
			const auto selected = selectedSteps(parameters);
			const auto nextPitch = [&](bool& hasPrevious, int& previous)
			{
				if (hasPrevious && chance(random) < repeats)
					return previous;
				return std::clamp(base + between(random, -jumps, jumps), 0, 127);
			};
			if (!selected.empty())
			{
				const std::set<std::pair<int, int>> selection(selected.begin(), selected.end());
				struct Earlier
				{
					int pitch;
					int index;
				};
				std::vector<Earlier> chosen;
				std::vector<PatternLane> lanes = pattern.lanes;
				for (PatternLane& lane : lanes)
				{
					std::vector<PatternStep> kept;
					for (const PatternStep& step : lane.steps)
					{
						if (selection.count({lane.pitch, step.index}) != 0)
							chosen.push_back({lane.pitch, step.index});
						else
							kept.push_back(step);
					}
					lane.steps = std::move(kept);
				}
				std::sort(chosen.begin(), chosen.end(), [](const Earlier& a, const Earlier& b)
					{ return std::tie(a.index, a.pitch) < std::tie(b.index, b.pitch); });
				int previous = base;
				bool hasPrevious = false;
				for (const Earlier& each : chosen)
				{
					if (chance(random) >= density)
						continue;
					const int pitch = nextPitch(hasPrevious, previous);
					int span = std::min(chance(random) < ties ? tieMax : tieMin, length - each.index);
					const auto open = [&lanes, &each](int at)
					{
						if (at < 0 || at > 127)
							return false;
						for (const PatternLane& lane : lanes)
							if (lane.pitch == at)
								return !laneHasStep(&lane, each.index);
						return true;
					};
					int landing = pitch;
					if (!open(landing))
						landing = each.pitch;
					if (!open(landing))
					{
						for (int distance = 1; distance <= 127; ++distance)
							if (open(pitch - distance))
							{
								landing = pitch - distance;
								break;
							}
							else if (open(pitch + distance))
							{
								landing = pitch + distance;
								break;
							}
					}
					if (!open(landing))
						continue;
					if (pattern.mode == PatternMode::Mono)
					{
						while (span > 1 && !monoFreeAt(lanes, each.index, span))
							--span;
						if (!monoFreeAt(lanes, each.index, span))
							continue;
					}
					PatternLane* lane = findLane(lanes, landing);
					if (lane == nullptr)
					{
						lanes.push_back(PatternLane{});
						lane = &lanes.back();
						lane->pitch = landing;
					}
					PatternStep step = newStep(each.index);
					step.length = span;
					lane->steps.push_back(step);
					if (after != nullptr)
						after->emplace_back(landing, each.index);
					previous = landing;
					hasPrevious = true;
				}
				for (PatternLane& lane : lanes)
					sortSteps(lane);
				pattern.lanes = std::move(lanes);
				sortLanes(pattern);
				return;
			}
			pattern.lanes.clear();
			std::map<int, PatternLane> lanes;
			int index = 0;
			int previous = base;
			bool hasPrevious = false;
			while (index < length)
			{
				if (chance(random) >= density)
				{
					++index;
					continue;
				}
				const int pitch = nextPitch(hasPrevious, previous);
				const int span = std::min(chance(random) < ties ? tieMax : tieMin, length - index);
				PatternLane& lane = lanes[pitch];
				lane.pitch = pitch;
				PatternStep step = newStep(index);
				step.length = span;
				lane.steps.push_back(step);
				previous = pitch;
				hasPrevious = true;
				index += span;
			}
			for (auto& [pitch, lane] : lanes)
			{
				sortSteps(lane);
				pattern.lanes.push_back(std::move(lane));
			}
		}

		void shapeSteps(Pattern& pattern, const Json& parameters)
		{
			require(pattern.mode != PatternMode::Drum, "shapes need a melodic pattern");
			const std::string shape = parameters.value("shape", std::string("up"));
			if (!std::any_of(g_shapes.begin(), g_shapes.end(), [&shape](const char* name) { return shape == name; }))
				throw CommandError("shape must be one of up, down, upDown, downUp, zigzag, steps, peak, valley");
			const int stepAmount = whole(parameters, "stepAmount", 8, 1, g_maxPatternSteps, "");
			const int spread = whole(parameters, "pitchSpread", 2, 0, 24, "");
			const int base = whole(parameters, "pitch", 60, 0, 127, "");
			const auto selected = selectedSteps(parameters);
			int start = 0;
			int count = std::min(stepAmount, pattern.length);
			if (selected.empty())
			{
				pattern.lanes.clear();
			}
			else
			{
				int first = g_maxPatternSteps;
				int last = -1;
				for (const auto& [pitch, index] : selected)
				{
					(void)pitch;
					first = std::min(first, index);
					last = std::max(last, index);
				}
				start = std::min(first, pattern.length - 1);
				count = std::min(stepAmount, std::min(last, pattern.length - 1) - start + 1);
				for (PatternLane& lane : pattern.lanes)
				{
					std::vector<PatternStep> kept;
					for (const PatternStep& step : lane.steps)
						if (step.index < start || step.index >= start + count)
							kept.push_back(step);
					lane.steps = std::move(kept);
				}
			}
			for (int i = 0; i < count; ++i)
			{
				const int pitch = std::clamp(base + (shapeOffset(shape, i, count) * spread), 0, 127);
				PatternLane& lane = laneFor(pattern.lanes, pitch);
				lane.steps.push_back(newStep(start + i));
			}
			for (PatternLane& lane : pattern.lanes)
				sortSteps(lane);
			sortLanes(pattern);
		}

		PatternLane* findLane(std::vector<PatternLane>& lanes, int pitch)
		{
			for (PatternLane& lane : lanes)
				if (lane.pitch == pitch)
					return &lane;
			return nullptr;
		}

		bool monoFreeAt(const std::vector<PatternLane>& lanes, int index, int length)
		{
			for (const PatternLane& lane : lanes)
				for (const PatternStep& step : lane.steps)
					if (step.index < index + length && index < step.index + step.length)
						return false;
			return true;
		}

		// Variation (pp. 912, 923): moves steps' pitches by up to amount * 12 semitones, keeping their timing and
		// parameters; the selected steps, or all.
		void variationSteps(
			Pattern& pattern, const Json& parameters, dsp::Random& random, std::vector<StepPlace>* after)
		{
			require(pattern.mode != PatternMode::Drum, "variation needs a melodic pattern");
			const double amount = number(parameters, "amount", 0.5, 0.0, 1.0, "");
			const int range = static_cast<int>(std::lround(amount * 12.0));
			const auto selected = selectedSteps(parameters);
			const bool chosen = !selected.empty();
			const std::set<std::pair<int, int>> selection(selected.begin(), selected.end());
			if (range == 0)
			{
				if (after != nullptr && chosen)
					for (const PatternLane& lane : pattern.lanes)
						for (const PatternStep& step : lane.steps)
							if (selection.count({lane.pitch, step.index}) != 0)
								after->emplace_back(lane.pitch, step.index);
				return;
			}
			struct Affected
			{
				int pitch;
				int index;
			};
			std::vector<Affected> affected;
			for (const PatternLane& lane : pattern.lanes)
				for (const PatternStep& step : lane.steps)
					if (!chosen || selection.count({lane.pitch, step.index}) != 0)
						affected.push_back({lane.pitch, step.index});
			std::vector<PatternLane> lanes = pattern.lanes;
			for (const Affected& each : affected)
			{
				PatternLane* source = findLane(lanes, each.pitch);
				if (source == nullptr)
					continue;
				const auto found = std::find_if(source->steps.begin(), source->steps.end(),
					[&each](const PatternStep& step) { return step.index == each.index; });
				if (found == source->steps.end())
					continue;
				const PatternStep step = *found;
				source->steps.erase(found);
				const int pitch = std::clamp(each.pitch + between(random, -range, range), 0, 127);
				const PatternLane* dest = findLane(lanes, pitch);
				const bool fits = pattern.mode == PatternMode::Mono ? monoFreeAt(lanes, step.index, step.length)
																	: !laneHasStep(dest, step.index);
				if (fits)
				{
					PatternLane& landed = laneFor(lanes, pitch);
					landed.steps.push_back(step);
					sortSteps(landed);
					if (after != nullptr && chosen)
						after->emplace_back(pitch, step.index);
				}
				else
				{
					source->steps.push_back(step);
					sortSteps(*source);
					if (after != nullptr && chosen)
						after->emplace_back(each.pitch, each.index);
				}
			}
			pattern.lanes = std::move(lanes);
			sortLanes(pattern);
		}

		void densitySteps(Pattern& pattern, const Json& parameters, dsp::Random& random)
		{
			const double density = number(parameters, "density", 0.0, -1.0, 1.0, "");
			const auto selected = selectedSteps(parameters);
			const bool chosen = !selected.empty();
			const std::set<std::pair<int, int>> selection(selected.begin(), selected.end());
			if (density < 0.0)
			{
				for (PatternLane& lane : pattern.lanes)
				{
					std::vector<PatternStep> kept;
					for (const PatternStep& step : lane.steps)
					{
						const bool affected = !chosen || selection.count({lane.pitch, step.index}) != 0;
						if (!affected || chance(random) >= -density)
							kept.push_back(step);
					}
					lane.steps = std::move(kept);
				}
				return;
			}
			if (density == 0.0)
				return;
			if (pattern.mode == PatternMode::Mono)
			{
				std::vector<int> pitches;
				int low = 0;
				int high = pattern.length - 1;
				if (chosen)
				{
					std::set<int> chosenPitches;
					low = pattern.length;
					high = -1;
					for (const auto& [pitch, index] : selection)
					{
						chosenPitches.insert(pitch);
						low = std::min(low, index);
						high = std::max(high, index);
					}
					pitches.assign(chosenPitches.begin(), chosenPitches.end());
				}
				if (pitches.empty())
					for (const PatternLane& lane : pattern.lanes)
						pitches.push_back(lane.pitch);
				if (pitches.empty())
					pitches.push_back(60);
				low = std::max(low, 0);
				high = std::min(high, pattern.length - 1);
				for (int index = low; index <= high; ++index)
				{
					if (!monoFreeAt(pattern.lanes, index, 1) || chance(random) >= density)
						continue;
					const int pick = pitches.at(static_cast<size_t>(random.next() % pitches.size()));
					PatternLane& lane = laneFor(pattern.lanes, pick);
					lane.steps.push_back(newStep(index));
				}
				for (PatternLane& lane : pattern.lanes)
					sortSteps(lane);
				sortLanes(pattern);
				return;
			}
			for (PatternLane& lane : pattern.lanes)
			{
				int low = 0;
				int high = laneLength(pattern, lane) - 1;
				if (chosen)
				{
					low = g_maxPatternSteps;
					high = -1;
					for (const auto& [pitch, index] : selection)
						if (pitch == lane.pitch)
						{
							low = std::min(low, index);
							high = std::max(high, index);
						}
					if (high < 0)
						continue;
				}
				const int length = laneLength(pattern, lane);
				low = std::max(low, 0);
				high = std::min(high, length - 1);
				std::vector<bool> covered(static_cast<size_t>(length), false);
				for (const PatternStep& step : lane.steps)
					for (int cell = step.index; cell < std::min(length, step.index + step.length); ++cell)
						covered.at(static_cast<size_t>(cell)) = true;
				for (int index = low; index <= high; ++index)
					if (!covered.at(static_cast<size_t>(index)) && chance(random) < density)
						lane.steps.push_back(newStep(index));
				sortSteps(lane);
			}
		}

		// The next diatonic third in C major, the closest scale step above pitch (p. 912).
		int nextVoicePitch(int pitch)
		{
			static constexpr std::array<bool, 12> white = {
				true, false, true, false, true, true, false, true, false, true, false, true};
			int found = 0;
			for (int candidate = pitch + 1; candidate <= 127; ++candidate)
				if (white.at(static_cast<size_t>(candidate % 12)) && ++found == 2)
					return candidate;
			return -1;
		}

		// Voices (p. 912): up to four harmonic voices on top of the highest step at each position, inheriting its
		// parameters, or remove the highest voice.
		void voicesSteps(Pattern& pattern, const Json& parameters)
		{
			require(pattern.mode == PatternMode::Poly, "voices need a poly pattern");
			const std::string action = parameters.value("action", std::string("add"));
			check(action == "add" || action == "remove", "action must be add or remove");
			const int count = whole(parameters, "count", 1, 1, 4, "");
			const auto selected = selectedSteps(parameters);
			const bool chosen = !selected.empty();
			const std::set<std::pair<int, int>> selection(selected.begin(), selected.end());
			std::set<int> indexes;
			for (const PatternLane& lane : pattern.lanes)
				for (const PatternStep& step : lane.steps)
					if (!chosen || selection.count({lane.pitch, step.index}) != 0)
						indexes.insert(step.index);
			if (action == "add")
			{
				for (int voice = 0; voice < count; ++voice)
				{
					for (const int index : indexes)
					{
						const PatternStep* highest = nullptr;
						int highestPitch = -1;
						int voices = 0;
						for (const PatternLane& lane : pattern.lanes)
							for (const PatternStep& step : lane.steps)
								if (step.index == index)
								{
									++voices;
									if (lane.pitch > highestPitch)
									{
										highestPitch = lane.pitch;
										highest = &step;
									}
								}
						if (highest == nullptr || voices >= 5)
							continue;
						const int pitch = nextVoicePitch(highestPitch);
						if (pitch < 0)
							continue;
						const PatternStep added = *highest;
						PatternLane& lane = laneFor(pattern.lanes, pitch);
						lane.steps.push_back(added);
					}
				}
			}
			else
			{
				for (const int index : indexes)
				{
					PatternLane* top = nullptr;
					const PatternStep* topStep = nullptr;
					int topPitch = -1;
					int voices = 0;
					for (PatternLane& lane : pattern.lanes)
						for (const PatternStep& step : lane.steps)
							if (step.index == index)
							{
								++voices;
								if (lane.pitch > topPitch)
								{
									topPitch = lane.pitch;
									top = &lane;
									topStep = &step;
								}
							}
					if (voices <= 1 || top == nullptr)
						continue;
					top->steps.erase(top->steps.begin() + (topStep - top->steps.data()));
				}
			}
			for (PatternLane& lane : pattern.lanes)
				sortSteps(lane);
			sortLanes(pattern);
		}

		// Randomize Parameter (p. 929): a random value between minimum and maximum for the chosen parameter of the
		// selected steps, or else all steps of the lane given (default the first).
		constexpr std::array<const char*, 6> g_parameterNames = {
			"velocity", "repeats", "offset", "probability", "velocityVariance", "gate"};

		struct ParameterRange
		{
			double low;
			double high;
			bool whole;
		};

		constexpr std::array<ParameterRange, 6> g_parameterRanges = {{
			{1.0, 127.0, true},
			{1.0, 10.0, true},
			{-0.5, 0.5, false},
			{0.0, 1.0, false},
			{0.0, 1.0, false},
			{0.01, 1.0, false},
		}};

		void randomizeParameterStep(
			Pattern& pattern, const Json& parameters, dsp::Random& random, std::vector<StepPlace>* after)
		{
			const std::string name = parameters.value("parameter", std::string());
			size_t found = g_parameterNames.size();
			for (size_t i = 0; i < g_parameterNames.size(); ++i)
				if (name == g_parameterNames[i])
				{
					found = i;
					break;
				}
			check(found < g_parameterNames.size(),
				"parameter must be one of velocity, repeats, offset, probability, velocityVariance, gate");
			const ParameterRange& range = g_parameterRanges.at(found);
			const double minimum = number(parameters, "minimum", range.low, range.low, range.high, name + ".");
			const double maximum = number(parameters, "maximum", range.high, range.low, range.high, name + ".");
			check(minimum <= maximum, "minimum must not be greater than maximum");
			const auto selected = selectedSteps(parameters);
			const bool chosen = !selected.empty();
			const std::set<std::pair<int, int>> selection(selected.begin(), selected.end());
			const auto apply = [&](PatternStep& step, int pitch)
			{
				double set = minimum + (chance(random) * (maximum - minimum));
				if (range.whole)
					set = std::clamp<double>(static_cast<double>(std::lround(set)), range.low, range.high);
				else
					set = std::clamp(std::round(set * 100.0) / 100.0, range.low, range.high);
				if (name == "velocity")
					step.velocity = static_cast<int>(set);
				else if (name == "repeats")
					step.repeats = static_cast<int>(set);
				else if (name == "offset")
					step.offset = set;
				else if (name == "probability")
					step.probability = set;
				else if (name == "velocityVariance")
					step.velocityVariance = set;
				else
					step.gate = set;
				if (after != nullptr && chosen)
					after->emplace_back(pitch, step.index);
			};
			if (chosen)
			{
				for (PatternLane& lane : pattern.lanes)
					for (PatternStep& step : lane.steps)
						if (selection.count({lane.pitch, step.index}) != 0)
							apply(step, lane.pitch);
				return;
			}
			PatternLane& lane = selectedLane(pattern, parameters);
			for (PatternStep& step : lane.steps)
				apply(step, lane.pitch);
		}

		Json generatePattern(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			Pattern& pattern = findPattern(project, parameters.at("pattern").get<ObjectId>());
			const std::string generator = parameters.at("generator").get<std::string>();
			dsp::Random random = randomFor(parameters);
			const auto selected = selectedSteps(parameters);
			const bool tracking = !selected.empty();
			std::vector<StepPlace> after;
			bool moved = false;
			if (generator == "every")
			{
				everySteps(pattern, parameters);
			}
			else if (generator == "euclidean")
			{
				euclideanSteps(pattern, parameters);
			}
			else if (generator == "nudge")
			{
				nudgeSteps(pattern, parameters, tracking ? &after : nullptr);
				moved = tracking;
			}
			else if (generator == "randomize")
			{
				if (pattern.mode == PatternMode::Drum)
				{
					randomizeDrum(pattern, parameters, random);
				}
				else
				{
					randomizeMelodic(pattern, parameters, random, tracking ? &after : nullptr);
					moved = tracking;
				}
			}
			else if (generator == "shape")
			{
				shapeSteps(pattern, parameters);
			}
			else if (generator == "variation")
			{
				variationSteps(pattern, parameters, random, tracking ? &after : nullptr);
				moved = tracking;
			}
			else if (generator == "density")
			{
				densitySteps(pattern, parameters, random);
			}
			else if (generator == "voices")
			{
				voicesSteps(pattern, parameters);
			}
			else
			{
				throw CommandError(
					"generator must be one of every, euclidean, nudge, randomize, shape, variation, density, voices");
			}
			dropEmptyLanes(pattern);
			try
			{
				checkPattern(pattern);
			}
			catch (const std::invalid_argument& error)
			{
				throw CommandError(error.what());
			}
			Json result = {{"pattern", toJson(pattern)}};
			if (tracking)
			{
				if (!moved)
				{
					after.clear();
					for (const auto& [pitch, index] : selected)
					{
						const int wanted = pitch;
						const auto lane = std::find_if(pattern.lanes.begin(), pattern.lanes.end(),
							[wanted](const PatternLane& each) { return each.pitch == wanted; });
						if (lane != pattern.lanes.end() && laneHasStep(&*lane, index))
							after.emplace_back(pitch, index);
					}
				}
				std::sort(after.begin(), after.end());
				after.erase(std::unique(after.begin(), after.end()), after.end());
				Json list = Json::array();
				for (const auto& [pitch, index] : after)
					list.push_back({{"pitch", pitch}, {"index", index}});
				result["selection"] = std::move(list);
			}
			context.emit("pattern.changed", result);
			return result;
		}
	}

	void registerPatternCommands(ProjectModel& model, Engine& engine)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json stringSchema = {{"type", "string"}};
		const Json numberSchema = {{"type", "number"}};
		const Json boolean = {{"type", "boolean"}};
		const Json direction = {
			{"type", "string"}, {"enum", std::vector<std::string>(g_directions.begin(), g_directions.end())}};
		const Json stepSchema = {{"type", "object"}, {"additionalProperties", false}, {"required", {"index"}},
			{"properties",
				{{"index", idSchema}, {"length", idSchema}, {"velocity", idSchema}, {"repeats", idSchema},
					{"offset", numberSchema}, {"probability", numberSchema}, {"velocityVariance", numberSchema},
					{"gate", numberSchema}}}};
		const Json laneSchema = {{"type", "object"}, {"additionalProperties", false}, {"required", {"pitch"}},
			{"properties",
				{{"pitch", idSchema}, {"name", stringSchema}, {"mute", boolean}, {"solo", boolean},
					{"length", idSchema}, {"resolution", {{"type", {"string", "null"}}}}, {"direction", direction},
					{"swing", numberSchema}, {"offset", numberSchema},
					{"steps", {{"type", "array"}, {"items", stepSchema}}}}}};
		const Json settings = {{"name", stringSchema},
			{"mode", {{"type", "string"}, {"enum", std::vector<std::string>(g_modes.begin(), g_modes.end())}}},
			{"length", idSchema}, {"resolution", stringSchema}, {"direction", direction}, {"swing", numberSchema},
			{"lanes", {{"type", "array"}, {"items", laneSchema}}}};
		const Json patternResult = {
			{"type", "object"}, {"properties", {{"pattern", {{"type", "object"}}}}}, {"required", {"pattern"}}};
		const std::string patternText =
			"A pattern (reference manual pp. 895-937) is {id, track, name, mode, length, resolution, direction, swing, "
			"lanes}, as project.get lists the project's patterns: mode drum (a lane per drum sound), mono or poly "
			"(melodic, a lane per pitch; mono plays one step at a time); length, the Number of Steps, 1-128 (default "
			"16); resolution, the Step Resolution, a note value from 1/1 to 1/64 such as 1/16, 1/8T or 1/4.; "
			"direction forward, backward or alternating; swing -1 to 1, how far every second step moves, in half "
			"steps. lanes are the step lanes, {pitch, name, mute, solo, length (0: the pattern's), resolution (null: "
			"the pattern's), direction (forward: the pattern's), swing (added to the pattern's), offset (-1 to 1 "
			"steps), steps}, one per pitch; in mono mode length and resolution are the pattern's. steps are {index "
			"(from 0), length (in steps: more ties the steps after it to it), velocity 1-127 (default 100), repeats "
			"1-10 (sub-steps), offset -0.5 to 0.5 steps, probability 0-1, velocityVariance 0-1, gate 0.01-1 (of its "
			"length)}: one starting at each index; in mono mode one step at a time. Pattern events are MIDI parts "
			"with a pattern (midiPart.add and midiPart.set pattern), which play it from their start over and over "
			"instead of their notes, each lane on its own; their patternOffset (project.get) is how many ticks of the "
			"pattern went before their start, after a split or a start sized, so that they continue it. A pattern "
			"event on another track than its pattern's, copied, moved or on a duplicated track, plays a copy on its "
			"own track: a track without pattern events gets copies of all the patterns of the pattern's track (p. "
			"936), and a copy the track has already, made from that pattern in an earlier copy or move and unchanged "
			"since, plays it again (a track's own equal pattern doesn't). Removing a track removes its patterns.";
		const auto object = [](Json properties, std::vector<std::string> required)
		{
			return Json{{"type", "object"}, {"properties", std::move(properties)}, {"required", std::move(required)},
				{"additionalProperties", false}};
		};

		Json addProperties = settings;
		addProperties["track"] = idSchema;
		addProperties["part"] = idSchema;
		addProperties["copy"] = idSchema;
		model.addEdit(engine,
			{"pattern.add", 1,
				"Adds a pattern to a MIDI or instrument track (New Pattern, p. 899): Pattern 1, 2 and so on, 16 steps "
				"of 1/16; in drum mode (the default) with lanes for a kick, a snare and closed and open hi-hats, "
				"named after the track's drum map's sounds (on a drum track a lane per pad that plays, named after the "
				"pad), in melodic mode without lanes. copy duplicates a pattern "
				"instead (Duplicate Pattern), on its track unless track is given. With part, the pattern is that "
				"part's track's and the part plays it from its start: it becomes a pattern event. Then changed by the "
				"settings given. With copy, a shorter length without lanes drops steps beyond it on lanes that "
				"follow the pattern's length and cuts their ties at the new end. " +
					patternText + " Emits pattern.added (and midiPart.changed with part) and returns the pattern.",
				object(addProperties, {}), patternResult, false},
			"Add pattern", addPattern);
		Json setProperties = settings;
		setProperties["pattern"] = idSchema;
		model.addEdit(engine,
			{"pattern.set", 1,
				"Changes a pattern: what isn't given stays, and lanes replace the whole list; its pattern events play "
				"the change. Switching between drum and melodic mode clears the lanes; from poly to mono mode the "
				"lowest step at each position stays, and the lanes' own settings go (p. 913). A shorter length without "
				"lanes drops steps beyond it on lanes that follow the pattern's length and cuts their ties at the new "
				"end. " +
					patternText + " Emits pattern.changed and returns the pattern.",
				object(setProperties, {"pattern"}), patternResult, false},
			"Change pattern", setPattern);
		const Json selectionSchema = {{"type", "array"},
			{"items",
				{{"type", "object"}, {"additionalProperties", false}, {"required", {"pitch", "index"}},
					{"properties", {{"pitch", idSchema}, {"index", idSchema}}}}}};
		const auto unit = [](double low, double high)
		{ return Json{{"type", "number"}, {"minimum", low}, {"maximum", high}}; };
		const Json generateProperties = {{"pattern", idSchema},
			{"generator",
				{{"type", "string"},
					{"enum", {"every", "euclidean", "nudge", "randomize", "shape", "variation", "density", "voices"}}}},
			{"lane", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}}, {"selection", selectionSchema},
			{"seed", {{"type", "integer"}, {"minimum", 0}, {"maximum", 4294967295LL}}},
			{"every", {{"type", "integer"}, {"minimum", 2}, {"maximum", g_maxPatternSteps}}},
			{"pulses", {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxPatternSteps}}},
			{"rotation",
				{{"type", "integer"}, {"minimum", -(g_maxPatternSteps - 1)}, {"maximum", g_maxPatternSteps - 1}}},
			{"density", unit(-1.0, 1.0)},
			{"instrument",
				{{"type", "string"}, {"enum", std::vector<std::string>(g_instruments.begin(), g_instruments.end())}}},
			{"shape",
				{{"type", "string"},
					{"enum", {"up", "down", "upDown", "downUp", "zigzag", "steps", "peak", "valley"}}}},
			{"stepAmount", {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxPatternSteps}}},
			{"pitchSpread", {{"type", "integer"}, {"minimum", 0}, {"maximum", 24}}},
			{"pitch", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}}, {"ties", unit(0.0, 1.0)},
			{"tieMin", {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxPatternSteps}}},
			{"tieMax", {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxPatternSteps}}},
			{"repeats", unit(0.0, 1.0)}, {"jumps", {{"type", "integer"}, {"minimum", 0}, {"maximum", 24}}},
			{"amount", unit(0.0, 1.0)},
			{"by", {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxPatternSteps - 1}}},
			{"direction", {{"type", "string"}, {"enum", {"left", "right"}}}},
			{"action", {{"type", "string"}, {"enum", {"add", "remove"}}}},
			{"count", {{"type", "integer"}, {"minimum", 1}, {"maximum", 4}}}};
		Json generateResult = patternResult;
		generateResult["properties"]["selection"] = selectionSchema;
		model.addEdit(engine,
			{"pattern.generate", 1,
				"Generates or changes a pattern's steps (reference manual pp. 905-912): one undo step, emits "
				"pattern.changed and returns the pattern, with selection: the new places of the selected steps when "
				"selection was given. generator: every adds a step every N steps on the lane (every 2-128, "
				"overwriting its steps); euclidean distributes pulses (1-128, capped at the lane's length) evenly "
				"over the lane starting at rotation (-127 to 127, negative rotates backward), or with no pulses "
				"rotates the lane's steps by rotation; nudge moves the lane's steps left or right by by (1-127, "
				"wrapping around, replacing steps at their destinations); randomize in drum mode adds random steps "
				"on the lane with density 0-1 and instrument (kick, snare, lowTom, midTom, highTom, cymbal, "
				"openHiHat, closedHiHat, which scales the density), in melodic mode generates a line over the "
				"pattern: density 0-1 (default 1), ties 0-1 choosing tieMin or tieMax step lengths (capped at the "
				"pattern's length; tieMin at tieMax), repeats 0-1 chance to repeat the previous pitch, jumps 0-24 "
				"semitone range around pitch (default 60); shape in melodic mode writes a predefined shape (up, "
				"down, upDown, downUp, zigzag, steps, peak, valley) of stepAmount steps from pitch with pitchSpread "
				"semitones between contour steps; variation in melodic mode moves steps' pitches by up to amount * "
				"12 semitones, keeping their timing and parameters; density -1..1 removes steps (negative, by "
				"chance) or adds steps at free cells (positive), keeping the kept steps' parameters; voices in poly "
				"mode adds count 1-4 harmonic voices (diatonic thirds above the highest step, inheriting its "
				"parameters) or with action remove removes the highest voice. lane is the step lane's pitch "
				"(default: the first lane); selection is {pitch, index} steps that shape, variation, voices, nudge, "
				"randomize and density change instead of all steps (density adds only on the selected lanes "
				"between their selected steps). In melodic mode lanes without steps go. seed makes random "
				"generators repeatable; without it a random seed is used.",
				object(generateProperties, {"pattern", "generator"}), generateResult, false},
			"Generate pattern steps", generatePattern);
		const Json randomizeParameterProperties = {{"pattern", idSchema},
			{"parameter",
				{{"type", "string"},
					{"enum", {"velocity", "repeats", "offset", "probability", "velocityVariance", "gate"}}}},
			{"minimum", numberSchema}, {"maximum", numberSchema},
			{"lane", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}}, {"selection", selectionSchema},
			{"seed", {{"type", "integer"}, {"minimum", 0}, {"maximum", 4294967295LL}}}};
		Json randomizeParameterResult = patternResult;
		randomizeParameterResult["properties"]["selection"] = selectionSchema;
		model.addEdit(engine,
			{"pattern.randomizeParameter", 1,
				"Randomizes a step parameter (Randomize Parameter, reference manual p. 929): parameter is velocity "
				"(1-127), repeats (1-10), offset (-0.5 to 0.5 steps), probability (0-1), velocityVariance (0-1) or "
				"gate "
				"(0.01-1); each affected step gets a random value between minimum and maximum, in the parameter's "
				"units "
				"(velocity and repeats whole, the others rounded to two decimals). lane is the step lane's pitch "
				"(default "
				"the first); selection is {pitch, index} steps that change instead of all steps of the lane. seed "
				"makes it "
				"repeatable; without it a random seed is used. One undo step; emits pattern.changed and returns the "
				"pattern, with selection: the places of the selected steps when selection was given.",
				object(randomizeParameterProperties, {"pattern", "parameter", "minimum", "maximum"}),
				randomizeParameterResult, false},
			"Randomize step parameter",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Pattern& pattern = findPattern(project, parameters.at("pattern").get<ObjectId>());
				dsp::Random random = randomFor(parameters);
				const auto selected = selectedSteps(parameters);
				std::vector<StepPlace> after;
				commandChecked(
					[&] { randomizeParameterStep(pattern, parameters, random, selected.empty() ? nullptr : &after); });
				Json result = {{"pattern", toJson(pattern)}};
				if (!selected.empty())
				{
					std::sort(after.begin(), after.end());
					after.erase(std::unique(after.begin(), after.end()), after.end());
					Json list = Json::array();
					for (const auto& [pitch, index] : after)
						list.push_back({{"pitch", pitch}, {"index", index}});
					result["selection"] = std::move(list);
				}
				context.emit("pattern.changed", result);
				return result;
			});
		model.addEdit(engine,
			{"pattern.remove", 1,
				"Removes a pattern and the pattern events that play it (Pattern Management, p. 899). Emits "
				"midiPart.removed for those and pattern.removed.",
				object({{"pattern", idSchema}}, {"pattern"}), Json::object(), false},
			"Remove pattern", removePattern);
		model.addEdit(engine,
			{"pattern.convert", 1,
				"Convert Pattern Event to MIDI Part (p. 937): the pattern event's part gets the notes its pattern "
				"played in it, with each step's probability and velocity variance, and plays them as an ordinary part "
				"from then on. Emits midiPart.changed and returns the part.",
				object({{"part", idSchema}}, {"part"}), {{"type", "object"}}, false},
			"Convert pattern event", convertPattern);
		model.addEdit(engine,
			{"pattern.export", 1,
				"Saves a track's patterns as a pattern preset (Save Preset, p. 932) at path: a JSON file with each "
				"pattern's mode, steps and settings, which pattern.import loads.",
				object({{"track", idSchema}, {"path", stringSchema}}, {"track", "path"}), Json::object(), true, false,
				true},
			"", exportPatterns);
		model.addEdit(engine,
			{"pattern.import", 1,
				"Loads a pattern preset (Load Preset, p. 933), as pattern.export saves it, into a MIDI or instrument "
				"track: its patterns become the track's as new patterns. Emits pattern.added for each and returns "
				"{patterns}.",
				object({{"track", idSchema}, {"path", stringSchema}}, {"track", "path"}),
				{{"type", "object"}, {"properties", {{"patterns", {{"type", "array"}}}}}, {"required", {"patterns"}}},
				false},
			"Load pattern preset", importPatterns);
	}
}
