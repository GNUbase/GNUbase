// SPDX-License-Identifier: GPL-3.0-or-later
// Serial export queue jobs (#115, reference manual pp. 1490-1494).
#include "engine/audio/audioengine.h"

#include "engine/audio/mixdownfiles.h"
#include "engine/engine.h"
#include "engine/media/backup.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace fs = std::filesystem;

	MixdownFiles::~MixdownFiles()
	{
		discard();
	}

	bool MixdownFiles::contains(const fs::path& target) const
	{
		const auto key = foldedName(fs::weakly_canonical(target));
		return std::any_of(m_files.begin(), m_files.end(),
			[&](const File& file)
			{
				std::error_code error;
				return file.key == key || fs::equivalent(file.target, target, error);
			});
	}

	void MixdownFiles::stage(const fs::path& target, const fs::path& ready, bool created)
	{
		if (contains(target))
			throw CommandError("export queue entries target the same overwrite file: " + target.u8string());
		m_files.push_back({target, ready, {}, foldedName(fs::weakly_canonical(target)), created, false, false});
	}

	void MixdownFiles::discard() noexcept
	{
		for (auto file = m_files.rbegin(); file != m_files.rend(); ++file)
		{
			std::error_code error;
			if (file->replaced || file->backedUp)
			{
				fs::remove(file->target, error);
				if (file->backedUp)
					fs::rename(file->backup, file->target, error);
				// If restoration failed, retain the original's backup rather than deleting the only copy.
			}
			else if (file->created)
			{
				fs::remove(file->target, error);
			}
			if (!file->backedUp || !error)
				fs::remove(file->backup, error);
			fs::remove(file->ready, error);
		}
		m_files.clear();
	}

	void MixdownFiles::publish(JobContext& job)
	{
		for (File& file : m_files)
		{
			job.checkCancelled();
			std::error_code error;
			const auto status = fs::symlink_status(file.target, error);
			if (error && error != std::errc::no_such_file_or_directory)
				throw fs::filesystem_error("can't inspect the export destination", file.target, error);
			if (fs::exists(status) && !fs::is_regular_file(status))
				throw CommandError("the export destination is not a regular file: " + file.target.u8string());
			if (!file.created && fs::exists(status))
			{
				file.backup = createFreeFile(
					file.target.parent_path(), fs::u8path(file.target.filename().u8string() + ".before-export"));
			}
		}
		job.checkCancelled();
		// Publication is the commit boundary: cancellation before it leaves every original intact, and no further
		// checks can turn a committed export into a cancelled job. discard rolls back a failed rename.
		for (File& file : m_files)
		{
			if (!file.backup.empty())
			{
				fs::rename(file.target, file.backup);
				file.backedUp = true;
			}
			fs::remove(file.target);
			file.replaced = true;
			fs::rename(file.ready, file.target);
		}
		for (const File& file : m_files)
		{
			std::error_code error;
			if (!file.backup.empty())
				fs::permissions(file.backup, fs::perms::owner_write, fs::perm_options::add, error);
			fs::remove(file.backup, error);
		}
		m_files.clear();
	}

	namespace
	{
		class QueueProgress : public JobContext
		{
		public:
			QueueProgress(JobContext& parent, size_t index, size_t count, const std::string& name)
				: m_parent(parent), m_index(index), m_count(count),
				  m_prefix("Job " + std::to_string(index + 1) + "/" + std::to_string(count) + " (" +
					  std::to_string(count - index - 1) + " remaining) - " + name + ": ")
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

		private:
			JobContext& m_parent;
			size_t m_index;
			size_t m_count;
			std::string m_prefix;
		};
	}

	void AudioEngine::registerQueueCommands(Engine& engine)
	{
		engine.registerCommand(
			{"mixdown.queueExport", 1,
				"Starts the project's saved export queue as one cancellable job (reference manual pp. 1490-1494). "
				"Validates every entry before starting and captures the starting project audio and definitions. "
				"Ranges preserve their time after project sample rate changes; output rates stay as saved. Entries "
				"render serially as mixdown.export does, each skipping its path's latency. job.progress reports equal "
				"shares per entry and detail with position, remaining "
				"entries, output name and render phase/channel. The completed result is {entries:[{index,files}]}, "
				"with zero-based starting indices and mixdown.export file results. Cancellation or failure cleans "
				"the whole queue's staging and unique reservations without clearing the saved definitions. Existing "
				"overwrite files stay until final publication, which completes without further cancellation checks. "
				"No changes to musical undo, project revision, live graph or transport. An empty queue is refused.",
				CommandInfo{}.parameters,
				{{"type", "object"}, {"properties", {{"job", Jobs::schema()}}}, {"required", {"job"}}}, false},
			[this, &engine](CommandContext& context)
			{
				const Json entries = context.call("mixdown.queueGet").at("entries");
				if (entries.empty())
					throw CommandError("the export queue is empty");
				const Json project = context.call("project.get");
				const double rate = project.at("sampleRate").get<double>();
				const auto files = std::make_shared<MixdownFiles>();
				std::vector<Jobs::Work> work;
				std::vector<std::string> names;
				for (const Json& entry : entries)
				{
					Json settings = entry.at("settings");
					for (const char* key : {"start", "end"})
					{
						const double position =
							settings.at(key).get<double>() * rate / entry.at("projectSampleRate").get<double>();
						if (!std::isfinite(position) || position > static_cast<double>(time::g_maxPosition))
							throw CommandError("the saved export range exceeds the project's sample position limit");
						settings[key] = std::llround(position);
					}
					settings["leadIn"] = true; // as mixdown.export
					names.push_back(settings.at("name").get<std::string>());
					work.push_back(mixdownWork(settings, project, false, files));
				}
				return engine.startJob("mixdown.queueExport",
					[work = std::move(work), names = std::move(names), files](JobContext& job)
					{
						try
						{
							Json results = Json::array();
							for (size_t i = 0; i < work.size(); ++i)
							{
								job.checkCancelled();
								QueueProgress progress(job, i, work.size(), names[i]);
								progress.progress(0.0, "Starting");
								Json result = work[i](progress);
								results.push_back({{"index", i}, {"files", std::move(result.at("files"))}});
								progress.progress(1.0, "Completed");
							}
							files->publish(job);
							return Json{{"entries", std::move(results)}};
						}
						catch (...)
						{
							files->discard(); // before job.finished, even while the work closures still own the batch
							throw;
						}
					});
			});
	}
}
