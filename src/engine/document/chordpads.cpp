// SPDX-License-Identifier: GPL-3.0-or-later
// The chord pads and the chord assistant (#174, reference manual pp. 1346-1391): pads with chords, the root key, the
// basic player's voicings, playing and recording pads, step input, presets, the List and Circle of Fifths assistants
// and the pads' remote keys. chordPads.set, chordPads.assign, chordPads.modify, chordPads.setPad, chordPads.move,
// chordPads.fromChordTrack, chordPads.loadPreset, chordPads.step and chordPads.toTrack change the project, so each is
// one undo step and changes nothing if it fails (ProjectModel::add), except that a step position move alone is
// navigation, no undo step (ProjectChange::stepPositionBefore); chordPads.get and chordPads.assistant are
// queries. chordPads.trigger plays notes, so it is a control command (ProjectModel::addControl): no undo step, but not
// read-only. The render snapshot carries the remote keys to the audio thread (chordPadKeys).
#include "engine/document/chordpads.h"

#include "engine/clock.h"
#include "engine/document/chordtrack.h"
#include "engine/document/history.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/midifile/smf.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <string_view>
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

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		int pitchClass(int pitch)
		{
			return ((pitch % 12) + 12) % 12;
		}

		constexpr std::array<const char*, 7> g_numerals = {"I", "II", "III", "IV", "V", "VI", "VII"};
		constexpr int g_maxPads = 32;
		constexpr std::string_view g_presetsKey = "chordPads.presets";
		// The chord modifiers' remote keys (reference manual p. 1387), in ChordPads::modifierKeys' order.
		constexpr std::array<const char*, 6> g_modifierNames = {
			"previousVoicing", "nextVoicing", "fewerTensions", "moreTensions", "transposeDown", "transposeUp"};

		Json modifierKeysJson(const ChordPads& pads)
		{
			Json keys = Json::object();
			for (size_t i = 0; i < g_modifierNames.size(); ++i)
				keys[g_modifierNames.at(i)] = pads.modifierKeys.at(i);
			return keys;
		}

		// MIDI Learn's targets beyond the remote range and the chord modifiers' keys: the Player Remote Control tab's
		// keys, which the next keys fill one after another, and what moves all pads, which the next control becomes.
		bool learnsKeys(const std::string& target)
		{
			return target == "sectionKeys" || target == "subsectionKeys" || target == "playerKeys";
		}

		// 0 to 2 for the controls that modify all pads' voicings, tensions and transposition, else -1.
		int controlOf(const std::string& target)
		{
			static constexpr std::array<const char*, 3> controls = {
				"modifyAllVoicings", "modifyAllTensions", "transposeAllPads"};
			for (size_t i = 0; i < controls.size(); ++i)
				if (target == controls.at(i))
					return static_cast<int>(i);
			return -1;
		}

		// The user's own chord pads presets (chordPads.savePreset), by name.
		Json userPresets(CommandContext& context)
		{
			const Json presets = context.call("settings.get", {{"key", std::string(g_presetsKey)}}).at("value");
			return presets.is_object() ? presets : Json::object();
		}

		// The steps of a preset's scale (major, minor, dorian, ...), the major scale's for another name.
		std::vector<int> scaleOf(const std::string& scale)
		{
			const std::vector<std::string>& names = chordpads::presetNames();
			const std::optional<midi::ScaleType> type = midi::scaleTypeFromName(scale);
			if (std::find(names.begin(), names.end(), scale) == names.end() || !type.has_value())
				return {0, 2, 4, 5, 7, 9, 11};
			return midi::factoryScaleSteps(*type);
		}

		bool inScale(const std::vector<int>& steps, int key, int note)
		{
			return std::find(steps.begin(), steps.end(), pitchClass(note - key)) != steps.end();
		}

		midi::ChordSymbol chordOf(const std::string& text)
		{
			return midi::parseChord(text).value_or(midi::ChordSymbol());
		}

		midi::ChordSymbol chordFrom(const std::string& text)
		{
			const std::optional<midi::ChordSymbol> chord = midi::parseChord(text);
			require(chord.has_value() && chord->root >= 0, "unknown chord " + text);
			return chord.value_or(midi::ChordSymbol());
		}

		std::vector<int> classesOf(const midi::ChordSymbol& chord)
		{
			std::vector<int> classes;
			for (const int interval : midi::chordIntervals(chord))
				classes.push_back(pitchClass(chord.root + interval));
			return classes;
		}

		// The distance of two roots on the circle of fifths, 0 to 6.
		int fifthsDistance(int a, int b)
		{
			const int distance = std::abs(pitchClass(a * 7) - pitchClass(b * 7));
			return std::min(distance, 12 - distance);
		}

		void sortTensions(std::vector<std::string>& tensions)
		{
			const std::vector<std::string>& order = midi::chordTensions();
			std::sort(tensions.begin(), tensions.end(), [&order](const std::string& a, const std::string& b)
				{ return std::find(order.begin(), order.end(), a) < std::find(order.begin(), order.end(), b); });
		}

		ChordPad& padAt(ChordPads& pads, const Json& index)
		{
			const int pad = index.get<int>();
			require(pad >= 0 && pad < static_cast<int>(pads.pads.size()), "no chord pad " + std::to_string(pad));
			return pads.pads[static_cast<size_t>(pad)];
		}

		// The last bar step input writes a chord at: the one the longest project ends in, at the project's tempo, so
		// that the step position, stepBars of any size and the chord events step input writes stay far from
		// overflowing (#1048), also at sample rates far below 8 kHz (longestProjectTicks, #1174).
		int64_t lastStepBar(const Project& project)
		{
			return project.signatures.toBarsBeats(longestProjectTicks(project)).bar;
		}

		// The last step position: the end of the last bar, where a step at that bar leaves it.
		time::Ticks stepEnd(const Project& project)
		{
			return project.signatures.barStart(lastStepBar(project) + 1);
		}

		// A pad's voicing for a player, and setting it.
		int voicingOf(const ChordPad& pad, int player)
		{
			return player >= 0 && player < static_cast<int>(pad.voicings.size())
				? pad.voicings.at(static_cast<size_t>(player))
				: 0;
		}

		void setVoicing(ChordPad& pad, int player, int voicing)
		{
			if (player < 0)
				return;
			if (pad.voicings.size() <= static_cast<size_t>(player))
				pad.voicings.resize(static_cast<size_t>(player) + 1, 0);
			pad.voicings.at(static_cast<size_t>(player)) = std::clamp(voicing, -12, 12);
		}

		// Voicings from JSON: voicings, or the one voicing of a file from before the players.
		std::vector<int> voicingsFromJson(const Json& item)
		{
			std::vector<int> voicings;
			if (item.contains("voicings") && item.at("voicings").is_array())
			{
				for (const Json& voicing : item.at("voicings"))
					voicings.push_back(voicing.is_number_integer() ? std::clamp(voicing.get<int>(), -12, 12) : 0);
			}
			else if (item.value("voicing", 0) != 0)
			{
				voicings.push_back(std::clamp(item.value("voicing", 0), -12, 12));
			}
			return voicings;
		}

		const ChordPlayer& playerOf(const ChordPads& pads, int index = -1)
		{
			const int player = index >= 0 ? index : pads.player;
			return pads.players.at(
				static_cast<size_t>(std::clamp(player, 0, static_cast<int>(pads.players.size()) - 1)));
		}

		// The players that play: the selected one and those with a track (reference manual p. 1377).
		std::vector<int> playingPlayers(const ChordPads& pads)
		{
			std::vector<int> playing;
			for (int i = 0; i < static_cast<int>(pads.players.size()); ++i)
				if ((i == pads.player || pads.players[static_cast<size_t>(i)].track != 0) &&
					!pads.players[static_cast<size_t>(i)].muted)
					playing.push_back(i);
			return playing;
		}

		// The selected player's voicing of a chord (reference manual pp. 1376-1377): the basic player's moved by its
		// octave offset, the piano and guitar players' in their voicing style; with adaptive, the one nearest to
		// previous.
		std::vector<int> playerVoicing(const ChordPads& pads, const midi::ChordSymbol& chord, bool adaptive = false,
			const std::vector<int>& previous = {}, int index = -1)
		{
			const ChordPlayer& player = playerOf(pads, index);
			if (player.library == "basic")
				return midi::voiceChord(chord, {player.octaveOffset, adaptive}, previous);
			midi::VoicingStyle style;
			style.library = player.library;
			style.style = player.style;
			return midi::voiceChord(chord, {0, adaptive}, previous, style);
		}

		template <typename T, size_t N> Json arrayJson(const std::array<T, N>& values)
		{
			Json list = Json::array();
			for (const T& value : values)
				list.push_back(value);
			return list;
		}

		// An array of five settings from JSON, each in a range; what it leaves out stays.
		void readFive(std::array<int, 5>& values, const Json& json, int lowest, int highest, const std::string& name)
		{
			if (!json.is_array())
				return;
			for (size_t i = 0; i < values.size() && i < json.size(); ++i)
			{
				require(json[i].is_number_integer(), name + " takes whole numbers");
				const int value = json[i].get<int>();
				require(value >= lowest && value <= highest,
					name + " must be " + std::to_string(lowest) + " to " + std::to_string(highest));
				values.at(i) = value;
			}
		}

		Json patternJson(const PadPattern& pattern)
		{
			Json notes = Json::array();
			for (const PadPatternNote& note : pattern.notes)
				notes.push_back({{"position", note.position}, {"length", note.length}, {"voice", note.voice},
					{"velocity", note.velocity}});
			return {{"name", pattern.name}, {"length", pattern.length}, {"voices", pattern.voices}, {"notes", notes}};
		}

		PadPattern patternFromJson(const Json& json)
		{
			PadPattern pattern;
			if (!json.is_object())
				return pattern;
			pattern.name = json.value("name", std::string()); // seconds is chordPads.get's, not the file's
			pattern.length = std::max(json.value("length", time::Ticks{0}), time::Ticks{0});
			pattern.voices = std::clamp(json.value("voices", 0), 0, 5);
			for (const Json& item : json.value("notes", Json::array()))
				if (item.is_object() && pattern.notes.size() < midi::PadPatternSteps::g_maxNotes)
					pattern.notes.push_back(
						{std::clamp(item.value("position", time::Ticks{0}), time::Ticks{0}, pattern.length),
							std::max(item.value("length", time::Ticks{0}), time::Ticks{1}),
							std::clamp(item.value("voice", 0), 0, 4), std::clamp(item.value("velocity", 100), 1, 127)});
			return pattern;
		}

		// A pattern from notes (position, length, pitch, velocity 1 to 127): their distinct pitches the voices from the
		// lowest up, 3 to 5 of them, at most 64 notes.
		struct LoopNote
		{
			time::Ticks position = 0;
			time::Ticks length = 0;
			int pitch = 0;
			int velocity = 100;
		};

		PadPattern patternOf(std::string name, time::Ticks length, std::vector<LoopNote> notes)
		{
			std::set<int> pitches;
			for (const LoopNote& note : notes)
				pitches.insert(note.pitch);
			require(pitches.size() >= 3 && pitches.size() <= 5, "a pattern needs 3 to 5 voices: different pitches");
			require(notes.size() <= midi::PadPatternSteps::g_maxNotes, "a pattern has at most 64 notes");
			PadPattern pattern;
			pattern.name = std::move(name);
			pattern.length = std::max<time::Ticks>(length, 1);
			pattern.voices = static_cast<int>(pitches.size());
			std::sort(notes.begin(), notes.end(),
				[](const LoopNote& a, const LoopNote& b) { return a.position < b.position; });
			for (const LoopNote& note : notes)
				pattern.notes.push_back({std::clamp(note.position, time::Ticks{0}, pattern.length - 1),
					std::max(note.length, time::Ticks{1}),
					static_cast<int>(std::distance(pitches.begin(), pitches.find(note.pitch))),
					std::clamp(note.velocity, 1, 127)});
			return pattern;
		}

		// Import from MIDI Loop (reference manual p. 1379): a MIDI file's notes, on all its tracks, as long as its
		// longest track.
		PadPattern patternFromFile(const std::string& path)
		{
			midifile::File file;
			try
			{
				file = midifile::load(path);
			}
			catch (const std::exception& error)
			{
				throw CommandError("can't read the MIDI loop " + path + ": " + error.what());
			}
			const auto ticks = [&file](int64_t tick)
			{ return tick * time::g_ticksPerQuarter / std::max(file.ticksPerQuarter, 1); };
			std::vector<LoopNote> notes;
			int64_t end = 0;
			for (const midifile::Track& track : file.tracks)
			{
				end = std::max(end, track.end);
				std::map<int, std::pair<int64_t, int>> sounding; // by channel and pitch: start and velocity
				for (const midifile::Event& event : track.events)
				{
					const int status = event.status & 0xF0;
					const int key = ((event.status & 0x0F) << 8) | event.data1;
					if (status == 0x90 && event.data2 > 0)
					{
						sounding[key] = {event.tick, event.data2};
					}
					else if ((status == 0x80 || status == 0x90) && sounding.count(key) != 0)
					{
						const auto [start, velocity] = sounding.at(key);
						notes.push_back({ticks(start), ticks(event.tick - start), event.data1, velocity});
						sounding.erase(key);
					}
				}
			}
			const std::string name = std::filesystem::u8path(path).stem().u8string();
			return patternOf(name, ticks(end), std::move(notes));
		}

		// The pattern presets (reference manual p. 1379), a bar of four voices each: Arpeggio Up and Down in eighths,
		// Broken Chord (the bass on the beats 1 and 3, the other voices on 2 and 4) and Eighths (all voices together).
		const std::vector<std::string>& patternPresetNames()
		{
			static const std::vector<std::string> names = {"arpeggioUp", "arpeggioDown", "brokenChord", "eighths"};
			return names;
		}

		PadPattern patternPreset(const std::string& name)
		{
			constexpr time::Ticks quarter = time::g_ticksPerQuarter;
			constexpr time::Ticks eighth = quarter / 2;
			PadPattern pattern;
			pattern.name = name;
			pattern.length = 4 * quarter;
			pattern.voices = 4;
			for (int i = 0; i < 8; ++i)
			{
				const time::Ticks at = i * eighth;
				if (name == "arpeggioUp")
					pattern.notes.push_back({at, eighth, i % 4, 100});
				else if (name == "arpeggioDown")
					pattern.notes.push_back({at, eighth, 3 - (i % 4), 100});
				else if (name == "eighths")
					for (int voice = 0; voice < 4; ++voice)
						pattern.notes.push_back({at, eighth, voice, i % 2 == 0 ? 100 : 80});
			}
			if (name == "brokenChord")
				for (int beat = 0; beat < 4; ++beat)
				{
					if (beat % 2 == 0)
						pattern.notes.push_back({beat * quarter, quarter, 0, 100});
					else
						for (int voice = 1; voice < 4; ++voice)
							pattern.notes.push_back({beat * quarter, quarter, voice, 90});
				}
			return pattern;
		}

		Json playersJson(const ChordPads& pads)
		{
			Json players = Json::array();
			for (const ChordPlayer& player : pads.players)
				players.push_back({{"name", player.name}, {"library", player.library}, {"style", player.style},
					{"octaveOffset", player.octaveOffset}, {"track", player.track}, {"muted", player.muted}});
			return players;
		}

		std::vector<ChordPlayer> playersFromJson(const Json& json)
		{
			std::vector<ChordPlayer> players;
			const std::vector<std::string>& libraries = midi::voicingLibraries();
			for (const Json& item : json.is_array() ? json : Json::array())
			{
				if (!item.is_object() || players.size() == 8)
					continue;
				ChordPlayer player;
				player.library = item.value("library", std::string("basic"));
				if (std::find(libraries.begin(), libraries.end(), player.library) == libraries.end())
					player.library = "basic";
				player.name = item.value("name", player.name);
				player.style = item.value("style", std::string());
				player.octaveOffset = std::clamp(item.value("octaveOffset", 0), -3, 3);
				player.track = item.value("track", ObjectId{0});
				player.muted = item.value("muted", false);
				players.push_back(player);
			}
			return players;
		}

		// A player's track: none (0), or a MIDI or instrument track that no other player has.
		ObjectId playerTrack(const Project& project, ObjectId track, int player)
		{
			if (track == 0)
				return 0;
			const auto found = project.trackById.find(track);
			require(found != project.trackById.end() &&
					(found->second.type == TrackType::Midi || found->second.type == TrackType::Instrument),
				"a chord pads player plays a MIDI or instrument track");
			const std::vector<ChordPlayer>& players = project.chordPads.players;
			for (size_t i = 0; i < players.size(); ++i)
				require(static_cast<int>(i) == player || players[i].track != track,
					"another chord pads player plays track " + std::to_string(track));
			return track;
		}

		// The inversion of a pad's basic voicing that its current voicing is, for a pad with adaptive voicing whose
		// voicing changes by hand. Only the notes above the bass count: an adaptive voicing keeps its bass note where
		// inverted moves it down to stay the lowest.
		int inversionOf(const ChordPads& pads, const midi::ChordSymbol& chord, const std::vector<int>& voicing)
		{
			const std::vector<int> basic = playerVoicing(pads, chord);
			if (basic.empty() || voicing.empty())
				return 0;
			const auto upper = static_cast<int>(basic.size()) - 1;
			for (int steps = -2 * upper; steps <= 2 * upper; ++steps)
			{
				const std::vector<int> inversion = chordpads::inverted(basic, steps);
				if (std::equal(inversion.begin() + 1, inversion.end(), voicing.begin() + 1, voicing.end()))
					return steps;
			}
			return 0;
		}

		const std::vector<std::string>& overlapNames()
		{
			static const std::vector<std::string> names = {"holdFirst", "legato", "stopFirst"};
			return names;
		}

		midi::PadOverlap overlapOf(const std::string& name)
		{
			if (name == "legato")
				return midi::PadOverlap::Legato;
			return name == "stopFirst" ? midi::PadOverlap::StopFirst : midi::PadOverlap::HoldFirst;
		}
	}

	namespace chordpads
	{
		const std::vector<std::string>& presetNames()
		{
			static const std::vector<std::string> names = {
				"major", "minor", "dorian", "phrygian", "lydian", "mixolydian", "locrian"};
			return names;
		}

		std::vector<midi::ChordSymbol> presetChords(const std::string& preset, int root)
		{
			const std::vector<std::string>& names = presetNames();
			const std::optional<midi::ScaleType> type = midi::scaleTypeFromName(preset);
			if (std::find(names.begin(), names.end(), preset) == names.end() || !type.has_value())
				return {};
			const std::vector<int> steps = midi::factoryScaleSteps(*type);
			std::vector<midi::ChordSymbol> chords;
			for (size_t degree = 0; degree < steps.size(); ++degree)
			{
				const int third = pitchClass(steps[(degree + 2) % steps.size()] - steps[degree]);
				const int fifth = pitchClass(steps[(degree + 4) % steps.size()] - steps[degree]);
				midi::ChordSymbol chord;
				chord.root = pitchClass(root + steps[degree]);
				if (third == 4)
					chord.type = fifth == 8 ? "aug" : "maj";
				else
					chord.type = fifth == 6 ? "dim" : "min";
				chords.push_back(chord);
			}
			return chords;
		}

		std::string nashvilleName(const midi::ChordSymbol& chord, int key, const std::string& scale)
		{
			std::string roman = degreeName(chord, key, scale);
			if (roman.empty())
				return {};
			std::string accidental;
			if (roman.front() == 'b' || roman.front() == '#')
			{
				accidental = roman.substr(0, 1);
				roman.erase(0, 1);
			}
			std::string numeral;
			while (!roman.empty() && std::string("IViv").find(roman.front()) != std::string::npos)
			{
				numeral += static_cast<char>(std::toupper(static_cast<unsigned char>(roman.front())));
				roman.erase(0, 1);
			}
			const auto degree = std::find(g_numerals.begin(), g_numerals.end(), numeral) - g_numerals.begin() + 1;
			return accidental + std::to_string(degree) + (chord.type == "min" ? "m" : "") + roman;
		}

		std::string degreeName(const midi::ChordSymbol& chord, int key, const std::string& scale)
		{
			if (chord.root < 0)
				return {};
			const std::vector<int> steps = scaleOf(scale);
			const int interval = pitchClass(chord.root - key);
			// The degree of a pitch class in the scale, or -1.
			const auto degreeOf = [&steps](int pitch)
			{
				for (size_t i = 0; i < steps.size(); ++i)
					if (steps.at(i) == pitchClass(pitch))
						return static_cast<int>(i);
				return -1;
			};
			std::string accidental;
			int degree = degreeOf(interval);
			if (degree < 0)
			{
				accidental = "b";
				degree = degreeOf(interval + 1);
			}
			if (degree < 0)
			{
				accidental = "#";
				degree = degreeOf(interval - 1);
			}
			std::string numeral = g_numerals.at(static_cast<size_t>(degree));
			if (chord.type == "min" || chord.type == "dim")
				std::transform(numeral.begin(), numeral.end(), numeral.begin(),
					[](char letter) { return static_cast<char>(letter - 'A' + 'a'); });
			if (chord.type == "dim")
				numeral += "\xC2\xB0"; // the degree sign
			else if (chord.type == "aug")
				numeral += "+";
			return accidental + numeral;
		}

		midi::ChordSymbol withTensions(const midi::ChordSymbol& chord, int steps, int key)
		{
			midi::ChordSymbol result = chord;
			if (chord.root < 0)
				return result;
			std::vector<std::string> ladder = {"7"};
			const bool dominant = pitchClass(chord.root - key) == 7 ||
				std::find(chord.tensions.begin(), chord.tensions.end(), "7") != chord.tensions.end();
			if (chord.type == "maj")
				ladder = {dominant ? "7" : "maj7", "9", "13"};
			else if (chord.type == "min")
				ladder = {"7", "9", "11"};
			for (; steps > 0; --steps)
				for (const std::string& tension : ladder)
					if (std::find(result.tensions.begin(), result.tensions.end(), tension) == result.tensions.end())
					{
						result.tensions.push_back(tension);
						break;
					}
			sortTensions(result.tensions);
			for (; steps < 0 && !result.tensions.empty(); ++steps)
				result.tensions.pop_back();
			return result;
		}

		std::string withFlats(const std::string& chord)
		{
			static const std::string letters = "CDEFGAB";
			std::string result;
			for (size_t i = 0; i < chord.size(); ++i)
			{
				const auto letter = letters.find(chord[i]);
				if (letter != std::string::npos && i + 1 < chord.size() && chord[i + 1] == '#')
				{
					result += letters.at((letter + 1) % letters.size());
					// E# and B# are F and C, with no flat.
					if (chord[i] != 'E' && chord[i] != 'B')
						result += 'b';
					++i;
				}
				else
				{
					result += chord[i];
				}
			}
			return result;
		}

		midi::ChordSymbol transposed(const midi::ChordSymbol& chord, int semitones)
		{
			midi::ChordSymbol result = chord;
			if (result.root >= 0)
				result.root = pitchClass(result.root + semitones);
			if (result.bass >= 0)
				result.bass = pitchClass(result.bass + semitones);
			return result;
		}

		std::vector<int> inverted(std::vector<int> voicing, int steps)
		{
			if (steps != 0) // two guitar strings may play the same note
				voicing.erase(std::unique(voicing.begin(), voicing.end()), voicing.end());
			if (voicing.size() < 2)
				return voicing;
			const auto upper = voicing.begin() + 1;
			// Moves an upper note by octaves to the next one that no other upper note has.
			const auto move = [&voicing, upper](int& note, int octave)
			{
				int pitch = note + octave;
				while (std::find(upper, voicing.end(), pitch) != voicing.end())
					pitch += octave;
				note = pitch;
				std::sort(upper, voicing.end());
			};
			for (; steps > 0; --steps)
				move(*upper, 12);
			for (; steps < 0; ++steps)
			{
				move(voicing.back(), -12);
				while (voicing.front() >= *upper)
					voicing.front() -= 12;
			}
			return voicing;
		}

		std::vector<Suggestion> suggestions(const midi::ChordSymbol& reference, int key, const std::string& scale,
			const std::string& algorithm, int commonNotes, const std::string& cadenceType,
			const midi::ChordSymbol& next)
		{
			const std::vector<int> steps = scaleOf(scale);
			// The harmonic function of a root's scale degree: tonic I, iii, vi; subdominant ii, IV; dominant V, vii.
			const auto function = [&steps, key](int root)
			{
				const auto degree = std::find(steps.begin(), steps.end(), pitchClass(root - key)) - steps.begin();
				static constexpr std::array<const char*, 7> functions = {
					"tonic", "subdominant", "tonic", "subdominant", "dominant", "tonic", "dominant"};
				return degree < 7 ? std::string(functions.at(static_cast<size_t>(degree))) : std::string();
			};
			const std::vector<int> referenceClasses = classesOf(reference);
			const std::vector<int> nextClasses = classesOf(next);
			const auto sharedWith = [](const std::vector<int>& classes, const std::vector<int>& others)
			{
				return static_cast<int>(std::count_if(classes.begin(), classes.end(),
					[&others](int note) { return std::find(others.begin(), others.end(), note) != others.end(); }));
			};
			// How strongly a root step follows: a fifth down, a fifth up, the relative chords, a second, a third.
			const auto rank = [](int step)
			{
				static const std::map<int, int> ranks = {
					{5, 0}, {7, 1}, {9, 2}, {3, 2}, {2, 3}, {10, 3}, {8, 4}, {4, 4}};
				const auto found = ranks.find(step);
				return found == ranks.end() ? 5 : found->second;
			};
			struct Candidate
			{
				std::tuple<int, int, int, int, int> order;
				Suggestion suggestion;
			};
			std::vector<Candidate> candidates;
			const std::array<std::pair<const char*, const char*>, 6> types = {
				{{"maj", ""}, {"min", ""}, {"dim", ""}, {"maj", "7"}, {"maj", "maj7"}, {"min", "7"}}};
			for (int root = 0; root < 12; ++root)
				for (size_t type = 0; type < types.size(); ++type)
				{
					midi::ChordSymbol chord;
					chord.root = root;
					chord.type = types.at(type).first;
					if (*types.at(type).second != '\0')
						chord.tensions = {types.at(type).second};
					if (chord == reference || chord == next)
						continue;
					const std::vector<int> classes = classesOf(chord);
					const auto outside = static_cast<int>(std::count_if(classes.begin(), classes.end(),
						[&steps, key](int note) { return !inScale(steps, key, note); }));
					if (algorithm == "commonNotes" &&
						(sharedWith(classes, referenceClasses) != commonNotes ||
							(next.root >= 0 && sharedWith(classes, nextClasses) != commonNotes)))
						continue;
					if (cadenceType != "all" && function(root) != cadenceType)
						continue;
					const int level = std::min(outside, 2);
					const int step = reference.root < 0 ? 0 : pitchClass(root - reference.root);
					const int distance =
						reference.root < 0 ? fifthsDistance(root, key) : fifthsDistance(root, reference.root);
					const int onwards = next.root < 0 ? 0 : rank(pitchClass(next.root - root));
					const int strength = algorithm == "commonNotes" ? 0 : rank(step) + onwards;
					candidates.push_back(
						{{level, strength, distance, static_cast<int>(type), root}, {std::move(chord), level}});
				}
			std::stable_sort(candidates.begin(), candidates.end(),
				[](const Candidate& a, const Candidate& b) { return a.order < b.order; });
			std::vector<Suggestion> result;
			result.reserve(std::min<size_t>(candidates.size(), 24));
			for (size_t i = 0; i < candidates.size() && (algorithm == "proximity" || i < 24); ++i)
				result.push_back(candidates[i].suggestion);
			return result;
		}

		std::vector<Suggestion> proximity(const midi::ChordSymbol& reference, int key, const std::string& scale)
		{
			std::vector<Suggestion> chords = suggestions(reference, key, scale, "proximity", 0);
			const std::vector<int> referenceClasses = classesOf(reference);
			struct Candidate
			{
				std::tuple<int, int, int> order;
				Suggestion suggestion;
			};
			std::vector<Candidate> candidates;
			candidates.reserve(chords.size());
			for (Suggestion& suggestion : chords)
			{
				const std::vector<int> classes = classesOf(suggestion.chord);
				const auto foreign = static_cast<int>(std::count_if(classes.begin(), classes.end(),
					[&referenceClasses](int note)
					{
						return std::find(referenceClasses.begin(), referenceClasses.end(), note) ==
							referenceClasses.end();
					}));
				suggestion.distance = foreign + (suggestion.chord.tensions.empty() ? 0 : 1);
				const int fifths = reference.root < 0 ? 0 : fifthsDistance(suggestion.chord.root, reference.root);
				candidates.push_back({{suggestion.distance, suggestion.level, fifths}, suggestion});
			}
			std::stable_sort(candidates.begin(), candidates.end(),
				[](const Candidate& a, const Candidate& b) { return a.order < b.order; });
			std::vector<Suggestion> result;
			result.reserve(candidates.size());
			for (size_t i = 0; i < candidates.size() && i < 24; ++i)
				result.push_back(candidates[i].suggestion);
			return result;
		}
	}

	std::vector<std::vector<int>> chordPadVoicings(const ChordPads& pads, int player)
	{
		const auto basic = [&pads, player](const ChordPad& pad)
		{
			return chordpads::inverted(playerVoicing(pads, chordOf(pad.chord), false, {}, player),
				voicingOf(pad, player < 0 ? pads.player : player));
		};
		const bool referenced = pads.reference >= 0 && pads.reference < static_cast<int>(pads.pads.size()) &&
			!pads.pads[static_cast<size_t>(pads.reference)].chord.empty();
		const std::vector<int> reference =
			referenced ? basic(pads.pads[static_cast<size_t>(pads.reference)]) : std::vector<int>();
		std::vector<std::vector<int>> voicings;
		voicings.reserve(pads.pads.size());
		for (size_t i = 0; i < pads.pads.size(); ++i)
		{
			const ChordPad& pad = pads.pads[i];
			if (pad.chord.empty())
				voicings.emplace_back();
			else if (referenced && pad.adaptive && static_cast<int>(i) != pads.reference)
				voicings.push_back(playerVoicing(pads, chordOf(pad.chord), true, reference, player));
			else
				voicings.push_back(basic(pad));
		}
		return voicings;
	}

	ChordPadKeys chordPadKeys(const ChordPads& pads)
	{
		ChordPadKeys keys;
		keys.active = pads.remote;
		keys.start = static_cast<uint8_t>(std::clamp(pads.remoteStart, 0, 127));
		keys.end = static_cast<uint8_t>(std::clamp(pads.remoteEnd, 0, 127));
		keys.latch = pads.latch;
		keys.filter = pads.filterNotes;
		keys.overlap = overlapOf(pads.overlaps);
		keys.output = pads.outputMode;
		keys.modifiers = pads.modifiers;
		for (size_t i = 0; i < keys.modifierKeys.size(); ++i)
			keys.modifierKeys.at(i) = static_cast<uint8_t>(std::clamp(pads.modifierKeys.at(i), 0, 127));
		keys.portHash = chordPadPortHash(pads.remotePort);
		keys.pattern.on = pads.mode == "pattern" && pads.pattern.length > 0 && !pads.pattern.notes.empty();
		keys.sections = pads.mode == "sections";
		const auto keyOf = [](int note) { return static_cast<uint8_t>(note < 0 || note > 127 ? 255 : note); };
		for (size_t i = 0; i < 5; ++i)
		{
			keys.sectionKeys.at(i) = keyOf(pads.sectionKeys.at(i));
			keys.subsectionKeys.at(i) = keyOf(pads.subsectionKeys.at(i));
			keys.subsectionSections.at(i) = static_cast<uint8_t>(std::clamp(pads.subsectionSections.at(i), 0, 4));
			keys.subsectionOffsets.at(i) = static_cast<int16_t>(std::clamp(pads.subsectionOffsets.at(i), -48, 48));
			keys.mutedSections.at(i) = pads.mutedSections.at(i);
		}
		keys.sectionPlay = 0;
		if (pads.sectionPlay == "chordPads")
			keys.sectionPlay = 1;
		else if (pads.sectionPlay == "combination")
			keys.sectionPlay = 2;
		keys.latchPads = pads.latchPads;
		keys.spread = pads.spread;
		for (size_t i = 0; i < keys.playerKeys.size(); ++i)
			keys.playerKeys.at(i) = keyOf(pads.playerKeys.at(i));
		for (size_t i = 0; i < keys.controlSources.size(); ++i)
		{
			const std::string& source = pads.controlSources.at(i);
			keys.controlSources.at(i) = 0;
			if (source == "aftertouch")
				keys.controlSources.at(i) = 1;
			else if (source == "pitchBend")
				keys.controlSources.at(i) = 2;
			else if (source == "controller")
				keys.controlSources.at(i) = 3;
			keys.controlNumbers.at(i) = static_cast<uint8_t>(std::clamp(pads.controlNumbers.at(i), 0, 127));
		}
		keys.pattern.velocityFromKeyboard = pads.velocityFromKeyboard;
		keys.pattern.length = pads.pattern.length;
		for (const PadPatternNote& note : pads.pattern.notes)
			if (keys.pattern.count < keys.pattern.steps.size())
				keys.pattern.steps.at(keys.pattern.count++) = {note.position, note.length,
					static_cast<uint8_t>(std::clamp(note.voice, 0, 7)),
					static_cast<uint8_t>(std::clamp(note.velocity, 1, 127))};
		keys.selected =
			static_cast<uint8_t>(std::clamp(pads.player, 0, static_cast<int>(ChordPadKeys::g_maxPlayers) - 1));
		keys.players = 0;
		// The selected player's keys even while it is muted, so that its pads' keys play nothing rather than
		// themselves.
		std::vector<int> voiced = playingPlayers(pads);
		for (const int player : voiced)
			if (player < static_cast<int>(ChordPadKeys::g_maxPlayers))
				keys.players = static_cast<uint8_t>(keys.players | (1U << static_cast<unsigned>(player)));
		if (std::find(voiced.begin(), voiced.end(), pads.player) == voiced.end())
			voiced.push_back(pads.player);
		for (const int player : voiced)
		{
			if (player >= static_cast<int>(ChordPadKeys::g_maxPlayers))
				continue;
			const std::vector<std::vector<int>> voicings = chordPadVoicings(pads, player);
			for (int key = std::max(pads.remoteStart, 0); key <= std::min(pads.remoteEnd, 127); ++key)
			{
				const auto pad = static_cast<size_t>(key - pads.remoteStart);
				if (pad >= voicings.size())
					break;
				const std::vector<int>& voicing = voicings[pad];
				const size_t count = std::min(voicing.size(), ChordPadKeys::g_maxPitches);
				auto& pitches = keys.pitches.at(static_cast<size_t>(player)).at(static_cast<size_t>(key));
				for (size_t i = 0; i < count; ++i)
					pitches.at(i) = static_cast<uint8_t>(std::clamp(voicing[i], 0, 127));
				keys.counts.at(static_cast<size_t>(player)).at(static_cast<size_t>(key)) = static_cast<uint8_t>(count);
			}
		}
		return keys;
	}

	Json chordPadsJson(const Project& project)
	{
		const ChordPads& pads = project.chordPads;
		const std::vector<std::vector<int>> voicings = chordPadVoicings(pads);
		Json list = Json::array();
		for (size_t i = 0; i < pads.pads.size(); ++i)
		{
			const ChordPad& pad = pads.pads[i];
			const int key = pads.remoteStart + static_cast<int>(i);
			const midi::ChordSymbol symbol = chordOf(pad.chord);
			list.push_back({{"chord", pad.chord}, {"spelled", pads.flats ? chordpads::withFlats(pad.chord) : pad.chord},
				{"symbol",
					{{"root", symbol.root}, {"type", symbol.type}, {"tensions", symbol.tensions},
						{"bass", symbol.bass}}},
				{"degree",
					pad.chord.empty() ? std::string()
									  : chordpads::degreeName(chordOf(pad.chord), pads.rootKey, pads.scale)},
				{"nashville",
					pad.chord.empty() ? std::string()
									  : chordpads::nashvilleName(chordOf(pad.chord), pads.rootKey, pads.scale)},
				{"pitches", voicings[i]}, {"voicing", voicingOf(pad, pads.player)}, {"voicings", pad.voicings},
				{"adaptive", pad.adaptive}, {"locked", pad.locked},
				{"key", key <= pads.remoteEnd && key <= 127 ? Json(key) : Json(nullptr)}});
		}
		return {{"pads", list}, {"rootKey", pads.rootKey}, {"reference", pads.reference},
			{"octaveOffset", playerOf(pads).octaveOffset}, {"players", playersJson(pads)}, {"player", pads.player},
			{"velocity", pads.velocity}, {"remote", pads.remote}, {"remoteStart", pads.remoteStart},
			{"remoteEnd", pads.remoteEnd}, {"preset", pads.preset}, {"scale", pads.scale},
			{"stepInput", pads.stepInput}, {"moveInsert", pads.moveInsert}, {"stepPosition", pads.stepPosition},
			{"outputMode", pads.outputMode}, {"latch", pads.latch}, {"overlaps", pads.overlaps},
			{"filterNotes", pads.filterNotes}, {"modifiers", pads.modifiers}, {"modifierKeys", modifierKeysJson(pads)},
			{"remotePort", pads.remotePort}, {"snapPlayback", pads.snapPlayback}, {"mode", pads.mode},
			{"pattern",
				[&project, &pads]
				{
					Json pattern = patternJson(pads.pattern);
					// How long it plays at the project's tempo from its start, for the pads' progress bars.
					pattern["seconds"] = project.tempo.toSeconds(pads.pattern.length);
					return pattern;
				}()},
			{"velocityFromKeyboard", pads.velocityFromKeyboard}, {"flats", pads.flats},
			{"sectionKeys", arrayJson(pads.sectionKeys)}, {"subsectionKeys", arrayJson(pads.subsectionKeys)},
			{"subsectionSections", arrayJson(pads.subsectionSections)},
			{"subsectionOffsets", arrayJson(pads.subsectionOffsets)}, {"sectionPlay", pads.sectionPlay},
			{"latchPads", pads.latchPads}, {"spread", pads.spread}, {"mutedSections", arrayJson(pads.mutedSections)},
			{"playerKeys", arrayJson(pads.playerKeys)}, {"controlSources", arrayJson(pads.controlSources)},
			{"controlNumbers", arrayJson(pads.controlNumbers)}};
	}

	void chordPadsFromJson(Project& project, const Json& json)
	{
		if (!json.is_object())
			return;
		ChordPads& pads = project.chordPads;
		// A file without pads keeps the default ones: a project has at least one (chordPads.set padCount).
		if (json.contains("pads") && json.at("pads").is_array() && !json.at("pads").empty())
		{
			pads.pads.clear();
			for (const Json& item : json.at("pads"))
			{
				if (pads.pads.size() == g_maxPads)
					break;
				ChordPad pad;
				const midi::ChordSymbol chord = chordOf(item.value("chord", std::string()));
				pad.chord = chord.root < 0 ? std::string() : midi::chordName(chord);
				pad.voicings = voicingsFromJson(item);
				pad.adaptive = item.value("adaptive", true);
				pad.locked = item.value("locked", false);
				pads.pads.push_back(pad);
			}
		}
		pads.rootKey = pitchClass(json.value("rootKey", 0));
		pads.reference = json.value("reference", -1);
		if (pads.reference < -1 || pads.reference >= static_cast<int>(pads.pads.size()))
			pads.reference = -1;
		// A file from before the players has the basic player's octave offset only.
		pads.players = playersFromJson(json.value("players", Json::array()));
		if (pads.players.empty())
			pads.players = {ChordPlayer()};
		if (!json.contains("players"))
			pads.players.front().octaveOffset = std::clamp(json.value("octaveOffset", 0), -3, 3);
		pads.player = std::clamp(json.value("player", 0), 0, static_cast<int>(pads.players.size()) - 1);
		// A player's track is a MIDI or instrument track of the project, one player a track; others play none.
		std::set<ObjectId> taken;
		for (ChordPlayer& player : pads.players)
		{
			const auto track = project.trackById.find(player.track);
			if (track == project.trackById.end() ||
				(track->second.type != TrackType::Midi && track->second.type != TrackType::Instrument) ||
				!taken.insert(player.track).second)
				player.track = 0;
		}
		pads.velocity = std::clamp(json.value("velocity", 100), 1, 127);
		pads.remote = json.value("remote", false);
		pads.remoteStart = std::clamp(json.value("remoteStart", 36), 0, 127);
		pads.remoteEnd = std::clamp(json.value("remoteEnd", 47), pads.remoteStart, 127);
		pads.preset = json.value("preset", std::string("major"));
		const std::vector<std::string>& scales = chordpads::presetNames();
		pads.scale = json.value("scale", pads.preset);
		if (std::find(scales.begin(), scales.end(), pads.scale) == scales.end())
			pads.scale = "major";
		pads.stepInput = json.value("stepInput", false);
		pads.moveInsert = json.value("moveInsert", false);
		pads.stepPosition = std::clamp(json.value("stepPosition", time::Ticks{0}), time::Ticks{0}, stepEnd(project));
		pads.outputMode = json.value("outputMode", true);
		pads.latch = json.value("latch", false);
		pads.overlaps = json.value("overlaps", std::string("holdFirst"));
		const std::vector<std::string>& overlaps = overlapNames();
		if (std::find(overlaps.begin(), overlaps.end(), pads.overlaps) == overlaps.end())
			pads.overlaps = "holdFirst";
		pads.filterNotes = json.value("filterNotes", false);
		pads.modifiers = json.value("modifiers", false);
		const Json keys = json.value("modifierKeys", Json::object());
		for (size_t i = 0; i < g_modifierNames.size(); ++i)
			if (keys.is_object() && keys.contains(g_modifierNames.at(i)) && keys.at(g_modifierNames.at(i)).is_number())
				pads.modifierKeys.at(i) = std::clamp(keys.at(g_modifierNames.at(i)).get<int>(), 0, 127);
		pads.remotePort = json.value("remotePort", std::string());
		pads.snapPlayback = json.value("snapPlayback", false);
		pads.mode = json.value("mode", std::string("plainChords")) == "pattern" ? "pattern" : "plainChords";
		pads.pattern = patternFromJson(json.value("pattern", Json()));
		pads.velocityFromKeyboard = json.value("velocityFromKeyboard", false);
		pads.flats = json.value("flats", false);
		if (const std::string mode = json.value("mode", std::string()); mode == "sections")
			pads.mode = mode;
		// What a file has out of range keeps its default.
		const auto five = [&json](std::array<int, 5>& values, const char* name, int lowest, int highest)
		{
			const Json list = json.value(name, Json::array());
			for (size_t i = 0; i < values.size() && i < list.size(); ++i)
				if (list[i].is_number_integer() && list[i].get<int>() >= lowest && list[i].get<int>() <= highest)
					values.at(i) = list[i].get<int>();
		};
		five(pads.sectionKeys, "sectionKeys", -1, 127);
		five(pads.subsectionKeys, "subsectionKeys", -1, 127);
		five(pads.subsectionSections, "subsectionSections", 0, 4);
		five(pads.subsectionOffsets, "subsectionOffsets", -48, 48);
		const std::string play = json.value("sectionPlay", std::string("sections"));
		pads.sectionPlay = play == "chordPads" || play == "combination" ? play : "sections";
		pads.latchPads = json.value("latchPads", false);
		pads.spread = json.value("spread", false);
		const Json muted = json.value("mutedSections", Json::array());
		for (size_t i = 0; i < pads.mutedSections.size() && i < muted.size(); ++i)
			pads.mutedSections.at(i) = muted[i].is_boolean() && muted[i].get<bool>();
		const Json playerKeys = json.value("playerKeys", Json::array());
		for (size_t i = 0; i < pads.playerKeys.size() && i < playerKeys.size(); ++i)
			if (playerKeys[i].is_number_integer() && playerKeys[i].get<int>() >= -1 && playerKeys[i].get<int>() <= 127)
				pads.playerKeys.at(i) = playerKeys[i].get<int>();
		const Json sources = json.value("controlSources", Json::array());
		const Json numbers = json.value("controlNumbers", Json::array());
		for (size_t i = 0; i < pads.controlSources.size(); ++i)
		{
			const std::string source =
				i < sources.size() && sources[i].is_string() ? sources[i].get<std::string>() : "";
			if (source == "aftertouch" || source == "pitchBend" || source == "controller")
				pads.controlSources.at(i) = source;
			if (i < numbers.size() && numbers[i].is_number_integer() && numbers[i].get<int>() >= 0 &&
				numbers[i].get<int>() <= 127)
				pads.controlNumbers.at(i) = numbers[i].get<int>();
		}
	}

	// What chordPads.listen listens for, and what chordPads.remoteInput saw of the remote keys (#1089), which the
	// commands that play the pads share (ProjectModel::registerChordPadPlayCommands).
	struct ChordPadRemote
	{
		// Where the controls that move all pads left them (reference manual p. 1387): per control (voicings,
		// tensions, transposition) its step from its rest, and per pad how far it followed, which is less for a pad
		// that has tensions already or reaches the limit of 12 inversions (#1448), per pad the tensions the tensions
		// control added, in the order it added them, which the way back takes away again, and the pads the voicings
		// control turned adaptive voicing off for, with their voicing before, which have it again once the voicings
		// control rests (#1571).
		struct ControlSteps
		{
			std::array<int, 3> steps{};
			std::array<std::vector<int>, 3> followed;
			std::vector<std::vector<std::string>> added;
			std::map<int, int> adaptive;

			// A pad whose chord changed another way, such as chordPads.assign: the controls' way back leaves it as it
			// is, and it follows the next move from there (#1574).
			void forget(size_t index)
			{
				for (std::vector<int>& each : followed)
					if (index < each.size())
						each.at(index) = 0;
				if (index < added.size())
					added.at(index).clear();
				adaptive.erase(static_cast<int>(index));
			}
		};

		// The remote keys down, each with the pad it triggered: it ends that pad also after the remote's input or range
		// changed (#1708).
		std::map<int, int> held;
		int last = -1;       // the pad triggered last, which the chord modifiers change when none is held
		int auditioned = -1; // the pad a chord modifier's key plays while it is down, or -1
		// How far the controls moved all pads' voicings, tensions and transposition, after each history step a
		// control made: the latest of them that is done says where the pads are, also after undo and redo.
		std::map<uint64_t, ControlSteps> controlSteps;
		// Each control's gesture for its undo step's merge key, a new one after a second without its messages.
		std::array<int, 3> gestures{};
		std::array<Clock::TimePoint, 3> lastControl{};
		std::string listen;       // "", "assign", "learn" or "chordEvent"
		int pad = -1;             // assign: the pad that gets the chord
		ObjectId chordEvent = 0;  // chordEvent: the chord event that gets each chord played
		std::string target;       // learn: "range" or a modifier's name
		std::set<int> down;       // the notes down while listening
		std::vector<int> pitches; // assign, chordEvent: the notes played; learn range: the keys pressed

		Json listening() const
		{
			if (listen.empty())
				return nullptr;
			if (listen == "chordEvent")
				return {{"chordEvent", chordEvent}};
			return listen == "assign" ? Json{{"assign", pad}} : Json{{"learn", target}};
		}

		// Where the controls left the pads, as the latest done history step of theirs says, without the pads whose
		// chords changed another way than by the pad modifiers since (#1574).
		ControlSteps where(const History& history) const
		{
			ControlSteps result;
			size_t since = history.position();
			for (size_t i = history.position(); i-- > 0;)
				if (const auto found = controlSteps.find(history.steps().at(i).id); found != controlSteps.end())
				{
					result = found->second;
					since = i + 1;
					break;
				}
			for (size_t i = since; i < history.position(); ++i)
			{
				const ProjectChange& change = history.steps().at(i).change;
				if (history.steps().at(i).action == chordpads::g_modifyAction || !change.settingsBefore.has_value() ||
					!change.settingsAfter.has_value())
					continue;
				const std::vector<ChordPad>& before = change.settingsBefore->chordPads.pads;
				const std::vector<ChordPad>& after = change.settingsAfter->chordPads.pads;
				for (size_t index = 0; index < after.size(); ++index)
					if (index >= before.size() || before.at(index).chord != after.at(index).chord)
						result.forget(index);
			}
			return result;
		}
	};

	namespace
	{
		Json padsResultSchema()
		{
			const Json integerSchema = {{"type", "integer"}};
			const Json booleanSchema = {{"type", "boolean"}};
			const Json stringSchema = {{"type", "string"}};
			return {{"type", "object"},
				{"properties",
					{{"pads", {{"type", "array"}}}, {"rootKey", integerSchema}, {"reference", integerSchema},
						{"octaveOffset", integerSchema}, {"players", {{"type", "array"}}}, {"player", integerSchema},
						{"velocity", integerSchema}, {"remote", booleanSchema}, {"remoteStart", integerSchema},
						{"remoteEnd", integerSchema}, {"preset", stringSchema}, {"scale", stringSchema},
						{"stepInput", booleanSchema}, {"moveInsert", booleanSchema}, {"stepPosition", integerSchema},
						{"outputMode", booleanSchema}, {"latch", booleanSchema}, {"overlaps", stringSchema},
						{"filterNotes", booleanSchema}, {"modifiers", booleanSchema},
						{"modifierKeys", {{"type", "object"}}}, {"remotePort", stringSchema},
						{"snapPlayback", booleanSchema}, {"mode", stringSchema}, {"pattern", {{"type", "object"}}},
						{"velocityFromKeyboard", booleanSchema}, {"flats", booleanSchema},
						{"sectionKeys", {{"type", "array"}}}, {"subsectionKeys", {{"type", "array"}}},
						{"subsectionSections", {{"type", "array"}}}, {"subsectionOffsets", {{"type", "array"}}},
						{"sectionPlay", stringSchema}, {"latchPads", booleanSchema}, {"spread", booleanSchema},
						{"mutedSections", {{"type", "array"}}}, {"playerKeys", {{"type", "array"}}},
						{"controlSources", {{"type", "array"}}}, {"controlNumbers", {{"type", "array"}}}}},
				{"required",
					{"pads", "rootKey", "reference", "octaveOffset", "players", "player", "velocity", "remote",
						"remoteStart", "remoteEnd", "preset", "scale", "stepInput", "moveInsert", "stepPosition",
						"outputMode", "latch", "overlaps", "filterNotes", "modifiers", "modifierKeys", "remotePort",
						"snapPlayback", "mode", "pattern", "velocityFromKeyboard", "flats", "sectionKeys",
						"subsectionKeys", "subsectionSections", "subsectionOffsets", "sectionPlay", "latchPads",
						"spread", "mutedSections", "playerKeys", "controlSources", "controlNumbers"}}};
		}

		// Each command that changes the pads announces them.
		Json padsChanged(const Project& project, CommandContext& context)
		{
			Json result = chordPadsJson(project);
			context.emit("chordPads.changed", result);
			return result;
		}

		// Modify All Pad Voicings, Modify All Pad Tensions and Transpose All Pads (reference manual p. 1387), control
		// which (0 to 2) at value (0 to 127) on the remote's input (chordPads.remoteInput): all pads, from where the
		// controls left them to where it is, one undo step per gesture. A control at rest changes nothing: pitch bend
		// rests in the middle of its range, from 3 inversions (6 semitones) down to 3 (6) up, and adds the tensions
		// from its middle up; aftertouch and controllers rest at 0 and go up. project and history are the model's,
		// which the commands this calls change.
		void moveAllPads(ChordPadRemote& state, const Project& project, const History& history, Clock::TimePoint now,
			size_t which, int value, CommandContext& context)
		{
			static constexpr std::array<const char*, 3> changes = {"voicing", "tensions", "transpose"};
			static constexpr std::array<int, 3> lowest = {-3, 0, -6};
			static constexpr std::array<int, 3> highest = {3, 3, 6};
			const ChordPads& pads = project.chordPads;
			const bool bend = pads.controlSources.at(which) == "pitchBend";
			const int low = bend ? lowest.at(which) : 0;
			const int rest = bend && low == 0 ? 64 : 0;
			const int step = low +
				static_cast<int>(std::lround(
					std::max(value - rest, 0) / static_cast<double>(127 - rest) * (highest.at(which) - low)));
			ChordPadRemote::ControlSteps where = state.where(history);
			if (now - state.lastControl.at(which) > std::chrono::seconds(1))
				++state.gestures.at(which);
			state.lastControl.at(which) = now;
			const std::string merge =
				std::string("chordPads.control ") + changes.at(which) + " " + std::to_string(state.gestures.at(which));
			const int from = where.steps.at(which);
			if (step == from)
				return;
			// Each pad as far as the control goes, but on the way back no further than it followed on the way out, so
			// that a control back at rest leaves the pads as they were (#1448).
			std::vector<int>& followed = where.followed.at(which);
			followed.resize(pads.pads.size(), 0);
			std::map<int, std::vector<int>> moves; // by how much, which pads
			for (size_t i = 0; i < followed.size(); ++i)
			{
				int to = step;
				if (from > 0 && followed.at(i) < from)
					to = std::min(step, followed.at(i));
				else if (from < 0 && followed.at(i) > from)
					to = std::max(step, followed.at(i));
				if (to != followed.at(i))
					moves[to - followed.at(i)].push_back(static_cast<int>(i));
			}
			// What a pad has of the control's change: its voicing's inversion or its tensions.
			const auto measure = [&pads, which](const std::vector<std::vector<int>>& voicings, size_t i)
			{
				const ChordPad& pad = pads.pads.at(i);
				if (pad.chord.empty() || which == 2)
					return 0;
				if (which == 1)
					return static_cast<int>(chordOf(pad.chord).tensions.size());
				return pad.adaptive ? inversionOf(pads, chordOf(pad.chord), voicings.at(i))
									: voicingOf(pad, pads.player);
			};
			const std::vector<std::vector<int>> voicings = chordPadVoicings(pads);
			// A pad's tensions; those the control added are the ones it takes away again, not the last ones in the
			// tensions' order, which may be the pad's own (#1447).
			const auto tensionsOf = [&pads](size_t i)
			{
				const ChordPad& pad = pads.pads.at(i);
				return pad.chord.empty() ? std::vector<std::string>() : chordOf(pad.chord).tensions;
			};
			std::vector<std::vector<std::string>>& added = where.added;
			added.resize(followed.size());
			std::vector<int> before(followed.size());
			std::vector<std::vector<std::string>> tensionsBefore(followed.size());
			for (size_t i = 0; i < followed.size(); ++i)
			{
				before.at(i) = measure(voicings, i);
				tensionsBefore.at(i) = tensionsOf(i);
			}
			Json commands = Json::array();
			for (const auto& [by, targets] : moves)
			{
				if (which == 1 && by < 0)
					for (const int target : targets)
					{
						const std::vector<std::string>& mine = added.at(static_cast<size_t>(target));
						const auto count = static_cast<std::ptrdiff_t>(std::min(static_cast<size_t>(-by), mine.size()));
						commands.push_back({{"command", "chordPads.modify"},
							{"parameters",
								{{"pads", Json::array({target})},
									{"without", std::vector<std::string>(mine.end() - count, mine.end())}}}});
					}
				else
					commands.push_back({{"command", "chordPads.modify"},
						{"parameters", {{"pads", targets}, {changes.at(which), by}}}});
				// The voicings control turns adaptive voicing off: the pads that had it get it back at rest (#1571).
				for (const int target : targets)
					if (const ChordPad& pad = pads.pads.at(static_cast<size_t>(target));
						which == 0 && pad.adaptive && !pad.locked && !pad.chord.empty())
						where.adaptive.emplace(target, voicingOf(pad, pads.player));
			}
			if (!commands.empty())
				context.call("history.transaction",
					{{"description", chordpads::g_modifyAction}, {"merge", merge}, {"commands", commands}});
			for (const auto& [by, targets] : moves)
				for (const int target : targets)
				{
					const auto i = static_cast<size_t>(target);
					const ChordPad& moved = pads.pads.at(i);
					if (which == 1)
					{
						// The ones it added that the pad still has, then the ones new to it.
						const std::vector<std::string> after = tensionsOf(i);
						const auto has = [](const std::vector<std::string>& tensions, const std::string& t)
						{ return std::find(tensions.begin(), tensions.end(), t) != tensions.end(); };
						std::vector<std::string>& mine = added.at(i);
						mine.erase(std::remove_if(
									   mine.begin(), mine.end(), [&](const std::string& t) { return !has(after, t); }),
							mine.end());
						for (const std::string& tension : after)
							if (!has(tensionsBefore.at(i), tension))
								mine.push_back(tension);
					}
					if (which != 2)
						followed.at(i) += measure(voicings, i) - before.at(i);
					else if (!moved.chord.empty() && !moved.locked)
						followed.at(i) += by;
				}
			where.steps.at(which) = step;
			// At rest, how far each pad followed and the tensions the control added start again, so that the next
			// gesture moves every pad as far (#1574).
			if (step == 0)
			{
				followed.assign(followed.size(), 0);
				if (which == 1)
					added.clear();
			}
			// Only the voicings control takes adaptive voicing away, so only its rest gives it back: the pads it took
			// it from have it again with their voicing, so that they follow the reference pad again (#1571).
			if (step == 0 && which == 0)
			{
				Json restore = Json::array();
				for (const auto& [index, voicing] : where.adaptive)
				{
					const auto i = static_cast<size_t>(index);
					if (i >= pads.pads.size() || pads.pads.at(i).chord.empty() || pads.pads.at(i).locked ||
						pads.pads.at(i).adaptive)
						continue;
					restore.push_back({{"command", "chordPads.modify"},
						{"parameters",
							{{"pads", Json::array({index})},
								{"voicing", voicing - voicingOf(pads.pads.at(i), pads.player)}}}});
					restore.push_back(
						{{"command", "chordPads.setPad"}, {"parameters", {{"pad", index}, {"adaptive", true}}}});
				}
				where.adaptive.clear();
				if (!restore.empty())
					context.call("history.transaction",
						{{"description", chordpads::g_modifyAction}, {"merge", merge}, {"commands", restore}});
			}
			// The steps after the history's last done step; those of steps gone from it go too.
			if (history.position() > 0)
				state.controlSteps[history.steps().at(history.position() - 1).id] = where;
			for (auto it = state.controlSteps.begin(); it != state.controlSteps.end();)
				it = std::any_of(history.steps().begin(), history.steps().end(),
						 [&it](const HistoryStep& done) { return done.id == it->first; })
					? std::next(it)
					: state.controlSteps.erase(it);
		}

		// chordPads.loadPreset, outside the registration to keep that within clang-tidy's function size limit.
		void loadPreset(ChordPads& pads, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const auto preset = parameters.at("preset").get<std::string>();
			const int root = parameters.value("root", pads.rootKey);
			require(root >= 0 && root < 12, "root must be 0 to 11");
			const std::string load = parameters.value("load", std::string("chordsAndPlayers"));
			const std::vector<midi::ChordSymbol> chords = chordpads::presetChords(preset, root);
			const Json mine = chords.empty() ? userPresets(context).value(preset, Json()) : Json();
			require(!chords.empty() || mine.is_object(), "no chord pads preset " + preset);
			if (load != "players")
			{
				const Json saved = mine.is_object() ? mine.value("pads", Json::array()) : Json::array();
				size_t next = 0;
				for (size_t i = 0; i < pads.pads.size(); ++i)
				{
					ChordPad& pad = pads.pads[i];
					if (pad.locked)
						continue;
					pad = ChordPad();
					if (!chords.empty() && next < chords.size())
					{
						pad.chord = midi::chordName(chords[next++]);
					}
					else if (i < saved.size() && saved[i].is_object())
					{
						const midi::ChordSymbol chord = chordOf(saved[i].value("chord", std::string()));
						pad.chord = chord.root < 0 ? std::string() : midi::chordName(chord);
						pad.voicings = voicingsFromJson(saved[i]);
						pad.adaptive = saved[i].value("adaptive", true);
					}
				}
				pads.rootKey = chords.empty() ? pitchClass(mine.value("rootKey", 0)) : root;
				pads.preset = preset;
				const std::vector<std::string>& scales = chordpads::presetNames();
				pads.scale = chords.empty() ? mine.value("scale", std::string("major")) : preset;
				if (std::find(scales.begin(), scales.end(), pads.scale) == scales.end())
					pads.scale = "major";
			}
			if (load != "chords")
			{
				pads.players = chords.empty() ? playersFromJson(mine.value("players", Json::array()))
											  : std::vector<ChordPlayer>{ChordPlayer()};
				// Tracks are the project's, so even a preset that has them plays none.
				for (ChordPlayer& player : pads.players)
					player.track = 0;
				if (pads.players.empty()) // a preset from before the players
				{
					pads.players = {ChordPlayer()};
					pads.players.front().octaveOffset = std::clamp(mine.value("octaveOffset", 0), -3, 3);
				}
				pads.player = std::clamp(
					chords.empty() ? mine.value("player", 0) : 0, 0, static_cast<int>(pads.players.size()) - 1);
				// A user preset keeps the players' mode with its pattern (p. 1370); one from before keeps the pads'.
				if (chords.empty() && mine.contains("mode"))
				{
					const std::string mode = mine.value("mode", std::string());
					pads.mode = mode == "pattern" || mode == "sections" ? mode : "plainChords";
					pads.pattern = patternFromJson(mine.value("pattern", Json()));
				}
			}
		}

		// chordPads.assistant, outside the registration to keep that within clang-tidy's function size limit.
		Json assistant(const Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const int key = parameters.value("rootKey", project.chordPads.rootKey);
			require(key >= 0 && key < 12, "rootKey must be 0 to 11");
			// The chords that follow a chord most strongly, the best three on roots of their own
			// (chordpads::suggestions), kept as asked.
			std::map<std::string, std::vector<midi::ChordSymbol>> following;
			const auto after = [&following, key](const midi::ChordSymbol& chord, const std::string& scale)
			{
				const auto [found, added] = following.try_emplace(midi::chordName(chord));
				if (added)
					for (const chordpads::Suggestion& next :
						chordpads::suggestions(chord, key, scale, "cadence", 0, "all", midi::ChordSymbol()))
						if (const auto sameRoot = [&next](const midi::ChordSymbol& each)
							{ return each.root == next.chord.root; };
							found->second.size() < 3 && !sameRoot(chord) &&
							std::none_of(found->second.begin(), found->second.end(), sameRoot))
							found->second.push_back(next.chord);
				return found->second;
			};
			// The progressions that go on from a chord (p. 1325): the best three chords after it, each with the best
			// one after that which isn't on the chord's root again.
			const auto progressions = [&after](const midi::ChordSymbol& chord, const std::string& scale)
			{
				Json result = Json::array();
				for (const midi::ChordSymbol& next : after(chord, scale))
				{
					Json progression = Json::array({midi::chordName(next)});
					const std::vector<midi::ChordSymbol> last = after(next, scale);
					const auto found = std::find_if(last.begin(), last.end(),
						[&chord](const midi::ChordSymbol& each) { return each.root != chord.root; });
					if (found != last.end())
						progression.push_back(midi::chordName(*found));
					result.push_back(std::move(progression));
				}
				return result;
			};
			// A chord's degree in the key, empty for a chord with notes outside the key's scale.
			const bool goesOn = parameters.value("progressions", false);
			const auto entry = [key, goesOn, &progressions](const midi::ChordSymbol& chord, const std::string& scale)
			{
				const std::vector<int> steps = scaleOf(scale);
				const std::vector<int> classes = classesOf(chord);
				const bool inKey = std::all_of(
					classes.begin(), classes.end(), [&steps, key](int note) { return inScale(steps, key, note); });
				Json item = {{"chord", midi::chordName(chord)},
					{"degree", inKey ? chordpads::degreeName(chord, key, scale) : std::string()}};
				if (goesOn)
					item["progressions"] = progressions(chord, scale);
				return item;
			};
			if (parameters.at("kind") == "circle")
			{
				const bool minor = parameters.value("minor", false);
				const std::string scale = minor ? "minor" : "major";
				Json outer = Json::array();
				Json inner = Json::array();
				for (int i = 0; i < 12; ++i)
				{
					midi::ChordSymbol major;
					major.root = pitchClass(key + (minor ? 3 : 0) + (7 * i));
					midi::ChordSymbol relative;
					relative.root = pitchClass(major.root + 9);
					relative.type = "min";
					outer.push_back(entry(major, scale));
					inner.push_back(entry(relative, scale));
				}
				return Json{{"outer", outer}, {"inner", inner}};
			}
			const midi::ChordSymbol reference = chordFrom(parameters.value("chord", std::string()));
			Json suggestions = Json::array();
			const std::string& scale = project.chordPads.scale;
			const std::string algorithm = parameters.value("algorithm", std::string("cadence"));
			const bool near = parameters.at("kind") == "proximity";
			const midi::ChordSymbol next =
				parameters.contains("next") ? chordFrom(parameters.at("next").get<std::string>()) : midi::ChordSymbol();
			for (const chordpads::Suggestion& suggestion : near
					? chordpads::proximity(reference, key, scale)
					: chordpads::suggestions(reference, key, scale, algorithm, parameters.value("commonNotes", 2),
						  algorithm == "cadence" ? parameters.value("cadenceType", std::string("all")) : "all", next))
			{
				Json item = entry(suggestion.chord, scale);
				item["degree"] = chordpads::degreeName(suggestion.chord, key, scale);
				item["level"] = suggestion.level;
				if (near)
					item["distance"] = suggestion.distance;
				suggestions.push_back(item);
			}
			return Json{{"suggestions", suggestions}};
		}
		// chordPads.set: the settings the parameters give.
		void applyPadSettings(Project& project, const Json& parameters)
		{
			ChordPads& pads = project.chordPads;
			if (parameters.contains("rootKey"))
			{
				const int key = parameters.at("rootKey").get<int>();
				require(key >= 0 && key < 12, "rootKey must be 0 to 11");
				if (parameters.value("transposePads", false))
				{
					int step = pitchClass(key - pads.rootKey);
					step = step > 6 ? step - 12 : step;
					for (ChordPad& pad : pads.pads)
						if (!pad.chord.empty() && !pad.locked)
							pad.chord = midi::chordName(chordpads::transposed(chordOf(pad.chord), step));
				}
				pads.rootKey = key;
			}
			if (parameters.contains("padCount"))
			{
				const int count = parameters.at("padCount").get<int>();
				require(count >= 1 && count <= g_maxPads, "padCount must be 1 to 32");
				pads.pads.resize(static_cast<size_t>(count));
				if (pads.reference >= count)
					pads.reference = -1;
			}
			if (parameters.contains("player"))
			{
				pads.player = parameters.at("player").get<int>();
				require(pads.player >= 0 && pads.player < static_cast<int>(pads.players.size()),
					"no chord pads player " + std::to_string(pads.player));
			}
			if (parameters.contains("octaveOffset"))
			{
				ChordPlayer& player = pads.players.at(static_cast<size_t>(pads.player));
				require(player.library == "basic", "the octave offset is a basic player's");
				player.octaveOffset = parameters.at("octaveOffset").get<int>();
				require(player.octaveOffset >= -3 && player.octaveOffset <= 3, "octaveOffset must be -3 to 3");
			}
			pads.velocity = parameters.value("velocity", pads.velocity);
			require(pads.velocity >= 1 && pads.velocity <= 127, "velocity must be 1 to 127");
			pads.remote = parameters.value("remote", pads.remote);
			pads.remoteStart = parameters.value("remoteStart", pads.remoteStart);
			pads.remoteEnd = parameters.value("remoteEnd", pads.remoteEnd);
			require(pads.remoteStart >= 0 && pads.remoteEnd <= 127 && pads.remoteStart <= pads.remoteEnd,
				"the remote keys must be MIDI notes, remoteStart up to remoteEnd");
			pads.stepInput = parameters.value("stepInput", pads.stepInput);
			pads.moveInsert = parameters.value("moveInsert", pads.moveInsert);
			pads.outputMode = parameters.value("outputMode", pads.outputMode);
			pads.latch = parameters.value("latch", pads.latch);
			pads.overlaps = parameters.value("overlaps", pads.overlaps);
			pads.filterNotes = parameters.value("filterNotes", pads.filterNotes);
			pads.modifiers = parameters.value("modifiers", pads.modifiers);
			if (parameters.contains("modifierKeys"))
				for (size_t i = 0; i < g_modifierNames.size(); ++i)
					if (const Json& keys = parameters.at("modifierKeys"); keys.contains(g_modifierNames.at(i)))
					{
						const int key = keys.at(g_modifierNames.at(i)).get<int>();
						require(key >= 0 && key <= 127, "modifierKeys must be MIDI notes, 0 to 127");
						pads.modifierKeys.at(i) = key;
					}
			pads.remotePort = parameters.value("remotePort", pads.remotePort);
			pads.snapPlayback = parameters.value("snapPlayback", pads.snapPlayback);
			pads.mode = parameters.value("mode", pads.mode);
			pads.velocityFromKeyboard = parameters.value("velocityFromKeyboard", pads.velocityFromKeyboard);
			pads.flats = parameters.value("flats", pads.flats);
			readFive(pads.sectionKeys, parameters.value("sectionKeys", Json()), -1, 127, "sectionKeys");
			readFive(pads.subsectionKeys, parameters.value("subsectionKeys", Json()), -1, 127, "subsectionKeys");
			readFive(
				pads.subsectionSections, parameters.value("subsectionSections", Json()), 0, 4, "subsectionSections");
			readFive(
				pads.subsectionOffsets, parameters.value("subsectionOffsets", Json()), -48, 48, "subsectionOffsets");
			pads.sectionPlay = parameters.value("sectionPlay", pads.sectionPlay);
			pads.latchPads = parameters.value("latchPads", pads.latchPads);
			pads.spread = parameters.value("spread", pads.spread);
			if (parameters.contains("mutedSections"))
			{
				const Json& muted = parameters.at("mutedSections");
				for (size_t i = 0; i < pads.mutedSections.size() && i < muted.size(); ++i)
					pads.mutedSections.at(i) = muted[i].get<bool>();
			}
			if (parameters.contains("playerKeys"))
			{
				std::array<int, 5> keys = {pads.playerKeys.at(0), pads.playerKeys.at(1), pads.playerKeys.at(2), -1, -1};
				readFive(keys, parameters.at("playerKeys"), -1, 127, "playerKeys");
				pads.playerKeys = {keys.at(0), keys.at(1), keys.at(2)};
			}
			if (parameters.contains("controlSources"))
			{
				const Json& sources = parameters.at("controlSources");
				for (size_t i = 0; i < pads.controlSources.size() && i < sources.size(); ++i)
					pads.controlSources.at(i) = sources[i].get<std::string>();
			}
			if (parameters.contains("controlNumbers"))
			{
				std::array<int, 5> numbers = {
					pads.controlNumbers.at(0), pads.controlNumbers.at(1), pads.controlNumbers.at(2), 0, 0};
				readFive(numbers, parameters.at("controlNumbers"), 0, 127, "controlNumbers");
				pads.controlNumbers = {numbers.at(0), numbers.at(1), numbers.at(2)};
			}
			if (parameters.contains("stepPosition"))
			{
				const time::Ticks end = stepEnd(project);
				pads.stepPosition = parameters.at("stepPosition").get<time::Ticks>();
				require(pads.stepPosition >= 0 && pads.stepPosition <= end,
					"stepPosition must be 0 to " + std::to_string(end) + " ticks");
			}
			if (parameters.contains("stepBars"))
			{
				// An unsigned number past int64_t's range is as far on as any; the bars are clamped before the
				// sum, which then can't overflow, and after it, to the bars step input writes at.
				const Json& given = parameters.at("stepBars");
				constexpr int64_t most = std::numeric_limits<int64_t>::max();
				const int64_t requested =
					given.is_number_unsigned() && given.get<uint64_t>() > static_cast<uint64_t>(most)
					? most
					: given.get<int64_t>();
				const time::SignatureMap& signatures = project.signatures;
				const int64_t lastBar = lastStepBar(project);
				const int64_t bars = std::clamp<int64_t>(requested, -lastBar - 1, lastBar + 1);
				pads.stepPosition = signatures.barStart(
					std::clamp<int64_t>(signatures.toBarsBeats(pads.stepPosition).bar + bars, 0, lastBar));
			}
		}

	}

	void ProjectModel::registerChordPadCommands(Engine& engine)
	{
		const Json integerSchema = {{"type", "integer"}};
		const Json booleanSchema = {{"type", "boolean"}};
		const Json stringSchema = {{"type", "string"}};
		const Json padsResult = padsResultSchema();
		// What the remote's input and chordPads.listen keep, for the commands that play the pads.
		auto remote = std::make_shared<ChordPadRemote>();
		// Another project: its pads are others, so a pending Assign from MIDI Input or MIDI Learn ends, and the held
		// pads, the pad triggered last and the controls' steps start again.
		m_chordPadsOpened = [remote](CommandContext& context)
		{
			const bool listening = !remote->listen.empty();
			*remote = ChordPadRemote();
			if (listening)
			{
				context.call("midi.padListen", {{"on", false}});
				context.emit("chordPads.listening", {{"listening", nullptr}});
			}
		};
		add(engine,
			{"chordPads.get", 1,
				"The chord pads (reference manual pp. 1346-1391): pads, each with its chord (\"\" while unassigned), "
				"degree (its scale degree as a roman numeral, in the loaded preset's scale on the root key), nashville "
				"(the same in the Nashville Number System, such as 2m), pitches (the voicing it plays, from the lowest "
				"up), voicing (the inversion of its basic voicing), adaptive (adaptive voicing), locked and key (the "
				"remote key that triggers it, or null); rootKey (0 C to 11 B); reference (the adaptive voicing "
				"reference pad, or -1); octaveOffset (the selected basic player's); players (each with its name, "
				"library, style and octaveOffset) and player (the selected one's index); velocity (of pads triggered "
				"with the mouse); remote, remoteStart and remoteEnd (the pads' remote keys); preset (the last loaded) "
				"and scale (its scale); stepInput, moveInsert and stepPosition (ticks); outputMode, latch, overlaps, "
				"filterNotes, modifiers, modifierKeys and remotePort (as chordPads.set takes them); listening, what "
				"chordPads.listen listens for ({assign: pad}, {learn: target} or {chordEvent: event}), or null.",
				objectSchema({}), padsResult, true},
			[remote](Project& project, CommandContext&)
			{
				Json result = chordPadsJson(project);
				result["listening"] = remote->listening();
				return result;
			});
		add(engine,
			{"chordPads.set", 1,
				"Changes the chord pads' settings: rootKey (0 C to 11 B; with transposePads the assigned unlocked pads "
				"move with it, the nearer way, reference manual p. 1365, without only their degrees change, p. 1364); "
				"padCount (1 to 32, the number of pads; pads beyond it go); player (the selected player, "
				"chordPads.addPlayer); octaveOffset (-3 to 3, the selected basic player's Octave Offset, p. 1377); "
				"velocity (1 to 127, Velocity on Mouse Click); remote (Pad Remote Control: notes from MIDI inputs on "
				"the remote keys trigger the pads instead of playing, p. 1386), remoteStart and remoteEnd (Pads Remote "
				"Range Start and End, MIDI notes: the first key triggers the first pad and so on); stepInput, "
				"moveInsert and stepPosition (ticks, from 0 to the end of the bar the longest project, 2^48 samples, "
				"ends in at the project's tempo) for chordPads.step (p. 1369); stepBars moves the step position by "
				"bars, to a bar's start, at most that bar's (after stepPosition), as Left and Right Arrow move the "
				"step input cursor. Moving the step position is no undo step of its own; with another change it goes "
				"back on undo. outputMode (Chord Pad Output Mode, p. 1347, on by default): on, the pads play into "
				"every MIDI and instrument track that monitors or is record-enabled; off, only into those whose "
				"midiInput is chordPads (channel.set). latch (Latch Chords, p. 1386): a pad's chord plays until the "
				"pad is triggered again. overlaps (p. 1379), what a chord played over another does with the other's "
				"notes: holdFirst (the default: they go on until their own off; shared notes sound once), legato (they "
				"end but for the shared ones, which go on) or stopFirst (they all end). filterNotes (Filter Notes From "
				"MIDI Thru): the remote keys of pads without a chord play nothing. modifiers activates the chord "
				"modifiers' remote keys (p. 1387), modifierKeys (MIDI notes by name: previousVoicing, nextVoicing, "
				"fewerTensions, moreTensions, transposeDown, transposeUp; C2 to F2 by default): such a key changes the "
				"pads whose remote keys are down, or else the one triggered last, and plays nothing. remotePort: the "
				"MIDI input whose notes trigger the pads, its midi.portSettings key such as dummy/in/Keys (p. 1386); "
				"empty (the default) for all MIDI inputs. snapPlayback (Snap Playback to Musical Grid, p. 1349): while "
				"the transport plays, a triggered pad's chord starts at the next position of the quantize grid "
				"(quantize.set). mode (Player Mode, p. 1378): plainChords, or pattern, which plays the pattern "
				"(chordPads.setPattern) with the notes of the chord that plays, velocityFromKeyboard with the velocity "
				"it was triggered with instead of the pattern's. flats (the Root Key pane's Enh. Shift, p. 1363): the "
				"pads' spelled names have flats, Db for C#. mode sections (pp. 1381-1385): a pad's remote key chooses "
				"its chord and plays nothing; the remote keys of sectionKeys (five MIDI notes, -1 for none; G2 to B2 "
				"by default) play its sections, the notes from the lowest up, one each, and the rest to the top "
				"section, or with spread spread over them; subsectionKeys play the sections of subsectionSections "
				"moved by subsectionOffsets semitones; sectionPlay sections (with the pad's key down), chordPads (the "
				"pad triggered last) or combination (either first); latchPads (Latch Chord Pads): the sections go on "
				"after the pad's key goes up; mutedSections (five) play nothing. playerKeys (Select/Mute Player, p. "
				"1389): the remote keys that select the previous and the next player and mute or unmute the selected "
				"one, -1 for none. controlSources (Modify All Pad Voicings, Modify All Pad Tensions, Transpose All "
				"Pads, p. 1387): what moves them from the remote's input, none, aftertouch, pitchBend or controller "
				"(of controlNumbers): a control at rest changes nothing: aftertouch and controllers rest at 0 and go "
				"up to 3 inversions up, 3 more tensions and 6 semitones up; pitch bend rests in its middle and goes "
				"from 3 inversions and 6 semitones down to 3 and 6 up, and from none to 3 more tensions above its "
				"middle. A pad that follows a move only partly, such as one with tensions or at the limit of 12 "
				"inversions, goes back as far as it went, and one whose chord changed another way meanwhile, such as "
				"by chordPads.assign, stays as it is; once the voicings control rests, the pads it turned adaptive "
				"voicing off for have it again. Each gesture of a control is one undo step; a second without a move "
				"ends the gesture.",
				objectSchema({{"rootKey", integerSchema}, {"transposePads", booleanSchema}, {"padCount", integerSchema},
					{"octaveOffset", integerSchema}, {"player", integerSchema}, {"velocity", integerSchema},
					{"remote", booleanSchema}, {"remoteStart", integerSchema}, {"remoteEnd", integerSchema},
					{"stepInput", booleanSchema}, {"moveInsert", booleanSchema}, {"stepPosition", integerSchema},
					{"stepBars", integerSchema}, {"outputMode", booleanSchema}, {"latch", booleanSchema},
					{"overlaps", {{"type", "string"}, {"enum", overlapNames()}}}, {"filterNotes", booleanSchema},
					{"modifiers", booleanSchema},
					{"modifierKeys",
						{{"type", "object"}, {"additionalProperties", false},
							{"properties",
								{{"previousVoicing", integerSchema}, {"nextVoicing", integerSchema},
									{"fewerTensions", integerSchema}, {"moreTensions", integerSchema},
									{"transposeDown", integerSchema}, {"transposeUp", integerSchema}}}}},
					{"remotePort", stringSchema}, {"snapPlayback", booleanSchema},
					{"mode", {{"type", "string"}, {"enum", {"plainChords", "pattern", "sections"}}}},
					{"velocityFromKeyboard", booleanSchema}, {"flats", booleanSchema},
					{"sectionKeys", {{"type", "array"}, {"items", integerSchema}, {"maxItems", 5}}},
					{"subsectionKeys", {{"type", "array"}, {"items", integerSchema}, {"maxItems", 5}}},
					{"subsectionSections", {{"type", "array"}, {"items", integerSchema}, {"maxItems", 5}}},
					{"subsectionOffsets", {{"type", "array"}, {"items", integerSchema}, {"maxItems", 5}}},
					{"sectionPlay", {{"type", "string"}, {"enum", {"sections", "chordPads", "combination"}}}},
					{"latchPads", booleanSchema}, {"spread", booleanSchema},
					{"mutedSections", {{"type", "array"}, {"items", booleanSchema}, {"maxItems", 5}}},
					{"playerKeys", {{"type", "array"}, {"items", integerSchema}, {"maxItems", 3}}},
					{"controlSources",
						{{"type", "array"},
							{"items",
								{{"type", "string"}, {"enum", {"none", "aftertouch", "pitchBend", "controller"}}}},
							{"maxItems", 3}}},
					{"controlNumbers", {{"type", "array"}, {"items", integerSchema}, {"maxItems", 3}}}}),
				padsResult, false},
			[](Project& project, CommandContext& context)
			{
				applyPadSettings(project, context.parameters());
				return padsChanged(project, context);
			});
		add(engine,
			{"chordPads.addPlayer", 1,
				"Add Player (reference manual pp. 1376-1377): a basic, piano or guitar player (library) with a name "
				"(default after its library) and, for piano and guitar, a voicing style (style, default the library's "
				"first: chord.setTrack lists them), which becomes the selected player whose voicings the pads play. At "
				"most 8.",
				objectSchema({{"library", {{"type", "string"}, {"enum", midi::voicingLibraries()}}},
								 {"name", stringSchema}, {"style", stringSchema}, {"track", integerSchema}},
					{"library"}),
				padsResult, false},
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				ChordPads& pads = project.chordPads;
				require(pads.players.size() < 8, "the chord pads have 8 players already");
				ChordPlayer player;
				player.library = parameters.at("library").get<std::string>();
				std::string named = player.library + " Player";
				named.front() = static_cast<char>(std::toupper(static_cast<unsigned char>(named.front())));
				player.name = parameters.value("name", named);
				player.style = parameters.value("style", std::string());
				const std::vector<std::string>& styles = midi::voicingStyles(player.library);
				require(player.style.empty() || std::find(styles.begin(), styles.end(), player.style) != styles.end(),
					"no " + player.library + " voicing style " + player.style);
				player.track = playerTrack(project, parameters.value("track", ObjectId{0}), -1);
				pads.players.push_back(player);
				pads.player = static_cast<int>(pads.players.size()) - 1;
				return padsChanged(project, context);
			});
		add(engine,
			{"chordPads.setPlayer", 1,
				"Changes a chord pads player (player, default the selected one; reference manual p. 1377): name "
				"(Rename Selected Player), style (Chord Voicing Style, piano and guitar players: their library's "
				"styles), octaveOffset (-3 to 3, basic players), track (Using Different Players on Multiple Tracks, p. "
				"1377: a MIDI or instrument track that gets this player's voicings while the other tracks get the "
				"selected player's; 0 for none; one player a track), muted (Select/Mute Player, p. 1389: it plays "
				"nothing).",
				objectSchema({{"player", integerSchema}, {"name", stringSchema}, {"style", stringSchema},
					{"octaveOffset", integerSchema}, {"track", integerSchema}, {"muted", booleanSchema}}),
				padsResult, false},
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				ChordPads& pads = project.chordPads;
				const int index = parameters.value("player", pads.player);
				require(index >= 0 && index < static_cast<int>(pads.players.size()),
					"no chord pads player " + std::to_string(index));
				ChordPlayer& player = pads.players.at(static_cast<size_t>(index));
				player.name = parameters.value("name", player.name);
				require(!player.name.empty(), "a player needs a name");
				if (parameters.contains("style"))
				{
					player.style = parameters.at("style").get<std::string>();
					const std::vector<std::string>& styles = midi::voicingStyles(player.library);
					require(player.library != "basic" &&
							std::find(styles.begin(), styles.end(), player.style) != styles.end(),
						"no " + player.library + " voicing style " + player.style);
				}
				if (parameters.contains("octaveOffset"))
				{
					require(player.library == "basic", "the octave offset is a basic player's");
					player.octaveOffset = parameters.at("octaveOffset").get<int>();
					require(player.octaveOffset >= -3 && player.octaveOffset <= 3, "octaveOffset must be -3 to 3");
				}
				if (parameters.contains("track"))
					player.track = playerTrack(project, parameters.at("track").get<ObjectId>(), index);
				player.muted = parameters.value("muted", player.muted);
				return padsChanged(project, context);
			});
		add(engine,
			{"chordPads.removePlayer", 1,
				"Delete Selected Player (reference manual p. 1377): removes a chord pads player (player, default the "
				"selected one), but not the last one. The one before it is selected.",
				objectSchema({{"player", integerSchema}}), padsResult, false},
			[](Project& project, CommandContext& context)
			{
				ChordPads& pads = project.chordPads;
				const int index = context.parameters().value("player", pads.player);
				require(index >= 0 && index < static_cast<int>(pads.players.size()),
					"no chord pads player " + std::to_string(index));
				require(pads.players.size() > 1, "the chord pads keep one player");
				pads.players.erase(pads.players.begin() + index);
				for (ChordPad& pad : pads.pads)
					if (static_cast<int>(pad.voicings.size()) > index)
						pad.voicings.erase(pad.voicings.begin() + index);
				if (pads.player >= index && pads.player > 0)
					--pads.player;
				return padsChanged(project, context);
			});
		registerChordPadEditCommands(engine);
		registerChordPadStepCommands(engine);
		registerChordPadPlayCommands(engine, remote);
	}

	void ProjectModel::registerChordPadEditCommands(Engine& engine)
	{
		const Json integerSchema = {{"type", "integer"}};
		const Json booleanSchema = {{"type", "boolean"}};
		const Json stringSchema = {{"type", "string"}};
		const Json padsSchema = {{"type", "array"}, {"items", integerSchema}};
		const Json padsResult = padsResultSchema();
		add(engine,
			{"chordPads.setPattern", 1,
				"The pattern of the pattern player mode (reference manual pp. 1379-1380), which it turns on: from a "
				"MIDI part (part: its notes, their distinct pitches the voices from the lowest up, 3 to 5 of them, as "
				"long as the part; as a MIDI part dropped on the Player Mode section does) or a preset (arpeggioUp, "
				"arpeggioDown, brokenChord, eighths: a bar of four voices) or a MIDI file (file, a path: Import from "
				"MIDI Loop, its notes on all its tracks as long as its longest track). At most 64 notes.",
				needsOne(objectSchema({{"part", integerSchema},
					{"preset", {{"type", "string"}, {"enum", patternPresetNames()}}}, {"file", stringSchema}})),
				padsResult, false},
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				require(static_cast<int>(parameters.contains("part")) +
							static_cast<int>(parameters.contains("preset")) +
							static_cast<int>(parameters.contains("file")) ==
						1,
					"give a part, a preset or a file");
				ChordPads& pads = project.chordPads;
				if (parameters.contains("preset"))
				{
					pads.pattern = patternPreset(parameters.at("preset").get<std::string>());
				}
				else if (parameters.contains("file"))
				{
					pads.pattern = patternFromFile(parameters.at("file").get<std::string>());
				}
				else
				{
					const auto id = parameters.at("part").get<ObjectId>();
					const auto found = project.midiParts.find(id);
					require(found != project.midiParts.end(), "no MIDI part " + std::to_string(id));
					const MidiPart& part = found->second;
					const time::Ticks start = time::toTicks(part.position, project.tempo, project.sampleRate);
					const time::Ticks end = time::toTicks(
						{part.position.base, part.position.value + part.length}, project.tempo, project.sampleRate);
					std::vector<LoopNote> notes;
					notes.reserve(part.notes.size());
					for (const auto& [noteId, note] : part.notes)
						notes.push_back({note.position, note.length, note.pitch,
							static_cast<int>(std::lround(note.velocity * 127.0 / 65535.0))});
					pads.pattern = patternOf(part.name, end - start, std::move(notes));
				}
				pads.mode = "pattern";
				return padsChanged(project, context);
			});
		add(engine,
			{"chordPads.assign", 1,
				"Assigns chords to chord pads (reference manual pp. 1356-1362): each of assignments has a pad and a "
				"chord as the chord editor's text input takes it (such as Cmaj7, Dm7(9) or C/E; \"\" removes the "
				"assignment), pitches (MIDI notes, Assign from MIDI Input: the chord they make) or symbol (the chord "
				"editor's buttons, p. 1357: root 0 C to 11 B, type maj, min, dim, aug, sus2 or sus4, tensions such as "
				"7, maj7, 9 and b9, and bass, a pitch class or -1 for the root's, as chordPads.get's symbol). The "
				"pad's voicing goes back to its basic voicing with adaptive voicing. Locked pads are refused.",
				objectSchema({{"assignments",
								 {{"type", "array"},
									 {"items",
										 objectSchema({{"pad", integerSchema}, {"chord", stringSchema},
														  {"pitches", padsSchema}, {"symbol", {{"type", "object"}}}},
											 {"pad"})}}}},
					{"assignments"}),
				padsResult, false},
			[](Project& project, CommandContext& context)
			{
				for (const Json& item : context.parameters().at("assignments"))
				{
					ChordPad& pad = padAt(project.chordPads, item.at("pad"));
					require(!pad.locked, "chord pad " + std::to_string(item.at("pad").get<int>()) + " is locked");
					require(static_cast<int>(item.contains("chord")) + static_cast<int>(item.contains("pitches")) +
								static_cast<int>(item.contains("symbol")) ==
							1,
						"give a chord, pitches or a symbol");
					if (item.contains("symbol"))
					{
						const Json& given = item.at("symbol");
						midi::ChordSymbol symbol;
						symbol.root = given.value("root", -1);
						require(symbol.root >= 0 && symbol.root < 12, "a chord's root is 0 to 11");
						symbol.type = given.value("type", std::string("maj"));
						const std::vector<std::string>& types = midi::chordTypeNames();
						require(std::find(types.begin(), types.end(), symbol.type) != types.end(),
							"no chord type " + symbol.type);
						const std::vector<std::string>& known = midi::chordTensions();
						for (const Json& tension : given.value("tensions", Json::array()))
						{
							const auto name = tension.get<std::string>();
							require(std::find(known.begin(), known.end(), name) != known.end(), "no tension " + name);
							if (std::find(symbol.tensions.begin(), symbol.tensions.end(), name) ==
								symbol.tensions.end())
								symbol.tensions.push_back(name);
						}
						sortTensions(symbol.tensions);
						symbol.bass = given.value("bass", -1);
						require(symbol.bass >= -1 && symbol.bass < 12, "a chord's bass is -1 or 0 to 11");
						if (symbol.bass == symbol.root)
							symbol.bass = -1;
						pad.chord = midi::chordName(symbol);
					}
					else if (item.contains("pitches"))
					{
						const std::optional<midi::ChordSymbol> chord =
							midi::recognizeChordSymbol(item.at("pitches").get<std::vector<int>>(), true, true);
						require(chord.has_value(), "the pitches make no chord");
						pad.chord = midi::chordName(chord.value_or(midi::ChordSymbol()));
					}
					else
					{
						const auto text = item.at("chord").get<std::string>();
						pad.chord = text.empty() ? std::string() : midi::chordName(chordFrom(text));
					}
					pad.voicings.clear();
					pad.adaptive = true;
				}
				return padsChanged(project, context);
			});
		add(engine,
			{"chordPads.modify", 1,
				"The pad modifiers (reference manual pp. 1351-1352) on the assigned, unlocked pads of pads: transpose "
				"moves their chords by semitones, tensions adds (more) or takes away (fewer) as many tensions, voicing "
				"steps through their voicings (inversions), which turns their adaptive voicing off, and without takes "
				"away the tensions it names, as chord names write them (\"9\", \"#11\"), after the others; a name that "
				"is no tension is an error.",
				objectSchema({{"pads", padsSchema}, {"transpose", integerSchema}, {"tensions", integerSchema},
								 {"voicing", integerSchema}, {"without", {{"type", "array"}, {"items", stringSchema}}}},
					{"pads"}),
				padsResult, false},
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				ChordPads& pads = project.chordPads;
				const std::vector<std::string>& known = midi::chordTensions();
				for (const Json& tension : parameters.value("without", Json::array()))
					require(std::find(known.begin(), known.end(), tension.get<std::string>()) != known.end(),
						"no tension " + tension.get<std::string>());
				const std::vector<std::vector<int>> voicings = chordPadVoicings(pads);
				for (const Json& index : parameters.at("pads"))
				{
					ChordPad& pad = padAt(pads, index);
					if (pad.chord.empty() || pad.locked)
						continue;
					midi::ChordSymbol chord = chordOf(pad.chord);
					chord = chordpads::transposed(chord, parameters.value("transpose", 0));
					chord = chordpads::withTensions(chord, parameters.value("tensions", 0), pads.rootKey);
					for (const Json& tension : parameters.value("without", Json::array()))
						chord.tensions.erase(
							std::remove(chord.tensions.begin(), chord.tensions.end(), tension.get<std::string>()),
							chord.tensions.end());
					if (parameters.contains("voicing"))
					{
						if (pad.adaptive)
							setVoicing(pad, pads.player, inversionOf(pads, chord, voicings[index.get<size_t>()]));
						// The selected player's voicing only (reference manual p. 1378).
						setVoicing(pad, pads.player, voicingOf(pad, pads.player) + parameters.at("voicing").get<int>());
						pad.adaptive = false;
					}
					pad.chord = midi::chordName(chord);
				}
				return padsChanged(project, context);
			});
		add(engine,
			{"chordPads.setPad", 1,
				"Changes a chord pad's state (reference manual p. 1351): locked (Lock: its chord and voicing can't "
				"change; locking turns adaptive voicing off), adaptive (Adaptive Voicing: it takes the voicing nearest "
				"to the reference pad's) and reference (Adaptive Voicing Reference: true makes it the reference, false "
				"leaves no pad the reference).",
				objectSchema({{"pad", integerSchema}, {"locked", booleanSchema}, {"adaptive", booleanSchema},
								 {"reference", booleanSchema}},
					{"pad"}),
				padsResult, false},
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				ChordPads& pads = project.chordPads;
				ChordPad& pad = padAt(pads, parameters.at("pad"));
				const int index = parameters.at("pad").get<int>();
				if (parameters.contains("locked"))
				{
					pad.locked = parameters.at("locked").get<bool>();
					if (pad.locked)
						pad.adaptive = false;
				}
				if (parameters.contains("adaptive"))
				{
					require(!pad.locked || !parameters.at("adaptive").get<bool>(), "the pad is locked");
					pad.adaptive = parameters.at("adaptive").get<bool>();
				}
				if (parameters.contains("reference") && parameters.at("reference").get<bool>())
					pads.reference = index;
				else if (parameters.contains("reference") && pads.reference == index)
					pads.reference = -1;
				return padsChanged(project, context);
			});
		add(engine,
			{"chordPads.move", 1,
				"Swaps the chord assignments of two pads with their settings, or with copy copies from's to to "
				"(reference manual p. 1361). The adaptive voicing reference stays on its pad. A locked to is refused.",
				objectSchema({{"from", integerSchema}, {"to", integerSchema}, {"copy", booleanSchema}}, {"from", "to"}),
				padsResult, false},
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				ChordPads& pads = project.chordPads;
				ChordPad& from = padAt(pads, parameters.at("from"));
				ChordPad& to = padAt(pads, parameters.at("to"));
				require(!to.locked, "chord pad " + std::to_string(parameters.at("to").get<int>()) + " is locked");
				if (parameters.value("copy", false))
				{
					to = from;
				}
				else
				{
					require(
						!from.locked, "chord pad " + std::to_string(parameters.at("from").get<int>()) + " is locked");
					std::swap(from, to);
				}
				return padsChanged(project, context);
			});
		add(engine,
			{"chordPads.fromChordTrack", 1,
				"Assign from Chord Track (reference manual p. 1361): the chord track's chords, in their order and each "
				"once, onto the pads from the first; the other unlocked pads become unassigned. Undefined chords are "
				"left out. With pad, as chord events dragged onto that pad (p. 1337): they go onto it and the unlocked "
				"pads after it, and the other pads keep their chords. events: only these chord events.",
				objectSchema({{"pad", integerSchema}, {"events", padsSchema}}), padsResult, false},
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto chosen = parameters.value("events", std::vector<ObjectId>());
				for (const ObjectId id : chosen)
					require(hasChordEvent(project, id), "no chord event " + std::to_string(id));
				std::vector<std::string> chords;
				for (const ChordEvent& event : project.chords.events)
					if (event.text != "X" && std::find(chords.begin(), chords.end(), event.text) == chords.end() &&
						(!parameters.contains("events") ||
							std::find(chosen.begin(), chosen.end(), event.id) != chosen.end()))
						chords.push_back(event.text);
				require(!chords.empty(), "the chord track has no chords");
				const bool onto = parameters.contains("pad");
				if (onto)
					padAt(project.chordPads, parameters.at("pad"));
				size_t next = 0;
				for (size_t i = onto ? parameters.at("pad").get<size_t>() : 0; i < project.chordPads.pads.size(); ++i)
				{
					ChordPad& pad = project.chordPads.pads[i];
					if (pad.locked || (onto && next == chords.size()))
						continue;
					pad = ChordPad();
					if (next < chords.size())
						pad.chord = chords[next++];
				}
				require(next > 0, "the chord pads there are locked");
				return padsChanged(project, context);
			});
		add(engine,
			{"chordPads.loadPreset", 1,
				"Loads a chord pads preset (reference manual pp. 1370-1371). The scale-based ones, major, minor, "
				"dorian, phrygian, lydian, mixolydian and locrian, are the triads on the seven degrees of the scale on "
				"root (0 C to 11 B, default the root key), which becomes the root key, onto the pads from the first. "
				"The user's own (chordPads.savePreset) bring back their chords pad by pad with their voicings, their "
				"root key and scale, and their players with the player mode and its pattern. load: chordsAndPlayers "
				"(the default), chords (the chords; the other unlocked pads become unassigned) or players (the player: "
				"for the scale-based presets the basic player with no octave offset). chordPads.presets lists them.",
				objectSchema({{"preset", stringSchema}, {"root", integerSchema},
								 {"load", {{"type", "string"}, {"enum", {"chordsAndPlayers", "chords", "players"}}}}},
					{"preset"}),
				padsResult, false},
			[](Project& project, CommandContext& context)
			{
				loadPreset(project.chordPads, context);
				return padsChanged(project, context);
			});
		add(engine,
			{"chordPads.presets", 1,
				"The chord pads presets that chordPads.loadPreset loads, as Previous and Next Preset step through them "
				"(reference manual p. 1348): the scale-based ones, then the user's own by name.",
				objectSchema({}),
				objectSchema({{"presets", {{"type", "array"}, {"items", stringSchema}}}}, {"presets"}), true},
			[](Project&, CommandContext& context)
			{
				Json names = chordpads::presetNames();
				const Json mine = userPresets(context);
				for (const auto& [name, preset] : mine.items())
					names.push_back(name);
				return Json{{"presets", names}};
			});
		addControl(engine,
			{"chordPads.savePreset", 1,
				"Save Preset (reference manual p. 1371): the chord pads as a preset of the user's own, kept in the "
				"user setting chordPads.presets: each pad's chord, voicing and adaptive voicing, the root key, the "
				"scale and the players without their tracks, with the player mode and its pattern (p. 1370). A preset "
				"of the name is replaced; the scale-based ones can't be. No change to the project.",
				objectSchema({{"name", stringSchema}}, {"name"}), objectSchema({}), false},
			[this, &engine](CommandContext& context)
			{
				const auto name = context.parameters().at("name").get<std::string>();
				require(!name.empty(), "the preset needs a name");
				const std::vector<std::string>& builtIn = chordpads::presetNames();
				require(std::find(builtIn.begin(), builtIn.end(), name) == builtIn.end(),
					name + " is a built-in chord pads preset");
				const ChordPads& pads = m_project.chordPads;
				Json saved = Json::array();
				for (const ChordPad& pad : pads.pads)
					saved.push_back({{"chord", pad.chord}, {"voicings", pad.voicings}, {"adaptive", pad.adaptive}});
				Json players = playersJson(pads);
				for (Json& player : players)
					player.erase("track"); // the project's, while presets are for every project
				const Json preset = {{"pads", saved}, {"rootKey", pads.rootKey}, {"scale", pads.scale},
					{"players", players}, {"player", pads.player}, {"mode", pads.mode},
					{"pattern", patternJson(pads.pattern)}};
				engine.modifySetting(context, g_presetsKey,
					[&name, &preset](const Json& value)
					{
						Json presets = value.is_object() ? value : Json::object();
						presets[name] = preset;
						return presets;
					});
				return Json::object();
			});
		addControl(engine,
			{"chordPads.deletePreset", 1, "Deletes a chord pads preset of the user's own (chordPads.savePreset).",
				objectSchema({{"name", stringSchema}}, {"name"}), objectSchema({}), false},
			[&engine](CommandContext& context)
			{
				const auto name = context.parameters().at("name").get<std::string>();
				require(userPresets(context).contains(name), "no chord pads preset " + name + " of the user's own");
				engine.modifySetting(context, g_presetsKey,
					[&name](const Json& value)
					{
						Json presets = value.is_object() ? value : Json::object();
						presets.erase(name);
						return presets;
					});
				return Json::object();
			});
		add(engine,
			{"chordPads.assistant", 1,
				"The chord assistant (reference manual pp. 1372-1375). kind list (the List assistant): suggestions for "
				"the chord after chord (the reference, such as the selected pad's), at most 24, each with its chord, "
				"its degree in the root key and its level: 0 common (green), 1 adventurous (orange), 2 far (red), by "
				"how many of its notes are outside the scale of the loaded preset (chordPads.get preset) on the root "
				"key; algorithm cadence (the default: the common ones first, and of the same level those that follow "
				"most strongly first) or commonNotes (those that share commonNotes notes, default 2, with it). kind "
				"circle (the Circle of Fifths assistant): outer, the twelve major chords from the root key's in fifths "
				"(minor: from its relative major's), and inner, their relative minor chords, each with its degree in "
				"the key, empty for chords outside it. cadenceType (with cadence, p. 1373): all (the default), or the "
				"chords of one harmonic function, by the scale degree of their root: tonic (I, iii, vi), subdominant "
				"(ii, IV) or dominant (V, vii). kind proximity (the Proximity assistant, p. 1374): the same chords "
				"around the reference, at most 24, nearest first, each with its distance: how many of its notes the "
				"reference doesn't have, one more for a seventh. next (with list, p. 1324): the chord after the "
				"suggested one, such as between two chord events: they lead to it too. rootKey (0 C to 11 B): the key, "
				"by default the chord pads'. With progressions (p. 1325) each chord also has progressions, up to three "
				"pairs of chords that can follow it in the key.",
				objectSchema(
					{{"kind", {{"type", "string"}, {"enum", {"list", "circle", "proximity"}}}}, {"chord", stringSchema},
						{"algorithm", {{"type", "string"}, {"enum", {"cadence", "commonNotes"}}}},
						{"cadenceType", {{"type", "string"}, {"enum", {"all", "tonic", "subdominant", "dominant"}}}},
						{"commonNotes", integerSchema}, {"minor", booleanSchema}, {"next", stringSchema},
						{"progressions", booleanSchema}, {"rootKey", integerSchema}},
					{"kind"}),
				{{"type", "object"}}, true},
			[](Project& project, CommandContext& context) { return assistant(project, context); });
	}

	void ProjectModel::registerChordPadStepCommands(Engine& engine)
	{
		const Json integerSchema = {{"type", "integer"}};
		const Json padsResult = padsResultSchema();
		add(engine,
			{"chordPads.step", 1,
				"Step input from the chord pads (reference manual p. 1369): the pad's chord becomes a chord event at "
				"the start of the bar of the step input position (ticks, chordPads.set stepPosition) on the chord "
				"track, which is added if there is none, and the position moves to the next bar. With moveInsert the "
				"chord events from there on move a bar later first; without, a chord event already there gets the "
				"pad's chord. Needs stepInput, and a bar not after the one the longest project ends in.",
				objectSchema({{"pad", integerSchema}}, {"pad"}), padsResult, false},
			[this](Project& project, CommandContext& context)
			{
				ChordPads& pads = project.chordPads;
				require(pads.stepInput, "step input is off");
				const ChordPad& pad = padAt(pads, context.parameters().at("pad"));
				require(!pad.chord.empty(), "the chord pad has no chord");
				const std::string chord = pad.chord;
				const auto bar = project.signatures.toBarsBeats(pads.stepPosition).bar;
				const time::Ticks at = project.signatures.barStart(bar);
				require(bar <= lastStepBar(project), "the step input position is past the longest project's end");
				const time::Ticks next = project.signatures.barStart(bar + 1);
				if (std::none_of(project.trackById.begin(), project.trackById.end(),
						[](const auto& entry) { return entry.second.type == TrackType::Chord; }))
					runEdit("track.add", project, {{"type", "chord"}}, context);
				time::TimeBase base = time::TimeBase::Musical;
				for (const auto& [id, track] : project.trackById)
					if (track.type == TrackType::Chord)
						base = track.timeBase;
				const auto inBase = [&project, base](time::Ticks tick)
				{
					return time::rebase({time::TimeBase::Musical, tick}, base, project.tempo, project.sampleRate).value;
				};
				// The chord events keep their positions in the chord track's time base, where chord.add refuses a
				// second event: a bar's start in ticks doesn't always come back from the samples of a linear track
				// (#1048).
				const int64_t start = inBase(at);
				if (pads.moveInsert)
				{
					// Events past the last step position stay where they are, as far as a chord event can be, so that
					// moving them a bar on can't overflow (#1174).
					const int64_t last = inBase(stepEnd(project));
					require(std::none_of(project.chords.events.begin(), project.chords.events.end(),
								[start, last](const ChordEvent& event)
								{ return event.position.value >= start && event.position.value > last; }),
						"a chord event to move is past the longest project's end");
					// An event's position in ticks, and for one on a bar's start exactly that bar's, so that it moves
					// onto the next bar's start in samples too, whatever the tempo there.
					const auto ticksOf = [&project, &inBase](const time::Position& position)
					{
						const time::Ticks ticks = time::toTicks(position, project.tempo, project.sampleRate);
						const int64_t own = project.signatures.toBarsBeats(ticks).bar;
						for (int64_t candidate = own; candidate <= own + 1; ++candidate)
						{
							const time::Ticks barStart = project.signatures.barStart(candidate);
							if (inBase(barStart) == position.value)
								return barStart;
						}
						return ticks;
					};
					Json moved = Json::array();
					for (const ChordEvent& event : project.chords.events)
						if (event.position.value >= start)
							moved.push_back(
								{{"event", event.id}, {"position", inBase(ticksOf(event.position) + next - at)}});
					if (!moved.empty())
						runEdit("chord.set", project, {{"events", moved}}, context);
				}
				const auto there = std::find_if(project.chords.events.begin(), project.chords.events.end(),
					[start](const ChordEvent& event) { return event.position.value == start; });
				if (there != project.chords.events.end())
					runEdit("chord.set", project, {{"events", {{{"event", there->id}, {"chord", chord}}}}}, context);
				else
					runEdit("chord.add", project, {{"position", start}, {"chord", chord}}, context);
				project.chordPads.stepPosition = next;
				return padsChanged(project, context);
			});
		add(engine,
			{"chordPads.toTrack", 1,
				"A chord pad dragged onto a track (reference manual p. 1370): onto the chord track, its chord as a "
				"chord event at position (ticks, default the cursor); onto a MIDI or instrument track, a MIDI part a "
				"bar long there with its voicing.",
				objectSchema(
					{{"pad", integerSchema}, {"track", integerSchema}, {"position", integerSchema}}, {"pad", "track"}),
				{{"type", "object"}}, false},
			[this](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto index = parameters.at("pad").get<int>();
				const ChordPad& pad = padAt(project.chordPads, parameters.at("pad"));
				require(!pad.chord.empty(), "the chord pad has no chord");
				const auto id = parameters.at("track").get<ObjectId>();
				const auto found = project.trackById.find(id);
				require(found != project.trackById.end(), "no track " + std::to_string(id));
				const Track& track = found->second;
				const time::Ticks at = parameters.contains("position")
					? parameters.at("position").get<time::Ticks>()
					: time::toTicks(
						  {time::TimeBase::Linear, context.call("transport.get").at("position").get<int64_t>()},
						  project.tempo, project.sampleRate);
				require(at >= 0, "position must not be before the project start");
				const auto inBase = [&project, &track](time::Ticks tick)
				{
					return time::rebase(
						{time::TimeBase::Musical, tick}, track.timeBase, project.tempo, project.sampleRate)
						.value;
				};
				if (track.type == TrackType::Chord)
					return runEdit("chord.add", project, {{"position", inBase(at)}, {"chord", pad.chord}}, context);
				require(track.type == TrackType::Midi || track.type == TrackType::Instrument,
					"chord pads go onto the chord track or a MIDI or instrument track");
				const std::vector<int> pitches = chordPadVoicings(project.chordPads).at(static_cast<size_t>(index));
				const time::Ticks end = project.signatures.barStart(project.signatures.toBarsBeats(at).bar + 1);
				const time::Ticks length =
					std::max<time::Ticks>(end - at, project.signatures.barStart(1) - project.signatures.barStart(0));
				const Json added = runEdit("midiPart.add", project,
					{{"track", id}, {"position", inBase(at)}, {"length", inBase(at + length) - inBase(at)}}, context);
				const auto part = added.at("part").at("id").get<ObjectId>();
				Json notes = Json::array();
				for (const int pitch : pitches)
					notes.push_back({{"position", 0}, {"length", length}, {"pitch", pitch}, {"velocity", 0.75}});
				runEdit("note.add", project, {{"part", part}, {"notes", notes}}, context);
				return Json{{"part", toJson(project.midiParts.at(part))}};
			});
	}

	void ProjectModel::registerChordPadPlayCommands(Engine& engine, const std::shared_ptr<ChordPadRemote>& remote)
	{
		const Json integerSchema = {{"type", "integer"}};
		const Json booleanSchema = {{"type", "boolean"}};
		const Json stringSchema = {{"type", "string"}};
		const Json padsSchema = {{"type", "array"}, {"items", integerSchema}};
		// While the transport records, a triggered pad's chord becomes a chord event on the record-enabled chord track
		// (reference manual p. 1368), where the cursor is.
		const auto record = [this](CommandContext& context, int pad)
		{
			const ChordPads& pads = m_project.chordPads;
			if (!m_project.chords.recordEnable || pad < 0 || pad >= static_cast<int>(pads.pads.size()) ||
				pads.pads[static_cast<size_t>(pad)].chord.empty() ||
				std::none_of(
					m_project.trackById.begin(), m_project.trackById.end(),
					[](const auto& entry) { return entry.second.type == TrackType::Chord; }))
				return;
			const Json transport = context.call("transport.get");
			if (transport.value("recording", false))
				context.call("chordPads.recordChord", {{"pad", pad}, {"position", transport.at("position")}});
		};
		add(engine,
			{"chordPads.recordChord", 1,
				"Records a chord pad's chord as a chord event on the chord track at position (samples on the "
				"transport), as pads triggered while the transport records do on a record-enabled chord track "
				"(reference manual p. 1368); a chord event there gets the pad's chord.",
				objectSchema({{"pad", integerSchema}, {"position", integerSchema}}, {"pad", "position"}),
				{{"type", "object"}}, false},
			[this](Project& project, CommandContext& context)
			{
				const ChordPad& pad = padAt(project.chordPads, context.parameters().at("pad"));
				require(!pad.chord.empty(), "the chord pad has no chord");
				const auto position = context.parameters().at("position").get<int64_t>();
				require(position >= 0 && position <= time::g_maxPosition, "position must be a transport position");
				const auto track = std::find_if(project.trackById.begin(), project.trackById.end(),
					[](const auto& entry) { return entry.second.type == TrackType::Chord; });
				require(track != project.trackById.end(), "the project has no chord track");
				const int64_t at = time::rebase(
					{time::TimeBase::Linear, position}, track->second.timeBase, project.tempo, project.sampleRate)
									   .value;
				const std::string chord = pad.chord;
				const auto there = std::find_if(project.chords.events.begin(), project.chords.events.end(),
					[at](const ChordEvent& event) { return event.position.value == at; });
				if (there != project.chords.events.end())
					return runEdit(
						"chord.set", project, {{"events", {{{"event", there->id}, {"chord", chord}}}}}, context);
				return runEdit("chord.add", project, {{"position", at}, {"chord", chord}}, context);
			});

		// The chords that sound, by what triggered them: the pads by their index, an audition after them.
		// By player (#1089).
		auto voices = std::make_shared<std::array<midi::PadVoices, ChordPadKeys::g_maxPlayers>>();
		addControl(engine,
			{"chordPads.trigger", 1,
				"Triggers a chord pad, or auditions a chord (an assistant's suggestion), as a click does (reference "
				"manual p. 1366): on (the default) plays its voicing, off ends it; with latch (chordPads.set) an off "
				"ends nothing and an on ends the pad's chord if it sounds. A chord played over another treats the "
				"other's notes as overlaps says (chordPads.set). The notes play as the chord pads' (midi.keyboard "
				"chordPads), the highest voice on MIDI channel 1, the next on channel 2 and so on: MIDI and instrument "
				"tracks whose MIDI input is the chord pads, and with outputMode those set to all MIDI inputs, play "
				"them while they monitor or are record-enabled, and record them. velocity: 1 to 127, default the pads' "
				"velocity. Returns the pitches the pad plays now, or that ended, and on, whether it sounds now. Emits "
				"chordPads.triggered with the pad (-1 for a chord), the chord, on and the pitches, also for the pads "
				"that the overlap ended.",
				needsOne(objectSchema({{"pad", integerSchema}, {"chord", stringSchema}, {"on", booleanSchema},
					{"velocity", integerSchema}})),
				objectSchema({{"pitches", padsSchema}, {"on", booleanSchema}}, {"pitches", "on"}), false},
			[this, voices, record, remote](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const ChordPads& pads = m_project.chordPads;
				require(parameters.contains("pad") != parameters.contains("chord"), "give a pad or a chord");
				bool on = parameters.value("on", true);
				const int velocity = parameters.value("velocity", pads.velocity);
				require(velocity >= 1 && velocity <= 127, "velocity must be 1 to 127");
				int index = -1;
				std::string chord;
				size_t trigger = g_maxPads; // an audition's
				std::optional<midi::ChordSymbol> audition;
				if (parameters.contains("pad"))
				{
					index = parameters.at("pad").get<int>();
					require(index >= 0 && index < static_cast<int>(pads.pads.size()),
						"no chord pad " + std::to_string(index));
					chord = pads.pads[static_cast<size_t>(index)].chord;
					trigger = static_cast<size_t>(index);
				}
				else
				{
					audition = chordFrom(parameters.at("chord").get<std::string>());
					chord = midi::chordName(*audition);
				}
				const auto holds = [&voices](size_t pad)
				{
					return std::any_of(voices->begin(), voices->end(),
						[pad](const midi::PadVoices& player) { return player.holds(pad); });
				};
				if (pads.latch && index >= 0)
				{
					if (!on)
						return Json{{"pitches", Json::array()}, {"on", holds(trigger)}};
					on = !holds(trigger); // the next trigger of a latched pad ends its chord
				}
				std::array<bool, g_maxPads> held{};
				for (size_t pad = 0; pad < held.size(); ++pad)
					held.at(pad) = holds(pad);
				// Each player that plays voices the chord its way, into the tracks it plays (p. 1377); the selected
				// player's pitches are the result. An off ends what the on played, whatever changed since.
				std::vector<int> pitches;
				std::vector<int> ended;
				std::vector<int> players = playingPlayers(pads);
				if (!on)
					for (int player = 0; player < static_cast<int>(voices->size()); ++player)
						if (std::find(players.begin(), players.end(), player) == players.end())
							players.push_back(player);
				for (const int player : players)
				{
					if (player >= static_cast<int>(voices->size()))
						continue;
					midi::PadVoices& playing = voices->at(static_cast<size_t>(player));
					std::vector<int> voicing;
					if (on && audition)
						voicing = playerVoicing(pads, *audition, false, {}, player);
					else if (on)
						voicing = chordPadVoicings(pads, player).at(trigger);
					Json messages = Json::array();
					const auto emit = [&messages, &ended, player, &pads](
										  bool start, uint8_t pitch, uint8_t level, uint8_t channel)
					{
						messages.push_back({{"bytes", {(start ? 0x90 : 0x80) | channel, pitch, level}}});
						if (!start && player == pads.player)
							ended.push_back(pitch);
					};
					if (on && !voicing.empty())
					{
						std::vector<uint8_t> notes;
						notes.reserve(voicing.size());
						for (const int pitch : voicing)
							notes.push_back(static_cast<uint8_t>(std::clamp(pitch, 0, 127)));
						playing.on(trigger, notes.data(), notes.size(), static_cast<uint8_t>(velocity),
							overlapOf(pads.overlaps), emit);
					}
					else
					{
						playing.off(trigger, emit);
					}
					if (player == pads.player)
						pitches = voicing;
					if (!messages.empty())
						context.call(
							"midi.keyboard", {{"messages", messages}, {"chordPads", true}, {"player", player}});
				}
				if (!on || pitches.empty())
				{
					std::sort(ended.begin(), ended.end());
					pitches = ended;
					on = false;
				}
				for (size_t pad = 0; pad < held.size(); ++pad)
					if (held.at(pad) && !holds(pad) && static_cast<int>(pad) != index)
						context.emit("chordPads.triggered",
							{{"pad", pad}, {"chord", pad < pads.pads.size() ? pads.pads[pad].chord : std::string()},
								{"on", false}, {"pitches", Json::array()}});
				context.emit(
					"chordPads.triggered", {{"pad", index}, {"chord", chord}, {"on", on}, {"pitches", pitches}});
				if (on && index >= 0)
				{
					remote->last = index;
					record(context, index);
				}
				return Json{{"pitches", pitches}, {"on", on}};
			});
		addControl(engine,
			{"chordPads.listen", 1,
				"Listens to the next notes from the MIDI inputs, which play as they are meanwhile: assign (Assign from "
				"MIDI Input, reference manual p. 1360), a pad that gets the chord of the notes played once they are "
				"all released; learn (MIDI Learn, p. 1388): range, the next two keys make the pads' remote range, or a "
				"chord modifier's name (chordPads.set modifierKeys), the next key becomes its key; sectionKeys, "
				"subsectionKeys or playerKeys (p. 1389), the next keys become those keys one after another, until each "
				"has one; modifyAllVoicings, modifyAllTensions or transposeAllPads (p. 1387), the next aftertouch, "
				"pitch bend or controller becomes what moves all pads' voicings, tensions or transposition "
				"(chordPads.set controlSources and controlNumbers); chordEvent (Activate MIDI Input of the chord "
				"editor, p. 1322), a chord event of the chord track that gets each chord recognized in the notes "
				"played, once they are all released, until it listens for something else. Without any it stops "
				"listening. Emits chordPads.listening with listening ({assign: pad}, {learn: target}, {chordEvent: "
				"event} or null), also once it is done; chordPads.get has it too.",
				objectSchema({{"assign", integerSchema}, {"chordEvent", integerSchema},
					{"learn",
						{{"type", "string"},
							{"enum",
								{"range", "previousVoicing", "nextVoicing", "fewerTensions", "moreTensions",
									"transposeDown", "transposeUp", "sectionKeys", "subsectionKeys", "playerKeys",
									"modifyAllVoicings", "modifyAllTensions", "transposeAllPads"}}}}}),
				objectSchema({{"listening", {{"type", {"object", "null"}}}}}, {"listening"}), false},
			[this, remote](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				require(parameters.size() <= 1, "give only one of assign, learn and chordEvent");
				ChordPadRemote& state = *remote;
				if (parameters.contains("assign"))
				{
					const int pad = parameters.at("assign").get<int>();
					require(pad >= 0 && pad < static_cast<int>(m_project.chordPads.pads.size()),
						"no chord pad " + std::to_string(pad));
					require(!m_project.chordPads.pads[static_cast<size_t>(pad)].locked,
						"chord pad " + std::to_string(pad) + " is locked");
				}
				require(!parameters.contains("chordEvent") ||
						hasChordEvent(m_project, parameters.at("chordEvent").get<ObjectId>()),
					"no such chord event");
				state.listen.clear();
				if (parameters.contains("assign"))
					state.listen = "assign";
				else if (parameters.contains("learn"))
					state.listen = "learn";
				else if (parameters.contains("chordEvent"))
					state.listen = "chordEvent";
				state.pad = parameters.value("assign", -1);
				state.chordEvent = parameters.value("chordEvent", ObjectId{0});
				state.target = parameters.value("learn", std::string());
				state.down.clear();
				state.pitches.clear();
				context.call("midi.padListen", {{"on", !state.listen.empty()}});
				const Json result = {{"listening", state.listening()}};
				context.emit("chordPads.listening", result);
				return result;
			});
		addControl(engine,
			{"chordPads.remoteInput", 1,
				"What the chord pads' remote keys did, as the audio engine reports it from the MIDI inputs (#1089): "
				"each of events has a kind and a key (a MIDI note) and velocity (0 for a note-off): triggered (the key "
				"triggered its pad, which chordPads.triggered announces with remote true, and while the transport "
				"records a record-enabled chord track records its chord), released (the key ended the chord of the pad "
				"it triggered, also after the remote's input or range changed, or the pad it lit with no notes to "
				"play), both with pad, the pad the key lit as the audio thread played it, whatever the range is now "
				"(without it, the key's pad in the remote range), "
				"modifier (a chord modifier's key, chordPads.set modifierKeys: it changes the pads whose keys are "
				"down, else the one triggered last), note (a note while chordPads.listen listens), player (a key of "
				"Select/Mute Player), control (what moves all pads: key 0 voicings, 1 tensions, 2 transposition, "
				"velocity its value from 0 to 127) and controlInput (a control while chordPads.listen listens: key 1 "
				"aftertouch, 2 pitch bend, 3 a controller, whose number is velocity).",
				objectSchema({{"events",
								 {{"type", "array"},
									 {"items",
										 objectSchema({{"kind",
														   {{"type", "string"},
															   {"enum",
																   {"triggered", "released", "modifier", "note",
																	   "player", "control", "controlInput"}}}},
														  {"key", integerSchema}, {"velocity", integerSchema},
														  {"pad", integerSchema}},
											 {"kind", "key"})}}}},
					{"events"}),
				objectSchema({}), false},
			[this, remote, record](CommandContext& context)
			{
				ChordPadRemote& state = *remote;
				for (const Json& event : context.parameters().at("events"))
				{
					const ChordPads& pads = m_project.chordPads;
					const auto kind = event.at("kind").get<std::string>();
					const int key = event.at("key").get<int>();
					const int velocity = event.value("velocity", 0);
					const auto down = state.held.find(key);
					const bool on = kind == "triggered";
					const bool known = !on && down != state.held.end(); // a key that went up ends the pad it triggered
					// The pad the audio thread lit, whatever the range is by now (#1740).
					const bool reported = event.contains("pad");
					int pad = known ? down->second : key - pads.remoteStart;
					if (reported)
						pad = event.at("pad").get<int>();
					const bool isPad = pad >= 0 && pad < static_cast<int>(pads.pads.size()) &&
						(known || reported || key <= pads.remoteEnd);
					// A key that went up is up, also when its pad is gone meanwhile (#1740).
					if (kind == "released" && known)
						state.held.erase(down);
					if ((kind == "triggered" || kind == "released") && isPad)
					{
						if (on)
						{
							state.held[key] = pad;
							state.last = pad;
						}
						const auto index = static_cast<size_t>(pad);
						context.emit("chordPads.triggered",
							{{"pad", pad}, {"chord", pads.pads[index].chord}, {"on", on},
								{"pitches", on ? Json(chordPadVoicings(pads).at(index)) : Json::array()},
								{"remote", true}});
						if (on)
							record(context, pad);
					}
					else if (kind == "modifier" && velocity == 0)
					{
						// The key goes up: the pad it played ends.
						if (state.auditioned >= 0)
							context.call("chordPads.trigger", {{"pad", state.auditioned}, {"on", false}});
						state.auditioned = -1;
					}
					else if (kind == "modifier")
					{
						size_t which = 0;
						while (which < pads.modifierKeys.size() && pads.modifierKeys.at(which) != key)
							++which;
						std::set<int> heldPads;
						for (const auto& each : state.held)
							if (each.second < static_cast<int>(pads.pads.size()))
								heldPads.insert(each.second);
						std::vector<int> targets(heldPads.begin(), heldPads.end());
						if (targets.empty() && state.last >= 0 && state.last < static_cast<int>(pads.pads.size()))
							targets.push_back(state.last);
						if (which == pads.modifierKeys.size() || targets.empty())
							continue;
						const int step = which % 2 == 0 ? -1 : 1;
						static constexpr std::array<const char*, 3> changes = {"voicing", "tensions", "transpose"};
						const char* change = changes.at(which / 2);
						context.call("chordPads.modify", {{"pads", targets}, {change, step}});
						// With no pad's key down, the key plays the pad it changed while it is down (p. 1387).
						if (state.held.empty() && state.auditioned < 0)
						{
							state.auditioned = targets.front();
							context.call("chordPads.trigger",
								{{"pad", state.auditioned}, {"velocity", std::clamp(velocity, 1, 127)}});
						}
					}
					else if (kind == "control" && key >= 0 && key < 3)
					{
						moveAllPads(
							state, m_project, m_history, m_clock->now(), static_cast<size_t>(key), velocity, context);
					}
					else if (kind == "player")
					{
						size_t which = 0;
						while (which < pads.playerKeys.size() && pads.playerKeys.at(which) != key)
							++which;
						if (which == pads.playerKeys.size())
							continue;
						const auto count = static_cast<int>(pads.players.size());
						if (which == 2)
							context.call("chordPads.setPlayer",
								{{"muted", !pads.players.at(static_cast<size_t>(pads.player)).muted}});
						else
							context.call(
								"chordPads.set", {{"player", (pads.player + (which == 1 ? 1 : count - 1)) % count}});
					}
					else if (kind == "note" && !state.listen.empty())
					{
						bool fresh = false; // a key new to the ones pressed while listening
						if (velocity > 0)
						{
							state.down.insert(key);
							fresh = std::find(state.pitches.begin(), state.pitches.end(), key) == state.pitches.end();
							if (fresh)
								state.pitches.push_back(key);
						}
						else
						{
							state.down.erase(key);
						}
						bool done = false;
						if (state.listen == "assign" && state.down.empty() && !state.pitches.empty())
						{
							context.call("chordPads.assign",
								{{"assignments", {{{"pad", state.pad}, {"pitches", state.pitches}}}}});
							done = true;
						}
						else if (state.listen == "chordEvent" && state.down.empty() && !state.pitches.empty())
						{
							const std::optional<midi::ChordSymbol> chord =
								midi::recognizeChordSymbol(std::exchange(state.pitches, {}), true, true);
							done = !hasChordEvent(m_project, state.chordEvent); // it was removed
							if (chord.has_value() && !done)
								context.call("chord.set",
									{{"events", {{{"event", state.chordEvent}, {"chord", midi::chordName(*chord)}}}}});
						}
						else if (state.listen == "learn" && state.target == "range" && state.pitches.size() == 2)
						{
							const auto [low, high] = std::minmax(state.pitches.front(), state.pitches.back());
							context.call("chordPads.set", {{"remoteStart", low}, {"remoteEnd", high}});
							done = true;
						}
						else if (state.listen == "learn" && learnsKeys(state.target))
						{
							// The Player Remote Control tab's keys, one after another (p. 1389); a key pressed again
							// changes nothing.
							if (fresh)
							{
								Json keys = chordPadsJson(m_project).at(state.target);
								const size_t index = state.pitches.size() - 1;
								if (index < keys.size() && keys.at(index) != key)
								{
									keys.at(index) = key;
									context.call("chordPads.set", {{state.target, keys}});
								}
								done = state.pitches.size() >= keys.size();
							}
						}
						else if (state.listen == "learn" && state.target != "range" && controlOf(state.target) < 0 &&
							velocity > 0)
						{
							context.call("chordPads.set", {{"modifierKeys", {{state.target, key}}}});
							done = true;
						}
						if (done)
							context.call("chordPads.listen");
					}
					else if (kind == "controlInput" && state.listen == "learn" && controlOf(state.target) >= 0)
					{
						// MIDI Learn of what moves all pads (p. 1387): aftertouch, pitch bend or a controller.
						static constexpr std::array<const char*, 4> sources = {
							"none", "aftertouch", "pitchBend", "controller"};
						const auto which = static_cast<size_t>(controlOf(state.target));
						Json controlSources = arrayJson(pads.controlSources);
						Json controlNumbers = arrayJson(pads.controlNumbers);
						controlSources.at(which) = sources.at(static_cast<size_t>(std::clamp(key, 0, 3)));
						if (key == 3)
							controlNumbers.at(which) = std::clamp(velocity, 0, 127);
						context.call(
							"chordPads.set", {{"controlSources", controlSources}, {"controlNumbers", controlNumbers}});
						context.call("chordPads.listen");
					}
				}
				return Json::object();
			});
	}
}
