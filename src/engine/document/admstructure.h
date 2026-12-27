// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"

#include <string>
#include <vector>

// The ADM object structure (#189, docs/features/object-audio.md, reference manual pp. 837-838, 848-853): adm.get,
// adm.addObjects, adm.addBed, adm.set, adm.remove, adm.createFromTracks, adm.applySourceTrackName and adm.setGroups.
namespace gnubase::engine
{
	class CommandContext;
	class Engine;
	class ProjectModel;

	// {objects: [{id, bed, name, track, group, objectId}], groups: [names]}
	Json toJson(const AdmStructure& structure);
	// The structure as adm.get returns it.
	Json admStructureJson(const Project& project);
	// Reads a saved structure, leaving out what can't be used; each repair is appended to warnings.
	AdmStructure admStructureFromJson(const Json& json, const Project& project, std::vector<std::string>* warnings);

	// After tracks were removed: the objects whose source track went lose it. Returns whether one did.
	bool admTracksRemoved(Project& project, const std::vector<ObjectId>& tracks);

	void registerAdmCommands(ProjectModel& model, Engine& engine);
}
