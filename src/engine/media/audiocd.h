// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/cd/drive.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

// Audio CD import (#479): the audioCd commands, File > Import > Audio CD's engine side.
namespace gnubase::engine
{
	class AudioFileReader;
	class Engine;
	class Jobs;
	class ProjectModel;

	// Lists the CD drives there are now: cd::drives, or a fake drive in tests (Engine::setCdDrives).
	using CdDrives = std::function<std::vector<std::shared_ptr<cd::Drive>>()>;

	// An audio track of the CD in a drive.
	struct CdTrack
	{
		std::shared_ptr<cd::Drive> drive;
		cd::Track track;
	};

	// Throws CommandError if there is no such drive, or no audio CD with such a track in it.
	CdTrack findCdTrack(const CdDrives& drives, const std::string& drive, int number);

	// Reads the track for auditioning, silence where the drive can't.
	std::unique_ptr<AudioFileReader> openCdTrack(const CdTrack& track);

	// drives is read each time a command runs, so it must outlive the engine's commands.
	void registerAudioCdCommands(Engine& engine, Jobs& jobs, const ProjectModel& project, const CdDrives& drives);
}
