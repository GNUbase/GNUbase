// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/engine.h"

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

	// Whether a layer plays a note: its key and its MIDI 1.0 velocity are in the layer's ranges and its MIDI channel
	// (0 to 15) passes.
	bool layerPasses(const InstrumentLayer& layer, int key, int velocity, int channel);

	// A track left the project: its layered instrument goes if it is the folder or the source, its layer if it is one.
	// Whether anything changed.
	bool layeredTrackRemoved(Project& project, ObjectId track);

	// The folders, sources and layer tracks of the layered instruments.
	std::set<ObjectId> layeredTracks(const Project& project);

	// The project with every layer track holding copies of the source's parts, as the layer plays them, for the
	// DAWproject file: other applications don't know layers.
	Project withLayerParts(const Project& project);
}
