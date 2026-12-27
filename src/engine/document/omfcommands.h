// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <filesystem>
#include <functional>

#include "engine/omf/omf.h"
#include "engine/schema.h"

namespace gnubase::engine
{
	class Engine;
	struct Project;
	class ProjectModel;
	class CommandContext;

	// An exchange file (OMF #202, AAF #201) read into the shared file model, with a way to write the media files
	// embedded in it: the model plus copyEmbedded, which writes the media's embedded bytes to a target file.
	struct ExchangeFile
	{
		omf::File model;
		std::function<void(const omf::Media&, const std::filesystem::path&)> copyEmbedded;
	};

	// The import of an exchange file into a project: omfFile.import and aafFile.import both run this on the file they
	// read (#202, #201, docs/features/omf.md and docs/features/aaf.md). mediaFolder gives the folder that media files
	// embedded in the exchange file are written into: the project's media folder, or for a project without a file the
	// one its recordings go to; empty for none.
	Json importExchangeFile(ProjectModel& model, Project& project, CommandContext& context,
		const std::filesystem::path& mediaFolder, const ExchangeFile& exchange);

	// omfFile.tracks, omfFile.import and omfFile.export (#202, docs/features/omf.md). mediaFolder gives the folder that
	// media files embedded in an OMF file are written into: the project's media folder, or for a project without a file
	// the one its recordings go to; empty for none.
	void registerOmfCommands(ProjectModel& model, Engine& engine, std::function<std::filesystem::path()> mediaFolder);

	// aafFile.tracks and aafFile.import (#201, docs/features/aaf.md), with the same mediaFolder.
	void registerAafCommands(ProjectModel& model, Engine& engine, std::function<std::filesystem::path()> mediaFolder);
}
