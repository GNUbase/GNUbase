// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/engine.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>

// Layered instruments (#1854, docs/features/layered-instruments.md): several instrument tracks played from the parts of
// one MIDI track, each through a filter of its own.
namespace gnubase::engine
{
	class ProjectModel;

	// layered.create, layered.list, layered.addLayer, layered.removeLayer, layered.moveLayer, layered.replaceLayer,
	// layered.setLayer and layered.split.
	void registerLayeredCommands(ProjectModel& model, Engine& engine);

	// The layered instruments as JSON, an array in the order of the project's list: folder, source and the layers with
	// their track, channel and filter.
	Json layeredJson(const Project& project);
	// Reads layeredJson's array into project.layered, after the tracks: what doesn't fit the tracks is left out.
	void layeredFromJson(Project& project, const Json& json);

	// Whether a layer's filter lets a MIDI channel (0 to 15) pass.
	inline bool passesChannel(const InstrumentLayer& layer, int channel)
	{
		return (layer.channels >> (channel & 15) & 1) != 0;
	}

	// Whether a layer plays a note: its key and its MIDI 1.0 velocity are in the layer's ranges and its MIDI channel
	// (0 to 15) passes.
	bool layerPasses(const InstrumentLayer& layer, int key, int velocity, int channel);

	// Whether a layer plays a controller event that is on MIDI channel channel (0 to 15): events with a channel pass
	// by their channel, but a sustain, sostenuto or soft pedal's release (CC 64, 66 and 69 below 64) passes on every
	// channel, so that a pedal that went down while the channel passed doesn't hold the layer's notes for ever when
	// the filter changes. SysEx and program changes without a channel pass.
	bool layerPassesController(const InstrumentLayer& layer, const Controller& controller, int channel);

	// What an automation lane of the source's MIDI data (controllers, pitch bend and aftertouch) plays on a layer: its
	// target on trackChannel, the MIDI channel the source plays on, if any, with a key transposed, or nothing if the
	// filter or the transposition leaves it out. Nothing for other targets.
	std::optional<AutomationTarget> layerLaneTarget(
		AutomationTarget target, const InstrumentLayer& layer, std::optional<int> trackChannel = std::nullopt);

	// What a note of a part plays as before the layers' filters: the key, the 16-bit velocity and the MIDI channel it
	// has once the source track's drum map, chord following, sound slot and modifiers, the part's velocity and the
	// transposition have changed it. The render snapshot's compilePart and the copies for layered.split and the files
	// decide a layer's filter with these.
	struct SourceNote
	{
		uint8_t pitch = 0;
		uint16_t velocity = 0;
		uint8_t channel = 0;
	};
	// The notes of a part of a track that play, by id.
	std::map<ObjectId, SourceNote> sourceNotes(const Project& project, const MidiPart& part);

	// Whether a track's mute button, or that of a folder around it, mutes the track, and no mute lane overrides it, as
	// the render snapshot plays it.
	bool mutedByButton(const Project& project, ObjectId track);

	// A track left the project: its layered instrument goes if it is the folder or the source, its layer if it is one.
	// Whether anything changed.
	bool layeredTrackRemoved(Project& project, ObjectId track);

	// Whether a track is the folder of a layered instrument.
	bool isLayeredFolder(const Project& project, ObjectId track);

	// The folders, sources and layer tracks of the layered instruments.
	std::set<ObjectId> layeredTracks(const Project& project);

	// After tracks of from were copied into to (which may be the same project): the layered instruments whose folder
	// and source were both copied are there again with the copies of their layers. copyOf returns a track's copy, or 0.
	// Whether there were any.
	bool copyLayered(const Project& from, Project& to, const std::function<ObjectId(ObjectId)>& copyOf);

	// The project with every layer track holding copies of the source's parts, as the layer plays them, and of its
	// automation lanes, for the DAWproject file: other applications don't know layers.
	Project withLayerParts(const Project& project);
}
