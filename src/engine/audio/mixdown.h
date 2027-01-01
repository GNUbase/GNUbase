// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/rendersnapshot.h"
#include "engine/schema.h"

#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace gnubase::engine
{
	// Shared by mixdown.export and project-saved export queue definitions, on the command thread.
	Json mixdownParameters();
	void checkMixdownFormat(const Json& parameters, double projectRate);

	// Throws a CommandError if settings, mixdown.export's, write all of source's channels into one file and its format
	// can't have as many.
	void checkFileChannels(const Json& settings, int channels, const std::string& source);

	// The upstream closure of the selected outputs, including sends, MIDI routes and child busses. A channel that isn't
	// heard (another one's solo, a disabled track) plays silence into it: it is left out, and its plugins aren't made,
	// unless it sends notes into it (a MIDI send, which plays while it is quiet).
	std::set<ObjectId> upstreamObjects(const RenderSnapshot& snapshot, const std::vector<ObjectId>& targets);
	// A new folder for a render's files in the system's folder for temporary ones, gone with it. kind names it.
	class RenderFolder
	{
	public:
		explicit RenderFolder(const std::string& kind);
		~RenderFolder();
		RenderFolder(const RenderFolder&) = delete;
		RenderFolder& operator=(const RenderFolder&) = delete;
		RenderFolder(RenderFolder&&) = delete;
		RenderFolder& operator=(RenderFolder&&) = delete;

		std::string path() const { return m_path.u8string(); }

	private:
		std::filesystem::path m_path;
	};
	// The name of a bus or of a channel's track in project.get's project, empty if there is none.
	std::string objectName(const Json& project, ObjectId object);
	// The plugin in a slot of project.get's project, or a channel's instrument, with its channel's name.
	std::string slotName(const Json& project, ObjectId slot);

	// How much of what is before a real-time export's range renders in real time; the rest renders as fast as it can.
	inline constexpr double g_realTimeLeadSeconds = 30.0;

	// The pacing of a real-time export whose first lead frames are before its range: when done rendered frames are due,
	// in seconds after the end of the part that renders as fast as it can. 0 up to that end, where nothing waits.
	double realTimeDue(uint64_t done, uint64_t lead, double rate);
}
