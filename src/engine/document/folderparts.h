// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"

#include <vector>

// Folder parts (#2910, reference manual p. 251, docs/features/folder-tracks.md): what a folder's lane shows of the
// events and parts on the tracks inside it, which are edited as one.
namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// A stretch of a folder's lane, in project samples, and the audio events, audio parts and MIDI parts in it.
	struct FolderPart
	{
		time::Samples start = 0;
		time::Samples end = 0;
		std::vector<ObjectId> events; // ascending
	};

	// The folder parts of the events and parts inside a folder, each given as one of its own: joined where they touch
	// or overlap, by start. A sample between two is the rounding of positions in ticks or of a clip at another sample
	// rate and joins them too.
	std::vector<FolderPart> joinFolderParts(std::vector<FolderPart> parts);

	void registerFolderPartCommands(ProjectModel& model, Engine& engine);
}
