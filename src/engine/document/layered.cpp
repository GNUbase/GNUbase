// SPDX-License-Identifier: GPL-3.0-or-later
// Layered instruments (#1854): a folder track with a group channel holds the MIDI track that has the parts (the
// source) and the instrument tracks that play them (the layers: plugins, samplers, drum machines). Each layer plays the
// notes of the source's parts that pass its filter, transposed by its own transposition; the render snapshot compiles
// them into the layer's channel (rendersnapshot.cpp), so a note starts at the same sample in every layer that gets it
// and ends there with its note-off whatever the filter does meanwhile. Each command is one undo step and changes
// nothing if it fails (ProjectModel::addEdit).
#include "engine/document/layered.h"

#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/midi/controllerlanes.h"
#include "engine/midi/dynamics.h"
#include "engine/midi/midivalues.h"
#include "engine/midi/patterns.h"
#include "engine/midi/trackchannel.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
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

		const Track* trackOf(const Project& project, ObjectId id)
		{
			const auto found = project.trackById.find(id);
			return found == project.trackById.end() ? nullptr : &found->second;
		}

		bool isType(const Project& project, ObjectId id, TrackType type)
		{
			const Track* track = trackOf(project, id);
			return track != nullptr && track->type == type;
		}

		LayeredInstrument& layeredOf(Project& project, ObjectId folder)
		{
			const auto found = std::find_if(project.layered.begin(), project.layered.end(),
				[folder](const LayeredInstrument& layered) { return layered.folder == folder; });
			require(found != project.layered.end(), "track " + std::to_string(folder) + " is no layered instrument");
			return *found;
		}

		InstrumentLayer& layerOf(LayeredInstrument& layered, ObjectId track)
		{
			const auto found = std::find_if(layered.layers.begin(), layered.layers.end(),
				[track](const InstrumentLayer& layer) { return layer.track == track; });
			require(found != layered.layers.end(),
				"track " + std::to_string(track) + " is no layer of the layered instrument");
			return *found;
		}

		// Whether a track is part of a layered instrument already.
		bool taken(const Project& project, ObjectId track)
		{
			const std::set<ObjectId> tracks = layeredTracks(project);
			return tracks.count(track) != 0;
		}

		Json layerJson(const Project& project, const InstrumentLayer& layer)
		{
			Json channels = Json::array();
			for (int channel = 0; channel < 16; ++channel)
				if ((layer.channels >> channel & 1) != 0)
					channels.push_back(channel + 1);
			return {{"track", layer.track}, {"channel", project.trackById.at(layer.track).channel},
				{"keyLow", layer.keyLow}, {"keyHigh", layer.keyHigh}, {"velocityLow", layer.velocityLow},
				{"velocityHigh", layer.velocityHigh}, {"transpose", layer.transpose}, {"channels", channels}};
		}

		Json entryJson(const Project& project, const LayeredInstrument& layered)
		{
			Json layers = Json::array();
			for (const InstrumentLayer& layer : layered.layers)
				layers.push_back(layerJson(project, layer));
			return {{"folder", layered.folder}, {"source", layered.source}, {"layers", layers}};
		}

		// The schema of the filter's parameters, which layered.addLayer and layered.setLayer share.
		Json filterProperties()
		{
			return {{"keyLow", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
				{"keyHigh", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
				{"velocityLow", {{"type", "integer"}, {"minimum", 1}, {"maximum", 127}}},
				{"velocityHigh", {{"type", "integer"}, {"minimum", 1}, {"maximum", 127}}},
				{"transpose", {{"type", "integer"}, {"minimum", -127}, {"maximum", 127}}},
				{"channels",
					{{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 1}, {"maximum", 16}}},
						{"minItems", 1}}}};
		}

		// Applies the filter parameters that are given and checks the ranges.
		void applyFilter(InstrumentLayer& layer, const Json& parameters)
		{
			layer.keyLow = parameters.value("keyLow", layer.keyLow);
			layer.keyHigh = parameters.value("keyHigh", layer.keyHigh);
			layer.velocityLow = parameters.value("velocityLow", layer.velocityLow);
			layer.velocityHigh = parameters.value("velocityHigh", layer.velocityHigh);
			layer.transpose = parameters.value("transpose", layer.transpose);
			if (parameters.contains("channels"))
			{
				layer.channels = 0;
				for (const int channel : parameters.at("channels").get<std::vector<int>>())
					layer.channels = static_cast<uint16_t>(layer.channels | (1U << (channel - 1)));
			}
			require(layer.keyLow <= layer.keyHigh, "keyLow must not be above keyHigh");
			require(layer.velocityLow <= layer.velocityHigh, "velocityLow must not be above velocityHigh");
		}

		Json announce(const Project& project, CommandContext& context, const Json& result = Json::object())
		{
			Json json = {{"layered", layeredJson(project)}};
			context.emit("layered.changed", json);
			json.update(result);
			return json;
		}

		// Moves a layer's track within its folder to where the layer's place in the list puts it, so that the track
		// list and the mixer show the order the layers sum in: before the next layer's track, or else after the
		// previous one's.
		void placeLayerTrack(ProjectModel& model, Project& project, CommandContext& context,
			const LayeredInstrument& layered, ObjectId track)
		{
			std::vector<ObjectId> children = project.trackById.at(layered.folder).children;
			// The track may be outside the folder (track.move took it out): track.move then puts it back.
			const auto own = std::find(children.begin(), children.end(), track);
			if (own != children.end())
				children.erase(own);
			const auto place = std::find_if(layered.layers.begin(), layered.layers.end(),
				[track](const InstrumentLayer& layer) { return layer.track == track; });
			const auto indexOf = [&children](ObjectId other)
			{ return static_cast<int64_t>(std::find(children.begin(), children.end(), other) - children.begin()); };
			auto index = static_cast<int64_t>(children.size());
			if (place + 1 != layered.layers.end())
				index = indexOf((place + 1)->track);
			else if (place != layered.layers.begin())
				index = indexOf((place - 1)->track) + 1;
			model.runEdit(
				"track.move", project, {{"track", track}, {"parent", layered.folder}, {"index", index}}, context);
		}

		// A copy of a part for a layer's track, with the notes and controllers that pass its filter, as the source
		// plays them (sourceNotes, which the render snapshot's layers decide with), and the notes transposed, under new
		// ids.
		MidiPart layerPart(Project& project, const MidiPart& part, const InstrumentLayer& layer)
		{
			MidiPart copy = part;
			copy.id = project.newId();
			copy.track = layer.track;
			copy.shared = 0;
			copy.group = 0;
			copy.pattern = 0;
			copy.notes.clear();
			copy.controllers.clear();
			copy.hiddenNotes.clear(); // the source doesn't play them
			copy.hiddenControllers.clear();
			const std::map<ObjectId, SourceNote> played = sourceNotes(project, part);
			for (const auto& [id, note] : part.notes)
			{
				const auto source = played.find(id);
				const int key = note.pitch + layer.transpose;
				if (source == played.end() ||
					!layerPasses(layer, source->second.pitch, midi::velocityToMidi1(source->second.velocity),
						source->second.channel) ||
					source->second.pitch + layer.transpose > 127 || key < 0 || key > 127)
					continue;
				Note moved = note;
				moved.id = project.newId();
				moved.pitch = static_cast<uint8_t>(key);
				copy.notes[moved.id] = std::move(moved);
			}
			const std::optional<int> trackChannel = midi::trackMidiChannel(project, part.track);
			for (const auto& [id, controller] : part.controllers)
			{
				if (!layerPassesController(layer, controller, trackChannel.value_or(controller.channel)))
					continue;
				Controller moved = controller;
				moved.id = project.newId();
				copy.controllers[moved.id] = std::move(moved);
			}
			return copy;
		}

		// Copies the source's parts to every layer's track. A pattern event's copies hold the notes of its pattern, as
		// the render snapshot plays them.
		std::vector<ObjectId> copyParts(Project& project, const LayeredInstrument& layered)
		{
			std::vector<ObjectId> added;
			std::vector<MidiPart> sources;
			for (const auto& [id, part] : project.midiParts)
				if (part.track == layered.source)
				{
					sources.push_back(part);
					if (project.patterns.count(part.pattern) != 0)
						sources.back().notes = midi::playedNotes(project, part);
					// The layers' tracks have no dynamics mapping: their parts have what the source's plays (#737).
					if (std::optional<MidiPart> dynamics = midi::playedDynamics(project, sources.back()))
						sources.back() = std::move(*dynamics);
				}
			for (const InstrumentLayer& layer : layered.layers)
				for (const MidiPart& part : sources)
				{
					MidiPart copy = layerPart(project, part, layer);
					added.push_back(copy.id);
					project.midiParts[copy.id] = std::move(copy);
				}
			return added;
		}
	}

	bool layerPasses(const InstrumentLayer& layer, int key, int velocity, int channel)
	{
		return key >= layer.keyLow && key <= layer.keyHigh && velocity >= layer.velocityLow &&
			velocity <= layer.velocityHigh && (layer.channels >> channel & 1) != 0;
	}

	bool layerPassesController(const InstrumentLayer& layer, const Controller& controller, int channel)
	{
		if (!hasChannel(controller.type) || (layer.channels >> channel & 1) != 0)
			return true;
		const bool pedal = controller.number == 64 || controller.number == 66 || controller.number == 69;
		return controller.type == ControllerType::Control && pedal &&
			midi::curveMidi1Value(controller.type, controller.value) < 64;
	}

	Json layeredJson(const Project& project)
	{
		Json json = Json::array();
		for (const LayeredInstrument& layered : project.layered)
			json.push_back(entryJson(project, layered));
		return json;
	}

	void layeredFromJson(Project& project, const Json& json)
	{
		project.layered.clear();
		for (const Json& item : json)
		{
			LayeredInstrument layered;
			layered.folder = item.value("folder", ObjectId{0});
			layered.source = item.value("source", ObjectId{0});
			if (!isType(project, layered.folder, TrackType::Folder) ||
				!isType(project, layered.source, TrackType::Midi) || taken(project, layered.folder) ||
				taken(project, layered.source))
				continue;
			project.layered.push_back(layered); // so that its tracks count as taken for the layers
			for (const Json& each : item.value("layers", Json::array()))
			{
				InstrumentLayer layer;
				layer.track = each.value("track", ObjectId{0});
				if (!isType(project, layer.track, TrackType::Instrument) || taken(project, layer.track))
					continue;
				try
				{
					Json filter = Json::object();
					for (const char* key :
						{"keyLow", "keyHigh", "velocityLow", "velocityHigh", "transpose", "channels"})
						if (each.contains(key))
							filter[key] = each.at(key);
					applyFilter(layer, filter);
				}
				catch (const std::exception&)
				{
					continue; // a filter that doesn't fit its ranges leaves the layer out
				}
				project.layered.back().layers.push_back(layer);
			}
		}
	}

	bool layeredTrackRemoved(Project& project, ObjectId track)
	{
		bool changed = false;
		for (auto layered = project.layered.begin(); layered != project.layered.end();)
		{
			if (layered->folder == track || layered->source == track)
			{
				layered = project.layered.erase(layered);
				changed = true;
				continue;
			}
			const size_t before = layered->layers.size();
			layered->layers.erase(std::remove_if(layered->layers.begin(), layered->layers.end(),
									  [track](const InstrumentLayer& layer) { return layer.track == track; }),
				layered->layers.end());
			changed = changed || layered->layers.size() != before;
			++layered;
		}
		return changed;
	}

	bool copyLayered(const Project& from, Project& to, const std::function<ObjectId(ObjectId)>& copyOf)
	{
		std::vector<LayeredInstrument> copies;
		for (const LayeredInstrument& layered : from.layered)
		{
			LayeredInstrument copy{copyOf(layered.folder), copyOf(layered.source), {}};
			if (copy.folder == 0 || copy.source == 0)
				continue;
			for (InstrumentLayer layer : layered.layers)
				if (layer.track = copyOf(layer.track); layer.track != 0)
					copy.layers.push_back(layer);
			copies.push_back(std::move(copy));
		}
		to.layered.insert(to.layered.end(), copies.begin(), copies.end());
		return !copies.empty();
	}

	bool isLayeredFolder(const Project& project, ObjectId track)
	{
		return std::any_of(project.layered.begin(), project.layered.end(),
			[track](const LayeredInstrument& layered) { return layered.folder == track; });
	}

	std::set<ObjectId> layeredTracks(const Project& project)
	{
		std::set<ObjectId> tracks;
		for (const LayeredInstrument& layered : project.layered)
		{
			tracks.insert(layered.folder);
			tracks.insert(layered.source);
			for (const InstrumentLayer& layer : layered.layers)
				tracks.insert(layer.track);
		}
		return tracks;
	}

	Project withLayerParts(const Project& project)
	{
		Project copy = project;
		for (const LayeredInstrument& layered : project.layered)
			copyParts(copy, layered);
		return copy;
	}

	void registerLayeredCommands(ProjectModel& model, Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json resultSchema = objectSchema({{"layered", {{"type", "array"}}}}, {"layered"});

		model.addEdit(engine,
			{"layered.list", 1,
				"The layered instruments (several instruments, samplers and drum machines played from one MIDI "
				"track): the folder track with the group channel that sums them, which names the layered "
				"instrument in the other layered commands; the source, the MIDI track whose parts they all play; "
				"and the layers in order, each with its instrument track and channel, and its filter: keyLow and "
				"keyHigh (0 to 127), velocityLow and velocityHigh (MIDI 1.0 velocities), transpose in semitones and "
				"the MIDI channels (1 to 16) that pass.",
				objectSchema({}), resultSchema, true},
			"List layered instruments",
			[](Project& project, CommandContext&) { return Json{{"layered", layeredJson(project)}}; });

		model.addEdit(engine,
			{"layered.create", 1,
				"Makes a layered instrument: a folder track with a group channel, named name, placed as track.add "
				"places it with parent and index, which sums its layers; the MIDI track source that holds the parts "
				"they all play, an existing one or, without, a new one inside the folder; and layers, existing "
				"instrument tracks (plugin, sampler or drum machine tracks) that move into the folder, in that "
				"order, with filters that let everything through. A track plays its own parts as well. Emits "
				"track.added, track.changed and layered.changed. Returns the folder track as folder and the "
				"layered list.",
				objectSchema({{"name", {{"type", "string"}}}, {"parent", integer}, {"index", integer},
					{"source", integer}, {"layers", {{"type", "array"}, {"items", integer}}}}),
				objectSchema(
					{{"folder", {{"type", "object"}}}, {"layered", {{"type", "array"}}}}, {"folder", "layered"}),
				false},
			"Create layered instrument",
			[&model](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				LayeredInstrument layered;
				const std::vector<ObjectId> layers = parameters.value("layers", std::vector<ObjectId>());
				layered.source = parameters.value("source", ObjectId{0});
				for (const ObjectId id : layers)
				{
					require(isType(project, id, TrackType::Instrument), "layers must be instrument tracks");
					require(!taken(project, id) && std::count(layers.begin(), layers.end(), id) == 1,
						"track " + std::to_string(id) + " is a layer or listed twice already");
				}
				if (layered.source != 0)
				{
					require(isType(project, layered.source, TrackType::Midi), "source must be a MIDI track");
					require(!taken(project, layered.source), "the source is part of a layered instrument already");
				}
				Json folder = {{"type", "folder"}, {"groupChannel", true}, {"name", "Layered Instrument"}};
				for (const char* key : {"name", "parent", "index"})
					if (parameters.contains(key))
						folder[key] = parameters.at(key);
				if (!layers.empty())
					folder["tracks"] = layers;
				const Json added = model.runEdit("track.add", project, folder, context);
				layered.folder = added.at("track").at("id").get<ObjectId>();
				if (layered.source == 0)
					layered.source = model
										 .runEdit("track.add", project,
											 {{"type", "midi"}, {"parent", layered.folder}, {"index", 0}}, context)
										 .at("track")
										 .at("id")
										 .get<ObjectId>();
				for (const ObjectId id : layers)
					layered.layers.push_back({id});
				project.layered.push_back(layered);
				return announce(project, context, {{"folder", toJson(project.trackById.at(layered.folder))}});
			});

		model.addEdit(engine,
			{"layered.addLayer", 1,
				"Adds a layer to a layered instrument, folder: an existing instrument track, track, which moves "
				"into the folder, or a new instrument track playing the instrument (an id from processor.list or a "
				"plugin id, as track.add takes it), at index among the layers (default: last), its track placed in "
				"the folder to match, with the filter parameters of layered.setLayer. Emits track.added or "
				"track.changed, track.moved and layered.changed. "
				"Returns the layered list and the layer's track.",
				objectSchema(
					[&integer]
					{
						Json properties = filterProperties();
						properties.update({{"folder", integer}, {"track", integer}, {"index", integer},
							{"instrument", {{"type", "string"}}}, {"name", {{"type", "string"}}}});
						return properties;
					}(),
					{"folder"}),
				objectSchema({{"layered", {{"type", "array"}}}, {"track", {{"type", "object"}}}}, {"layered", "track"}),
				false},
			"Add layer",
			[&model](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const ObjectId folder = parameters.at("folder").get<ObjectId>();
				require(parameters.contains("track") != parameters.contains("instrument"),
					"give either track or instrument");
				InstrumentLayer layer;
				layeredOf(project, folder);
				applyFilter(layer, parameters);
				if (parameters.contains("track"))
				{
					layer.track = parameters.at("track").get<ObjectId>();
					require(isType(project, layer.track, TrackType::Instrument), "track must be an instrument track");
					require(!taken(project, layer.track), "the track is part of a layered instrument already");
					model.runEdit("track.move", project,
						{{"track", layer.track}, {"parent", folder},
							{"index", static_cast<int64_t>(project.trackById.at(folder).children.size())}},
						context);
				}
				else
				{
					Json track = {
						{"type", "instrument"}, {"instrument", parameters.at("instrument")}, {"parent", folder}};
					if (parameters.contains("name"))
						track["name"] = parameters.at("name");
					layer.track =
						model.runEdit("track.add", project, track, context).at("track").at("id").get<ObjectId>();
				}
				LayeredInstrument& layered = layeredOf(project, folder);
				const auto index = static_cast<size_t>(
					std::clamp<int64_t>(parameters.value("index", static_cast<int64_t>(layered.layers.size())), 0,
						static_cast<int64_t>(layered.layers.size())));
				layered.layers.insert(layered.layers.begin() + static_cast<std::ptrdiff_t>(index), layer);
				placeLayerTrack(model, project, context, layered, layer.track);
				return announce(project, context, {{"track", toJson(project.trackById.at(layer.track))}});
			});

		model.addEdit(engine,
			{"layered.removeLayer", 1,
				"Removes a layer, track, from a layered instrument, folder, with its instrument track, or with "
				"keepTrack the layer alone: the track stays where it is, without the layered instrument's notes. "
				"Emits track.removed and layered.changed.",
				objectSchema({{"folder", integer}, {"track", integer}, {"keepTrack", {{"type", "boolean"}}}},
					{"folder", "track"}),
				resultSchema, false},
			"Remove layer",
			[&model](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				LayeredInstrument& layered = layeredOf(project, parameters.at("folder").get<ObjectId>());
				const ObjectId track = parameters.at("track").get<ObjectId>();
				layerOf(layered, track);
				if (parameters.value("keepTrack", false))
					layeredTrackRemoved(project, track);
				else
					model.runEdit("track.remove", project, {{"track", track}}, context);
				return announce(project, context);
			});

		model.addEdit(engine,
			{"layered.moveLayer", 1,
				"Moves a layer, track, of a layered instrument, folder, to index among its layers, which sum in "
				"that order: its track moves in the folder to match, so that the track list and the mixer show the "
				"same order. Emits track.moved and layered.changed.",
				objectSchema(
					{{"folder", integer}, {"track", integer}, {"index", integer}}, {"folder", "track", "index"}),
				resultSchema, false},
			"Move layer",
			[&model](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				LayeredInstrument& layered = layeredOf(project, parameters.at("folder").get<ObjectId>());
				const InstrumentLayer layer = layerOf(layered, parameters.at("track").get<ObjectId>());
				const auto index = parameters.at("index").get<int64_t>();
				require(index >= 0 && index < static_cast<int64_t>(layered.layers.size()), "index is out of range");
				layered.layers.erase(layered.layers.begin() + (&layerOf(layered, layer.track) - layered.layers.data()));
				layered.layers.insert(layered.layers.begin() + static_cast<std::ptrdiff_t>(index), layer);
				placeLayerTrack(model, project, context, layered, layer.track);
				return announce(project, context);
			});

		model.addEdit(engine,
			{"layered.replaceLayer", 1,
				"Replaces the instrument of a layer, track, of a layered instrument, folder, as channel.set "
				"instrument does for its channel: a built-in instrument or a plugin, which keeps the layer's "
				"filter, level, pan and place. Emits channel.changed and layered.changed.",
				objectSchema({{"folder", integer}, {"track", integer}, {"instrument", {{"type", "string"}}}},
					{"folder", "track", "instrument"}),
				resultSchema, false},
			"Replace layer instrument",
			[&model](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				LayeredInstrument& layered = layeredOf(project, parameters.at("folder").get<ObjectId>());
				const InstrumentLayer& layer = layerOf(layered, parameters.at("track").get<ObjectId>());
				model.runEdit("channel.set", project,
					{{"channel", project.trackById.at(layer.track).channel},
						{"instrument", parameters.at("instrument")}},
					context);
				return announce(project, context);
			});

		model.addEdit(engine,
			{"layered.setLayer", 1,
				"Changes the filter of a layer, track, of a layered instrument, folder: the notes of the source "
				"that play on the layer are those with a key from keyLow to keyHigh, a MIDI 1.0 velocity from "
				"velocityLow to velocityHigh and a MIDI channel in channels (1 to 16), as the source plays them, "
				"after the source's MIDI modifiers and MIDI inserts; they play transposed by transpose semitones, "
				"and not at all beyond 0 to 127, through the layer's own MIDI modifiers (track.set). The same goes for "
				"the controllers on those channels, but for a pedal's release, which every layer gets. A note keeps "
				"its layer from its start to its end whatever is changed meanwhile. The layer's level, pan, mute and "
				"solo are its channel's (channel.set). Changes "
				"what is given. Emits layered.changed.",
				objectSchema(
					[&integer]
					{
						Json properties = filterProperties();
						properties.update({{"folder", integer}, {"track", integer}});
						return properties;
					}(),
					{"folder", "track"}),
				resultSchema, false},
			"Change layer filter",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				LayeredInstrument& layered = layeredOf(project, parameters.at("folder").get<ObjectId>());
				applyFilter(layerOf(layered, parameters.at("track").get<ObjectId>()), parameters);
				return announce(project, context);
			});

		model.addEdit(engine,
			{"layered.split", 1,
				"Turns a layered instrument, folder, back into separate instrument tracks: each layer's track "
				"gets copies of the source's parts (a pattern event's as plain parts with the notes of its "
				"pattern) with the notes and controllers its filter lets through as the source's MIDI modifiers play "
				"them, the notes transposed, and the source's delay added to its own (channel.set; at most 2000 ms "
				"either way), the source track is removed, and the folder stays with the tracks in it. The copies "
				"leave out what the source's MIDI inserts, the key switches of its articulation map and its "
				"automation lanes play on the layers. Emits midiPart.added, "
				"channel.changed, track.removed and layered.changed. Returns the layered list.",
				objectSchema({{"folder", integer}}, {"folder"}), resultSchema, false},
			"Split layered instrument",
			[&model](Project& project, CommandContext& context)
			{
				const LayeredInstrument layered = layeredOf(project, context.parameters().at("folder").get<ObjectId>());
				for (const ObjectId id : copyParts(project, layered))
					context.emit("midiPart.added", {{"part", toJson(project.midiParts.at(id))}});
				// The layers play on with the source's delay (#2930).
				const auto channelOf = [&project](ObjectId track) -> Channel&
				{ return project.channels.at(project.trackById.at(track).channel); };
				if (const double delay = channelOf(layered.source).delay; delay != 0.0)
					for (const InstrumentLayer& layer : layered.layers)
					{
						Channel& channel = channelOf(layer.track);
						channel.delay = std::clamp(channel.delay + delay, -g_maxTrackDelay, g_maxTrackDelay);
						context.emit("channel.changed", {{"channel", toJson(channel)}});
					}
				project.layered.erase(std::find(project.layered.begin(), project.layered.end(), layered));
				model.runEdit("track.remove", project, {{"track", layered.source}}, context);
				return announce(project, context);
			});
	}
}
