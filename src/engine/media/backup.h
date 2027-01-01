// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/schema.h"

#include <filesystem>
#include <set>
#include <string>
#include <vector>

// Self-contained projects: the project folder with its media folder, copying media into it, and backups of a project
// into a folder of its own that opens on another machine. Everything here does file I/O, so it runs on the command
// thread or on a job's thread, never on an audio thread. Paths are UTF-8 on every platform.
namespace gnubase::engine
{
	class JobContext;
	class Jobs;

	// Where a project without a project folder (ProjectModel::projectFolder) keeps the audio files it makes
	// (recordings, imported files converted to WAV): "Recordings" in the settings folder, or without one in the
	// temporary folder; empty if there is none of either.
	std::filesystem::path unsavedMediaFolder(const std::filesystem::path& settingsDirectory);

	// Whether file is somewhere inside folder. Compares the absolute paths as they are written, without following
	// links.
	bool isInside(const std::string& file, const std::filesystem::path& folder);

	// name folded to lower case, so that names that differ only in case count as the same, as on the file systems of
	// Windows and macOS. Only ASCII letters fold.
	std::string foldedName(const std::filesystem::path& name);

	// What tells whether two paths name the same file, also a missing one: the absolute path, folded (foldedName).
	std::string fileKey(const std::filesystem::path& file);

	// Creates an empty file in folder, which must exist, and returns its path: name, or if a file of that name is
	// there, "<stem>-2<extension>", "<stem>-3<extension>" and so on; names that differ only in case count as there.
	// Creating fails if the file is there, even if another job or program creates it at the same moment, so two writers
	// never get the same file. Throws std::runtime_error.
	std::filesystem::path createFreeFile(const std::filesystem::path& folder, const std::filesystem::path& name);

	// The names in folder, folded (foldedName), for making several free files with one listing. Leaves out names that
	// can't be converted to UTF-8, and is empty if the folder can't be listed: creating the file still finds out
	// what's taken.
	std::set<std::string> takenNames(const std::filesystem::path& folder);

	// createFreeFile, skipping the names in taken as well and adding the new one's.
	std::filesystem::path createFreeFile(
		const std::filesystem::path& folder, const std::filesystem::path& name, std::set<std::string>& taken);

	// A media file, freeze file or track picture, and its copy.
	struct MediaCopy
	{
		ObjectId media = 0;
		std::string from;             // the file's path
		std::string to;               // the copy's path; empty if from couldn't be read
		std::vector<ObjectId> tracks; // the tracks that use a freeze file or picture; empty for a media file
		bool picture = false;         // a track picture rather than a freeze file
	};

	// Copies media into folder, freeze files into Freeze and pictures into Track Pictures next to it, each under
	// its own name or a free one (see createFreeFile), in chunks, reporting progress to the job and stopping when it is
	// cancelled. Sets each copy's to, or leaves it empty for a file that can't be read. If it doesn't complete, it
	// removes the copies it made. Throws JobCancelled or std::runtime_error.
	void copyMedia(std::vector<MediaCopy>& files, const std::filesystem::path& folder, JobContext& job);

	// Adds the freeze files of project's frozen tracks inside folder (inside true) or outside it to files, each once,
	// with the tracks that play it in the order of their ids.
	void addFreezeCopies(
		const Project& project, const std::filesystem::path& folder, bool inside, std::vector<MediaCopy>& files);

	// Adds the track pictures inside folder (inside true) or outside it, each once with the tracks that use it.
	void addPictureCopies(
		const Project& project, const std::filesystem::path& folder, bool inside, std::vector<MediaCopy>& files);

	// Copies media, freeze files and pictures into Audio, Freeze and Track Pictures as a job, then points the media
	// and tracks at their copies in one transaction named action (media.relink, track.relinkFreeze,
	// track.relinkPicture), so that it is one undo step of project, the project open when it started
	// (ProjectModel::openedRevision). Media and tracks whose path changed while the job copied, or that were removed,
	// keep their path, and copies that none of them plays are removed; so are all of them if another project was opened
	// meanwhile. If the project was saved in another folder meanwhile, the files are copied again into its media folder
	// (project.location), except those inside that folder, and the earlier copies are removed. The job's result is
	// {copied:
	// [{media or tracks, from, to}], missing: [{media or tracks, path}], changed: [media], changedTracks: [track]}.
	// Picture entries have picture: true; changedTracks lists each track once, whether its freeze or picture changed.
	// With save, the project file that was just saved refers to the files (project.save without embedMedia): the job
	// then points it at the copies too (project.saveCopies), also if another project was opened meanwhile, and keeps
	// those it refers to. Returns the job.
	Json startMediaCopy(Jobs& jobs, std::string kind, std::vector<MediaCopy> files, std::filesystem::path folder,
		std::string action, uint64_t project, bool save = false);

