// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Channel configurations and multichannel tracks (#169, docs/features/multichannel-tracks.md):
// channel.switchMonoStereo, track.splitToMono and track.mergeToMultiChannel.
namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	void registerMultiChannelCommands(ProjectModel& model, Engine& engine);
}
