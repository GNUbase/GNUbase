// SPDX-License-Identifier: GPL-3.0-or-later
// Project handling (#77, docs/features/project-files.md): what happens around saving and opening projects, besides
// project.save, project.load and project.new in projectmodel.cpp: save new version, revert, auto save, the recent
// projects and the project templates. None of these commands is an undo step.
#include "engine/audiofile/audiofile.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/projectmodel.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "engine/settings/store.h"
#include "platform/files.h"
#include "platform/log.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		namespace fs = std::filesystem;

		constexpr const char* g_extension = ".dawproject";
		constexpr const char* g_autoSaves = "Auto Saves";        // in the project folder, or the settings folder
		constexpr const char* g_templates = "Project Templates"; // in the settings folder
		constexpr const char* g_trackPresets = "Track Presets";  // in the settings folder, with their samples
		constexpr const char* g_recentKey = "project.recent";
		constexpr size_t g_recentCount = 10;
		constexpr double g_previewSeconds = 5.0;                        // a project preview's (reference manual p. 132)
		constexpr auto g_closingPreviewWait = std::chrono::seconds(30); // how long project.close waits for one

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		// What a job's work gets that the command thread runs itself, as project.close does: it gives up in time, such
		// as when another render has the external hardware.
		class WaitingJob final : public JobContext
		{
		public:
			bool cancelled() const override
			{
				if (std::chrono::steady_clock::now() > m_deadline)
					throw CommandError("the preview through external hardware took too long");
				return false;
			}
			void progress(double /*fraction*/, const std::string& /*detail*/) override {}
			Json command(std::string name, Json /*parameters*/) override
			{
				throw CommandError(name + " can't run while the command thread waits");
			}
			void missingFile(const std::string& /*path*/) override {}

		private:
			std::chrono::steady_clock::time_point m_deadline = std::chrono::steady_clock::now() + g_closingPreviewWait;
		};

		// The preview that a render through external hardware wrote.
		PreviewAudio readPreview(const std::string& path)
		{
			try
			{
				const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
				PreviewAudio audio;
				audio.sampleRate = reader->info().sampleRate;
				audio.channels = reader->info().channels;
				audio.samples.resize(static_cast<size_t>(reader->info().frames) * static_cast<size_t>(audio.channels));
				const size_t frames = reader->read(audio.samples.data(), static_cast<size_t>(reader->info().frames));
				audio.samples.resize(frames * static_cast<size_t>(audio.channels));
				return audio;
			}
			catch (const AudioFileError& error)
			{
				throw CommandError(std::string("can't read the preview: ") + error.what());
			}
		}

		const settings::Format& recentFormat()
		{
			static const settings::Format format{"recent-projects", 1,
				{{g_recentKey, "The project files saved or opened last, the newest first.",
					Json{{"type", "array"}, {"items", {{"type", "string"}}}}, Json::array()}},
				{}};
			return format;
		}

		// When file was last written, in seconds since 1970 (UTC), as the start screen's Sorting Options sort by; 0 if
		// that can't be read.
		std::int64_t modifiedSeconds(const fs::path& file)
		{
			std::error_code error;
			const fs::file_time_type written = fs::last_write_time(file, error);
			if (error)
				return 0;
			const auto time = std::chrono::system_clock::now() +
				std::chrono::duration_cast<std::chrono::system_clock::duration>(
					written - fs::file_time_type::clock::now());
			return std::chrono::duration_cast<std::chrono::seconds>(time.time_since_epoch()).count();
		}

		// A number with at least two digits, as versions and auto saves are numbered: 01, 02, ... 100.
		std::string numbered(const std::string& name, int number)
		{
			const std::string digits = std::to_string(number);
			return name + (digits.size() < 2 ? "-0" : "-") + digits;
		}

		// The next version of a project file: the same name (projectFileStem) with the next number after the highest
		// one of that name in its folder and its own, "Song-01.dawproject" for "Song.dawproject" and
		// "Song.dawproject.", and "Song v2.1-01.dawproject" for a file "Song v2.1" that project.save saved as named.
		// Versions count whatever case their name and extension are in, so that the next one doesn't overwrite one of
		// them where case doesn't tell files apart. As foldedName only knows ASCII letters, a number whose file the
		// file system says is there all the same is skipped: on Windows and macOS "Übung-01" is "übung-01", which the
		// scan doesn't count for "Übung".
		fs::path nextVersion(const fs::path& file)
		{
			static const std::regex version(R"((.*)-(\d{1,9}))"); // longer numbers aren't versions
			std::string name = projectFileStem(file);
			int highest = 0;
			std::smatch match;
			if (std::regex_match(name, match, version))
			{
				highest = std::stoi(match[2].str());
				name = match[1].str();
			}
			const std::string key = foldedName(fs::u8path(name));
			std::error_code error;
			for (const fs::directory_entry& entry : fs::directory_iterator(file.parent_path(), error))
			{
				const std::string other = entry.path().stem().u8string();
				if (foldedName(entry.path().extension()) == g_extension && std::regex_match(other, match, version) &&
					foldedName(fs::u8path(match[1].str())) == key)
					highest = std::max(highest, std::stoi(match[2].str()));
			}
			for (int number = highest + 1;; ++number)
			{
				const fs::path next = file.parent_path() / fs::u8path(numbered(name, number) + g_extension);
				if (!fs::exists(next, error)) // also if it can't tell: saving then fails or saves there
					return next;
			}
		}

		// Where the next auto save of a project named name goes: the first of name-01.bak to name-<count>.bak that
		// doesn't exist, or else the oldest of them.
		fs::path nextAutoSave(const fs::path& folder, const std::string& name, int count)
		{
			fs::path oldest;
			std::optional<fs::file_time_type> oldestTime;
			for (int number = 1; number <= count; ++number)
			{
				const fs::path file = folder / fs::u8path(numbered(name, number) + ".bak");
				std::error_code error;
				const fs::file_time_type time = fs::last_write_time(file, error);
				if (error)
					return file; // there is none
				if (!oldestTime || time < *oldestTime)
				{
					oldest = file;
					oldestTime = time;
				}
			}
			return oldest;
		}

		// How long the settings folder's Auto Saves keeps the auto saves of untitled projects that weren't saved as a
		// file: until a week after they were written (#2142).
		constexpr std::chrono::hours g_untitledAutoSaveAge{24 * 7};

		// The .bak files in folder whose name starts with prefix, in any case: each with the rest of its name, in lower
		// case.
		std::vector<std::pair<fs::path, std::string>> autoSavesOf(const fs::path& folder, const std::string& prefix)
		{
			const std::string key = foldedName(fs::u8path(prefix));
			std::vector<std::pair<fs::path, std::string>> files;
			std::error_code error;
			for (const fs::directory_entry& entry : fs::directory_iterator(folder, error))
				if (const std::string stem = foldedName(entry.path().stem());
					foldedName(entry.path().extension()) == ".bak" && stem.compare(0, key.size(), key) == 0)
					files.emplace_back(entry.path(), stem.substr(key.size()));
			return files;
		}

		// Deletes the auto saves of the series name ("Untitled1-01.bak" and on) in folder.
		void removeSeries(const fs::path& folder, const std::string& name)
		{
			static const std::regex number(R"(-\d{1,9})");
			for (const auto& [file, rest] : autoSavesOf(folder, name))
				if (std::regex_match(rest, number))
				{
					std::error_code error;
					fs::remove(file, error);
				}
		}

		// The first series of auto saves of untitled projects named name that folder doesn't have yet: name1, then
		// name2 and so on, as the reference numbers unsaved projects (UntitledX-xx, manual pp. 134, 1608), whatever
		// case the files are written in, so that one untitled project doesn't overwrite another one's auto saves
		// (#635). Auto saves there older than g_untitledAutoSaveAge go first, whatever their name (#2142).
		std::string freeSeries(const fs::path& folder, const std::string& name)
		{
			const fs::file_time_type now = fs::file_time_type::clock::now();
			for (const auto& [file, rest] : autoSavesOf(folder, ""))
			{
				std::error_code error;
				if (const fs::file_time_type written = fs::last_write_time(file, error);
					!error && now - written > g_untitledAutoSaveAge)
					fs::remove(file, error);
			}
			static const std::regex series(R"((\d{1,9})-\d{1,9})");
			std::set<int> taken;
			for (const auto& [file, rest] : autoSavesOf(folder, name))
				if (std::smatch match; std::regex_match(rest, match, series))
					taken.insert(std::stoi(match[1].str()));
			int number = 1;
			while (taken.count(number) != 0)
				++number;
			return name + std::to_string(number);
		}

		// Whether a file is an auto save: a .bak in a folder Auto Saves, however the path writes them.
		bool isAutoSave(const fs::path& file)
		{
			const fs::path path = file.lexically_normal();
			return foldedName(path.extension()) == ".bak" &&
				foldedName(path.parent_path().filename()) == foldedName(fs::u8path(g_autoSaves));
		}

		// The project file that an auto save was made of: the file next to its folder Auto Saves named as the auto save
		// without its number, "Song.dawproject" for "Auto Saves/Song-03.bak". Empty for an auto save of an untitled
		// project, in the settings folder's Auto Saves, and for one without a number (#635).
		std::string projectFileOf(const fs::path& autoSave, const fs::path& settingsDirectory)
		{
			static const std::regex numbered(R"((.+)-\d{1,9})");
			const fs::path file = autoSave.lexically_normal();
			const fs::path folder = file.parent_path().parent_path();
			const std::string stem = file.stem().u8string();
			std::smatch match;
			std::error_code error;
			if ((!settingsDirectory.empty() && fs::equivalent(folder, settingsDirectory, error)) ||
				!std::regex_match(stem, match, numbered))
				return {};
			return (folder / fs::u8path(match[1].str() + g_extension)).u8string();
		}

		// Why an auto save to file failed, whichever file it went to: the error without the file, which the errors of
		// saving name, also as part of the temporary file next to it, and which changes as auto saves take turns.
		std::string failureReason(std::string error, const fs::path& file)
		{
			const std::string name = file.u8string();
			const std::string placeholder = "<auto save>";
			for (size_t at = error.find(name); at != std::string::npos; at = error.find(name, at + placeholder.size()))
				error.replace(at, name.size(), placeholder);
			return error;
		}

		Json userSetting(CommandContext& context, const char* key)
		{
			return context.call("settings.get", {{"key", key}}).at("value");
		}

		// The media and freeze files that project uses.
		std::vector<std::string> usedFiles(const Project& project)
		{
			std::vector<std::string> files;
			files.reserve(project.media.size() + project.trackById.size());
			for (const auto& [id, media] : project.media)
				files.push_back(media.path);
			for (const auto& [id, track] : project.trackById)
				if (track.frozen)
					files.push_back(track.frozen->path);
			return files;
		}

		std::vector<std::string> missingFiles(std::vector<std::string> files)
		{
			files.erase(std::remove_if(files.begin(), files.end(),
							[](const std::string& path)
							{
								std::error_code error;
								return fs::is_regular_file(fs::u8path(path), error);
							}),
				files.end());
			return files;
		}

		// Whether file is there and a project file with copies of its media in it.
		bool embedsMedia(const fs::path& file)
		{
			std::error_code error;
			if (!fs::is_regular_file(file, error))
				return false;
			try
			{
				return dawProjectEmbedsMedia(file.u8string());
			}
			catch (const DawProjectError&)
			{
				return false;
			}
		}

		// Whether a media file, freeze file or track picture that project uses is missing: saving the project then
		// leaves out what its file has embedded of it.
		bool missesFiles(const Project& project)
		{
			std::vector<std::string> files = usedFiles(project);
			for (const auto& [id, track] : project.trackById)
				if (!track.picture.empty())
					files.push_back(track.picture);
			return !missingFiles(std::move(files)).empty();
		}

		// The files that exist among paths, by what tells whether two paths are the same file.
		std::set<files::FileIdentity> identities(const std::vector<std::string>& paths)
		{
			std::set<files::FileIdentity> found;
			for (const std::string& path : paths)
				if (const auto identity = files::fileIdentity(fs::u8path(path)))
					found.insert(*identity);
			return found;
		}
	}

	std::vector<std::string> ProjectModel::newFiles() const
	{
		std::vector<std::string> created;
		const fs::path audio = mediaFolder();
		if (audio.empty())
			return created;
		const fs::path freeze = audio.parent_path() / "Freeze";
		for (const std::string& path : m_newFiles)
		{
			const fs::path file = fs::u8path(path);
			std::error_code error;
			if ((isInside(path, audio) || isInside(path, freeze)) && fs::is_regular_file(file, error) &&
				m_keptFiles.count(fileKey(file)) == 0)
				created.push_back(path);
		}
		return created;
	}

	std::vector<std::string> ProjectModel::chosenNewFiles(const Json& parameters) const
	{
		std::vector<std::string> chosen;
		if (!parameters.value("deleteNewFiles", false))
			return chosen;
		chosen = newFiles();
		if (parameters.contains("files"))
		{
			std::set<std::string> shown;
			for (const Json& file : parameters.at("files"))
				shown.insert(fileKey(fs::u8path(file.get<std::string>())));
			chosen.erase(std::remove_if(chosen.begin(), chosen.end(),
							 [&shown](const std::string& path) { return shown.count(fileKey(fs::u8path(path))) == 0; }),
				chosen.end());
		}
		return chosen;
	}

	Json ProjectModel::deleteNewFiles(const std::vector<std::string>& files) const
	{
		Json deleted = Json::array();
		Json failed = Json::array();
		// Never one that the project now open uses, whatever wrote its file since this run saved it.
		const std::set<files::FileIdentity> used = identities(usedFiles(m_project));
		for (const std::string& name : files)
		{
			// One that had the saved name of a renamed file made way for it.
			const auto moved = m_movedAside.find(name);
			const std::string& path = moved != m_movedAside.end() ? moved->second : name;
			const fs::path file = fs::u8path(path);
			if (const auto identity = files::fileIdentity(file); !identity || used.count(*identity) != 0)
				continue;
			std::error_code error;
			if (!fs::remove(file, error))
			{
				failed.push_back(path);
				continue;
			}
			deleted.push_back(path);
			fs::remove(fs::u8path(path + ".gbpeaks"), error); // its peak file goes with it
		}
		return Json{{"deleted", std::move(deleted)}, {"failed", std::move(failed)}};
	}

	fs::path ProjectModel::projectFolder() const
	{
		return m_file.empty() ? m_newFolder : fs::u8path(m_file).parent_path();
	}

	fs::path ProjectModel::mediaFolder() const
	{
		const fs::path folder = projectFolder();
		return folder.empty() ? folder : folder / "Audio";
	}

	fs::path ProjectModel::writeFolder() const
	{
		const fs::path folder = mediaFolder();
		return folder.empty() ? unsavedMediaFolder(m_settingsDirectory) : folder;
	}

	fs::path ProjectModel::recordFolder(const Track& track) const
	{
		fs::path folder = fs::u8path(track.recordFolder).lexically_normal();
		if (folder.empty() || folder.is_absolute())
			return folder;
		const fs::path project = projectFolder();
		if (project.empty() || files::isForeignPath(folder) || *folder.begin() == fs::path(".."))
			return {};
		return (project / folder).lexically_normal();
	}

	void ProjectModel::noteNewFiles(const ProjectChange& change, bool internal)
	{
		const auto note = [this, internal](const std::string& path)
		{
			// A file written before the save or open comes in new only with a step the engine posted itself, which
			// brings in what a job or the recorder wrote.
			if (takeWrittenFile(fs::u8path(path), internal))
				m_newFiles.insert(path);
		};
		for (const ObjectChange<MediaFile>& media : change.media)
			if (media.after)
				note(media.after->path);
		for (const ObjectChange<Track>& track : change.tracks)
			if (track.after && track.after->frozen)
				note(track.after->frozen->path);
	}

	void ProjectModel::resetNewFiles()
	{
		m_newFiles.clear();
		ageWrittenFiles(); // so that the user can't bring in an export made before as a new file
		m_keptFiles.clear();
		keepUsedFiles(); // also the missing ones, whose names a new file could take
	}

	void ProjectModel::keepUsedFiles(const Project& project)
	{
		keepFiles(usedFiles(project));
	}

	void ProjectModel::keepFiles(const std::vector<std::string>& files)
	{
		for (const std::string& path : files)
			m_keptFiles.insert(fileKey(fs::u8path(path)));
	}

	std::vector<std::string> ProjectModel::usedFilePaths() const
	{
		return usedFiles(m_project);
	}

	std::vector<MediaCopy> ProjectModel::mediaIn(const fs::path& folder) const
	{
		std::vector<MediaCopy> found;
		if (folder.empty())
			return found;
		const std::set<ObjectId> superseded = m_project.supersededMedia();
		for (const auto& [id, media] : m_project.media)
			if (superseded.count(id) == 0 && isInside(media.path, folder))
				found.push_back({id, media.path, {}, {}});
		addFreezeCopies(m_project, folder, true, found);
		addPictureCopies(m_project, folder, true, found);
		return found;
	}

	std::vector<MediaCopy> ProjectModel::mediaInNewFolder(const std::string& file) const
	{
		const fs::path folder = fs::u8path(file).parent_path();
		std::error_code error;
		if (m_newFolder.empty() || fs::equivalent(folder, m_newFolder, error))
			return {};
		std::vector<MediaCopy> found = mediaIn(m_newFolder);
		// The file's folder may be inside the one the project was made in.
		found.erase(std::remove_if(found.begin(), found.end(),
						[&folder](const MediaCopy& media) { return isInside(media.from, folder); }),
			found.end());
		return found;
	}

	std::vector<MediaCopy> ProjectModel::mediaToGather(const std::string& file, bool embedMedia) const
	{
		std::vector<MediaCopy> gathered = mediaInNewFolder(file);
		const auto gather = [&](const fs::path& from)
		{
			if (isInside(file, from)) // not from a project folder inside that folder
				return;
			std::vector<MediaCopy> found = mediaIn(from);
			std::move(found.begin(), found.end(), std::back_inserter(gathered));
		};
		gather(unsavedMediaFolder(m_settingsDirectory));
		if (!embedMedia && !m_settingsDirectory.empty())
			gather(m_settingsDirectory / g_trackPresets);
		return gathered;
	}

	Json ProjectModel::startGathering(Jobs& jobs, bool embedMedia)
	{
		// As media.prepareArchive copies them, once: a save while the copies run starts none (the next one copies
		// what is left).
		if (jobs.runs("project.save"))
			return nullptr;
		std::vector<MediaCopy> gathered = mediaToGather(m_file, embedMedia);
		if (gathered.empty())
			return nullptr;
		return startMediaCopy(jobs, "project.save", std::move(gathered), mediaFolder(),
			"Copy recordings into the project", m_openedRevision, !embedMedia);
	}

	std::vector<std::string> ProjectModel::writeProject(const std::string& path, bool embedMedia,
		std::vector<ObjectId>& outdated, std::string& original, CommandContext& context)
	{
		DawProjectSaveOptions options;
		options.embedMedia = embedMedia;
		options.preview = m_preview;
		const std::string file = fs::absolute(fs::u8path(path)).u8string();
		const bool gathers = !embedMedia && !mediaToGather(file, embedMedia).empty();
		const bool dropsCopies = !embedMedia && embedsMedia(fs::u8path(file));
		std::vector<std::string> missing;
		std::optional<Project> written;
		try
		{
			original = keepUnreadFile(fs::u8path(file));
			Project project = asSaved(&outdated);
			missing = saveDawProject(project, path, options);
			if (gathers)
				written = std::move(project);
		}
		catch (const std::exception& error)
		{
			// The file is as it was, so its copy goes again.
			std::error_code ignored;
			if (!original.empty())
				fs::remove(fs::u8path(original), ignored);
			throw CommandError(error.what());
		}
		// The copies in the file that this replaces may have been the last ones of missing files (#1567).
		if (dropsCopies)
			missing = missingFiles(usedFiles(m_project));
		saved(file, outdated, context);
		// Once a save leaves nothing in the folder that the project was made in, later saves elsewhere refer to the
		// media there, as those of a project that was opened do.
		if (mediaInNewFolder(file).empty())
			m_newFolder.clear();
		m_ungathered.reset();
		if (written)
		{
			std::error_code error;
			const fs::file_time_type time = fs::last_write_time(fs::u8path(m_file), error);
			if (!error)
				m_ungathered = UngatheredSave{
					std::move(*written), std::move(options), m_file, time, m_openedRevision, m_savedRevision};
		}
		return missing;
	}

	bool ProjectModel::saveCopies(const Json& files, uint64_t project, CommandContext& context)
	{
		std::error_code error;
		if (!m_ungathered || m_ungathered->opened != project ||
			fs::last_write_time(fs::u8path(m_ungathered->file), error) != m_ungathered->written || error)
			return false;
		UngatheredSave save = std::move(*m_ungathered);
		m_ungathered.reset();
		std::map<std::string, std::string> copies;
		for (const Json& file : files)
			copies[file.at("from").get<std::string>()] = file.at("to").get<std::string>();
		const auto point = [&copies](std::string& path)
		{
			if (const auto copy = copies.find(path); copy != copies.end())
				path = copy->second;
		};
		for (auto& [id, media] : save.project.media)
			point(media.path);
		for (auto& [id, track] : save.project.trackById)
		{
			if (track.frozen)
				point(track.frozen->path);
			point(track.picture);
		}
		try
		{
			saveDawProject(save.project, save.file, save.options);
		}
		catch (const std::exception& problem)
		{
			throw CommandError(problem.what());
		}
		if (m_openedRevision != project || m_file != save.file)
			return true; // another project is open
		keepUsedFiles(save.project);
		for (const auto& [from, to] : copies)
			m_newFiles.erase(to); // the file has it under this name, so a rename notes it for closing without saving
		// Without an edit since the save, only the step that points the project at the copies came, which the file has.
		// With outdated plugins, or one that changed its state since, the project stays modified.
		if (m_savedRevision == save.revision && m_revision == save.revision + 1)
			m_savedRevision = m_autoSavedRevision = m_revision;
		context.emit("project.saved", {{"file", m_file}});
		return true;
	}

	std::string ProjectModel::keepUnreadFile(const fs::path& target) const
	{
		const fs::path file = fs::u8path(m_file);
		std::error_code error;
		if (!m_fileUnread || !fs::equivalent(target, file, error))
			return {};
		const fs::path copy =
			createFreeFile(file.parent_path(), fs::u8path(projectFileStem(file) + " original" + g_extension));
		if (!fs::copy_file(file, copy, fs::copy_options::overwrite_existing, error))
		{
			std::error_code ignored;
			fs::remove(copy, ignored);
			throw std::runtime_error("can't keep a copy of " + m_file + ", whose GNUbase data couldn't be read, as " +
				copy.u8string() + ": " + error.message());
		}
		return copy.u8string();
	}

	void ProjectModel::opened(Project project, const std::string& file, CommandContext& context, const fs::path& folder,
		const std::vector<std::string>& warnings, bool unread)
	{
		if (!m_trackRenders.empty())
			throw CommandError("the project contains tracks being rendered");
		requireFileNamesRestorable(context);
		// An auto save opens untitled and unsaved, so that saving it neither overwrites the auto save nor makes Auto
		// Saves the project folder.
		const bool autoSave = isAutoSave(fs::u8path(file));
		deleteUnfrozenFiles(true, &project); // the project closes, but keeps what either project is frozen with
		restoreFileNames(&project);
		// The color the user last applied is the application's (reference manual p. 1621), not the project's.
		project.lastAppliedColor = std::move(m_project.lastAppliedColor);
		m_project = std::move(project);
		m_file = autoSave ? std::string() : file;
		m_newFolder = folder;
		m_autoSaveOf = autoSave ? projectFileOf(fs::u8path(file), m_settingsDirectory) : std::string();
		m_fileUnread = unread && !m_file.empty();
		m_loadWarnings = warnings;
		if (m_fileUnread && !m_loadWarnings.empty()) // keepUnreadFile
			m_loadWarnings.back() += " The next save first keeps a copy of the file as it is now.";
		m_preview.reset();
		m_autoSaveSeries.clear();
		m_history.clear();
		m_clipboard.reset();            // it holds the old project's track and clip ids
		m_laneClipboard.reset();        // so does this one
		m_automationClipboard.reset();  // so does this one
		m_pointClipboard.reset();       // and this one
		m_modulatorPresetSteps.clear(); // and where its modulators stand in their types' presets
		m_touchedParameters.clear();    // and the last touched parameters' ids
		m_automationPasses.clear();     // and its write passes
		m_pendingFaderWrites.clear();
		m_waitsForFaderWrites = false;
		m_announcedWriting.clear(); // which the reset ends without an announcement
		m_announcedDeltas = Json::array();
		m_selectionSoloActive = false; // and a selection solo playback's saved states
		m_selectionSoloBefore.clear();
		m_selectedTracks.clear(); // the old project's
		m_followedTracks.clear();
		m_waitingSelection.reset();
		m_pendingDefaultQuickControls.clear();
		// With where the project is now, as project.location has it, so that a listener knows it with the reset.
		context.emit("project.reset",
			{{"file", m_file.empty() ? Json() : Json(m_file)},
				{"folder", projectFolder().empty() ? Json() : Json(projectFolder().u8string())},
				{"autoSaveOf", m_autoSaveOf.empty() ? Json() : Json(m_autoSaveOf)}, {"warnings", m_loadWarnings}});
		if (m_restoreTransport)
			m_restoreTransport(m_project.transport.value_or(TransportState()));
		m_project.transport.reset();
		if (m_chordPadsOpened)
			m_chordPadsOpened(context);
		announceHistory(context);
		m_openedRevision = m_revision + 1; // the revision publish() makes, so that its snapshot is the new project's
		publish();
		announceAutomationValues(context);
		if (m_changeFollower)
			m_changeFollower(context);
		m_savedRevision = autoSave ? 0 : m_revision; // publish() made m_revision at least 1
		m_autoSavedRevision = m_revision;
		m_lastSave = m_clock->now();
		m_autoSaveFailure.reset();
		resetNewFiles();
		if (!m_file.empty() && remember(m_file))
			context.emit("project.recentChanged");
	}

	void ProjectModel::announceTitle(CommandContext& context)
	{
		std::pair<std::string, bool> title{backupName(), m_revision != m_savedRevision};
		if (title == m_announcedTitle)
			return;
		m_announcedTitle = std::move(title);
		context.emit("project.titleChanged", {{"name", m_announcedTitle.first}, {"modified", m_announcedTitle.second}});
	}

	void ProjectModel::saved(const std::string& file, const std::vector<ObjectId>& outdated, CommandContext& context)
	{
		// An untitled project's auto saves are done with once it is in a file, next to which it auto saves (#2142).
		if (!m_autoSaveSeries.empty())
			removeSeries(m_settingsDirectory / g_autoSaves, m_autoSaveSeries);
		m_file = file;
		m_fileUnread = false;
		m_loadWarnings.clear();
		m_autoSaveOf.clear();
		m_autoSaveSeries.clear();
		m_savedRevision = m_autoSavedRevision = outdated.empty() ? m_revision : 0;
		m_lastSave = m_clock->now();
		m_autoSaveFailure.reset(); // it may have moved to another folder
		resetNewFiles();
		m_savedFileNames.clear();
		context.emit("project.saved", {{"file", m_file}});
		if (remember(file))
			context.emit("project.recentChanged");
	}

	// Bookkeeping only: the project was saved or opened already, so a recent list that can't be written doesn't make
	// the command fail.
	bool ProjectModel::remember(const std::string& file)
	{
		try
		{
			m_recent->modify(g_recentKey,
				[&file](const Json& value)
				{
					Json files = Json::array({file});
					for (const Json& other : value)
						if (other != file && files.size() < g_recentCount)
							files.push_back(other);
					return files;
				});
			return true;
		}
		catch (const settings::SettingsError& error)
		{
			logging::warning("Cannot add {} to the recent projects: {}", file, error.what());
			return false;
		}
	}

	Project ProjectModel::loadTemplate(const std::string& name, std::vector<std::string>& warnings) const
	{
		const std::string problem = pathNameProblem(name); // a template saved before device names were refused opens
		require(problem.empty(), problem);
		const fs::path file = m_settingsDirectory / g_templates / fs::u8path(name + g_extension);
		std::error_code error;
		require(!m_settingsDirectory.empty() && fs::is_regular_file(file, error), "there is no template " + name);
		try
		{
			// Templates have no media of their own (project.saveTemplate), so nothing is extracted.
			Project project = loadDawProject(
				file.u8string(), (file.parent_path() / fs::u8path(name + " media")).u8string(), true, &warnings);
			project.lastExport.clear(); // its folder and name are those of the project the template was made from
			return project;
		}
		catch (const std::exception& problem)
		{
			throw CommandError(problem.what());
		}
	}

	void ProjectModel::registerProjectFileCommands(Engine& engine, Jobs& jobs)
	{
		m_settingsDirectory = engine.settingsDirectory();
		m_clock = &engine.clock();
		m_lastSave = m_clock->now();
		m_recent = std::make_shared<settings::Store>(recentFormat(), m_settingsDirectory);
		const Json stringSchema = {{"type", "string"}};
		const Json booleanSchema = {{"type", "boolean"}};
		const Json modifiedSchema = {{"type", "integer"}};
		// The template categories of project.saveTemplate (reference manual p. 127); empty for none.
		const Json categorySchema = {
			{"type", "string"}, {"enum", {"", "recording", "production", "scoring", "mastering", "more"}}};
		const Json fileResult = objectSchema({{"file", stringSchema}}, {"file"});
		Json saveJob = Jobs::schema();
		saveJob["type"] = {"object", "null"};
		const Json outdatedPlugins = {{"type", "array"}, {"items", {{"type", "integer"}}}};
		const Json embedMedia = {{"type", "boolean"},
			{"description", "Copy the media files into the file (the default), as project.save does."}};

		addControl(engine,
			{"project.saveNewVersion", 1,
				"Saves the project as a new version of its file and goes on with that: in the same folder, with the "
				"same name and the next number after the highest one there, \"Song-01.dawproject\" after "
				"\"Song.dawproject\", \"Song-03.dawproject\" after \"Song-02.dawproject\". The earlier versions stay "
				"as they are. Returns the new file and, as project.save, the media files that are missing, the "
				"outdatedPlugins, with which the project stays modified, and the job that copies media into the "
				"project folder. Fails for a project without a file: save it first.",
				objectSchema({{"embedMedia", embedMedia}}),
				objectSchema({{"file", stringSchema}, {"missing", {{"type", "array"}, {"items", stringSchema}}},
								 {"outdatedPlugins", outdatedPlugins}, {"job", saveJob}},
					{"file", "missing", "outdatedPlugins", "job"}),
				false},
			[this, &jobs](CommandContext& context)
			{
				require(!m_file.empty(), "the project has no file yet: save it with a path first");
				const fs::path file = nextVersion(fs::u8path(m_file));
				const bool embedMedia = context.parameters().value("embedMedia", true);
				std::vector<ObjectId> outdated;
				std::string original; // stays empty, as the version is a new file
				const std::vector<std::string> missing =
					writeProject(file.u8string(), embedMedia, outdated, original, context);
				return Json{{"file", m_file}, {"missing", missing}, {"outdatedPlugins", outdated},
					{"job", startGathering(jobs, embedMedia)}};
			});

		const Json fileList = {{"type", "array"}, {"items", stringSchema}};
		addControl(engine,
			{"project.saveCopies", 1,
				"Points the project file that the last project.save without embedMedia wrote at the copies that its "
				"job made in the project folder (files, each from and to), so that the file refers to them without "
				"another save; it stays as it was saved otherwise. Does nothing if the file was saved again or changed "
				"since "
				"(saved false). project is the project that was saved (project.revision's project). Posted by that job "
				"only.",
				objectSchema(
					{{"files",
						 {{"type", "array"},
							 {"items", objectSchema({{"from", stringSchema}, {"to", stringSchema}}, {"from", "to"})}}},
						{"project", {{"type", "integer"}}}},
					{"files", "project"}),
				objectSchema({{"saved", booleanSchema}}, {"saved"}), false},
			[this](CommandContext& context)
			{
				require(context.internal(), "only the job of a save can point its file at the copies");
				const Json& parameters = context.parameters();
				return Json{
					{"saved", saveCopies(parameters.at("files"), parameters.at("project").get<uint64_t>(), context)}};
			});

		addControl(engine,
			{"project.newFiles", 1,
				"The audio files recorded or created since the project was last saved or opened, which project.revert "
				"can delete: the files that GNUbase wrote into the Audio and Freeze folders of its project folder, "
				"such as recordings, renders, freeze files and the copies that conversions and imports make, and that "
				"came into the project since, also if they were removed or undone again, as an export made since and "
				"imported from where it is does. Not a file that something else made or that was there before the "
				"save, one that the saved project uses or one that a template saved since, a track archive exported "
				"since with copyMedia false (track.export), an OMF or AAF file exported since with embedMedia and "
				"copyMedia false (omfFile.export, aafFile.export) or a new project that arranger.flatten saved "
				"without embedMedia refers to. None for a project without a file or a project "
				"folder that project.new made it in, whose files project.close can delete.",
				objectSchema({}), objectSchema({{"files", fileList}}, {"files"}), true},
			[this](CommandContext&) { return Json{{"files", newFiles()}}; });

		addControl(engine,
			{"project.revert", 1,
				"Discards every change since the project was last saved: opens its file again and clears the undo "
				"history, as project.load does. Fails for a project without a file. With deleteNewFiles, also removes "
				"the new files (project.newFiles) from the disk, which can't be undone; without it they stay. With "
				"files, as a client passes those it showed the user, it removes only those of them that are new, so "
				"that a file that became new meanwhile stays. Returns the files deleted and those that couldn't be "
				"removed (failed), under the names they had then: a new file that had taken the saved name of a "
				"renamed one gives it back first and gets a free name.",
				objectSchema({{"deleteNewFiles", booleanSchema}, {"files", fileList}}),
				objectSchema({{"deleted", fileList}, {"failed", fileList}}, {"deleted", "failed"}), false},
			[this](CommandContext& context)
			{
				require(!m_file.empty(), "the project has no file to revert to");
				const std::vector<std::string> created = chosenNewFiles(context.parameters());
				context.call("project.load", {{"path", m_file}});
				return deleteNewFiles(created);
			});

		const auto previewStart = [this] { return m_project.previewStart ? Json(*m_project.previewStart) : Json(); };
		const auto previewJson = [this, previewStart]
		{
			const bool playing = m_previewPlayback.playing != nullptr && m_previewPlayback.playing();
			const std::string file = m_previewPlayback.file != nullptr ? m_previewPlayback.file() : std::string();
			return Json{{"available", m_preview.has_value()}, {"playing", playing},
				{"file", playing && !file.empty() ? Json(file) : Json()}, {"start", previewStart()}};
		};
		// The project gets audio as its preview; returns what project.createPreview does.
		const auto takePreview = [this, previewJson](CommandContext& context, PreviewAudio audio)
		{
			require(audio.channels == 2 && !audio.samples.empty() && audio.sampleRate > 0.0, "the preview is empty");
			const double seconds = (static_cast<double>(audio.samples.size()) / 2.0) / audio.sampleRate;
			m_preview = DawProjectPreview{audio.sampleRate, audio.channels, std::move(audio.samples)};
			++m_revision; // the project file changes
			context.emit("transport.changed", context.call("transport.get"));
			context.emit("project.previewChanged", previewJson());
			return Json{{"sampleRate", m_preview->sampleRate}, {"channels", m_preview->channels}, {"seconds", seconds}};
		};
		addControl(engine,
			{"project.close", 1,
				"Closes the project: discards unsaved changes, as project.new does, and leaves an empty project "
				"without a file, which stands for no project open. It stops a playing project preview and the test "
				"signal. With the user setting project.createPreviewWhenClosing, a project that has a file and no "
				"unsaved changes first gets a new preview (project.createPreview) and is saved (project.save); one "
				"with unsaved changes isn't written, so that they stay discarded, and neither is one that misses a "
				"media file, freeze file or track picture it uses, so that its file keeps what it embeds of them, or "
				"one whose file has GNUbase data that couldn't be read (see project.load). Through external hardware "
				"the command waits for the preview, which plays in real time, for at most 30 seconds. A preview that "
				"can't be made or saved doesn't keep the project open. previewSaved says whether one was "
				"saved. deleteNewFiles and files delete the new files (project.newFiles), as project.revert does; "
				"without them they stay. Returns those deleted and those that couldn't be removed (failed).",
				objectSchema({{"deleteNewFiles", booleanSchema}, {"files", fileList}}),
				objectSchema({{"previewSaved", booleanSchema}, {"deleted", fileList}, {"failed", fileList}},
					{"previewSaved", "deleted", "failed"}),
				false},
			[this, takePreview](CommandContext& context)
			{
				bool previewSaved = false;
				if (userSetting(context, "project.createPreviewWhenClosing").get<bool>() && !m_file.empty() &&
					m_revision == m_savedRevision && !m_fileUnread && !missesFiles(m_project))
				{
					try
					{
						const bool embedded = embedsMedia(fs::u8path(m_file)); // as the file has them
						if (const Jobs::Work work = m_previewWork(g_previewSeconds, m_project.previewStart, true))
						{
							WaitingJob job;
							takePreview(context, readPreview(work(job).at("path").get<std::string>()));
						}
						else
						{
							context.call("project.createPreview");
						}
						context.call("project.save", {{"embedMedia", embedded}});
						previewSaved = true;
					}
					catch (const std::exception& error)
					{
						logging::warning("The closing project gets no preview: {}", error.what());
					}
				}
				context.call("project.stopPreview");
				context.call("audio.testSignal", {{"enabled", false}});
				const std::vector<std::string> created = chosenNewFiles(context.parameters());
				context.call("project.new");
				Json result = deleteNewFiles(created);
				result["previewSaved"] = previewSaved;
				return result;
			});

		addControl(engine,
			{"project.autoSave", 1,
				"Saves a copy of the project if it changed since it was last saved or auto saved, as an auto save: "
				"into the folder Auto Saves of its project folder as <name>-01.bak, <name>-02.bak and so on up to "
				"the user setting project.autoSaveFiles, after which the oldest is overwritten. A project without a "
				"file goes to Auto Saves in the user settings' folder, named after the project and numbered in a "
				"series of its own that no file there has yet, <name>1-01.bak, and <name>2-01.bak for the next "
				"untitled project; it isn't auto saved without that folder. A series goes once its project is saved "
				"as a file, and a new series first deletes the auto saves there older than a week. Media files "
				"aren't copied, and the project "
				"itself stays unsaved. project.load opens an auto save without a file and with unsaved changes, so "
				"that "
				"saving asks for a path; project.location's autoSaveOf names the project file it was made of. With "
				"due, as the engine asks every 30 seconds, only if the user setting project.autoSave is on and "
				"project.autoSaveInterval minutes have passed since the project was saved, opened or auto saved, or "
				"an auto save failed. Returns the file, or null if nothing was saved, and with a file the "
				"outdatedPlugins, as project.save does: with any, the project stays due for the next auto save. "
				"Emits project.autoSaved with the file. If it fails, emits project.autoSaveFailed with the file, the "
				"error and repeated, although "
				"the command fails: repeated is true if the last auto save failed for the same reason, whatever its "
				"file, and none succeeded and the project wasn't saved or opened since. A due auto save whose failure "
				"is repeated stays out of engine.commandLog and the error log, so that only new reasons are logged.",
				objectSchema({{"due", booleanSchema}}),
				objectSchema(
					{{"file", {{"type", {"string", "null"}}}}, {"outdatedPlugins", outdatedPlugins}}, {"file"}),
				false},
			[this, &engine](CommandContext& context)
			{
				const bool due = context.parameters().value("due", false);
				const Clock::TimePoint current = m_clock->now();
				if (due &&
					(!userSetting(context, "project.autoSave").get<bool>() ||
						current - m_lastSave <
							std::chrono::minutes(userSetting(context, "project.autoSaveInterval").get<int>())))
				{
					context.leaveOutOfLog();
					return Json{{"file", nullptr}};
				}
				fs::path folder = m_file.empty() ? m_settingsDirectory : fs::u8path(m_file).parent_path();
				if (m_revision == m_autoSavedRevision || folder.empty())
				{
					context.leaveOutOfLog();
					return Json{{"file", nullptr}};
				}
				folder /= g_autoSaves;
				std::string name;
				if (m_file.empty())
				{
					// The series stays while the project is untitled and keeps its name.
					if (const std::string projectName = safeFileName(m_project.name);
						m_autoSaveSeries.empty() || m_autoSaveSeriesName != projectName)
					{
						m_autoSaveSeries = freeSeries(folder, projectName);
						m_autoSaveSeriesName = projectName;
					}
					name = m_autoSaveSeries;
				}
				else
				{
					name = projectFileStem(fs::u8path(m_file));
				}
				const fs::path file =
					nextAutoSave(folder, name, userSetting(context, "project.autoSaveFiles").get<int>());
				m_lastSave = current; // also if it fails, so that a due one is tried again only after the interval
				std::vector<ObjectId> outdated;
				try
				{
					fs::create_directories(folder);
					DawProjectSaveOptions options;
					options.embedMedia = false;
					saveDawProject(asSaved(&outdated), file.u8string(), options);
				}
				catch (const std::exception& error)
				{
					// Announced although the command fails, so that the user learns that auto save doesn't work. One
					// that keeps failing for the same reason is logged only the first time, as the engine's error log
					// and engine.commandLog keep only so much, but a new reason is logged, such as a full disk after
					// Auto Saves couldn't be made.
					std::string reason = failureReason(error.what(), file);
					const bool repeated = m_autoSaveFailure == reason;
					engine.broadcast("project.autoSaveFailed",
						{{"file", file.u8string()}, {"error", error.what()}, {"repeated", repeated}});
					if (due && repeated)
						context.failQuietly();
					m_autoSaveFailure = std::move(reason);
					throw CommandError(error.what());
				}
				m_autoSaveFailure.reset();
				m_autoSavedRevision = outdated.empty() ? m_revision : 0;
				context.emit("project.autoSaved", {{"file", file.u8string()}});
				return Json{{"file", file.u8string()}, {"outdatedPlugins", outdated}};
			});

		const Json recentResult =
			objectSchema({{"projects",
							 {{"type", "array"},
								 {"items",
									 objectSchema({{"file", stringSchema}, {"name", stringSchema},
													  {"exists", booleanSchema}, {"preview", booleanSchema}},
										 {"file", "name", "exists", "preview"})}}}},
				{"projects"});
		const auto listRecent = [this]
		{
			Json projects = Json::array();
			for (const Json& file : m_recent->value(g_recentKey))
			{
				std::error_code error;
				const fs::path path = fs::u8path(file.get<std::string>());
				const bool exists = fs::is_regular_file(path, error);
				bool preview = false;
				if (exists)
				{
					try
					{
						preview = dawProjectHasPreview(file.get<std::string>());
					}
					catch (const std::exception& error)
					{
						logging::warning(
							"Cannot read whether {} has a preview: {}", file.get<std::string>(), error.what());
					}
				}
				projects.push_back(
					{{"file", file}, {"name", projectFileStem(path)}, {"exists", exists}, {"preview", preview}});
			}
			return Json{{"projects", std::move(projects)}};
		};
		addControl(engine,
			{"project.recent", 1,
				"The recent projects: the project files saved (not auto saved) or opened last, the newest first, at "
				"most 10, kept in the user settings' folder. name is the file's "
				"name without the .dawproject extension, as versions are named (see project.saveNewVersion), "
				"exists says whether the file is still there, and preview whether it has a project preview (see "
				"project.createPreview).",
				objectSchema({}), recentResult, true},
			[listRecent](CommandContext&) { return listRecent(); });
		addControl(engine,
			{"project.forgetRecent", 1,
				"Removes file from the recent projects (see project.recent), or every project without file. The "
				"files stay. Sends project.recentChanged. Returns the recent projects left.",
				objectSchema({{"file", stringSchema}}), recentResult, false},
			[this, listRecent](CommandContext& context)
			{
				const std::optional<std::string> forgotten = context.parameters().contains("file")
					? std::optional<std::string>(context.parameters().at("file").get<std::string>())
					: std::nullopt;
				m_recent->modify(g_recentKey,
					[&forgotten](const Json& value)
					{
						Json files = Json::array();
						if (forgotten)
							for (const Json& file : value)
								if (file != *forgotten)
									files.push_back(file);
						return files;
					});
				context.emit("project.recentChanged");
				return listRecent();
			});

		// The project's preview (reference manual pp. 122, 132-133): a 5-second stereo mixdown of the main mix, which
		// project.save writes into the project file and the hub plays without opening the project.
		const Json previewState = objectSchema(
			{{"available", booleanSchema}, {"playing", booleanSchema}, {"file", {{"type", {"string", "null"}}}}},
			{"available", "playing", "file"});
		const Json previewInfo =
			objectSchema({{"available", booleanSchema}, {"playing", booleanSchema},
							 {"file", {{"type", {"string", "null"}}}}, {"start", {{"type", {"integer", "null"}}}}},
				{"available", "playing", "file", "start"});
		const std::string previewDescription =
			"The project's preview (reference manual pp. 132-133): a 5-second stereo mixdown of the main mix, from "
			"the preview start (see project.setPreviewStart) or from a middle section of the project without one, "
			"which project.save then writes into the project file. The hub plays it without opening the project. "
			"Needs a stereo output bus as the main mix and audio to play. Renders offline and returns the preview's "
			"sampleRate, channels and seconds. While an external effect that isn't bypassed or an active external "
			"instrument is on the way to the main mix, it renders in real time through the audio device, which has to "
			"run, as a cancellable background job, which it returns at once: the project gets the preview when the job "
			"is done, whose result has those fields, unless another project was opened meanwhile.";
		addControl(engine,
			{"project.createPreview", 1, previewDescription, objectSchema({}),
				objectSchema({{"sampleRate", {{"type", "number"}}}, {"channels", {{"type", "integer"}}},
								 {"seconds", {{"type", "number"}}}, {"job", Jobs::schema()}},
					{}),
				false},
			[this, takePreview, &engine](CommandContext& context)
			{
				require(m_renderPreview != nullptr && m_previewWork != nullptr, "the preview can't be rendered");
				if (Jobs::Work work = m_previewWork(g_previewSeconds, m_project.previewStart, false))
					return engine.startJob("project.createPreview",
						[work = std::move(work), opened = m_openedRevision](JobContext& job)
						{
							Json rendered = work(job);
							job.checkCancelled();
							rendered["opened"] = opened;
							return job.command("project.finishPreview", std::move(rendered));
						});
				return takePreview(context, m_renderPreview(g_previewSeconds, m_project.previewStart));
			});
		addControl(engine,
			{"project.finishPreview", 1,
				"Internal: gives the project the preview that a job of project.createPreview rendered into the file at "
				"path. Engine-posted work only.",
				objectSchema({{"path", stringSchema}, {"opened", {{"type", "integer"}}}}, {"path", "opened"}),
				{{"type", "object"}}, false},
			[this, takePreview](CommandContext& context)
			{
				require(context.internal(), "only a preview's job can finish it");
				require(context.parameters().at("opened").get<uint64_t>() == m_openedRevision,
					"another project was opened while the preview was created");
				return takePreview(context, readPreview(context.parameters().at("path").get<std::string>()));
			});
		addControl(engine,
			{"project.setPreviewStart", 1,
				"Sets where the project's preview starts (reference manual p. 132): at the project cursor, or at "
				"position in samples. project.createPreview renders its 5 seconds from there instead of from a middle "
				"section of the project. The start is saved with the project and counts as a change, as the project "
				"file changes, but it is not an undo step. Returns the start.",
				objectSchema({{"position", {{"type", "integer"}, {"minimum", 0}, {"maximum", time::g_maxPosition}}}}),
				objectSchema({{"start", {{"type", "integer"}}}}, {"start"}), false},
			[this, previewJson](CommandContext& context)
			{
				if (context.parameters().contains("position"))
					m_project.previewStart = context.parameters().at("position").get<time::Samples>();
				else
					m_project.previewStart = context.call("transport.get").at("position").get<time::Samples>();
				++m_revision; // the project file changes
				context.emit("transport.changed", context.call("transport.get"));
				context.emit("project.previewChanged", previewJson());
				return Json{{"start", *m_project.previewStart}};
			});
		addControl(engine,
			{"project.removePreview", 1,
				"Removes the project's preview (see project.createPreview), so that the hub can't play it any more. "
				"project.save then writes a file without it.",
				objectSchema({}), previewState, false},
			[this, previewJson](CommandContext& context)
			{
				require(m_preview.has_value(), "the project has no preview");
				m_preview.reset();
				++m_revision;
				context.emit("project.previewChanged", previewJson());
				return Json{{"available", false}, {"playing", false}, {"file", Json()}};
			});
		addControl(engine,
			{"project.preview", 1,
				"The project's preview and what plays: available says whether the open project has one (see "
				"project.createPreview), playing whether a preview plays, file the project file it came from (null "
				"while none plays), and start where its 5 seconds start (see project.setPreviewStart), or null for a "
				"middle section of the project. setPreviewStart, createPreview, removePreview, playPreview and "
				"stopPreview announce the change with project.previewChanged, with these fields.",
				objectSchema({}), previewInfo, true},
			[previewJson](CommandContext&) { return previewJson(); });
		addControl(engine,
			{"project.playPreview", 1,
				"Plays the preview of the project file file, without opening the project: the hub's Play Project "
				"Preview (reference manual p. 122). Replaces a preview that plays. A file without a preview can't be "
				"played (see project.createPreview). Plays through the audio device's first two outputs.",
				objectSchema({{"file", stringSchema}}, {"file"}),
				objectSchema({{"file", stringSchema}, {"playing", booleanSchema}, {"seconds", {{"type", "number"}}},
								 {"sampleRate", {{"type", "number"}}}},
					{"file", "playing", "seconds", "sampleRate"}),
				false},
			[this, previewJson](CommandContext& context)
			{
				const std::string file = context.parameters().at("file").get<std::string>();
				std::optional<DawProjectPreview> preview;
				try
				{
					preview = readDawProjectPreview(file);
				}
				catch (const std::exception& error)
				{
					throw CommandError(error.what());
				}
				require(preview.has_value() && !preview->samples.empty() && preview->channels > 0,
					"the project file has no preview: create one first");
				require(m_previewPlayback.play != nullptr, "the preview can't play");
				const double seconds =
					(static_cast<double>(preview->samples.size()) / static_cast<double>(preview->channels)) /
					preview->sampleRate;
				const double sampleRate = preview->sampleRate;
				m_previewPlayback.play(std::move(preview->samples), preview->channels, preview->sampleRate, file);
				context.emit("project.previewChanged", previewJson());
				return Json{{"file", file}, {"playing", true}, {"seconds", seconds}, {"sampleRate", sampleRate}};
			});
		addControl(engine,
			{"project.stopPreview", 1,
				"Stops the preview that plays (see project.playPreview). Sends project.previewChanged.",
				objectSchema({}), previewState, false},
			[this, previewJson](CommandContext& context)
			{
				if (m_previewPlayback.stop != nullptr)
					m_previewPlayback.stop();
				context.emit("project.previewChanged", previewJson());
				return Json{{"available", m_preview.has_value()}, {"playing", false}, {"file", Json()}};
			});

		// The project file that project.renameFile and project.deleteFile change: a .dawproject file, but not the open
		// project's. The recent projects that name it follow: to renamed, or out of the list without it.
		const auto projectFile = [this](CommandContext& context, const char* openProblem)
		{
			const fs::path file = fs::u8path(context.parameters().at("file").get<std::string>());
			std::error_code error;
			require(foldedName(file.extension()) == g_extension && fs::is_regular_file(file, error),
				"there is no project file " + file.u8string());
			require(m_file.empty() || !fs::equivalent(file, fs::u8path(m_file), error), openProblem);
			return file;
		};
		// Bookkeeping, as in remember: the file was renamed or deleted already.
		const auto followRecent =
			[this](CommandContext& context, const fs::path& file, const std::optional<fs::path>& renamed)
		{
			try
			{
				m_recent->modify(g_recentKey,
					[&file, &renamed](const Json& value)
					{
						Json files = Json::array();
						for (const Json& other : value)
							if (fs::u8path(other.get<std::string>()).lexically_normal() != file.lexically_normal())
								files.push_back(other);
							else if (renamed)
								files.push_back(renamed->u8string());
						return files;
					});
				context.emit("project.recentChanged");
			}
			catch (const settings::SettingsError& error)
			{
				logging::warning("Cannot update the recent projects for {}: {}", file.u8string(), error.what());
			}
		};
		addControl(engine,
			{"project.renameFile", 1,
				"Renames the project file file (a .dawproject file, not the open project's) to name, a file name "
				"without the extension, in its folder, where no other file may have it; the recent projects follow "
				"(see project.recent), announcing the change with project.recentChanged. Its folder and media stay as "
				"they are. Returns the new file.",
				objectSchema({{"file", stringSchema}, {"name", stringSchema}}, {"file", "name"}), fileResult, false},
			[projectFile, followRecent](CommandContext& context)
			{
				const fs::path file = projectFile(context, "the project is open: save it under another name instead");
				const std::string name = context.parameters().at("name").get<std::string>();
				const std::string problem = fileNameProblem(name);
				require(problem.empty(), problem);
				const fs::path renamed = file.parent_path() / fs::u8path(name + g_extension);
				std::error_code error;
				// A name that differs only in case is the same file where the file system folds case.
				require(!fs::exists(renamed, error) || fs::equivalent(file, renamed, error),
					"there is a file " + renamed.filename().u8string() + " already");
				fs::rename(file, renamed, error);
				require(!error, "cannot rename the project file: " + error.message());
				followRecent(context, file, renamed);
				return Json{{"file", renamed.u8string()}};
			});
		addControl(engine,
			{"project.deleteFile", 1,
				"Deletes the project file file (a .dawproject file, not the open project's), and takes it out of the "
				"recent projects (see project.recent), announcing the change with project.recentChanged. Its folder "
				"and the media in it stay. Returns the file deleted.",
				objectSchema({{"file", stringSchema}}, {"file"}), fileResult, false},
			[projectFile, followRecent](CommandContext& context)
			{
				const fs::path file = projectFile(context, "the project is open: close it before deleting its file");
				std::error_code error;
				fs::remove(file, error);
				require(!error, "cannot delete the project file: " + error.message());
				followRecent(context, file, std::nullopt);
				return Json{{"file", file.u8string()}};
			});

		addControl(engine,
			{"project.inLocations", 1,
				"The projects in the hub's user locations (the user setting hub.userLocations), which the start screen "
				"lists: the .dawproject files in each location and in the folders directly in it, as projects have "
				"folders of their own, by location in the setting's order and then by file. Each has its file, its "
				"name as project.recent names it, its location, and modified, when the file was last written in "
				"seconds since 1970 (UTC). A location that isn't there has none.",
				objectSchema({}),
				objectSchema({{"projects",
								 {{"type", "array"},
									 {"items",
										 objectSchema({{"file", stringSchema}, {"name", stringSchema},
														  {"location", stringSchema}, {"modified", modifiedSchema}},
											 {"file", "name", "location", "modified"})}}}},
					{"projects"}),
				true},
			[](CommandContext& context)
			{
				const auto isProject = [](const fs::directory_entry& entry)
				{
					std::error_code error;
					return foldedName(entry.path().extension()) == g_extension && entry.is_regular_file(error);
				};
				Json projects = Json::array();
				for (const Json& location : userSetting(context, "hub.userLocations"))
				{
					std::vector<fs::path> files;
					std::error_code error;
					for (const fs::directory_entry& entry :
						fs::directory_iterator(fs::u8path(location.get<std::string>()), error))
						if (isProject(entry))
							files.push_back(entry.path());
						else if (entry.is_directory(error))
							for (const fs::directory_entry& inner : fs::directory_iterator(entry.path(), error))
								if (isProject(inner))
									files.push_back(inner.path());
					std::sort(files.begin(), files.end());
					for (const fs::path& file : files)
						projects.push_back({{"file", file.u8string()}, {"name", projectFileStem(file)},
							{"location", location}, {"modified", modifiedSeconds(file)}});
				}
				return Json{{"projects", std::move(projects)}};
			});
		addControl(engine,
			{"project.templates", 1,
				"The project templates, which project.new starts new projects from, by name. Each has a name, its "
				"file in the folder Project Templates in the user settings' folder, the description and category "
				"project.saveTemplate gave it (empty for none), and modified, when the file was last written in "
				"seconds since 1970 (UTC). None without that folder.",
				objectSchema({}),
				objectSchema({{"templates",
								 {{"type", "array"},
									 {"items",
										 objectSchema({{"name", stringSchema}, {"file", stringSchema},
														  {"description", stringSchema}, {"category", categorySchema},
														  {"modified", modifiedSchema}},
											 {"name", "file", "description", "category", "modified"})}}}},
					{"templates"}),
				true},
			[this, categories = categorySchema.at("enum")](CommandContext&)
			{
				std::vector<fs::path> files;
				std::error_code error;
				if (!m_settingsDirectory.empty())
					for (const fs::directory_entry& entry :
						fs::directory_iterator(m_settingsDirectory / g_templates, error))
						if (entry.path().extension() == g_extension && entry.is_regular_file(error))
							files.push_back(entry.path());
				std::sort(files.begin(), files.end());
				Json templates = Json::array();
				for (const fs::path& file : files)
				{
					DawProjectInfo info;
					try
					{
						info = readDawProjectInfo(file.u8string());
					}
					catch (const DawProjectError& error)
					{
						logging::warning("Cannot read the template {}: {}", file.u8string(), error.what());
					}
					templates.push_back({{"name", file.stem().u8string()}, {"file", file.u8string()},
						{"description", info.comment},
						{"category",
							std::find(categories.begin(), categories.end(), info.templateCategory) != categories.end()
								? info.templateCategory
								: ""},
						{"modified", modifiedSeconds(file)}});
				}
				return Json{{"templates", std::move(templates)}};
			});
		addControl(engine,
			{"project.saveTemplate", 1,
				"Saves the project as the project template name (see project.templates), replacing a template of "
				"that name, with its description and category, which the start screen shows and filters by (reference "
				"manual p. 127). Templates refer to media files where they are instead of copying them. The project "
				"itself, its file and whether it is saved stay as they are. Returns the template's file.",
				objectSchema(
					{{"name", stringSchema}, {"description", stringSchema}, {"category", categorySchema}}, {"name"}),
				fileResult, false},
			[this](CommandContext& context)
			{
				const std::string name = context.parameters().at("name").get<std::string>();
				const std::string problem = fileNameProblem(name);
				require(problem.empty(), problem);
				require(!m_settingsDirectory.empty(), "there is no settings folder to keep templates in");
				const fs::path file = m_settingsDirectory / g_templates / fs::u8path(name + g_extension);
				try
				{
					fs::create_directories(file.parent_path());
					DawProjectSaveOptions options;
					options.embedMedia = false;
					options.comment = context.parameters().value("description", std::string());
					options.templateCategory = context.parameters().value("category", std::string());
					saveDawProject(asSaved(), file.u8string(), options);
				}
				catch (const std::exception& error)
				{
					throw CommandError(error.what());
				}
				keepUsedFiles(); // the template refers to them where they are
				return Json{{"file", file.u8string()}};
			});

		// The file of the template name, which must be there. A template saved before device names were refused is
		// found, as project.new finds it.
		const auto templateFile = [this](const std::string& name)
		{
			const std::string problem = pathNameProblem(name);
			require(problem.empty(), problem);
			const fs::path file = m_settingsDirectory / g_templates / fs::u8path(name + g_extension);
			std::error_code error;
			require(!m_settingsDirectory.empty() && fs::is_regular_file(file, error), "there is no template " + name);
			return file;
		};
		addControl(engine,
			{"project.renameTemplate", 1,
				"Renames the project template name (see project.templates) to newName, which must be a file name "
				"that no other template has. Returns the template's new file.",
				objectSchema({{"name", stringSchema}, {"newName", stringSchema}}, {"name", "newName"}), fileResult,
				false},
			[templateFile](CommandContext& context)
			{
				const std::string name = context.parameters().at("name").get<std::string>();
				const fs::path file = templateFile(name);
				const std::string newName = context.parameters().at("newName").get<std::string>();
				const std::string problem = fileNameProblem(newName);
				require(problem.empty(), problem);
				const fs::path renamed = file.parent_path() / fs::u8path(newName + g_extension);
				std::error_code error;
				// A name that differs only in case is the same file where the file system folds case.
				require(!fs::exists(renamed, error) || fs::equivalent(file, renamed, error),
					"there is a template " + newName + " already");
				fs::rename(file, renamed, error);
				require(!error, "cannot rename the template: " + error.message());
				return Json{{"file", renamed.u8string()}};
			});
		addControl(engine,
			{"project.deleteTemplate", 1,
				"Deletes the project template name (see project.templates): its file goes, and new projects can't "
				"start from it any more. The media it refers to stay. Returns the file deleted.",
				objectSchema({{"name", stringSchema}}, {"name"}), fileResult, false},
			[templateFile](CommandContext& context)
			{
				const std::string name = context.parameters().at("name").get<std::string>();
				const fs::path file = templateFile(name);
				std::error_code error;
				fs::remove(file, error);
				require(!error, "cannot delete the template: " + error.message());
				return Json{{"file", file.u8string()}};
			});
	}
}
