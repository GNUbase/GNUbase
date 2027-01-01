// SPDX-License-Identifier: GPL-3.0-or-later
// Tidying up lanes after comping (#2894, reference manual pp. 227-228): track.cleanUpLanes removes what other takes
// hide and closes empty lanes, track.fromLanes makes a track of each lane, and track.moveLanes reorders them. Each is
// one undo step. docs/features/comping.md describes them.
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

		// The trims of an audio track's events that others in front hide, wholly or in part, by what the track plays
		// (before). Cutting an event that a stretcher plays changes what it plays, as the stretcher starts anew at a
		// cut: cutStretched says whether those are cut too.
		std::vector<Trim> hiddenTrims(
			const Project& project, const Playlist& before, bool mutedLikeDeleted, bool cutStretched)
		{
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
				if (!isLocked(project, *event) && !all &&
					(cutStretched || trim.kept.empty() || stretched.count(event->id) == 0))
					wanted.push_back(std::move(trim));
			}
			for (const auto& [id, hidden] : hiddenParts)
				if (const auto part = project.audioParts.find(id);
					hidden && part != project.audioParts.end() && !isLocked(project, part->second))
					wanted.push_back({id, {}, {}});
			return wanted;
		}

		// Those of them after which the track plays exactly what it did, which the playlist of each trim says: one
		// that would change it stays out, such as one that cuts into a fade.
		std::vector<Trim> audioTrims(ProjectModel& model, const Project& whole, ObjectId track, bool mutedLikeDeleted)
		{
			Project project = onlyAudioOf(whole, track);
			const Playlist before = playlistOf(project, track, mutedLikeDeleted);
			const std::vector<Trim> wanted = hiddenTrims(project, before, mutedLikeDeleted, false);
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

		// Cuts an audio event, also one in an audio part, down to what a trim keeps. Returns what is left of it.
		std::vector<ObjectId> cutTo(ProjectModel& model, Project& project, const Trim& trim, CommandContext& context)
		{
			std::vector<ObjectId> pieces = {trim.event};
			std::vector<time::Samples> positions;
			for (const Stretch& kept : trim.kept)
				for (const time::Samples at : {kept.start, kept.end})
					if (at > trim.span.start && at < trim.span.end)
						positions.push_back(at);
			if (!positions.empty())
			{
				const Json split = model.runEdit(
					"event.split", project, {{"events", {trim.event}}, {"positions", positions}}, context);
				for (const Json& piece : split.at("events"))
					pieces.push_back(piece.get<ObjectId>());
			}
			std::vector<ObjectId> left;
			std::vector<ObjectId> hidden;
			for (const ObjectId id : pieces)
			{
				const Stretch span = spanOf(project, project.audioEvents.at(id));
				const time::Samples middle = span.start + ((span.end - span.start) / 2);
				const bool kept = std::any_of(trim.kept.begin(), trim.kept.end(),
					[middle](const Stretch& stretch) { return middle >= stretch.start && middle < stretch.end; });
				(kept ? left : hidden).push_back(id);
			}
			if (!hidden.empty())
				model.runEdit("event.remove", project, {{"events", hidden}}, context);
			return left;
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

		// Orders a track's lanes: order has, from the first lane on, the lane that goes there, each once; lanes past
		// its end stay. What lies on a lane goes with it, and so do its Solo and its height. Returns whether anything
		// moved.
		bool orderLanes(Project& project, ObjectId id, std::vector<int> order, CommandContext& context)
		{
			Track& track = project.trackById.at(id);
			for (size_t lane = order.size(); lane < track.laneOrder.size(); ++lane)
				order.push_back(static_cast<int>(lane));
			std::vector<int> places(order.size()); // each lane's new one
			std::vector<int> keys;
			for (size_t place = 0; place < order.size(); ++place)
			{
				places.at(static_cast<size_t>(order[place])) = static_cast<int>(place);
				keys.push_back(laneKey(track, order[place]));
			}
			const auto placeOf = [&places](int lane)
			{ return static_cast<size_t>(lane) < places.size() ? places[static_cast<size_t>(lane)] : lane; };
			if (std::is_sorted(order.begin(), order.end()))
				return false;
			onLanes(project, id,
				[&placeOf, &context](auto& item)
				{
					const int lane = placeOf(item.lane);
					if (lane == item.lane)
						return;
					item.lane = lane;
					announce(item, context);
				});
			std::transform(track.soloLanes.begin(), track.soloLanes.end(), track.soloLanes.begin(), placeOf);
			std::sort(track.soloLanes.begin(), track.soloLanes.end());
			track.laneOrder = std::is_sorted(keys.begin(), keys.end()) ? std::vector<int>() : std::move(keys);
			context.emit("track.changed", {{"track", toJson(track)}});
			return true;
		}

		// Reorders a track's lanes (reference manual p. 227): the named ones go, in their order, before another.
		Json moveLanes(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const ObjectId id = laneTracks(project, {{"tracks", {parameters.at("track")}}}).front();
			require(!trackLocked(project, id), project.trackById.at(id).name + " is locked");
			const auto lanes = parameters.at("lanes").get<std::set<int>>();
			const auto before = parameters.at("before").get<int>();
			const std::vector<int> used = usedLanes(project, id);
			const int last = used.empty() ? 0 : used.back();
			require(!lanes.empty() && *lanes.rbegin() <= last && before <= last + 1,
				"the track's lanes are 0 to " + std::to_string(last));
			std::vector<int> order;
			for (int lane = 0; lane <= last + 1; ++lane)
			{
				if (lane == before)
					order.insert(order.end(), lanes.begin(), lanes.end());
				if (lane <= last && lanes.count(lane) == 0)
					order.push_back(lane);
			}
			if (!orderLanes(project, id, std::move(order), context))
				context.markUnchanged();
			return Json::object();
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
				// The lanes that go lose their Solo.
				Track& changed = project.trackById.at(track);
				std::vector<int> solo;
				std::set_intersection(changed.soloLanes.begin(), changed.soloLanes.end(), lanes.begin(), lanes.end(),
					std::back_inserter(solo));
				if (solo != changed.soloLanes)
				{
					changed.soloLanes = std::move(solo);
					closed = true;
					context.emit("track.changed", {{"track", toJson(changed)}});
				}
				// The empty lanes go below the others.
				std::vector<int> order = lanes;
				for (int lane = 0; lane < (lanes.empty() ? 0 : lanes.back()); ++lane)
					if (!std::binary_search(lanes.begin(), lanes.end(), lane))
						order.push_back(lane);
				if (orderLanes(project, track, std::move(order), context))
					closed = true;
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

	Json mergeLanes(ProjectModel& model, Project& project, const std::vector<ObjectId>& events, CommandContext& context)
	{
		const bool mutedLikeDeleted =
			context.call("settings.get", {{"key", "editing.treatMutedAudioLikeDeleted"}}).at("value").get<bool>();
		const ObjectId track = project.audioEvents.at(events.front()).track;
		// The events alone, out of their audio part, whose edges hide nothing for good.
		Project only = onlyAudioOf(project, track);
		only.audioParts.clear();
		const std::set<ObjectId> named(events.begin(), events.end());
		int lane = g_lastLane;
		for (auto event = only.audioEvents.begin(); event != only.audioEvents.end();)
			if (named.count(event->first) == 0)
			{
				event = only.audioEvents.erase(event);
			}
			else
			{
				event->second.part = 0;
				lane = std::min(lane, event->second.lane);
				++event;
			}
		const std::vector<Trim> trims =
			hiddenTrims(only, playlistOf(only, track, mutedLikeDeleted), mutedLikeDeleted, true);
		std::set<ObjectId> left = named;
		std::set<ObjectId> changed;
		Json removed = Json::array();
		for (const Trim& trim : trims)
		{
			left.erase(trim.event);
			const std::vector<ObjectId> pieces = cutTo(model, project, trim, context);
			if (std::find(pieces.begin(), pieces.end(), trim.event) == pieces.end())
				removed.push_back(trim.event);
			left.insert(pieces.begin(), pieces.end());
			changed.insert(pieces.begin(), pieces.end());
		}
		std::vector<ObjectId> moved;
		for (const ObjectId id : left)
			if (project.audioEvents.at(id).lane != lane)
				moved.push_back(id);
		if (!moved.empty())
			model.runEdit("event.set", project, {{"events", moved}, {"lane", lane}}, context);
		changed.insert(moved.begin(), moved.end());
		return {{"events", changed}, {"removed", removed}};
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
		Json moved = {{"type", "object"}, {"properties", {{"track", {{"type", "integer"}}}}},
			{"required", {"track", "lanes", "before"}}, {"additionalProperties", false}};
		const Json lane = {{"type", "integer"}, {"minimum", 0}, {"maximum", g_lastLane}};
		moved["properties"]["lanes"] = {{"type", "array"}, {"items", lane}, {"minItems", 1}};
		moved["properties"]["before"] = {{"type", "integer"}, {"minimum", 0}, {"maximum", g_lastLane + 1}};
		model.addEdit(engine,
			{"track.moveLanes", 1,
				"Reorders the lanes of an audio, instrument or MIDI track (reference manual p. 227), one undo step: "
				"lanes (from 0) go, in their order, before the lane before, counted as the lanes are now; one more "
				"than "
				"the last lane with events or parts puts them below it. Everything on a lane goes with it, locked "
				"events "
				"and parts too, and so do its Solo (track.set soloLanes) and its height (trackLayout.set laneHeights). "
				"What plays stays as it is, as the order of the lanes doesn't matter for that. Refused for a locked "
				"track.",
				moved, {{"type", "object"}, {"additionalProperties", false}}, false},
			"Move Lanes", moveLanes);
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
