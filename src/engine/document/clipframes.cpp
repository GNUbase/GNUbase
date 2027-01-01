// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/clipframes.h"

#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		// The clip frames where an event's fade in ends and its fade out starts: fades last as long as they are heard,
		// through the clip's warp.
		using FadeEdges = std::pair<time::Samples, time::Samples>;

		FadeEdges fadeEdges(const Project& project, const AudioEvent& event)
		{
			const EventSpan span = eventSpan(project, event);
			const auto frame = [&](double samples)
			{
				return event.offset +
					std::clamp<time::Samples>(std::llround(eventFrames(project, event, samples)), 0, event.length);
			};
			return {frame(static_cast<double>(event.fadeIn.length) * span.ratio),
				frame(eventSamples(project, event, static_cast<double>(event.length)) -
					(static_cast<double>(event.fadeOut.length) * span.ratio))};
		}

		void moveClip(Clip& clip, const FrameMove& move, time::Samples oldLength, time::Samples length)
		{
			const auto gone = [&move](time::Samples frame) { return move.removed && move.removed(frame); };
			for (ClipRegion& region : clip.regions)
			{
				region.start = move.edge(region.start);
				region.end = move.edge(region.end);
			}
			clip.regions.erase(std::remove_if(clip.regions.begin(), clip.regions.end(),
								   [](const ClipRegion& region) { return region.start >= region.end; }),
				clip.regions.end());
			std::sort(clip.regions.begin(), clip.regions.end(), [](const ClipRegion& a, const ClipRegion& b)
				{ return std::tie(a.start, a.id) < std::tie(b.start, b.id); });
			// Shorter audio can bring two hitpoints to one frame: the first stays.
			time::Samples before = -1;
			clip.hitpoints.erase(std::remove_if(clip.hitpoints.begin(), clip.hitpoints.end(),
									 [&](Hitpoint& point)
									 {
										 if (gone(point.position))
											 return true;
										 point.position = move.anchor(point.position);
										 if (point.position <= before)
											 return true;
										 before = point.position;
										 return false;
									 }),
				clip.hitpoints.end());
			for (ClipPitchSegment& segment : clip.pitchSegments)
			{
				segment.start = move.edge(segment.start);
				segment.end = move.edge(segment.end);
			}
			clip.pitchSegments.erase(std::remove_if(clip.pitchSegments.begin(), clip.pitchSegments.end(),
										 [](const ClipPitchSegment& segment) { return segment.start >= segment.end; }),
				clip.pitchSegments.end());
			clip.fadeIn.length = move.edge(clip.fadeIn.length);
			clip.fadeOut.length = length - move.edge(oldLength - clip.fadeOut.length);
			if (clip.snapPoint.has_value())
				clip.snapPoint = std::min(move.edge(*clip.snapPoint), std::max<time::Samples>(0, length - 1));
		}
	}

	ObjectId replaceClipMedia(Project& project, ProjectModel& model, CommandContext& context,
		const ClipReplacement& replacement, const std::function<void(Clip&)>& change)
	{
		static const FrameMove still{
			[](time::Samples frame) { return frame; }, [](time::Samples frame) { return frame; }, {}};
		const FrameMove& move = replacement.move != nullptr ? *replacement.move : still;
		const ObjectId original = replacement.clip;
		const bool all = replacement.event == 0;
		const MediaFile media = project.media.at(replacement.media);
		std::map<ObjectId, FadeEdges> fades;
		if (replacement.move != nullptr)
			forEveryAudioEvent(project,
				[&](const AudioEvent& event)
				{
					if (event.clip != original || (!all && event.id != replacement.event))
						return;
					const auto [fadeInEnd, fadeOutStart] = fadeEdges(project, event);
					fades[event.id] = {move.edge(fadeInEnd), move.edge(fadeOutStart)};
				});
		Clip clip = project.clips.at(original);
		const time::Samples oldLength = project.media.at(clip.media).length;
		project.replacedMedia.insert(clip.media);
		clip.media = media.id;
		if (!all)
		{
			clip.id = project.newId();
			project.audioEvents.at(replacement.event).clip = clip.id;
			for (ClipRegion& region : clip.regions)
				region.id = project.newId();
		}
		moveClip(clip, move, oldLength, media.length);
		change(clip);
		project.clips[clip.id] = clip;
		context.emit(all ? "clip.changed" : "clip.added", {{"clip", toJson(project, clip)}});
		std::vector<ObjectId> removed;
		forEveryEventAndPart(
			project,
			[&](AudioEvent& event, bool active)
			{
				if (event.clip != clip.id)
					return;
				time::Samples end = move.edge(event.offset + event.length);
				event.offset = move.edge(event.offset);
				if (!move.removed && event.length > 0)
				{
					event.offset = std::min(event.offset, media.length - 1);
					end = std::max(end, event.offset + 1);
				}
				event.length = end - event.offset;
				if (event.length == 0)
					removed.push_back(event.id);
				const auto room = event.length > 0 ? fadeRoom(project, event) : 0;
				if (replacement.move != nullptr)
				{
					const auto [fadeInEnd, fadeOutStart] = fades.at(event.id);
					const double ratio = project.sampleRate / media.sampleRate;
					const auto played = [&](time::Samples frame)
					{
						return frame == end
							? room
							: std::llround(
								  eventSamples(project, event, static_cast<double>(frame - event.offset)) / ratio);
					};
					event.fadeIn.length = std::clamp<time::Samples>(played(fadeInEnd), 0, room);
					event.fadeOut.length =
						std::clamp<time::Samples>(room - played(fadeOutStart), 0, room - event.fadeIn.length);
				}
				event.crossfade.length = std::min(event.crossfade.length, room);
				for (VolumePoint& point : event.volumeCurve)
					point.position = std::min(move.edge(point.position), media.length);
				if (event.snapPoint)
					event.snapPoint =
						std::clamp(move.edge(*event.snapPoint), event.offset, std::max(event.offset, end - 1));
				event.quantizeOrigin.reset();
				event.sliceOrigin.reset();
				event.slicedFrom = 0;
				if (eventSpan(project, event).end > time::g_maxPosition)
					throw CommandError("the edited event exceeds the project end");
				if (active && event.length > 0)
					context.emit("audioEvent.changed", {{"event", toJson(event)}});
			},
			[](const auto&, bool) {}, [](const auto&, bool) {});
		for (const ObjectId id : removed)
			if (project.audioEvents.count(id) != 0)
				model.runEdit("event.remove", project, {{"events", {id}}}, context);
		for (auto& [id, track] : project.trackById)
		{
			bool changed = false;
			for (TrackVersion& version : track.versions)
			{
				for (const AudioEvent& event : version.audioEvents)
					changed = changed || event.clip == clip.id;
				version.audioEvents.erase(std::remove_if(version.audioEvents.begin(), version.audioEvents.end(),
											  [](const AudioEvent& event) { return event.length == 0; }),
					version.audioEvents.end());
			}
			if (changed)
				context.emit("track.changed", {{"track", toJson(track)}});
		}
		std::map<ObjectId, time::Samples> lengths;
		forEveryAudioEvent(project,
			[&](const AudioEvent& event)
			{
				if (event.clip == clip.id)
					lengths[event.id] = fadeRoom(project, event);
			});
		forEveryEventAndPart(
			project,
			[&](AudioEvent& event, bool active)
			{
				const auto before = event.crossfade.outLength;
				if (const auto from = lengths.find(event.crossfade.from); from != lengths.end())
					event.crossfade.outLength = std::min(event.crossfade.outLength, from->second);
				if (std::find(removed.begin(), removed.end(), event.crossfade.from) != removed.end())
				{
					event.crossfade = Crossfade();
				}
				if (active && before != event.crossfade.outLength)
					context.emit("audioEvent.changed", {{"event", toJson(event)}});
			},
			[](const auto&, bool) {}, [](const auto&, bool) {});
		return clip.id;
	}
}
