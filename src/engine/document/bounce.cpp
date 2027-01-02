// SPDX-License-Identifier: GPL-3.0-or-later
// Bounce Selection (#2871, reference manual pp. 227, 246): event.bounce renders audio events and audio parts into new
// files with the offline renderer (mixdown.export's), from what plays on their track before its pre section and plugin
// slots, so that a file is bit-identical to what the events play. Then the files' clips go into the pool, and with
// replace new events that play them take the events' place, as one undo step.
#include "engine/document/bounce.h"

#include "engine/audio/playback.h"
#include "engine/document/channelformat.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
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

		// Where an event plays among all of its track's (eventPlaces).
		struct Played
		{
			RenderPlace place;
			bool cutStart = false; // its audio part cuts its start or end
			bool cutEnd = false;
		};

		// What goes into one file: an audio part's events, or events that overlap or follow each other on a track (in
		// the same part, for events in one).
		struct Group
		{
			ObjectId part = 0; // the audio part bounced as a whole, or 0
			ObjectId track = 0;
			time::Samples start = 0;
			time::Samples end = 0;
			std::vector<ObjectId> events; // by start
		};

		// One file, and what takes its events' place.
		struct Bounce
		{
			Json request; // the render's, for Engine::prepareMixdown, with project, the group alone
			Project project;
			std::vector<ObjectId> sources; // the events, or the part
			AudioEvent event;              // the new event, without its id and clip
			bool fadedIn = false;          // Clip::fadedIn and fadedOut of the new clip
			bool fadedOut = false;
			// The crossfade of an event that stays, from the new event instead of the group's last one.
			ObjectId next = 0;
			Crossfade nextCrossfade;
		};

		struct Pending
		{
			bool replace = false;
			uint64_t revision = 0;
			uint64_t opened = 0;
			uint64_t job = 0;
			std::vector<Bounce> bounces;
			std::map<ObjectId, time::Samples> lengths; // of events that stay (lengthened)
			std::map<ObjectId, int64_t> partLengths;   // of audio parts that stay (reach), in their time base's unit
		};

		time::Samples samples(const Project& project, const time::Position& position)
		{
			return time::toSamples(position, project.tempo, project.sampleRate);
		}

		time::Samples endOf(const Project& project, const AudioPart& part)
		{
			return samples(project, {part.position.base, part.position.value + part.length});
		}

		// Lets an audio part reach end if it ends before it, and notes its new length. Playback has the first piece of
		// a split play up to the next one, also up to a clip frame past the end of its part (joinPieces in
		// playback.cpp), but only while they play the same clip.
		// ponytail: another event that the part cuts at its end plays on up to the new one too.
		void reach(Project& project, ObjectId id, time::Samples end, std::map<ObjectId, int64_t>& lengths)
		{
			AudioPart& part = project.audioParts.at(id);
			if (endOf(project, part) >= end)
				return;
			part.length =
				time::rebase({time::TimeBase::Linear, end}, part.position.base, project.tempo, project.sampleRate)
					.value -
				part.position.value;
			if (endOf(project, part) < end) // at a very slow tempo, a tick is longer than a sample
				++part.length;
			lengths[id] = part.length;
		}

		// The project without what the renders don't play: no events and parts yet, no solo, no automation, and no
		// plugins and delay on the channels bounced: the new events play with the delay (#2930).
		Project withoutEvents(const Project& project, const std::set<ObjectId>& tracks)
		{
			Project input = project;
			input.audioEvents.clear();
			input.audioParts.clear();
			input.midiParts.clear();
			input.automation.clear();
			input.soloNotes.clear();
			input.soloParts.reset();
			input.trackLoops.clear();
			for (auto& entry : input.trackById)
			{
				entry.second.solo = false;
				entry.second.soloLanes.clear();
			}
			for (auto& entry : input.channels)
				entry.second.solo = false;
			for (const ObjectId track : tracks)
			{
				Channel& channel = input.channels.at(input.trackById.at(track).channel);
				for (const ObjectId slot : channel.slots)
					input.slots.erase(slot);
				channel.slots.clear();
				channel.preFaderSlots = 0;
				channel.delay = 0.0;
			}
			return input;
		}

		// Adds an event, with the audio part it is in, which plays even if it is muted.
		void addEvent(const Project& project, ObjectId id, Project& input)
		{
			const AudioEvent& event = input.audioEvents[id] = project.audioEvents.at(id);
			if (event.part == 0)
				return;
			input.audioParts[event.part] = project.audioParts.at(event.part);
			input.audioParts[event.part].mute = false;
		}

		// Where the events play. An event that its part hides isn't there. Muted events that are treated as deleted
		// are where they would play: they don't change where the others do.
		std::map<ObjectId, Played> playedBy(const Project& input, bool mutedLikeDeleted)
		{
			std::map<ObjectId, Played> played;
			const std::unique_ptr<const RenderSnapshot> snapshot = compile(input, 0);
			for (const RenderChannel& channel : snapshot->channels)
			{
				std::map<ObjectId, RenderPlace> places = eventPlaces(*snapshot, channel, mutedLikeDeleted);
				places.merge(eventPlaces(*snapshot, channel, false));
				for (const RenderAudioEvent& event : channel.audioEvents)
					if (const auto place = places.find(event.id); place != places.end())
						played[event.id] = {place->second, event.cutStart > 0, event.cutEnd > 0};
			}
			return played;
		}

		// The lengths, by id, of the events that stay and play up to a bounced piece of their split. Playback closes
		// the gap that rounding to whole clip frames leaves between the pieces (joinPieces in playback.cpp), but not
		// one before another clip, as the bounced event's is. So these events get the clip frames they lack, and the
		// audio parts they are in reach as far (partLengths).
		std::map<ObjectId, time::Samples> lengthened(Project rest, const std::vector<Group>& groups,
			const std::map<ObjectId, Played>& played, bool mutedLikeDeleted, std::map<ObjectId, int64_t>& partLengths)
		{
			std::vector<AudioEvent> bounced;
			for (const Group& group : groups)
				for (const ObjectId id : group.events)
				{
					bounced.push_back(rest.audioEvents.at(id));
					rest.audioEvents.erase(id);
				}
			std::map<ObjectId, time::Samples> lengths;
			for (auto& [id, event] : rest.audioEvents)
			{
				const auto before = played.find(id);
				if (event.mute || before == played.end())
					continue;
				const time::Samples end = before->second.place.end;
				const AudioEvent& piece = event;
				if (std::none_of(bounced.begin(), bounced.end(),
						[&](const AudioEvent& next)
						{
							return next.track == piece.track && next.clip == piece.clip &&
								next.offset == piece.offset + piece.length && played.at(next.id).place.start == end;
						}))
					continue;
				// First the part, as no further frame moves the end of an event that its part cuts.
				if (event.part != 0)
					reach(rest, event.part, end, partLengths);
				const time::Samples frames = rest.media.at(rest.clips.at(event.clip).media).length;
				std::map<ObjectId, Played> alone = playedBy(rest, mutedLikeDeleted);
				while (alone.at(id).place.end < end && event.offset + event.length < frames)
				{
					lengths[id] = ++event.length;
					alone = playedBy(rest, mutedLikeDeleted);
				}
			}
			return lengths;
		}

		// The events and parts that ids name, as groups that make a file each.
		std::vector<Group> groupsOf(const Project& project, const std::vector<ObjectId>& ids, bool replace,
			const std::map<ObjectId, Played>& played)
		{
			std::vector<Group> groups;
			std::vector<ObjectId> single;
			for (const ObjectId id : ids)
			{
				if (project.audioEvents.count(id) != 0)
				{
					single.push_back(id);
					continue;
				}
				const AudioPart& part = project.audioParts.at(id);
				Group group{id, part.track, samples(project, part.position), endOf(project, part), {}};
				for (const auto& [event, value] : project.audioEvents)
					if (value.part == id && played.count(event) != 0)
						group.events.push_back(event);
				require(!group.events.empty(), "audio part " + std::to_string(id) + " has no events that play");
				// A piece of a split can play on past the part's end, up to the next piece (reach).
				for (const ObjectId event : group.events)
					group.end = std::max(group.end, played.at(event).place.end);
				groups.push_back(std::move(group));
			}
			const auto order = [&](ObjectId id)
			{
				const AudioEvent& event = project.audioEvents.at(id);
				return std::make_tuple(event.track, event.part, played.at(id).place.start, id);
			};
			const auto before = [&order](ObjectId a, ObjectId b) { return order(a) < order(b); };
			for (const ObjectId id : single)
				require(played.count(id) != 0, "audio event " + std::to_string(id) + " plays nothing in its part");
			std::sort(single.begin(), single.end(), before);
			ObjectId previous = 0;
			for (const ObjectId id : single)
			{
				const AudioEvent& event = project.audioEvents.at(id);
				const RenderPlace& at = played.at(id).place;
				const bool joins = previous != 0 && project.audioEvents.at(previous).track == event.track &&
					project.audioEvents.at(previous).part == event.part && at.start <= groups.back().end;
				if (!joins)
					groups.push_back({0, event.track, at.start, at.end, {}});
				groups.back().events.push_back(id);
				groups.back().end = std::max(groups.back().end, at.end);
				previous = id;
			}
			for (Group& group : groups)
			{
				std::sort(group.events.begin(), group.events.end(), before);
				if (!replace)
					continue;
				for (const ObjectId id : group.events)
				{
					const AudioEvent& event = project.audioEvents.at(id);
					require(!isLocked(project, event), "event " + std::to_string(id) + " is locked");
					require(event.part == 0 || !project.audioParts.at(event.part).lock,
						"audio part " + std::to_string(event.part) + " is locked");
				}
			}
			return groups;
		}

		time::Samples scaled(time::Samples frames, double ratio)
		{
			return frames > 0 ? std::max<time::Samples>(1, std::llround(static_cast<double>(frames) * ratio)) : 0;
		}

		// The render of a group, and the event that takes its place.
		//
		// The file has the group's fades, its auto fades too. Only at an end where the group joins an event that stays,
		// by a crossfade or by auto crossfades, does the fade stay live: it is the new event's, and so is the
		// crossfade. The file is without it there.
		Bounce bounceOf(const Project& project, const Project& empty, const Group& group,
			const std::map<ObjectId, Played>& played, const std::string& folder)
		{
			const Track& track = project.trackById.at(group.track);
			std::vector<const AudioEvent*> events;
			events.reserve(group.events.size());
			for (const ObjectId id : group.events)
				events.push_back(&project.audioEvents.at(id));
			const AudioEvent& lead = *events.front();
			const AudioEvent& top = **std::max_element(events.begin(), events.end(),
				[](const AudioEvent* a, const AudioEvent* b) { return stackKey(*a) < stackKey(*b); });
			const auto inGroup = [&group](ObjectId id)
			{ return std::find(group.events.begin(), group.events.end(), id) != group.events.end(); };
			// Muted events are bounced as if they weren't, into a muted event; among others that play they stay silent.
			const bool allMuted =
				std::all_of(events.begin(), events.end(), [](const AudioEvent* event) { return event->mute; });

			Bounce result;
			Project input = empty;
			for (const ObjectId id : group.events)
			{
				addEvent(project, id, input);
				if (allMuted)
					input.audioEvents.at(id).mute = false;
			}

			// The event in front at the group's start, or end.
			const auto edge = [&](bool end)
			{
				const AudioEvent* found = nullptr;
				for (const AudioEvent* event : events)
				{
					const RenderPlace& at = played.at(event->id).place;
					if ((allMuted || !event->mute) && (end ? at.end == group.end : at.start == group.start) &&
						(found == nullptr || stackKey(*found) < stackKey(*event)))
						found = event;
				}
				return found;
			};
			const AudioEvent* first = edge(false);
			const AudioEvent* last = edge(true);
			const AutoFades autoFades = track.autoFades.value_or(project.autoFades);
			// Whether an event that stays plays across a position.
			const auto joined = [&](time::Samples at)
			{
				return std::any_of(project.audioEvents.begin(), project.audioEvents.end(),
					[&](const auto& entry)
					{
						const AudioEvent& other = entry.second;
						if (other.track != group.track || other.mute || inGroup(other.id))
							return false;
						if (other.part != 0 && project.audioParts.at(other.part).mute)
							return false;
						const auto found = played.find(other.id);
						return found != played.end() && found->second.place.start < at && at < found->second.place.end;
					});
			};
			const bool crossfadeIn = first != nullptr && !inGroup(first->crossfade.from) &&
				!played.at(first->id).cutStart && crossfadeApplies(project, *first);
			if (last != nullptr && !played.at(last->id).cutEnd)
				for (const auto& [id, other] : project.audioEvents)
					if (other.crossfade.from == last->id && !inGroup(id) && crossfadeApplies(project, other))
					{
						result.next = id;
						result.nextCrossfade = other.crossfade;
						result.nextCrossfade.outLength =
							scaled(other.crossfade.outLength, eventSpan(project, *last).ratio);
					}
			const bool liveIn = first != nullptr && !played.at(first->id).cutStart &&
				(crossfadeIn || (autoFades.crossfades && joined(group.start)));
			const bool liveOut = last != nullptr && !played.at(last->id).cutEnd &&
				(result.next != 0 || (autoFades.crossfades && joined(group.end)));

			AudioEvent& event = result.event;
			event.track = group.track;
			event.length = group.end - group.start;
			if (group.part != 0)
			{
				const AudioPart& part = project.audioParts.at(group.part);
				event.position = part.position;
				event.name = part.name;
				event.color = part.color;
				event.lane = part.lane;
				event.group = part.group;
				event.mute = part.mute;
				result.sources = {group.part};
			}
			else
			{
				event.position = samples(project, lead.position) == group.start
					? lead.position
					: time::rebase(
						  {time::TimeBase::Linear, group.start}, track.timeBase, project.tempo, project.sampleRate);
				event.name = lead.name;
				event.color = lead.color;
				event.lane = top.lane;
				event.part = lead.part;
				event.group = lead.group; // as a glue keeps the first event's (#2908)
				result.sources = group.events;
			}
			event.mute = event.mute || allMuted;
			event.front = frontOf(top);
			event.rank = top.rank;
			// The first snap point in the group stays where it is (reference manual p. 626).
			for (const AudioEvent* source : events)
				if (source->snapPoint && *source->snapPoint >= source->offset &&
					*source->snapPoint < source->offset + source->length)
				{
					const time::Samples at = eventSpan(project, *source).start +
						std::llround(
							eventSamples(project, *source, static_cast<double>(*source->snapPoint - source->offset))) -
						group.start;
					if (at >= 0 && at < event.length && at < event.snapPoint.value_or(event.length))
						event.snapPoint = at;
				}
			// The file has the global transposition: the audio is in the project's root key now, and transpose events
			// don't shift it again.
			event.rootKey = lead.rootKey;
			if (!lead.independent && lead.rootKey >= 0 && project.rootKey >= 0)
				event.rootKey = project.rootKey;
			event.independent = lead.independent || (!project.transpose.mute && !project.transpose.events.empty());
			if (liveIn)
			{
				const double ratio = eventSpan(project, *first).ratio;
				event.fadeIn = first->fadeIn;
				event.fadeIn.length = std::min(scaled(first->fadeIn.length, ratio), event.length);
				if (crossfadeIn)
				{
					event.crossfade = first->crossfade;
					event.crossfade.length = scaled(first->crossfade.length, ratio);
				}
				input.audioEvents.at(first->id).fadeIn = Fade();
			}
			if (liveOut)
			{
				event.fadeOut = last->fadeOut;
				event.fadeOut.length = std::min(
					scaled(last->fadeOut.length, eventSpan(project, *last).ratio), event.length - event.fadeIn.length);
				input.audioEvents.at(last->id).fadeOut = Fade();
			}
			// An end that starts or ends in silence (a part's), or has a fade, gets no auto fade on top.
			result.fadedIn = !liveIn && (first == nullptr || autoFades.fadeIn || first->fadeIn.length > 0);
			result.fadedOut = !liveOut && (last == nullptr || autoFades.fadeOut || last->fadeOut.length > 0);

			// Mono and stereo clips keep their channels, whatever the track's format: a clip's channels play one to one
			// and a mono clip on every channel. Clips that differ play as the track mixes them.
			Channel& channel = input.channels.at(track.channel);
			const auto channelsOf = [&project](const AudioEvent* source)
			{ return project.media.at(project.clips.at(source->clip).media).channels; };
			const int channels = channelsOf(&lead);
			if (channels <= 2 &&
				std::all_of(events.begin(), events.end(),
					[&](const AudioEvent* source) { return channelsOf(source) == channels; }))
				channel.format = channels == 1 ? ChannelFormat::Mono : ChannelFormat::Stereo;

			std::string name = event.name.empty() ? project.clips.at(lead.clip).name : event.name;
			if (name.empty())
				name = "Bounce";
			Json places = Json::object();
			for (const ObjectId id : group.events)
			{
				const RenderPlace& place = played.at(id).place;
				places[std::to_string(id)] = {place.start, place.end, place.frame};
			}
			result.request = {{"folder", folder}, {"name", name}, {"channels", {track.channel}}, {"start", group.start},
				{"end", group.end}, {"point", "source"}, {"sampleFormat", "float32"}, {"liveStart", liveIn},
				{"liveEnd", liveOut}, {"places", std::move(places)}};
			result.project = std::move(input);
			return result;
		}

		// Fills in the bounces of the events and parts that ids name.
		void prepare(const Project& project, const std::vector<ObjectId>& ids, const std::string& folder,
			bool mutedLikeDeleted, Pending& pending)
		{
			require(!ids.empty(), "events must not be empty");
			std::set<ObjectId> seen;
			std::set<ObjectId> tracks;
			for (const ObjectId id : ids)
			{
				require(seen.insert(id).second, "event " + std::to_string(id) + " is named twice");
				const auto event = project.audioEvents.find(id);
				const auto part = project.audioParts.find(id);
				require(event != project.audioEvents.end() || part != project.audioParts.end(),
					"there is no audio event or audio part " + std::to_string(id));
				tracks.insert(event != project.audioEvents.end() ? event->second.track : part->second.track);
			}
			for (const ObjectId id : tracks)
			{
				const Track& track = project.trackById.at(id);
				require(track.enabled, track.name + " is disabled");
				require(!track.frozen, track.name + " is frozen: unfreeze it to bounce its events");
			}
			const Project empty = withoutEvents(project, tracks);
			// All events of the tracks, as those that stay count in where the others play.
			Project whole = empty;
			whole.audioParts = project.audioParts;
			for (const auto& [id, event] : project.audioEvents)
			{
				require(seen.count(id) == 0 || seen.count(event.part) == 0,
					"event " + std::to_string(id) + " is in audio part " + std::to_string(event.part) +
						", which is bounced as a whole");
				if (tracks.count(event.track) != 0)
					whole.audioEvents[id] = event;
				if (event.part != 0 && (seen.count(id) != 0 || seen.count(event.part) != 0))
					whole.audioParts.at(event.part).mute = false;
			}
			const std::map<ObjectId, Played> played = playedBy(whole, mutedLikeDeleted);
			const std::vector<Group> groups = groupsOf(project, ids, pending.replace, played);
			for (const Group& group : groups)
				pending.bounces.push_back(bounceOf(project, empty, group, played, folder));
			if (!pending.replace)
				return;
			// The part that an event stays in would cut the new one where it cuts the old one by its own length.
			for (const Group& group : groups)
				if (const ObjectId part = project.audioEvents.at(group.events.front()).part;
					group.part == 0 && part != 0)
					reach(whole, part, group.end, pending.partLengths);
			pending.lengths = lengthened(std::move(whole), groups, played, mutedLikeDeleted, pending.partLengths);
		}

		// The job: renders the files, then puts them into the project on the command thread.
		Json render(JobContext& job, const std::vector<Jobs::Work>& work, uint64_t token)
		{
			std::vector<std::string> written;
			try
			{
				for (size_t i = 0; i < work.size(); ++i)
				{
					job.checkCancelled();
					StepProgress progress(job, i, work.size());
					written.push_back(work[i](progress).at("files").at(0).at("path").get<std::string>());
				}
				job.checkCancelled();
				return job.command("event.finishBounce", {{"token", token}, {"files", written}});
			}
			catch (...)
			{
				removeFiles(written);
				if (job.cancelled())
					throw JobCancelled();
				throw;
			}
		}

		Json finish(ProjectModel& model, Project& project, const Pending& pending, CommandContext& context)
		{
			const auto files = context.parameters().at("files").get<std::vector<std::string>>();
			require(files.size() == pending.bounces.size(), "every bounce needs its file");
			require(model.openedRevision() == pending.opened, "another project was opened meanwhile");
			require(!pending.replace || context.call("project.revision").at("revision") == pending.revision,
				"project changed meanwhile; bounce again");
			Json events = Json::array();
			Json media = Json::array();
			Json clips = Json::array();
			for (size_t i = 0; i < files.size(); ++i)
			{
				const Bounce& bounce = pending.bounces[i];
				const Json file = model.runEdit("media.add", project, {{"path", files[i]}}, context).at("media");
				Clip clip;
				clip.id = project.newId();
				clip.name = std::filesystem::u8path(files[i]).stem().u8string();
				clip.media = file.at("id").get<ObjectId>();
				clip.fadedIn = bounce.fadedIn;
				clip.fadedOut = bounce.fadedOut;
				project.clips[clip.id] = clip;
				context.emit("clip.added", {{"clip", toJson(project, clip)}});
				media.push_back(clip.media);
				clips.push_back(clip.id);
				if (!pending.replace)
					continue;
				require(project.media.at(clip.media).length == bounce.event.length,
					"the bounced file isn't as long as its events");
				removeEvents(project, bounce.sources, context);
				AudioEvent event = bounce.event;
				event.id = project.newId();
				event.clip = clip.id;
				if (project.audioEvents.count(event.crossfade.from) == 0)
					event.crossfade = Crossfade(); // bounced as well, in another group
				project.audioEvents[event.id] = event;
				context.emit("audioEvent.added", {{"event", toJson(event)}});
				if (const auto next = project.audioEvents.find(bounce.next); next != project.audioEvents.end())
				{
					next->second.crossfade = bounce.nextCrossfade;
					next->second.crossfade.from = event.id;
					context.emit("audioEvent.changed", {{"event", toJson(next->second)}});
				}
				events.push_back(event.id);
			}
			for (const auto& [id, length] : pending.partLengths)
			{
				AudioPart& part = project.audioParts.at(id);
				part.length = length;
				context.emit("audioPart.changed", {{"part", toJson(part)}});
			}
			for (const auto& [id, length] : pending.lengths)
			{
				AudioEvent& event = project.audioEvents.at(id);
				event.length = length;
				context.emit("audioEvent.changed", {{"event", toJson(event)}});
			}
			return {{"events", std::move(events)}, {"media", std::move(media)}, {"clips", std::move(clips)}};
		}
	}

	void registerBounceCommands(ProjectModel& model, Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		// The running bounces by token; each lives as long as its job.
		const auto running = std::make_shared<std::map<uint64_t, std::weak_ptr<Pending>>>();
		engine.registerCommand(
			{"event.bounce", 1,
				"Bounce Selection (reference manual pp. 227, 246): renders audio events, with their fades, volume, "
				"volume curve, phase, warping and transposition, into new 32-bit float WAV files at the project's "
				"sample rate in the project's media folder (for a project without a file, the folder its recordings go "
				"to, and refused without that folder), without the track's plugins, strip and fader, and adds a clip "
				"of each to the pool. events are audio events and audio parts, by id: a part makes one file of all "
				"its events, as long as the part, and so do events of one track that overlap or follow each other, "
				"such as comped takes; other events make a file each. A file is named after the audio part or its "
				"first event. With replace true a new event that plays the new clip takes the place of each file's "
				"events or part, at the front one's place in the stack and on its lane, in the first one's group "
				"(event.group); it sounds bit-identical to them. Where they crossfade with an event that isn't "
				"bounced, by a crossfade or an "
				"auto crossfade, the fade and the crossfade there stay on the new event instead of in the file, and "
				"the samples there can differ by rounding. "
				"Muted events make a muted event with their audio; a muted event among others that play is silent. "
				"replace false (the default) leaves the events alone. Refused for tracks that are disabled or "
				"frozen, with replace for locked events, parts and tracks, and like mixdown.export without an audio "
				"device, "
				"while recording and while the device runs at another sample rate than the project. The original "
				"files are never written. Returns a cancellable job; its result has the new events (none without "
				"replace), media files and clips, in one order. One undo step. A failed or cancelled job removes its "
				"files; with replace it fails if the project changed meanwhile. Not usable inside "
				"history.transaction.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties", {{"events", ids}, {"replace", {{"type", "boolean"}}}}}, {"required", {"events"}}},
				{{"type", "object"}, {"properties", {{"job", Jobs::schema()}}}, {"required", {"job"}}}, false},
			[&model, &engine, running](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::filesystem::path folder = model.writeFolder();
				require(!folder.empty(), "there is no folder to bounce into: save the project first");
				const auto pending = std::make_shared<Pending>();
				pending->replace = parameters.value("replace", false);
				pending->revision = context.call("project.revision").at("revision").get<uint64_t>();
				pending->opened = model.openedRevision();
				prepare(model.project(), parameters.at("events").get<std::vector<ObjectId>>(), folder.u8string(),
					context.call("settings.get", {{"key", "editing.treatMutedAudioLikeDeleted"}})
						.at("value")
						.get<bool>(),
					*pending);
				std::vector<Jobs::Work> work;
				for (Bounce& bounce : pending->bounces)
				{
					work.push_back(engine.prepareMixdown(bounce.request, &bounce.project));
					bounce.project = Project(); // the work has what it plays
				}
				for (auto it = running->begin(); it != running->end();)
					it = it->second.expired() ? running->erase(it) : std::next(it);
				const uint64_t token = running->empty() ? 1 : running->rbegin()->first + 1;
				(*running)[token] = pending;
				Json started = engine.startJob("event.bounce",
					[pending, work = std::move(work), token](JobContext& job) { return render(job, work, token); });
				pending->job = started.at("job").at("id").get<uint64_t>();
				return started;
			});
		model.addEdit(engine,
			{"event.finishBounce", 1,
				"Internal: puts the files of an event.bounce job into the project; only that job may call it.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"token", integer}, {"files", {{"type", "array"}, {"items", {{"type", "string"}}}}}}},
					{"required", {"token", "files"}}},
				{{"type", "object"}, {"properties", {{"events", ids}, {"media", ids}, {"clips", ids}}},
					{"required", {"events", "media", "clips"}}},
				false},
			"Bounce Selection",
			[&model, &engine, running](Project& project, CommandContext& context)
			{
				require(context.internal(), "only a bounce job can apply its result");
				const auto found = running->find(context.parameters().at("token").get<uint64_t>());
				const std::shared_ptr<Pending> pending = found != running->end() ? found->second.lock() : nullptr;
				require(pending != nullptr, "there is no such bounce");
				require(!engine.jobCancelled(pending->job), "the bounce was cancelled");
				return finish(model, project, *pending, context);
			});
	}
}
