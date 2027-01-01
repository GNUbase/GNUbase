// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <filesystem>
#include <functional>

#include "engine/omf/exchangeexport.h"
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
	// movesProjectStart moves the project's start back to the earliest timecode of the imported data when
	// placement timecode or absolute puts it before the project's start (aafFile.import, reference manual p. 1545).
	struct ExchangeFile
	{
		omf::File model;
		std::function<void(const omf::Media&, const std::filesystem::path&)> copyEmbedded;
		bool movesProjectStart = false;
	};

	// The import of an exchange file into a project: omfFile.import and aafFile.import both run this on the file they
	// read (#202, #201, docs/features/omf.md and docs/features/aaf.md). mediaFolder gives the folder that media files
	// embedded in the exchange file are written into: the project's media folder, or for a project without a file the
	// one its recordings go to; empty for none.
	Json importExchangeFile(ProjectModel& model, Project& project, CommandContext& context,
		const std::filesystem::path& mediaFolder, const ExchangeFile& exchange);

	// The export of audio tracks into an exchange file: omfFile.export and aafFile.export both collect what the
	// command's parameters choose from the project with it, and write it into their kind of file with write. Media
	// files written for the export are removed if it fails, and those that are only embedded in any case. The media
	// files that the file refers to where they are stay with it, as a track archive's do (ProjectModel::keepFiles).
	// Returns the command's result, the number of tracks and events.
	Json exportExchangeFile(
		ProjectModel& model, CommandContext& context, const std::function<void(const omf::Export&)>& write);

	// omfFile.tracks, omfFile.import and omfFile.export (#202, docs/features/omf.md). mediaFolder gives the folder that
	// media files embedded in an OMF file are written into: the project's media folder, or for a project without a file
	// the one its recordings go to; empty for none.
	void registerOmfCommands(ProjectModel& model, Engine& engine, std::function<std::filesystem::path()> mediaFolder);

	// aafFile.tracks, aafFile.import and aafFile.export (#201, docs/features/aaf.md), with the same mediaFolder.
	void registerAafCommands(ProjectModel& model, Engine& engine, std::function<std::filesystem::path()> mediaFolder);
}
