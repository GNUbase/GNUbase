// SPDX-License-Identifier: GPL-3.0-or-later
// Tidying up lanes after comping (#2894, reference manual pp. 227-228): track.cleanUpLanes removes what other takes
// hide and closes empty lanes, track.fromLanes makes a track of each lane. Each is one undo step made of the commands
// a client would send. docs/features/comping.md describes them.
#include "engine/document/lanes.h"

#include "engine/audio/playback.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <set>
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

		// A stretch of the timeline in project samples, and several, sorted and apart from each other.
		struct Stretch
		{
			time::Samples start = 0;
			time::Samples end = 0;
		};
		using Stretches = std::vector<Stretch>;

		// Shorter than this, a stretch or a gap is only the rounding of a clip at another sample rate, as between the
		// pieces of a split.
		constexpr time::Samples g_shortest = 3;

		// The stretches together, joined where they overlap or less than gap lies between them.
		Stretches joined(Stretches stretches, time::Samples gap = 1)
		{
			std::sort(stretches.begin(), stretches.end(),
				[](const Stretch& a, const Stretch& b) { return a.start < b.start; });
			Stretches result;
			for (const Stretch& stretch : stretches)
			{
				if (stretch.end <= stretch.start)
					continue;
				if (!result.empty() && stretch.start - result.back().end < gap)
					result.back().end = std::max(result.back().end, stretch.end);
				else
					result.push_back(stretch);
			}
			return result;
		}

		// What covers leave free of a stretch.
		Stretches uncovered(const Stretch& whole, Stretches covers)
		{
			Stretches free;
			time::Samples at = whole.start;
			covers = joined(std::move(covers));
			covers.push_back({whole.end, whole.end});
			for (const Stretch& cover : covers)
			{
				const time::Samples end = std::min(cover.start, whole.end);
				if (end - at >= std::min(g_shortest, whole.end - whole.start))
					free.push_back({at, end});
				at = std::max(at, cover.end);
			}
			return free;
		}

		Stretch spanOf(const Project& project, const AudioEvent& event)
		{
			const EventSpan span = eventSpan(project, event);
			return {span.start, span.end};
		}

		// Of an audio or MIDI part.
		template <typename Part> Stretch spanOf(const Project& project, const Part& part)
		{
			const auto at = [&project](const time::Position& position)
			{ return time::toSamples(position, project.tempo, project.sampleRate); };
			return {at(part.position), at({part.position.base, part.position.value + part.length})};
		}

		// What an audio track plays.
		Playlist playlistOf(const Project& project, ObjectId track, bool mutedLikeDeleted)
		{
			const auto snapshot = compile(project, 0);
			for (const RenderChannel& channel : snapshot->channels)
				if (channel.id == project.trackById.at(track).channel)
					return makePlaylist(*snapshot, channel, mutedLikeDeleted);
			return {};
		}

		// Whether two entries play the same: the same frames of the same file with the same gain at the same time.
		bool same(const PlaylistEntry& a, const PlaylistEntry& b)
		{
			const auto curve = [](const GainPoint& x, const GainPoint& y)
			{ return x.position == y.position && x.gain == y.gain && x.curve == y.curve; };
			// The fades that change the gain between the entry's start and end.
			const auto ramps = [](const PlaylistEntry& entry)
			{
				std::vector<GainRamp> kept;
				std::copy_if(entry.ramps.begin(), entry.ramps.end(), std::back_inserter(kept),
					[&entry](const GainRamp& ramp)
					{ return ramp.out ? ramp.start < entry.end : ramp.end > entry.start; });
				return kept;
			};
			const std::vector<GainRamp> rampsA = ramps(a);
			const std::vector<GainRamp> rampsB = ramps(b);
			return std::tie(a.start, a.end, a.media, a.frame, a.gain, a.channels) ==
				std::tie(b.start, b.end, b.media, b.frame, b.gain, b.channels) &&
				std::equal(a.curve.begin(), a.curve.end(), b.curve.begin(), b.curve.end(), curve) &&
				std::equal(rampsA.begin(), rampsA.end(), rampsB.begin(), rampsB.end(),
					[](const GainRamp& x, const GainRamp& y)
					{
						return x.start == y.start && x.end == y.end && x.out == y.out && x.splice == y.splice &&
							x.curve == y.curve;
					});
		}

		bool same(const Playlist& a, const Playlist& b)
		{
			return std::equal(a.layers.begin(), a.layers.end(), b.layers.begin(), b.layers.end(),
				[](const PlaylistLayer& x, const PlaylistLayer& y)
				{
					return std::equal(x.begin(), x.end(), y.begin(), y.end(),
						[](const PlaylistEntry& one, const PlaylistEntry& other) { return same(one, other); });
				});
		}

		// What stays of an event or part: nothing of one that is hidden whole.
		struct Trim
		{
			ObjectId event = 0;
			Stretch span;
			Stretches kept;
		};

		void apply(ProjectModel& model, Project& project, const Trim& trim, CommandContext& context)
		{
			const Json events = {trim.event};
			if (trim.kept.empty())
			{
				model.runEdit("event.remove", project, {{"events", events}}, context);
				return;
			}
			if (trim.kept.back().end < trim.span.end)
				model.runEdit(
					"range.cutTail", project, {{"events", events}, {"position", trim.kept.back().end}}, context);
			// From the last stretch to the first: the event keeps what is before each split.
			for (size_t i = trim.kept.size() - 1; i > 0; --i)
			{
				model.runEdit(
					"event.split", project, {{"events", events}, {"positions", {trim.kept[i].start}}}, context);
				model.runEdit(
					"range.cutTail", project, {{"events", events}, {"position", trim.kept[i - 1].end}}, context);
			}
			if (trim.kept.front().start > trim.span.start)
				model.runEdit(
					"range.cutHead", project, {{"events", events}, {"position", trim.kept.front().start}}, context);
		}

		// The project with nothing but an audio track's events and parts, played as it is without freezing or an
		// editor's solo, to try trims on.
		Project onlyAudioOf(const Project& project, ObjectId track)
		{
			Project only = project;
			const auto keep = [track](auto& objects)
			{
				for (auto object = objects.begin(); object != objects.end();)
					object = object->second.track == track ? std::next(object) : objects.erase(object);
			};
			keep(only.audioEvents);
			keep(only.audioParts);
			only.midiParts.clear();
			only.automation.clear();
			only.soloParts.reset();
			only.trackById.at(track).soloLanes.clear(); // the soloed lanes' takes don't hide the others
			only.trackLoops.clear();
			only.trackById.at(track).enabled = true;
			only.trackById.at(track).frozen.reset();
			only.channels.at(only.trackById.at(track).channel).delay = 0.0; // the trims go by where the events are
			return only;
		}

		// The trims of an audio track's events that others in front hide, wholly or in part. The track plays exactly
		// what it did, which the playlist of each trim says: one that would change it stays out, such as one that cuts
		// into a fade, or takes an event a stretcher plays apart, which starts anew at a cut.
		std::vector<Trim> audioTrims(ProjectModel& model, const Project& whole, ObjectId track, bool mutedLikeDeleted)
		{
			Project project = onlyAudioOf(whole, track);
			const Playlist before = playlistOf(project, track, mutedLikeDeleted);
			std::map<ObjectId, Stretches> played; // by event
			std::set<ObjectId> stretched; // the events that play through a stretcher, as a media file of their own
			for (const PlaylistLayer& layer : before.layers)
				for (const PlaylistEntry& entry : layer)
				{
					played[entry.event].push_back({entry.start, entry.end});
					if (project.media.count(entry.media) == 0)
						stretched.insert(entry.event);
				}
			const auto partOf = [&project](const AudioEvent& event)
			{
				const auto part = project.audioParts.find(event.part);
				return part == project.audioParts.end() ? nullptr : &part->second;
			};
			// Where an event is, in an audio part cut to the part's edges: with nothing within them its end isn't after
			// its start.
			const auto within = [&project, &partOf](const AudioEvent& event)
			{
				Stretch span = spanOf(project, event);
				if (const AudioPart* part = partOf(event))
				{
					const Stretch edges = spanOf(project, *part);
					span = {std::max(span.start, edges.start), std::min(span.end, edges.end)};
				}
				return span;
			};
			// A muted audio part covers nothing, and neither does a muted event that counts as deleted.
			const auto covers = [&partOf, mutedLikeDeleted](const AudioEvent& event)
			{
				const AudioPart* part = partOf(event);
				return !(event.mute && mutedLikeDeleted) && (part == nullptr || !part->mute);
			};
			// What shows of an event: what it plays, or of one that plays nothing, such as a muted one, what those in
			// front of it leave free.
			const auto shows = [&](const AudioEvent& event)
			{
				const Stretch span = within(event);
				if (const auto found = played.find(event.id); !event.mute && found != played.end())
				{
					Stretches kept = joined(found->second, g_shortest);
					if (kept.front().start - span.start < g_shortest)
						kept.front().start = span.start;
					if (span.end - kept.back().end < g_shortest)
						kept.back().end = span.end;
					return kept;
				}
				Stretches front;
				for (const auto& [id, other] : project.audioEvents)
					if (id != event.id && covers(other) && (!covers(event) || stackKey(other) > stackKey(event)))
						front.push_back(within(other));
				return uncovered(span, std::move(front));
			};

			std::vector<Trim> wanted;
			std::vector<const AudioEvent*> stacked;
			// The audio parts with events within their edges, and whether all of those are hidden.
			std::map<ObjectId, bool> hiddenParts;
			for (const auto& [id, event] : project.audioEvents)
			{
				if (event.part == 0)
					stacked.push_back(&event);
				else if (const Stretch span = within(event); span.end > span.start)
					hiddenParts.try_emplace(event.part, true).first->second &= shows(event).empty();
			}
			std::sort(stacked.begin(), stacked.end(),
				[](const AudioEvent* a, const AudioEvent* b) { return stackKey(*a) < stackKey(*b); });
			for (const AudioEvent* event : stacked)
			{
				Trim trim{event->id, spanOf(project, *event), shows(*event)};
				const bool all = trim.kept.size() == 1 && trim.kept.front().start <= trim.span.start &&
					trim.kept.front().end >= trim.span.end;
				if (!isLocked(project, *event) && !all && (trim.kept.empty() || stretched.count(event->id) == 0))
					wanted.push_back(std::move(trim));
			}
			for (const auto& [id, hidden] : hiddenParts)
				if (const auto part = project.audioParts.find(id);
					hidden && part != project.audioParts.end() && !isLocked(project, part->second))
					wanted.push_back({id, {}, {}});

			// All at once, as for takes comped with the comp tool; only if something changes one by one.
			const Json none = Json::object();
			CommandContext quiet(none); // what the trials announce goes nowhere
			const auto plays = [&](const Project& tried)
			{ return same(before, playlistOf(tried, track, mutedLikeDeleted)); };
			Project tried = project;
			for (const Trim& trim : wanted)
				apply(model, tried, trim, quiet);
			if (plays(tried))
				return wanted;
			std::vector<Trim> kept;
			for (const Trim& trim : wanted)
			{
				tried = project;
				apply(model, tried, trim, quiet);
				if (!plays(tried))
					continue;
				project = std::move(tried);
				kept.push_back(trim);
			}
			return kept;
		}

		// The trims of a track's muted MIDI parts that unmuted ones on other lanes hide: parts that aren't muted play
		// together. Muted ones play nothing, so that the track plays what it did.
		std::vector<Trim> midiTrims(const Project& project, ObjectId track)
		{
			std::vector<Trim> trims;
			for (const auto& [id, part] : project.midiParts)
			{
				if (part.track != track || !part.mute || isLocked(project, part))
					continue;
				Stretches front;
				for (const auto& [otherId, other] : project.midiParts)
					if (other.track == track && !other.mute && other.lane != part.lane)
						front.push_back(spanOf(project, other));
				Trim trim{id, spanOf(project, part), {}};
				trim.kept = uncovered(trim.span, std::move(front));
				if (trim.kept.size() != 1 || trim.kept.front().start > trim.span.start ||
					trim.kept.front().end < trim.span.end)
					trims.push_back(std::move(trim));
			}
			return trims;
		}

		// Calls use with each event and part on a track that lies on one of its lanes, the track's: not the events in
		// audio parts, whose lanes are the part's.
		template <typename Use> void onLanes(Project& project, ObjectId track, const Use& use)
		{
			for (auto& [id, event] : project.audioEvents)
				if (event.track == track && event.part == 0)
					use(event);
			for (auto& [id, part] : project.audioParts)
				if (part.track == track)
					use(part);
			for (auto& [id, part] : project.midiParts)
				if (part.track == track)
					use(part);
		}

		void announce(const AudioEvent& event, CommandContext& context)
		{
			context.emit("audioEvent.changed", {{"event", toJson(event)}});
		}
		void announce(const AudioPart& part, CommandContext& context)
		{
			context.emit("audioPart.changed", {{"part", toJson(part)}});
		}
		void announce(const MidiPart& part, CommandContext& context)
		{
			context.emit("midiPart.changed", {{"part", toJson(part)}});
		}

		// A track's lanes that have something on them, from the top.
		std::vector<int> usedLanes(Project& project, ObjectId track)
		{
			std::set<int> lanes;
			onLanes(project, track, [&lanes](const auto& item) { lanes.insert(item.lane); });
			return {lanes.begin(), lanes.end()};
		}

		// The tracks a command names that have lanes.
		std::vector<ObjectId> laneTracks(const Project& project, const Json& parameters)
		{
			std::vector<ObjectId> tracks;
			for (const auto id : parameters.at("tracks").get<std::set<ObjectId>>())
			{
				const auto track = project.trackById.find(id);
				require(track != project.trackById.end(), "no track " + std::to_string(id));
				if (const TrackType type = track->second.type;
					type == TrackType::Audio || type == TrackType::Midi || type == TrackType::Instrument)
					tracks.push_back(id);
			}
			require(!tracks.empty(), "only audio, instrument and MIDI tracks have lanes");
			return tracks;
		}

		Json cleanUpLanes(ProjectModel& model, Project& project, CommandContext& context)
		{
			const bool mutedLikeDeleted =
				context.call("settings.get", {{"key", "editing.treatMutedAudioLikeDeleted"}}).at("value").get<bool>();
			Json removed = Json::array();
			Json trimmed = Json::array();
			bool closed = false;
			std::vector<ObjectId> tracks = laneTracks(project, context.parameters());
			const std::string name = project.trackById.at(tracks.front()).name;
			tracks.erase(std::remove_if(tracks.begin(), tracks.end(),
							 [&project](ObjectId track) { return trackLocked(project, track); }),
				tracks.end());
			require(!tracks.empty(), name + " is locked");
			for (const ObjectId track : tracks)
			{
				const std::vector<Trim> trims = project.trackById.at(track).type == TrackType::Audio
					? audioTrims(model, project, track, mutedLikeDeleted)
					: midiTrims(project, track);
				for (const Trim& trim : trims)
				{
					(trim.kept.empty() ? removed : trimmed).push_back(trim.event);
					apply(model, project, trim, context);
				}
				const std::vector<int> lanes = usedLanes(project, track);
				onLanes(project, track,
					[&lanes, &closed, &context](auto& item)
					{
						const auto lane =
							static_cast<int>(std::lower_bound(lanes.begin(), lanes.end(), item.lane) - lanes.begin());
						if (lane == item.lane)
							return;
						item.lane = lane;
						closed = true;
						announce(item, context);
					});
				// Solo stays with its lanes.
				Track& changed = project.trackById.at(track);
				std::vector<int> solo;
				for (const int lane : changed.soloLanes)
					if (const auto at = std::lower_bound(lanes.begin(), lanes.end(), lane);
						at != lanes.end() && *at == lane)
						solo.push_back(static_cast<int>(at - lanes.begin()));
				if (solo != changed.soloLanes)
				{
					changed.soloLanes = std::move(solo);
					closed = true;
					context.emit("track.changed", {{"track", toJson(changed)}});
				}
			}
			if (removed.empty() && trimmed.empty() && !closed)
				context.markUnchanged();
			return {{"removed", std::move(removed)}, {"trimmed", std::move(trimmed)}};
		}

		// Takes a track's objects out of a map of the project.
		template <typename Object> std::vector<Object> takeFrom(std::map<ObjectId, Object>& objects, ObjectId track)
		{
			std::vector<Object> taken;
			for (auto object = objects.begin(); object != objects.end();)
			{
				if (object->second.track != track)
				{
					++object;
					continue;
				}
				taken.push_back(std::move(object->second));
				object = objects.erase(object);
			}
			return taken;
		}

		std::vector<ObjectId> patternsOf(const Project& project, ObjectId track)
		{
			std::vector<ObjectId> patterns;
			for (const auto& [id, pattern] : project.patterns)
				if (pattern.track == track)
					patterns.push_back(id);
			return patterns;
		}

		// Makes a track of each of a track's lanes, right below it from the top. Returns them.
		std::vector<ObjectId> splitLanes(ProjectModel& model, Project& project, ObjectId track,
			const std::vector<int>& lanes, CommandContext& context)
		{
			const std::string name = project.trackById.at(track).name;
			// The events and parts leave the project while the track is duplicated, so that the new tracks start empty,
			// and come back on them as they were, with their ids.
			std::vector<AudioEvent> events = takeFrom(project.audioEvents, track);
			std::vector<AudioPart> audioParts = takeFrom(project.audioParts, track);
			std::vector<MidiPart> midiParts = takeFrom(project.midiParts, track);
			const std::vector<ObjectId> patterns = patternsOf(project, track);
			std::map<int, ObjectId> tracks;                             // by lane
			std::map<int, std::map<ObjectId, ObjectId>> copiedPatterns; // by lane, each pattern's copy on its track
			for (auto lane = lanes.rbegin(); lane != lanes.rend(); ++lane)
			{
				const auto copy = model.runEdit("track.duplicate", project, {{"track", track}}, context)
									  .at("track")
									  .at("id")
									  .get<ObjectId>();
				model.runEdit("track.set", project,
					{{"track", copy}, {"name", name + " Lane " + std::to_string(*lane + 1)},
						{"soloLanes", Json::array()}},
					context); // the lane is the new track's only one
				tracks[*lane] = copy;
				const std::vector<ObjectId> copies = patternsOf(project, copy); // in the order of the originals
				for (size_t i = 0; i < std::min(patterns.size(), copies.size()); ++i)
					copiedPatterns[*lane][patterns[i]] = copies[i];
			}
			std::map<ObjectId, ObjectId> partTracks;
			for (AudioPart& part : audioParts)
			{
				part.track = partTracks[part.id] = tracks.at(part.lane);
				part.lane = 0;
				project.audioParts[part.id] = std::move(part);
			}
			std::vector<ObjectId> ids;
			for (AudioEvent& event : events)
			{
				if (const auto part = partTracks.find(event.part); part != partTracks.end())
				{
					event.track = part->second;
				}
				else
				{
					event.track = tracks.at(event.lane);
					event.lane = 0;
				}
				ids.push_back(event.id);
				project.audioEvents[event.id] = std::move(event);
			}
			for (const auto& [id, partTrack] : partTracks)
				announce(project.audioParts.at(id), context);
			for (const ObjectId id : ids)
			{
				AudioEvent& event = project.audioEvents.at(id);
				// A crossfade joins events of one track.
				if (const auto from = project.audioEvents.find(event.crossfade.from);
					from != project.audioEvents.end() && from->second.track != event.track)
					event.crossfade = Crossfade();
				announce(event, context);
			}
			for (MidiPart& part : midiParts)
			{
				part.track = tracks.at(part.lane);
				const std::map<ObjectId, ObjectId>& copies = copiedPatterns[part.lane];
				if (const auto pattern = copies.find(part.pattern); pattern != copies.end())
					part.pattern = pattern->second;
				part.lane = 0;
				announce(part, context);
				project.midiParts[part.id] = std::move(part);
			}
			std::vector<ObjectId> made;
			made.reserve(tracks.size());
			for (const auto& [lane, id] : tracks)
				made.push_back(id);
			if (!project.trackById.at(track).soloLanes.empty())
				model.runEdit("track.set", project, {{"track", track}, {"soloLanes", Json::array()}}, context);
			return made;
		}

		Json tracksFromLanes(ProjectModel& model, Project& project, CommandContext& context)
		{
			Json made = Json::array();
			for (const ObjectId track : laneTracks(project, context.parameters()))
			{
				const std::vector<int> lanes = usedLanes(project, track);
				if (lanes.size() < 2)
					continue;
				require(!project.trackById.at(track).frozen,
					"track " + std::to_string(track) + " is frozen: unfreeze it first");
				for (const ObjectId id : splitLanes(model, project, track, lanes, context))
					made.push_back(id);
			}
			require(!made.empty(), "the tracks have events and parts on one lane at most");
			return {{"tracks", std::move(made)}};
		}
	}

	void registerLaneCommands(ProjectModel& model, Engine& engine)
	{
		const Json ids = {{"type", "array"}, {"items", {{"type", "integer"}}}};
		const Json tracks = {{"type", "object"}, {"properties", {{"tracks", ids}}}, {"required", {"tracks"}},
			{"additionalProperties", false}};
		const auto result = [&ids](const std::vector<std::string>& names)
		{
			Json properties = Json::object();
			for (const std::string& name : names)
				properties[name] = ids;
			return Json{{"type", "object"}, {"properties", std::move(properties)}, {"required", names}};
		};
		model.addEdit(engine,
			{"track.cleanUpLanes", 1,
				"Clean Up Lanes (reference manual p. 227): removes what other takes hide on the lanes of tracks (ids) "
				"and "
				"closes their empty lanes, one undo step; tracks other than audio, instrument and MIDI tracks have no "
				"lanes and stay. On an audio track goes what the events in front (event.toFront) cover: events hidden "
				"whole, the hidden stretches of others, and audio parts whose events are all hidden within the part's "
				"edges. The track plays exactly what it did: a stretch whose removal would change that stays, as where "
				"it would cut into a fade or an event played through the time stretcher. On instrument and MIDI tracks "
				"go the stretches of muted parts under unmuted ones on other lanes, as unmuted parts play together. "
				"Locked events and parts stay. The lanes with something on them then close up from the first lane on. "
				"Locked tracks (track.set lock) stay as they are; the command is refused when all of them are. "
				"Returns the events and "
				"parts removed and those trimmed, by the ids they had.",
				tracks, result({"removed", "trimmed"}), false},
			"Clean Up Lanes",
			[&model](Project& project, CommandContext& context) { return cleanUpLanes(model, project, context); });
		model.addEdit(engine,
			{"track.fromLanes", 1,
				"Create Tracks from Lanes (reference manual p. 227): makes a new track of each lane with events or "
				"parts "
				"on it of tracks (ids), one undo step: a copy of the track, as track.duplicate makes it, with its "
				"channel, its settings and its automation, right below it in the lanes' order, named after the track "
				"and the lane, which the lane's events and parts move onto, keeping their ids. The track itself stays, "
				"empty. A crossfade between events on two lanes ends. Tracks with one lane or none stay as they are; "
				"if "
				"none has more, it fails, as it does for a frozen track. Returns the new tracks.",
				tracks, result({"tracks"}), false},
			"Create Tracks from Lanes",
			[&model](Project& project, CommandContext& context) { return tracksFromLanes(model, project, context); });
	}
}
