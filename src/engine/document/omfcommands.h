// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <filesystem>
#include <functional>

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// omfFile.tracks, omfFile.import and omfFile.export (#202, docs/features/omf.md). mediaFolder gives the folder that
	// media files embedded in an OMF file are written into: the project's media folder, or for a project without a file
	// the one its recordings go to; empty for none.
	void registerOmfCommands(ProjectModel& model, Engine& engine, std::function<std::filesystem::path()> mediaFolder);
}
