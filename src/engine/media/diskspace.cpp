// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/media/diskspace.h"

#include "platform/files.h"

#include <algorithm>
#include <map>
#include <system_error>
#include <thread>
#include <utility>

namespace gnubase::engine
{
	DiskSpace::DiskSpace(Measure measure) : m_measure(std::move(measure))
	{
	}

	std::optional<DiskSpace::Disk> DiskSpace::measure(
		const std::filesystem::path& folder, std::chrono::milliseconds wait)
	{
		State& state = *m_state;
		std::unique_lock lock(state.mutex);
		const bool measured = state.count != 0 && state.folder == folder;
		if (!state.running)
		{
			state.running = true;
			const uint64_t before = state.count;
			std::thread(
				[shared = m_state, measure = m_measure, folder]
				{
					const Disk disk = measure(folder);
					const std::scoped_lock done(shared->mutex);
					shared->running = false;
					++shared->count;
					shared->folder = folder;
					shared->disk = disk;
					shared->measured.notify_all();
				})
				.detach(); // a hanging disk keeps it, not the caller or the engine's end
			// A folder with a measurement answers with it at once, so a slow one doesn't hold up the caller either
			if (!measured)
				state.measured.wait_for(lock, wait, [&state, before] { return state.count != before; });
		}
		if (state.count == 0 || state.folder != folder)
			return std::nullopt;
		return state.disk;
	}

	DiskSpace::Disk DiskSpace::diskOf(const std::filesystem::path& folder)
	{
		std::filesystem::path existing = folder;
		std::error_code error;
		while (!existing.empty() && !std::filesystem::exists(existing, error) && existing.has_parent_path() &&
			existing.parent_path() != existing)
			existing = existing.parent_path();
		const std::filesystem::space_info space = std::filesystem::space(existing, error);
		if (error)
			return {};
		const std::optional<files::FileIdentity> identity = files::fileIdentity(existing);
		return {space.available, identity ? identity->device : 0};
	}

	DiskUse firstFull(const std::vector<DiskUse>& uses)
	{
		std::map<uint64_t, DiskUse> disks;
		for (const DiskUse& use : uses)
			if (const auto [disk, first] = disks.try_emplace(use.disk.id, use); !first)
				disk->second.channels += use.channels;
		return std::min_element(disks.begin(), disks.end(),
			[](const auto& a, const auto& b)
			{
				// The time left is the space by the channels.
				return static_cast<double>(a.second.disk.available) * b.second.channels <
					static_cast<double>(b.second.disk.available) * a.second.channels;
			})
			->second;
	}

	std::optional<DiskUse> firstFull(const std::map<std::filesystem::path, int>& folders,
		const std::filesystem::path& project,
		const std::function<std::optional<DiskSpace::Disk>(const std::filesystem::path& folder)>& measure)
	{
		std::vector<DiskUse> uses;
		int channels = 0; // that record into the project's folder
		bool measured = true;
		for (const auto& [folder, count] : folders)
		{
			if (folder == project)
			{
				channels += count;
				continue;
			}
			const std::optional<DiskSpace::Disk> disk = measure(folder);
			if (!disk)
				measured = false;
			else if (*disk == DiskSpace::Disk{})
				channels += count;
			else
				uses.push_back({folder, *disk, count});
		}
		if (channels > 0 || (measured && uses.empty()))
		{
			if (const std::optional<DiskSpace::Disk> disk = measure(project))
				uses.insert(uses.begin(), {project, *disk, channels});
			else
				measured = false;
		}
		if (!measured)
			return std::nullopt;
		return firstFull(uses);
	}
}
