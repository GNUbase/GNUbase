// SPDX-License-Identifier: GPL-3.0-or-later
// What the pool does to files on the disk (docs/features/pool.md): clip.set renames a clip's media file with the clip
// (#2892), which undo takes back, and media.emptyTrash deletes the files of the clips in the Trash folder (#2890),
// which nothing does.
#include "engine/document/offlineprocessing.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "engine/peaks/peaks.h"
#include "platform/files.h"
#include "platform/log.h"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iterator>
#include <map>
#include <optional>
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

		// The files that project uses besides the media files except: media files, freeze files and track pictures.
		std::set<files::FileIdentity> filesBesides(const Project& project, const std::set<ObjectId>& except)
		{
			std::set<files::FileIdentity> used;
			const auto use = [&used](const std::string& path)
			{
				if (const auto identity = files::fileIdentity(fs::u8path(path)))
					used.insert(*identity);
			};
			for (const auto& [id, media] : project.media)
				if (except.count(id) == 0)
					use(media.path);
			for (const auto& [id, track] : project.trackById)
			{
				if (track.frozen)
					use(track.frozen->path);
				if (!track.picture.empty())
					use(track.picture);
			}
			return used;
		}

		// path as every way to write it has it; names in other letters differ, as they do for the saved ones.
		std::string absolutePath(const std::string& path)
		{
			std::error_code error;
			return fs::absolute(fs::u8path(path), error).lexically_normal().u8string();
		}

		// Whether file can get the name to in its folder: no file has it, or it is file's own in other letters, as on
		// the file systems of Windows and macOS.
		bool nameIsFree(const fs::path& file, const fs::path& to)
		{
			std::error_code error;
			if (!fs::exists(to, error))
				return !error;
			const auto identity = files::fileIdentity(file);
			return identity && identity == files::fileIdentity(to);
		}

		// Renames an audio file, over a file that has the name, with its peak file; empty if it did, else why not.
		std::error_code renameAudioFile(const fs::path& from, const fs::path& to)
		{
			std::error_code error;
			fs::rename(from, to, error);
			std::error_code ignored; // without its peak file the peaks are made again
			if (!error)
				fs::rename(peaks::besidePath(from), peaks::besidePath(to), ignored);
			return error;
		}
	}

	std::string ProjectModel::fileReader(int backups) const
	{
		// They work on a copy of the project and open its files as they get to them, so one that was renamed or
		// deleted meanwhile would be silent in what they write, or missing.
		for (const char* kind : {"adm.export", "mixdown.export", "mixdown.quickExport", "mixdown.queueExport",
				 "track.freeze", "track.renderInPlace"})
			if (m_jobs != nullptr && m_jobs->runs(kind))
				return kind;
		return m_jobs != nullptr && m_jobs->runs("project.backup", backups) ? "project.backup" : "";
	}

	void ProjectModel::renameClipFile(Project& project, const Clip& clip, CommandContext& context)
	{
		MediaFile& media = project.media.at(clip.media);
		const fs::path folder = projectFolder();
		if (folder.empty() || !isInside(media.path, folder))
			return;
		for (const auto& [id, other] : project.clips)
			if (id != clip.id && (other.media == media.id || other.sourceMedia == media.id))
				return;
		const fs::path from = fs::u8path(media.path);
		const auto identity = files::fileIdentity(from);
		if (!identity)
			throw CommandError("can't rename the clip with its file: " + media.path + " is missing");
		if (filesBesides(project, {media.id}).count(*identity) != 0)
			return;

		// A name typed with the file's extension doesn't get it twice.
		const std::string extension = from.extension().u8string();
		std::string stem = clip.name;
		if (foldedName(fs::u8path(stem).extension()) == foldedName(from.extension()))
			stem.resize(stem.size() - extension.size());
		const fs::path name = fs::u8path(safeFileName(stem) + extension);
		if (name == from.filename())
			return;
		if (const std::string reader = fileReader(); !reader.empty())
			throw CommandError("can't rename " + media.path + " while " + reader + " reads the project's files");
		fs::path to = from.parent_path() / name;
		std::error_code error;
		// Another name takes a free one, as recordings do; another case of its name is the file's own.
		const bool caseOnly = files::fileIdentity(to) == identity ||
			(foldedName(name) == foldedName(from.filename()) && nameIsFree(from, to));
		try
		{
			if (!caseOnly)
				to = createFreeFile(from.parent_path(), name); // empty; the file takes its place
			error = renameAudioFile(from, to);
		}
		catch (const std::exception& problem)
		{
			throw CommandError("can't rename " + media.path + ": " + problem.what());
		}
		if (error)
		{
			std::error_code ignored;
			if (!caseOnly)
				fs::remove(to, ignored);
			throw CommandError("can't rename " + media.path + ": " + error.message());
		}
		const std::string path = to.u8string();
		followRename(media.path, path);
		m_renamedFiles.push_back({media.id, media.path, path});
		media.path = path;
		context.emit("media.changed", {{"media", toJson(media)}});
	}

	void ProjectModel::followRename(const std::string& from, const std::string& to)
	{
		// Its old name is free for another file, which isn't one of the kept ones.
		if (m_keptFiles.erase(fileKey(fs::u8path(from))) != 0)
			m_keptFiles.insert(fileKey(fs::u8path(to)));
		// A new file isn't in the saved project: it stays a new one under its new name.
		if (m_newFiles.erase(from) != 0)
		{
			m_newFiles.insert(to);
			return;
		}
		std::string saved = from;
		if (const auto renamed = m_savedFileNames.find(from); renamed != m_savedFileNames.end())
		{
			saved = std::move(renamed->second);
			m_savedFileNames.erase(renamed);
		}
		if (saved != to)
			m_savedFileNames[to] = std::move(saved);
	}

	bool ProjectModel::moveMediaFile(const std::string& from, const std::string& to)
	{
		const fs::path file = fs::u8path(from);
		if (!fileReader().empty() || !nameIsFree(file, fs::u8path(to)) || renameAudioFile(file, fs::u8path(to)))
		{
			logging::warning("{} can't be renamed to {} and keeps its name", from, to);
			return false;
		}
		followRename(from, to);
		return true;
	}

	void ProjectModel::takeBackRenames()
	{
		for (auto renamed = m_renamedFiles.rbegin(); renamed != m_renamedFiles.rend(); ++renamed)
			moveMediaFile(renamed->to, renamed->from);
		m_renamedFiles.clear();
	}

	void ProjectModel::renameStepFiles(size_t step, Direction direction)
	{
		const size_t count = m_history.steps()[step].renamedFiles.size();
		for (size_t i = 0; i < count; ++i)
		{
			FileRename renamed = m_history.steps()[step].renamedFiles[direction == Direction::Undo ? count - 1 - i : i];
			if (direction == Direction::Undo)
				std::swap(renamed.from, renamed.to);
			if (renamed.from == renamed.to || moveMediaFile(renamed.from, renamed.to))
				continue;
			// The file keeps its name, so every step that had it under the other one has it under this one from now on.
			const auto keep = [&renamed](std::string& path)
			{
				if (path == renamed.to)
					path = renamed.from;
			};
			for (size_t each = 0; each < m_history.steps().size(); ++each)
			{
				HistoryStep& other = m_history.step(each);
				for (ObjectChange<MediaFile>& change : other.change.media)
					for (std::optional<MediaFile>* media : {&change.before, &change.after})
						if (media->has_value() && (*media)->id == renamed.media)
							keep((*media)->path);
				for (FileRename& rename : other.renamedFiles)
					if (rename.media == renamed.media)
					{
						keep(rename.from);
						keep(rename.to);
					}
			}
		}
	}

	void ProjectModel::requireFileNamesRestorable(CommandContext& context) const
	{
		// They stay open for a moment after the transport stopped, and can't be renamed on Windows then either.
		const auto recordingRuns = [&context]
		{
			return context.call("transport.get").at("recording").get<bool>() ||
				!context.call("recording.get").at("tracks").empty();
		};
		// A backup that is to open itself asks the engine for this command, and it would take the project's place and
		// drop the running take: neither a recording nor its takes change the project's revision, so nothing else
		// keeps the backup from opening (#3323). A project that a client opens meanwhile still replaces this one: its
		// take isn't added to the new project, which recording.failed announces.
		if (context.internal() && recordingRuns())
			throw CommandError("the project can't close while a recording runs: stop it, or wait until its takes came "
							   "into the project");
		if (m_savedFileNames.empty())
			return;
		const auto refuse = [](const std::string& what, const std::string& until)
		{
			throw CommandError("the project can't close while " + what +
				", as the files renamed since it was saved would get their saved names back: " + until +
				" or save the project");
		};
		// A backup that opens itself (project.backup with activate) is done copying: its job runs this command.
		if (const std::string reader = fileReader(context.internal() ? 1 : 0); !reader.empty())
			refuse(reader + " reads its files", "wait for it");
		// They know the files they write by their names, and remove them by those when the project closes before they
		// are done. One that made way for a saved name (makeWay) would leave that name to a file of the saved project,
		// which would be removed instead. By kind, not by folder: a copy of recordings follows a project that is saved
		// into another folder.
		for (const char* kind : {"audioCd.import", "audioFile.import", "clip.process", "event.closeGaps", "media.add",
				 "media.conform", "media.convert", "media.prepareArchive", "project.save", "sampleEditor.process"})
			if (m_jobs != nullptr && m_jobs->runs(kind))
				refuse(std::string(kind) + " writes files", "wait for it");
		if (recordingRuns())
			refuse("a recording runs", "stop it");
	}

	void ProjectModel::restoreFileNames(const Project* opening)
	{
		m_movedAside.clear();
		// The opening project may refer to files by the names they have now: an auto save of this session does, or a
		// project made from this one. It has them under the ids they have here, which tells it from the saved project
		// when another file has a renamed one's saved name.
		std::set<std::string> played;
		std::set<std::string> kept;
		if (opening != nullptr)
			for (const auto& [id, media] : opening->media)
			{
				const std::string key = absolutePath(media.path);
				played.insert(key);
				if (const auto now = m_project.media.find(id);
					now != m_project.media.end() && absolutePath(now->second.path) == key)
					kept.insert(key);
			}
		for (auto each = m_savedFileNames.begin(); each != m_savedFileNames.end();)
		{
			const std::string now = absolutePath(each->first);
			const std::string saved = absolutePath(each->second);
			const bool keeps =
				kept.count(now) + kept.count(saved) != 0 || (played.count(now) != 0 && played.count(saved) == 0);
			if (keeps)
				kept.insert(now);
			each = keeps ? m_savedFileNames.erase(each) : std::next(each);
		}
		// In rounds, as one file may have the name that another gets back. When a round renames none, the file that
		// has the first one's name makes way: another recording, or one of these if they swapped names.
		while (!m_savedFileNames.empty())
		{
			bool renamed = false;
			for (auto each = m_savedFileNames.begin(); each != m_savedFileNames.end();)
			{
				const fs::path file = fs::u8path(each->first);
				const fs::path saved = fs::u8path(each->second);
				const bool restored = nameIsFree(file, saved) && !renameAudioFile(file, saved);
				renamed = renamed || restored;
				each = restored ? m_savedFileNames.erase(each) : std::next(each);
			}
			if (renamed || m_savedFileNames.empty())
				continue;
			const auto [file, saved] = *m_savedFileNames.begin();
			if (kept.count(absolutePath(saved)) == 0 && makeWay(fs::u8path(file), fs::u8path(saved)))
				continue;
			logging::warning("{} can't get its saved name {} back", file, saved);
			m_savedFileNames.erase(file);
		}
	}

	bool ProjectModel::makeWay(const fs::path& file, const fs::path& to)
	{
		const auto identity = files::fileIdentity(to);
		if (!identity || !files::fileIdentity(file) || nameIsFree(file, to))
			return false; // no other file is in the way, or there is none to make way for
		// The path that the lists have for that file, which may be written differently.
		std::string path = to.u8string();
		for (const std::string& created : m_newFiles)
			if (files::fileIdentity(fs::u8path(created)) == identity)
				path = created;
		for (const auto& [now, saved] : m_savedFileNames)
			if (files::fileIdentity(fs::u8path(now)) == identity)
				path = now;
		std::set<std::string> taken = takenNames(to.parent_path());
		for (const auto& [now, saved] : m_savedFileNames)
			taken.insert(foldedName(fs::u8path(saved).filename()));
		fs::path aside;
		std::error_code error;
		try
		{
			aside = createFreeFile(to.parent_path(), to.filename(), taken); // empty; the file takes its place
			error = renameAudioFile(to, aside);
		}
		catch (const std::exception&)
		{
			return false;
		}
		if (error)
		{
			fs::remove(aside, error);
			return false;
		}
		if (m_newFiles.count(path) != 0)
			m_movedAside[path] = aside.u8string();
		followRename(path, aside.u8string());
		return true;
	}

	Json ProjectModel::emptyTrash(CommandContext& context)
	{
		const bool dryRun = context.parameters().value("dryRun", false);
		if (const std::string reader = fileReader(); !dryRun && !reader.empty())
			throw CommandError("can't delete files while " + reader + " reads the project's files");
		const auto given = context.parameters().value("clips", std::set<ObjectId>());
		std::set<ObjectId> clips;
		Json kept = Json::array();
		for (const auto& [id, clip] : m_project.clips)
		{
			if (!clip.trash || (context.parameters().contains("clips") && given.count(id) == 0))
				continue;
			if (clipUsers(m_project, id) == 0)
				clips.insert(id);
			else
				kept.push_back(id);
		}
		// The media files that no clip uses once clips are gone.
		const auto unusedMedia = [this, &clips]
		{
			std::set<ObjectId> media;
			for (const ObjectId id : clips)
			{
				const Clip& clip = m_project.clips.at(id);
				media.insert({clip.media, clip.sourceMedia});
				for (const ObjectId mediaId : offlineMediaIds(clip.processes))
					media.insert(mediaId);
			}
			for (const auto& [id, clip] : m_project.clips)
				if (clips.count(id) == 0)
				{
					media.erase(clip.media);
					media.erase(clip.sourceMedia);
					for (const ObjectId mediaId : offlineMediaIds(clip.processes))
						media.erase(mediaId);
				}
			for (const auto& [id, event] : m_project.videoEvents)
				media.erase(event.media);
			media.erase(0); // no source file
			return media;
		};

		const fs::path folder = projectFolder();
		std::set<ObjectId> media = unusedMedia();
		const std::set<files::FileIdentity> used = filesBesides(m_project, media);
		std::set<files::FileIdentity> done;
		std::set<ObjectId> stuck;
		Json files = Json::array();
		Json failed = Json::array();
		std::uintmax_t size = 0;
		for (const ObjectId id : media)
		{
			const std::string& path = m_project.media.at(id).path;
			const fs::path file = fs::u8path(path);
			const auto identity = files::fileIdentity(file);
			// Files outside the project folder only leave the pool, and so do missing ones.
			if (folder.empty() || !isInside(path, folder) || !identity || used.count(*identity) != 0 ||
				!done.insert(*identity).second)
				continue;
			std::error_code error;
			const std::uintmax_t bytes = fs::file_size(file, error);
			const std::uintmax_t known = error ? 0 : bytes;
			if (!dryRun)
			{
				fs::remove(file, error);
				if (error)
				{
					failed.push_back(path);
					stuck.insert(id);
					continue;
				}
				fs::remove(peaks::besidePath(file), error); // its peak file goes with it
				m_savedFileNames.erase(path);
			}
			files.push_back(path);
			size += known;
		}
		// A clip whose file couldn't be deleted stays in the Trash, for another try.
		for (auto clip = clips.begin(); clip != clips.end();)
		{
			const Clip& each = m_project.clips.at(*clip);
			bool keptStuck = stuck.count(each.media) + stuck.count(each.sourceMedia) != 0;
			for (const ObjectId mediaId : offlineMediaIds(each.processes))
				keptStuck = keptStuck || stuck.count(mediaId) != 0;
			clip = keptStuck ? clips.erase(clip) : std::next(clip);
		}
		media = unusedMedia();
		Json result = {{"clips", clips}, {"media", media}, {"files", std::move(files)}, {"size", size},
			{"kept", std::move(kept)}, {"failed", std::move(failed)}};
		if (dryRun || (clips.empty() && result.at("files").empty()))
			return result;

		for (const ObjectId id : clips)
		{
			m_project.clips.erase(id);
			context.emit("clip.removed", {{"clip", id}});
		}
		for (const ObjectId id : media)
		{
			m_project.media.erase(id);
			context.emit("media.removed", {{"media", id}});
		}
		// Undo can't bring the files back (reference manual p. 747).
		m_history.clear();
		deleteUnfrozenFiles(false);
		announceHistory(context);
		publish();
		if (m_changeFollower)
			m_changeFollower(context);
		return result;
	}

	void ProjectModel::registerPoolFileCommands(Engine& engine, const Jobs& jobs)
	{
		m_jobs = &jobs;
		const Json integer = {{"type", "integer"}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		const Json strings = {{"type", "array"}, {"items", {{"type", "string"}}}};
		addControl(engine,
			{"media.emptyTrash", 1,
				"Empties the pool's Trash folder (reference manual pp. 747-748): removes its clips (pool.trash) and "
				"the "
				"media files that no other clip uses from the pool, deletes those files with their peak files from the "
				"disk, and clears the undo history, since undo can't bring files back. A file outside the project "
				"folder, every one of a project without a project folder (see project.location), or one that another "
				"media file, a freeze file or a track picture is too, only leaves the pool. Clips in the Trash that "
				"audio events, also those of inactive track versions, sampler tracks or drum pads play stay there "
				"(kept), and so do those with a "
				"file that couldn't be deleted (failed). Other projects, and this one's project file until it is "
				"saved, may still refer to the files. With clips it empties the Trash of those only, as a client "
				"passes "
				"those it showed the user. Refused while an export, a render or a backup reads the project's files. "
				"With dryRun it changes nothing and returns what it would do. "
				"Returns the ids of the clips and media removed, the files deleted and size, their bytes.",
				{{"type", "object"}, {"properties", {{"clips", ids}, {"dryRun", {{"type", "boolean"}}}}},
					{"additionalProperties", false}},
				{{"type", "object"},
					{"properties",
						{{"clips", ids}, {"media", ids}, {"files", strings}, {"size", integer}, {"kept", ids},
							{"failed", strings}}},
					{"required", {"clips", "media", "files", "size", "kept", "failed"}},
					{"additionalProperties", false}},
				false},
			[this](CommandContext& context) { return emptyTrash(context); });
	}
}
