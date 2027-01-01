// SPDX-License-Identifier: GPL-3.0-or-later
// Serial export queue jobs (#115, reference manual pp. 1490-1494).
#include "engine/audio/audioengine.h"

#include "engine/audio/mixdownfiles.h"
#include "engine/engine.h"
#include "engine/media/backup.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>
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

	void AudioEngine::registerQueueCommands(Engine& engine)
	{
		engine.registerCommand(
			{"mixdown.queueExport", 1,
				"Starts the project's saved export queue as one cancellable job (reference manual pp. 1490-1494). "
				"Validates every entry before starting and captures the starting project audio and definitions. "
				"Ranges preserve their time after project sample rate changes; output rates stay as saved. Entries "
				"render serially as mixdown.export does, each skipping its path's latency. Their files follow the open "
				"editors' soloEditor and soloInstrument (editor.set) as they are when the queue's export starts, not "
				"when an entry was added. job.progress reports equal "
				"shares per entry and detail with position, remaining "
				"entries, output name and render phase/channel. The completed result is {entries:[{index,files}]}, "
				"with zero-based starting indices and mixdown.export file results. Cancellation or failure cleans "
				"the whole queue's staging and unique reservations without clearing the saved definitions. Existing "
				"overwrite files stay until final publication, which completes without further cancellation checks. "
				"Then each entry's afterExport runs, in order: insertToPool and createAudioTrack add an undo step for "
				"each entry that has them, and its result also has their ids (media, clips, and tracks and events), or "
				"with createNewProject project, the new project's file. Nothing else changes the project, its undo "
				"steps or revision, the live graph or the transport. An empty queue is refused, and so is one with "
				"entries whose conflicts are ask if a file of theirs exists already, unless conflicts says "
				"what to do with them (see mixdown.conflicts): unique adds a number to a name that is taken, overwrite "
				"replaces the file.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {"conflicts":
					{"type": "string", "enum": ["unique", "overwrite"]}}})"),
				{{"type", "object"}, {"properties", {{"job", Jobs::schema()}}}, {"required", {"job"}}}, false},
			[this, &engine](CommandContext& context)
			{
				const Json entries = context.call("mixdown.queueGet").at("entries");
				if (entries.empty())
					throw CommandError("the export queue is empty");
				const Json project = context.call("project.get");
				const double rate = project.at("sampleRate").get<double>();
				const auto files = std::make_shared<MixdownFiles>();
				std::shared_ptr<const Project> document; // the entries share it
				std::vector<Jobs::Work> work;
				std::vector<std::function<void(JobContext&, Json&)>> after;
				std::vector<std::string> names;
				for (const Json& entry : entries)
				{
					Json settings = entry.at("settings");
					for (const char* key : {"start", "end"})
					{
						if (!settings.contains(key))
							continue; // cycle markers or arranger chains
						const double position =
							settings.at(key).get<double>() * rate / entry.at("projectSampleRate").get<double>();
						if (!std::isfinite(position) || position > static_cast<double>(time::g_maxPosition))
							throw CommandError("the saved export range exceeds the project's sample position limit");
						settings[key] = std::llround(position);
					}
					names.push_back(settings.at("name").get<std::string>());
					if (settings.at("conflicts") == "ask")
						settings["conflicts"] = context.parameters().value("conflicts", std::string("ask"));
					work.push_back(exportWork(settings, project, document, files));
					after.push_back(afterExport(settings, project, context));
				}
				return engine.startJob("mixdown.queueExport",
					[work = std::move(work), after = std::move(after), names = std::move(names), files](JobContext& job)
					{
						try
						{
							Json results = Json::array();
							for (size_t i = 0; i < work.size(); ++i)
							{
								job.checkCancelled();
								SerialProgress progress(job, i, work.size(),
									"Job " + std::to_string(i + 1) + "/" + std::to_string(work.size()) + " (" +
										std::to_string(work.size() - i - 1) + " remaining) - " + names[i] + ": ");
								progress.progress(0.0, "Starting");
								Json result = work[i](progress);
								results.push_back({{"index", i}, {"files", std::move(result.at("files"))}});
								progress.progress(1.0, "Completed");
							}
							files->publish(job);
							for (size_t i = 0; i < after.size(); ++i)
								after[i](job, results[i]);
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
