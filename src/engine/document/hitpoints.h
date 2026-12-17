// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/midi/quantizesettings.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

// Hitpoints and slices (#143, docs/features/hitpoints.md): finding where sounds start in a clip, editing and filtering
// those positions, and making slices, events, regions, markers, a groove and MIDI notes of them.
namespace gnubase::engine
{
	class Engine;
	class CommandContext;
	class JobContext;
	class Jobs;
	class ProjectModel;

	// The onsets of a media file as hitpoints, intensities relative to the sharpest. Reads the file; throws
	// CommandError if it can't. With a job, checks for job.cancel and reports its progress between blocks.
	std::vector<Hitpoint> detectHitpoints(const MediaFile& media, JobContext* job = nullptr);

	// The job clip.detectHitpoints starts: reads the clip's file, then sets what it found with clip.setHitpoints,
	// refusing a clip removed meanwhile, another project opened, the media relinked or the hitpoints edited. While one
	// runs that started from the clip as it is now, it is that job, whichever step that has. The automatic detection
	// on import or record (editing.automaticHitpointDetection, reference manual pp. 637, 1598) starts the same job for
	// the clip just added, with step false, so that the detected hitpoints are analysis the history doesn't record;
	// the command itself records the undo step Detect hitpoints. Returns the job as job.get shows it.
	Json startDetectHitpointsJob(ProjectModel& model, Jobs& jobs, ObjectId clip, bool step = true);

	// Whether the user setting editing.automaticHitpointDetection is on (reference manual p. 1598): imported or newly
	// recorded audio gets its hitpoints detected automatically.
	bool automaticHitpointDetection(CommandContext& context);

	// The Beats filter's beat values (reference manual p. 638, #753): "off" and the note values it offers, and the
	// text it stores them as. parseHitpointBeats leaves beats empty for "off" and returns false for another text.
	const std::vector<std::string>& hitpointBeatsNames();
	std::string hitpointBeatsText(const std::optional<midi::NoteValue>& beats);
	bool parseHitpointBeats(const std::string& text, std::optional<midi::NoteValue>& beats);

	// The groove of an audio event's hitpoints that count (event.fromHitpoints with groove, quantize.extractGroove): a
	// position at each, the groove as long as the event and its origin the tick where the event starts. Throws
	// CommandError when the event has none.
	struct HitpointGroove
	{
		midi::Groove groove;
		time::Ticks origin = 0;
	};
	HitpointGroove hitpointGroove(const Project& project, const AudioEvent& event);

	// The hitpoints that count of the clips that have a Beats filter, by clip id.
	std::map<ObjectId, std::vector<bool>> beatFilterStates(const Project& project);

	// Announces clip.changed for the clips that still have a Beats filter, were not themselves edited, and whose
	// hitpoints that count differ from before (beatFilterStates), as when a tempo, time signature or event move
	// changes their grid.
	void announceBeatFilterChanges(const std::map<ObjectId, std::vector<bool>>& before,
		const std::map<ObjectId, Clip>& beforeClips, const Project& project, CommandContext& context);

	// clip.detectHitpoints (a job), clip.setHitpoints, clip.setHitpointFilter, clip.addHitpoint, clip.setHitpoint,
	// clip.removeHitpoints, event.fromHitpoints, event.closeGaps, event.deleteOverlaps, track.divideAtHitpoints and
	// track.locateNextHitpoint and track.locatePreviousHitpoint.
	void registerHitpointCommands(ProjectModel& model, Engine& engine, Jobs& jobs);
}
