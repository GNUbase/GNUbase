// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Non-destructive offline processing of clips (#141, docs/features/offline-processing.md): a stack of built-in audio
// processes per clip that renders into a new media file while the original file stays as it is.
#include "engine/document/document.h"
#include "engine/schema.h"
#include "engine/time/tempomap.h"

#include <cstddef>
#include <filesystem>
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

	// Starts the job that renders stack as clip's processes. The stack is checked; the source file is the clip's own
	// while it has no processes, else its sourceMedia. The command's sharedCopies says whether they become those of a
	// new version of the clip for its event only (reference manual pp. 387-388, 575). A clip with an extension refuses
	// all but the commands of extensions.
	Json startProcessing(ProjectModel& model, Engine& engine, CommandContext& context, const Clip& clip,
		std::vector<OfflineProcess> stack, bool extension = false);

	// [job thread] Renders the stack's active processes, in order, from the source file into one new file each in
	// folder and returns the last one, or source without any. The others are deleted as the next is made; written has
	// those that are left, also when it throws. An extension without edits gets those that its plugin starts with.
	MediaFile renderProcesses(Engine& engine, JobContext& job, const MediaFile& source,
		std::vector<OfflineProcess>& stack, const std::filesystem::path& folder, std::vector<std::string>& written);

	// [job thread] The same, and makes the result the clip's file and processes with clip.applyProcessing, whose other
	// parameters are given. Returns that command's result.
	Json renderClip(Engine& engine, JobContext& job, const MediaFile& source, std::vector<OfflineProcess> stack,
		const std::filesystem::path& folder, Json parameters);

	// Where the frames of a clip's source file are in the file its processes render: apart from where they were only
	// with active processes that change the length (Resample, Time Stretch, Pitch Shift without time correction).
	struct OfflineFrames
	{
		// The section of a process, in frames of the audio it gets, and how long it is after the process.
		struct Change
		{
			time::Samples start = 0;
			time::Samples end = 0;
			time::Samples length = 0; // the section's afterwards

			double ratio() const { return static_cast<double>(length) / static_cast<double>(end - start); }
		};

		OfflineFrames(const std::vector<OfflineProcess>& processes, time::Samples sourceLength);

		// Puts another process after the others.
		void add(const OfflineProcess& process);

		// The section that another process after the others would work on: at least one frame.
		Change section(const OfflineProcess& process) const;

		double fromSource(double frame) const;
		double toSource(double frame) const;
		// toSource with the first count changes only.
		double toSource(double frame, size_t count) const;

		// The source frames where one of the changes starts or ends.
		std::vector<double> breaks() const;
		bool sameChanges(const OfflineFrames& other) const;

		// Whether a rendered file length frames long is these processes': conforming rounds the source's and the
		// rendered file's length each by itself, which can make them a few frames different.
		bool fits(time::Samples renderedLength) const;

		std::vector<Change> changes; // of the processes that change the length, in their order
		time::Samples length = 0;    // the rendered file's
	};

	// Whether type is a process this version renders; a project file from a later version can have others.
	bool isOfflineProcessType(const std::string& type);

	// A process's settings JSON text with defaults filled in and checked against source audio with channels, length
	// samples long;
	// throws CommandError when they don't fit. Project loading leaves out a process whose settings it refuses.
	std::string normalizedOfflineSettings(
		const std::string& type, const std::string& settings, int channels, time::Samples length);
}