	// Whether project (ProjectModel::openedRevision) is still the open one, for a job to ask before its final command:
	// one opened meanwhile isn't sent the command, which would skip every entry but still count as a change of it
	// (project.revision). The command checks it again, for a project opened right after this. Throws CommandError.
	bool projectStillOpen(JobContext& job, uint64_t project);

	// Removes files, ignoring errors, e.g. copies that a job made and doesn't need.
	void removeFiles(const std::vector<std::string>& files);

	// Why name can't be the name of a project file on every platform, or an empty string if it can: names with
	// characters that file names can't have, names that end in a dot or a space, which Windows drops, and names that
	// Windows keeps for devices, also with an extension ("CON", "nul.mix").
	std::string fileNameProblem(const std::string& name);

	// fileNameProblem without the device names: why name can't be a file name in a folder of GNUbase's own on some
	// platform, for opening a file that an earlier build may have saved under a device's name, which is a file on
	// Linux, macOS and Windows 11.
	std::string pathNameProblem(const std::string& name);

	// name made one that fileNameProblem has nothing against, for a default file name: the characters that file names
	// can't have replaced, the dots and spaces at the end dropped, "_" before a device's name, and "Untitled" if
	// nothing is left.
	std::string safeFileName(const std::string& name);

	// The name of a project file that the files named after it take, such as its versions, auto saves and backups:
	// its whole name without the dots and spaces at its end, which Windows drops and project.save keeps elsewhere, and
	// then without the extension .dawproject in any case. "Song.dawproject." is "Song", "Song v2.1" stays as it is.
	std::string projectFileStem(const std::filesystem::path& file);

	// Where project.load extracts the media embedded in a project file by default, and media.cleanup looks for those
	// that nothing uses: "<name> media" next to it, named as its versions are (projectFileStem), "Song media" for
	// "Song.dawproject" and "Song.dawproject." (#798).
	std::filesystem::path extractedMediaFolderFor(const std::filesystem::path& projectFile);

	struct BackupOptions
	{
		std::string folder;               // an empty or new folder
		std::string name;                 // the project file's name, without the extension
		bool minimize = false;            // keep only the used ranges of audio files, with handles
		double handles = 1.0;             // seconds before and after each used range
		bool removeUnused = false;        // leave out clips that no audio event uses, and media that no clip uses
		bool currentVersionsOnly = false; // no effect until clips have offline processing (#141) or versions (#165)
		bool skipVideo = false;           // no effect until projects have video (#198)
		std::string mixdownFolder;        // the project's Mixdown folder, copied into <folder>/Mixdown; empty for none
	};

	// Writes <folder>/<name>.dawproject, media into Audio, freeze files into Freeze, pictures into Track Pictures, and
	// the files and folders from mixdownFolder into Mixdown, leaving out the backup's own folder. All get free names
	// (createFreeFile). The project refers to these files relatively. Unreadable media or track
	// files are reported and keep their paths; unreadable files and folders of mixdownFolder are reported and left out.
	// Reports progress and stops on cancellation; if incomplete, removes what it wrote. Returns {file, files, missing:
	// [{media, path}, {track, path}, {track, path, picture: true} or {path}]}. Throws JobCancelled, DawProjectError,
	// AudioFileError or std::runtime_error.
	//
	// Minimized files start their ranges on the resampling grid of their sample rate in the project's, so that
	// they play sample for sample as the originals do. They keep every sample: files whose samples GNUbase can't
	// write unchanged (32-bit integer) and files whose metadata would no longer fit (Broadcast Wave, whose time
	// reference counts from the first sample) are copied whole. Other metadata, such as tags or cue points, isn't
	// kept in minimized files.
	Json backupProject(Project project, const BackupOptions& options, JobContext& job);
}
