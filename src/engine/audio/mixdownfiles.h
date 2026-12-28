// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/jobs/jobs.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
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

	// The progress of one of several works that a job runs one after the other: an equal share each, with prefix
	// before what the work says it does.
	class SerialProgress : public JobContext
	{
	public:
		SerialProgress(JobContext& parent, size_t index, size_t count, std::string prefix)
			: m_parent(parent), m_index(index), m_count(count), m_prefix(std::move(prefix))
		{
		}
		bool cancelled() const override { return m_parent.cancelled(); }
		void progress(double fraction, const std::string& detail) override
		{
			m_parent.progress(
				(static_cast<double>(m_index) + fraction) / static_cast<double>(m_count), m_prefix + detail);
		}
		Json command(std::string name, Json parameters) override
		{
			return m_parent.command(std::move(name), std::move(parameters));
		}
		void missingFile(const std::string& path) override { m_parent.missingFile(path); }

	private:
		JobContext& m_parent;
		size_t m_index;
		size_t m_count;
		std::string m_prefix;
	};
}
