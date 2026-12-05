// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace gnubase::engine
{
	class JobContext;

	// Job-thread ownership of a queue's staged files and exclusive unique-name reservations. Existing overwrite
	// destinations stay intact until every entry finishes. No document or audio-thread access.
	class MixdownFiles
	{
	public:
		MixdownFiles() = default;
		~MixdownFiles();
		MixdownFiles(const MixdownFiles&) = delete;
		MixdownFiles& operator=(const MixdownFiles&) = delete;

		void stage(const std::filesystem::path& target, const std::filesystem::path& ready, bool created);
		bool contains(const std::filesystem::path& target) const;
		void publish(JobContext& job);
		void discard() noexcept;

	private:
		struct File
		{
			std::filesystem::path target;
			std::filesystem::path ready;
			std::filesystem::path backup;
			std::string key;
			bool created = false;
			bool replaced = false;
			bool backedUp = false;
		};
		std::vector<File> m_files;
	};
}
