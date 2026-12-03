// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <functional>
#include <memory>
#include <vector>

namespace gnubase::cd
{
	class Drive;
}

// Audio CD import (#479): audioCd.drives, audioCd.tracks and audioCd.import, File > Import > Audio CD's engine side.
namespace gnubase::engine
{
	class Engine;
	class Jobs;
	class ProjectModel;

	// Lists the CD drives there are now: cd::drives, or a fake drive in tests (Engine::setCdDrives).
	using CdDrives = std::function<std::vector<std::shared_ptr<cd::Drive>>()>;

	// drives is read each time a command runs, so it must outlive the engine's commands.
	void registerAudioCdCommands(Engine& engine, Jobs& jobs, const ProjectModel& project, const CdDrives& drives);
}
