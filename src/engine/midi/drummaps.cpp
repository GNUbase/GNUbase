// SPDX-License-Identifier: GPL-3.0-or-later
// Drum maps (#129, reference manual pp. 1235-1240): the GM Map, the drumMap.* commands and drum map files. Like
// every command that changes the project, each is one undo step and changes nothing if it fails
// (ProjectModel::addEdit). Playback (rendersnapshot.cpp) and input (editors.cpp, recording.cpp) go through the maps.
#include "engine/midi/drummaps.h"

#include "engine/audio/audioengine.h"
#include "engine/document/drumtrack.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/midi/drumscore.h"

#include <pugixml.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::midi
{
	namespace
	{
		constexpr int g_firstGmSound = 35;
		// General MIDI's percussion sounds, from pitch 35 (B0) to 81 (A4).
		constexpr std::array<const char*, 47> g_gmSounds = {"Acoustic Bass Drum", "Bass Drum 1", "Side Stick",
			"Acoustic Snare", "Hand Clap", "Electric Snare", "Low Floor Tom", "Closed Hi-Hat", "High Floor Tom",
			"Pedal Hi-Hat", "Low Tom", "Open Hi-Hat", "Low-Mid Tom", "Hi-Mid Tom", "Crash Cymbal 1", "High Tom",
			"Ride Cymbal 1", "Chinese Cymbal", "Ride Bell", "Tambourine", "Splash Cymbal", "Cowbell", "Crash Cymbal 2",
			"Vibraslap", "Ride Cymbal 2", "Hi Bongo", "Low Bongo", "Mute Hi Conga", "Open Hi Conga", "Low Conga",
			"High Timbale", "Low Timbale", "High Agogo", "Low Agogo", "Cabasa", "Maracas", "Short Whistle",
			"Long Whistle", "Short Guiro", "Long Guiro", "Claves", "Hi Wood Block", "Low Wood Block", "Mute Cuica",
			"Open Cuica", "Mute Triangle", "Open Triangle"};
		constexpr int g_gmChannel = 9; // MIDI channel 10

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// Every I-note and O-note its own pitch, in pitch order from the top.
		DrumMap identityMap()
		{
			DrumMap map;
			for (int pitch = 0; pitch < g_drumSounds; ++pitch)
			{
				const auto index = static_cast<size_t>(pitch);
				map.sounds.at(index).iNote = static_cast<uint8_t>(pitch);
				map.sounds.at(index).oNote = static_cast<uint8_t>(pitch);
				map.sounds.at(index).score.displayNote = static_cast<uint8_t>(pitch);
				map.order.at(index) = static_cast<uint8_t>(pitch);
			}
			return map;
		}

		DrumMap& findMap(Project& project, const Json& parameters)
		{
			const auto id = parameters.at("map").get<ObjectId>();
			const auto found = project.drumMaps.find(id);
			require(found != project.drumMaps.end(), "no drum map " + std::to_string(id));
			return found->second;
		}

		// Applies drumMap.set's or drumMap.add's name, sounds and order to a map.
		void change(DrumMap& map, const Json& parameters)
		{
			try
			{
				map = drumMapFromJson(parameters, map);
			}
			catch (const std::invalid_argument& error)
			{
				throw CommandError(error.what());
			}
		}

		Json announce(const DrumMap& map, const char* event, CommandContext& context)
		{
			Json result = {{"map", toJson(map)}};
			context.emit(event, result);
			return result;
		}

		Json addMap(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			DrumMap map = emptyDrumMap();
			if (parameters.contains("copy"))
			{
				map = findMap(project, Json{{"map", parameters.at("copy")}});
				map.name += " Copy";
			}
			Json changes = parameters;
			changes.erase("copy");
			changes.erase("id");
			changes.erase("track");
			change(map, changes);
			Track* track = nullptr;
			if (parameters.contains("track"))
			{
				const auto id = parameters.at("track").get<ObjectId>();
				const auto found = project.trackById.find(id);
				require(found != project.trackById.end(), "no track " + std::to_string(id));
				track = &found->second;
				require(track->type == TrackType::Midi || track->type == TrackType::Instrument,
					"only MIDI and instrument tracks have a drum map");
			}
			map.id = project.newId();
			project.drumMaps[map.id] = map;
			Json result = announce(map, "drumMap.added", context);
			if (track != nullptr)
			{
				track->drumMap = map.id;
				context.emit("track.changed", {{"track", toJson(*track)}});
			}
			return result;
		}

		// Create Drum Map from Instrument (p. 1238): a map named after the instrument's track, with the sounds it plays
		// (instrumentSounds), named as it names them, on their own notes at the top of the list, with the score
		// settings of their names, or of General MIDI's sound on the note for a name that says none.
		Json mapFromInstrument(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const auto id = parameters.at("track").get<ObjectId>();
			const auto found = project.trackById.find(id);
			require(found != project.trackById.end(), "no track " + std::to_string(id));
			Track& track = found->second;
			require(track.type == TrackType::Midi || track.type == TrackType::Instrument,
				"only MIDI and instrument tracks have a drum map");
			const std::optional<InstrumentSounds> instrument = instrumentSounds(project, id);
			if (!instrument)
				throw CommandError("track " + std::to_string(id) + " plays no instrument that tells its sounds");
			require(!instrument->names.empty(), "the instrument of track " + std::to_string(id) + " has no sounds");
			const DrumMap gm = gmDrumMap();
			DrumMap map = emptyDrumMap();
			map.name = project.trackById.at(instrument->track).name;
			size_t row = 0;
			for (const auto& [pitch, name] : instrument->names)
			{
				if (!name.empty()) // else it keeps its Empty Map name
					map.sounds.at(static_cast<size_t>(pitch)).name = name;
				setDrumScore(map, pitch);
				if (DrumScore& score = map.sounds.at(static_cast<size_t>(pitch)).score; score.instrumentType == "none")
					score = gm.sounds.at(static_cast<size_t>(pitch)).score;
				map.order.at(row++) = static_cast<uint8_t>(pitch);
			}
			for (int pitch = 0; pitch < g_drumSounds; ++pitch)
				if (instrument->names.count(pitch) == 0)
					map.order.at(row++) = static_cast<uint8_t>(pitch);
			map.id = project.newId();
			project.drumMaps[map.id] = map;
			Json result = announce(map, "drumMap.added", context);
			if (parameters.value("use", false))
			{
				track.drumMap = map.id;
				context.emit("track.changed", {{"track", toJson(track)}});
			}
			return result;
		}

		Json setMap(Project& project, CommandContext& context)
		{
			Json changes = context.parameters();
			DrumMap& map = findMap(project, changes);
			changes.erase("map");
			change(map, changes);
			return announce(map, "drumMap.changed", context);
		}

		Json removeMap(Project& project, CommandContext& context)
		{
			const ObjectId id = findMap(project, context.parameters()).id;
			project.drumMaps.erase(id);
			for (auto& [trackId, track] : project.trackById)
				if (track.drumMap == id)
				{
					track.drumMap = 0;
					context.emit("track.changed", {{"track", toJson(track)}});
				}
			context.emit("drumMap.removed", {{"map", id}});
			return Json::object();
		}

		Json exportMap(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const DrumMap& map = findMap(project, parameters);
			const std::string path = parameters.at("path").get<std::string>();
			std::ofstream out(std::filesystem::u8path(path), std::ios::binary | std::ios::trunc);
			out << writeDrumMapFile(map);
			out.close();
			require(static_cast<bool>(out), "can't write " + path);
			return Json::object();
		}

		Json importMap(Project& project, CommandContext& context)
		{
			const std::string path = context.parameters().at("path").get<std::string>();
			std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
			require(static_cast<bool>(in), "can't open " + path);
			const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
			DrumMap map;
			try
			{
				map = readDrumMapFile(text);
			}
			catch (const std::runtime_error& error)
			{
				throw CommandError(path + ": " + error.what());
			}
			map.id = project.newId();
			project.drumMaps[map.id] = map;
			return announce(map, "drumMap.added", context);
		}

		pugi::xml_node named(const pugi::xml_node& parent, const char* element, const char* name)
		{
			for (const pugi::xml_node child : parent.children(element))
				if (std::string(child.attribute("name").as_string()) == name)
					return child;
			return {};
		}

		void addValue(pugi::xml_node parent, const char* element, const char* name, const std::string& value)
		{
			pugi::xml_node node = parent.append_child(element);
			node.append_attribute("name") = name;
			node.append_attribute("value") = value.c_str();
		}

		pugi::xml_node addList(pugi::xml_node parent, const char* name, const char* type)
		{
			pugi::xml_node list = parent.append_child("list");
			list.append_attribute("name") = name;
			list.append_attribute("type") = type;
			return list;
		}
	}

	DrumMap gmDrumMap()
	{
		DrumMap map = identityMap();
		map.name = "GM Map";
		for (size_t i = 0; i < g_gmSounds.size(); ++i)
		{
			map.sounds.at(static_cast<size_t>(g_firstGmSound) + i).name = g_gmSounds.at(i);
			setDrumScore(map, g_firstGmSound + static_cast<int>(i));
		}
		for (DrumSound& sound : map.sounds)
			sound.channel = g_gmChannel;
		return map;
	}

	DrumMap emptyDrumMap()
	{
		DrumMap map = identityMap();
		map.name = "Empty Map";
		for (size_t pitch = 0; pitch < map.sounds.size(); ++pitch)
			map.sounds.at(pitch).name = "Sound " + std::to_string(pitch + 1);
		return map;
	}

	const DrumMap* drumMapOf(const Project& project, ObjectId track)
	{
		const auto found = project.trackById.find(track);
		if (found == project.trackById.end() || found->second.drumMap == 0)
			return nullptr;
		const auto map = project.drumMaps.find(found->second.drumMap);
		return map != project.drumMaps.end() ? &map->second : nullptr;
	}

	uint8_t inputPitch(const Project& project, ObjectId track, uint8_t played)
	{
		if (const DrumMap* map = drumMapOf(project, track))
			for (size_t pitch = 0; pitch < map->sounds.size(); ++pitch)
				if (map->sounds.at(pitch).iNote == played)
					return static_cast<uint8_t>(pitch);
		return played;
	}

	std::array<uint8_t, g_drumSounds> inputPitches(const DrumMap& map)
	{
		std::array<uint8_t, g_drumSounds> pitches{};
		for (size_t played = 0; played < pitches.size(); ++played)
			pitches.at(played) = static_cast<uint8_t>(played);
		// From the top, so that the first sound by pitch with an I-note has it.
		for (size_t pitch = map.sounds.size(); pitch-- > 0;)
			pitches.at(map.sounds.at(pitch).iNote % pitches.size()) = static_cast<uint8_t>(pitch);
		return pitches;
	}

	// <DrumMap> with the name, the snap values the sounds use (Quantize: Grid, the note value's denominator, and
	// Type 0 straight, 1 triplet, 2 dotted), the sounds by pitch (Map; the score settings by their names), the drum
	// sound list's order and the outputs the sounds' PortIndex names, the first being the track's (Default).
	std::string writeDrumMapFile(const DrumMap& map)
	{
		pugi::xml_document document;
		const pugi::xml_node root = document.append_child("DrumMap");
		addValue(root, "string", "Name", map.name);
		std::vector<NoteValue> snaps;
		std::vector<std::string> outputs = {""};
		for (const DrumSound& sound : map.sounds)
		{
			if (std::find(snaps.begin(), snaps.end(), sound.snap) == snaps.end())
				snaps.push_back(sound.snap);
			if (std::find(outputs.begin(), outputs.end(), sound.output) == outputs.end())
				outputs.push_back(sound.output);
		}
		pugi::xml_node quantize = addList(root, "Quantize", "list");
		for (const NoteValue& snap : snaps)
		{
			const pugi::xml_node item = quantize.append_child("item");
			addValue(item, "int", "Grid", std::to_string(snap.denominator));
			addValue(item, "int", "Type", std::to_string(static_cast<int>(snap.kind)));
		}
		pugi::xml_node sounds = addList(root, "Map", "list");
		for (const DrumSound& sound : map.sounds)
		{
			const pugi::xml_node item = sounds.append_child("item");
			addValue(item, "int", "INote", std::to_string(sound.iNote));
			addValue(item, "int", "ONote", std::to_string(sound.oNote));
			addValue(item, "int", "Channel", std::to_string(sound.channel));
			addValue(item, "int", "Mute", sound.mute ? "1" : "0");
			addValue(item, "string", "Name", sound.name);
			addValue(item, "int", "QuantizeIndex",
				std::to_string(std::find(snaps.begin(), snaps.end(), sound.snap) - snaps.begin()));
			addValue(item, "int", "PortIndex",
				std::to_string(std::find(outputs.begin(), outputs.end(), sound.output) - outputs.begin()));
			addValue(item, "int", "DisplayNote", std::to_string(sound.score.displayNote));
			addValue(item, "string", "Notehead", sound.score.notehead);
			addValue(item, "string", "Voice", sound.score.voice);
			addValue(item, "string", "InstrumentType", sound.score.instrumentType);
			addValue(item, "string", "Technique", sound.score.technique);
		}
		pugi::xml_node order = addList(root, "Order", "int");
		for (const uint8_t pitch : map.order)
			order.append_child("item").append_attribute("value") = static_cast<int>(pitch);
		pugi::xml_node devices = addList(root, "OutputDevices", "list");
		for (const std::string& output : outputs)
			addValue(devices.append_child("item"), "string", "DeviceName", output.empty() ? "Default Device" : output);
		std::ostringstream text;
		document.save(text, "   ", pugi::format_default, pugi::encoding_utf8);
		return text.str();
	}

	DrumMap readDrumMapFile(const std::string& text)
	{
		pugi::xml_document document;
		const pugi::xml_node root = document.load_string(text.c_str()) ? document.child("DrumMap") : pugi::xml_node();
		if (!root)
			throw std::runtime_error("the file isn't a drum map");
		DrumMap map = emptyDrumMap();
		map.name = named(root, "string", "Name").attribute("value").as_string(map.name.c_str());
		std::vector<NoteValue> snaps;
		for (const pugi::xml_node item : named(root, "list", "Quantize").children("item"))
		{
			NoteValue snap;
			snap.denominator = named(item, "int", "Grid").attribute("value").as_int(16);
			const int kind = named(item, "int", "Type").attribute("value").as_int(0);
			if (kind == 1)
				snap.kind = NoteValueKind::Triplet;
			else if (kind == 2)
				snap.kind = NoteValueKind::Dotted;
			snaps.push_back(noteValueFromString(toString(snap)).value_or(NoteValue{}));
		}
		std::vector<std::string> outputs;
		for (const pugi::xml_node item : named(root, "list", "OutputDevices").children("item"))
			outputs.emplace_back(named(item, "string", "DeviceName").attribute("value").as_string());
		size_t pitch = 0;
		for (const pugi::xml_node item : named(root, "list", "Map").children("item"))
		{
			if (pitch >= map.sounds.size())
				break;
			DrumSound& sound = map.sounds.at(pitch);
			const auto note = [&item](const char* name, uint8_t fallback)
			{
				const int value = named(item, "int", name).attribute("value").as_int(fallback);
				return static_cast<uint8_t>(value >= 0 && value <= 127 ? value : fallback);
			};
			sound.iNote = note("INote", sound.iNote);
			sound.oNote = note("ONote", sound.oNote);
			const int channel = named(item, "int", "Channel").attribute("value").as_int(-1);
			sound.channel = channel >= 0 && channel <= 15 ? channel : -1;
			sound.mute = named(item, "int", "Mute").attribute("value").as_int(0) != 0;
			sound.name = named(item, "string", "Name").attribute("value").as_string(sound.name.c_str());
			const auto snap = static_cast<size_t>(named(item, "int", "QuantizeIndex").attribute("value").as_int(0));
			if (snap < snaps.size())
				sound.snap = snaps[snap];
			const auto port = static_cast<size_t>(named(item, "int", "PortIndex").attribute("value").as_int(0));
			sound.output = port > 0 && port < outputs.size() ? outputs[port] : "";
			// A file from before the score settings has the settings its sounds' names say, as an older project does.
			setDrumScore(map, static_cast<int>(pitch++));
			sound.score.displayNote = note("DisplayNote", sound.score.displayNote);
			const auto choose = [&item](const char* name, const auto& names, std::string& value)
			{
				const std::string chosen = named(item, "string", name).attribute("value").as_string();
				if (std::find(names.begin(), names.end(), chosen) != names.end())
					value = chosen;
			};
			choose("Notehead", g_drumNoteheads, sound.score.notehead);
			choose("Voice", g_drumVoices, sound.score.voice);
			choose("InstrumentType", g_drumInstrumentTypes, sound.score.instrumentType);
			choose("Technique", g_drumTechniques, sound.score.technique);
		}
		// An order that isn't each pitch once leaves the pitch order.
		std::vector<int> order;
		std::array<bool, g_drumSounds> seen{};
		for (const pugi::xml_node item : named(root, "list", "Order").children("item"))
		{
			const int value = item.attribute("value").as_int(-1);
			if (value < 0 || value >= g_drumSounds || seen.at(static_cast<size_t>(value)))
				break;
			seen.at(static_cast<size_t>(value)) = true;
			order.push_back(value);
		}
		if (order.size() == map.order.size())
			for (size_t row = 0; row < order.size(); ++row)
				map.order.at(row) = static_cast<uint8_t>(order[row]);
		return map;
	}

	void registerDrumMapCommands(ProjectModel& model, Engine& engine)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json stringSchema = {{"type", "string"}};
		const auto choice = [](const auto& names) { return Json{{"type", "string"}, {"enum", names}}; };
		const Json soundSchema = {{"type", "object"}, {"additionalProperties", false}, {"required", {"pitch"}},
			{"properties",
				{{"pitch", idSchema}, {"name", stringSchema}, {"snap", stringSchema}, {"mute", {{"type", "boolean"}}},
					{"iNote", idSchema}, {"oNote", idSchema}, {"channel", {{"type", {"integer", "null"}}}},
					{"output", stringSchema}, {"displayNote", idSchema}, {"notehead", choice(g_drumNoteheads)},
					{"voice", choice(g_drumVoices)}, {"instrumentType", choice(g_drumInstrumentTypes)},
					{"technique", choice(g_drumTechniques)}}}};
		const Json settings = {{"name", stringSchema}, {"sounds", {{"type", "array"}, {"items", soundSchema}}},
			{"order", {{"type", "array"}, {"items", idSchema}}}};
		const Json mapResult = {
			{"type", "object"}, {"properties", {{"map", {{"type", "object"}}}}}, {"required", {"map"}}};
		const std::string mapText =
			"A drum map (reference manual pp. 1235-1240) has a name, a sound for each of the 128 pitches and the drum "
			"sound list's order, from the top: each pitch once. sounds changes those named by pitch, each with what "
			"it has: name; snap, the note value (such as 1/16, 1/8T or 1/4.) that the drum editor snaps to and that "
			"is the length of the sound's new notes with lengthQuantize drumMap; mute, it doesn't play; iNote, the "
			"note played in (editor.input, recording) that becomes the pitch; oNote, the note that plays; channel, "
			"0-15, the MIDI channel it plays on, or null (or -1) for Any, the note's own; output, what the sound plays "
			"on instead of the track's output, or empty for the track's (Default): a MIDI output port by its key as "
			"channel.set midiPort takes it (backend/out/id), or an instrument track's channel as its decimal id, as "
			"channel.set output takes it. The score settings say how the Scores part data mode shows the sound's notes "
			"(p. 1237): displayNote, the pitch whose place on a treble staff they have; notehead, the notehead set; "
			"voice, whose stems and beams the notes share: up1 and up2 stem up, down1 and down2 stem down; "
			"instrumentType, the percussion instrument, or none, which leaves the notes out; technique, the playing "
			"technique. The map is {id, name, sounds: [{pitch, name, snap, mute, iNote, oNote, channel, output, "
			"displayNote, notehead, voice, instrumentType, technique}], order}, as project.get lists the project's "
			"drumMaps; "
			"tracks use one with track.set drumMap. drumMap.audition plays one of its sounds on its output, or on a "
			"given port when it is Default.";
		const auto object = [](Json properties, std::vector<std::string> required)
		{
			return Json{{"type", "object"}, {"properties", std::move(properties)}, {"required", std::move(required)},
				{"additionalProperties", false}};
		};

		Json addProperties = settings;
		addProperties["copy"] = idSchema;
		addProperties["track"] = idSchema;
		model.addEdit(engine,
			{"drumMap.add", 1,
				"Adds a drum map to the project: New Map, Empty Map with the sounds Sound 1 to Sound 128 on their own "
				"pitch and the track's channel, or New Copy of the map copy (named after it, with Copy) (p. 1236), "
				"then changed by what is given. track, a MIDI or instrument track, then uses the map, in the same "
				"undo step (track.set drumMap). " +
					mapText + " Emits drumMap.added, track.changed for track, and returns the map.",
				object(addProperties, {}), mapResult, false},
			"Add drum map", addMap);
		model.addEdit(engine,
			{"drumMap.fromInstrument", 1,
				"Create Drum Map from Instrument (reference manual p. 1238): adds a drum map for the sounds of the "
				"instrument that track plays, its own or the one a MIDI track plays to: a sound for each pad of the "
				"built-in drum machine that plays something, or for each key a plugin instrument names, named as "
				"there and on its own note, with the score settings of its name or else of General MIDI's sound "
				"on the note, at the top of the drum sound list, then the other pitches as Empty Map has them. The map "
				"is named after the instrument's track. With use true, track then uses it, in the "
				"same undo step. Refused for tracks "
				"without such an instrument. Emits drumMap.added, track.changed with use, and returns the map.",
				object({{"track", idSchema}, {"use", {{"type", "boolean"}}}}, {"track"}), mapResult, false},
			"Create drum map from instrument", mapFromInstrument);
		Json setProperties = settings;
		setProperties["map"] = idSchema;
		model.addEdit(engine,
			{"drumMap.set", 1,
				"Changes a drum map: what isn't given stays; the changes go to every track using it (p. 1237). " +
					mapText + " Emits drumMap.changed and returns the map.",
				object(setProperties, {"map"}), mapResult, false},
			"Change drum map", setMap);
		model.addEdit(engine,
			{"drumMap.remove", 1,
				"Removes a drum map from the project (p. 1236); the tracks that used it have none. Emits "
				"drumMap.removed and track.changed for those tracks.",
				object({{"map", idSchema}}, {"map"}), Json::object(), false},
			"Remove drum map", removeMap);
		model.addEdit(engine,
			{"drumMap.export", 1,
				"Saves a drum map as a drum map file (.drm, p. 1236) at path: XML with its name, sounds and order, "
				"which drumMap.import reads back.",
				object({{"map", idSchema}, {"path", stringSchema}}, {"map", "path"}), Json::object(), true, false,
				true},
			"", exportMap);
		model.addEdit(engine,
			{"drumMap.import", 1,
				"Loads a drum map file (.drm, p. 1236), as drumMap.export saves it, into the project as a new drum "
				"map. Settings the file doesn't have are Empty Map's, the score settings those of the sounds' names. "
				"Emits drumMap.added and returns the map.",
				object({{"path", stringSchema}}, {"path"}), mapResult, false},
			"Load drum map", importMap);
	}

	// drumMap.audition (p. 1236): the Drum Map Setup dialog's audition of a sound clicked in its list, played on the
	// sound's own MIDI output, or, for a sound set to Default, on the output its Output pop-up menu chose.
	void registerDrumMapAuditionCommand(ProjectModel& model, Engine& engine, AudioEngine& audio)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json stringSchema = {{"type", "string"}};
		engine.registerCommand(
			{"drumMap.audition", 1,
				"Auditions a drum sound of a drum map, as a click on a sound in the Drum Map Setup dialog plays it "
				"(reference manual p. 1236): sends a note-on (on, default true) or note-off of the sound's O-note on "
				"its channel to the MIDI output port of the sound's output or, for a sound set to Default, to "
				"output, a MIDI output port by its key (backend/out/id), as channel.set midiPort takes it, which "
				"the setup's Output pop-up menu chooses; a sound whose output names an instrument is refused, as "
				"auditioning plays on MIDI output ports only. velocity (1-127, default 100) is the note-on's. A "
				"muted "
				"sound plays nothing. With on false, port, channel and note may be given instead of map and pitch "
				"to end exactly what an earlier call returned, without reading the map, so the note ends as it "
				"started even when the sound or the map has changed meanwhile. Changes nothing and records no undo "
				"step. Returns the port, channel and note sent.",
				{{"type", "object"}, {"additionalProperties", false}, {"required", Json::array()},
					{"properties",
						{{"map", idSchema},
							{"pitch", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_drumSounds - 1}}},
							{"on", {{"type", "boolean"}}},
							{"velocity", {{"type", "integer"}, {"minimum", 1}, {"maximum", 127}}},
							{"output", stringSchema}, {"port", stringSchema},
							{"channel", {{"type", "integer"}, {"minimum", 0}, {"maximum", 15}}},
							{"note", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}}}}},
				{{"type", "object"}, {"additionalProperties", false},
					{"properties", {{"port", stringSchema}, {"channel", idSchema}, {"note", idSchema}}},
					{"required", {"port", "channel", "note"}}},
				false},
			[&model, &audio](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const bool on = parameters.value("on", true);
				std::string port;
				uint8_t channel = 0;
				int note = 0;
				bool muted = false;
				if (!on && parameters.contains("port") && parameters.contains("channel") && parameters.contains("note"))
				{
					// A note-off of exactly what an earlier note-on sent: the map isn't read, so the note ends as
					// it started even when the sound or the map changed meanwhile.
					port = parameters.at("port").get<std::string>();
					channel = parameters.at("channel").get<uint8_t>();
					note = parameters.at("note").get<int>();
				}
				else
				{
					require(parameters.contains("map") && parameters.contains("pitch"),
						"give map and pitch, or port, channel and note for a note-off");
					const ObjectId mapId = parameters.at("map").get<ObjectId>();
					const Project& project = model.project();
					const auto found = project.drumMaps.find(mapId);
					require(found != project.drumMaps.end(), "no drum map " + std::to_string(mapId));
					const int pitch = parameters.at("pitch").get<int>();
					const DrumSound& sound = found->second.sounds.at(static_cast<size_t>(pitch));
					port = !sound.output.empty() ? sound.output : parameters.value("output", std::string());
					require(!port.empty(), "the sound's output is Default: give the output port");
					require(isPortSoundOutput(port),
						"drumMap.audition plays on a MIDI output port, not on the instrument " + port);
					require(sound.output.empty() || !parameters.contains("output"),
						"the sound plays on its own output " + sound.output);
					channel = static_cast<uint8_t>(sound.channel >= 0 ? sound.channel : 0);
					note = sound.oNote;
					muted = sound.mute;
				}
				audio::MidiMessage message;
				message.size = 3;
				message.bytes = {static_cast<uint8_t>((on ? 0x90 : 0x80) | channel), static_cast<uint8_t>(note),
					static_cast<uint8_t>(on ? parameters.value("velocity", 100) : 0)};
				if (!muted)
					require(audio.playMidiOutput(port, message), "no MIDI output port " + port);
				return Json{{"port", port}, {"channel", channel}, {"note", note}};
			});
	}
}
