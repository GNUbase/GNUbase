// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace gnubase::engine
{
	// The space available on the disk a folder lies on, measured on a thread of its own (#645): a slow or unreachable
	// folder, such as one on a network drive, holds up that thread, not the caller. The thread shares its state with
	// the DiskSpace, which neither waits for it when it goes nor starts another while one measures.
	class DiskSpace
	{
	public:
		struct Disk // the default one if it can't be read
		{
			uintmax_t available = 0; // bytes
			uint64_t id = 0;         // the same for all folders on the disk (files::FileIdentity::device), or 0

			bool operator==(const Disk& other) const { return available == other.available && id == other.id; }
		};
		// The folder's disk. By default that of the nearest folder above it that is there: a record folder may not be
		// there yet.
		using Measure = std::function<Disk(const std::filesystem::path& folder)>;
		explicit DiskSpace(Measure measure = diskOf);

		// Starts a measurement of the folder unless one runs. While the folder has no measurement yet, waits for it up
		// to wait. Then the folder's latest measurement, or nullopt if it has none yet.
		std::optional<Disk> measure(const std::filesystem::path& folder, std::chrono::milliseconds wait);

		static Disk diskOf(const std::filesystem::path& folder);

	private:
		struct State
		{
			std::mutex mutex;
			std::condition_variable measured;
			bool running = false;
			uint64_t count = 0; // measurements ended
			std::filesystem::path folder;
			Disk disk; // of folder
		};
		Measure m_measure;
		std::shared_ptr<State> m_state = std::make_shared<State>();
	};

	// What recordings fill a disk with: the channels that record into a folder on it.
	struct DiskUse
	{
		std::filesystem::path folder;
		DiskSpace::Disk disk;
		int channels = 0;
	};

	// The disk that is full first (reference manual p. 356), with the first of its folders and the channels of all of
	// them, as they fill it together. There must be a use.
	DiskUse firstFull(const std::vector<DiskUse>& uses);

	// The same for the channels that record into each folder, or nullopt while measure has no measurement of a folder
	// that counts. The channels of a folder whose disk can't be read, such as one on a drive that isn't connected,
	// count to the project's folder, as they record there then; without any channels it is the project's disk.
	std::optional<DiskUse> firstFull(const std::map<std::filesystem::path, int>& folders,
		const std::filesystem::path& project,
		const std::function<std::optional<DiskSpace::Disk>(const std::filesystem::path& folder)>& measure);
}
