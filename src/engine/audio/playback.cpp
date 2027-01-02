// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/playback.h"

#include "engine/audio/fades.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/rendersnapshot.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		// How far a stretched event's stream reads on past its end, in its file's frames: for the few up to the next
		// piece of its split (joinPieces), and the audio that converting the sample rate needs after them.
		constexpr time::Samples g_warpTail = 256;

		// The entry playing at position, or null.
		const PlaylistEntry* entryAt(const PlaylistLayer& layer, time::Samples position)
		{
			const auto entry = std::upper_bound(layer.begin(), layer.end(), position,
				[](time::Samples at, const PlaylistEntry& e) { return at < e.end; });
			return entry != layer.end() && entry->start <= position ? &*entry : nullptr;
		}

		// An entry of any layer that ends where entry starts and whose clip entry continues, other than the ones
		// already continued, or null.
		const PlaylistEntry* continued(
			const Playlist& playlist, const PlaylistEntry& entry, const std::vector<const PlaylistEntry*>& taken)
		{
			for (const PlaylistLayer& layer : playlist.layers)
			{
				const auto before = std::lower_bound(layer.begin(), layer.end(), entry.start,
					[](const PlaylistEntry& e, time::Samples at) { return e.end < at; });
				if (before != layer.end() && before->end == entry.start && before->media == entry.media &&
					before->frame + (before->end - before->start) == entry.frame &&
					std::find(taken.begin(), taken.end(), &*before) == taken.end())
					return &*before;
			}
			return nullptr;
		}

		// Saturated, so that a clip of a far lower rate than the project's can't overflow an event's end (#1906).
		time::Samples scaled(time::Samples frames, double ratio)
		{
			if (frames == 0)
				return 0; // even when a tiny clip rate makes the ratio infinite
			const auto limit = static_cast<double>(time::g_maxPosition);
			return std::llround(std::clamp(static_cast<double>(frames) * ratio, -limit, limit));
		}

		// An event on the track, in the project's samples, with the fades at its start and end.
		struct Placed
		{
			const RenderAudioEvent* event = nullptr;
			const RenderMedia* media = nullptr;
			double ratio = 1.0; // project samples per clip frame
			time::Samples start = 0;
			time::Samples end = 0;
			time::Samples frame = 0; // the clip's frame at start, at the project's sample rate
			std::optional<GainRamp> fadeIn;
			std::optional<GainRamp> fadeOut;
			bool crossfadeIn = false; // the fade in belongs to a crossfade
			bool crossfadeOut = false;
			// A muted event kept in the stack because editing.treatMutedAudioLikeDeleted is off: it covers what lies
			// behind it but plays nothing, so front() leaves a silent gap where it is in front.
			bool muted = false;
		};

		// Where an event ends in the project's samples, by its length, whatever its audio part cuts off it.
		time::Samples uncutEnd(const Placed& placed)
		{
			return placed.event->start + scaled(placed.event->length + placed.event->cutEnd, placed.ratio);
		}

		// Whether an event plays a media file of its own, through a stretcher of its own (RenderMedia::warp).
		bool stretched(const Placed& placed)
		{
			return !placed.media->warp.empty();
		}

		// The clip frames an event starts at and ends before, whatever its audio part cuts off its end.
		std::pair<time::Samples, time::Samples> clipFrames(const Placed& placed)
		{
			if (stretched(placed))
				return {
					std::llround(placed.media->warp.front().source), std::llround(placed.media->warp.back().source)};
			const RenderAudioEvent& event = *placed.event;
			return {event.offset, event.offset + event.length + event.cutEnd};
		}

		// The pieces of a split play as the event they were cut from (#2965). They continue each other in the clip, but
		// a split is at a whole project sample and at a whole clip frame: of a clip at a lower sample rate than the
		// project's, the piece before the split ends up to a clip frame before or after the one that goes on, and at
		// any other rate the clip's frame at the split rounds to a sample off. So each piece ends where the next one
		// starts, and goes on from the frame the one before it stops at, up to where the whole event ended. A piece
		// that is stretched or transposed plays through a stretcher of its own, from its own start: there only the gap
		// closes, as the piece before plays on up to the next one (g_warpTail). events are sorted by start.
		void joinPieces(std::vector<Placed>& events)
		{
			// The events so far by their file and the clip frame they end before, and the first piece of each one's
			// event, which the others are measured from, so that the rounding doesn't add up.
			std::multimap<std::pair<std::string_view, time::Samples>, size_t> ends;
			std::vector<size_t> whole(events.size());
			for (size_t i = 0; i < events.size(); ++i)
			{
				Placed& piece = events[i];
				const RenderAudioEvent& event = *piece.event;
				const std::string_view path = piece.media->path;
				const auto [first, last] = clipFrames(piece);
				whole[i] = i;
				// Of several events that end there, such as takes of one file on top of each other, the one at the
				// piece's place in the stack, and one that plays the file as the piece does.
				const auto likeness = [&piece](const Placed& before)
				{ return std::pair(before.event->front == piece.event->front, stretched(before) == stretched(piece)); };
				std::optional<size_t> found;
				const auto [from, to] = ends.equal_range({path, first});
				for (auto each = from; each != to && event.cutStart == 0; ++each)
				{
					const Placed& before = events[each->second];
					// What a stretched piece plays is rounded to whole frames of its own, so it can end a sample
					// off at any sample rate.
					double room = 0.0;
					if (stretched(before) || stretched(piece))
						room = std::max(1.0, piece.ratio);
					else if (piece.ratio > 1.0)
						room = piece.ratio;
					const auto meets = [&piece, room](time::Samples end)
					{ return static_cast<double>(std::abs(piece.start - end)) <= room; };
					// By its own length, and where an audio part split with it cuts it.
					const time::Samples end = uncutEnd(before);
					if (before.event->start < piece.start && meets(end) &&
						meets(std::min(end, before.event->partEnd)) &&
						(!found || likeness(events[*found]) < likeness(before)))
						found = each->second;
				}
				if (found)
				{
					Placed& before = events[*found];
					before.end = piece.start;
					if (!stretched(before) && !stretched(piece))
					{
						whole[i] = whole[*found];
						const Placed& start = events[whole[i]];
						piece.frame = start.frame + (piece.start - start.start);
						piece.end = std::max(piece.start + 1,
							std::min(start.start + scaled(last - start.event->offset, piece.ratio), event.partEnd));
					}
				}
				ends.insert({{path, last}, i});
			}
		}

		// A track's events where they play, with the pieces of a split joined.
		std::vector<Placed> placedEvents(
			const RenderSnapshot& snapshot, const RenderChannel& channel, bool treatMutedLikeDeleted)
		{
			std::vector<Placed> events;
			bool join = true;
			for (const RenderAudioEvent& event : channel.audioEvents)
			{
				if (event.media < 0 || static_cast<size_t>(event.media) >= snapshot.media.size())
					continue;
				// A muted event is skipped when it is treated as deleted; else it stays in the stack, covering what
				// lies behind it while playing nothing (front() leaves a silent gap where it is in front).
				if (event.muted && treatMutedLikeDeleted)
					continue;
				Placed placed;
				placed.event = &event;
				placed.muted = event.muted;
				placed.media = &snapshot.media[static_cast<size_t>(event.media)];
				placed.ratio = snapshot.sampleRate / placed.media->sampleRate;
				placed.start = event.start;
				placed.end = std::min(uncutEnd(placed), event.partEnd);
				placed.frame = scaled(event.offset, placed.ratio);
				if (event.place)
				{
					placed.start = event.place->start;
					placed.end = event.place->end;
					placed.frame = event.place->frame;
					join = false; // they are joined already
				}
				if (placed.end > placed.start)
					events.push_back(placed);
			}
			if (join)
				joinPieces(events);
			return events;
		}

		// Where two events play together: out fades out and in fades in. Fades that only apply where an event plays
		// behind the other one come with the transition; the others are the events' own.
		struct Transition
		{
			size_t out = 0; // indices of Placed
			size_t in = 0;
			time::Samples start = 0;
			time::Samples end = 0;
			std::optional<GainRamp> outBehind;
			std::optional<GainRamp> inBehind;
		};

		void addRamp(PlaylistEntry& entry, const std::optional<GainRamp>& ramp)
		{
			if (ramp)
				entry.ramps.push_back(*ramp);
		}

		// A section of an event, with its fades and its clip's.
		PlaylistEntry section(const Placed& placed, time::Samples start, time::Samples end)
		{
			PlaylistEntry entry;
			entry.start = start;
			entry.end = end;
			entry.media = placed.media->id;
			entry.frame = placed.frame + (start - placed.start);
			entry.gain = placed.event->gain;
			entry.channels = std::max(1, placed.media->channels);
			entry.event = placed.event->id;
			addRamp(entry, placed.fadeIn);
			addRamp(entry, placed.fadeOut);
			const time::Samples mediaStart = placed.start - placed.frame;
			entry.curve.reserve(placed.event->volumeCurve.size());
			for (const GainPoint& point : placed.event->volumeCurve)
				entry.curve.push_back({mediaStart + scaled(point.position, placed.ratio), point.gain, point.curve});
			// A warped clip's ends are where the event plays them (RenderAudioEvent::clipStart).
			const bool warped = !placed.media->warp.empty();
			const time::Samples clipStart =
				warped ? mediaStart + scaled(placed.event->clipStart, placed.ratio) : mediaStart;
			const time::Samples clipEnd = warped ? mediaStart + scaled(placed.event->clipEnd, placed.ratio)
												 : mediaStart + scaled(placed.media->length, placed.ratio);
			if (const time::Samples length = scaled(placed.event->clipFadeIn.length, placed.ratio);
				length > 0 && clipStart + length > placed.start)
				addRamp(entry, GainRamp{clipStart, clipStart + length, placed.event->clipFadeIn, false});
			if (const time::Samples length = scaled(placed.event->clipFadeOut.length, placed.ratio);
				length > 0 && clipEnd - length < placed.end)
				addRamp(entry, GainRamp{clipEnd - length, clipEnd, placed.event->clipFadeOut, true});
			return entry;
		}

		// The fade out of an auto crossfade with the given fade in: for equal gain its mirror image, for equal power
		// a quarter sine too.
		FadeShape crossfadeOut(CrossfadeMode mode, FadeShape in)
		{
			FadeShape mirror = FadeShape::EqualPower;
			if (mode == CrossfadeMode::EqualGain && mirrorShape(in, mirror))
				return mirror;
			return FadeShape::EqualPower;
		}

		std::map<ObjectId, size_t> indexById(const std::vector<Placed>& events)
		{
			std::map<ObjectId, size_t> index;
			for (size_t i = 0; i < events.size(); ++i)
				index[events[i].event->id] = i;
			return index;
		}

		// Crossfades of the events' own: where the two overlap, the one before fades out up to its end and the
		// other one fades in from its start.
		void crossfades(std::vector<Placed>& events, std::vector<Transition>& transitions)
		{
			const std::map<ObjectId, size_t> index = indexById(events);
			for (size_t i = 0; i < events.size(); ++i)
			{
				Placed& in = events[i];
				const Crossfade& crossfade = in.event->crossfade;
				const auto from = index.find(crossfade.from);
				if (crossfade.from == 0 || from == index.end())
					continue;
				Placed& out = events[from->second];
				// The snapshot only has crossfades that apply (crossfadeApplies): between unmuted events that overlap,
				// the second one starting inside the first and ending after it, so a muted event never crossfades and
				// nothing behind it plays through. An edit that ends this rests a crossfade.
				if (out.crossfadeOut || out.end <= in.start)
					continue;
				const time::Samples overlap = out.end - in.start;
				const auto length = [overlap](time::Samples frames, double ratio)
				{ return frames > 0 ? std::clamp<time::Samples>(scaled(frames, ratio), 1, overlap) : overlap; };
				const time::Samples inLength = length(crossfade.length, in.ratio);
				const time::Samples outLength = length(crossfade.outLength, out.ratio);
				// The splice points (Crossfade::splicePoint): where each fade's curve is halfway through its stretch.
				// Halfway is the middle, which plays straight, so only another point is a splice.
				const auto spliceAt = [](time::Samples at, time::Samples end,
										  double through) -> std::optional<time::Samples>
				{
					if (through == 0.5)
						return std::nullopt;
					return at + std::llround(through * static_cast<double>(end - at));
				};
				in.fadeIn = GainRamp{in.start, in.start + inLength, crossfadeCurve(crossfade, false), false,
					spliceAt(in.start, in.start + inLength, crossfade.splicePoint)};
				out.fadeOut = GainRamp{out.end - outLength, out.end, crossfadeCurve(crossfade, true), true,
					spliceAt(out.end - outLength, out.end, crossfade.outSplicePoint)};
				in.crossfadeIn = true;
				out.crossfadeOut = true;
				transitions.push_back({from->second, i, in.start, out.end, std::nullopt, std::nullopt});
			}
		}

		// An event's own fade in or out, shortened to the event, if it has one. Where its audio part cuts it, the fade
		// keeps the curve of the whole, uncut event and goes on from where the cut leaves it, as far as anything of it
		// plays.
		std::optional<GainRamp> ownFade(const Placed& placed, bool out)
		{
			const Fade& fade = out ? placed.event->fadeOut : placed.event->fadeIn;
			const time::Samples cutStart = scaled(placed.event->cutStart, placed.ratio);
			const time::Samples cutEnd = scaled(placed.event->cutEnd, placed.ratio);
			const time::Samples cut = out ? cutEnd : cutStart;
			const time::Samples whole = placed.end - placed.start + cutStart + cutEnd;
			const time::Samples n = std::min(whole, scaled(fade.length, placed.ratio));
			if (n <= cut)
				return std::nullopt;
			return out ? GainRamp{placed.end + cut - n, placed.end + cut, fade, true}
					   : GainRamp{placed.start - cut, placed.start - cut + n, fade, false};
		}

		// The mirror image of a fade's curve, which keeps the sum of the two gains at 1; an equal power fade's is
		// one too, which keeps the sum of their power at 1.
		Fade mirrored(const Fade& fade)
		{
			Fade mirror = shapedFade(crossfadeOut(CrossfadeMode::EqualGain, fade.shape));
			mirror.points = mirroredPoints(fade.points);
			mirror.interpolation = fade.interpolation;
			return mirror;
		}

		// Auto crossfades where the front passes from one event to another one that goes on behind it. Where an
		// event starts on top of one that goes on, the one behind plays on for the auto fade length, fading out;
		// where an event ends on top of one that goes on, the one behind fades in during its last stretch.
		//
		// Auto fades don't stack with an event's own fades. Where the event in front has a fade of its own at that
		// end, that fade is the crossfade's: the event behind fades with its mirror image over the same stretch, as
		// far as it reaches.
		void autoCrossfades(const PlaylistLayer& front, std::vector<Placed>& events, const AutoFades& settings,
			time::Samples length, std::vector<Transition>& transitions)
		{
			const std::map<ObjectId, size_t> index = indexById(events);
			const FadeShape inShape =
				settings.crossfadeMode == CrossfadeMode::EqualPower ? FadeShape::EqualPower : settings.crossfadeShape;
			const FadeShape outShape = crossfadeOut(settings.crossfadeMode, inShape);
			for (size_t k = 1; k < front.size(); ++k)
			{
				const PlaylistEntry& before = front[k - 1];
				const PlaylistEntry& after = front[k];
				if (before.end != after.start || before.event == after.event)
					continue;
				const size_t a = index.at(before.event);
				const size_t b = index.at(after.event);
				Placed& out = events[a];
				Placed& in = events[b];
				const time::Samples at = after.start;
				if (in.start == at && out.end > at && !in.crossfadeIn)
				{
					in.crossfadeIn = true;
					if (const std::optional<GainRamp> own = ownFade(in, false))
					{
						in.fadeIn = own;
						const time::Samples end = std::min(own->end, out.end);
						transitions.push_back(
							{a, b, at, end, GainRamp{at, end, mirrored(own->curve), true}, std::nullopt});
						continue;
					}
					const time::Samples n = std::min({length, out.end - at, in.end - at});
					in.fadeIn = GainRamp{at, at + n, shapedFade(inShape), false};
					transitions.push_back(
						{a, b, at, at + n, GainRamp{at, at + n, shapedFade(outShape), true}, std::nullopt});
				}
				else if (out.end == at && in.start < at && !out.crossfadeOut)
				{
					out.crossfadeOut = true;
					if (const std::optional<GainRamp> own = ownFade(out, true))
					{
						out.fadeOut = own;
						const time::Samples start = std::max(own->start, in.start);
						transitions.push_back(
							{a, b, start, at, std::nullopt, GainRamp{start, at, mirrored(own->curve), false}});
						continue;
					}
					const time::Samples n = std::min({length, at - in.start, at - out.start});
					out.fadeOut = GainRamp{at - n, at, shapedFade(outShape), true};
					transitions.push_back(
						{a, b, at - n, at, std::nullopt, GainRamp{at - n, at, shapedFade(inShape), false}});
				}
			}
		}

		// Fades of the events' own, or else auto fades: an auto fade only goes where an event has no fade of its own
		// at that end and its file has none there (RenderAudioEvent::fadedIn), never on top of one.
		void fades(std::vector<Placed>& events, const AutoFades& settings, time::Samples autoLength)
		{
			for (Placed& placed : events)
			{
				const time::Samples length = placed.end - placed.start;
				if (!placed.fadeIn)
				{
					placed.fadeIn = ownFade(placed, false);
					if (!placed.fadeIn && settings.fadeIn && !placed.event->fadedIn)
						placed.fadeIn = GainRamp{placed.start, placed.start + std::min(length, autoLength),
							shapedFade(settings.fadeInShape), false};
				}
				if (!placed.fadeOut)
				{
					placed.fadeOut = ownFade(placed, true);
					if (!placed.fadeOut && settings.fadeOut && !placed.event->fadedOut)
						placed.fadeOut = GainRamp{placed.end - std::min(length, autoLength), placed.end,
							shapedFade(settings.fadeOutShape), true};
				}
			}
		}

		// The front layer: each event covers what the events before it play where they overlap. Quadratic in the
		// number of a track's overlapping events, which stays small.
		PlaylistLayer front(const std::vector<Placed>& events)
		{
			PlaylistLayer layer;
			for (const Placed& placed : events)
			{
				const PlaylistEntry entry = section(placed, placed.start, placed.end);
				PlaylistLayer covered;
				for (const PlaylistEntry& other : layer)
				{
					if (other.end <= entry.start || other.start >= entry.end)
					{
						covered.push_back(other);
						continue;
					}
					if (other.start < entry.start)
					{
						PlaylistEntry before = other;
						before.end = entry.start;
						covered.push_back(before);
					}
					if (other.end > entry.end)
					{
						PlaylistEntry after = other;
						after.start = entry.end;
						after.frame = other.frame + (entry.end - other.start);
						covered.push_back(after);
					}
				}
				if (!placed.muted) // a muted event covers what lies behind it but plays nothing: a silent gap
					covered.push_back(entry);
				std::sort(covered.begin(), covered.end(),
					[](const PlaylistEntry& a, const PlaylistEntry& b) { return a.start < b.start; });
				layer = std::move(covered);
			}
			return layer;
		}

		// Whether transitions active from start to end join event e to event f, directly or through other events.
		// If so, ramps gets the fades behind the front that apply to e on the way: at each link of the shortest chain,
		// those of the transitions between its two events on the side away from f. So an event behind another one
		// fades out and in with it.
		bool joined(size_t e, size_t f, size_t count, const std::vector<Transition>& transitions, time::Samples start,
			time::Samples end, std::vector<const GainRamp*>& ramps)
		{
			std::vector<const Transition*> active;
			for (const Transition& transition : transitions)
				if (transition.start <= start && transition.end >= end)
					active.push_back(&transition);
			// Breadth first from f: each event reached knows the next one on its way to f.
			constexpr size_t none = std::numeric_limits<size_t>::max();
			std::vector<size_t> towards(count, none);
			towards[f] = f;
			std::vector<size_t> queue{f};
			for (size_t q = 0; q < queue.size() && towards[e] == none; ++q)
				for (const Transition* transition : active)
				{
					const size_t at = queue[q];
					const size_t other = transition->out == at ? transition->in : transition->out;
					if ((transition->out == at || transition->in == at) && towards[other] == none)
					{
						towards[other] = at;
						queue.push_back(other);
					}
				}
			if (towards[e] == none)
				return false;
			ramps.clear();
			for (size_t at = e; at != f; at = towards[at])
				for (const Transition* transition : active)
				{
					if (transition->out == at && transition->in == towards[at] && transition->outBehind)
						ramps.push_back(&*transition->outBehind);
					else if (transition->in == at && transition->out == towards[at] && transition->inBehind)
						ramps.push_back(&*transition->inBehind);
				}
			return true;
		}

		// What plays behind the front during transitions, sorted by start. An event plays behind the front only where
		// transitions active there join it to the event in front: where that is its partner in a transition, or is
		// joined to its partner by further transitions, as when a third event takes the front during a crossfade. It
		// plays with its own fades and those behind the front along the way (joined()). Once those have faded it out,
		// it stays silent until the event in front changes, unless one fades it in again from silence.
		std::vector<PlaylistEntry> hidden(
			const std::vector<Placed>& events, const std::vector<Transition>& transitions, const PlaylistLayer& front)
		{
			const std::map<ObjectId, size_t> index = indexById(events);
			std::vector<PlaylistEntry> result;
			for (size_t e = 0; e < events.size(); ++e)
			{
				const Placed& placed = events[e];
				if (std::none_of(transitions.begin(), transitions.end(),
						[e](const Transition& transition) { return transition.out == e || transition.in == e; }))
					continue;
				// Cut where a transition or a front entry starts or ends, so each piece has one set of active
				// transitions and one event in front.
				std::vector<time::Samples> cuts{placed.start, placed.end};
				const auto cut = [&](time::Samples at)
				{
					if (at > placed.start && at < placed.end)
						cuts.push_back(at);
				};
				for (const Transition& transition : transitions)
				{
					cut(transition.start);
					cut(transition.end);
				}
				for (const PlaylistEntry& entry : front)
				{
					cut(entry.start);
					cut(entry.end);
				}
				std::sort(cuts.begin(), cuts.end());
				cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());

				std::vector<const GainRamp*> ramps;
				std::vector<const GainRamp*> previous; // the ramps of the piece before, while it goes on
				bool goesOn = false;
				ObjectId silentUnder = 0; // the event in front when its fades behind the front faded it out
				for (size_t k = 0; k + 1 < cuts.size(); ++k)
				{
					const time::Samples start = cuts[k];
					const time::Samples end = cuts[k + 1];
					const PlaylistEntry* inFront = entryAt(front, start);
					if (inFront == nullptr || inFront->event == placed.event->id)
					{
						goesOn = false;
						silentUnder = 0;
						continue;
					}
					if (inFront->event != silentUnder)
						silentUnder = 0;
					if (!joined(e, index.at(inFront->event), events.size(), transitions, start, end, ramps) ||
						(silentUnder != 0 &&
							std::all_of(ramps.begin(), ramps.end(),
								[start](const GainRamp* ramp) { return ramp->gainAt(start) > 0.0; })))
					{
						goesOn = false;
						continue;
					}
					silentUnder = 0;
					if (goesOn && ramps == previous)
					{
						result.back().end = end;
					}
					else
					{
						PlaylistEntry piece = section(placed, start, end);
						for (const GainRamp* ramp : ramps)
							piece.ramps.push_back(*ramp);
						result.push_back(std::move(piece));
						previous = ramps;
					}
					goesOn = true;
					if (std::any_of(ramps.begin(), ramps.end(),
							[end](const GainRamp* ramp) { return ramp->out && ramp->end <= end; }))
						silentUnder = inFront->event;
				}
			}
			std::stable_sort(result.begin(), result.end(),
				[](const PlaylistEntry& a, const PlaylistEntry& b) { return a.start < b.start; });
			return result;
		}

		// A voice's state (Playback::Voice): waiting after its nth cue, read in a block (blocks count from 1), or
		// being repositioned by a cue.
		constexpr uint64_t g_cueing = ~uint64_t{0};

		constexpr uint64_t waitingAfter(uint64_t cues)
		{
			return (cues << 1U) | 1U;
		}

		constexpr uint64_t readIn(uint64_t block)
		{
			return block << 1U;
		}

		constexpr bool isWaiting(uint64_t state)
		{
			return (state & 1U) != 0 && state != g_cueing;
		}

		constexpr uint64_t blockOf(uint64_t state)
		{
			return state >> 1U;
		}
	}

	double GainRamp::gainAt(time::Samples position) const noexcept
	{
		if (!out)
		{
			if (position < start)
				return 0.0;
			if (position >= end)
				return 1.0;
		}
		else
		{
			if (position >= end)
				return 0.0;
			if (position < start)
				return 1.0;
		}
		const auto length = static_cast<double>(end - start);
		// Where the curve is at position, from its start (0) to its end (1): straight through the span, or with its
		// halves stretched to the ends from the splice point.
		double x = 0.0;
		if (!splice || *splice <= start || *splice >= end || *splice - start == end - *splice)
		{
			x = out ? static_cast<double>(end - position) / length : static_cast<double>(position - start) / length;
		}
		else if (!out)
		{
			x = position < *splice
				? 0.5 * static_cast<double>(position - start) / static_cast<double>(*splice - start)
				: 0.5 + (0.5 * static_cast<double>(position - *splice) / static_cast<double>(end - *splice));
		}
		else
		{
			x = position < *splice
				? 0.5 + (0.5 * static_cast<double>(*splice - position) / static_cast<double>(*splice - start))
				: 0.5 * static_cast<double>(end - position) / static_cast<double>(end - *splice);
		}
		return fadeGain(curve, x);
	}

	float PlaylistEntry::gainAt(time::Samples position) const noexcept
	{
		double result = gain * curveGain(curve, static_cast<double>(position));
		for (const GainRamp& ramp : ramps)
			result *= ramp.gainAt(position);
		return static_cast<float>(result);
	}

	bool PlaylistEntry::fades(time::Samples position, time::Samples frames) const noexcept
	{
		return curveChanges(curve, position, frames) ||
			std::any_of(ramps.begin(), ramps.end(),
				[&](const GainRamp& ramp) { return ramp.start < position + frames && ramp.end > position; });
	}

	std::map<ObjectId, RenderPlace> eventPlaces(
		const RenderSnapshot& snapshot, const RenderChannel& channel, bool treatMutedLikeDeleted)
	{
		std::map<ObjectId, RenderPlace> places;
		for (const Placed& placed : placedEvents(snapshot, channel, treatMutedLikeDeleted))
			places[placed.event->id] = {placed.start, placed.end, placed.frame};
		return places;
	}

	Playlist makePlaylist(const RenderSnapshot& snapshot, const RenderChannel& channel, bool treatMutedLikeDeleted)
	{
		std::vector<Placed> events = placedEvents(snapshot, channel, treatMutedLikeDeleted);
		// Not std::sort: GCC 15 falsely reports its swap of two events without fades as reading uninitialized memory.
		std::stable_sort(events.begin(), events.end(),
			[](const Placed& a, const Placed& b)
			{
				return std::tie(a.event->front, a.event->rank, a.event->id) <
					std::tie(b.event->front, b.event->rank, b.event->id);
			});

		// Crossfades first: they replace the fades at the ends they join. Auto crossfades go where the front layer
		// passes from one event to another, which the fades don't change.
		const AutoFades& settings = channel.autoFades;
		const time::Samples autoLength = std::max<time::Samples>(
			1, static_cast<time::Samples>(std::llround(settings.length * snapshot.sampleRate / 1000.0)));
		std::vector<Transition> transitions;
		crossfades(events, transitions);
		if (settings.crossfades)
			autoCrossfades(front(events), events, settings, autoLength, transitions);
		fades(events, settings, autoLength);

		Playlist playlist;
		playlist.layers.push_back(front(events));

		// Where a transition's events play together, the one that isn't in front plays in a layer behind, as long as
		// transitions join it to the event in front: also where a third event has taken the front.
		const std::vector<PlaylistEntry> behind = hidden(events, transitions, playlist.layers.front());
		for (const PlaylistEntry& entry : behind)
		{
			auto layer = std::find_if(playlist.layers.begin() + 1, playlist.layers.end(),
				[&entry](const PlaylistLayer& l) { return l.back().end <= entry.start; });
			if (layer == playlist.layers.end())
				layer = playlist.layers.insert(playlist.layers.end(), PlaylistLayer());
			layer->push_back(entry);
		}
		return playlist;
	}

	Playlist onlyEvents(const Playlist& playlist, const std::set<ObjectId>& events)
	{
		Playlist result;
		for (const PlaylistLayer& layer : playlist.layers)
		{
			PlaylistLayer kept;
			for (const PlaylistEntry& entry : layer)
				if (events.count(entry.event) != 0)
					kept.push_back(entry);
			if (!kept.empty())
				result.layers.push_back(std::move(kept));
		}
		return result;
	}

	Playback::Playback(size_t voicesPerTrack, const DiskStreamSettings& streams)
		: m_voicesPerTrack(voicesPerTrack), m_streamSettings(streams), m_tables(std::make_unique<const VoiceTable>())
	{
	}

	Playback::~Playback()
	{
		if (m_abandonReads && m_streamer)
			std::thread([streamer = std::move(m_streamer)]() mutable { streamer.reset(); }).detach();
	}

	void Playback::setOpenFile(OpenFile open)
	{
		const std::scoped_lock lock(m_mutex);
		m_openFile = std::move(open);
	}

	void Playback::setTracks(std::vector<Track> tracks, std::map<ObjectId, std::string> mediaPaths, double sampleRate,
		std::map<ObjectId, Warp> warps)
	{
		const std::scoped_lock lock(m_mutex);
		// Streams convert to one sample rate, so a new rate opens new ones. So does media whose file changed, as a
		// frozen channel's freeze file does when undo brings back an earlier freeze, or whose warp changed, as a
		// tempo change changes that of musical mode.
		const auto warpOf = [](const std::map<ObjectId, Warp>& all, ObjectId media)
		{
			const auto found = all.find(media);
			return found != all.end() ? &found->second : nullptr;
		};
		const auto kept = std::stable_partition(m_voices.begin(), m_voices.end(),
			[this, &mediaPaths, &warps, &warpOf, sampleRate](const std::shared_ptr<Voice>& voice)
			{
				const auto before = m_mediaPaths.find(voice->media);
				const auto after = mediaPaths.find(voice->media);
				const Warp* warpBefore = warpOf(m_warps, voice->media);
				const Warp* warpAfter = warpOf(warps, voice->media);
				return sampleRate == m_sampleRate && before != m_mediaPaths.end() && after != mediaPaths.end() &&
					before->second == after->second && (warpBefore == nullptr) == (warpAfter == nullptr) &&
					(warpBefore == nullptr || *warpBefore == *warpAfter);
			});
		if (kept != m_voices.end())
		{
			for (auto voice = kept; voice != m_voices.end(); ++voice)
				retire(*voice);
			m_voices.erase(kept, m_voices.end());
			auto table = std::make_unique<VoiceTable>();
			table->voices = m_voices;
			m_tables.publish(std::move(table));
		}
		m_tracks = std::move(tracks);
		m_mediaPaths = std::move(mediaPaths);
		m_warps = std::move(warps);
		m_unreadable.clear();
		m_sampleRate = sampleRate;
	}

	namespace
	{
		// A path through arranger turns or cycle jumps ends after this many, however short they are.
		constexpr int g_maxTurns = 1000;

		// The next jump on the playback path: playback that reaches at goes on at to (or stops there), in arranger
		// state next; at is -1 if playback goes on.
		struct PathJump
		{
			time::Samples at = -1;
			time::Samples to = 0;
			bool stops = false;
			ArrangerState next;
		};

		PathJump nextJump(const Playback::Cue& cue, const ArrangerState& state, time::Samples position)
		{
			if (cue.arranger != nullptr && cue.arranger->plays())
			{
				const ArrangerTurn turn = arrangerNext(*cue.arranger, state, position);
				return {turn.at, turn.to, turn.stops, turn.next};
			}
			const TransportSettings& settings = cue.settings;
			if (settings.cycle && settings.left != settings.right && position < settings.right)
				return {settings.right, settings.left, false, state};
			return {};
		}

		ArrangerState startState(const Playback::Cue& cue)
		{
			return cue.arranger != nullptr && cue.arrangerState.entering
				? arrangerEnter(*cue.arranger, cue.arrangerState, cue.enter >= 0 ? cue.enter : cue.position)
				: cue.arrangerState;
		}
	}

	std::vector<Playback::Point> Playback::points(const Playlist& playlist, const Cue& cue) const
	{
		std::vector<Point> result;
		time::Samples position = cue.position;
		time::Samples remaining = cue.window;
		ArrangerState state = startState(cue);
		bool jumped = false;
		bool lapped = false; // past a jump back, where entries behind the cursor play again
		for (int turns = 0; remaining > 0 && result.size() < m_voicesPerTrack && turns < g_maxTurns; ++turns)
		{
			const PathJump jump = nextJump(cue, state, position);
			const bool bounded = jump.at >= 0;
			const time::Samples end = bounded ? std::min(jump.at, position + remaining) : position + remaining;
			// After a jump playback enters wherever it lands. Otherwise reaching an entry's start plays it from a new
			// voice, unless an entry ends there whose clip it continues: then that voice reads on, for one entry. The
			// entries at the cursor are cue()'s.
			std::vector<const PlaylistEntry*> starting;
			for (const PlaylistLayer& layer : playlist.layers)
			{
				auto entry = std::upper_bound(layer.begin(), layer.end(), position,
					[](time::Samples at, const PlaylistEntry& e) { return at < e.end; });
				for (; entry != layer.end() && entry->start < end; ++entry)
				{
					const time::Samples from = std::max(position, entry->start);
					if (jumped && from == position)
						result.push_back({entry->media, entry->frame + (from - entry->start)});
					else if (from == entry->start && (lapped || from > cue.position))
						starting.push_back(&*entry);
				}
			}
			std::stable_sort(starting.begin(), starting.end(),
				[](const PlaylistEntry* a, const PlaylistEntry* b) { return a->start < b->start; });
			std::vector<const PlaylistEntry*> readOn;
			for (const PlaylistEntry* entry : starting)
			{
				if (const PlaylistEntry* before = continued(playlist, *entry, readOn))
					readOn.push_back(before);
				else
					result.push_back({entry->media, entry->frame});
			}
			remaining -= end - position;
			const bool reached = bounded && end == jump.at;
			jumped = reached && jump.to != end; // a turn that goes on where it is doesn't jump
			lapped = lapped || jumped;
			position = reached ? jump.to : end;
			if (reached)
				state = jump.next;
			if (reached && jump.stops)
				break;
		}
		if (result.size() > m_voicesPerTrack)
			result.resize(m_voicesPerTrack);
		return result;
	}

	time::Samples Playback::ahead(const Cue& cue, time::Samples frames)
	{
		time::Samples position = cue.position;
		ArrangerState state = startState(cue);
		for (int turns = 0; turns < g_maxTurns; ++turns)
		{
			const PathJump jump = nextJump(cue, state, position);
			if (jump.at < 0 || jump.at - position > frames)
				return position + frames;
			frames -= jump.at - position;
			if (jump.stops)
				return jump.to;
			position = jump.to;
			state = jump.next;
		}
		return position;
	}

	bool Playback::claim(Voice& voice, uint64_t seen)
	{
		return voice.state.compare_exchange_strong(seen, g_cueing, std::memory_order_acq_rel);
	}

	void Playback::place(Voice& voice, time::Samples frame)
	{
		voice.stream->seek(frame);
		waitAt(voice, frame);
	}

	void Playback::waitAt(Voice& voice, time::Samples frame)
	{
		voice.cueFrame.store(frame, std::memory_order_relaxed);
		voice.state.store(waitingAfter(++voice.cues), std::memory_order_release);
	}

	std::shared_ptr<Playback::Voice> Playback::open(const Track& track, ObjectId media, time::Samples frame)
	{
		const auto path = m_mediaPaths.find(media);
		if (!track.source && path == m_mediaPaths.end())
			return nullptr;
		if (m_unreadable.count(media) != 0)
		{
			m_unopened.insert(media);
			return nullptr;
		}
		std::unique_ptr<AudioFileReader> reader;
		try
		{
			reader = track.source ? track.source() : m_openFile(path->second);
			if (const auto warp = m_warps.find(media); warp != m_warps.end())
				reader = std::make_unique<dsp::WarpReader>(std::move(reader), warp->second.map, warp->second.algorithm,
					warp->second.pitch, g_warpTail, warp->second.formants, warp->second.gains);
		}
		catch (const AudioFileError&)
		{
			m_unreadable.insert(media); // plays as silence
			m_unopened.insert(media);
			return nullptr;
		}
		catch (const std::invalid_argument&) // a file the stretcher can't take
		{
			m_unreadable.insert(media);
			m_unopened.insert(media);
			return nullptr;
		}
		if (!m_streamer)
			m_streamer = std::make_unique<DiskStreamer>();
		auto voice = std::make_shared<Voice>();
		voice->channel = track.channel;
		voice->media = media;
		voice->stream = m_streamer->open(std::move(reader), m_sampleRate, m_streamSettings, frame);
		waitAt(*voice, frame);
		return voice;
	}

	void Playback::retire(const std::shared_ptr<Voice>& voice)
	{
		m_retiredDropouts += voice->stream->dropouts();
		if (voice->stream->takeLost())
			m_lostFiles.insert(fileOf(voice->media));
		m_streamer->close(voice->stream); // the audio thread may still read it until the next table
	}

	void Playback::setReadAhead(std::map<ObjectId, ReadAhead> channels)
	{
		const std::scoped_lock lock(m_mutex);
		m_readAhead = std::move(channels);
	}

	void Playback::cue(const Cue& everyTrack)
	{
		const std::scoped_lock lock(m_mutex);
		const uint64_t now = m_block.load(std::memory_order_acquire);
		bool changed = false;

		// Voices of tracks that are gone.
		const auto kept = std::stable_partition(m_voices.begin(), m_voices.end(),
			[this](const std::shared_ptr<Voice>& voice)
			{
				return std::any_of(m_tracks.begin(), m_tracks.end(),
					[&voice](const Track& track) { return track.channel == voice->channel; });
			});
		for (auto voice = kept; voice != m_voices.end(); ++voice)
			retire(*voice);
		if (kept != m_voices.end())
		{
			m_voices.erase(kept, m_voices.end());
			changed = true;
		}

		// Where the tracks that read ahead have got to, read before the voices. A chain can finish the block it is
		// processing between the two: the old position with the voice it has read on from, or the voice it just
		// finished with, still belong together, and the voice the chain read on past the old position stays kept.
		std::map<ObjectId, time::Samples> reads;
		for (const Track& track : m_tracks)
			if (const auto source = m_readAhead.find(track.channel); source != m_readAhead.end())
				reads[track.channel] = source->second.position();

		// What every voice was doing, read once. The audio thread goes on meanwhile and may start reading a voice
		// that looks free here: repositioning a voice claims it from exactly the state read here, which fails then.
		struct State
		{
			uint64_t seen = 0;
			bool started = false;       // read since its last cue
			time::Samples next = 0;     // where it reads on, once started
			time::Samples cueFrame = 0; // where it waits, until then
			uint64_t lastBlock = 0;     // the block it was last read in, once started
		};
		const auto waitingAt = [](uint64_t seen, time::Samples frame) { return State{seen, false, frame, frame, 0}; };
		std::vector<State> states;
		states.reserve(m_voices.size());
		for (const auto& voice : m_voices)
		{
			State state;
			state.seen = voice->state.load(std::memory_order_acquire);
			state.started = !isWaiting(state.seen);
			state.lastBlock = state.started ? blockOf(state.seen) : 0;
			state.next = voice->next.load(std::memory_order_relaxed);
			state.cueFrame = voice->cueFrame.load(std::memory_order_relaxed);
			states.push_back(state);
		}
		voicesRead();

		for (const Track& track : m_tracks)
		{
			std::vector<size_t> mine; // indices into m_voices
			for (size_t i = 0; i < m_voices.size(); ++i)
				if (m_voices[i]->channel == track.channel)
					mine.push_back(i);
			// A voice the audio thread is reading from stays where it is: while playing, and for an exact cue while
			// playback plays on elsewhere until it goes there (playsOn).
			const Playlist& playlist = *track.playlist;
			const bool playsOn = !everyTrack.playing && everyTrack.playsOn >= 0;
			std::vector<bool> reading(m_voices.size(), false);
			for (const size_t i : mine)
				reading[i] = (everyTrack.playing || playsOn) && states[i].started && states[i].lastBlock + 2 > now;

			// A track that reads ahead of the audio thread (#1866) is cued from where it has got to: what it has read
			// past needs no voice any more. It goes no further than the voices are there, so the entry it stops at gets
			// one exactly there, and the voice it reads on from stays, however long it has waited for the audio thread.
			Cue cue = everyTrack;
			time::Samples readsAt = everyTrack.playing ? everyTrack.position : everyTrack.playsOn;
			if (const auto source = m_readAhead.find(track.channel); source != m_readAhead.end() &&
				(everyTrack.playing || playsOn) && (cue.arranger == nullptr || !cue.arranger->plays()))
			{
				const time::Samples got = reads.at(track.channel);
				// Its voices read on from there, or from a block further while it is still processing that block: one
				// for each entry, the one read last. Those of earlier entries that play the same part of the clip may
				// have ended at the same frame.
				const time::Samples read = got + source->second.block;
				std::vector<bool> given(m_voices.size(), false);
				for (size_t l = 0; got >= 0 && l < playlist.layers.size(); ++l)
				{
					const PlaylistLayer& layer = playlist.layers[l];
					auto entry = std::upper_bound(layer.begin(), layer.end(), got,
						[](time::Samples at, const PlaylistEntry& e) { return at < e.end; });
					for (; entry != layer.end() && entry->start <= read; ++entry)
					{
						const auto readsOn = [&](size_t i)
						{
							const time::Samples at = entry->start + (states[i].next - entry->frame);
							return states[i].started && !given[i] && m_voices[i]->media == entry->media &&
								((at == got && entry->start <= got) || (at == read && read < entry->end));
						};
						size_t last = m_voices.size();
						for (const size_t i : mine)
							if (readsOn(i) && (last == m_voices.size() || states[i].lastBlock > states[last].lastBlock))
								last = i;
						if (last == m_voices.size())
							continue;
						given[last] = true;
						reading[last] = true;
					}
				}
				if (got > readsAt && got - readsAt <= source->second.most)
				{
					Cue from = everyTrack;
					from.position = readsAt;
					readsAt = ahead(from, got - readsAt); // along the path: past a jump it has got to
					if (cue.playing)
					{
						cue.position = readsAt;
						cue.starting = true;
					}
				}
			}
			std::vector<bool> taken = reading;
			std::vector<bool> claimed(m_voices.size(), false);      // has one of the entries at the cursor
			std::vector<bool> pointMatched(m_voices.size(), false); // has a point

			std::vector<Point> unmet;
			const auto slack = static_cast<time::Samples>(m_sampleRate / 10.0);
			// Keeps the voice waiting at the point, unread since its cue, if there is one. A voice the cursor
			// kept already for being near it, as the loop points of a short cycle are, still serves its point.
			const auto keepWaiting = [&](const Point& point)
			{
				const auto waiting = std::find_if(mine.begin(), mine.end(),
					[&](size_t i)
					{
						return !pointMatched[i] && !claimed[i] && m_voices[i]->media == point.media &&
							!states[i].started && states[i].cueFrame == point.frame;
					});
				if (waiting == mine.end())
					return false;
				pointMatched[*waiting] = true;
				taken[*waiting] = true;
				return true;
			};

			// So do the voices waiting where that playback enters entries in the next half second, which the command
			// thread waits for the exact cue's voices in, and those waiting at playsOn itself, which nothing may read
			// yet, as where a locate still waits for the audio thread: the exact cue gets others.
			if (playsOn)
			{
				const auto keepAt = [&](time::Samples position)
				{
					for (const PlaylistLayer& layer : playlist.layers)
					{
						if (const PlaylistEntry* at = entryAt(layer, position))
							keepWaiting({at->media, at->frame + (position - at->start)});
					}
				};
				keepAt(cue.playsOn);
				if (readsAt != cue.playsOn)
					keepAt(readsAt);
				Cue onward = cue;
				onward.position = readsAt;
				onward.playing = true;
				onward.window = std::max(cue.window, 5 * slack);
				onward.enter = -1;
				for (const Point& point : points(playlist, onward))
					keepWaiting(point);
			}

			// The entries at the cursor, one per layer, each with a voice of its own: while playing, a voice reading
			// near it or waiting just ahead of it has it (at a start, one waiting exactly there). Otherwise it needs
			// one: while stopped or starting exactly there, while playing a little ahead, so the voice is ready by
			// the time playback gets there.
			for (const PlaylistLayer& layer : playlist.layers)
			{
				const PlaylistEntry* at = entryAt(layer, cue.position);
				if (at == nullptr)
					continue;
				const time::Samples frame = at->frame + (cue.position - at->start);
				if (cue.playing)
				{
					const auto near = std::find_if(mine.begin(), mine.end(),
						[&](size_t i)
						{
							if (claimed[i] || m_voices[i]->media != at->media)
								return false;
							if (cue.starting && !reading[i])
								return (states[i].started ? states[i].next : states[i].cueFrame) == frame;
							// One read before and left, as a short cycle leaves one at each jump, waits nowhere.
							if (states[i].started && !reading[i])
								return false;
							const time::Samples next = reading[i] ? states[i].next : states[i].cueFrame;
							return std::abs(next - frame) <= 2 * slack;
						});
					if (near != mine.end())
					{
						claimed[*near] = true;
						taken[*near] = true;
						for (const size_t i : mine)
							if (!taken[i] && !states[i].started && m_voices[i]->media == at->media &&
								std::abs(states[i].cueFrame - frame) <= 2 * slack)
								taken[i] = true; // keep the voice waiting there
						continue;
					}
					if (cue.starting)
					{
						unmet.push_back({at->media, frame});
						continue;
					}
					Cue later = cue;
					later.position = ahead(cue, slack);
					if (const PlaylistEntry* next = entryAt(layer, later.position))
						unmet.push_back({next->media, next->frame + (later.position - next->start)});
					continue;
				}
				// Not one that playback reads or waits for while it plays on elsewhere (playsOn): it would take it on.
				const auto waiting = std::find_if(mine.begin(), mine.end(),
					[&](size_t i)
					{
						return !taken[i] && m_voices[i]->media == at->media &&
							(states[i].started ? states[i].next : states[i].cueFrame) == frame;
					});
				if (waiting != mine.end())
				{
					claimed[*waiting] = true;
					taken[*waiting] = true;
				}
				else
				{
					unmet.push_back({at->media, frame});
				}
			}

			// Points a voice already waits at keep it.
			for (const Point& point : points(playlist, cue))
				if (!keepWaiting(point))
					unmet.push_back(point);

			// A free voice that the audio thread hasn't started reading since its state was read: claimed for the
			// cue, or the end of mine.
			const auto claimFree = [&](bool sameMedia, ObjectId media)
			{
				for (;;)
				{
					const auto free = std::find_if(mine.begin(), mine.end(),
						[&](size_t i) { return !taken[i] && (!sameMedia || m_voices[i]->media == media); });
					if (free == mine.end())
						return free;
					taken[*free] = true;
					if (claim(*m_voices[*free], states[*free].seen))
						return free;
				}
			};

			// The others get a free voice: one of the same clip if there is one, else a new stream.
			for (const Point& point : unmet)
			{
				auto free = claimFree(true, point.media);
				if (free != mine.end())
				{
					Voice& voice = *m_voices[*free];
					place(voice, point.frame);
					states[*free] = waitingAt(voice.state.load(std::memory_order_relaxed), point.frame);
					continue;
				}
				free = claimFree(false, point.media);
				if (free == mine.end() && mine.size() >= m_voicesPerTrack)
					continue; // every voice is busy; the point gets one in a later cue
				std::shared_ptr<Voice> voice = open(track, point.media, point.frame);
				if (!voice)
				{
					if (free != mine.end())
						m_voices[*free]->state.store(states[*free].seen, std::memory_order_release); // unclaimed
					continue;
				}
				const State state = waitingAt(voice->state.load(std::memory_order_relaxed), point.frame);
				if (free != mine.end())
				{
					retire(m_voices[*free]); // stays claimed: the audio thread leaves it alone until the next table
					m_voices[*free] = std::move(voice);
					states[*free] = state;
				}
				else
				{
					mine.push_back(m_voices.size());
					m_voices.push_back(std::move(voice));
					states.push_back(state);
					taken.push_back(true);
				}
				changed = true;
			}
		}

		if (changed)
		{
			std::stable_sort(m_voices.begin(), m_voices.end(),
				[](const std::shared_ptr<Voice>& a, const std::shared_ptr<Voice>& b)
				{ return a->channel < b->channel; });
			auto table = std::make_unique<VoiceTable>();
			table->voices = m_voices;
			m_tables.publish(std::move(table));
		}
	}

	bool Playback::waitUntilBuffered(std::chrono::milliseconds timeout)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		for (;;)
		{
			bool buffered = true;
			{
				const std::scoped_lock lock(m_mutex);
				for (const auto& voice : m_voices)
					buffered = buffered && (voice->stream->full() || voice->stream->failed());
			}
			if (buffered)
				return true;
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::microseconds(200));
		}
	}

	std::set<std::string> Playback::unbuffered() const
	{
		const std::scoped_lock lock(m_mutex);
		std::set<std::string> files;
		for (const auto& voice : m_voices)
		{
			if (voice->stream->full() || voice->stream->failed())
				continue;
			files.insert(fileOf(voice->media));
		}
		return files;
	}

	std::string Playback::fileOf(ObjectId media) const
	{
		const auto path = m_mediaPaths.find(media);
		return path != m_mediaPaths.end() ? path->second : "the audio CD"; // the only other source
	}

	std::set<std::string> Playback::takeSilenced()
	{
		const std::scoped_lock lock(m_mutex);
		std::set<std::string> files = std::exchange(m_lostFiles, {});
		// A cue wants voices while the transport stands still, too, when nothing is missed.
		const uint64_t missed = m_missedFrames.load(std::memory_order_relaxed);
		if (std::exchange(m_missedBefore, missed) != missed)
			for (const ObjectId media : m_unopened)
				files.insert(fileOf(media));
		m_unopened.clear();
		for (const auto& voice : m_voices)
			if (voice->stream->takeLost())
				files.insert(fileOf(voice->media));
		return files;
	}

	std::set<std::string> Playback::files() const
	{
		const std::scoped_lock lock(m_mutex);
		std::set<std::string> files;
		for (const Track& track : m_tracks)
			for (const PlaylistLayer& layer : track.playlist->layers)
				for (const PlaylistEntry& entry : layer)
					if (const auto path = m_mediaPaths.find(entry.media); path != m_mediaPaths.end())
						files.insert(path->second);
		return files;
	}

	double Playback::diskLoad() const
	{
		const std::scoped_lock lock(m_mutex);
		double load = 0.0;
		for (const auto& voice : m_voices)
			if (voice->stream)
				load = std::max(load, voice->stream->load());
		return load;
	}

	size_t Playback::voices() const
	{
		const std::scoped_lock lock(m_mutex);
		return m_voices.size();
	}

	uint64_t Playback::dropouts() const
	{
		const std::scoped_lock lock(m_mutex);
		uint64_t total = m_retiredDropouts + m_missedFrames.load(std::memory_order_relaxed);
		for (const auto& voice : m_voices)
			total += voice->stream->dropouts();
		return total;
	}

	void Playback::beginBlock(bool renew) noexcept
	{
		m_block.fetch_add(1, std::memory_order_acq_rel);
		if (renew)
			m_table = &m_tables.acquire();
	}

	void Playback::endBlock(bool keep) noexcept
	{
		if (keep)
			return;
		m_tables.release();
		m_table = nullptr;
	}

	Playback::Voice* Playback::take(
		ObjectId channel, ObjectId media, time::Samples frame, time::Samples frames, time::Samples& lead) noexcept
	{
		if (m_table == nullptr)
			return nullptr;
		// Voices of the same clip can be close together, as where a clip crossfades with itself: one exactly at the
		// frame is the right one.
		Voice* soonest = nullptr;
		uint64_t soonestState = 0;
		time::Samples soonestNext = 0;
		const auto& voices = m_table->voices;
		auto voice = std::lower_bound(voices.begin(), voices.end(), channel,
			[](const std::shared_ptr<Voice>& v, ObjectId id) { return v->channel < id; });
		for (; voice != voices.end() && (*voice)->channel == channel; ++voice)
		{
			Voice& v = **voice;
			if (v.media != media)
				continue;
			const uint64_t state = v.state.load(std::memory_order_acquire);
			if (state == g_cueing)
				continue;
			time::Samples next = 0;
			if (isWaiting(state))
			{
				// Until its first read after a cue, a voice is only there once its stream has the frames.
				if (!v.stream->ready())
					continue;
				next = v.cueFrame.load(std::memory_order_relaxed);
			}
			else
			{
				next = v.next.load(std::memory_order_relaxed);
			}
			if (next < frame || next >= frame + frames)
				continue;
			if (next == frame)
			{
				if (!startReading(v, state, next))
					continue; // a cue has just claimed it
				lead = 0;
				return &v;
			}
			if (soonest == nullptr || next - frame < soonestNext - frame)
			{
				soonest = &v;
				soonestState = state;
				soonestNext = next;
			}
		}
		if (soonest == nullptr || !startReading(*soonest, soonestState, soonestNext))
			return nullptr;
		lead = soonestNext - frame;
		return soonest;
	}

	bool Playback::canRead(
		ObjectId channel, ObjectId media, time::Samples first, time::Samples last, size_t others) const noexcept
	{
		if (m_table == nullptr)
			return false;
		const auto& voices = m_table->voices;
		auto voice = std::lower_bound(voices.begin(), voices.end(), channel,
			[](const std::shared_ptr<Voice>& v, ObjectId id) { return v->channel < id; });
		size_t found = 0;
		for (; voice != voices.end() && (*voice)->channel == channel && found <= others; ++voice)
		{
			const Voice& v = **voice;
			if (v.media != media)
				continue;
			const uint64_t state = v.state.load(std::memory_order_acquire);
			if (state == g_cueing || (isWaiting(state) && !v.stream->ready()))
				continue;
			const time::Samples next = (isWaiting(state) ? v.cueFrame : v.next).load(std::memory_order_relaxed);
			// Reading ahead must not outrun the disk: half the buffer stays for the audio thread's own pace.
			if (next >= first && next <= last && v.stream->load() <= 0.5)
				++found;
		}
		return found > others;
	}

	bool Playback::startReading(Voice& voice, uint64_t seen, time::Samples next) const noexcept
	{
		// Read from it, unless a cue has just claimed it.
		voice.next.store(next, std::memory_order_relaxed);
		return voice.state.compare_exchange_strong(seen, readIn(block()), std::memory_order_acq_rel);
	}

	void Playback::missed(time::Samples frames) noexcept
	{
		m_missedFrames.fetch_add(static_cast<uint64_t>(frames), std::memory_order_relaxed);
	}

	TrackPlayer::TrackPlayer(std::shared_ptr<const Playlist> playlist, ObjectId channel, Playback& playback)
		: m_playlist(std::move(playlist)), m_channel(channel), m_playback(playback)
	{
	}

	void TrackPlayer::prepare(double /*sampleRate*/, uint32_t maxFrames)
	{
		int channels = 1;
		for (const PlaylistLayer& layer : m_playlist->layers)
			for (const PlaylistEntry& entry : layer)
				channels = std::max(channels, entry.channels);
		const size_t layers = m_playlist->layers.size();
		m_bufferFrames = maxFrames;
		m_clipChannels = static_cast<size_t>(channels);
		m_buffer.assign(static_cast<size_t>(maxFrames) * m_clipChannels, 0.0f);
		m_gains.assign(maxFrames, 0.0f);
		m_next.assign(layers, 0);
		m_layerAudio.assign(layers * static_cast<size_t>(maxFrames) * m_clipChannels, 0.0f);
		m_layerChannels.assign(layers * static_cast<size_t>(maxFrames), 0);
		m_layerUsed.assign(layers, 0);
	}

	void TrackPlayer::process(const graph::ProcessContext& context) noexcept
	{
		const graph::TransportBlock& transport = context.transport;
		if (!transport.playing)
			return;
		const std::vector<PlaylistLayer>& layers = m_playlist->layers;
		const size_t layerCount = std::min(layers.size(), m_next.size());
		const size_t blockFrames = std::min<size_t>(context.frames, m_bufferFrames);
		std::fill(m_layerUsed.begin(), m_layerUsed.end(), 0);
		for (size_t s = 0; s < transport.segmentCount; ++s)
		{
			const graph::TransportSegment& segment = transport.segments[s];
			const time::Samples begin = segment.position;
			const time::Samples end = begin + segment.frames;
			for (size_t l = 0; l < layerCount; ++l)
				m_next[l] =
					static_cast<size_t>(std::upper_bound(layers[l].begin(), layers[l].end(), begin,
											[](time::Samples at, const PlaylistEntry& e) { return at < e.end; }) -
						layers[l].begin());
			// The entries of every layer in the order they begin, so that where one entry goes on reading from the
			// voice of another, in another layer, the other one has read up to there.
			for (;;)
			{
				const PlaylistEntry* entry = nullptr;
				size_t next = 0;
				for (size_t l = 0; l < layerCount; ++l)
				{
					if (m_next[l] >= layers[l].size() || layers[l][m_next[l]].start >= end)
						continue;
					if (entry == nullptr || std::max(begin, layers[l][m_next[l]].start) < std::max(begin, entry->start))
					{
						entry = &layers[l][m_next[l]];
						next = l;
					}
				}
				if (entry == nullptr)
					break;
				++m_next[next];
				const time::Samples start = std::max(begin, entry->start);
				const time::Samples stop = std::min(end, entry->end);
				if (m_layerUsed[next] == 0)
				{
					// The layer's first entry in this block: nothing of it plays in the block yet.
					m_layerUsed[next] = 1;
					std::fill_n(m_layerChannels.begin() + static_cast<std::ptrdiff_t>(next * m_bufferFrames),
						blockFrames, uint8_t{0});
				}
				play(*entry, next, start, stop - start, segment.offset + static_cast<uint32_t>(start - begin));
			}
		}

		// The layers add up in a fixed order, the front first, so a sum of floats is the same wherever a block starts.
		// One to one, a mono clip on every channel, extra clip channels unused.
		for (size_t l = 0; l < layerCount; ++l)
		{
			if (m_layerUsed[l] == 0)
				continue;
			const float* audio = m_layerAudio.data() + (l * m_bufferFrames * m_clipChannels);
			const uint8_t* channels = m_layerChannels.data() + (l * m_bufferFrames);
			for (int c = 0; c < context.channels; ++c)
			{
				float* out = context.audio[c];
				const auto channel = static_cast<size_t>(c);
				for (size_t i = 0; i < blockFrames; ++i)
				{
					const size_t clipChannels = channels[i];
					const size_t source = clipChannels == 1 ? 0 : channel;
					if (source < clipChannels)
						out[i] += audio[(i * m_clipChannels) + source];
				}
			}
		}
	}

	bool TrackPlayer::readyAhead(const graph::TransportBlock& transport) const noexcept
	{
		// Calls visit(entry, frame, before) for each entry in the block, with the clip's frame it plays from and how
		// long after the segment's start, until it returns false.
		const auto all = [&](const auto& visit)
		{
			for (size_t s = 0; s < transport.segmentCount; ++s)
			{
				const time::Samples begin = transport.segments[s].position;
				const time::Samples end = begin + transport.segments[s].frames;
				for (const PlaylistLayer& layer : m_playlist->layers)
				{
					auto entry = std::upper_bound(layer.begin(), layer.end(), begin,
						[](time::Samples at, const PlaylistEntry& e) { return at < e.end; });
					for (; entry != layer.end() && entry->start < end; ++entry)
					{
						const time::Samples start = std::max(begin, entry->start);
						if (!visit(*entry, entry->frame + (start - entry->start), start - begin))
							return false;
					}
				}
			}
			return true;
		};
		return all(
			[&](const PlaylistEntry& entry, time::Samples frame, time::Samples before)
			{
				// Entries that play the clip from the same frame need a voice each. One that begins in the block may
				// read on from the voice of an entry before it, which isn't there yet.
				size_t others = 0;
				all(
					[&](const PlaylistEntry& other, time::Samples otherFrame, time::Samples /*before*/)
					{
						if (&other == &entry)
							return false;
						others += other.media == entry.media && otherFrame == frame ? 1 : 0;
						return true;
					});
				return m_playback.canRead(m_channel, entry.media, frame - before, frame, others);
			});
	}

	void TrackPlayer::play(const PlaylistEntry& entry, size_t layer, time::Samples position, time::Samples frames,
		uint32_t offset) noexcept
	{
		const time::Samples frame = entry.frame + (position - entry.start);
		time::Samples lead = 0;
		Playback::Voice* voice = m_playback.take(m_channel, entry.media, frame, frames, lead);
		if (voice == nullptr)
		{
			m_playback.missed(frames);
			return;
		}
		if (lead > 0)
			m_playback.missed(lead);
		const auto start = static_cast<size_t>(offset) + static_cast<size_t>(lead);
		if (start >= m_bufferFrames)
			return;
		const auto count = std::min(static_cast<size_t>(frames - lead), m_bufferFrames - start);
		const auto channels = static_cast<size_t>(voice->stream->channels());
		if (channels > m_clipChannels || channels > std::numeric_limits<uint8_t>::max())
			return; // a clip with more channels than prepared for; the next graph has room
		voice->stream->read(m_buffer.data(), count);
		voice->next.store(frame + lead + static_cast<time::Samples>(count), std::memory_order_relaxed);

		// The gain of every frame where the entry fades, else one for all of them.
		const time::Samples first = position + lead;
		const bool fading = entry.fades(first, static_cast<time::Samples>(count)) && count <= m_gains.size();
		const float gain = entry.gainAt(first);
		if (fading)
			for (size_t i = 0; i < count; ++i)
				m_gains[i] = entry.gainAt(first + static_cast<time::Samples>(i));

		// Into the layer's frames, as the clip's channels.
		float* audio = m_layerAudio.data() + (((layer * m_bufferFrames) + start) * m_clipChannels);
		uint8_t* layerChannels = m_layerChannels.data() + (layer * m_bufferFrames) + start;
		for (size_t i = 0; i < count; ++i)
		{
			const float frameGain = fading ? m_gains[i] : gain;
			for (size_t c = 0; c < channels; ++c)
				audio[(i * m_clipChannels) + c] = m_buffer[(i * channels) + c] * frameGain;
			layerChannels[i] = static_cast<uint8_t>(channels);
		}
	}
}
