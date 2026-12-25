// SPDX-License-Identifier: GPL-3.0-or-later
// Audio quantizing (#145, docs/features/audio-quantize.md, reference manual pp. 367-380): audio event starts, warp
// quantizing of warp markers, and several audio tracks sliced, warp marked and crossfaded together.
#include "engine/document/audioquantize.h"

#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/warp.h"
#include "engine/dsp/warp.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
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

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		time::Samples startOf(const Project& project, const AudioEvent& event)
		{
			return time::toSamples(event.position, project.tempo, project.sampleRate);
		}

		// Project samples after the event's start where its snap point plays; 0 without one inside it.
		time::Samples snapOffset(const Project& project, const AudioEvent& event)
		{
			if (!event.snapPoint || *event.snapPoint < event.offset || *event.snapPoint >= event.offset + event.length)
				return 0;
			return std::llround(eventSamples(project, event, static_cast<double>(*event.snapPoint - event.offset)));
		}

		// The project sample where a clip frame of the event plays.
		time::Samples sampleOf(const Project& project, const AudioEvent& event, time::Samples frame)
		{
			return startOf(project, event) +
				std::llround(eventSamples(project, event, static_cast<double>(frame - event.offset)));
		}

		time::Samples clipLength(const Project& project, const Clip& clip)
		{
			return project.media.at(clip.media).length;
		}

		// Where the clip's frame plays through its warp markers alone, in clip frames.
		time::Samples markedFrame(const std::vector<WarpMarker>& markers, time::Samples length, time::Samples frame)
		{
			std::vector<dsp::WarpPoint> map{{0.0, 0.0}};
			for (const WarpMarker& marker : markers)
				if (marker.position < length && marker.target < length)
					map.push_back({static_cast<double>(marker.position), static_cast<double>(marker.target)});
			map.push_back({static_cast<double>(length), static_cast<double>(length)});
			return std::llround(dsp::warpTarget(map, static_cast<double>(frame)));
		}

		// Quantizes the warp markers inside one event (positions after its offset and before its end), or inside the
		// part of it in range (project samples, #1579).
		void quantizeMarkers(Project& project, const AudioEvent& event, const midi::QuantizeGrid& grid,
			const std::optional<SampleRange>& range)
		{
			Clip& clip = project.clips.at(event.clip);
			const time::Samples length = clipLength(project, clip);
			const time::Samples start = startOf(project, event);
			time::Samples first = event.offset;
			time::Samples last = std::min(event.offset + event.length, length);
			const time::Samples end = last;
			if (range)
			{
				const auto frameAt = [&](time::Samples sample) -> time::Samples
				{
					return event.offset +
						std::llround(eventFrames(project, event, static_cast<double>(sample - start)));
				};
				first = std::max(first, frameAt(range->start));
				last = std::min(last, frameAt(range->end));
				if (first >= last)
					return;
			}
			const auto inside = [first, last](const WarpMarker& marker)
			{ return marker.position > first && marker.position < last; };
			std::vector<WarpMarker>& markers = clip.warp.markers;
			const std::vector<WarpMarker> unchanged = markers;
			if (std::none_of(markers.begin(), markers.end(), inside))
			{
				const std::vector<bool> active = activeHitpoints(project, clip);
				for (size_t i = 0; i < clip.hitpoints.size(); ++i)
					if (active[i] && clip.hitpoints[i].position > first && clip.hitpoints[i].position < last)
						addNeutralMarker(clip, length, clip.hitpoints[i].position);
			}
			if (std::none_of(markers.begin(), markers.end(), inside))
				return;
			// The event's start, or the range's, keeps playing the frame it plays, so that each marker inside plays
			// where its own target puts it; so does the range's end, so that the audio after it stays where it plays
			// (p. 370).
			addNeutralMarker(clip, length, first);
			if (last < end)
				addNeutralMarker(clip, length, last);

			// Where each marker plays and where quantizing takes it, in project samples after the event's start.
			struct Move
			{
				size_t index = 0;
				double from = 0.0;
				std::optional<double> to;
				time::Ticks grid = 0;
				time::Ticks distance = 0;
			};
			std::vector<Move> moves;
			for (size_t i = 0; i < markers.size(); ++i)
			{
				if (!inside(markers[i]))
					continue;
				Move move;
				move.index = i;
				move.from = warpedOffset(project, event, static_cast<double>(markers[i].position));
				const time::Ticks tick = project.tempo.toTicks(start + std::llround(move.from), project.sampleRate);
				move.grid = grid.nearest(grid.preQuantized(tick)).position;
				move.distance = std::llabs(move.grid - tick);
				if (const auto quantized = midi::quantizedPosition(grid, tick, static_cast<uint64_t>(tick)))
					move.to = static_cast<double>(project.tempo.toSamples(*quantized, project.sampleRate) - start);
				moves.push_back(move);
			}
			// Of the markers nearest to the same grid position, the nearest goes there (p. 370).
			for (Move& move : moves)
				for (const Move& other : moves)
					if (&other != &move && other.grid == move.grid &&
						(other.distance < move.distance ||
							(other.distance == move.distance && other.index < move.index)))
						move.to.reset();
			// The others keep their places relative to the markers around them that move, and the event's start.
			const double startsAt = range ? warpedOffset(project, event, static_cast<double>(first)) : 0.0;
			std::vector<std::pair<double, double>> anchors{{startsAt, startsAt}};
			for (const Move& move : moves)
				if (move.to)
					anchors.emplace_back(move.from, *move.to);
			if (last < end)
			{
				const double endsAt = warpedOffset(project, event, static_cast<double>(last));
				anchors.emplace_back(endsAt, endsAt);
			}
			for (Move& move : moves)
			{
				if (move.to)
					continue;
				const auto after = std::find_if(anchors.begin(), anchors.end(),
					[&move](const std::pair<double, double>& anchor) { return anchor.first > move.from; });
				const auto& [from, to] = *std::prev(after);
				if (after == anchors.end())
					move.to = move.from + (to - from);
				else
					move.to = to + ((move.from - from) * (after->second - to) / (after->first - from));
			}
			// Each marker's target: the clip frame from which the warp plays it there, between the markers around it.
			// The clip's stretch takes its part of the stretcher's range.
			const double least = realtimeLimits(clip.warp).minRatio / clip.warp.stretch;
			const double most = realtimeLimits(clip.warp).maxRatio / clip.warp.stretch;
			for (const Move& move : moves)
			{
				WarpMarker& marker = markers[move.index];
				const double to = move.to.value_or(move.from); // every move has one by now
				// Between the marker before it and the first one after the event (or the clip's ends), and within
				// the real-time stretcher's range of both, so that playback follows it (dsp::WarpReader).
				const WarpMarker before = move.index == 0 ? WarpMarker{} : markers[move.index - 1];
				const auto next = std::find_if(markers.begin() + static_cast<std::ptrdiff_t>(move.index) + 1,
					markers.end(), [last](const WarpMarker& each) { return each.position >= last; });
				const WarpMarker after = next == markers.end() ? WarpMarker{length, length} : *next;
				const auto fromBefore = static_cast<double>(marker.position - before.position);
				// The fewest and most target frames that the sections from it to after may play in, each within
				// the range, so that the markers inside after it still find targets (#1129).
				time::Samples leastAfter = 0;
				time::Samples mostAfter = 0;
				for (auto each = markers.begin() + static_cast<std::ptrdiff_t>(move.index); each != next; ++each)
				{
					const time::Samples ends = std::next(each) == next ? after.position : std::next(each)->position;
					const auto section = static_cast<double>(ends - each->position);
					leastAfter += static_cast<time::Samples>(std::ceil(section * least));
					mostAfter += static_cast<time::Samples>(std::floor(section * most));
				}
				const time::Samples lowest = std::max(
					{before.target + 1, before.target + static_cast<time::Samples>(std::ceil(fromBefore * least)),
						after.target - mostAfter});
				time::Samples low = lowest;
				time::Samples high = std::min(
					{after.target - 1, before.target + static_cast<time::Samples>(std::floor(fromBefore * most)),
						after.target - leastAfter});
				if (low > high)
					continue;
				const auto playsAt = [&](time::Samples target)
				{
					marker.target = target;
					return warpedOffset(project, event, static_cast<double>(marker.position));
				};
				while (low < high)
				{
					const time::Samples middle = low + ((high - low) / 2);
					if (playsAt(middle) < to)
						low = middle + 1;
					else
						high = middle;
				}
				// The first target that plays it there or later, or the one before if that comes nearer.
				const bool earlier = low > lowest && std::abs(playsAt(low - 1) - to) <= std::abs(playsAt(low) - to);
				marker.target = earlier ? low - 1 : low;
			}
			checkMarkers(clip.warp, length, unchanged);
		}

		std::vector<ObjectId> eventList(const Project& project, const Json& ids)
		{
			std::vector<ObjectId> events;
			for (const Json& id : ids)
			{
				const auto event = id.get<ObjectId>();
				require(project.audioEvents.count(event) != 0, "no audio event " + std::to_string(event));
				if (std::find(events.begin(), events.end(), event) == events.end())
					events.push_back(event);
			}
			return events;
		}

		// Where several tracks' events are sliced or get warp markers (pp. 378-380): at the hitpoints that count of
		// the track with the highest priority (0 leaves a track out, default 1), then at those of the others that have
		// none of a higher priority, or of the same priority earlier, within range. Range tells when hitpoints of
		// different tracks mark the same beat; two of one track, such as a flam, stay two positions. In project
		// samples. Without any, it fails if required, otherwise there are none.
		std::vector<time::Samples> groupPositions(
			const Project& project, const std::vector<ObjectId>& events, const Json& parameters, bool required = true)
		{
			std::map<ObjectId, int> priorities;
			for (const Json& item : parameters.value("priorities", Json::array()))
			{
				const int priority = item.at("priority").get<int>();
				require(priority >= 0 && priority <= 5, "priority must be 0 to 5");
				priorities[item.at("track").get<ObjectId>()] = priority;
			}
			const double range = parameters.value("range", 20.0);
			require(range >= 0.0 && range <= 1000.0, "range must be 0 to 1000 ms");
			const auto distance = std::llround(range * project.sampleRate / 1000.0);

			// A hitpoint that counts, where it plays: the negated priority sorts the highest first.
			struct Candidate
			{
				int priority = 0;
				time::Samples at = 0;
				ObjectId track = 0;
			};
			std::vector<Candidate> candidates;
			for (const ObjectId id : events)
			{
				const AudioEvent& event = project.audioEvents.at(id);
				const auto found = priorities.find(event.track);
				const int priority = found == priorities.end() ? 1 : found->second;
				if (priority == 0)
					continue;
				const Clip& clip = project.clips.at(event.clip);
				const std::vector<bool> active = activeHitpoints(project, clip);
				for (size_t i = 0; i < clip.hitpoints.size(); ++i)
				{
					const time::Samples frame = clip.hitpoints[i].position;
					if (active[i] && frame >= event.offset && frame < event.offset + event.length)
						candidates.push_back({-priority, sampleOf(project, event, frame), event.track});
				}
			}
			std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b)
				{ return std::tie(a.priority, a.at, a.track) < std::tie(b.priority, b.at, b.track); });
			std::vector<Candidate> taken;
			for (const Candidate& candidate : candidates)
				if (std::none_of(taken.begin(), taken.end(), [&candidate, distance](const Candidate& each)
						{ return each.track != candidate.track && std::llabs(each.at - candidate.at) <= distance; }))
					taken.push_back(candidate);
			std::sort(taken.begin(), taken.end(), [](const Candidate& a, const Candidate& b) { return a.at < b.at; });
			// Two events of one track can have hitpoints at the same place; the range merges hitpoints of different
			// tracks, not those (#1268).
			taken.erase(std::unique(taken.begin(), taken.end(),
							[](const Candidate& a, const Candidate& b) { return a.at == b.at; }),
				taken.end());
			std::vector<time::Samples> positions;
			positions.reserve(taken.size());
			for (const Candidate& candidate : taken)
				positions.push_back(candidate.at);
			require(!required || !positions.empty(),
				"the events have no hitpoints that count on tracks with a priority above 0: detect them first");
			return positions;
		}

		Json emitEvent(const AudioEvent& event, CommandContext& context)
		{
			context.emit("audioEvent.changed", {{"event", toJson(event)}});
			return event.id;
		}

		// What quantizing and the panel's length changes move in an event, as its origin keeps it.
		EventTiming timingOf(const AudioEvent& event)
		{
			return {event.position, event.offset, event.length, event.crossfade};
		}

		// The timing quantizing starts from and resetting puts back: the original while the event still is where
		// quantizing put it, otherwise current, since the event was moved by other means. An offset, length or
		// crossfade changed by other means since quantizing counts as the original, as a note's length or velocity
		// changed by other means stays (midi/quantize.cpp).
		EventTiming originalOf(const AudioEvent& event, const EventTiming& current)
		{
			if (!event.quantizeOrigin || event.quantizeOrigin->quantized.position != current.position)
				return current;
			const EventQuantizeOrigin& origin = *event.quantizeOrigin;
			EventTiming original = origin.original;
			if (current.offset != origin.quantized.offset)
				original.offset = current.offset;
			if (current.length != origin.quantized.length)
				original.length = current.length;
			if (!(current.crossfade == origin.quantized.crossfade))
				original.crossfade = current.crossfade;
			return original;
		}

		// The Slice Rules' offset in project samples: how much earlier than each position the events are cut.
		time::Samples sliceOffset(const Project& project, const Json& parameters)
		{
			const double offsetMs = parameters.value("offset", 0.0);
			require(offsetMs >= 0.0 && offsetMs <= 1000.0, "offset must be 0 to 1000 ms");
			return std::llround(offsetMs * project.sampleRate / 1000.0);
		}

		// quantize.slicePositions: where quantize.slice would cut, for the project window's cutting positions.
		Json slicePositions(const Project& project, const Json& parameters)
		{
			const std::vector<ObjectId> events = eventList(project, parameters.at("events"));
			const time::Samples offset = sliceOffset(project, parameters);
			Json cuts = Json::array();
			for (const time::Samples position : groupPositions(project, events, parameters, false))
				if (std::any_of(events.begin(), events.end(),
						[&](ObjectId id)
						{
							const AudioEvent& event = project.audioEvents.at(id);
							const EventSpan span = eventSpan(project, event);
							return !isLocked(project, event) && position - offset > span.start &&
								position - offset < span.end;
						}))
					cuts.push_back(position - offset);
			return {{"positions", std::move(cuts)}};
		}

		// quantize.slice: cuts every event offset before each position and gives the slices snap points there.
		Json slice(ProjectModel& model, Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<ObjectId> events = eventList(project, parameters.at("events"));
			const std::vector<time::Samples> positions = groupPositions(project, events, parameters);
			const time::Samples offset = sliceOffset(project, parameters);
			Json made = Json::array();
			for (const ObjectId id : events)
			{
				AudioEvent& event = project.audioEvents.at(id);
				Json pieces = Json::array({id});
				if (isLocked(project, event))
				{
					made.push_back(id);
					continue;
				}
				// What it was before slicing, unquantized, for the Reset of the Slice Rules to put back (p. 378). A
				// slice cut again stays one of its event's: event.split makes each piece of it one.
				if (!event.sliceOrigin && event.slicedFrom == 0)
					event.sliceOrigin = SliceOrigin{originalOf(event, timingOf(event)), event.snapPoint, event.fadeOut};
				const EventSpan span = eventSpan(project, event);
				Json cuts = Json::array();
				for (const time::Samples position : positions)
					if (position - offset > span.start && position - offset < span.end)
						cuts.push_back(position - offset);
				if (!cuts.empty())
				{
					const Json added =
						model.runEdit("event.split", project, {{"events", {id}}, {"positions", cuts}}, context)
							.at("events");
					pieces.insert(pieces.end(), added.begin(), added.end());
				}
				// Each slice snaps at its hitpoint, so that quantizing moves the slices of every track at the same
				// place alike. A slice that starts at no position snaps at its start instead: the snap point
				// event.split copied from the event is one of its own, and would take its track out of phase.
				for (const Json& piece : pieces)
				{
					AudioEvent& each = project.audioEvents.at(piece.get<ObjectId>());
					const EventSpan at = eventSpan(project, each);
					const auto own = std::find_if(positions.begin(), positions.end(),
						[&at](time::Samples position) { return position >= at.start && position < at.end; });
					if (own != positions.end() && *own - offset <= at.start)
						each.snapPoint = each.offset +
							std::llround(eventFrames(project, each, static_cast<double>(*own - at.start)));
					else
						each.snapPoint.reset();
					emitEvent(each, context);
					made.push_back(piece);
				}
			}
			return {{"events", std::move(made)}, {"positions", positions}};
		}

		// quantize.createWarpMarkers: a warp marker at each position in every event's clip, changing nothing yet.
		Json createWarpMarkers(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<ObjectId> events = eventList(project, parameters.at("events"));
			const std::vector<time::Samples> positions = groupPositions(project, events, parameters);
			std::vector<ObjectId> clips;
			for (const ObjectId id : events)
			{
				const AudioEvent& event = project.audioEvents.at(id);
				Clip& clip = project.clips.at(event.clip);
				const EventSpan span = eventSpan(project, event);
				bool added = false;
				for (const time::Samples position : positions)
				{
					if (position < span.start || position >= span.end)
						continue;
					const time::Samples frame = event.offset +
						std::llround(eventFrames(project, event, static_cast<double>(position - span.start)));
					if (!addNeutralMarker(clip, clipLength(project, clip), frame))
						continue;
					added = true;
					// The Reset of the Warp Marker Creation Rules removes it (p. 380).
					clip.warp.created.push_back(frame);
				}
				if (added && std::find(clips.begin(), clips.end(), clip.id) == clips.end())
					clips.push_back(clip.id);
			}
			for (const ObjectId id : clips)
				context.emit("clip.changed", {{"clip", toJson(project, project.clips.at(id))}});
			return {{"clips", clips}, {"positions", positions}};
		}

		// quantize.crossfade (p. 379): on each track, removes the overlaps and closes the gaps between the events
		// one after the other, then crossfades them over length.
		Json crossfade(ProjectModel& model, Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<ObjectId> events = eventList(project, parameters.at("events"));
			const double lengthMs = parameters.value("length", 10.0);
			require(lengthMs >= 0.0 && lengthMs <= 500.0, "length must be 0 to 500 ms");
			const double crossfadeSamples = lengthMs * project.sampleRate / 1000.0;
			std::map<ObjectId, std::vector<ObjectId>> tracks;
			// Where each event is now, so that resetting can put back what this step changes in it (p. 367).
			std::map<ObjectId, EventTiming> was;
			for (const ObjectId id : events)
			{
				tracks[project.audioEvents.at(id).track].push_back(id);
				was[id] = timingOf(project.audioEvents.at(id));
			}
			std::vector<ObjectId> changed;
			const auto note = [&changed](ObjectId id)
			{
				if (std::find(changed.begin(), changed.end(), id) == changed.end())
					changed.push_back(id);
			};
			for (auto& [track, ids] : tracks)
			{
				std::sort(ids.begin(), ids.end(),
					[&project](ObjectId a, ObjectId b)
					{
						return std::make_pair(startOf(project, project.audioEvents.at(a)), a) <
							std::make_pair(startOf(project, project.audioEvents.at(b)), b);
					});
				for (size_t i = 1; i < ids.size(); ++i)
				{
					AudioEvent& a = project.audioEvents.at(ids[i - 1]);
					AudioEvent& b = project.audioEvents.at(ids[i]);
					const EventSpan first = eventSpan(project, a);
					const EventSpan second = eventSpan(project, b);
					if (isLocked(project, a) || isLocked(project, b) || second.start <= first.start)
						continue;
					if (first.end > second.start)
					{
						a.length =
							std::llround(eventFrames(project, a, static_cast<double>(second.start - first.start)));
						note(a.id);
					}
					else if (first.end < second.start)
					{
						// Measured through the warp from b's offset as it is, as sizing its start does.
						const time::Samples frames = std::min<time::Samples>(b.offset,
							-std::llround(eventFrames(project, b, static_cast<double>(first.end - second.start))));
						const time::Samples start =
							second.start + std::llround(eventSamples(project, b, -static_cast<double>(frames)));
						b.offset -= frames;
						b.length += frames;
						b.position = time::rebase(
							{time::TimeBase::Linear, start}, b.position.base, project.tempo, project.sampleRate);
						note(b.id);
					}
					const Clip& clip = project.clips.at(a.clip);
					const EventSpan before = eventSpan(project, a);
					const time::Samples extension = std::min<time::Samples>(
						std::llround(eventFrames(
							project, a, static_cast<double>(before.end - before.start) + crossfadeSamples)) -
							a.length,
						clipLength(project, clip) - (a.offset + a.length));
					if (extension <= 0)
						continue;
					a.length += extension;
					// Only into an event that it overlaps and that goes on after it: a gap that the later event's audio
					// can't close stays.
					const time::Samples end = eventSpan(project, a).end;
					const EventSpan next = eventSpan(project, b);
					if (end <= next.start || end >= next.end)
					{
						a.length -= extension;
						continue;
					}
					note(a.id);
					note(b.id); // it crossfades from a now, which resetting puts back to what it was
					model.runEdit("crossfade.set", project, {{"from", a.id}, {"to", b.id}}, context);
				}
			}
			for (const ObjectId id : changed)
			{
				AudioEvent& event = project.audioEvents.at(id);
				// Resetting puts back where the event was before this step, so that the slices tile again with no
				// overlaps and no gaps left.
				event.quantizeOrigin = EventQuantizeOrigin{originalOf(event, was.at(id)), timingOf(event)};
				emitEvent(event, context);
			}
			return {{"events", changed}};
		}

		// quantize.nudgeCrossfade (p. 379): moves the area of each crossfade into one of the events by amount ms, the
		// end of the event it comes from and the start of this one alike, so that the crossfade stays as long.
		Json nudgeCrossfade(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<ObjectId> events = eventList(project, parameters.at("events"));
			const double amountMs = parameters.value("amount", 1.0);
			require(amountMs >= -100.0 && amountMs <= 100.0, "amount must be -100 to 100 ms");
			const time::Samples samples = std::llround(amountMs * project.sampleRate / 1000.0);
			std::vector<ObjectId> changed;
			for (const ObjectId id : events)
			{
				AudioEvent& b = project.audioEvents.at(id);
				const auto from = project.audioEvents.find(b.crossfade.from);
				if (samples == 0 || from == project.audioEvents.end() || !crossfadeApplies(project, b) ||
					isLocked(project, b) || isLocked(project, from->second))
					continue;
				AudioEvent& a = from->second;
				const AudioEvent oldA = a;
				const AudioEvent oldB = b;
				const EventSpan first = eventSpan(project, a);
				const EventSpan second = eventSpan(project, b);
				a.length =
					std::llround(eventFrames(project, a, static_cast<double>(first.end + samples - first.start)));
				const time::Samples frames = std::llround(eventFrames(project, b, static_cast<double>(samples)));
				b.offset += frames;
				b.length -= frames;
				b.position = time::rebase(
					{time::TimeBase::Linear,
						second.start + std::llround(eventSamples(project, oldB, static_cast<double>(frames)))},
					b.position.base, project.tempo, project.sampleRate);
				// Only as far as both clips have audio and the crossfade still plays.
				if (a.length <= 0 || a.offset + a.length > clipLength(project, project.clips.at(a.clip)) ||
					b.offset < 0 || b.length <= 0 || !crossfadeApplies(project, b))
				{
					a = oldA;
					b = oldB;
					continue;
				}
				// Resetting puts back where they were before quantizing, as after the Crossfade step.
				for (AudioEvent* event : {&a, &b})
				{
					const EventTiming was = timingOf(event == &a ? oldA : oldB);
					event->quantizeOrigin = EventQuantizeOrigin{originalOf(*event, was), timingOf(*event)};
					if (std::find(changed.begin(), changed.end(), event->id) == changed.end())
						changed.push_back(event->id);
				}
			}
			for (const ObjectId id : changed)
				emitEvent(project.audioEvents.at(id), context);
			return {{"events", changed}};
		}

		// quantize.resetSlices, the Reset of the Slice Rules (p. 378): puts the slices of each event that
		// quantize.slice cut back together into it, as it was before slicing.
		Json resetSlices(ProjectModel& model, Project& project, CommandContext& context)
		{
			std::vector<ObjectId> sliced; // the events the slices were cut from
			for (const ObjectId id : eventList(project, context.parameters().at("events")))
			{
				const AudioEvent& event = project.audioEvents.at(id);
				const ObjectId from = event.sliceOrigin ? id : event.slicedFrom;
				const auto found = project.audioEvents.find(from);
				if (found != project.audioEvents.end() && found->second.sliceOrigin &&
					std::find(sliced.begin(), sliced.end(), from) == sliced.end())
					sliced.push_back(from);
			}
			std::map<ObjectId, ObjectId> removed; // slice, the event it goes back into
			Json reset = Json::array();
			for (const ObjectId id : sliced)
			{
				AudioEvent& event = project.audioEvents.at(id);
				// Its slices on its track; one moved to another track since, or a copy of one elsewhere, is the
				// user's own now.
				std::vector<ObjectId> slices;
				bool locked = isLocked(project, event);
				for (const auto& [other, each] : project.audioEvents)
					if (each.slicedFrom == id && each.track == event.track && each.clip == event.clip)
					{
						slices.push_back(other);
						locked = locked || each.lock;
					}
				// A locked event is protected from being edited (p. 276): the event and its slices stay.
				if (locked)
					continue;
				// The origin changes its time base with the track's (rebaseTrack), but the event may have moved onto
				// a track of the other one since.
				const SliceOrigin origin = *event.sliceOrigin;
				event.position =
					time::rebase(origin.timing.position, event.position.base, project.tempo, project.sampleRate);
				event.offset = origin.timing.offset;
				event.length = origin.timing.length;
				event.crossfade = origin.timing.crossfade;
				event.snapPoint = origin.snapPoint;
				event.fadeOut = origin.fadeOut;
				event.quantizeOrigin.reset();
				event.sliceOrigin.reset();
				for (const ObjectId slice : slices)
					removed[slice] = id;
				reset.push_back(id);
			}
			// Crossfades from the slices go to the events they go back into, and those of the events from before
			// slicing come back only from events still there.
			for (auto& [id, each] : project.audioEvents)
			{
				if (removed.count(id) != 0)
					continue;
				const auto follow = [&removed, &project](Crossfade& crossfade)
				{
					if (const auto into = removed.find(crossfade.from); into != removed.end())
						crossfade.from = into->second;
					else if (crossfade.from != 0 && project.audioEvents.count(crossfade.from) == 0)
						crossfade = Crossfade();
					else
						return false;
					return true;
				};
				bool changed = follow(each.crossfade);
				if (each.quantizeOrigin)
				{
					changed = follow(each.quantizeOrigin->original.crossfade) || changed;
					changed = follow(each.quantizeOrigin->quantized.crossfade) || changed;
				}
				if (changed || std::find(reset.begin(), reset.end(), Json(id)) != reset.end())
					emitEvent(each, context);
			}
			Json gone = Json::array();
			for (const auto& [slice, into] : removed)
				gone.push_back(slice);
			if (!gone.empty())
				model.runEdit("event.remove", project, {{"events", gone}}, context);
			return {{"events", std::move(reset)}, {"removed", std::move(gone)}};
		}

		// quantize.resetWarpMarkers, the Reset of the Warp Marker Creation Rules (p. 380): removes the warp markers
		// quantize.createWarpMarkers made in the events' clips, also once warp quantizing moved them.
		Json resetWarpMarkers(Project& project, CommandContext& context)
		{
			Json clips = Json::array();
			for (const ObjectId id : eventList(project, context.parameters().at("events")))
			{
				const AudioEvent& event = project.audioEvents.at(id);
				ClipWarp& warp = project.clips.at(event.clip).warp;
				if (isLocked(project, event) || warp.created.empty())
					continue;
				const std::vector<time::Samples> created = warp.created;
				const auto remove = [&created](std::vector<WarpMarker>& markers)
				{
					markers.erase(
						std::remove_if(markers.begin(), markers.end(), [&created](const WarpMarker& marker)
							{ return std::find(created.begin(), created.end(), marker.position) != created.end(); }),
						markers.end());
				};
				remove(warp.markers);
				if (warp.quantizeOrigin)
				{
					remove(warp.quantizeOrigin->original);
					remove(warp.quantizeOrigin->quantized);
					if (warp.quantizeOrigin->original == warp.quantizeOrigin->quantized)
						warp.quantizeOrigin.reset();
				}
				warp.created.clear();
				clips.push_back(event.clip);
				context.emit("clip.changed", {{"clip", toJson(project, project.clips.at(event.clip))}});
			}
			return {{"clips", std::move(clips)}};
		}
	}

	bool addNeutralMarker(Clip& clip, time::Samples length, time::Samples frame)
	{
		std::vector<WarpMarker>& markers = clip.warp.markers;
		if (frame <= 0 || frame >= length)
			return false;
		const auto next = std::find_if(
			markers.begin(), markers.end(), [frame](const WarpMarker& marker) { return marker.position >= frame; });
		if (next != markers.end() && next->position == frame)
			return false;
		const time::Samples target = markedFrame(markers, length, frame);
		const time::Samples before = next == markers.begin() ? 0 : std::prev(next)->target;
		const time::Samples after = next == markers.end() ? length : next->target;
		if (target <= before || target >= after)
			return false;
		markers.insert(next, {frame, target});
		return true;
	}

	bool quantizeEventStart(const Project& project, AudioEvent& event, const midi::QuantizeGrid& grid)
	{
		if (isLocked(project, event))
			return false;
		const EventTiming original = originalOf(event, timingOf(event));
		// Unless soft, from the original with its offset and length, so that the snap point is where it was before
		// the panel's steps nudged or stretched the event's start (#1581).
		AudioEvent from = event;
		if (!grid.settings().soft)
		{
			from.position = original.position;
			from.offset = original.offset;
			from.length = original.length;
		}
		const time::Samples snap = snapOffset(project, from);
		const time::Samples at = startOf(project, from) + snap;
		const bool musical = from.position.base == time::TimeBase::Musical;
		const time::Ticks tick =
			musical && snap == 0 ? from.position.value : project.tempo.toTicks(at, project.sampleRate);
		time::Position result = from.position;
		if (const auto moved = midi::quantizedPosition(grid, tick, static_cast<uint64_t>(tick)))
		{
			const int64_t delta = musical ? *moved - tick : project.tempo.toSamples(*moved, project.sampleRate) - at;
			result.value = std::max<int64_t>(from.position.value + delta, 0);
		}
		// The event keeps playing its clip from its offset: its start moves by how far that changed since.
		if (event.offset != from.offset)
		{
			from.position = result;
			const time::Samples start = startOf(project, from) +
				std::llround(eventSamples(project, from, static_cast<double>(event.offset - from.offset)));
			result = time::rebase({time::TimeBase::Linear, std::max<time::Samples>(start, 0)}, result.base,
				project.tempo, project.sampleRate);
		}
		const time::Position before = event.position;
		event.position = result;
		const EventTiming quantized = timingOf(event);
		if (quantized == original)
			event.quantizeOrigin.reset();
		else
			event.quantizeOrigin = EventQuantizeOrigin{original, quantized};
		return event.position != before;
	}

	bool resetEventQuantize(const Project& project, AudioEvent& event)
	{
		// A locked event is protected from being moved and edited (p. 276), as quantizing leaves it alone.
		if (isLocked(project, event) || !event.quantizeOrigin ||
			event.quantizeOrigin->quantized.position != event.position)
			return false;
		// Only what still is where quantizing and the panel's length changes left it goes back: an offset, length or
		// crossfade changed by other means since stays, as a note's length or velocity changed by other means does.
		// The crossfade is part of the state resetting returns to (p. 367), and the Crossfade step changes it (p. 379).
		const EventTiming original = originalOf(event, timingOf(event));
		event.position = original.position;
		event.offset = original.offset;
		event.length = original.length;
		event.crossfade = original.crossfade;
		event.quantizeOrigin.reset();
		return true;
	}

	std::vector<ObjectId> warpQuantize(Project& project, const std::vector<ObjectId>& events,
		const midi::QuantizeGrid& grid, const std::optional<SampleRange>& range)
	{
		// Each clip starts from its original markers once, so that its events don't undo each other's quantizing.
		std::map<ObjectId, ClipWarp> before;
		std::map<ObjectId, std::vector<WarpMarker>> originals;
		for (const ObjectId id : events)
		{
			const AudioEvent& event = project.audioEvents.at(id);
			if (isLocked(project, event) || before.count(event.clip) != 0)
				continue;
			ClipWarp& warp = project.clips.at(event.clip).warp;
			before[event.clip] = warp;
			const bool still = warp.quantizeOrigin && warp.quantizeOrigin->quantized == warp.markers;
			originals[event.clip] = still ? warp.quantizeOrigin->original : warp.markers;
			if (!grid.settings().soft && !range)
				warp.markers = originals[event.clip];
		}
		for (const ObjectId id : events)
		{
			const AudioEvent& event = project.audioEvents.at(id);
			if (!isLocked(project, event))
				quantizeMarkers(project, event, grid, range);
		}
		std::vector<ObjectId> changed;
		for (const auto& [id, warp] : before)
		{
			ClipWarp& now = project.clips.at(id).warp;
			if (now.markers == originals.at(id))
				now.quantizeOrigin.reset();
			else
				now.quantizeOrigin = WarpQuantizeOrigin{originals.at(id), now.markers};
			if (!(now == warp))
				changed.push_back(id);
		}
		return changed;
	}

	bool resetWarpQuantize(Clip& clip)
	{
		ClipWarp& warp = clip.warp;
		if (!warp.quantizeOrigin || warp.quantizeOrigin->quantized != warp.markers)
			return false;
		warp.markers = warp.quantizeOrigin->original;
		warp.quantizeOrigin.reset();
		return true;
	}

	void registerAudioQuantizeCommands(ProjectModel& model, Engine& engine)
	{
		const Json id = {{"type", "integer"}};
		const Json ids = {{"type", "array"}, {"items", id}};
		const Json number = {{"type", "number"}};
		const Json priorities = {{"type", "array"},
			{"items", objectSchema({{"track", id}, {"priority", {{"type", "integer"}}}}, {"track", "priority"})}};
		const std::string groupText =
			"The positions are the hitpoints that count (see clip.setHitpoints) of the events' clips: first those of "
			"the tracks with the highest priority in priorities ([{track, priority 0-5}], default 1; 0 leaves a "
			"track's hitpoints out), then those of the others with none of a higher priority, or of the same priority "
			"earlier, within range ms (default 20) of them. Range tells when hitpoints of different tracks mark "
			"the same beat; two of one track, such as a flam, stay two positions. The audio on all tracks should "
			"start and end together.";
		model.addEdit(engine,
			{"quantize.slice", 1,
				"Slices audio events of several tracks at the same positions, so that quantizing them keeps them phase "
				"coherent (Slice Rules, reference manual pp. 370-371, 378-379). " +
					groupText +
					" Every event is cut offset ms (default 0) before each position inside it, and each slice that "
					"starts there snaps at it (its snap point), so that quantize.apply moves the slices of every track "
					"at a position alike; the other slices get no snap point, so they snap at their starts. Locked "
					"events stay whole. Returns the events, the slices included, and the positions (project samples).",
				objectSchema(
					{{"events", ids}, {"priorities", priorities}, {"range", number}, {"offset", number}}, {"events"}),
				objectSchema({{"events", ids}, {"positions", ids}}, {"events", "positions"}), false},
			"Slice", [&model](Project& project, CommandContext& context) { return slice(model, project, context); });
		engine.registerCommand(
			{"quantize.slicePositions", 1,
				"Where quantize.slice would cut the audio events with the same parameters, changing nothing: the "
				"cutting positions the project window marks with vertical lines (reference manual p. 378). " +
					groupText +
					" Each cutting position is offset ms (default 0) before a position, inside an event that isn't "
					"locked. Returns them in project samples, by position; none when the events have no hitpoints "
					"that count.",
				objectSchema(
					{{"events", ids}, {"priorities", priorities}, {"range", number}, {"offset", number}}, {"events"}),
				objectSchema({{"positions", ids}}, {"positions"}), true},
			[&model](CommandContext& context) { return slicePositions(model.project(), context.parameters()); });
		model.addEdit(engine,
			{"quantize.createWarpMarkers", 1,
				"Creates warp markers in the clips of audio events of several tracks at the same positions, for "
				"warp quantizing them with quantize.apply (Warp Marker Creation Rules, reference manual pp. "
				"371-372, 379-380). " +
					groupText +
					" Each marker goes where the clip frame plays now, so nothing changes until quantizing moves "
					"them. Returns the clips changed and the positions (project samples).",
				objectSchema({{"events", ids}, {"priorities", priorities}, {"range", number}}, {"events"}),
				objectSchema({{"clips", ids}, {"positions", ids}}, {"clips", "positions"}), false},
			"Create warp markers", createWarpMarkers);
		model.addEdit(engine,
			{"quantize.crossfade", 1,
				"Corrects the overlaps and gaps between quantized audio events, such as slices (the quantize panel's "
				"Crossfades section, reference manual p. 379): on each track, in order, an event that overlaps the "
				"next one ends where that one starts, and an event after a gap starts earlier, where the one before "
				"ends, as far as its clip has audio there. Then each event goes on length ms (default 10, up to 500) "
				"into the next one and crossfades into it (crossfade.set). Locked events stay. quantize.reset puts "
				"every event it changed back to where it was before quantizing, crossfades included, so the ones this "
				"made go. Returns the events changed.",
				objectSchema({{"events", ids}, {"length", number}}, {"events"}),
				objectSchema({{"events", ids}}, {"events"}), false},
			"Crossfade",
			[&model](Project& project, CommandContext& context) { return crossfade(model, project, context); });
		model.addEdit(engine,
			{"quantize.nudgeCrossfade", 1,
				"Moves the crossfades into audio events, such as those quantize.crossfade made, by amount ms (default "
				"1, -100 to 100; negative moves them earlier): the end of the event each comes from and the start of "
				"the event moves alike, so the crossfade keeps its length and the audio in it moves (Nudge Crossfade "
				"Left/Right, reference manual p. 379), for example off an attack. A crossfade moves only as far as "
				"both clips have audio and it still plays; locked events stay. quantize.reset puts the events back "
				"to where they were before quantizing. Returns the events changed.",
				objectSchema({{"events", ids}, {"amount", number}}, {"events"}),
				objectSchema({{"events", ids}}, {"events"}), false},
			"Nudge crossfade", nudgeCrossfade);
		model.addEdit(engine,
			{"quantize.resetSlices", 1,
				"Puts audio events that quantize.slice cut back together (the Reset of the Slice Rules, reference "
				"manual p. 378): of each event that one of events is or is a slice of, the slices on its track, also "
				"those split from them since, are removed and the event gets back the position, offset, length, "
				"crossfade, snap point and fade out it had before slicing, unquantized; an event whose audio part "
				"moved since comes back where the part has it now. Crossfades from the slices go to it. An event "
				"that is locked, or has a locked slice, stays as it is with its slices. Returns the events put "
				"back together and the slices removed.",
				objectSchema({{"events", ids}}, {"events"}),
				objectSchema({{"events", ids}, {"removed", ids}}, {"events", "removed"}), false},
			"Reset slices",
			[&model](Project& project, CommandContext& context) { return resetSlices(model, project, context); });
		model.addEdit(engine,
			{"quantize.resetWarpMarkers", 1,
				"Removes the warp markers that quantize.createWarpMarkers made in the clips of audio events (the Reset "
				"of the Warp Marker Creation Rules, reference manual p. 380), also once warp quantizing moved them; "
				"the clip's other markers stay, and quantize.reset still puts those back. The clips of locked events "
				"keep them. Returns the clips changed.",
				objectSchema({{"events", ids}}, {"events"}), objectSchema({{"clips", ids}}, {"clips"}), false},
			"Reset warp markers", resetWarpMarkers);
	}
}
