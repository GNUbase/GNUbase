// SPDX-License-Identifier: GPL-3.0-or-later
// Video tracks and their events (#198, reference manual pp. 166, 1526-1542). videoEvent.add, videoEvent.set and
// videoEvent.remove change the project, so each is one undo step and changes nothing if it fails (ProjectModel::add).
// videoEvent.list, video.list and video.frameAt are queries; video.adoptFrameRate changes the project's frame rate to a
// video file's. videotrack.h describes the model; docs/features/video.md the whole feature.
#include "engine/document/videotrack.h"

#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/media/video.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <locale>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		std::string idText(ObjectId id)
		{
			return std::to_string(id);
		}

		// A frame rate in the shortest form: 20, 20.5.
		std::string fpsText(double framesPerSecond)
		{
			std::ostringstream text;
			text.imbue(std::locale::classic());
			text.precision(9);
			text << framesPerSecond;
			return text.str();
		}

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		const Track& videoTrack(const Project& project, ObjectId id)
		{
			const auto found = project.trackById.find(id);
			require(found != project.trackById.end(), "no track " + idText(id));
			require(found->second.type == TrackType::Video, "track " + idText(id) + " is not a video track");
			return found->second;
		}

		VideoEvent& findEvent(Project& project, ObjectId id)
		{
			const auto found = project.videoEvents.find(id);
			require(found != project.videoEvents.end(), "no video event " + idText(id));
			return found->second;
		}

		const VideoStream& videoOf(const Project& project, ObjectId id)
		{
			const auto found = project.media.find(id);
			require(found != project.media.end(), "no media file " + idText(id));
			if (!found->second.video.has_value())
				throw CommandError("media file " + idText(id) + " has no video stream to play");
			return found->second.video.value();
		}

		time::Samples samples(const Project& project, const time::Position& position)
		{
			return time::toSamples(position, project.tempo, project.sampleRate);
		}

		time::Position fromSamples(const Project& project, const Track& track, time::Samples position)
		{
			return time::rebase({time::TimeBase::Linear, position}, track.timeBase, project.tempo, project.sampleRate);
		}

		// A position parameter: ticks or samples in the track's time base, or "cursor". At most the longest project's
		// end, so that locating to it can't fail (#686).
		time::Position position(const Project& project, const Track& track, const Json& value, const std::string& name,
			CommandContext& context)
		{
			if (value.is_string())
			{
				require(value.get<std::string>() == "cursor", name + " must be a position or \"cursor\"");
				const Json cursor = context.call("transport.get");
				return fromSamples(project, track, cursor.at("position").get<time::Samples>());
			}
			const auto position = value.get<int64_t>();
			require(position >= 0, name + " must not be negative");
			const int64_t longest = longestPosition(project, track.timeBase);
			require(
				position <= longest, name + " must be at most " + std::to_string(longest) + ", the longest project");
			return {track.timeBase, position};
		}

		// The end at least one sample after the position, as the commands make it.
		void requireRange(const Project& project, const Track& track, const VideoEvent& event)
		{
			require(samples(project, event.end) > samples(project, event.position),
				"a video event's end must be at least one sample after its position");
			require(event.end.value <= longestPosition(project, track.timeBase),
				"end must be at most the longest project's end");
		}

		// The video track a command works on: the given one, or the lowest one; 0 if there is none.
		ObjectId trackFor(const Project& project, const Json& parameters)
		{
			if (parameters.contains("track"))
				return videoTrack(project, parameters.at("track").get<ObjectId>()).id;
			const std::vector<ObjectId> tracks = videoTracks(project);
			return tracks.empty() ? 0 : tracks.back();
		}

		Json eventJson(const Project& project, const VideoEvent& event)
		{
			Json json = toJson(event);
			json["positionSamples"] = samples(project, event.position);
			json["endSamples"] = samples(project, event.end);
			return json;
		}

		bool sameEvent(const VideoEvent& a, const VideoEvent& b)
		{
			return std::tie(a.id, a.track, a.position.value, a.position.base, a.end.value, a.end.base, a.media,
					   a.offset, a.lock) ==
				std::tie(b.id, b.track, b.position.value, b.position.base, b.end.value, b.end.base, b.media, b.offset,
					b.lock);
		}

		// The video events of a track in timeline order.
		std::vector<const VideoEvent*> eventsOf(const Project& project, ObjectId track)
		{
			std::vector<const VideoEvent*> events;
			for (const auto& [id, event] : project.videoEvents)
				if (event.track == track)
					events.push_back(&event);
			std::sort(events.begin(), events.end(),
				[](const VideoEvent* a, const VideoEvent* b)
				{
					return std::tie(a->position.value, a->end.value, a->id) <
						std::tie(b->position.value, b->end.value, b->id);
				});
			return events;
		}

		// Whether a track is muted, in itself or in a folder around it whose own mute silences the tracks inside
		// (#2726).
		bool mutedTrack(const Project& project, ObjectId track)
		{
			if (project.trackById.at(track).mute)
				return true;
			for (ObjectId folder = project.trackById.at(track).parent; folder != 0;)
			{
				const Track& around = project.trackById.at(folder);
				if (around.mute)
					return true;
				folder = around.parent;
			}
			return false;
		}

		// The video track that plays: the lowest one that is not muted and has video events; 0 if there is none.
		ObjectId playingTrack(const Project& project)
		{
			ObjectId playing = 0;
			for (const ObjectId track : videoTracks(project))
				if (!mutedTrack(project, track) &&
					std::any_of(project.videoEvents.begin(), project.videoEvents.end(),
						[track](const auto& entry) { return entry.second.track == track; }))
					playing = track;
			return playing;
		}

		Json addEvent(Project& project, CommandContext& context, ObjectId trackId)
		{
			const Json& parameters = context.parameters();
			const Track& track = project.trackById.at(trackId);
			require(!track.lock, "track " + idText(trackId) + " is locked");
			VideoEvent event;
			event.track = trackId;
			event.media = parameters.at("media").get<ObjectId>();
			const VideoStream& video = videoOf(project, event.media);
			event.position = parameters.contains("position")
				? position(project, track, parameters.at("position"), "position", context)
				: fromSamples(project, track, context.call("transport.get").at("position").get<time::Samples>());
			if (parameters.contains("offset"))
			{
				const auto offset = parameters.at("offset").get<int64_t>();
				require(offset >= 0 && offset < video.frames,
					"offset must be 0 to " + std::to_string(video.frames - 1) + ", the frames of media file " +
						idText(event.media));
				event.offset = offset;
			}
			if (parameters.contains("end"))
			{
				event.end = position(project, track, parameters.at("end"), "end", context);
			}
			else
			{
				// The rest of the video from the event's offset: its frames at its own rate, in the track's time base.
				const double seconds = static_cast<double>(video.frames - event.offset) / video.framesPerSecond;
				event.end = fromSamples(project, track,
					samples(project, event.position) +
						static_cast<time::Samples>(std::llround(seconds * project.sampleRate)));
			}
			requireRange(project, track, event);
			event.id = project.newId();
			project.videoEvents[event.id] = event;
			Json result = {{"event", eventJson(project, event)}};
			context.emit("videoEvent.added", result);
			return result;
		}

		Json setEvent(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const VideoEvent& stored = findEvent(project, parameters.at("event").get<ObjectId>());
			const bool unlockOnly = parameters.size() == 2 && parameters.contains("event") &&
				parameters.contains("lock") && !parameters.at("lock").get<bool>();
			require(unlockOnly || (!stored.lock && !trackLocked(project, stored.track)),
				"video event " + idText(stored.id) + " is locked");
			VideoEvent event = stored;
			if (parameters.contains("track"))
			{
				const Track& target = videoTrack(project, parameters.at("track").get<ObjectId>());
				require(!target.lock, "track " + idText(target.id) + " is locked");
				if (target.id != event.track)
				{
					event.position = time::rebase(event.position, target.timeBase, project.tempo, project.sampleRate);
					event.end = time::rebase(event.end, target.timeBase, project.tempo, project.sampleRate);
					keepMinimumLength(project, event); // rounding may have left it shorter than a sample
					event.track = target.id;
				}
			}
			const Track& track = project.trackById.at(event.track);
			if (parameters.contains("position"))
			{
				const time::Position start = position(project, track, parameters.at("position"), "position", context);
				const int64_t length = event.end.value - event.position.value;
				event.position = start;
				if (!parameters.contains("end"))
					event.end = {track.timeBase, start.value + length};
			}
			if (parameters.contains("end"))
				event.end = position(project, track, parameters.at("end"), "end", context);
			requireRange(project, track, event);
			if (parameters.contains("offset"))
			{
				const VideoStream& video = videoOf(project, event.media);
				const auto offset = parameters.at("offset").get<int64_t>();
				require(offset >= 0 && offset < video.frames,
					"offset must be 0 to " + std::to_string(video.frames - 1) + ", the frames of media file " +
						idText(event.media));
				event.offset = offset;
			}
			if (parameters.contains("lock"))
				event.lock = parameters.at("lock").get<bool>();
			if (sameEvent(event, stored))
			{
				context.markUnchanged();
				return {{"event", eventJson(project, stored)}};
			}
			project.videoEvents.at(event.id) = event;
			Json result = {{"event", eventJson(project, event)}};
			context.emit("videoEvent.changed", result);
			return result;
		}

		// The media file whose frame rate the project adopts: the given one, or the first video event's on the upper
		// video track that has one (reference manual p. 1529).
		ObjectId mediaForFrameRate(const Project& project, const Json& parameters)
		{
			if (parameters.contains("media"))
			{
				const auto id = parameters.at("media").get<ObjectId>();
				require(project.media.count(id) != 0, "the project has no such media file");
				return id;
			}
			ObjectId found = 0;
			for (const ObjectId track : videoTracks(project))
				for (const VideoEvent* event : eventsOf(project, track))
					if (found == 0)
						found = event->media;
			if (found == 0)
				throw CommandError("the project has no video event to take a frame rate from");
			return found;
		}

		// The project frame rate a video file's true rate maps to, for video.frameRateFromVideo and
		// video.adoptFrameRate: refused for a variable frame rate and a rate none of the supported ones follows.
		time::FrameRate adoptedRate(const Project& project, const Json& parameters)
		{
			const ObjectId mediaId = mediaForFrameRate(project, parameters);
			const VideoStream& video = videoOf(project, mediaId);
			require(!video.variableFrameRate, "the video has a variable frame rate, which a project can't follow");
			const double fps = video.framesPerSecond;
			const std::optional<time::FrameRate> rate = time::frameRateFor(fps);
			if (!rate.has_value())
				throw CommandError("a project can't run at the video's frame rate of " + fpsText(fps) + " fps");
			return *rate;
		}
	}

	PlayingVideo videoAt(const Project& project, time::Samples position)
	{
		// The lower track plays when it has video events (reference manual p. 1530), also where it has a gap: the upper
		// track plays only when the lower one is muted or moved.
		const ObjectId track = playingTrack(project);
		if (track == 0)
			return {};
		PlayingVideo playing;
		for (const VideoEvent* event : eventsOf(project, track))
			if (samples(project, event->position) <= position && position < samples(project, event->end))
				playing = {track, event->id};
		return playing;
	}

	std::optional<VideoFrame> frameAt(const Project& project, const VideoEvent& event, time::Samples position)
	{
		const VideoStream& video = videoOf(project, event.media);
		VideoFrame result;
		result.framesPerSecond = video.framesPerSecond;
		// The video's own rate when it is one the project supports (reference manual p. 1527), else the project's.
		result.rate = time::frameRateFor(video.framesPerSecond).value_or(project.setup.frameRate);
		const time::Samples start = samples(project, event.position);
		const double seconds = static_cast<double>(std::max<int64_t>(0, position - start)) / project.sampleRate;
		// The frame number follows the video's own rate; the supported rate only labels it.
		const double elapsed = seconds * video.framesPerSecond;
		const auto frame = event.offset + static_cast<int64_t>(std::floor(elapsed + 1e-6));
		if (frame < 0 || frame >= video.frames)
			return std::nullopt;
		result.frame = frame;
		result.timecode = time::fromFrameNumber(result.frame, result.rate);
		return result;
	}

	Json videoEventsJson(const Project& project)
	{
		Json events = Json::array();
		for (const ObjectId track : videoTracks(project))
			for (const VideoEvent* event : eventsOf(project, track))
				events.push_back(eventJson(project, *event));
		return {{"events", std::move(events)}};
	}

	void ProjectModel::registerVideoCommands(Engine& engine)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json positionSchema = {{"type", {"integer", "string"}}};
		const Json eventResult = {
			{"type", "object"}, {"properties", {{"event", {{"type", "object"}}}}}, {"required", {"event"}}};
		const Json noResult = Json::object();

		add(engine,
			{"videoEvent.add", 1,
				"Adds a video event to a video track (default: the lowest one; without a video track one is added as "
				"track.add adds it, in the time base the user setting editing.defaultTimeBase gives new tracks, and a "
				"project has at most two video tracks). media is the pool media file whose video the event plays; it "
				"must "
				"have a video stream, which media.add reads from the file's headers. position is in the track's time "
				"base (ticks or samples; project.get reports each track's timeBase) or \"cursor\" (the default), and "
				"end, "
				"at least one sample after the position, defaults to the end of the rest of the video from offset. "
				"offset is how many frames into the video the event starts, 0 by default. Positions and ends are at "
				"most the longest project's end (see audioEvent.add). A locked track refuses the event. Emits "
				"videoEvent.added.",
				objectSchema({{"track", idSchema}, {"media", idSchema}, {"position", positionSchema},
								 {"end", positionSchema}, {"offset", {{"type", "integer"}, {"minimum", 0}}}},
					{"media"}),
				eventResult, false},
			[this](Project& project, CommandContext& context)
			{
				ObjectId track = trackFor(project, context.parameters());
				if (track == 0)
					track = runEdit("track.add", project, {{"type", "video"}}, context)
								.at("track")
								.at("id")
								.get<ObjectId>();
				return addEvent(project, context, track);
			});
		add(engine,
			{"videoEvent.set", 1,
				"Changes a video event: moves it (position, in the track's time base or \"cursor\"; it keeps its "
				"length "
				"unless end is given, at most the longest project's end as in videoEvent.add), moves it to another "
				"video "
				"track (track, rebased), trims it (end), starts it offset frames into the video (offset), and locks or "
				"unlocks it (lock). A locked event or a locked track refuses every change but unlocking the event. "
				"Emits "
				"videoEvent.changed.",
				objectSchema(
					{{"event", idSchema}, {"track", idSchema}, {"position", positionSchema}, {"end", positionSchema},
						{"offset", {{"type", "integer"}, {"minimum", 0}}}, {"lock", {{"type", "boolean"}}}},
					{"event"}),
				eventResult, false},
			[](Project& project, CommandContext& context) { return setEvent(project, context); });
		add(engine,
			{"videoEvent.remove", 1,
				"Removes a video event. A locked event or a locked track refuses. Emits videoEvent.removed.",
				objectSchema({{"event", idSchema}}, {"event"}), noResult, false},
			[](Project& project, CommandContext& context)
			{
				const ObjectId id = context.parameters().at("event").get<ObjectId>();
				const VideoEvent& event = findEvent(project, id);
				require(!event.lock && !trackLocked(project, event.track), "video event " + idText(id) + " is locked");
				project.videoEvents.erase(id);
				context.emit("videoEvent.removed", {{"event", id}});
				return Json::object();
			});
		add(engine,
			{"videoEvent.list", 1,
				"The video events of a video track (default: every video track's, in timeline order), each with its "
				"position and end also in samples (positionSamples, endSamples).",
				objectSchema({{"track", idSchema}}),
				{{"type", "object"}, {"properties", {{"events", {{"type", "array"}, {"items", {{"type", "object"}}}}}}},
					{"required", {"events"}}},
				true},
			[](const Project& project, CommandContext& context) -> Json
			{
				Json events = Json::array();
				if (context.parameters().contains("track"))
				{
					const ObjectId track = videoTrack(project, context.parameters().at("track").get<ObjectId>()).id;
					for (const VideoEvent* event : eventsOf(project, track))
						events.push_back(eventJson(project, *event));
				}
				else
				{
					for (const ObjectId track : videoTracks(project))
						for (const VideoEvent* event : eventsOf(project, track))
							events.push_back(eventJson(project, *event));
				}
				return {{"events", std::move(events)}};
			});
		add(engine,
			{"video.list", 1,
				"The project's video tracks in track list order from top to bottom, and playing: the lowest one that "
				"is "
				"not muted (in itself or in a folder around it) and has video events, which is the one whose video "
				"plays (reference manual p. 1530; mute the lower track to play the upper one's). 0 when the project "
				"has no video track.",
				CommandInfo{}.parameters,
				{{"type", "object"},
					{"properties",
						{{"tracks", {{"type", "array"}, {"items", idSchema}}}, {"playing", {{"type", "integer"}}}}},
					{"required", {"tracks", "playing"}}},
				true},
			[](const Project& project, CommandContext&) -> Json
			{
				Json tracks = Json::array();
				for (const ObjectId track : videoTracks(project))
					tracks.push_back(track);
				return {{"tracks", std::move(tracks)}, {"playing", playingTrack(project)}};
			});
		add(engine,
			{"video.frameAt", 1,
				"The frame of the video that plays at a project position (position in samples, default: the cursor): "
				"the video event covering the position on the lowest video track that is not muted (in itself or in a "
				"folder around it) and has video events (video.list's playing track; reference manual p. 1530), with "
				"the frame number in the video (the event's offset plus the frames the position is into the event, "
				"counted at the video's own framesPerSecond), the video's true rate in framesPerSecond, the frame rate "
				"its timecode label counts at (frameRate, by name, the video's own when it is one of the project's "
				"supported ones, reference manual p. 1527, else the project's), and the frame's timecode label. track, "
				"event, frame, framesPerSecond, frameRate and timecode are null when no video plays at the position, "
				"including where the playing track has no event and past the video's last frame.",
				objectSchema({{"position", {{"type", "integer"}, {"minimum", 0}}}}),
				{{"type", "object"},
					{"properties",
						{{"track", {{"type", {"integer", "null"}}}}, {"event", {{"type", {"integer", "null"}}}},
							{"frame", {{"type", {"integer", "null"}}}},
							{"framesPerSecond", {{"type", {"number", "null"}}}},
							{"frameRate", {{"type", {"string", "null"}}}},
							{"timecode", {{"type", {"string", "null"}}}}}}},
				true},
			[](const Project& project, CommandContext& context) -> Json
			{
				Json none = {{"track", nullptr}, {"event", nullptr}, {"frame", nullptr}, {"framesPerSecond", nullptr},
					{"frameRate", nullptr}, {"timecode", nullptr}};
				const time::Samples at = context.parameters().contains("position")
					? context.parameters().at("position").get<time::Samples>()
					: context.call("transport.get").at("position").get<time::Samples>();
				const PlayingVideo playing = videoAt(project, at);
				if (playing.event == 0)
					return none;
				const VideoEvent& event = project.videoEvents.at(playing.event);
				const std::optional<VideoFrame> frame = frameAt(project, event, at);
				if (!frame)
					return none;
				return {{"track", playing.track}, {"event", playing.event}, {"frame", frame->frame},
					{"framesPerSecond", frame->framesPerSecond}, {"frameRate", time::frameRateName(frame->rate)},
					{"timecode", time::formatTimecode(frame->timecode, frame->rate)}};
			});
		add(engine,
			{"video.frameRateFromVideo", 1,
				"The project frame rate that video.adoptFrameRate would set from a video file (Get Frame Rate from "
				"Video, reference manual p. 1529), without changing the project: media is the pool media file "
				"(default: the first video event's on the upper video track). The video's true frame rate must be one "
				"of the project's supported ones (reference manual p. 1527): 23.976, 24, 24.975, 25, 29.97, "
				"29.97dfps, 30, 30dfps, 50, 59.94 or 60; a variable frame rate is refused, as video.adoptFrameRate "
				"refuses it. Returns the frame rate's name in frameRate. Emits nothing.",
				objectSchema({{"media", idSchema}}), objectSchema({{"frameRate", {{"type", "string"}}}}, {"frameRate"}),
				true},
			[](const Project& project, CommandContext& context) -> Json
			{ return {{"frameRate", time::frameRateName(adoptedRate(project, context.parameters()))}}; });
		add(engine,
			{"video.adoptFrameRate", 1,
				"Sets the project's frame rate to a video file's (Get Frame Rate from Video, reference manual p. "
				"1529): "
				"media is the pool media file (default: the first video event's on the upper video track). The "
				"video's "
				"true frame rate must be one of the project's supported ones (reference manual p. 1527): 23.976, 24, "
				"24.975, 25, 29.97, 29.97dfps, 30, 30dfps, 50, 59.94 or 60; a variable frame rate is refused. The "
				"project's positions stay where they are in real time, only their timecode labels change. Emits "
				"project.changed and snap.changed.",
				objectSchema({{"media", idSchema}}), objectSchema({{"frameRate", {{"type", "string"}}}}, {"frameRate"}),
				false},
			[](Project& project, CommandContext& context) -> Json
			{
				const time::FrameRate rate = adoptedRate(project, context.parameters());
				if (project.setup.frameRate == rate)
				{
					context.markUnchanged();
					return {{"frameRate", time::frameRateName(rate)}};
				}
				project.setup.frameRate = rate;
				Json changed = {{"name", project.name}, {"sampleRate", project.sampleRate},
					{"autoFades", toJson(project.autoFades)}, {"panLaw", panLawName(project.panLaw)},
					{"maxVolume", project.maxVolume}, {"colors", toJson(project.colors)},
					{"rootKey", rootKeyName(project.rootKey)}};
				changed.update(toJson(project.setup));
				context.emit("project.changed", changed);
				context.emit("snap.changed", toJson(project.snap));
				return {{"frameRate", time::frameRateName(rate)}};
			});
	}
}
