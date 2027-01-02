// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Non-destructive offline processing of clips (#141, docs/features/offline-processing.md): a stack of built-in audio
// processes and plug-in effects per clip that renders into a new media file while the original file stays as it is.
#include "engine/document/document.h"
#include "engine/schema.h"
#include "engine/time/tempomap.h"
#include "plugin/extensions.h"

#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace gnubase::engine
{
	class CommandContext;
	class Engine;
	class JobContext;
	class ProjectModel;

	// clip.addProcess, clip.setProcess, clip.removeProcess and clip.moveProcess as cancellable jobs,
	// clip.makeProcessingPermanent, and the internal clip.applyProcessing the jobs finish with.
	void registerOfflineProcessingCommands(ProjectModel& model, Engine& engine);

	// The clip that a command's parameters name, by clip or by event, an audio event that plays it.
	const Clip& clipOf(const Project& project, const Json& parameters);

	// Throws a CommandError if a locked event or part or a frozen track plays the clip, or with newVersion, an audio
	// event, if it is that event.
	void requireEditable(const Project& project, const Clip& clip, ObjectId newVersion);

	// Changes the ids of the Insert Silence processes that a process's section and envelope points name.
	void remapOfflinePositions(OfflineProcess& process, const std::map<ObjectId, ObjectId>& ids);

	// Starts the job that renders stack as clip's processes. The stack is checked; the source file is the clip's own
	// while it has no processes, else its sourceMedia. The command's sharedCopies says whether they become those of a
	// new version of the clip for its event only (reference manual pp. 387-388, 575). A clip with an extension refuses
	// all but the commands of extensions.
	Json startProcessing(ProjectModel& model, Engine& engine, CommandContext& context, const Clip& clip,
		std::vector<OfflineProcess> stack, bool extension = false);

	// The processes at the start of a stack that the clip already renders into the file it plays, so that rendering
	// only the new processes after them gives the same result.
	struct OfflineRenderPrefix
	{
		std::vector<OfflineProcess> processes;
		MediaFile media;
	};

	// [job thread] Renders the stack's active processes, in order, from the source file into one new file each in
	// folder and returns the last one, or source without any. The others are deleted as the next is made; written has
	// those that are left, also when it throws. An extension without edits gets those that its plugin starts with.
	// media has the files of the stack's paste processes; progressBase and progressSpan place the job's progress.
	// With rendered, its processes are the stack's first ones and media is the file they render, so only the rest
	// render, starting from that file.
	MediaFile renderProcesses(Engine& engine, JobContext& job, const MediaFile& source,
		std::vector<OfflineProcess>& stack, const std::filesystem::path& folder, std::vector<std::string>& written,
		const std::map<ObjectId, MediaFile>& media = {}, double progressBase = 0.0, double progressSpan = 0.95,
		const OfflineRenderPrefix* rendered = nullptr, const plugin::MusicalContent* musical = nullptr);

	// [job thread] The same, and returns the parameters of the clip.applyProcessing that makes the result the clip's
	// file and processes, with the others that are given. Adds the files that are left to written, also when it throws.
	Json renderForClip(Engine& engine, JobContext& job, const MediaFile& source, std::vector<OfflineProcess> stack,
		const std::filesystem::path& folder, Json parameters, const std::map<ObjectId, MediaFile>& media,
		const OfflineRenderPrefix* rendered, const plugin::MusicalContent* musical, std::vector<std::string>& written,
		double progressBase = 0.0, double progressSpan = 0.95);

	// [job thread] The same with that command, whose result it returns. Deletes the files if it throws.
	Json renderClip(Engine& engine, JobContext& job, const MediaFile& source, std::vector<OfflineProcess> stack,
		const std::filesystem::path& folder, Json parameters, const std::map<ObjectId, MediaFile>& media = {},
		const OfflineRenderPrefix* rendered = nullptr, const plugin::MusicalContent* musical = nullptr);

	// The media files that paste processes use, by media file id; on job threads, where the project isn't reachable.
	using OfflineMediaMap = std::map<ObjectId, MediaFile>;

	// If stack is clip's processes with more at the end, and the file clip plays renders the processes it has, those
	// processes and that file.
	std::optional<OfflineRenderPrefix> renderedPrefix(const Project& project, const Clip& clip,
		const std::vector<OfflineProcess>& stack, const MediaFile& source, const OfflineMediaMap& media = {});

	// The media files that the paste processes of a stack use.
	std::vector<ObjectId> offlineMediaIds(const std::vector<OfflineProcess>& processes);
	// The media files of the paste processes that project has.
	OfflineMediaMap offlineMedia(const Project& project, const std::vector<OfflineProcess>& processes);
	void addOfflineMedia(OfflineMediaMap& media, const Project& project, const std::vector<OfflineProcess>& processes);

	// Sample data of Draw processes in settings: 32-bit little-endian floats as base64.
	std::string encodeSampleData(const std::vector<float>& samples);
	std::vector<float> decodeSampleData(const std::string& text, size_t samples);

	// Where the frames of a clip's source file are in the file its processes render: apart from where they were only
	// with active processes that change the length (Cut, Delete, Insert Silence, Paste, Resample, Time Stretch, Pitch
	// Shift without time correction and a plug-in effect's tail).
	struct OfflineFrames
	{
		// The section of a process, in frames of the audio it gets, and how long it is after the process.
		struct Change
		{
			time::Samples start = 0;
			time::Samples end = 0;
			time::Samples length = 0; // the section's afterwards
			ObjectId process = 0;     // the process's id, for an Insert Silence

			bool insertion() const { return end == start; }
			double ratio() const { return static_cast<double>(length) / static_cast<double>(end - start); }
		};

		OfflineFrames(const std::vector<OfflineProcess>& processes, time::Samples sourceLength, double rate,
			const OfflineMediaMap* referencedMedia = nullptr);

		// Puts another process after the others.
		void add(const OfflineProcess& process);

		// The section that another process after the others would work on. Insert Silence's section is empty at its
		// position; the others' have at least one frame. A section that the processes before it took away is empty and
		// has no length, so the process does nothing. A position in an inserted silence that isn't there stays on its
		// source frame, so only the part of a section outside that silence is left.
		Change section(const OfflineProcess& process) const;

		double fromSource(double frame) const;
		double toSource(double frame) const;
		// toSource with the first count changes only.
		double toSource(double frame, size_t count) const;

		// Where position is in the audio these processes render; none when it lies in an inserted silence that isn't
		// one of these changes.
		std::optional<double> resolve(const OfflinePosition& position) const;
		// The extended source position of a frame of the rendered audio.
		OfflinePosition toPosition(double frame) const;

		// The source frames where one of the changes starts or ends.
		std::vector<double> breaks() const;
		// The frames of the rendered audio where one of the changes starts or ends.
		std::vector<double> renderedBreaks() const;
		bool sameChanges(const OfflineFrames& other) const;

		// Whether a rendered file length frames long is these processes': conforming rounds the source's and the
		// rendered file's length each by itself, which can make them a few frames different.
		bool fits(time::Samples renderedLength) const;

		std::vector<Change> changes; // of the processes that change the length, in their order
		time::Samples length = 0;    // the rendered file's
		double sourceSampleRate = 0.0;
		const OfflineMediaMap* media = nullptr;
	};

	// Whether type is a process this version renders; a project file from a later version can have others.
	bool isOfflineProcessType(const std::string& type);

	// A process's settings JSON text with defaults filled in and checked against source audio with channels, length
	// samples long, and project's media files for Paste;
	// throws CommandError when they don't fit. Project loading leaves out a process whose settings it refuses.
	std::string normalizedOfflineSettings(const std::string& type, const std::string& settings, int channels,
		time::Samples length, const Project* project = nullptr);
}
