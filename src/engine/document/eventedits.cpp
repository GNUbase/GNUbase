// SPDX-License-Identifier: GPL-3.0-or-later
// Editing parts and events in the project window (#85, reference manual pp. 245-277): the event.* commands, which
// take audio events and MIDI parts alike by id, and shared copies of parts. Like every command that changes the
// project, each is one undo step and changes nothing if it fails (ProjectModel::addEdit). And range editing (#88,
// reference manual pp. 285-294): the range.* commands and the range clipboard.
// docs/features/parts-and-events.md and docs/features/range-editing.md describe them.
#include "engine/audio/automation.h"
#include "engine/audio/fades.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/automationtrim.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/document/trackvisibility.h"
#include "engine/document/warp.h"
#include "engine/dsp/dsp.h"
#include "engine/engine.h"
#include "engine/media/backup.h"
#include "engine/midi/controllerlanes.h"
#include "engine/midi/midivalues.h"
#include "engine/midi/patterns.h"
#include "engine/midi/trackchannel.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <regex>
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

		constexpr const char* g_projectExtension = ".dawproject";

		// An audio event, an audio part, a MIDI part or a video event. Pointers into the project's maps stay valid
		// while other objects are added.
		struct Item
		{
			AudioEvent* audio = nullptr;
			MidiPart* part = nullptr;
			AudioPart* audioPart = nullptr;
			VideoEvent* video = nullptr;

			explicit operator bool() const
			{
				return audio != nullptr || part != nullptr || audioPart != nullptr || video != nullptr;
			}
			ObjectId id() const { return pick(&AudioEvent::id, &AudioPart::id, &MidiPart::id, &VideoEvent::id); }
			ObjectId track() const
			{
				return pick(&AudioEvent::track, &AudioPart::track, &MidiPart::track, &VideoEvent::track);
			}
			bool& lock() const { return pick(&AudioEvent::lock, &AudioPart::lock, &MidiPart::lock, &VideoEvent::lock); }
			bool& mute() const { return pick(&AudioEvent::mute, &AudioPart::mute, &MidiPart::mute); }
			std::string& color() const { return pick(&AudioEvent::color, &AudioPart::color, &MidiPart::color); }
			std::string& name() const { return pick(&AudioEvent::name, &AudioPart::name, &MidiPart::name); }
			int& lane() const { return pick(&AudioEvent::lane, &AudioPart::lane, &MidiPart::lane); }
			ObjectId& group() const { return pick(&AudioEvent::group, &AudioPart::group, &MidiPart::group); }
			// By its own Lock or its track's.
			bool locked(const Project& project) const { return lock() || trackLocked(project, track()); }
			time::Position& position() const
			{
				return pick(&AudioEvent::position, &AudioPart::position, &MidiPart::position, &VideoEvent::position);
			}
			// A part's length, in the unit of its position's time base; nullptr for an audio or video event.
			int64_t* length() const
			{
				if (audio != nullptr || video != nullptr)
					return nullptr;
				return audioPart != nullptr ? &audioPart->length : &midi().length;
			}

		private:
			// A member of whichever object the item is.
			template <typename T>
			T& pick(T AudioEvent::* inAudio, T AudioPart::* inAudioPart, T MidiPart::* inMidi) const
			{
				if (audio != nullptr)
					return audio->*inAudio;
				if (audioPart != nullptr)
					return audioPart->*inAudioPart;
				return midi().*inMidi;
			}

			template <typename T> T& pick(T AudioEvent::* inAudio, T AudioPart::* inAudioPart, T MidiPart::* inMidi,
				T VideoEvent::* inVideo) const
			{
				if (video != nullptr)
					return video->*inVideo;
				return pick(inAudio, inAudioPart, inMidi);
			}

			// The MIDI part of an item that is neither an audio event nor an audio part. Checked, so the static
			// analyzer sees that one of the four is always set.
			MidiPart& midi() const
			{
				if (part == nullptr)
					throw CommandError("an event is neither an audio event nor a part");
				return *part;
			}
		};

		Item audioItem(AudioEvent& event)
		{
			return {&event, nullptr, nullptr, nullptr};
		}

		Item audioPartItem(AudioPart& part)
		{
			return {nullptr, nullptr, &part, nullptr};
		}

		Item videoItem(VideoEvent& event)
		{
			return {nullptr, nullptr, nullptr, &event};
		}

		Item findItem(Project& project, ObjectId id)
		{
			if (const auto audio = project.audioEvents.find(id); audio != project.audioEvents.end())
				return audioItem(audio->second);
			if (const auto audioPart = project.audioParts.find(id); audioPart != project.audioParts.end())
				return audioPartItem(audioPart->second);
			if (const auto video = project.videoEvents.find(id); video != project.videoEvents.end())
				return videoItem(video->second);
			const auto part = project.midiParts.find(id);
			require(part != project.midiParts.end(), "no audio event or part " + std::to_string(id));
			return {nullptr, &part->second, nullptr, nullptr};
		}

		// The audio events in a part.
		std::vector<AudioEvent*> eventsIn(Project& project, ObjectId part)
		{
			std::vector<AudioEvent*> events;
			for (auto& [id, event] : project.audioEvents)
				if (event.part == part)
					events.push_back(&event);
			return events;
		}

		// An audio part's events in the order they are stacked (#99), the one in front last.
		std::vector<AudioEvent*> stackedIn(Project& project, ObjectId part)
		{
			std::vector<AudioEvent*> events = eventsIn(project, part);
			std::stable_sort(events.begin(), events.end(),
				[](const AudioEvent* a, const AudioEvent* b) { return stackKey(*a) < stackKey(*b); });
			return events;
		}

		// The indices of items in the order they are stacked (#99), the one in front last: an audio part where its
		// event in front is. MIDI parts and video events, which don't stack, come first. Copying or bringing items to
		// the front in this order keeps it among them.
		std::vector<size_t> stackOrder(Project& project, const std::vector<Item>& items)
		{
			std::vector<std::tuple<ObjectId, int64_t, ObjectId>> places(items.size());
			for (size_t index = 0; index < items.size(); ++index)
			{
				const Item& item = items[index];
				if (item.audio != nullptr)
					places[index] = stackKey(*item.audio);
				else if (item.audioPart != nullptr)
					for (const AudioEvent* event : eventsIn(project, item.audioPart->id))
						places[index] = std::max(places[index], stackKey(*event));
			}
			std::vector<size_t> order(items.size());
			std::iota(order.begin(), order.end(), size_t{0});
			std::stable_sort(
				order.begin(), order.end(), [&places](size_t a, size_t b) { return places[a] < places[b]; });
			return order;
		}

		// The other events and parts of the items' groups (#2908, reference manual p. 274), but for those whose folder
		// overrides them, unless all.
		std::vector<Item> groupMates(Project& project, const std::vector<Item>& items, bool all = false)
		{
			const auto counts = [&project, all](const Item& item)
			{ return item.video == nullptr && item.group() != 0 && (all || !project.inEditGroup(item.track())); };
			std::set<ObjectId> groups;
			std::set<ObjectId> named;
			for (const Item& item : items)
			{
				named.insert(item.id());
				if (counts(item))
					groups.insert(item.group());
			}
			std::vector<Item> mates;
			if (groups.empty())
				return mates;
			const auto add = [&](const Item& item)
			{
				if (groups.count(item.group()) != 0 && named.count(item.id()) == 0 && counts(item))
					mates.push_back(item);
			};
			for (auto& [id, event] : project.audioEvents)
				add(audioItem(event));
			for (auto& [id, part] : project.audioParts)
				add(audioPartItem(part));
			for (auto& [id, part] : project.midiParts)
				add({nullptr, &part});
			return mates;
		}

		// The items a command names in events, each once, and with wholeGroups then the others of their groups. Editing
		// ones must not be locked.
		std::vector<Item> itemsFrom(Project& project, const Json& parameters, bool editing)
		{
			const auto ids = parameters.at("events").get<std::vector<ObjectId>>();
			require(!ids.empty(), "events must not be empty");
			std::set<ObjectId> seen;
			std::vector<Item> items;
			items.reserve(ids.size());
			for (const ObjectId id : ids)
			{
				require(seen.insert(id).second, "event " + std::to_string(id) + " is named twice");
				items.push_back(findItem(project, id));
			}
			if (parameters.value("wholeGroups", false))
			{
				const std::vector<Item> mates = groupMates(project, items);
				items.insert(items.end(), mates.begin(), mates.end());
			}
			for (const Item& item : items)
				require(!editing || !item.locked(project), "event " + std::to_string(item.id()) + " is locked");
			return items;
		}

		Json idsOf(const std::vector<Item>& items)
		{
			Json ids = Json::array();
			for (const Item& item : items)
				ids.push_back(item.id());
			return ids;
		}

		// Announces an item; an audio part's events come and change with it. Of a new part, the events older than it
		// (ids only grow) were there before and moved into it, as with a split or a glue: they changed.
		void announce(Project& project, CommandContext& context, const Item& item, const std::string& what)
		{
			if (item.video != nullptr)
			{
				Json json = toJson(*item.video);
				json["positionSamples"] = time::toSamples(item.video->position, project.tempo, project.sampleRate);
				json["endSamples"] = time::toSamples(item.video->end, project.tempo, project.sampleRate);
				context.emit("videoEvent." + what, {{"event", std::move(json)}});
			}
			else if (item.audio != nullptr)
			{
				context.emit("audioEvent." + what, {{"event", toJson(*item.audio)}});
			}
			else if (item.audioPart != nullptr)
			{
				context.emit("audioPart." + what, {{"part", toJson(*item.audioPart)}});
				for (const AudioEvent* event : eventsIn(project, item.audioPart->id))
					context.emit(
						what == "added" && event->id < item.audioPart->id ? "audioEvent.changed" : "audioEvent." + what,
						{{"event", toJson(*event)}});
			}
			else
			{
				context.emit("midiPart." + what, {{"part", toJson(*item.part)}});
			}
		}

		// Time.

		time::Samples samples(const Project& project, const time::Position& position)
		{
			return time::toSamples(position, project.tempo, project.sampleRate);
		}

		time::Ticks ticks(const Project& project, const time::Position& position)
		{
			return time::toTicks(position, project.tempo, project.sampleRate);
		}

		time::Position rebased(const Project& project, const time::Position& position, time::TimeBase base)
		{
			return time::rebase(position, base, project.tempo, project.sampleRate);
		}

		time::Position endOf(const Project& project, const Item& item)
		{
			if (item.video != nullptr)
				return item.video->end;
			if (const int64_t* length = item.length())
				return {item.position().base, item.position().value + *length};
			return rebased(
				project, {time::TimeBase::Linear, eventSpan(project, *item.audio).end}, item.audio->position.base);
		}

		// How many frames of a video event's media a duration covers, rounded to the nearest frame.
		int64_t videoFrames(const Project& project, const VideoEvent& event, time::Samples distance)
		{
			const auto found = project.media.find(event.media);
			if (found == project.media.end())
				return 0;
			if (!found->second.video.has_value())
				return 0;
			const VideoStream& video = found->second.video.value();
			if (video.framesPerSecond <= 0.0)
				return 0;
			return static_cast<int64_t>(
				std::llround(static_cast<double>(distance) * video.framesPerSecond / project.sampleRate));
		}

		// A distance on the timeline: ticks are exact for events on musical tracks, samples for linear ones.
		struct Shift
		{
			int64_t value = 0;
			bool ticks = false;
		};

		Shift shiftFrom(const Json& parameters)
		{
			require(!(parameters.contains("delta") && parameters.contains("ticks")), "give delta or ticks, not both");
			if (parameters.contains("ticks"))
				return {parameters.at("ticks").get<int64_t>(), true};
			return {parameters.value("delta", int64_t{0}), false};
		}

		// A position moved by shift, in its own time base. Before the project start or past the longest project's end
		// it is refused, or clamped to them (#1906). An event's end may lie as far again past it, as its start and its
		// length may each reach it.
		time::Position shifted(
			const Project& project, const time::Position& position, const Shift& shift, bool refuse, bool end = false)
		{
			const time::TimeBase base = shift.ticks ? time::TimeBase::Musical : time::TimeBase::Linear;
			const int64_t longest = longestPosition(project, base);
			const int64_t last = end ? 2 * longest : longest;
			require(shift.value >= -longest && shift.value <= longest,
				"the move must be at most " + std::to_string(longest) + ", the longest project");
			time::Position moved{
				base, (shift.ticks ? ticks(project, position) : samples(project, position)) + shift.value};
			if (moved.value < 0)
			{
				require(!refuse, "the event would start before the project start");
				moved.value = 0;
			}
			if (moved.value > last)
			{
				require(!refuse, "the event would move past the end of the longest project");
				moved.value = last;
			}
			return rebased(project, moved, position.base);
		}

		// Blocks of events (repeat, fill loop) are measured in ticks when every event is on a musical track, so that
		// copies land exactly on the beat, otherwise in samples.
		bool allMusical(const std::vector<Item>& items)
		{
			return std::all_of(items.begin(), items.end(),
				[](const Item& item) { return item.position().base == time::TimeBase::Musical; });
		}

		int64_t inUnit(const Project& project, const time::Position& position, bool musical)
		{
			return musical ? ticks(project, position) : samples(project, position);
		}

		// Where the items start and end, in the unit.
		std::pair<int64_t, int64_t> block(const Project& project, const std::vector<Item>& items, bool musical)
		{
			int64_t start = std::numeric_limits<int64_t>::max();
			int64_t end = std::numeric_limits<int64_t>::min();
			for (const Item& item : items)
			{
				start = std::min(start, inUnit(project, item.position(), musical));
				end = std::max(end, inUnit(project, endOf(project, item), musical));
			}
			return {start, end};
		}

		void checkTrack(const Project& project, const Item& item, ObjectId track)
		{
			const auto found = project.trackById.find(track);
			require(found != project.trackById.end(), "no track " + std::to_string(track));
			const TrackType type = found->second.type;
			if (item.video != nullptr)
			{
				require(type == TrackType::Video, "video events can only be on a video track");
			}
			else if (item.audio != nullptr)
			{
				require(type == TrackType::Audio, "audio events can only be on an audio track");
				require(item.audio->part == 0 || track == item.audio->track,
					"audio events in a part stay on the part's track");
			}
			else if (item.audioPart != nullptr)
			{
				require(type == TrackType::Audio, "audio parts can only be on an audio track");
			}
			else
			{
				require(type == TrackType::Midi || type == TrackType::Instrument,
					"MIDI parts can only be on a MIDI or instrument track");
			}
		}

		// A slice origin goes into the new track's time base with its event, since a save keeps only an origin in the
		// event's own, and the Reset of the Slice Rules then still puts the event back (#1672).
		void rebaseSliceOrigin(const Project& project, AudioEvent& event, time::TimeBase base)
		{
			if (event.sliceOrigin)
				event.sliceOrigin->timing.position = rebased(project, event.sliceOrigin->timing.position, base);
		}

		// Moves an item by shift onto a track, keeping its length; a part's length goes into the track's time base.
		// An audio part's events go with it.
		void place(Project& project, const Item& item, const Shift& shift, ObjectId track)
		{
			const time::TimeBase base = project.trackById.at(track).timeBase;
			const time::Position start = rebased(project, shifted(project, item.position(), shift, true), base);
			if (item.video != nullptr)
			{
				const time::Position end = rebased(project, shifted(project, item.video->end, shift, true, true), base);
				item.video->track = track;
				item.video->position = start;
				item.video->end = end;
				keepMinimumLength(project, *item.video);
				return;
			}
			if (int64_t* length = item.length())
			{
				const time::Position end =
					rebased(project, shifted(project, endOf(project, item), shift, true, true), base);
				*length = std::max<int64_t>(1, end.value - start.value);
			}
			if (item.audio != nullptr)
			{
				rebaseSliceOrigin(project, *item.audio, base);
				item.audio->track = track;
			}
			else if (item.audioPart != nullptr)
			{
				// The events first: one before the project start refuses the move, as the part's own start does.
				// Their slice origins move with them, so that the Reset of the Slice Rules puts an event back where
				// the part has it now (#1728); one that would come before the project start comes back at it.
				for (AudioEvent* event : eventsIn(project, item.audioPart->id))
				{
					event->position = rebased(project, shifted(project, event->position, shift, true), base);
					if (event->sliceOrigin)
					{
						time::Position& origin = event->sliceOrigin->timing.position;
						origin = rebased(project, shifted(project, origin, shift, false), base);
					}
					event->track = track;
				}
				item.audioPart->track = track;
			}
			else
			{
				item.part->track = track;
			}
			item.position() = start;
		}

		// A copy of a slice or of the event it was cut from is the user's own: the Reset of the Slice Rules would put
		// a copy of the event back where the event was, and remove the copies of its slices with the slices (#1668).
		void noSliceOrigin(AudioEvent& copy)
		{
			copy.sliceOrigin.reset();
			copy.slicedFrom = 0;
		}

		// A copy with a new id, unlocked and without a crossfade. A MIDI part's notes and controllers get new ids, or
		// for a shared copy are the original's, with which it then shares them. A shared copy of an audio part joins
		// the original's group, whose events syncSharedParts keeps alike.
		Item copyOf(Project& project, const Item& item, bool shared, CommandContext& context)
		{
			if (item.video != nullptr)
			{
				VideoEvent copy = *item.video;
				copy.id = project.newId();
				copy.lock = false;
				const ObjectId id = copy.id;
				return videoItem(project.videoEvents[id] = copy);
			}
			if (item.audio != nullptr)
			{
				AudioEvent copy = *item.audio;
				copy.id = project.newId();
				copy.front = 0; // in front, as added last
				copy.lock = false;
				copy.crossfade = Crossfade();
				noSliceOrigin(copy);
				return audioItem(project.audioEvents[copy.id] = copy);
			}
			if (item.audioPart != nullptr)
			{
				// Copies of its events, with the crossfades between them. They come in front, as added last, in the
				// order they are stacked: their new ids follow it.
				if (shared && item.audioPart->shared == 0)
				{
					item.audioPart->shared = project.newId();
					context.emit("audioPart.changed", {{"part", toJson(*item.audioPart)}});
				}
				AudioPart part = *item.audioPart;
				part.id = project.newId();
				part.lock = false;
				part.shared = shared ? part.shared : 0;
				AudioPart& copy = project.audioParts[part.id] = part;
				std::map<ObjectId, ObjectId> ids;
				std::vector<AudioEvent> events;
				for (const AudioEvent* event : stackedIn(project, item.audioPart->id))
				{
					ids[event->id] = project.newId();
					events.push_back(*event);
				}
				// Their crossfades and quantize origins name the copies of the events (#2166).
				for (AudioEvent& event : events)
				{
					remapCopiedEvent(event, ids);
					if (event.crossfade.from == 0)
						event.crossfade = Crossfade();
					event.id = ids.at(event.id);
					event.front = 0;
					event.part = copy.id;
					noSliceOrigin(event);
					project.audioEvents[event.id] = event;
				}
				return audioPartItem(copy);
			}
			if (shared && item.part->shared == 0)
			{
				item.part->shared = project.newId();
				announce(project, context, item, "changed");
			}
			MidiPart copy = *item.part;
			copy.id = project.newId();
			copy.lock = false;
			if (!shared)
			{
				copy.shared = 0;
				renumber(project, copy);
			}
			const ObjectId id = copy.id;
			return {nullptr, &(project.midiParts[id] = std::move(copy))};
		}

		// Copies made together: those of a group form a group of their own, a single one leaves it (#2908).
		void groupCopies(Project& project, const std::vector<Item>& copies)
		{
			std::map<ObjectId, std::vector<Item>> groups;
			for (const Item& copy : copies)
				if (copy && copy.video == nullptr && copy.group() != 0)
					groups[copy.group()].push_back(copy);
			for (const auto& [group, members] : groups)
			{
				const ObjectId own = members.size() > 1 ? project.newId() : 0;
				for (const Item& member : members)
					member.group() = own;
			}
		}

		// Moves a part's notes or controllers by ticks: those that then start before the part are hidden, and hidden
		// ones that don't any more show again (#2958).
		template <typename T>
		void shiftShown(std::map<ObjectId, T>& shown, std::map<ObjectId, T>& hidden, time::Ticks delta)
		{
			std::map<ObjectId, T> all;
			all.swap(shown);
			all.merge(hidden);
			hidden.clear();
			for (auto& [id, each] : all)
			{
				moveWithOrigin(each, delta);
				(each.position < 0 ? hidden : shown)[id] = std::move(each);
			}
		}

		// Moves notes and controllers by ticks, hidden ones too. A pattern event's pattern moves with them.
		void shiftContents(MidiPart& part, time::Ticks delta)
		{
			if (part.pattern != 0)
				part.patternOffset -= delta;
			shiftShown(part.notes, part.hiddenNotes, delta);
			shiftShown(part.controllers, part.hiddenControllers, delta);
		}

		// Moves an audio part's events by ticks, their slice origins too, as moving the part does (#1728).
		void shiftEvents(Project& project, const AudioPart& part, time::Ticks delta)
		{
			for (AudioEvent* event : eventsIn(project, part.id))
			{
				event->position = shifted(project, event->position, {delta, true}, false);
				if (event->sliceOrigin)
				{
					time::Position& origin = event->sliceOrigin->timing.position;
					origin = shifted(project, origin, {delta, true}, false);
				}
			}
		}

		// Resizing (reference manual p. 265): the start or the end goes to a position, within the clip and at least a
		// sample frame (or a tick) long. Normal sizing reveals or hides content; sizing moves contents moves the
		// content with the edge.
		void setStart(Project& project, const Item& item, const time::Position& start, bool moveContents)
		{
			if (item.video != nullptr)
			{
				VideoEvent& event = *item.video;
				const time::Samples oldStart = samples(project, event.position);
				const time::Samples oldEnd = samples(project, event.end);
				time::Samples newStart = std::clamp<time::Samples>(samples(project, start), 0, oldEnd - 1);
				if (moveContents)
				{
					// The end stays where it is: the content still starts at the new edge with the same frame.
					event.position = rebased(project, {time::TimeBase::Linear, newStart}, event.position.base);
					return;
				}
				// Normal sizing hides the frames it cuts and reveals those before the start, as far as the video goes.
				const auto media = project.media.find(event.media);
				if (media == project.media.end())
				{
					event.position = rebased(project, {time::TimeBase::Linear, newStart}, event.position.base);
					return;
				}
				if (!media->second.video.has_value())
				{
					event.position = rebased(project, {time::TimeBase::Linear, newStart}, event.position.base);
					return;
				}
				const VideoStream& video = media->second.video.value();
				if (video.framesPerSecond <= 0.0)
				{
					event.position = rebased(project, {time::TimeBase::Linear, newStart}, event.position.base);
					return;
				}
				const int64_t wanted = videoFrames(project, event, newStart - oldStart);
				const int64_t frames =
					std::clamp<int64_t>(wanted, -event.offset, std::max<int64_t>(0, video.frames - 1 - event.offset));
				if (frames != wanted)
					newStart = std::clamp<time::Samples>(oldStart +
							std::llround(static_cast<double>(frames) * project.sampleRate / video.framesPerSecond),
						0, oldEnd - 1);
				event.position = rebased(project, {time::TimeBase::Linear, newStart}, event.position.base);
				event.offset += frames;
				return;
			}
			if (item.audioPart != nullptr)
			{
				// Its events keep their time: normal sizing reveals or hides them.
				AudioPart& part = *item.audioPart;
				const int64_t end = part.position.value + part.length;
				const int64_t value =
					std::clamp<int64_t>(rebased(project, start, part.position.base).value, 0, end - 1);
				const time::Position moved{part.position.base, value};
				if (moveContents)
					shiftEvents(project, part, ticks(project, moved) - ticks(project, part.position));
				else if (moved != part.position)
					part.shared = 0; // its events move against its start: they are its own now
				part.position = moved;
				part.length = end - value;
				return;
			}
			if (item.audio != nullptr)
			{
				AudioEvent& event = *item.audio;
				const EventSpan span = eventSpan(project, event);
				const time::Samples media = project.media.at(project.clips.at(event.clip).media).length;
				if (moveContents && warped(project.clips.at(event.clip)))
				{
					// The end stays where it is: the length from the new start, through the warp there (#890).
					const time::Samples to = std::clamp<time::Samples>(samples(project, start), 0, span.end - 1);
					event.position = rebased(project, {time::TimeBase::Linear, to}, event.position.base);
					event.length =
						std::clamp<int64_t>(std::llround(eventFrames(project, event,
												static_cast<double>(span.end - eventSpan(project, event).start))),
							1, media - event.offset);
					return;
				}
				const int64_t wanted = std::llround(
					eventFrames(project, event, static_cast<double>(samples(project, start) - span.start)));
				int64_t frames = std::min(wanted, event.length - 1);
				frames = std::max(frames, moveContents ? event.length - (media - event.offset) : -event.offset);
				frames = std::max(frames,
					static_cast<int64_t>(std::ceil(eventFrames(project, event, -static_cast<double>(span.start)))));
				// Measured through the warp from the offset as it was, before it moves.
				event.position = frames == wanted
					? rebased(project, start, event.position.base)
					: rebased(project,
						  {time::TimeBase::Linear,
							  span.start + std::llround(eventSamples(project, event, static_cast<double>(frames)))},
						  event.position.base);
				if (!moveContents)
					event.offset += frames;
				event.length -= frames;
				return;
			}
			MidiPart& part = *item.part;
			const int64_t end = part.position.value + part.length;
			const int64_t value = std::clamp<int64_t>(rebased(project, start, part.position.base).value, 0, end - 1);
			const time::Position moved{part.position.base, value};
			if (!moveContents && moved != part.position)
			{
				detach(project, part);
				shiftContents(part, ticks(project, part.position) - ticks(project, moved));
			}
			part.position = moved;
			part.length = end - value;
		}

		// The offset at which an audio event, keeping its position and its last clip frame, ends distance project
		// samples after its start: the warp may play the frames before the last one at any speed, so it is searched
		// for. The nearest within the clip and the event's last frame.
		time::Samples offsetEndingAt(const Project& project, AudioEvent event, double distance)
		{
			const time::Samples last = event.offset + event.length;
			const auto plays = [&project, &event, last](time::Samples offset)
			{
				event.offset = offset;
				event.length = last - offset;
				return eventSamples(project, event, static_cast<double>(event.length));
			};
			// plays falls as the offset grows: the first offset that plays within distance.
			time::Samples low = 0;
			time::Samples high = last - 1;
			while (low < high)
			{
				const time::Samples middle = low + ((high - low) / 2);
				if (plays(middle) > distance)
					low = middle + 1;
				else
					high = middle;
			}
			if (low > 0 && plays(low - 1) - distance < distance - plays(low))
				--low;
			return low;
		}

		void setEnd(Project& project, const Item& item, const time::Position& end, bool moveContents)
		{
			if (item.video != nullptr)
			{
				VideoEvent& event = *item.video;
				const time::Samples start = samples(project, event.position);
				const time::Samples oldEnd = samples(project, event.end);
				time::Samples newEnd = std::max<time::Samples>(samples(project, end), start + 1);
				const auto media = project.media.find(event.media);
				if (media != project.media.end())
				{
					const std::optional<VideoStream>& video = media->second.video;
					if (video.has_value() && video->framesPerSecond > 0.0)
					{
						const double rate = video->framesPerSecond;
						const auto duration = [&project, rate](int64_t frames)
						{
							return static_cast<time::Samples>(
								std::llround(static_cast<double>(frames) * project.sampleRate / rate));
						};
						if (moveContents)
						{
							// The last frame stays at the end: the offset moves by as many frames as the end does,
							// within the video.
							const int64_t covered = std::max<int64_t>(1, videoFrames(project, event, oldEnd - start));
							const int64_t last = std::min<int64_t>(video->frames - 1, event.offset + covered - 1);
							const time::Samples limit = start + duration(std::max<int64_t>(0, last + 1));
							newEnd = std::min(newEnd, std::max(oldEnd, limit));
							event.offset =
								std::clamp<int64_t>(event.offset - videoFrames(project, event, newEnd - oldEnd), 0,
									std::max<int64_t>(0, last));
						}
						else
						{
							// The end stops at the video's last frame, or stays where it is if it's already later.
							const int64_t remaining = std::max<int64_t>(0, video->frames - event.offset);
							const time::Samples limit = start + duration(remaining);
							newEnd = std::min(newEnd, std::max(oldEnd, limit));
						}
					}
				}
				event.end = rebased(project, {time::TimeBase::Linear, newEnd}, event.position.base);
				return;
			}
			if (item.audioPart != nullptr)
			{
				AudioPart& part = *item.audioPart;
				const time::Position oldEnd = endOf(project, item);
				part.length =
					std::max<int64_t>(1, rebased(project, end, part.position.base).value - part.position.value);
				if (moveContents && endOf(project, item) != oldEnd)
				{
					part.shared = 0;
					shiftEvents(project, part, ticks(project, endOf(project, item)) - ticks(project, oldEnd));
				}
				return;
			}
			if (item.audio != nullptr)
			{
				AudioEvent& event = *item.audio;
				const EventSpan span = eventSpan(project, event);
				const time::Samples media = project.media.at(project.clips.at(event.clip).media).length;
				const time::Samples to = samples(project, end);
				const time::Samples last = event.offset + event.length;
				if (moveContents && warped(project.clips.at(event.clip)))
				{
					// The last clip frame stays at the end: the offset that plays it there, as the warp from that
					// offset has it (#890).
					event.offset = offsetEndingAt(project, event, static_cast<double>(to - span.start));
					event.length = last - event.offset;
				}
				else if (moveContents)
				{
					int64_t frames = std::llround(eventFrames(project, event, static_cast<double>(to - span.start)) -
						eventFrames(project, event, static_cast<double>(span.end - span.start)));
					frames = std::clamp<int64_t>(frames, 1 - event.length, event.offset);
					event.offset -= frames;
					event.length += frames;
				}
				else
				{
					event.length = std::clamp<int64_t>(
						std::llround(eventFrames(project, event, static_cast<double>(to - span.start))), 1,
						media - event.offset);
				}
				return;
			}
			MidiPart& part = *item.part;
			const time::Position oldEnd = endOf(project, item);
			const int64_t length =
				std::max<int64_t>(1, rebased(project, end, part.position.base).value - part.position.value);
			const time::Position newEnd{part.position.base, part.position.value + length};
			if (moveContents && newEnd != oldEnd)
			{
				detach(project, part);
				shiftContents(part, ticks(project, newEnd) - ticks(project, oldEnd));
			}
			part.length = length;
		}

		// Slip Event Content (#2905, reference manual p. 273): the content moves by shift under the event's borders.
		// How far that is from the event's start in the other unit; backwards, as far as forwards.
		int64_t shiftIn(const Project& project, const time::Position& from, const Shift& shift, bool musical)
		{
			if (shift.ticks == musical)
				return shift.value;
			const time::TimeBase base = shift.ticks ? time::TimeBase::Musical : time::TimeBase::Linear;
			const int64_t start = inUnit(project, from, shift.ticks);
			const int64_t forwards = inUnit(project, {base, start + std::abs(shift.value)}, musical) -
				inUnit(project, {base, start}, musical);
			return shift.value < 0 ? -forwards : forwards;
		}

		void slipAudio(Project& project, AudioEvent& event, const Shift& shift)
		{
			const time::Samples media = project.media.at(project.clips.at(event.clip).media).length;
			const time::Samples before = event.offset;
			const auto by = static_cast<double>(shiftIn(project, event.position, shift, false));
			const auto frames = std::llround(std::copysign(eventFrames(project, event, std::abs(by)), by));
			if (!warped(project.clips.at(event.clip)))
			{
				event.offset = std::clamp<time::Samples>(before - frames, 0, media - event.length);
			}
			else
			{
				// Another section of a warped clip is another number of frames long in the same time.
				const double plays = eventSamples(project, event, static_cast<double>(event.length));
				event.offset = std::clamp<time::Samples>(before - frames, 0, media - 1);
				const auto length = std::llround(eventFrames(project, event, plays));
				if (event.offset + length > media)
				{
					event.length = media - event.offset;
					event.offset = offsetEndingAt(project, event, plays);
					event.length = media - event.offset;
				}
				else if (std::llround(eventSamples(project, event, static_cast<double>(event.length))) !=
					std::llround(plays))
				{
					event.length = std::max<time::Samples>(length, 1);
				}
			}
			// Quantizing again and resetting it go on from the content where it is now.
			if (event.quantizeOrigin)
				for (EventTiming* timing : {&event.quantizeOrigin->original, &event.quantizeOrigin->quantized})
					timing->offset = std::clamp<time::Samples>(
						timing->offset + event.offset - before, 0, std::max<time::Samples>(media - timing->length, 0));
		}

		void slip(Project& project, const Item& item, const Shift& shift)
		{
			if (item.video != nullptr)
			{
				VideoEvent& event = *item.video;
				const auto media = project.media.find(event.media);
				if (media == project.media.end())
					return;
				if (!media->second.video.has_value())
					return;
				const VideoStream& video = media->second.video.value();
				const time::Samples by = shiftIn(project, event.position, shift, false);
				if (by == 0)
					return;
				const int64_t covered = std::max<int64_t>(
					1, videoFrames(project, event, samples(project, event.end) - samples(project, event.position)));
				const int64_t last = std::max<int64_t>(0, video.frames - covered);
				event.offset = std::clamp<int64_t>(event.offset - videoFrames(project, event, by), 0, last);
				return;
			}
			if (item.audio != nullptr)
			{
				slipAudio(project, *item.audio, shift);
				return;
			}
			time::Ticks by = shiftIn(project, item.position(), shift, true);
			if (item.audioPart != nullptr)
			{
				// ponytail: no event goes before the project start, so a part near it slips left only that far; an
				// offset of the part's own would let it.
				for (const AudioEvent* event : eventsIn(project, item.id()))
					by = std::max(by, -ticks(project, event->position));
				if (by == 0)
					return;
				item.audioPart->shared = 0; // its events move against its start: they are its own now
				shiftEvents(project, *item.audioPart, by);
				return;
			}
			if (by == 0)
				return;
			detach(project, *item.part);
			shiftContents(*item.part, by);
		}

		// Sizing applies time stretch (#2872, reference manual p. 266): the content plays from the new start to the new
		// end. An audio event keeps its section of its clip, whose stretch changes (applyStretches), within the
		// real-time stretcher's range.

		// The stretch each audio event's clip gets, by the event's id.
		using Stretches = std::map<ObjectId, double>;

		// Puts an audio event from start to end, in its own time base; where its clip can't stretch that far, the edge
		// that moves stops short. start and end are rounded to samples, so a stretch known already is taken when it
		// ends the event there: the clip's, so that nothing changes when the edge doesn't move, or none, so that an
		// event sized back plays unstretched. sized is the stretch by what was asked for, without that rounding: an
		// audio part's factor, or what the edge moves by. Events sized alike get the same one wherever in a sample
		// they start, and can go on sharing a clip, so it may end them a sample or two off, and so may the stretch the
		// command gave another event of the clip, and none where sized isn't known: an edge sized out and back was
		// rounded twice.
		void stretchEvent(const Project& project, AudioEvent& event, const time::Position& start,
			const time::Position& end, bool movesStart, Stretches& stretches, std::optional<double> sized)
		{
			event.position = start;
			const StretchRoom room = stretchRoom(project, event);
			const int64_t to = inUnit(project, end, room.musical);
			const int64_t length = to - inUnit(project, start, room.musical);
			// Where a stretch ends the event, compared in project samples in musical mode too, as eventSpan has it.
			const time::Samples endsAt = samples(project, end);
			const auto off = [&](double stretch)
			{
				double plays = stretch * room.length;
				if (room.musical)
				{
					const time::Ticks from = ticks(project, start);
					plays = (project.tempo.toSeconds(std::llround(static_cast<double>(from) + plays)) -
								project.tempo.toSeconds(from)) *
						project.sampleRate;
				}
				return std::abs(static_cast<double>(samples(project, start) + std::llround(plays) - endsAt));
			};
			double stretch = static_cast<double>(std::max<int64_t>(length, 1)) / room.length;
			const double now = project.clips.at(event.clip).warp.stretch;
			if (sized && std::abs(*sized - 1.0) < 1e-9) // sized back: the sum or product is rounded
				sized = 1.0;
			// The start and the length are rounded before the edge moves, and after it.
			constexpr double rounding = 2.0;
			// In a part, its factor multiplies what was rounded before.
			if (sized && off(*sized) <= std::max(rounding, 1.0 + (*sized / now)))
				stretch = *sized;
			else if (off(now) == 0.0)
				stretch = now;
			else if (off(1.0) <= (sized ? 0.0 : rounding))
				stretch = 1.0;
			else
				for (const auto& [id, given] : stretches)
					if (project.audioEvents.at(id).clip == event.clip && off(given) <= rounding)
					{
						stretch = given;
						break;
					}
			double within = std::clamp(stretch, room.least, room.most);
			// The tempo's part in the range is rounded to ticks: events of a clip in musical mode that stop at almost
			// the same stretch all get the one within everyone's range.
			if (room.musical && within != stretch)
				for (auto& [id, given] : stretches)
					if (project.audioEvents.at(id).clip == event.clip && std::abs(given - within) * room.length <= 10.0)
						given = within = within < stretch ? std::min(given, within) : std::max(given, within);
			if (movesStart && (within != stretch || length < 1))
				event.position = rebased(project,
					{room.musical ? time::TimeBase::Musical : time::TimeBase::Linear,
						std::max<int64_t>(to - std::llround(within * room.length), 0)},
					event.position.base);
			stretches[event.id] = within;
		}

		void removeItem(
			Project& project, const Item& item, ObjectId replacement, CommandContext& context, bool announced);

		// Moves what an audio part holds from a part of length ticks or samples at start to one of newLength at
		// newStart, in the part's time base: every event's start and end.
		void stretchEvents(Project& project, const AudioPart& part, int64_t start, int64_t length, int64_t newStart,
			int64_t newLength, Stretches& stretches, CommandContext& context)
		{
			const double factor = static_cast<double>(newLength) / static_cast<double>(length);
			const auto moved = [&](const time::Position& position)
			{
				return time::Position{
					position.base, newStart + std::llround(static_cast<double>(position.value - start) * factor)};
			};
			for (AudioEvent* event : eventsIn(project, part.id))
			{
				const Item item = audioItem(*event);
				// Hidden audio before the part's start may go before the project start: it is cut off.
				const time::Position end = moved(endOf(project, item));
				if (end.value <= 0)
				{
					removeItem(project, item, 0, context, true);
					continue;
				}
				if (moved(event->position).value < 0)
					setStart(project, item,
						{event->position.base,
							start - static_cast<int64_t>(std::floor(static_cast<double>(newStart) / factor))},
						false);
				if (event->sliceOrigin)
				{
					time::Position& origin = event->sliceOrigin->timing.position;
					origin.value = std::max<int64_t>(moved(origin).value, 0);
				}
				time::Position from = moved(event->position);
				from.value = std::clamp<int64_t>(from.value, 0, longestPosition(project, from.base));
				stretchEvent(
					project, *event, from, end, false, stretches, project.clips.at(event->clip).warp.stretch * factor);
			}
		}

		// The notes with their expression and the controllers, hidden ones too, at newLength / length times their
		// distance from the part's start; where they were before quantizing goes with them.
		void stretchContents(const Project& project, MidiPart& part, time::Ticks length, time::Ticks newLength)
		{
			const auto longest = static_cast<double>(longestPosition(project, time::TimeBase::Musical));
			const auto moved = [&](time::Ticks at) -> time::Ticks
			{
				return std::llround(
					std::clamp(static_cast<double>(at) * static_cast<double>(newLength) / static_cast<double>(length),
						-longest, longest));
			};
			const auto stretch = [&moved](time::Ticks& position, time::Ticks& noteLength)
			{
				const time::Ticks start = moved(position);
				noteLength = std::max<time::Ticks>(moved(position + noteLength) - start, 1);
				position = start;
			};
			for (auto* notes : {&part.notes, &part.hiddenNotes})
				for (auto& [id, note] : *notes)
				{
					for (ExpressionPoint& point : note.expressions)
						point.position = moved(note.position + point.position) - moved(note.position);
					const time::Ticks end = note.position + note.length;
					note.releaseLength = moved(end + note.releaseLength) - moved(end);
					stretch(note.position, note.length);
					if (note.origin)
					{
						stretch(note.origin->original.position, note.origin->original.length);
						stretch(note.origin->quantized.position, note.origin->quantized.length);
					}
				}
			for (auto* controllers : {&part.controllers, &part.hiddenControllers})
				for (auto& [id, controller] : *controllers)
				{
					controller.position = moved(controller.position);
					if (controller.quantizeOrigin)
					{
						controller.quantizeOrigin->position = moved(controller.quantizeOrigin->position);
						controller.quantizeOrigin->movedTo = moved(controller.quantizeOrigin->movedTo);
					}
				}
		}

		void setStretched(Project& project, const Item& item, const time::Position& to, bool movesStart,
			const Shift& shift, Stretches& stretches, CommandContext& context)
		{
			if (item.audio != nullptr)
			{
				const time::Position start = movesStart ? to : item.audio->position;
				const time::Position end = movesStart ? endOf(project, item) : to;
				std::optional<double> sized;
				if (const StretchRoom room = stretchRoom(project, *item.audio); room.musical == shift.ticks)
					sized = std::max(project.clips.at(item.audio->clip).warp.stretch +
							(static_cast<double>(movesStart ? -shift.value : shift.value) / room.length),
						0.0);
				stretchEvent(project, *item.audio, start, end, movesStart, stretches, sized);
				return;
			}
			// A pattern event plays its pattern at the project's tempo, whatever its length.
			if (item.part != nullptr && item.part->pattern != 0)
			{
				if (movesStart)
					setStart(project, item, to, false);
				else
					setEnd(project, item, to, false);
				return;
			}
			const time::Position start = item.position();
			const time::Position end = endOf(project, item);
			const int64_t length = end.value - start.value;
			int64_t newLength =
				std::max<int64_t>(movesStart ? end.value - std::max<int64_t>(to.value, 0) : to.value - start.value, 1);
			if (item.audioPart != nullptr)
			{
				// As far as all of its events can be stretched.
				double least = 0.0;
				double most = std::numeric_limits<double>::infinity();
				for (const AudioEvent* event : eventsIn(project, item.audioPart->id))
				{
					const StretchRoom room = stretchRoom(project, *event);
					const double now = project.clips.at(event->clip).warp.stretch;
					least = std::max(least, room.least / now);
					most = std::min(most, room.most / now);
				}
				newLength = std::llround(std::clamp(static_cast<double>(newLength),
					std::max(1.0, least * static_cast<double>(length)), most * static_cast<double>(length)));
			}
			const time::Position newStart{start.base, movesStart ? end.value - newLength : start.value};
			if (newLength != length && item.audioPart != nullptr)
			{
				item.audioPart->shared = 0;
				stretchEvents(
					project, *item.audioPart, start.value, length, newStart.value, newLength, stretches, context);
			}
			else if (newLength != length)
			{
				detach(project, *item.part);
				const time::Position newEnd{start.base, newStart.value + newLength};
				stretchContents(project, *item.part,
					std::max<time::Ticks>(ticks(project, end) - ticks(project, start), 1),
					std::max<time::Ticks>(ticks(project, newEnd) - ticks(project, newStart), 1));
			}
			item.position() = newStart;
			*item.length() = newLength;
		}

		// Gives the audio events their clips' new stretch. A clip that something else plays too, or an event that gets
		// another stretch, stays as it is, and the events get a copy of it, one for those with the same stretch. Their
		// fades stay on the audio they fade.
		void applyStretches(Project& project, Stretches stretches, CommandContext& context)
		{
			std::map<ObjectId, size_t> uses; // of each clip but by the events that stretch it
			forEveryAudioEvent(project, [&uses](const AudioEvent& event) { ++uses[event.clip]; });
			forEverySamplerClip(project, [&uses](ObjectId clip) { ++uses[clip]; });
			std::map<ObjectId, double> before;
			for (auto each = stretches.begin(); each != stretches.end();)
			{
				const AudioEvent& event = project.audioEvents.at(each->first);
				before[event.clip] = project.clips.at(event.clip).warp.stretch;
				if (before.at(event.clip) == each->second)
				{
					each = stretches.erase(each);
					continue;
				}
				--uses.at(event.clip);
				++each;
			}
			std::map<std::pair<ObjectId, double>, ObjectId> clips;
			for (const auto& [id, stretch] : stretches)
			{
				AudioEvent& event = project.audioEvents.at(id);
				const double factor = stretch / before.at(event.clip);
				const auto [clip, added] = clips.try_emplace({event.clip, stretch}, event.clip);
				if (added && uses.at(event.clip) == 0)
				{
					Clip& own = project.clips.at(event.clip);
					own.warp.stretch = stretch;
					++uses.at(event.clip);
					context.emit("clip.changed", {{"clip", toJson(project, own)}});
				}
				else if (added)
				{
					Clip copy = project.clips.at(event.clip);
					copy.id = project.newId();
					for (ClipRegion& region : copy.regions)
						region.id = project.newId();
					copy.warp.stretch = stretch;
					clip->second = copy.id;
					context.emit("clip.added", {{"clip", toJson(project, copy)}});
					project.clips[copy.id] = std::move(copy);
				}
				event.clip = clip->second;
				const auto scale = [factor](time::Samples& length)
				{
					if (length > 0) // a crossfade's 0 is its whole overlap
						length = std::max<time::Samples>(std::llround(static_cast<double>(length) * factor), 1);
				};
				scale(event.fadeIn.length);
				scale(event.fadeOut.length);
				const time::Samples room = fadeRoom(project, event);
				event.fadeIn.length = std::min(event.fadeIn.length, room);
				event.fadeOut.length = std::min(event.fadeOut.length, room - event.fadeIn.length);
				scale(event.crossfade.length);
				for (auto& [otherId, other] : project.audioEvents)
					if (other.crossfade.from == id && other.crossfade.outLength > 0)
					{
						scale(other.crossfade.outLength);
						if (stretches.count(otherId) == 0)
							context.emit("audioEvent.changed", {{"event", toJson(other)}});
					}
			}
		}

		// Whether a position in samples lies inside a part from its start to end (in the start's time base), in
		// samples: on a musical track a part's start or end in ticks can lie up to half a sample from where it shows,
		// and a cut there would leave a piece shorter than a sample with what starts there, a note on its downbeat
		// (#1261). Audio events are cut in samples too.
		bool inside(const Project& project, const time::Position& start, int64_t end, time::Samples at)
		{
			return at > samples(project, start) && at < samples(project, {start.base, end});
		}

		// Splits an item at a position in samples and returns the new item after it, or nothing if the position
		// isn't inside it.
		Item splitAt(Project& project, const Item& item, time::Samples at, bool splitNotes, CommandContext& context)
		{
			if (item.video != nullptr)
			{
				VideoEvent& event = *item.video;
				const time::Samples start = samples(project, event.position);
				const time::Samples end = samples(project, event.end);
				if (at <= start || at >= end)
					return {};
				const int64_t frames = videoFrames(project, event, at - start);
				const time::Position split = rebased(project, {time::TimeBase::Linear, at}, event.position.base);
				VideoEvent right = event;
				right.id = project.newId();
				right.position = split;
				right.offset = event.offset + frames;
				event.end = split;
				const ObjectId id = right.id;
				return videoItem(project.videoEvents[id] = right);
			}
			if (item.audioPart != nullptr)
			{
				// The events that the position cuts are split too; those after it go into the part after it.
				AudioPart& part = *item.audioPart;
				const int64_t end = part.position.value + part.length;
				const int64_t split = rebased(project, {time::TimeBase::Linear, at}, part.position.base).value;
				if (split <= part.position.value || split >= end || !inside(project, part.position, end, at))
					return {};
				part.shared = 0;
				AudioPart right = part;
				right.id = project.newId();
				right.position = {part.position.base, split};
				right.length = end - split;
				part.length = split - part.position.value;
				project.audioParts[right.id] = right;
				for (AudioEvent* event : eventsIn(project, part.id))
				{
					if (eventSpan(project, *event).start >= at)
					{
						event->part = right.id;
						continue;
					}
					if (const Item piece = splitAt(project, audioItem(*event), at, false, context))
						piece.audio->part = right.id;
				}
				return audioPartItem(project.audioParts.at(right.id));
			}
			if (item.audio != nullptr)
			{
				AudioEvent& event = *item.audio;
				const EventSpan span = eventSpan(project, event);
				int64_t frames = std::llround(eventFrames(project, event, static_cast<double>(at - span.start)));
				if (at <= span.start || at >= span.end || frames <= 0 || frames >= event.length)
					return {};
				// The clip frame nearest to the split may play a little before it. Playback goes on from there to the
				// piece after it (joinPieces), but a warp can stretch that frame over several samples: there the piece
				// before the split reaches it but for the rounding of what it plays, which playback closes (#2965).
				if (warped(project.clips.at(event.clip)) && frames + 1 < event.length &&
					span.start + std::llround(eventSamples(project, event, static_cast<double>(frames))) < at)
					++frames;
				AudioEvent right = event;
				right.id = project.newId();
				// A piece of a slice the quantize panel cut is one of its event's slices too, which the Reset of the
				// Slice Rules puts back together (#1579).
				if (right.sliceOrigin)
				{
					right.sliceOrigin.reset();
					right.slicedFrom = event.id;
				}
				// The piece after the split comes right in front of its event, behind whatever was in front of it: at
				// its event's place, ranked right after it (#1189, #1281). Only the events at that place, the pieces
				// of the event, get new ranks; ties from before ranks go by id, as stackKey orders them.
				right.front = frontOf(event);
				std::vector<AudioEvent*> place;
				for (auto& [id, other] : project.audioEvents)
					if (frontOf(other) == right.front)
						place.push_back(&other);
				std::sort(place.begin(), place.end(),
					[](const AudioEvent* a, const AudioEvent* b) { return stackKey(*a) < stackKey(*b); });
				int64_t rank = 0;
				for (AudioEvent* other : place)
				{
					if (other->rank != rank)
					{
						other->rank = rank;
						context.emit("audioEvent.changed", {{"event", toJson(*other)}});
					}
					if (other == &event)
						right.rank = ++rank;
					++rank;
				}
				right.position = rebased(project, {time::TimeBase::Linear, at}, event.position.base);
				right.offset += frames;
				right.length -= frames;
				right.fadeIn = Fade();
				right.crossfade = Crossfade();
				event.length = frames;
				event.fadeOut = Fade();
				// Both pieces of a quantized event keep where they were before quantizing, so that resetting puts
				// them back and they tile again (#910). The piece after the split was as far from its original, in
				// samples, as the split is from where quantizing put the event; it goes through samples because a
				// musical event's position is in ticks while its audio keeps its length in samples (#414), so the
				// tempo between the two counts. Its original offset and length are the recorded original's, cut
				// where the piece before it ends, not its current ones: with a start the Crossfade step stretched
				// the two differ, and resetting would play the wrong clip section and leave a gap (#1333). The
				// panel can also have made the event longer than its original, so the piece before the split
				// keeps at most the whole original, and a split past the original's end leaves nothing of it for
				// the piece after: its original has no length, and resetting removes it (#1435). An origin that
				// has stopped counting, as for an event moved by other means since, doesn't come along.
				bool pastOriginal = false;
				if (auto& origin = right.quantizeOrigin; origin && origin->quantized.position == event.position)
				{
					pastOriginal = frames >= origin->original.length;
					event.quantizeOrigin->original.length = std::min(frames, origin->original.length);
					event.quantizeOrigin->quantized.length = frames;
					const time::Samples original =
						samples(project, origin->original.position) + (at - samples(project, event.position));
					const time::Position shifted =
						rebased(project, {time::TimeBase::Linear, original}, event.position.base);
					const EventTiming originalTiming{shifted, origin->original.offset + frames,
						std::max<time::Samples>(origin->original.length - frames, 0), right.crossfade};
					*origin = EventQuantizeOrigin{
						originalTiming, EventTiming{right.position, right.offset, right.length, right.crossfade}};
				}
				else
				{
					right.quantizeOrigin.reset();
				}
				// An event that crossfaded from this one now overlaps the piece after the split. Its quantized
				// crossfade follows, so that resetting still knows it as the panel left it (#1333), and so does its
				// original one, unless that piece has nothing of the original: resetting then removes it, and the
				// piece before the split is the whole original the crossfade came from (#1435).
				for (auto& [id, other] : project.audioEvents)
					if (other.crossfade.from == event.id && eventSpan(project, other).start >= at)
					{
						other.crossfade.from = right.id;
						if (other.quantizeOrigin)
						{
							if (!pastOriginal && other.quantizeOrigin->original.crossfade.from == event.id)
								other.quantizeOrigin->original.crossfade.from = right.id;
							if (other.quantizeOrigin->quantized.crossfade.from == event.id)
								other.quantizeOrigin->quantized.crossfade.from = right.id;
						}
						context.emit("audioEvent.changed", {{"event", toJson(other)}});
					}
				return {&(project.audioEvents[right.id] = right), nullptr};
			}
			MidiPart& part = *item.part;
			const int64_t end = part.position.value + part.length;
			const int64_t split = rebased(project, {time::TimeBase::Linear, at}, part.position.base).value;
			if (split <= part.position.value || split >= end || !inside(project, part.position, end, at))
				return {};
			detach(project, part);
			const time::Ticks offset = ticks(project, {part.position.base, split}) - ticks(project, part.position);
			MidiPart right;
			right.id = project.newId();
			right.track = part.track;
			right.name = part.name;
			right.position = {part.position.base, split};
			right.length = end - split;
			right.mute = part.mute;
			right.lock = part.lock;
			right.color = part.color;
			right.lane = part.lane;
			right.transpose = part.transpose;
			right.velocity = part.velocity;
			right.rootKey = part.rootKey;
			right.pattern = part.pattern;
			right.patternOffset = part.pattern != 0 ? part.patternOffset + offset : 0; // it continues the pattern
			right.independent = part.independent;
			right.fromHitpoints = part.fromHitpoints;
			right.fromPitchSegments = part.fromPitchSegments;
			right.group = part.group;
			std::map<ObjectId, ObjectId> newIds; // of the notes that go into the part after the split
			for (auto it = part.notes.begin(); it != part.notes.end();)
			{
				Note& note = it->second;
				if (note.position >= offset)
				{
					Note moved = note;
					moved.id = newIds[note.id] = project.newId();
					moveWithOrigin(moved, -offset);
					right.notes[moved.id] = moved;
					it = part.notes.erase(it);
					continue;
				}
				if (splitNotes && note.position + note.length > offset)
				{
					// The rest of the note starts the part after the split, its expression from the split on.
					Note rest = splitNote(note, offset - note.position);
					rest.id = project.newId();
					rest.position = 0;
					right.notes[rest.id] = rest;
				}
				++it;
			}
			for (auto it = part.controllers.begin(); it != part.controllers.end();)
			{
				// One that quantizing moved with a note still names it, also a note that stays before the split.
				followNote(it->second, newIds);
				if (it->second.position < offset)
				{
					++it;
					continue;
				}
				Controller moved = it->second;
				moved.id = project.newId();
				moveWithOrigin(moved, -offset);
				right.controllers[moved.id] = std::move(moved);
				it = part.controllers.erase(it);
			}
			part.length = split - part.position.value;
			const ObjectId id = right.id;
			return {nullptr, &(project.midiParts[id] = std::move(right))};
		}

		// Removes an audio event or a MIDI part; crossfades from a removed event go to replacement, or end. Without
		// announced, a piece a split made in this command that was never announced as added, its removal isn't either.
		void removeItem(
			Project& project, const Item& item, ObjectId replacement, CommandContext& context, bool announced = true)
		{
			const ObjectId id = item.id();
			if (item.video != nullptr)
			{
				project.videoEvents.erase(id);
				if (announced)
					context.emit("videoEvent.removed", {{"event", id}});
				return;
			}
			if (item.audioPart != nullptr)
			{
				for (AudioEvent* event : eventsIn(project, id))
					removeItem(project, audioItem(*event), 0, context, announced);
				project.audioParts.erase(id);
				if (announced)
					context.emit("audioPart.removed", {{"part", id}});
				return;
			}
			if (item.audio != nullptr)
			{
				project.audioEvents.erase(id);
				for (auto& [otherId, other] : project.audioEvents)
					if (other.crossfade.from == id)
					{
						other.crossfade.from = replacement;
						if (replacement == 0)
							other.crossfade = Crossfade();
						context.emit("audioEvent.changed", {{"event", toJson(other)}});
					}
				if (announced)
					context.emit("audioEvent.removed", {{"event", id}});
				return;
			}
			project.midiParts.erase(id);
			if (announced)
				context.emit("midiPart.removed", {{"part", id}});
		}

		// Commands.

		// Events with no length in the block's unit (a frame of a 192 kHz clip at 48 kHz) can't be repeated: every
		// copy would lie on the one before.
		constexpr const char* g_tooShort = "the events are too short to repeat";

		// Where event.move and event.copy put the events they name: all onto track, or each onto its own of tracks.
		// Those wholeGroups adds stay on their tracks.
		std::map<ObjectId, ObjectId> targetTracks(const Json& parameters)
		{
			std::map<ObjectId, ObjectId> targets;
			const auto events = parameters.at("events").get<std::vector<ObjectId>>();
			const auto tracks = parameters.value("tracks", std::vector<ObjectId>());
			require(!parameters.contains("tracks") || !parameters.contains("track"), "give track or tracks, not both");
			require(!parameters.contains("tracks") || tracks.size() == events.size(), "give a track for each event");
			for (size_t i = 0; i < events.size(); ++i)
				if (!tracks.empty() || parameters.contains("track"))
					targets[events[i]] = tracks.empty() ? parameters.at("track").get<ObjectId>() : tracks[i];
			return targets;
		}

		ObjectId targetOf(const std::map<ObjectId, ObjectId>& targets, const Item& item)
		{
			const auto target = targets.find(item.id());
			return target != targets.end() ? target->second : item.track();
		}

		Json moveEvents(Project& project, CommandContext& context, bool follow)
		{
			const Json& parameters = context.parameters();
			const std::vector<Item> items = itemsFrom(project, parameters, true);
			const Shift shift = shiftFrom(parameters);
			const std::map<ObjectId, ObjectId> targets = targetTracks(parameters);
			for (const Item& item : items)
			{
				const ObjectId from = item.track();
				const ObjectId track = targetOf(targets, item);
				checkTrack(project, item, track);
				const time::Position start = item.position();
				const time::Position end = endOf(project, item);
				place(project, item, shift, track);
				if (follow && track == from)
					followAutomation(project, track, start, end, item.position(), context);
				announce(project, context, item, "changed");
			}
			return {{"events", idsOf(items)}};
		}

		Json copyEvents(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<Item> items = itemsFrom(project, parameters, false);
			const Shift shift = shiftFrom(parameters);
			const bool shared = parameters.value("shared", false);
			const std::map<ObjectId, ObjectId> targets = targetTracks(parameters);
			// Copied in the order they are stacked, so that the copies keep it; returned in the order named.
			const std::vector<size_t> order = stackOrder(project, items);
			std::vector<Item> copies(items.size());
			for (const size_t index : order)
			{
				const Item& item = items[index];
				const ObjectId track = targetOf(targets, item);
				checkTrack(project, item, track);
				const Item copy = copyOf(project, item, shared, context);
				place(project, copy, shift, track);
				copies[index] = copy;
			}
			groupCopies(project, copies);
			for (const size_t index : order)
				announce(project, context, copies[index], "added");
			return {{"events", idsOf(copies)}};
		}

		Json duplicateEvents(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<Item> items = itemsFrom(project, parameters, false);
			const int64_t count = parameters.value("count", int64_t{1});
			require(count >= 1 && count <= 1000, "count must be 1 to 1000");
			const bool shared = parameters.value("shared", false);
			const bool musical = allMusical(items);
			const auto [start, end] = block(project, items, musical);
			require(end > start, g_tooShort);
			// Each round copied in the order they are stacked, so that the copies keep it; returned in the order named.
			const std::vector<size_t> order = stackOrder(project, items);
			std::vector<Item> copies;
			for (int64_t k = 1; k <= count; ++k)
			{
				std::vector<Item> round(items.size());
				for (const size_t index : order)
				{
					const Item copy = copyOf(project, items[index], shared, context);
					place(project, copy, {k * (end - start), musical}, copy.track());
					round[index] = copy;
				}
				groupCopies(project, round);
				for (const size_t index : order)
					announce(project, context, round[index], "added");
				copies.insert(copies.end(), round.begin(), round.end());
			}
			return {{"events", idsOf(copies)}};
		}

		// A command's start and end in project samples, by default the locators.
		std::pair<time::Samples, time::Samples> startAndEnd(CommandContext& context)
		{
			const Json& parameters = context.parameters();
			Json locators;
			if (!parameters.contains("start") || !parameters.contains("end"))
				locators = context.call("transport.get");
			return {parameters.contains("start") ? parameters.at("start").get<time::Samples>()
												 : locators.at("left").get<time::Samples>(),
				parameters.contains("end") ? parameters.at("end").get<time::Samples>()
										   : locators.at("right").get<time::Samples>()};
		}

		Json fillLoop(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<Item> items = itemsFrom(project, parameters, false);
			const bool shared = parameters.value("shared", false);
			const auto [left, right] = startAndEnd(context);
			require(left >= 0 && right > left, "the range must start at or after 0 and end after its start");
			const bool musical = allMusical(items);
			const auto [start, end] = block(project, items, musical);
			const int64_t length = end - start;
			require(length > 0, g_tooShort);
			const int64_t from = inUnit(project, {time::TimeBase::Linear, left}, musical);
			const int64_t to = inUnit(project, {time::TimeBase::Linear, right}, musical);
			require((to - from) / length <= 1000, "the range holds more than 1000 copies");
			const std::vector<size_t> order = stackOrder(project, items);
			std::vector<Item> copies;
			// Copies on the grid of the block's length, from the first that starts in the range to the right locator.
			for (auto k =
					 static_cast<int64_t>(std::ceil(static_cast<double>(from - start) / static_cast<double>(length)));
				start + (k * length) < to; ++k)
			{
				if (k == 0)
					continue;
				// Each round copied in the order they are stacked, so that the copies keep it; returned in the order
				// named.
				std::vector<Item> round(items.size());
				for (const size_t index : order)
				{
					const Item& item = items[index];
					if (inUnit(project, item.position(), musical) + (k * length) >= to)
						continue;
					const Item copy = copyOf(project, item, shared, context);
					place(project, copy, {k * length, musical}, copy.track());
					if (inUnit(project, endOf(project, copy), musical) > to)
						setEnd(project, copy, {time::TimeBase::Linear, right}, false);
					round[index] = copy;
				}
				groupCopies(project, round);
				for (const size_t index : order)
					if (round[index])
						announce(project, context, round[index], "added");
				for (const Item& copy : round)
					if (copy)
						copies.push_back(copy);
			}
			return {{"events", idsOf(copies)}};
		}

		bool contains(const std::vector<ObjectId>& tracks, ObjectId track)
		{
			return std::find(tracks.begin(), tracks.end(), track) != tracks.end();
		}

		// The events and parts on the tracks: the unlocked ones, or with locked all.
		std::vector<Item> itemsOn(
			Project& project, const std::vector<ObjectId>& tracks, bool locked, bool videos = true)
		{
			std::vector<Item> items;
			for (auto& [id, event] : project.audioEvents)
				if (contains(tracks, event.track) && (locked || !isLocked(project, event)) && event.part == 0)
					items.push_back(audioItem(event));
			for (auto& [id, part] : project.audioParts)
				if (contains(tracks, part.track) && (locked || !isLocked(project, part)))
					items.push_back(audioPartItem(part));
			for (auto& [id, part] : project.midiParts)
				if (contains(tracks, part.track) && (locked || !isLocked(project, part)))
					items.push_back({nullptr, &part});
			if (videos)
				for (auto& [id, event] : project.videoEvents)
					if (contains(tracks, event.track) && (locked || !isLocked(project, event)))
						items.push_back(videoItem(event));
			return items;
		}

		// The edges of the takes that one split cut lie at most this many samples apart, by the rounding of clips at
		// other sample rates.
		constexpr time::Samples g_cutRounding = 3;

		// An edge that event.resize moves, by the command's shift or to a place.
		struct MovedEdge
		{
			Item item;
			bool start = false;
			std::optional<time::Position> to;
		};

		// The edges that the comp tool moves with the named takes' (event.resize with takes, reference manual p. 229):
		// those of every take on the track that starts and ends with one, whatever its lane, and across a split the
		// facing ones of the takes beside them. They stop at the next take, and those across a split a sample before
		// they would be gone, so that no takes come to overlap.
		std::vector<MovedEdge> takeEdges(
			Project& project, const std::vector<Item>& named, bool start, const Shift& shift)
		{
			const auto near = [](time::Samples a, time::Samples b) { return std::abs(a - b) <= g_cutRounding; };
			const auto edge = [&project](const Item& item, bool first)
			{ return first ? item.position() : endOf(project, item); };
			std::vector<MovedEdge> edges;
			std::set<ObjectId> moved;
			for (const Item& take : named)
			{
				require(
					take.audio == nullptr || take.audio->part == 0, "an audio event in a part is no take of its track");
				if (moved.count(take.id()) != 0)
					continue;
				const time::Samples from = samples(project, take.position());
				const time::Samples until = samples(project, endOf(project, take));
				const time::Samples at = start ? from : until;
				// The nearest that the edge may go to on either side, and where that is exactly.
				std::pair<time::Samples, time::Position> low{0, {time::TimeBase::Linear, 0}};
				std::pair<time::Samples, time::Position> high{std::numeric_limits<time::Samples>::max(), {}};
				const auto limit = [&low, &high](bool above, time::Samples to, const time::Position& exact)
				{
					if (above ? to < high.first : to > low.first)
						(above ? high : low) = {to, exact};
				};
				const auto limitAt = [&limit](bool above, time::Samples to)
				{ limit(above, to, {time::TimeBase::Linear, to}); };
				limitAt(start, start ? until - 1 : from + 1);
				std::vector<MovedEdge> together;
				for (const Item& other : itemsOn(project, {take.track()}, true))
				{
					const time::Samples first = samples(project, other.position());
					const time::Samples last = samples(project, endOf(project, other));
					const bool locked = other.locked(project);
					if (near(first, from) && near(last, until))
					{
						if (!locked)
							together.push_back({other, start, std::nullopt});
					}
					else if (near(start ? last : first, at) && !locked)
					{
						together.push_back({other, !start, std::nullopt});
						limitAt(!start, start ? first + 1 : last - 1);
					}
					else if (start ? last <= at + g_cutRounding : first >= at - g_cutRounding)
					{
						limit(!start, start ? last : first, edge(other, !start));
					}
				}
				time::Position to = shifted(project, edge(take, start), shift, false, !start);
				if (samples(project, to) <= low.first)
					to = low.second;
				else if (samples(project, to) >= high.first)
					to = high.second;
				for (MovedEdge& each : together)
				{
					if (!moved.insert(each.item.id()).second)
						continue;
					each.to = to;
					edges.push_back(each);
				}
			}
			return edges;
		}

		// The audio takes that go on in each other in their clip across the splits that the edges move (takeEdges):
		// each one after a split with the one before it, on its own lane if there is one.
		std::vector<std::pair<AudioEvent*, AudioEvent*>> joinedAt(const std::vector<MovedEdge>& edges)
		{
			std::vector<std::pair<AudioEvent*, AudioEvent*>> joined;
			for (const MovedEdge& right : edges)
			{
				AudioEvent* after = right.item.audio;
				if (!right.start || !right.to.has_value() || after == nullptr)
					continue;
				AudioEvent* found = nullptr;
				for (const MovedEdge& left : edges)
				{
					AudioEvent* before = left.item.audio;
					if (!left.start && left.to == right.to && before != nullptr && before->clip == after->clip &&
						before->offset + before->length == after->offset &&
						(found == nullptr || before->lane == after->lane))
						found = before;
				}
				if (found != nullptr)
					joined.emplace_back(found, after);
			}
			return joined;
		}

		Json resizeEvents(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			std::vector<Item> items = itemsFrom(project, parameters, true);
			const Shift shift = shiftFrom(parameters);
			const bool start = parameters.at("edge").get<std::string>() == "start";
			const std::string mode = parameters.value("mode", std::string("normal"));
			const bool moveContents = mode == "moveContents";
			// Normal sizing of audio events cuts the audio at the edge: there it can snap to a zero crossing.
			const bool zero = parameters.value("zeroCrossing", false) && mode == "normal";
			const bool timeStretch = mode == "timeStretch";
			std::vector<MovedEdge> edges;
			if (parameters.value("takes", false))
			{
				require(mode == "normal", "takes are only sized normally");
				edges = takeEdges(project, items, start, shift);
				items.clear();
				for (const MovedEdge& edge : edges)
					items.push_back(edge.item);
			}
			else
			{
				for (const Item& item : items)
					edges.push_back({item, start, std::nullopt});
			}
			const std::vector<std::pair<AudioEvent*, AudioEvent*>> joined = joinedAt(edges);
			Stretches stretches;
			for (const MovedEdge& edge : edges)
			{
				const Item& item = edge.item;
				const bool atStart = edge.start;
				require(!timeStretch || item.video == nullptr, "video events can't be time-stretched");
				require(!timeStretch || item.audio == nullptr ||
						std::none_of(items.begin(), items.end(), [&item](const Item& other)
							{ return other.audioPart != nullptr && other.audioPart->id == item.audio->part; }),
					"event " + std::to_string(item.id()) + " is stretched with its part: name only one of them");
				time::Position to = edge.to.has_value()
					? *edge.to
					: shifted(project, atStart ? item.position() : endOf(project, item), shift, false, !atStart);
				// The length stays within the longest project too: the other edge at most that far away (#1906).
				const int64_t longest = longestPosition(project, to.base);
				const time::Position other =
					rebased(project, atStart ? endOf(project, item) : item.position(), to.base);
				to.value =
					atStart ? std::max(to.value, other.value - longest) : std::min(to.value, other.value + longest);
				if (zero && item.audio != nullptr && !edge.to.has_value())
					to = {time::TimeBase::Linear, zeroCrossing(project, *item.audio, samples(project, to))};
				if (timeStretch)
					setStretched(project, item, to, atStart, shift, stretches, context);
				else if (atStart)
					setStart(project, item, to, moveContents);
				else
					setEnd(project, item, to, moveContents);
			}
			for (const auto& [before, after] : joined)
			{
				// Each side rounds to its clip's frames on its own: they meet at the frame where the first one ends, or
				// the one before the last of the second.
				const time::Samples last = after->offset + after->length;
				const time::Samples frame = std::min(before->offset + before->length, last - 1);
				before->length = frame - before->offset;
				after->offset = frame;
				after->length = last - frame;
			}
			applyStretches(project, std::move(stretches), context);
			for (const Item& item : items)
				announce(project, context, item, "changed");
			return {{"events", idsOf(items)}};
		}

		Json slipEvents(Project& project, CommandContext& context)
		{
			const std::vector<Item> items = itemsFrom(project, context.parameters(), true);
			const Shift shift = shiftFrom(context.parameters());
			const int64_t longest =
				longestPosition(project, shift.ticks ? time::TimeBase::Musical : time::TimeBase::Linear);
			require(shift.value >= -longest && shift.value <= longest,
				"the content must move by at most " + std::to_string(longest) + ", the longest project");
			for (const Item& item : items)
			{
				slip(project, item, shift);
				announce(project, context, item, "changed");
			}
			return {{"events", idsOf(items)}};
		}

		// What event.resize or event.slip (edit) would make of the events, on a copy of the project: the event display
		// shows it while an edge or the content is dragged (#732). The copy's announcements go nowhere.
		Json preview(Project& project, CommandContext& context, Json (*edit)(Project&, CommandContext&))
		{
			Project copy = project;
			CommandContext inner(context.parameters());
			const Json edited = edit(copy, inner);                // also takes that it wasn't given
			syncSharedParts(sharedPartsOf(project), copy, inner); // as ProjectModel does after the edit
			Json result = {{"audioEvents", Json::array()}, {"audioParts", Json::array()}, {"midiParts", Json::array()},
				{"videoEvents", Json::array()}};
			// With a warped event's playedLength and the derived rootKeyTranspose, as project.get gives them.
			const auto audioEvent = [&project, &copy](const AudioEvent& event)
			{
				Json json = audioEventJson(copy, event);
				if (project.clips.count(event.clip) == 0) // the copy a time stretch would make: not there yet
					json["clip"] = project.audioEvents.at(event.id).clip;
				json["rootKeyTranspose"] = rootKeyTranspose(copy, event);
				return json;
			};
			for (const Json& id : edited.at("events"))
			{
				const Item item = findItem(copy, id.get<ObjectId>());
				if (item.video != nullptr)
				{
					result["videoEvents"].push_back(toJson(*item.video));
				}
				else if (item.audio != nullptr)
				{
					result["audioEvents"].push_back(audioEvent(*item.audio));
				}
				else if (item.audioPart != nullptr)
				{
					result["audioParts"].push_back(toJson(*item.audioPart));
					for (const AudioEvent* event : eventsIn(copy, item.audioPart->id))
						result["audioEvents"].push_back(audioEvent(*event));
				}
				else
				{
					Json part = toJson(*item.part);
					part["rootKeyTranspose"] = rootKeyTranspose(copy, *item.part); // derived, as project.get gives it
					result["midiParts"].push_back(std::move(part));
				}
			}
			return result;
		}

		// The pieces a split made, by the position it was asked at.
		using Pieces = std::map<time::Samples, std::vector<Item>>;

		// Where a split cuts several events of a group, the pieces after it form a group of their own (#2908), so that
		// either side can be edited alone. A single piece stays in its event's group.
		void groupPieces(Project& project, const Pieces& pieces, CommandContext& context)
		{
			for (const auto& [at, cut] : pieces)
			{
				std::map<ObjectId, std::vector<Item>> groups;
				for (const Item& piece : cut)
					if (piece.video == nullptr && piece.group() != 0)
						groups[piece.group()].push_back(piece);
				for (const auto& [group, members] : groups)
				{
					if (members.size() < 2)
						continue;
					const ObjectId own = project.newId();
					for (const Item& member : members)
					{
						member.group() = own;
						announce(project, context, member, "changed");
					}
				}
			}
		}

		Json splitEvents(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			auto positions = parameters.at("positions").get<std::vector<time::Samples>>();
			std::sort(positions.begin(), positions.end());
			positions.erase(std::unique(positions.begin(), positions.end()), positions.end());
			require(!positions.empty(), "positions must not be empty");
			const bool splitNotes = parameters.value("splitNotes", false);
			const bool zero = parameters.value("zeroCrossing", false);
			// Without events, every unlocked event and part that a position cuts.
			std::vector<Item> items;
			if (parameters.contains("events"))
			{
				items = itemsFrom(project, parameters, true);
			}
			else
			{
				// An audio part's events split with it.
				for (auto& [id, event] : project.audioEvents)
					if (!isLocked(project, event) && event.part == 0)
						items.push_back(audioItem(event));
				for (auto& [id, part] : project.audioParts)
					if (!isLocked(project, part))
						items.push_back(audioPartItem(part));
				for (auto& [id, part] : project.midiParts)
					if (!isLocked(project, part))
						items.push_back({nullptr, &part});
				for (auto& [id, event] : project.videoEvents)
					if (!isLocked(project, event))
						items.push_back(videoItem(event));
			}
			std::vector<Item> added;
			Pieces pieces;
			for (const Item& item : items)
			{
				Item current = item;
				bool split = false;
				for (const time::Samples position : positions)
				{
					// Only a position that cuts the event moves to a zero crossing, one that still cuts it.
					time::Samples at = position;
					if (zero && current.audio != nullptr)
					{
						const EventSpan span = eventSpan(project, *current.audio);
						if (position > span.start && position < span.end)
							at = zeroCrossing(project, *current.audio, position, true);
					}
					if (const Item right = splitAt(project, current, at, splitNotes, context))
					{
						announce(project, context, right, "added");
						added.push_back(right);
						pieces[position].push_back(right);
						current = right;
						split = true;
					}
				}
				if (split)
					announce(project, context, item, "changed");
			}
			groupPieces(project, pieces, context);
			return {{"events", idsOf(added)}};
		}

		// Glues audio events and parts of one track into an audio part from the first start to the last end: the first
		// of the parts, or a new one. The others' events go into it.
		Json glueIntoPart(Project& project, const std::vector<Item>& items, CommandContext& context)
		{
			for (const Item& item : items)
				require(
					item.audio == nullptr || item.audio->part == 0, "audio events in a part don't glue with others");
			const auto found =
				std::find_if(items.begin(), items.end(), [](const Item& item) { return item.audioPart != nullptr; });
			const bool added = found == items.end();
			AudioPart* part = nullptr;
			if (added)
			{
				const Track& track = project.trackById.at(items[0].track());
				AudioPart created;
				created.id = project.newId();
				created.track = track.id;
				created.name = track.name;
				part = &(project.audioParts[created.id] = created);
			}
			else
			{
				part = found->audioPart;
			}
			part->group = items[0].group(); // as a glue keeps the first event's (#2908)
			const time::TimeBase base = project.trackById.at(part->track).timeBase;
			const int64_t start = rebased(project, items[0].position(), base).value;
			int64_t end = start + 1;
			for (const Item& item : items)
				end = std::max(end, rebased(project, endOf(project, item), base).value);
			part->position = {base, start};
			part->length = end - start;
			part->shared = 0;
			for (const Item& item : items)
			{
				if (item.audio != nullptr)
				{
					item.audio->part = part->id;
					item.audio->group = 0;
					continue;
				}
				if (item.audioPart == part)
					continue;
				for (AudioEvent* event : eventsIn(project, item.audioPart->id))
					event->part = part->id;
				const ObjectId merged = item.id();
				project.audioParts.erase(merged);
				context.emit("audioPart.removed", {{"part", merged}});
			}
			context.emit(added ? "audioPart.added" : "audioPart.changed", {{"part", toJson(*part)}});
			for (const AudioEvent* event : eventsIn(project, part->id))
				context.emit("audioEvent.changed", {{"event", toJson(*event)}});
			return {{"event", part->id}};
		}

		// Whether audio events continue each other in a clip, in order, as after a split, which leaves them up to a
		// clip frame or a sample apart.
		bool continuous(const Project& project, const std::vector<Item>& items)
		{
			for (size_t i = 1; i < items.size(); ++i)
			{
				if (items[i - 1].audio == nullptr || items[i].audio == nullptr)
					return false;
				const AudioEvent& before = *items[i - 1].audio;
				const AudioEvent& after = *items[i].audio;
				if (after.clip != before.clip || after.part != before.part ||
					after.offset != before.offset + before.length ||
					static_cast<double>(std::abs(samples(project, after.position) - eventSpan(project, before).end)) >
						std::max(1.0, eventSamples(project, after, 1.0)))
					return false;
			}
			return true;
		}

		// Makes the first of audio events that continue each other (continuous), in order, play them all. The others
		// stay.
		void glueAudio(const Project& project, const std::vector<Item>& items)
		{
			const Item& first = items.front();
			// The glued event plays at the loudest event's volume, and its volume curve is each event's own where
			// it plays, lowered by its volume's difference to the loudest: no difference is above 0 dB, so none
			// is cut at the curve's +6 dB.
			const bool curves = std::any_of(items.begin(), items.end(), [&first](const Item& item)
				{ return !item.audio->volumeCurve.empty() || item.audio->volume != first.audio->volume; });
			double loudest = g_minEventVolume;
			for (const Item& item : items)
				loudest = std::max(loudest, item.audio->volume);
			std::vector<VolumePoint> curve;
			for (const Item& item : items)
			{
				const AudioEvent& each = *item.audio;
				std::vector<VolumePoint> own = cutVolumeCurve(
					each.volumeCurve.empty() ? std::vector<VolumePoint>{{0, 0.0, 0.0}} : each.volumeCurve, each.offset,
					each.offset + each.length);
				for (VolumePoint& point : own)
					point.volume = std::clamp(point.volume + each.volume - loudest, g_minEventVolume, g_maxEventVolume);
				curve.insert(curve.end(), own.begin(), own.end());
			}
			// Events that continue each other in a clip become one event, with the first one's root key and Global
			// Transpose: refused for events that follow global transpose differently, as for MIDI parts (#1368).
			for (size_t i = 1; i < items.size(); ++i)
				require(items[i].audio->independent == first.audio->independent &&
						rootKeyTranspose(project, *items[i].audio) == rootKeyTranspose(project, *first.audio),
					"audio events that follow global transpose differently, by their root key or Global "
					"Transpose, don't glue");
			// Nor do events that transpose differently by their own Transpose (#1555).
			for (size_t i = 1; i < items.size(); ++i)
				require(items[i].audio->transpose == first.audio->transpose,
					"audio events that transpose differently by their own Transpose don't glue");
			// Nor do events of a different phase, which the glued event keeps from the first one: the pieces a
			// range cut out of one event play with the wrong sign after a glue that mixed them (#2178).
			for (size_t i = 1; i < items.size(); ++i)
				require(items[i].audio->invertPhase == first.audio->invertPhase,
					"audio events whose phase is inverted differently don't glue");
			for (size_t i = 1; i < items.size(); ++i)
			{
				first.audio->length += items[i].audio->length;
				first.audio->fadeOut = items[i].audio->fadeOut;
			}
			if (curves)
			{
				first.audio->volume = loudest;
				first.audio->volumeCurve = std::move(curve);
			}
		}

		Json glueEvents(Project& project, CommandContext& context)
		{
			std::vector<Item> items = itemsFrom(project, context.parameters(), true);
			require(items.size() >= 2, "glue needs at least two events");
			require(std::none_of(items.begin(), items.end(), [](const Item& item) { return item.video != nullptr; }),
				"video events can't be glued");
			for (const Item& item : items)
			{
				require(item.track() == items[0].track(), "only events on the same track glue");
				require((item.part != nullptr) == (items[0].part != nullptr),
					"audio events and MIDI parts don't glue together");
			}
			std::sort(items.begin(), items.end(), [&project](const Item& a, const Item& b)
				{ return samples(project, a.position()) < samples(project, b.position()); });
			const Item& first = items[0];
			if (first.part == nullptr && !continuous(project, items))
				return glueIntoPart(project, items, context); // reference manual p. 269
			if (first.audio != nullptr)
			{
				glueAudio(project, items);
			}
			else
			{
				MidiPart& part = *first.part;
				// The glued part keeps the first part's root key and Global Transpose, so a part that follows global
				// transpose differently would play its notes at another pitch after the glue: refuse it (#896). Two
				// parts follow the same way when they are Independent alike or, following, get the same step from the
				// project root key; the transpose track's events then transpose them by the same at every position.
				for (size_t i = 1; i < items.size(); ++i)
				{
					const MidiPart& other = *items[i].part;
					require(other.independent == part.independent &&
							rootKeyTranspose(project, other) == rootKeyTranspose(project, part),
						"MIDI parts that follow global transpose differently, by their root key or Global Transpose, "
						"don't glue");
				}
				const time::Ticks start = ticks(project, part.position);
				// Pattern events that continue the first one's pattern, as after a split, with its transpose and
				// velocity, glue into it. Otherwise the glued part is an ordinary one with the notes that each part
				// played, its pattern's steps for a pattern event (#1040).
				const bool continues = std::all_of(items.begin(), items.end(),
					[&](const Item& item)
					{
						return part.pattern != 0 && item.part->pattern == part.pattern &&
							item.part->transpose == part.transpose && item.part->velocity == part.velocity &&
							item.part->patternOffset - part.patternOffset ==
							ticks(project, item.part->position) - start;
					});
				const auto notesOf = [&](const MidiPart& each)
				{ return continues ? each.notes : midi::playedNotes(project, each); };
				// Each part's transpose and velocity (reference manual p. 1107) stay in the sound of its notes: the
				// glued part keeps the first one's, and the notes of the others get the difference of what the two
				// parts play them with: their own transposes with global transposition, which Keep Transpose in
				// Octave Range folds as one sum (#896), so the difference is what the parts play at each note's
				// position. Their poly pressure moves with the note it presses, as playback moves it (#870), or by
				// the difference at its own position. A note or poly pressure the difference would move beyond 0 to
				// 127 can't keep its pitch, so the glue is refused.
				const auto playedShift = [&](const MidiPart& other, time::Ticks position)
				{
					const time::Samples at =
						project.tempo.toSamples(ticks(project, other.position) + position, project.sampleRate);
					return globalTranspose(project, other, at) - globalTranspose(project, part, at);
				};
				const bool anyChannel = midi::trackMidiChannel(project, part.track).has_value();
				const auto pressureShift =
					[&](const MidiPart& other, const midi::PressedNotes& notes, const Controller& pressure)
				{
					const Note* pressed = notes.find(pressure);
					return playedShift(other, pressed != nullptr ? pressed->position : pressure.position);
				};
				for (size_t i = 1; i < items.size(); ++i)
				{
					const MidiPart& other = *items[i].part;
					const std::map<ObjectId, Note> notes = notesOf(other);
					const midi::PressedNotes pressed(notes, anyChannel);
					const auto refuse = [&](int pitch, int transpose, const char* what)
					{
						require(pitch + transpose >= 0 && pitch + transpose <= 127,
							std::string(what) + " of MIDI part " + std::to_string(other.id) +
								" would be transposed beyond 0 to 127 by the difference of what the parts play with");
					};
					for (const auto& [id, note] : notes)
						refuse(note.pitch, playedShift(other, note.position), "a note");
					for (const auto& [id, controller] : other.controllers)
						if (controller.type == ControllerType::PolyPressure)
							refuse(
								controller.number, pressureShift(other, pressed, controller), "a poly pressure event");
				}
				// The other parts' velocities as the first one's plays them: the track compresses a stored velocity
				// before it adds the part's (unless its modifiers are bypassed), so the difference goes in divided by
				// the compression, which keeps the sound for the compression set now, as near as its steps allow. In
				// MIDI 1.0 velocities, as the modifiers work; the stored velocity stays from 1 to 127, so a note whose
				// stored velocity would have to go beyond that is stored at the end and plays softer or louder.
				const midi::Modifiers& modifiers =
					project.channels.at(project.trackById.at(part.track).channel).modifiers;
				const std::array<int, 2> compression =
					modifiers.bypass ? std::array<int, 2>{1, 1} : modifiers.velocityCompression;
				const auto gluedVelocity = [&compression](uint16_t velocity, int difference)
				{
					// As midi::modifyNote rounds it.
					const int64_t played = std::llround(static_cast<double>(midi::velocityToMidi1(velocity)) *
											   compression[0] / compression[1]) +
						difference;
					const int64_t stored = std::llround(static_cast<double>(played) * compression[1] / compression[0]);
					return midi::velocityFromMidi1(static_cast<uint8_t>(std::clamp<int64_t>(stored, 1, 127)));
				};
				detach(project, part);
				if (!continues && part.pattern != 0)
				{
					std::map<ObjectId, Note> notes;
					for (auto [id, note] : midi::playedNotes(project, part))
					{
						note.id = project.newId();
						notes[note.id] = note;
					}
					part.notes = std::move(notes);
					part.hiddenNotes.clear(); // as its own notes, which the pattern played instead of
					part.pattern = 0;
					part.patternOffset = 0;
				}
				int64_t end = part.position.value + part.length;
				std::map<ObjectId, ObjectId> gluedIds; // the notes' new ids, by the old ones
				for (size_t i = 1; i < items.size(); ++i)
				{
					const MidiPart& other = *items[i].part;
					end = std::max(end, other.position.value + other.length);
					const time::Ticks offset = ticks(project, other.position) - start;
					const int velocity = other.velocity - part.velocity;
					const std::map<ObjectId, Note> notes = notesOf(other);
					const midi::PressedNotes pressed(notes, anyChannel);
					std::map<ObjectId, ObjectId> newIds; // of this part alone: shared copies have the same ids
					for (const auto& [id, each] : notes)
					{
						Note note = each;
						note.id = newIds[id] = project.newId();
						moveWithOrigin(note, offset);
						note.pitch = static_cast<uint8_t>(note.pitch + playedShift(other, each.position));
						if (velocity != 0) // else it keeps its 16 bits
						{
							note.velocity = gluedVelocity(note.velocity, velocity);
							if (note.origin)
								for (NoteTiming* timing : {&note.origin->original, &note.origin->quantized})
									timing->velocity = gluedVelocity(timing->velocity, velocity);
						}
						part.notes[note.id] = note;
					}
					gluedIds.insert(newIds.begin(), newIds.end());
					for (const auto& [id, each] : other.controllers)
					{
						Controller controller = each;
						controller.id = project.newId();
						moveWithOrigin(controller, offset);
						followNote(controller, newIds);
						if (each.type == ControllerType::PolyPressure)
							controller.number = static_cast<uint8_t>(each.number + pressureShift(other, pressed, each));
						part.controllers[controller.id] = std::move(controller);
					}
				}
				// Those moved with a note that a split had put into another part.
				for (auto& [id, controller] : part.controllers)
					followNote(controller, gluedIds);
				part.length = end - part.position.value;
			}
			for (size_t i = 1; i < items.size(); ++i)
				removeItem(project, items[i], first.id(), context);
			announce(project, context, first, "changed");
			return {{"event", first.id()}};
		}

		Json setEvents(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<Item> items = itemsFrom(project, parameters, false);
			const bool recolor = parameters.contains("color");
			const bool ownColor = recolor && parameters.at("color").is_string(); // null: their track's
			const std::string color = ownColor ? parameters.at("color").get<std::string>() : std::string();
			require(!ownColor || isColor(color), "color must be #rrggbb");
			const bool rename = parameters.contains("name");
			for (const Item& item : items)
				if (item.video != nullptr)
				{
					require(!parameters.contains("mute"), "video events can't be muted");
					require(!rename, "video events have no name of their own");
					require(!recolor, "video events can't be colored");
					require(!parameters.contains("lane"), "video events have no lanes");
					require(!parameters.contains("invertPhase"), "video events can't be inverted in phase");
				}
			// A lock keeps them on their lane too (reference manual p. 276), unless they are unlocked with it; events
			// the same call locks aren't locked yet.
			if (const auto lane = parameters.find("lane"); lane != parameters.end())
				for (const Item& item : items)
					require(item.lane() == lane->get<int>() || !item.locked(project) || !parameters.value("lock", true),
						"event " + std::to_string(item.id()) + " is locked");
			for (const Item& item : items)
			{
				if (item.video != nullptr)
				{
					item.video->lock = parameters.value("lock", item.video->lock);
					announce(project, context, item, "changed");
					continue;
				}
				if (rename)
					item.name() = parameters.at("name").get<std::string>();
				item.mute() = parameters.value("mute", item.mute());
				item.lock() = parameters.value("lock", item.lock());
				item.lane() = parameters.value("lane", item.lane());
				// Only audio events have a phase: parts and MIDI parts keep the one they have (p. 276).
				if (item.audio != nullptr)
					item.audio->invertPhase = parameters.value("invertPhase", item.audio->invertPhase);
				if (recolor)
					item.color() = color;
				announce(project, context, item, "changed");
			}
			if (!color.empty())
				project.lastAppliedColor = color;
			return {{"events", idsOf(items)}};
		}

		Json removeCommand(Project& project, CommandContext& context)
		{
			for (const Item& item : itemsFrom(project, context.parameters(), true))
				removeItem(project, item, 0, context);
			return Json::object();
		}

		Json toRealCopy(Project& project, CommandContext& context)
		{
			const std::vector<Item> items = itemsFrom(project, context.parameters(), false);
			for (const Item& item : items)
			{
				if (item.video != nullptr)
					continue; // a video event has no shared copy
				// An audio event, or each of an audio part's, gets a clip of its own (reference manual p. 272), as
				// the pool's new version.
				std::vector<AudioEvent*> events;
				if (item.audio != nullptr)
				{
					events.push_back(item.audio);
				}
				else if (item.audioPart != nullptr)
				{
					item.audioPart->shared = 0;
					events = eventsIn(project, item.id());
				}
				else
				{
					detach(project, *item.part);
				}
				for (AudioEvent* event : events)
				{
					Clip clip = project.clips.at(event->clip);
					clip.id = project.newId();
					project.clips[clip.id] = clip;
					context.emit("clip.added", {{"clip", toJson(project, clip)}});
					event->clip = clip.id;
				}
				announce(project, context, item, "changed");
			}
			return {{"events", idsOf(items)}};
		}

		// Events to Part (reference manual p. 250): audio events go into a new audio part on their track, from the
		// first start to the last end; events on several tracks make a part on each.
		Json eventsToPart(Project& project, CommandContext& context)
		{
			std::map<ObjectId, std::vector<Item>> byTrack;
			for (const Item& item : itemsFrom(project, context.parameters(), true))
			{
				require(item.audio != nullptr && item.audio->part == 0,
					"event " + std::to_string(item.id()) + " isn't an audio event outside a part");
				byTrack[item.track()].push_back(item);
			}
			Json parts = Json::array();
			for (auto& [track, events] : byTrack)
			{
				std::sort(events.begin(), events.end(), [&project](const Item& a, const Item& b)
					{ return samples(project, a.position()) < samples(project, b.position()); });
				parts.push_back(glueIntoPart(project, events, context).at("event"));
			}
			return {{"events", parts}};
		}

		// Dissolve Part (reference manual p. 250): an audio part's events become events of their own on its track, cut
		// at its edges so that they play as they did, muted if it was; those it hid entirely go.
		Json dissolveParts(Project& project, CommandContext& context)
		{
			Json events = Json::array();
			for (const Item& item : itemsFrom(project, context.parameters(), true))
			{
				require(item.audioPart != nullptr, "event " + std::to_string(item.id()) + " isn't an audio part");
				const time::Samples start = samples(project, item.position());
				const time::Samples end = samples(project, endOf(project, item));
				for (AudioEvent* event : eventsIn(project, item.id()))
				{
					const ObjectId original = event->id;
					Item kept = audioItem(*event);
					if (const Item right = splitAt(project, kept, start, false, context))
					{
						removeItem(project, kept, right.id(), context);
						kept = right;
					}
					if (const Item right = splitAt(project, kept, end, false, context))
						removeItem(project, right, 0, context);
					const EventSpan span = eventSpan(project, *kept.audio);
					if (span.end <= start || span.start >= end)
					{
						removeItem(project, kept, 0, context);
						continue;
					}
					kept.audio->part = 0;
					kept.audio->group = item.audioPart->group;
					kept.audio->mute = kept.audio->mute || item.audioPart->mute;
					announce(project, context, kept, kept.id() == original ? "changed" : "added");
					events.push_back(kept.id());
				}
				const ObjectId part = item.id();
				project.audioParts.erase(part);
				context.emit("audioPart.removed", {{"part", part}});
			}
			return {{"events", events}};
		}

		// Group (reference manual p. 274): the events, and those grouped with them already, are one group from now on.
		Json groupEvents(Project& project, CommandContext& context)
		{
			std::vector<Item> items = itemsFrom(project, context.parameters(), false);
			require(std::none_of(items.begin(), items.end(), [](const Item& item) { return item.video != nullptr; }),
				"video events can't be grouped");
			for (const Item& item : items)
				require(item.audio == nullptr || item.audio->part == 0,
					"event " + std::to_string(item.id()) + " is in an audio part: group the part");
			const std::vector<Item> mates = groupMates(project, items, true);
			items.insert(items.end(), mates.begin(), mates.end());
			require(items.size() > 1, "a group needs at least two events");
			const ObjectId group = project.newId();
			for (const Item& item : items)
			{
				item.group() = group;
				announce(project, context, item, "changed");
			}
			return {{"group", group}, {"events", idsOf(items)}};
		}

		// Ungroup: the groups the events are in are no more.
		Json ungroupEvents(Project& project, CommandContext& context)
		{
			std::vector<Item> items = itemsFrom(project, context.parameters(), false);
			require(std::none_of(items.begin(), items.end(), [](const Item& item) { return item.video != nullptr; }),
				"video events can't be grouped");
			const std::vector<Item> mates = groupMates(project, items, true);
			items.insert(items.end(), mates.begin(), mates.end());
			items.erase(std::remove_if(items.begin(), items.end(), [](const Item& item) { return item.group() == 0; }),
				items.end());
			require(!items.empty(), "the events aren't grouped");
			for (const Item& item : items)
			{
				item.group() = 0;
				announce(project, context, item, "changed");
			}
			return {{"events", idsOf(items)}};
		}

		// What the info line shows of an event or part (reference manual p. 72): where it is in project samples and
		// in ticks, whatever the track's time base.
		Json eventInfo(Project& project, CommandContext& context)
		{
			Json result = Json::array();
			for (const Item& item : itemsFrom(project, context.parameters(), false))
			{
				if (item.video != nullptr)
				{
					const time::Samples start = samples(project, item.position());
					const time::Samples end = samples(project, endOf(project, item));
					const auto media = project.media.find(item.video->media);
					const std::string name = media == project.media.end()
						? std::string()
						: std::filesystem::u8path(media->second.path).filename().u8string();
					result.push_back({{"id", item.id()}, {"kind", "video"}, {"track", item.track()}, {"name", name},
						{"start", start}, {"end", end}, {"length", end - start},
						{"startTicks", ticks(project, item.position())},
						{"endTicks", ticks(project, endOf(project, item))}, {"mute", false}, {"lock", item.video->lock},
						{"lane", 0}, {"shared", 0}, {"group", 0}, {"invertPhase", false}, {"color", nullptr}});
					continue;
				}
				const time::Position end = endOf(project, item);
				const bool audio = item.audio != nullptr;
				const bool audioPart = item.audioPart != nullptr;
				const time::Samples start = samples(project, item.position());
				std::string kind = "midi";
				std::string name;
				ObjectId shared = 0;
				if (audio)
				{
					kind = "audio";
					name = item.audio->name.empty() ? project.clips.at(item.audio->clip).name : item.audio->name;
				}
				else if (audioPart)
				{
					kind = "audioPart";
					name = item.audioPart->name;
					shared = item.audioPart->shared;
				}
				else
				{
					name = item.part->name;
					shared = item.part->shared;
				}
				Json info = {{"id", item.id()}, {"kind", kind}, {"track", item.track()}, {"name", name},
					{"start", start}, {"end", samples(project, end)}, {"length", samples(project, end) - start},
					{"startTicks", ticks(project, item.position())}, {"endTicks", ticks(project, end)},
					{"mute", item.mute()}, {"lock", item.lock()}, {"lane", item.lane()}, {"shared", shared},
					{"group", item.group()}, {"invertPhase", item.audio != nullptr && item.audio->invertPhase},
					{"color", item.color().empty() ? Json() : Json(item.color())}};
				result.push_back(std::move(info));
			}
			return {{"events", std::move(result)}};
		}

		// Snap Point to Cursor (reference manual p. 105): audio events snap at position, which must be inside them.
		Json setSnapPoints(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<Item> items = itemsFrom(project, parameters, false);
			const time::Samples at = parameters.contains("position")
				? parameters.at("position").get<time::Samples>()
				: context.call("transport.get").at("position").get<time::Samples>();
			for (const Item& item : items)
			{
				require(item.audio != nullptr, "only audio events have snap points");
				const EventSpan span = eventSpan(project, *item.audio);
				require(
					at >= span.start && at < span.end, "the position isn't inside event " + std::to_string(item.id()));
				item.audio->snapPoint = item.audio->offset +
					std::llround(eventFrames(project, *item.audio, static_cast<double>(at - span.start)));
				announce(project, context, item, "changed");
			}
			return {{"events", idsOf(items)}};
		}

		// Shuffle (reference manual p. 106): the events, one after the other on a track, go to where position puts
		// them among the events that adjoin them, which close up and make room, so the row keeps its start and has
		// no gaps.
		Json shuffleEvents(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<Item> moved = itemsFrom(project, parameters, true);
			require(std::none_of(moved.begin(), moved.end(), [](const Item& item) { return item.video != nullptr; }),
				"video events can't be shuffled");
			const ObjectId track = moved[0].track();
			require(
				std::all_of(moved.begin(), moved.end(), [track](const Item& item) { return item.track() == track; }),
				"shuffled events must be on one track");
			const bool musical = project.trackById.at(track).timeBase == time::TimeBase::Musical;
			// The track's events by start.
			std::vector<Item> row;
			for (auto& [id, event] : project.audioEvents)
				if (event.track == track && event.part == 0)
					row.push_back(audioItem(event));
			for (auto& [id, part] : project.audioParts)
				if (part.track == track)
					row.push_back(audioPartItem(part));
			for (auto& [id, part] : project.midiParts)
				if (part.track == track)
					row.push_back({nullptr, &part});
			std::sort(row.begin(), row.end(), [&project, musical](const Item& a, const Item& b)
				{ return inUnit(project, a.position(), musical) < inUnit(project, b.position(), musical); });
			const auto isMoved = [&moved](const Item& item)
			{ return std::any_of(moved.begin(), moved.end(), [&item](const Item& m) { return m.id() == item.id(); }); };
			size_t first = row.size();
			size_t last = 0;
			for (size_t i = 0; i < row.size(); ++i)
				if (isMoved(row[i]))
				{
					first = std::min(first, i);
					last = i;
				}
			const auto adjoin = [&project](const Item& before, const Item& after)
			{
				return !before.locked(project) && !after.locked(project) &&
					std::abs(samples(project, endOf(project, before)) - samples(project, after.position())) <= 1;
			};
			for (size_t i = first; i < last; ++i)
				require(isMoved(row[i + 1]) && adjoin(row[i], row[i + 1]), "shuffled events must adjoin each other");
			// The row of adjoining events around them.
			while (first > 0 && adjoin(row[first - 1], row[first]))
				--first;
			while (last + 1 < row.size() && adjoin(row[last], row[last + 1]))
				++last;
			const int64_t rowStart = inUnit(project, row[first].position(), musical);
			const int64_t at =
				inUnit(project, {time::TimeBase::Linear, parameters.at("position").get<time::Samples>()}, musical);
			// An item's length in the unit when it starts at x. Audio events keep their length in samples, so on a
			// musical track their length in ticks depends on where they start (#414).
			const auto length = [&project, musical](const Item& item, int64_t x)
			{
				if (item.audio == nullptr || !musical)
					return inUnit(project, endOf(project, item), musical) - inUnit(project, item.position(), musical);
				const EventSpan span = eventSpan(project, *item.audio);
				const time::Samples end = samples(project, {time::TimeBase::Musical, x}) + (span.end - span.start);
				return ticks(project, {time::TimeBase::Linear, end}) - x;
			};
			// The others close up; the moved events go after each one whose middle they start past. An empty slot
			// stands for them.
			std::vector<Item> order;
			std::vector<Item> block;
			int64_t x = rowStart;
			bool placed = false;
			for (size_t i = first; i <= last; ++i)
			{
				if (isMoved(row[i]))
				{
					block.push_back(row[i]);
					continue;
				}
				const int64_t size = length(row[i], x);
				if (!placed && at < x + (size / 2))
				{
					order.emplace_back();
					placed = true;
				}
				order.push_back(row[i]);
				x += size;
			}
			if (!placed)
				order.emplace_back();
			x = rowStart;
			for (const Item& slot : order)
				for (const Item& item : slot ? std::vector<Item>{slot} : block)
				{
					const int64_t delta = x - inUnit(project, item.position(), musical);
					x += length(item, x);
					if (delta == 0)
						continue;
					place(project, item, {delta, musical}, track);
					announce(project, context, item, "changed");
				}
			return {{"events", idsOf(moved)}};
		}

		// Range editing (#88, reference manual pp. 285-294): the range.* commands edit what lies between two positions
		// on some tracks, cutting the events and parts at its edges. Locked events stay as they are.

		struct Range
		{
			time::Samples start = 0;
			time::Samples end = 0;
			std::vector<ObjectId> tracks; // from top to bottom
			bool splitNotes = false;
			std::vector<ObjectId> busses; // the input and output busses, whose automation it takes (#2761)
		};

		// The ids of the project's input and output busses, in its order.
		std::vector<ObjectId> busIds(const Project& project)
		{
			std::vector<ObjectId> ids;
			ids.reserve(project.busses.size());
			for (const Bus& bus : project.busses)
				ids.push_back(bus.id);
			return ids;
		}

		// The tracks and busses a command names in tracks (default every one), as rangeFrom has them.
		void takeTracks(const Project& project, const Json& parameters, Range& range)
		{
			range.tracks = project.trackOrder();
			range.busses = busIds(project);
			if (parameters.contains("tracks"))
			{
				auto named = parameters.at("tracks").get<std::set<ObjectId>>();
				const auto notNamed = [&named](ObjectId id) { return named.count(id) == 0; };
				range.busses.erase(
					std::remove_if(range.busses.begin(), range.busses.end(), notNamed), range.busses.end());
				for (const ObjectId bus : range.busses)
					named.erase(bus);
				for (const ObjectId id : named)
					require(project.trackById.count(id) != 0, "no track " + std::to_string(id));
				for (std::vector<ObjectId> visit(named.begin(), named.end()); !visit.empty();)
				{
					const std::vector<ObjectId> children = project.trackById.at(visit.back()).children;
					visit.pop_back();
					for (const ObjectId child : children)
						if (named.insert(child).second)
							visit.push_back(child);
				}
				range.tracks.erase(
					std::remove_if(range.tracks.begin(), range.tracks.end(), notNamed), range.tracks.end());
			}
		}

		// The range a command names: start and end (default the locators) on tracks (default every track). A folder
		// track brings the tracks inside it, whose events its lane shows folded (reference manual p. 251). Busses count
		// as tracks, with their automation only (#2761). An end past the largest project position means up to it, so
		// that after can double the edges without overflowing.
		Range rangeFrom(const Project& project, CommandContext& context, bool needsLength)
		{
			const Json& parameters = context.parameters();
			Range range;
			std::tie(range.start, range.end) = startAndEnd(context);
			require(range.start >= 0 && range.end >= range.start,
				"the range must start at or after 0 and not end before its start");
			require(range.start <= time::g_maxPosition,
				"the range must start at or before " + std::to_string(time::g_maxPosition));
			range.end = std::min(range.end, time::g_maxPosition);
			require(!needsLength || range.end > range.start, "the range is empty");
			takeTracks(project, parameters, range);
			range.splitNotes = parameters.value("splitNotes", false);
			return range;
		}

		// event.locateNext and event.locatePrevious.
		Json locateEvent(Project& project, CommandContext& context, bool next)
		{
			const auto tracks = context.parameters().at("tracks").get<std::vector<ObjectId>>();
			for (const ObjectId track : tracks)
				require(project.trackById.count(track) != 0, "no track " + std::to_string(track));
			const auto cursor = context.call("transport.get").at("position").get<time::Samples>();
			std::optional<std::pair<time::Samples, ObjectId>> target;
			for (const Item& item : itemsOn(project, tracks, true))
				for (const time::Position& edge : {item.position(), endOf(project, item)})
				{
					// An event may end past the largest position, where the cursor can't go.
					const time::Samples at = std::min(samples(project, edge), time::g_maxPosition);
					if (next ? at > cursor && (!target || at < target->first)
							 : at < cursor && (!target || at > target->first))
						target = std::make_pair(at, item.id());
				}
			if (!target)
				return {{"event", nullptr}, {"position", cursor}};
			context.call("transport.locate", {{"position", target->first}});
			return {{"event", target->second}, {"position", target->first}};
		}

		// A position in project samples in a time base, to compare with positions there.
		int64_t inBase(const Project& project, time::Samples at, time::TimeBase base)
		{
			return rebased(project, {time::TimeBase::Linear, at}, base).value;
		}

		// A range edit that cuts a MIDI part starts the piece after the cut with the value each controller curve has
		// there, so that the curves outside the range stay as they were (reference manual p. 288): the value of the
		// curve's last event before the cut, unless the piece has an event of that curve at its start. Program changes,
		// SysEx and articulations aren't curves.
		void continueControllers(Project& project, const MidiPart& before, MidiPart& after)
		{
			const auto curve = [](const Controller& controller) -> std::optional<std::tuple<ControllerType, int, int>>
			{
				if (controller.type == ControllerType::Control || controller.type == ControllerType::PolyPressure)
					return std::make_tuple(controller.type, int{controller.channel}, int{controller.number});
				if (controller.type == ControllerType::PitchBend || controller.type == ControllerType::ChannelPressure)
					return std::make_tuple(controller.type, int{controller.channel}, 0);
				return std::nullopt;
			};
			std::map<std::tuple<ControllerType, int, int>, const Controller*> last;
			for (const auto& [id, controller] : before.controllers)
				if (const auto key = curve(controller))
				{
					const Controller*& found = last[*key];
					if (found == nullptr || found->position <= controller.position)
						found = &controller;
				}
			for (const auto& [id, controller] : after.controllers)
				if (const auto key = curve(controller); key && controller.position == 0)
					last.erase(*key);
			for (const auto& [key, controller] : last)
			{
				Controller added = *controller;
				added.id = project.newId();
				added.position = 0;
				added.quantizeOrigin.reset(); // a new event, which quantizing hasn't moved
				after.controllers[added.id] = std::move(added);
			}
		}

		// Splits the events and parts on the tracks at a position; returns the pieces after it. A MIDI part's piece
		// after the cut goes on with its controller curves (continueControllers).
		std::vector<Item> splitTracks(Project& project, const std::vector<ObjectId>& tracks, time::Samples at,
			bool splitNotes, bool locked, CommandContext& context, bool videos = true)
		{
			std::vector<Item> added;
			for (const Item& item : itemsOn(project, tracks, locked, videos))
				if (const Item right = splitAt(project, item, at, splitNotes, context))
				{
					if (right.part != nullptr)
						continueControllers(project, *item.part, *right.part);
					announce(project, context, item, "changed");
					announce(project, context, right, "added");
					added.push_back(right);
				}
			return added;
		}

		// Whether an event or part lies after a position it was split at: whether its middle lies at or after it. Not
		// by its start: a cut in a clip at another sample rate than the project's lands up to half a clip frame off,
		// and an event less than that past the position isn't cut at all.
		bool after(const Project& project, const Item& item, time::Samples at)
		{
			const time::TimeBase base = item.position().base;
			return item.position().value + endOf(project, item).value >= 2 * inBase(project, at, base);
		}

		// The events and parts on the tracks that lie within from and to, once both are split there.
		std::vector<Item> within(Project& project, const std::vector<ObjectId>& tracks, time::Samples from,
			time::Samples to, bool locked, bool videos = true)
		{
			std::vector<Item> items;
			for (const Item& item : itemsOn(project, tracks, locked, videos))
				if (after(project, item, from) && !after(project, item, to))
					items.push_back(item);
			return items;
		}

		// A stretch of time as each time base measures it: samples on linear tracks, ticks on musical ones, so that
		// what moves on a musical track moves exactly by beats.
		struct Gap
		{
			time::Samples samples = 0;
			time::Ticks ticks = 0;

			int64_t in(time::TimeBase base) const { return base == time::TimeBase::Musical ? ticks : samples; }
			Shift shift(time::TimeBase base, int64_t sign) const
			{
				return {sign * in(base), base == time::TimeBase::Musical};
			}
		};

		Gap gapOf(const Project& project, time::Samples from, time::Samples to)
		{
			return {to - from,
				ticks(project, {time::TimeBase::Linear, to}) - ticks(project, {time::TimeBase::Linear, from})};
		}

		// The earliest tick an event or part on a musical track starts at, as a shift in ticks moves it: its own start,
		// or that of an event of an audio part that starts in the part's start sample before it, as a part cut in the
		// sample one of its events starts in, before the cut's tick, keeps that event whole after the cut. Not an event
		// that resizing the part's start hid before it, which can lie bars before it: an edit that would move that one
		// before the project start is refused, as the part's own start would be. None on a linear track. The events'
		// ticks come from earliestInParts.
		std::optional<time::Ticks> earliestTick(const Item& item, const std::map<ObjectId, time::Ticks>& inParts)
		{
			if (item.position().base != time::TimeBase::Musical)
				return std::nullopt;
			time::Ticks earliest = item.position().value;
			if (item.audioPart != nullptr)
				if (const auto found = inParts.find(item.audioPart->id); found != inParts.end())
					earliest = std::min(earliest, found->second);
			return earliest;
		}

		// For each audio part on a musical track among items, the earliest tick that one of its events starts at in
		// the part's start sample (earliestTick): in one pass over the project's audio events, not one for each part,
		// so that a range edit doesn't cost its parts times the project's audio events (#1785).
		std::map<ObjectId, time::Ticks> earliestInParts(const Project& project, const std::vector<Item>& items)
		{
			std::map<ObjectId, time::Samples> starts;
			for (const Item& item : items)
				if (item.audioPart != nullptr && item.position().base == time::TimeBase::Musical)
					starts[item.audioPart->id] = samples(project, item.position());
			std::map<ObjectId, time::Ticks> earliest;
			if (starts.empty())
				return earliest;
			for (const auto& [id, event] : project.audioEvents)
			{
				const auto start = starts.find(event.part);
				if (start == starts.end() || event.position.base != time::TimeBase::Musical ||
					samples(project, event.position) != start->second)
					continue;
				const auto known = earliest.find(event.part);
				if (known == earliest.end())
					earliest[event.part] = event.position.value;
				else
					known->second = std::min(known->second, event.position.value);
			}
			return earliest;
		}

		// The gap by which the items of a range that starts at from (ticks) land in a range that starts at at (project
		// samples): gap, the one between the two, unless an item on a musical track starts where the range starts in
		// samples and the gap doesn't put the first of those in ticks in at's sample. Then every musical item, on every
		// track, goes by the ticks that put that first one at at exactly, so that all of them keep their distances in
		// ticks, also across tracks: by the gap, as from and at are rounded to ticks apart and the item's start in
		// ticks lies up to half a sample from the range's, it could land a sample off at (#1261). Where the gap already
		// lands it in at's sample, the gap stays: pasted where it was copied, a part on a bar keeps the bar's tick
		// (#1331). Not at 0, the project's start, which is tick 0 exactly: there the gap could put it before tick 0 or
		// after it, and it lands on tick 0. The automation that lands with the items moves by the same gap, also where
		// it starts before the first of them, at a point that the range's start edge takes from its sample or at the
		// edge's own tick (automationEdge): at position 0 what of it would land before tick 0 lands on tick 0
		// (pasteAutomation), so that a part on a bar lands on tick 0 as without automation (#1646). And no event lands
		// before tick 0 where one lies before the first: pasted at another tempo than it was copied at, where it no
		// longer lies in the start sample, a clip at a lower sample rate that a cut at the start doesn't cut, or an
		// event of an audio part cut in the sample it starts in, before the piece (earliestTick). Then the earliest of
		// them lands on tick 0. At a tick (positionTicks) the first of them lands on that tick, and without one on a
		// musical track everything there moves by the ticks from the range's start tick to it (#1785), so that a part
		// on a bar dragged to another bar lands on that bar's own tick.
		Gap landing(const Project& project, const std::vector<Item>& items, Gap gap, time::Ticks from, time::Samples at,
			const std::optional<time::Ticks>& tick)
		{
			const time::Samples start = samples(project, {time::TimeBase::Musical, from});
			std::optional<time::Ticks> first;
			std::optional<time::Ticks> earliest;
			const std::map<ObjectId, time::Ticks> inParts = earliestInParts(project, items);
			for (const Item& item : items)
			{
				const time::Position& position = item.position();
				if (position.base == time::TimeBase::Musical && samples(project, position) == start)
					first = std::min(first.value_or(position.value), position.value);
				if (const std::optional<time::Ticks> own = earliestTick(item, inParts))
					earliest = std::min(earliest.value_or(*own), *own);
			}
			if (tick)
				gap.ticks = *tick - first.value_or(from);
			else if (first && (at == 0 || samples(project, {time::TimeBase::Musical, *first + gap.ticks}) != at))
				gap.ticks = ticks(project, {time::TimeBase::Linear, at}) - *first;
			if (earliest && *earliest + gap.ticks < 0)
				gap.ticks = -*earliest;
			return gap;
		}

		// Moves the unlocked events and parts on the tracks that lie after a position they were split at by a gap, with
		// sign 1 later, with -1 earlier.
		void moveFrom(Project& project, const std::vector<ObjectId>& tracks, time::Samples at, const Gap& gap,
			int64_t sign, CommandContext& context)
		{
			for (const Item& item : itemsOn(project, tracks, false))
				if (after(project, item, at))
				{
					place(project, item, gap.shift(item.position().base, sign), item.track());
					announce(project, context, item, "changed");
				}
		}

		// Automation in ranges. A lane's positions are in its track's time base, a bus's in ticks.

		// Whether a lane is on one of a range's tracks or busses.
		bool inRange(const Range& range, const AutomationLane& lane)
		{
			return contains(lane.bus != 0 ? range.busses : range.tracks, automationOwner(lane));
		}

		// Whose lanes an automation function takes: the tracks and busses named in tracks (ids), default every one, the
		// tracks in the project's order and then the busses (#2761).
		std::vector<ObjectId> automationOwners(const Project& project, const Json& parameters)
		{
			std::vector<ObjectId> owners = project.trackOrder();
			const std::vector<ObjectId> busses = busIds(project);
			owners.insert(owners.end(), busses.begin(), busses.end());
			if (!parameters.contains("tracks"))
				return owners;
			const auto named = parameters.at("tracks").get<std::set<ObjectId>>();
			for (const ObjectId id : named)
				require(contains(owners, id), "no track " + std::to_string(id));
			owners.erase(
				std::remove_if(owners.begin(), owners.end(), [&named](ObjectId id) { return named.count(id) == 0; }),
				owners.end());
			return owners;
		}

		// Whether a lane's values are decibels that play as a linear gain: the fader's volume, a send's level and the
		// strip's pre gain (playedPoints plays all three as gains, and so does automationvalues.cpp).
		bool playsAsGain(const AutomationTarget& target)
		{
			return target.type == AutomationTargetType::Volume || target.type == AutomationTargetType::SendLevel ||
				(target.type == AutomationTargetType::Strip && target.parameter == StripParameter::PreGain);
		}

		// A lane point's value as it plays: a gain lane's decibels as the linear gain.
		double playedValue(const AutomationTarget& target, double value)
		{
			if (target.type == AutomationTargetType::Volume || target.type == AutomationTargetType::SendLevel)
				return volumeGain(value);
			if (target.type == AutomationTargetType::Strip && target.parameter == StripParameter::PreGain)
				return dsp::dbToGain(value);
			return value;
		}

		// The decibels a gain lane's played value stands for, as its points keep them.
		double storedValue(const AutomationTarget& target, double played)
		{
			if (target.type == AutomationTargetType::Strip && target.parameter == StripParameter::PreGain)
			{
				const processors::ParameterInfo* info = findStripParameter(StripParameter::PreGain);
				return std::clamp(dsp::gainToDb(played), info->minimum, info->maximum);
			}
			return played <= 0.0 ? g_minChannelVolume : std::max(g_minChannelVolume, 20.0 * std::log10(played));
		}

		// A lane's curve as it plays (engine/audio/automation.h): sorted by position, gain lanes as gains.
		std::vector<RenderAutomationPoint> curveOf(const AutomationLane& lane)
		{
			std::vector<RenderAutomationPoint> points;
			points.reserve(lane.points.size());
			for (const auto& [id, point] : lane.points)
				points.push_back(
					{point.position.value, playedValue(lane.target, point.value), point.shape, point.curve});
			std::stable_sort(points.begin(), points.end(),
				[](const RenderAutomationPoint& a, const RenderAutomationPoint& b) { return a.position < b.position; });
			return points;
		}

		// The curve's value at a position: the one it arrives with from the left, or the one it goes on with.
		double valueAt(const AutomationLane& lane, int64_t at, bool fromLeft)
		{
			std::vector<RenderAutomationPoint> points = curveOf(lane);
			if (fromLeft)
			{
				const auto next = std::lower_bound(points.begin(), points.end(), at,
					[](const RenderAutomationPoint& point, int64_t position) { return point.position < position; });
				points.erase(next == points.end() ? next : std::next(next), points.end());
			}
			const double value = automationValue(points, at);
			return playsAsGain(lane.target) ? storedValue(lane.target, value) : value;
		}

		// The first point after a position.
		std::optional<AutomationPoint> afterPoint(const AutomationLane& lane, int64_t at)
		{
			std::optional<AutomationPoint> found;
			for (const auto& [id, point] : lane.points)
				if (point.position.value > at && (!found || point.position.value < found->position.value))
					found = point;
			return found;
		}

		// The curve a point keeps when its segment is cut to kept of its whole length: the part from a to b of a
		// segment, as fractions of it, is the same bend with curve * (b - a) (cutVolumeCurve cuts events' volume
		// curves this way).
		double cutCurve(double curve, int64_t kept, int64_t whole)
		{
			return whole > 0 ? curve * static_cast<double>(kept) / static_cast<double>(whole) : curve;
		}

		// The point that shapes the curve at a position: the last one before it, or with atToo at it.
		std::optional<AutomationPoint> shapingPoint(const AutomationLane& lane, int64_t at, bool atToo)
		{
			std::optional<AutomationPoint> found;
			for (const auto& [id, point] : lane.points)
				if ((point.position.value < at || (atToo && point.position.value == at)) &&
					(!found || point.position.value >= found->position.value))
					found = point;
			return found;
		}

		// A point without an id, shaped like shape, or else a step.
		AutomationPoint makePoint(time::TimeBase base, int64_t at, double value,
			const std::optional<AutomationPoint>& shape, bool terminator = false)
		{
			AutomationPoint point;
			point.position = {base, at};
			point.value = value;
			point.shape = shape ? shape->shape : AutomationShape::Step;
			point.curve = shape ? shape->curve : 0.0;
			point.terminator = terminator;
			return point;
		}

		void addPoint(Project& project, AutomationLane& lane, AutomationPoint point)
		{
			point.id = project.newId();
			lane.points[point.id] = point;
		}

		// Whether a lane has a point from from up to before to.
		bool anyPoint(const AutomationLane& lane, int64_t from, int64_t to)
		{
			return std::any_of(lane.points.begin(), lane.points.end(), [from, to](const auto& entry)
				{ return entry.second.position.value >= from && entry.second.position.value < to; });
		}

		// Whether a lane has no curve at a position, a gap (reference manual p. 881): from a terminator up to the next
		// point, and with virgin territory before the first and after the last point. fromLeft: where the curve
		// arrives there from, else where it goes on from there. An edge of an edit in a gap gets no point with a value.
		bool inGap(const Project& project, const AutomationLane& lane, int64_t at, bool fromLeft)
		{
			const std::optional<AutomationPoint> point = shapingPoint(lane, at, !fromLeft);
			if (!point)
				return project.virginTerritory;
			return point->terminator ||
				(project.virginTerritory &&
					!anyPoint(lane, fromLeft ? at : at + 1, std::numeric_limits<int64_t>::max()));
		}

		// Takes the automation between from and to out of a lane and keeps the curve outside: the value it arrives
		// at from with holds up to to, where the curve goes on. With virgin territory the range becomes a gap instead
		// (reference manual p. 881): the point at from is a terminator. Closing the gap moves the points after it back
		// instead, by length (to - from, unless an edge lies at a point in its sample, automationEdge) as the events
		// after it move, to a joint where the curve after it goes on, so that they stay with their events. With the end
		// edge on a point in its sample, the joint can lie up to half a sample, in ticks at the end's tempo, before
		// from, past points that stay before the range: those move onto the joint, in their order and ahead of the
		// curve that goes on there, so that a terminator's gap doesn't swallow what comes after the range and nothing
		// passes what stays (#1646). Not before the project's start: Delete Time closes by less there (closing). Points
		// at to make way for one that has their value and shape. Edges in gaps stay in them. A range without points in
		// it is automation too where the curve goes across it, between two points outside a gap. The edges cut two
		// segments short, and their bends stay as they play over what remains of them, on both sides (#3065).
		void cutAutomation(Project& project, AutomationLane& lane, int64_t from, int64_t to, bool close, int64_t length,
			CommandContext& context)
		{
			constexpr int64_t endless = std::numeric_limits<int64_t>::max();
			const bool across = anyPoint(lane, std::numeric_limits<int64_t>::min(), from) &&
				anyPoint(lane, to, endless) && !inGap(project, lane, from, true);
			if (!anyPoint(lane, from, close ? endless : to) && !across)
				return;
			const time::TimeBase base = automationTimeBase(project, lane);
			const double left = valueAt(lane, from, true);
			const double right = valueAt(lane, to, false);
			const std::optional<AutomationPoint> shape = shapingPoint(lane, to, true);
			const bool leftGap = inGap(project, lane, from, true);
			const bool rightGap = inGap(project, lane, to, false);
			const int64_t joint = close ? std::max<int64_t>(to - length, 0) : to;
			// The segments the edges cut short, to keep their bends over what remains of them: the last point before
			// the left edge, whose segment now ends there, and the point at or before the right edge, whose segment
			// the new point at the joint goes on with.
			const int64_t leftEdge = close ? std::min(from, joint) : from;
			const std::optional<AutomationPoint> beforeLeft = shapingPoint(lane, leftEdge, false);
			const std::optional<AutomationPoint> segmentEnd =
				beforeLeft ? afterPoint(lane, beforeLeft->position.value) : std::nullopt;
			double leftCurve = 0.0;
			if (beforeLeft && segmentEnd)
				leftCurve = cutCurve(beforeLeft->curve, leftEdge - beforeLeft->position.value,
					segmentEnd->position.value - beforeLeft->position.value);
			double rightCurve = shape ? shape->curve : 0.0;
			if (shape)
				if (const std::optional<AutomationPoint> after = afterPoint(lane, to))
					rightCurve = cutCurve(
						shape->curve, after->position.value - to, after->position.value - shape->position.value);
			std::vector<AutomationPoint> onJoint; // the points that stay before from but lie after the joint
			for (auto point = lane.points.begin(); point != lane.points.end();)
			{
				int64_t& at = point->second.position.value;
				const bool past = close && at < from && at > joint;
				if (past)
					onJoint.push_back(point->second);
				if ((at >= from && at <= to) || past)
				{
					point = lane.points.erase(point);
					continue;
				}
				if (close && at > to)
					at -= to - joint;
				++point;
			}
			if (beforeLeft && segmentEnd)
				lane.points.at(beforeLeft->id).curve = leftCurve;
			// With new ids, as a lane plays the points on one position in the order of their ids: after those that lie
			// there already and before the joint's own.
			std::stable_sort(onJoint.begin(), onJoint.end(),
				[](const AutomationPoint& a, const AutomationPoint& b) { return a.position.value < b.position.value; });
			for (AutomationPoint& point : onJoint)
			{
				point.position.value = joint;
				addPoint(project, lane, point);
			}
			if (!leftGap)
				addPoint(project, lane,
					makePoint(base, leftEdge, left, std::nullopt, close ? rightGap : project.virginTerritory));
			if (!rightGap)
			{
				AutomationPoint point = makePoint(base, joint, right, shape);
				point.curve = rightCurve;
				addPoint(project, lane, point);
			}
			else if (!leftGap && !close && !project.virginTerritory)
			{
				addPoint(project, lane, makePoint(base, to, left, std::nullopt, true)); // the held value ends there
			}
			context.emit("automationLane.changed", {{"lane", toJson(lane)}});
		}

		// Makes room of a length at a position in a lane: the value the curve arrives there with holds over it, then
		// the curve goes on. In a gap the gap goes on over it. The silence cuts the segment at the position in
		// two, and both halves keep their bends as they play (#3065).
		void openAutomation(Project& project, AutomationLane& lane, int64_t at, int64_t length, CommandContext& context)
		{
			if (!anyPoint(lane, at, std::numeric_limits<int64_t>::max()))
				return;
			const time::TimeBase base = automationTimeBase(project, lane);
			const double left = valueAt(lane, at, true);
			const double right = valueAt(lane, at, false);
			const std::optional<AutomationPoint> shape = shapingPoint(lane, at, false);
			const bool pointThere = anyPoint(lane, at, at + 1);
			const bool leftGap = inGap(project, lane, at, true);
			const bool rightGap = inGap(project, lane, at, false);
			// The segment that goes across the position, from the point before it to the one after it: the part before
			// the position stays, the part after it moves later with the points.
			std::optional<ObjectId> before;
			double leftCurve = 0.0;
			double rightCurve = 0.0;
			if (const std::optional<AutomationPoint> start = shapingPoint(lane, at, false))
			{
				if (const std::optional<AutomationPoint> end = afterPoint(lane, start->position.value);
					end && end->position.value > at)
				{
					before = start->id;
					leftCurve =
						cutCurve(start->curve, at - start->position.value, end->position.value - start->position.value);
					rightCurve =
						cutCurve(start->curve, end->position.value - at, end->position.value - start->position.value);
				}
			}
			for (auto& [id, point] : lane.points)
				if (point.position.value >= at)
					point.position.value += length;
			if (before)
				lane.points.at(*before).curve = leftCurve;
			if (!leftGap)
				addPoint(project, lane, makePoint(base, at, left, std::nullopt));
			if (!pointThere && !rightGap)
			{
				AutomationPoint point = makePoint(base, at + length, right, shape);
				point.curve = rightCurve;
				addPoint(project, lane, point);
			}
			context.emit("automationLane.changed", {{"lane", toJson(lane)}});
		}

		// The automation between from and to in a lane, as the clipboard keeps it: the points there, with the curve's
		// values at both edges, and its gaps: edges in gaps are terminators, and with virgin territory the lane's last
		// point is one. The points' ids only keep their order.
		AutomationLane automationWithin(const Project& project, const AutomationLane& lane, int64_t from, int64_t to)
		{
			const time::TimeBase base = automationTimeBase(project, lane);
			const std::optional<AutomationPoint> last = shapingPoint(lane, std::numeric_limits<int64_t>::max(), true);
			std::vector<AutomationPoint> points;
			for (const auto& [id, point] : lane.points)
				if (point.position.value >= from && point.position.value < to)
				{
					points.push_back(point);
					points.back().terminator |= project.virginTerritory && last && last->id == id;
				}
			std::stable_sort(points.begin(), points.end(),
				[](const AutomationPoint& a, const AutomationPoint& b) { return a.position.value < b.position.value; });
			if (!anyPoint(lane, from, from + 1))
				points.insert(points.begin(),
					makePoint(base, from, valueAt(lane, from, false), shapingPoint(lane, from, false),
						inGap(project, lane, from, false)));
			points.push_back(
				makePoint(base, to, valueAt(lane, to, true), std::nullopt, inGap(project, lane, to, true)));
			// A segment the copy cuts short keeps its bend over the part of it in the copy, on both edges and at
			// every point whose next one lies past the range: the part from a to b of a segment is the same bend
			// with curve * (b - a) (#3065).
			for (size_t i = 0; i + 1 < points.size(); ++i)
			{
				const int64_t q = points[i].position.value;
				const int64_t r = points[i + 1].position.value;
				if (r <= q)
					continue;
				const std::optional<AutomationPoint> start = shapingPoint(lane, q, true);
				const std::optional<AutomationPoint> end = start ? afterPoint(lane, q) : std::nullopt;
				if (start && end)
					points[i].curve = cutCurve(start->curve, r - q, end->position.value - start->position.value);
			}
			AutomationLane copy = lane;
			copy.points.clear();
			ObjectId id = 0;
			for (AutomationPoint& point : points)
			{
				point.id = ++id;
				copy.points[id] = point;
			}
			return copy;
		}

		// Pastes copied automation into a lane, moved by shift: it replaces the curve from its first to its last
		// point, and the curve outside stays, with its gaps; a lane without points keeps the static value it had
		// around it (reference manual p. 879). What would land before the project's start lands on it: at position 0
		// the range's automation can start before its first event, which lands on tick 0 (landing). The points keep
		// their order there, so the curve goes on from tick 0 as the last of them shapes it.
		void pasteAutomation(Project& project, AutomationLane& lane, const AutomationLane& copied, const Gap& shift,
			CommandContext& context)
		{
			const time::TimeBase base = automationTimeBase(project, lane);
			const bool levels =
				lane.target.type == AutomationTargetType::Volume || lane.target.type == AutomationTargetType::SendLevel;
			std::vector<AutomationPoint> points;
			for (const auto& [id, each] : copied.points)
			{
				AutomationPoint point = each;
				if (levels) // the maximum volume may be lower than when it was copied (#2956)
					point.value = std::min(point.value, project.maxVolume);
				point.position =
					rebased(project, shifted(project, each.position, shift.shift(each.position.base, 1), false), base);
				points.push_back(point);
			}
			if (points.empty())
				return;
			const auto byPosition = [](const AutomationPoint& a, const AutomationPoint& b)
			{ return a.position.value < b.position.value; };
			const AutomationPoint first = *std::min_element(points.begin(), points.end(), byPosition);
			const AutomationPoint last = *std::max_element(points.begin(), points.end(), byPosition);
			const int64_t from = first.position.value;
			const int64_t to = last.position.value;
			const bool had = !lane.points.empty();
			// A lane without points played the parameter's static value: it still does before and after the paste,
			// in gaps that terminators start (reference manual p. 881), unless virgin territory makes them gaps.
			const bool gaps = !had && !project.virginTerritory;
			const double left = had ? valueAt(lane, from, true) : 0.0;
			const double right = had ? valueAt(lane, to, false) : 0.0;
			const std::optional<AutomationPoint> shape = shapingPoint(lane, to, true);
			const bool leftGap = had && inGap(project, lane, from, true);
			const bool rightGap = had && inGap(project, lane, to, false);
			// The paste cuts the segments at its edges short, and their bends stay as they play over what remains
			// of them: the last point before the pasted range, whose segment now ends at from, and the point at or
			// before to, whose segment the new point at to goes on with (#3065).
			std::optional<ObjectId> beforeLeft;
			double leftCurve = 0.0;
			if (const std::optional<AutomationPoint> before = shapingPoint(lane, from, false))
			{
				if (const std::optional<AutomationPoint> end = afterPoint(lane, before->position.value))
				{
					beforeLeft = before->id;
					leftCurve = cutCurve(
						before->curve, from - before->position.value, end->position.value - before->position.value);
				}
			}
			double rightCurve = shape ? shape->curve : 0.0;
			if (shape)
				if (const std::optional<AutomationPoint> after = afterPoint(lane, to))
					rightCurve = cutCurve(
						shape->curve, after->position.value - to, after->position.value - shape->position.value);
			for (auto point = lane.points.begin(); point != lane.points.end();)
				point = point->second.position.value >= from && point->second.position.value <= to
					? lane.points.erase(point)
					: std::next(point);
			if (beforeLeft)
				lane.points.at(*beforeLeft).curve = leftCurve;
			if (had && !leftGap)
				addPoint(project, lane, makePoint(base, from, left, std::nullopt));
			if (gaps && from > 0)
				addPoint(project, lane, makePoint(base, 0, first.value, std::nullopt, true));
			for (const AutomationPoint& point : points)
				addPoint(project, lane, point);
			if (had)
			{
				AutomationPoint point = makePoint(base, to, right, shape, rightGap);
				point.curve = rightCurve;
				addPoint(project, lane, point);
			}
			else if (gaps)
			{
				addPoint(project, lane, makePoint(base, to, last.value, std::nullopt, true));
			}
			context.emit("automationLane.changed", {{"lane", toJson(lane)}});
		}

		// Cuts copied automation (automationWithin) a length after its start, with the curve's value there.
		void cutCopied(const Project& project, AutomationLane& lane, const Gap& length)
		{
			if (lane.points.empty())
				return;
			// Its ids keep the points' order.
			const time::Position start = lane.points.begin()->second.position;
			const int64_t to = start.value + length.in(start.base);
			if (!anyPoint(lane, to + 1, std::numeric_limits<int64_t>::max()))
				return;
			AutomationPoint end =
				makePoint(start.base, to, valueAt(lane, to, true), std::nullopt, inGap(project, lane, to, true));
			end.id = lane.points.rbegin()->first + 1;
			// The segment the cut shortens keeps its bend over what remains of it (#3065).
			std::optional<AutomationPoint> before;
			double curve = 0.0;
			if (const std::optional<AutomationPoint> beforePoint = shapingPoint(lane, to, false))
			{
				if (const std::optional<AutomationPoint> segmentEnd = afterPoint(lane, beforePoint->position.value))
				{
					before = beforePoint;
					curve = cutCurve(beforePoint->curve, to - beforePoint->position.value,
						segmentEnd->position.value - beforePoint->position.value);
				}
			}
			for (auto point = lane.points.begin(); point != lane.points.end();)
				point = point->second.position.value >= to ? lane.points.erase(point) : std::next(point);
			if (before)
				lane.points.at(before->id).curve = curve;
			lane.points[end.id] = end;
		}

		// Where an edge of a range at a position in samples lies in a lane: on the tick nearest to it on a musical
		// track, or at the first point in its sample before that tick. A point is in a range where it shows, in
		// samples, as events and parts are (#1261): a point on the downbeat of a part that starts in the range's start
		// sample goes with the part, and one on the downbeat of a part in the end sample stays with it (#1331). Not a
		// terminator: an edge on it would fill the gap it starts with the value the curve arrives there with.
		int64_t automationEdge(const Project& project, const AutomationLane& lane, time::Samples at)
		{
			const time::TimeBase base = automationTimeBase(project, lane);
			int64_t edge = inBase(project, at, base);
			if (base == time::TimeBase::Musical)
				for (const auto& [id, point] : lane.points)
					if (!point.terminator && point.position.value < edge && samples(project, point.position) == at)
						edge = point.position.value;
			return edge;
		}

		// Freezes a lane's trim curve into its points before an edit cuts or moves them (#2485), and announces the lane
		// if it froze, as the edit may find nothing to change in it.
		void freezeTrimBeforeEdit(Project& project, AutomationLane& lane, CommandContext& context)
		{
			if (freezeLaneTrim(project, lane))
				context.emit("automationLane.changed", {{"lane", toJson(lane)}});
		}

		// The automation in a range, as the clipboard keeps it: of each lane with points on its tracks and busses.
		std::vector<AutomationLane> automationIn(const Project& project, const Range& range)
		{
			std::vector<AutomationLane> lanes;
			for (const auto& [id, lane] : project.automation)
				if (inRange(range, lane) && !lane.points.empty())
					lanes.push_back(automationWithin(project, lane, automationEdge(project, lane, range.start),
						automationEdge(project, lane, range.end)));
			return lanes;
		}

		// Cuts the automation on a range's tracks out of it, with lanes only of those; with close (Delete Time) it
		// closes the gap by that, as the events after the range move back.
		void cutAutomationIn(Project& project, const Range& range, const std::optional<Gap>& close,
			CommandContext& context, const std::optional<std::set<ObjectId>>& lanes = std::nullopt)
		{
			for (auto& [id, lane] : project.automation)
				if (inRange(range, lane) && (!lanes || lanes->count(id) != 0))
				{
					const time::TimeBase base = automationTimeBase(project, lane);
					freezeTrimBeforeEdit(project, lane, context); // the trim curve is automation of the range too
					cutAutomation(project, lane, automationEdge(project, lane, range.start),
						automationEdge(project, lane, range.end), close.has_value(), close ? close->in(base) : 0,
						context);
				}
		}

		// automation.delete (the automation panel's Automation Functions menu, reference manual p. 889): with a
		// range, the automation in it is cut out as range.delete cuts it, the curve outside keeping its values at
		// the range's edges, and with virgin territory the range becoming a gap; without a range, the lanes of the
		// tracks go whole. With lanes, of those lanes only, as a range selected on an automation track (p. 881).
		Json deleteAutomation(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			std::optional<std::set<ObjectId>> lanes;
			if (parameters.contains("lanes"))
			{
				require(!parameters.contains("tracks"), "give tracks or lanes, not both");
				lanes = parameters.at("lanes").get<std::set<ObjectId>>();
				for (const ObjectId id : *lanes)
					require(project.automation.count(id) != 0, "no automation lane " + std::to_string(id));
			}
			if (parameters.contains("start") || parameters.contains("end"))
			{
				cutAutomationIn(project, rangeFrom(project, context, false), std::nullopt, context, lanes);
				return Json::object();
			}
			for (const ObjectId owner : automationOwners(project, parameters))
				for (auto lane = project.automation.begin(); lane != project.automation.end();)
					if (automationOwner(lane->second) == owner && (!lanes || lanes->count(lane->first) != 0))
					{
						context.emit("automationLane.removed", {{"lane", lane->first}});
						lane = project.automation.erase(lane);
					}
					else
					{
						++lane;
					}
			return Json::object();
		}

		// automation.fillGaps (Fill Gaps on Selected Tracks and Fill Gaps with Current Value, reference manual
		// p. 889): each gap between two sections of a lane's curve, from a terminator point to the next point, gets
		// the value before it, or with currentValue the control's current value, written across it up to one
		// millisecond before the next section, from where the curve ramps to it. Lanes of MIDI controllers, pitch
		// bend and pressure have no control of their own and keep the value before the gap, but for a MIDI channel's
		// volume and pan.
		Json fillAutomationGaps(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<ObjectId> owners = automationOwners(project, parameters);
			const bool currentValue = parameters.value("currentValue", false);
			int gaps = 0;
			for (auto& [laneId, lane] : project.automation)
			{
				if (!contains(owners, automationOwner(lane)))
					continue;
				// A gap plays the value it is filled with, not that value trimmed; lanes without one keep their trim.
				if (!lane.trim.empty())
				{
					const std::vector<AutomationPoint> played = playedCurve(project, lane);
					if (std::adjacent_find(played.begin(), played.end(),
							[](const AutomationPoint& end, const AutomationPoint& next)
							{ return end.terminator && next.position.value != end.position.value; }) != played.end())
						freezeLaneTrim(project, lane);
				}
				std::vector<AutomationPoint*> sorted;
				sorted.reserve(lane.points.size());
				for (auto& [id, point] : lane.points)
					sorted.push_back(&point);
				std::stable_sort(sorted.begin(), sorted.end(), [](const AutomationPoint* a, const AutomationPoint* b)
					{ return a->position.value < b->position.value; });
				// The parameter's static value, and whether its curve is steps (mute and stepped parameters).
				std::optional<double> current;
				bool stepped = lane.target.type == AutomationTargetType::Mute;
				const bool controller = lane.target.type == AutomationTargetType::Controller;
				if (controller && currentValue && (lane.target.number == 7 || lane.target.number == 10))
				{
					// A MIDI channel's volume and pan (channel.set) are the static values of the CC 7 and CC 10 lanes
					// that play on its MIDI channel, the track's if it has one (rendersnapshot), 0 to 1 as
					// channelAutomation() plays them in their gaps.
					const auto channel = project.channels.find(project.trackById.at(lane.track).channel);
					if (channel != project.channels.end() &&
						midi::trackMidiChannel(project, lane.track).value_or(lane.target.channel) ==
							channel->second.midiChannel.value_or(0))
						if (const std::optional<int> value =
								lane.target.number == 7 ? channel->second.midiVolume : channel->second.midiPan)
							current = static_cast<double>(midi::controllerFromMidi1(static_cast<uint8_t>(*value))) /
								4294967295.0;
				}
				else if (!controller && lane.target.type != AutomationTargetType::PitchBend &&
					lane.target.type != AutomationTargetType::ChannelPressure &&
					lane.target.type != AutomationTargetType::PolyPressure)
				{
					const Json targets = context.call(
						"automationLane.targets", {{lane.bus != 0 ? "bus" : "track", automationOwner(lane)}});
					for (const Json& target : targets.at("targets"))
						if (target.at("target") == toJson(lane.target))
						{
							if (currentValue)
								current = target.at("value").get<double>();
							stepped = stepped || target.at("stepped").get<bool>();
						}
				}
				const time::TimeBase base = automationTimeBase(project, lane);
				std::vector<AutomationPoint> added;
				bool filled = false;
				for (size_t index = 0; index + 1 < sorted.size(); ++index)
				{
					AutomationPoint& end = *sorted[index];
					const AutomationPoint& next = *sorted[index + 1];
					// The last point at its position ends the curve there, when it is a terminator.
					if (!end.terminator || next.position.value == end.position.value)
						continue;
					end.terminator = false;
					filled = true;
					++gaps;
					const double value = current.value_or(end.value);
					AutomationPoint point;
					point.value = value;
					point.shape = stepped ? AutomationShape::Step : AutomationShape::Linear;
					if (value != end.value)
					{
						point.position = end.position;
						added.push_back(point);
					}
					const time::Position nextLinear =
						time::rebase(next.position, time::TimeBase::Linear, project.tempo, project.sampleRate);
					point.position = time::rebase(
						{time::TimeBase::Linear, nextLinear.value - std::llround(project.sampleRate / 1000.0)}, base,
						project.tempo, project.sampleRate);
					if (point.position.value > end.position.value)
						added.push_back(point);
				}
				if (!filled)
					continue;
				for (AutomationPoint& point : added)
				{
					point.id = project.newId();
					lane.points[point.id] = point;
				}
				context.emit("automationLane.changed", {{"lane", toJson(lane)}});
			}
			if (gaps == 0)
				context.markUnchanged(); // no change, so no modified project without an undo step
			return {{"gaps", gaps}};
		}

		// The project's tracks in order without the hidden ones (trackVisibility.set), as the project window shows
		// them, but with those of keep.
		std::vector<ObjectId> shownTracks(const Project& project, const std::vector<ObjectId>& keep)
		{
			std::vector<ObjectId> order = project.trackOrder();
			const std::vector<ObjectId> hidden = hiddenTracks(project);
			order.erase(std::remove_if(order.begin(), order.end(), [&hidden, &keep](ObjectId id)
							{ return !contains(keep, id) && std::binary_search(hidden.begin(), hidden.end(), id); }),
				order.end());
			return order;
		}

		// The lanes the project window shows, from the top: each a track of shownTracks, and a folded folder's (the
		// track layout's, #491) with the tracks inside it after it, as its lane shows their events (#1978).
		std::vector<std::vector<ObjectId>> shownLanes(const Project& project, const std::vector<ObjectId>& keep)
		{
			const std::vector<ObjectId>& folded = project.trackLayout.folded;
			std::vector<std::vector<ObjectId>> lanes;
			for (const ObjectId id : shownTracks(project, keep))
			{
				bool inside = false;
				if (!lanes.empty() && std::binary_search(folded.begin(), folded.end(), lanes.back().front()))
					for (ObjectId parent = project.trackById.at(id).parent; parent != 0 && !inside;
						parent = project.trackById.at(parent).parent)
						inside = parent == lanes.back().front();
				if (inside)
					lanes.back().push_back(id);
				else
					lanes.push_back({id});
			}
			return lanes;
		}

		// A track's lane among lanes, and its place in it: 0 for the lane's own track.
		std::pair<size_t, size_t> laneOf(const std::vector<std::vector<ObjectId>>& lanes, ObjectId track)
		{
			for (size_t lane = 0; lane < lanes.size(); ++lane)
				for (size_t place = 0; place < lanes[lane].size(); ++place)
					if (lanes[lane][place] == track)
						return {lane, place};
			throw CommandError("no track " + std::to_string(track));
		}

		// What a range holds, for the clipboard: with locked, the locked events and parts too. The cuts at its edges
		// are made in a copy of the project.
		RangeClipboard copyRange(const Project& project, const Range& range, bool locked)
		{
			Project scratch = project;
			const Json none = Json::object();
			CommandContext quiet(none); // what splitting the copy announces goes nowhere
			splitTracks(scratch, range.tracks, range.start, range.splitNotes, locked, quiet);
			splitTracks(scratch, range.tracks, range.end, range.splitNotes, locked, quiet);
			RangeClipboard clipboard;
			clipboard.start = range.start;
			clipboard.end = range.end;
			clipboard.startTicks = ticks(project, {time::TimeBase::Linear, range.start});
			clipboard.endTicks = ticks(project, {time::TimeBase::Linear, range.end});
			clipboard.sampleRate = project.sampleRate;
			clipboard.tracks = range.tracks;
			clipboard.busses = range.busses;
			const std::vector<std::vector<ObjectId>> lanes = shownLanes(project, range.tracks);
			size_t copied = 0;
			for (size_t i = 0; i < range.tracks.size(); ++i)
			{
				const auto [lane, place] = laneOf(lanes, range.tracks[i]);
				if (i != 0 && lane != laneOf(lanes, range.tracks[i - 1]).first)
					++copied;
				clipboard.lanes.emplace_back(copied, place);
			}
			for (const Item& item : within(scratch, range.tracks, range.start, range.end, locked))
			{
				if (item.video != nullptr)
				{
					clipboard.videoEvents.push_back(*item.video);
				}
				else if (item.audio != nullptr)
				{
					clipboard.audioEvents.push_back(*item.audio);
				}
				else if (item.audioPart != nullptr)
				{
					clipboard.audioParts.push_back(*item.audioPart);
					for (const AudioEvent* event : eventsIn(scratch, item.id()))
						clipboard.audioEvents.push_back(*event);
				}
				else
				{
					clipboard.midiParts.push_back(*item.part);
				}
			}
			// What the lanes play, trim curves frozen into the points: a trim curve is automation of the range too
			// (#2485).
			for (auto& [id, lane] : scratch.automation)
				if (inRange(range, lane))
					freezeLaneTrim(scratch, lane);
			clipboard.automation = automationIn(scratch, range);
			// In stack order: pasted copies stack in the order they are added, and a split moves no piece in the stack.
			std::stable_sort(clipboard.audioEvents.begin(), clipboard.audioEvents.end(),
				[](const AudioEvent& a, const AudioEvent& b) { return stackKey(a) < stackKey(b); });
			return clipboard;
		}

		Json clipboardInfo(const RangeClipboard& clipboard)
		{
			const auto inParts = static_cast<size_t>(std::count_if(clipboard.audioEvents.begin(),
				clipboard.audioEvents.end(), [](const AudioEvent& event) { return event.part != 0; }));
			return {{"events",
						clipboard.audioEvents.size() - inParts + clipboard.audioParts.size() +
							clipboard.midiParts.size() + clipboard.videoEvents.size()},
				{"lanes", clipboard.automation.size()}};
		}

		// The events range.copy and range.cut name instead of a range (#1910), refused together with one.
		std::vector<Item> namedEvents(Project& project, CommandContext& context, bool editing)
		{
			for (const char* ranged : {"start", "end", "tracks", "splitNotes", "time"})
				require(!context.parameters().contains(ranged), "give events or a range, not both");
			const std::vector<Item> items = itemsFrom(project, context.parameters(), editing);
			for (const Item& item : items)
				require(item.audio == nullptr || item.audio->part == 0,
					"event " + std::to_string(item.id()) + " is in an audio part: copy the part");
			return items;
		}

		// What events hold, for the clipboard: each whole, as a range from the first one's start to the last one's end
		// on their tracks would, but without the other events there and without automation.
		RangeClipboard clipboardOf(const Project& project, const std::vector<Item>& items)
		{
			Project scratch = project;
			std::set<ObjectId> kept;
			std::set<ObjectId> tracks;
			Range range{time::g_maxPosition, 0, {}, false, {}};
			for (const Item& item : items)
			{
				kept.insert(item.id());
				tracks.insert(item.track());
				range.start = std::min(range.start, samples(project, item.position()));
				range.end = std::max(range.end, samples(project, endOf(project, item)));
			}
			const auto erase = [&kept](auto& objects, auto keep)
			{
				for (auto it = objects.begin(); it != objects.end();)
					it = kept.count(it->first) != 0 || keep(it->second) ? std::next(it) : objects.erase(it);
			};
			erase(scratch.audioEvents, [&kept](const AudioEvent& event) { return kept.count(event.part) != 0; });
			erase(scratch.audioParts, [](const AudioPart&) { return false; });
			erase(scratch.midiParts, [](const MidiPart&) { return false; });
			erase(scratch.videoEvents, [](const VideoEvent&) { return false; });
			scratch.automation.clear();
			for (const ObjectId id : project.trackOrder())
				if (tracks.count(id) != 0)
					range.tracks.push_back(id);
			RangeClipboard clipboard = copyRange(scratch, range, true);
			clipboard.events = true;
			return clipboard;
		}

		// The id of the transpose track, 0 for none. Its events are project.transpose, one list for the project.
		ObjectId transposeTrackId(const Project& project)
		{
			for (const auto& [id, track] : project.trackById)
				if (track.type == TrackType::Transpose)
					return id;
			return 0;
		}

		// Whether a range edit moves the transpose events: only when the transpose track is among the tracks and it is
		// not locked (#896). Locked, its events stay where they are, as the transpose.* commands leave them.
		bool movesTranspose(const Project& project, const std::vector<ObjectId>& tracks)
		{
			const ObjectId track = transposeTrackId(project);
			return track != 0 && contains(tracks, track) && !project.transpose.lock;
		}

		// Delete Time: the transpose events in the range go with it, and those after it move back by the gap, so that
		// they keep their place in the music, which moves back too (#896). The transposition in force at the range's
		// end goes on from the cut, so that the music after the range keeps its pitch (#1367), as Process Bars carries
		// the signature in force.
		void closeTransposeEvents(Project& project, const std::vector<ObjectId>& tracks, const Range& range,
			const Gap& gap, CommandContext& context)
		{
			if (!movesTranspose(project, tracks))
				return;
			std::vector<TransposeEvent>& events = project.transpose.events;
			bool changed = false;
			int before = 0;             // the value in force at the range's start
			std::optional<int> dropped; // the value in force at its end, if an event in the range set it
			bool atEnd = false;         // an event at the range's end, which moves to the cut
			for (auto it = events.begin(); it != events.end();)
			{
				const time::Samples at = samples(project, it->position);
				if (at < range.start)
					before = it->value;
				if (at >= range.start && at < range.end)
				{
					dropped = it->value;
					it = events.erase(it);
					changed = true;
					continue;
				}
				if (at >= range.end)
				{
					atEnd = atEnd || at == range.end;
					it->position.value -= gap.in(it->position.base);
					changed = true;
				}
				++it;
			}
			if (dropped && !atEnd && *dropped != before)
			{
				const time::TimeBase base = project.trackById.at(transposeTrackId(project)).timeBase;
				TransposeEvent carried;
				carried.id = project.newId();
				carried.position = {base, inBase(project, range.start, base)};
				carried.value = *dropped;
				events.push_back(carried);
			}
			if (changed)
			{
				std::stable_sort(events.begin(), events.end(), [](const TransposeEvent& a, const TransposeEvent& b)
					{ return a.position.value < b.position.value; });
				context.emit("transpose.changed", transposeJson(project));
			}
		}

		// Insert Silence: the transpose events at or after the point the room is made at move later by the gap, with
		// the music (#896).
		void openTransposeEvents(Project& project, const std::vector<ObjectId>& tracks, time::Samples at,
			const Gap& gap, CommandContext& context)
		{
			if (!movesTranspose(project, tracks))
				return;
			bool changed = false;
			for (TransposeEvent& event : project.transpose.events)
				if (samples(project, event.position) >= at)
				{
					event.position.value += gap.in(event.position.base);
					changed = true;
				}
			if (changed)
				context.emit("transpose.changed", transposeJson(project));
		}

		// The gap Delete Time closes: the range's length, but in ticks no more than puts the first of what moves back
		// on tick 0. From sample 0, tick 0, the length in ticks would put what lies in the end sample before the end's
		// tick, a part on a bar there or an event in an audio part (earliestTick), the point on its downbeat that the
		// end edge takes (automationEdge) or a transpose event, before tick 0, and the move would be refused. Then
		// everything after the range moves back by less, by the ticks that put the first of it on tick 0, and keeps its
		// distances in ticks (#1646). That takes a range from sample 0, or with a faster tempo at the end from a sample
		// just after it; elsewhere it holds anyway.
		Gap closing(Project& project, const Range& range)
		{
			Gap gap = gapOf(project, range.start, range.end);
			const auto noEarlier = [&gap](const time::Position& position)
			{
				if (position.base == time::TimeBase::Musical)
					gap.ticks = std::min(gap.ticks, position.value);
			};
			std::vector<Item> following;
			for (const Item& item : itemsOn(project, range.tracks, false))
				if (after(project, item, range.end))
					following.push_back(item);
			const std::map<ObjectId, time::Ticks> inParts = earliestInParts(project, following);
			for (const Item& item : following)
				if (const std::optional<time::Ticks> tick = earliestTick(item, inParts))
					noEarlier({time::TimeBase::Musical, *tick});
			for (const auto& [id, lane] : project.automation)
				if (inRange(range, lane) && automationTimeBase(project, lane) == time::TimeBase::Musical)
					noEarlier({time::TimeBase::Musical, automationEdge(project, lane, range.end)});
			if (movesTranspose(project, range.tracks))
				for (const TransposeEvent& event : project.transpose.events)
					if (samples(project, event.position) >= range.end)
						noEarlier(event.position);
			return gap;
		}

		// Takes a range out of the markers on the marker tracks among its tracks as deleteRange takes it out of events
		// (#1190, reference manual p. 425): the markers in it go, a cycle marker that reaches across one of its edges
		// gets shorter, and one that it lies inside is split in two. The piece after the range is the marker itself and
		// keeps its number; the piece before it gets the first free number, the same name and color.
		void cutMarkers(Project& project, const Range& range, CommandContext& context)
		{
			// The markers in the range go first, so that their numbers are free for the pieces before it.
			std::vector<ObjectId> across;
			for (auto entry = project.markers.begin(); entry != project.markers.end();)
			{
				const Marker& marker = entry->second;
				const bool cycle = marker.type == MarkerType::Cycle;
				const time::Samples from = samples(project, marker.position);
				const time::Samples to = cycle ? samples(project, marker.end) : from;
				if (contains(range.tracks, marker.track) && from >= range.start && from < range.end && to <= range.end)
				{
					const ObjectId id = entry->first;
					entry = project.markers.erase(entry);
					context.emit("marker.removed", {{"marker", id}});
					continue;
				}
				// Only a cycle marker can reach across an edge: a position marker that isn't in the range is outside
				// it.
				if (contains(range.tracks, marker.track) && to > range.start && from < range.end)
					across.push_back(entry->first);
				++entry;
			}
			for (const ObjectId id : across)
			{
				Marker& marker = project.markers.at(id);
				const time::Samples from = samples(project, marker.position);
				const time::Samples to = samples(project, marker.end);
				const time::TimeBase base = project.trackById.at(marker.track).timeBase;
				if (from < range.start && to > range.end)
				{
					Marker before = marker;
					before.id = project.newId();
					before.end = {base, inBase(project, range.start, base)};
					keepMinimumLength(project, before);
					before.number = 1;
					while (std::any_of(project.markers.begin(), project.markers.end(),
						[&before](const auto& entry)
						{
							const Marker& other = entry.second;
							return other.track == before.track && other.type == before.type &&
								other.number == before.number;
						}))
						++before.number;
					project.markers[before.id] = before;
					context.emit("marker.added", {{"marker", toJson(before)}});
				}
				if (from < range.start && to <= range.end)
					marker.end = {base, inBase(project, range.start, base)};
				else
					marker.position = {base, inBase(project, range.end, base)};
				keepMinimumLength(project, marker);
				context.emit("marker.changed", {{"marker", toJson(marker)}});
			}
		}

		// Deletes what lies in a range; close (Delete Time) moves what comes after it back by its length (closing).
		void deleteRange(Project& project, const Range& range, bool close, CommandContext& context)
		{
			splitTracks(project, range.tracks, range.start, range.splitNotes, false, context);
			splitTracks(project, range.tracks, range.end, range.splitNotes, false, context);
			for (const Item& item : within(project, range.tracks, range.start, range.end, false))
				removeItem(project, item, 0, context);
			std::optional<Gap> gap;
			if (close)
			{
				gap = closing(project, range);
				moveFrom(project, range.tracks, range.end, *gap, -1, context);
				closeTransposeEvents(project, range.tracks, range, *gap, context);
			}
			cutAutomationIn(project, range, gap, context);
		}

		// Makes room of a gap at a position on the tracks and in the automation of the busses: what starts there or
		// later moves later, cut there first.
		void insertSpace(Project& project, const std::vector<ObjectId>& tracks, const std::vector<ObjectId>& busses,
			time::Samples at, const Gap& gap, bool splitNotes, CommandContext& context)
		{
			splitTracks(project, tracks, at, splitNotes, false, context);
			moveFrom(project, tracks, at, gap, 1, context);
			openTransposeEvents(project, tracks, at, gap, context);
			for (auto& [id, lane] : project.automation)
				if (contains(lane.bus != 0 ? busses : tracks, automationOwner(lane)))
				{
					const time::TimeBase base = automationTimeBase(project, lane);
					freezeTrimBeforeEdit(project, lane, context); // its trim curve moves with the points
					openAutomation(project, lane, automationEdge(project, lane, at), gap.in(base), context);
				}
		}

		std::vector<Item> splitRangeEvents(Project& project, const Range& range, bool videos, CommandContext& context)
		{
			std::vector<Item> added =
				splitTracks(project, range.tracks, range.start, range.splitNotes, false, context, videos);
			Pieces pieces = {{range.start, added}};
			if (range.end > range.start)
			{
				const std::vector<Item> more =
					splitTracks(project, range.tracks, range.end, range.splitNotes, false, context, videos);
				added.insert(added.end(), more.begin(), more.end());
				pieces[range.end] = more;
			}
			groupPieces(project, pieces, context);
			return added;
		}

		Json splitRange(Project& project, CommandContext& context)
		{
			const Range range = rangeFrom(project, context, false);
			return {{"events", idsOf(splitRangeEvents(project, range, true, context))}};
		}

		// Lanes and comping (#99, reference manual pp. 225-228).

		// Brings a take to the front: an audio event plays where it overlaps others on its track, as do an audio part's
		// events; a MIDI part is unmuted, and the MIDI parts on its track's other lanes that it overlaps are muted.
		void toFront(Project& project, const Item& item, CommandContext& context)
		{
			if (item.audio != nullptr)
			{
				item.audio->front = project.newId();
			}
			else if (item.audioPart != nullptr)
			{
				// In the order they are stacked, so that the part's events keep theirs.
				for (AudioEvent* event : stackedIn(project, item.audioPart->id))
					event->front = project.newId();
			}
			else
			{
				MidiPart& part = *item.part;
				part.mute = false;
				const time::Samples start = samples(project, part.position);
				const time::Samples end = samples(project, endOf(project, item));
				for (auto& [id, other] : project.midiParts)
				{
					const Item overlapping{nullptr, &other};
					if (other.track != part.track || other.lane == part.lane || other.mute ||
						samples(project, other.position) >= end ||
						samples(project, endOf(project, overlapping)) <= start)
						continue;
					other.mute = true;
					announce(project, context, overlapping, "changed");
				}
			}
			announce(project, context, item, "changed");
		}

		Json bringToFront(Project& project, CommandContext& context)
		{
			const std::vector<Item> items = itemsFrom(project, context.parameters(), false);
			require(std::none_of(items.begin(), items.end(), [](const Item& item) { return item.video != nullptr; }),
				"video events can't be moved to the front or back");
			// In the order they are stacked, so that they keep it among them.
			for (const size_t index : stackOrder(project, items))
				toFront(project, items[index], context);
			return {{"events", idsOf(items)}};
		}

		// Puts an audio event behind every other one on its track: at the place of the one furthest back, ranked below
		// it, as ids only grow and leave no place behind them.
		void toBack(Project& project, AudioEvent& event)
		{
			const AudioEvent* last = nullptr;
			for (const auto& [id, other] : project.audioEvents)
				if (other.track == event.track && id != event.id &&
					(last == nullptr || stackKey(other) < stackKey(*last)))
					last = &other;
			if (last == nullptr || stackKey(event) < stackKey(*last))
				return;
			event.front = frontOf(*last);
			event.rank = last->rank - 1;
		}

		// Events to Back (p. 260). MIDI parts don't stack, so they stay as they are.
		Json sendToBack(Project& project, CommandContext& context)
		{
			const std::vector<Item> items = itemsFrom(project, context.parameters(), false);
			require(std::none_of(items.begin(), items.end(), [](const Item& item) { return item.video != nullptr; }),
				"video events can't be moved to the front or back");
			// The one in front first, so that they keep their order: each goes behind the one before it.
			std::vector<AudioEvent*> events;
			for (const Item& item : items)
			{
				if (item.audio != nullptr)
				{
					events.push_back(item.audio);
				}
				else if (item.audioPart != nullptr)
				{
					const std::vector<AudioEvent*> inPart = eventsIn(project, item.id());
					events.insert(events.end(), inPart.begin(), inPart.end());
				}
			}
			std::sort(events.begin(), events.end(),
				[](const AudioEvent* a, const AudioEvent* b) { return stackKey(*a) > stackKey(*b); });
			for (AudioEvent* event : events)
				toBack(project, *event);
			for (const Item& item : items)
				announce(project, context, item, "changed");
			return {{"events", idsOf(items)}};
		}

		// Splits the unlocked events of an audio part at a position; returns the pieces after it.
		std::vector<Item> splitPartEvents(Project& project, ObjectId part, time::Samples at, CommandContext& context)
		{
			std::vector<Item> added;
			std::vector<ObjectId> ids;
			for (const AudioEvent* event : eventsIn(project, part))
				if (!isLocked(project, *event))
					ids.push_back(event->id);
			for (const ObjectId id : ids)
			{
				const Item item = audioItem(project.audioEvents.at(id));
				if (const Item right = splitAt(project, item, at, false, context))
				{
					announce(project, context, item, "changed");
					announce(project, context, right, "added");
					added.push_back(right);
				}
			}
			return added;
		}

		// Whether an audio event goes on in the next one, continuous with it, as if they were one: without fades
		// between them or anything else that a glue would lose.
		bool goesOn(const Project& project, const AudioEvent& a, const AudioEvent& b)
		{
			const auto look = [&project](const AudioEvent& event)
			{
				return std::make_tuple(event.volume, event.mute, event.lock, event.invertPhase, event.snapPoint,
					event.color, event.name, event.lane, event.group, event.independent, event.transpose, event.rootKey,
					rootKeyTranspose(project, event));
			};
			const auto plain = [](const AudioEvent& event)
			{
				return event.volumeCurve.empty() && !event.quantizeOrigin && !event.sliceOrigin &&
					event.slicedFrom == 0;
			};
			return look(a) == look(b) && plain(a) && plain(b) && a.fadeOut.length == 0 && b.fadeIn.length == 0 &&
				b.crossfade.from == 0;
		}

		// Merges the audio takes on each lane that go on in the next one (reference manual p. 228), so that a comp
		// glues the splits within its range. Locked ones stay. Returns what is left of items.
		std::vector<Item> mergeTakes(Project& project, std::vector<Item> items, CommandContext& context)
		{
			std::sort(items.begin(), items.end(),
				[&project](const Item& a, const Item& b)
				{
					return std::make_tuple(a.lane(), samples(project, a.position()), a.id()) <
						std::make_tuple(b.lane(), samples(project, b.position()), b.id());
				});
			std::vector<Item> kept;
			for (const Item& item : items)
			{
				if (!kept.empty() && item.audio != nullptr && !item.locked(project) &&
					continuous(project, {kept.back(), item}) && goesOn(project, *kept.back().audio, *item.audio))
				{
					glueAudio(project, {kept.back(), item});
					removeItem(project, item, kept.back().id(), context);
					announce(project, context, kept.back(), "changed");
					continue;
				}
				kept.push_back(item);
			}
			return kept;
		}

		// Whether the takes, none of them muted, leave nothing free from start to end. An audio part counts for
		// nothing, as the other lanes play where it has no event.
		bool cover(const Project& project, std::vector<Item> takes, time::Samples start, time::Samples end)
		{
			std::sort(takes.begin(), takes.end(), [&project](const Item& a, const Item& b)
				{ return samples(project, a.position()) < samples(project, b.position()); });
			for (const Item& take : takes)
			{
				if (take.audioPart != nullptr)
					continue;
				if (take.mute() || samples(project, take.position()) > start + g_cutRounding)
					return false;
				start = std::max(start, samples(project, endOf(project, take)));
			}
			return start + g_cutRounding >= end;
		}

		// The comp tool's drag on a lane (p. 228): every take on the track splits at the range's edges, and the takes
		// of the lane within it come to the front, merged where they go on in each other. So are the takes on the other
		// lanes, if the lane's cover them, as then nothing else plays than before. With part, only that audio part's
		// events split and come to the front, and the part stays whole (the comp tool in the audio part editor).
		Json comp(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const auto track = parameters.at("track").get<ObjectId>();
			const auto lane = parameters.at("lane").get<int>();
			const auto start = parameters.at("start").get<time::Samples>();
			const auto end = parameters.at("end").get<time::Samples>();
			require(project.trackById.count(track) != 0, "no track " + std::to_string(track));
			require(project.trackById.at(track).type != TrackType::Video, "video tracks aren't comped");
			require(start >= 0 && end > start, "the range is empty");
			// The splits leave locked takes whole: those are taken only when they lie wholly in the range.
			std::vector<Item> taken;
			std::vector<Item> others; // on the other lanes, within the range too
			if (parameters.contains("part"))
			{
				const auto part = parameters.at("part").get<ObjectId>();
				const auto found = project.audioParts.find(part);
				require(found != project.audioParts.end(), "no audio part " + std::to_string(part));
				require(!isLocked(project, found->second), "audio part " + std::to_string(part) + " is locked");
				require(found->second.track == track,
					"audio part " + std::to_string(part) + " isn't on track " + std::to_string(track));
				for (const time::Samples at : {start, end})
					splitPartEvents(project, part, at, context);
				for (AudioEvent* event : eventsIn(project, part))
				{
					const Item item = audioItem(*event);
					if (!after(project, item, start) || after(project, item, end) ||
						(isLocked(project, *event) &&
							(samples(project, event->position) < start ||
								samples(project, endOf(project, item)) > end)))
						continue;
					(event->lane == lane ? taken : others).push_back(item);
				}
			}
			else
			{
				for (const time::Samples at : {start, end})
					splitTracks(project, {track}, at, false, false, context);
				for (const Item& item : within(project, {track}, start, end, true))
					if (!item.locked(project) ||
						(samples(project, item.position()) >= start && samples(project, endOf(project, item)) <= end))
						(item.lane() == lane ? taken : others).push_back(item);
			}
			require(!taken.empty(), "lane " + std::to_string(lane) + " has nothing from start to end");
			taken = mergeTakes(project, std::move(taken), context);
			for (const size_t index : stackOrder(project, taken))
				toFront(project, taken[index], context);
			if (cover(project, taken, start, end))
				mergeTakes(project, std::move(others), context);
			return {{"events", idsOf(taken)}};
		}

		// Takes what lies before a position off an item. Returns what is left: the piece after the cut, which is new
		// and not announced yet and goes on with a MIDI part's controller curves (continueControllers), or the item
		// itself if the position doesn't cut it.
		Item dropBefore(Project& project, const Item& item, time::Samples at, bool splitNotes, CommandContext& context)
		{
			const Item right = splitAt(project, item, at, splitNotes, context);
			if (!right)
				return item;
			if (right.part != nullptr && item.part != nullptr)
				continueControllers(project, *item.part, *right.part);
			removeItem(project, item, right.id(), context);
			return right;
		}

		// Takes what lies after a position off an item; false if the position doesn't cut it. The piece after the cut
		// is new, and so are the pieces of the events in an audio part that the cut split: their removal isn't
		// announced, as they weren't.
		bool dropAfter(Project& project, const Item& item, time::Samples at, bool splitNotes, CommandContext& context)
		{
			std::set<ObjectId> existing;
			if (item.audioPart != nullptr)
				for (const AudioEvent* event : eventsIn(project, item.id()))
					existing.insert(event->id);
			const Item right = splitAt(project, item, at, splitNotes, context);
			if (!right)
				return false;
			if (right.audioPart != nullptr)
				for (AudioEvent* event : eventsIn(project, right.id()))
					removeItem(project, audioItem(*event), 0, context, existing.count(event->id) != 0);
			removeItem(project, right, 0, context, false);
			return true;
		}

		// Crop (reference manual p. 293): what crosses an edge loses what lies outside.
		Json cropRange(Project& project, CommandContext& context)
		{
			const Range range = rangeFrom(project, context, true);
			std::vector<Item> cropped;
			for (const Item& item : itemsOn(project, range.tracks, false))
			{
				const time::TimeBase base = item.position().base;
				const int64_t from = inBase(project, range.start, base);
				const int64_t to = inBase(project, range.end, base);
				const int64_t start = item.position().value;
				const int64_t end = endOf(project, item).value;
				if (end <= from || start >= to || (start >= from && end <= to))
					continue; // outside the range or inside it: unaffected
				const ObjectId original = item.id();
				const Item kept =
					start < from ? dropBefore(project, item, range.start, range.splitNotes, context) : item;
				if (end > to)
					dropAfter(project, kept, range.end, range.splitNotes, context);
				announce(project, context, kept, kept.id() == original ? "changed" : "added");
				cropped.push_back(kept);
			}
			return {{"events", idsOf(cropped)}};
		}

		// Ends a lane's curve at a position: its points from there on go, and the value it arrives there with holds, or
		// with virgin territory a gap starts there. The segment that ends there keeps its bend over what remains of it
		// (#3065).
		void endAutomation(Project& project, AutomationLane& lane, int64_t at, CommandContext& context)
		{
			if (!anyPoint(lane, at, std::numeric_limits<int64_t>::max()))
				return;
			const double value = valueAt(lane, at, true);
			const bool gap = inGap(project, lane, at, true);
			// The last point before the position, whose segment now ends there instead of at the first point after it.
			std::optional<ObjectId> before;
			double curve = 0.0;
			if (const std::optional<AutomationPoint> start = shapingPoint(lane, at, false))
			{
				if (const std::optional<AutomationPoint> end = afterPoint(lane, start->position.value);
					end && end->position.value > at)
				{
					before = start->id;
					curve =
						cutCurve(start->curve, at - start->position.value, end->position.value - start->position.value);
				}
			}
			for (auto point = lane.points.begin(); point != lane.points.end();)
				point = point->second.position.value >= at ? lane.points.erase(point) : std::next(point);
			if (before)
				lane.points.at(*before).curve = curve;
			if (!gap)
				addPoint(project, lane,
					makePoint(automationTimeBase(project, lane), at, value, std::nullopt, project.virginTerritory));
			context.emit("automationLane.changed", {{"lane", toJson(lane)}});
		}

		// Cut Head and Cut Tail (reference manual p. 269): what lies before a position goes, or with tail what lies
		// after it: of the events named, or of everything on tracks, the automation and the markers there too, as
		// range.delete takes them.
		Json cutSide(Project& project, CommandContext& context, bool tail)
		{
			const Json& parameters = context.parameters();
			const bool named = parameters.contains("events");
			require(!(named && parameters.contains("tracks")), "give events or tracks, not both");
			const time::Samples at = parameters.contains("position")
				? parameters.at("position").get<time::Samples>()
				: context.call("transport.get").at("position").get<time::Samples>();
			require(at >= 0 && at <= time::g_maxPosition,
				"position must be from 0 to " + std::to_string(time::g_maxPosition));
			const bool splitNotes = parameters.value("splitNotes", false);
			Range range;
			std::vector<Item> items;
			if (named)
			{
				items = itemsFrom(project, parameters, false);
				for (const Item& item : items)
					require(item.audio == nullptr || item.audio->part == 0,
						"event " + std::to_string(item.id()) + " is in an audio part: cut the part");
			}
			else
			{
				takeTracks(project, parameters, range);
				items = itemsOn(project, range.tracks, false);
			}
			std::vector<Item> left;
			bool changed = false;
			for (const Item& item : items)
			{
				const ObjectId id = item.id();
				if (item.locked(project))
				{
					left.push_back(item);
					continue;
				}
				Item kept = item;
				bool cut = false;
				if (tail)
				{
					cut = dropAfter(project, item, at, splitNotes, context);
				}
				else
				{
					kept = dropBefore(project, item, at, splitNotes, context);
					cut = kept.id() != id;
				}
				changed = changed || cut;
				if (cut)
				{
					announce(project, context, kept, tail ? "changed" : "added");
				}
				else if (after(project, item, at) == tail)
				{
					removeItem(project, item, 0, context);
					changed = true;
					continue;
				}
				left.push_back(kept);
			}
			if (named)
			{
				if (!changed)
					context.markUnchanged();
				return {{"events", idsOf(left)}};
			}
			range.start = tail ? at : 0;
			range.end = tail ? time::g_maxPosition : at;
			if (!tail)
				cutAutomationIn(project, range, std::nullopt, context);
			else
				for (auto& [id, lane] : project.automation)
					if (inRange(range, lane))
					{
						freezeTrimBeforeEdit(project, lane, context);
						endAutomation(project, lane, automationEdge(project, lane, at), context);
					}
			if (range.end > range.start)
				cutMarkers(project, range, context);
			return {{"events", idsOf(left)}};
		}

		Json insertSilence(Project& project, CommandContext& context)
		{
			const Range range = rangeFrom(project, context, true);
			insertSpace(project, range.tracks, range.busses, range.start, gapOf(project, range.start, range.end),
				range.splitNotes, context);
			return Json::object();
		}

		// Pastes a range clipboard at a position onto tracks, one for each copied track, or at a tick, which lies in
		// the sample at (landing). Returns what it pasted.
		std::vector<Item> pasteClipboard(Project& project, const RangeClipboard& clipboard,
			const std::vector<ObjectId>& tracks, time::Samples at, const std::optional<time::Ticks>& tick,
			CommandContext& context)
		{
			const auto onto = [&clipboard, &tracks](ObjectId source)
			{
				const auto index =
					std::find(clipboard.tracks.begin(), clipboard.tracks.end(), source) - clipboard.tracks.begin();
				return tracks.at(static_cast<size_t>(index));
			};
			const Gap shift{at - clipboard.start,
				tick.value_or(ticks(project, {time::TimeBase::Linear, at})) - clipboard.startTicks};
			// The copies, where they were copied, until they all are there and go to where they land.
			std::vector<Item> added;
			// Audio parts, then their events, which they then take along to where they land.
			std::map<ObjectId, ObjectId> parts;
			std::vector<AudioPart*> pastedParts;
			for (const AudioPart& copied : clipboard.audioParts)
			{
				AudioPart part = copied;
				part.id = project.newId();
				part.lock = false;
				part.shared = 0;
				parts[copied.id] = part.id;
				pastedParts.push_back(&(project.audioParts[part.id] = part));
			}
			// The events come in front, as added last, in the order they were stacked: their new ids follow it.
			const std::vector<AudioEvent>& copiedEvents = clipboard.audioEvents;
			std::vector<size_t> stacked(copiedEvents.size());
			std::iota(stacked.begin(), stacked.end(), size_t{0});
			std::stable_sort(stacked.begin(), stacked.end(),
				[&copiedEvents](size_t a, size_t b) { return stackKey(copiedEvents[a]) < stackKey(copiedEvents[b]); });
			std::vector<ObjectId> newIds(copiedEvents.size());
			for (const size_t index : stacked)
				newIds[index] = project.newId();
			for (size_t index = 0; index < copiedEvents.size(); ++index)
			{
				const AudioEvent& copied = copiedEvents[index];
				require(project.clips.count(copied.clip) != 0, "the clip of a copied audio event is gone");
				AudioEvent event = copied;
				event.id = newIds[index];
				event.front = 0;
				event.lock = false;
				event.crossfade = Crossfade();
				noSliceOrigin(event);
				const auto part = parts.find(copied.part);
				event.part = part == parts.end() ? 0 : part->second;
				AudioEvent& pasted = project.audioEvents[event.id] = event;
				if (pasted.part == 0)
					added.push_back(audioItem(pasted));
			}
			for (AudioPart* part : pastedParts)
				added.push_back(audioPartItem(*part));
			for (const MidiPart& copied : clipboard.midiParts)
			{
				MidiPart part = copied;
				part.id = project.newId();
				part.lock = false;
				part.shared = 0;
				renumber(project, part);
				const ObjectId id = part.id;
				added.push_back({nullptr, &(project.midiParts[id] = std::move(part))});
			}
			for (const VideoEvent& copied : clipboard.videoEvents)
			{
				VideoEvent event = copied;
				event.id = project.newId();
				event.lock = false;
				const ObjectId id = event.id;
				added.push_back(videoItem(project.videoEvents[id] = event));
			}
			// The automation that lands: on lanes of the same parameter that the tracks already have.
			// ponytail: automation lands only on such lanes.
			std::vector<AutomationLane> automation;
			// A bus's go back onto it, whichever tracks the others go onto (#2761).
			const auto ownerOf = [&onto](const AutomationLane& copied)
			{ return copied.bus != 0 ? copied.bus : onto(copied.track); };
			for (const AutomationLane& copied : clipboard.automation)
			{
				const ObjectId owner = ownerOf(copied);
				if (std::any_of(project.automation.begin(), project.automation.end(),
						[&copied, owner](const auto& entry)
						{ return automationOwner(entry.second) == owner && entry.second.target == copied.target; }))
					automation.push_back(copied);
			}
			groupCopies(project, added);
			const Gap landed = landing(project, added, shift, clipboard.startTicks, at, tick);
			for (const Item& item : added)
			{
				const ObjectId track = onto(item.track());
				checkTrack(project, item, track);
				place(project, item, landed.shift(item.position().base, 1), track);
				announce(project, context, item, "added");
			}
			for (const AutomationLane& copied : automation)
			{
				const ObjectId owner = ownerOf(copied);
				for (auto& [id, lane] : project.automation)
					if (automationOwner(lane) == owner && lane.target == copied.target)
					{
						freezeTrimBeforeEdit(project, lane, context); // the copy plays what it was, not trimmed again
						pasteAutomation(project, lane, copied, landed, context);
					}
			}
			return added;
		}

		// The track at a place in one of lanes, where range.move and range.paste with track put a track; refuses with
		// what where there is none.
		ObjectId landingTrack(const std::vector<std::vector<ObjectId>>& lanes, std::ptrdiff_t lane,
			std::ptrdiff_t place, const std::string& what)
		{
			require(lane >= 0 && lane < static_cast<std::ptrdiff_t>(lanes.size()) && place >= 0 &&
					place < static_cast<std::ptrdiff_t>(lanes[static_cast<size_t>(lane)].size()),
				what);
			return lanes[static_cast<size_t>(lane)][static_cast<size_t>(place)];
		}

		// Where range.move puts the range's tracks for its track: the top one onto track, and each of the others as
		// many lanes further on in the order the project window shows, so that the range keeps its shape. A folded
		// folder's lane counts once, and a track in it goes to the same place in the lane it lands on (#1978).
		std::vector<ObjectId> movedTracks(const Project& project, const std::vector<ObjectId>& tracks, ObjectId first)
		{
			require(project.trackById.count(first) != 0, "no track " + std::to_string(first));
			require(!tracks.empty(), "the range has no tracks to move");
			std::vector<ObjectId> keep = tracks;
			keep.push_back(first);
			const std::vector<std::vector<ObjectId>> lanes = shownLanes(project, keep);
			const auto [firstLane, firstPlace] = laneOf(lanes, first);
			const auto [topLane, topPlace] = laneOf(lanes, tracks.front());
			const std::string refused = "there aren't enough tracks from track " + std::to_string(first) +
				" on for the range's " + std::to_string(tracks.size()) + " tracks";
			std::vector<ObjectId> moved;
			for (const ObjectId id : tracks)
			{
				const auto [lane, place] = laneOf(lanes, id);
				const auto shift = lane == topLane
					? static_cast<std::ptrdiff_t>(firstPlace) - static_cast<std::ptrdiff_t>(topPlace)
					: 0;
				moved.push_back(landingTrack(lanes,
					static_cast<std::ptrdiff_t>(lane + firstLane) - static_cast<std::ptrdiff_t>(topLane),
					static_cast<std::ptrdiff_t>(place) + shift, refused));
			}
			return moved;
		}

		// range.move without copy: what lies in the range, cut at its edges, moves to at, from each of its tracks onto
		// the one at the same place in onto. It keeps its ids, so that an editor open on a moved part keeps it, a
		// crossfade between two moved events stays and a shared copy of a MIDI part stays one (one cut at an edge is a
		// real copy, as range.split makes it). A cut gives the piece after it the new id: of what starts before the
		// range the moved piece is new, of what starts in it and ends after it the piece that stays. A crossfade
		// between a moved event and one that stays ends. Its audio comes in front where it lands, as range.paste puts
		// it. The automation in the range moves as range.cut and range.paste move it. Returns what moved.
		Json moveRange(Project& project, const Range& range, time::Samples at, const std::optional<time::Ticks>& tick,
			const std::vector<ObjectId>& onto, CommandContext& context)
		{
			const auto target = [&range, &onto](ObjectId track)
			{
				const auto index = std::find(range.tracks.begin(), range.tracks.end(), track) - range.tracks.begin();
				return onto.at(static_cast<size_t>(index));
			};
			for (auto& [id, lane] : project.automation)
				if (inRange(range, lane))
					freezeTrimBeforeEdit(project, lane, context); // before the copy, so that the trim moves with it
			const std::vector<AutomationLane> automation = automationIn(project, range);
			splitTracks(project, range.tracks, range.start, range.splitNotes, false, context);
			splitTracks(project, range.tracks, range.end, range.splitNotes, false, context);
			const std::vector<Item> items = within(project, range.tracks, range.start, range.end, false);
			const Gap shift = gapOf(project, range.start, at);
			// Every moved audio event, loose or in a moved part, comes in front of the events where it lands, as
			// range.paste puts it, in the order it was stacked: a part's events keep their places among the others.
			std::vector<AudioEvent*> movedAudio;
			for (const Item& item : items)
			{
				if (item.audio != nullptr)
				{
					movedAudio.push_back(item.audio);
				}
				else if (item.audioPart != nullptr)
				{
					const std::vector<AudioEvent*> inPart = eventsIn(project, item.id());
					movedAudio.insert(movedAudio.end(), inPart.begin(), inPart.end());
				}
			}
			std::stable_sort(movedAudio.begin(), movedAudio.end(),
				[](const AudioEvent* a, const AudioEvent* b) { return stackKey(*a) < stackKey(*b); });
			std::set<ObjectId> movedEvents;
			for (AudioEvent* event : movedAudio)
			{
				event->front = project.newId();
				movedEvents.insert(event->id);
			}
			const Gap landed =
				landing(project, items, shift, ticks(project, {time::TimeBase::Linear, range.start}), at, tick);
			for (const Item& item : items)
				checkTrack(project, item, target(item.track()));
			for (const Item& item : items)
			{
				place(project, item, landed.shift(item.position().base, 1), target(item.track()));
				announce(project, context, item, "changed");
			}
			for (auto& [id, event] : project.audioEvents)
				if (event.crossfade.from != 0 && movedEvents.count(id) != movedEvents.count(event.crossfade.from))
				{
					event.crossfade = Crossfade();
					context.emit("audioEvent.changed", {{"event", toJson(event)}});
				}
			cutAutomationIn(project, range, std::nullopt, context);
			for (const AutomationLane& copied : automation)
				for (auto& [id, lane] : project.automation)
					if (automationOwner(lane) == (copied.bus != 0 ? copied.bus : target(copied.track)) &&
						lane.target == copied.target)
					{
						freezeTrimBeforeEdit(project, lane, context); // the moved points play what they did
						pasteAutomation(project, lane, copied, landed, context);
					}
			return {{"events", idsOf(items)}};
		}

		// Where range.move and range.paste land: at position (project samples), or at positionTicks, a tick of the
		// tempo map, as a drag snapped to a musical grid has it (#1785), which lies in the sample at; without either at
		// the cursor, where there is one.
		struct Destination
		{
			time::Samples at = 0;
			std::optional<time::Ticks> tick;
		};

		Destination destinationFrom(
			const Project& project, const Json& parameters, const std::optional<time::Samples>& cursor)
		{
			require(!(parameters.contains("position") && parameters.contains("positionTicks")),
				"give position or positionTicks, not both");
			if (parameters.contains("positionTicks"))
			{
				const auto tick = parameters.at("positionTicks").get<time::Ticks>();
				require(tick >= 0, "positionTicks must not be before the project start");
				const int64_t longest = longestPosition(project, time::TimeBase::Musical);
				require(tick <= longest,
					"positionTicks must be at most " + std::to_string(longest) + ", the longest project");
				return {samples(project, {time::TimeBase::Musical, tick}), tick};
			}
			time::Samples at = 0;
			if (parameters.contains("position"))
				at = parameters.at("position").get<time::Samples>();
			else if (cursor)
				at = *cursor;
			else
				throw CommandError("give position or positionTicks");
			require(at >= 0, "position must not be before the project start");
			return {at, std::nullopt};
		}

		// Whether a track's type takes what a clipboard holds from one of the tracks it was copied from (checkTrack).
		bool takes(const Project& project, const RangeClipboard& clipboard, ObjectId source, ObjectId track)
		{
			const TrackType type = project.trackById.at(track).type;
			const auto from = [source](const auto& copied) { return copied.track == source; };
			const bool audio = std::any_of(clipboard.audioEvents.begin(), clipboard.audioEvents.end(), from) ||
				std::any_of(clipboard.audioParts.begin(), clipboard.audioParts.end(), from);
			const bool midi = std::any_of(clipboard.midiParts.begin(), clipboard.midiParts.end(), from);
			const bool video = std::any_of(clipboard.videoEvents.begin(), clipboard.videoEvents.end(), from);
			return (!audio || type == TrackType::Audio) &&
				(!midi || type == TrackType::Midi || type == TrackType::Instrument) &&
				(!video || type == TrackType::Video);
		}

		// The tracks a clipboard lands on, one for each copied one: those it came from, or from track (or
		// selectedTrack, Paste) on down.
		std::vector<ObjectId> landingTracks(
			const Project& project, const RangeClipboard& clipboard, const Json& parameters)
		{
			std::vector<ObjectId> tracks = clipboard.tracks;
			// Track 0 is none: event.fromHitpoints with clipboard copies a part on no track (#753).
			const auto gone = [](ObjectId id, const std::string& hint)
			{
				return id == 0
					? std::string("the clipboard's part is on no track: paste onto a MIDI or instrument track")
					: "track " + std::to_string(id) + " that the range was copied from is gone" + hint;
			};
			const bool selected = parameters.contains("selectedTrack");
			require(!(selected && parameters.contains("track")), "give track or selectedTrack, not both");
			if (parameters.contains("track") || selected)
			{
				// The lanes the project window shows, one for each copied lane: a folded folder's stands for the tracks
				// in it, which take the copied tracks of a folded folder's lane in their order (#1978).
				const auto first = parameters.at(selected ? "selectedTrack" : "track").get<ObjectId>();
				const std::vector<std::vector<ObjectId>> lanes = shownLanes(project, {first});
				const auto [top, place] = laneOf(lanes, first);
				const std::string refused = "there aren't enough tracks from track " + std::to_string(first) +
					" down for the " + std::to_string(tracks.size()) + " copied tracks";
				for (size_t i = 0; i < tracks.size(); ++i)
				{
					const auto [lane, copied] = clipboard.lanes[i];
					const auto shift = lane == 0
						? static_cast<std::ptrdiff_t>(place) - static_cast<std::ptrdiff_t>(clipboard.lanes[0].second)
						: 0;
					const auto toLane = static_cast<std::ptrdiff_t>(top + lane);
					const auto toPlace = static_cast<std::ptrdiff_t>(copied) + shift;
					// With selectedTrack a copied track that finds no track there, or one that can't take what was
					// copied from it, goes onto the track it came from (p. 270).
					const bool found = toLane < static_cast<std::ptrdiff_t>(lanes.size()) && toPlace >= 0 &&
						toPlace < static_cast<std::ptrdiff_t>(lanes[static_cast<size_t>(toLane)].size());
					if (selected &&
						(!found ||
							!takes(project, clipboard, tracks[i],
								lanes[static_cast<size_t>(toLane)][static_cast<size_t>(toPlace)])))
						require(project.trackById.count(tracks[i]) != 0, gone(tracks[i], ""));
					else
						tracks[i] = landingTrack(lanes, toLane, toPlace, refused);
				}
			}
			else
			{
				for (const ObjectId id : tracks)
					require(project.trackById.count(id) != 0, gone(id, ": paste onto a track"));
			}
			return tracks;
		}

		// What a command pastes: the clipboard, refused if there is none or if the project's sample rate changed since,
		// as its linear positions and lengths are samples at the rate it was copied at.
		const RangeClipboard& pasteable(const Project& project, const RangeClipboard* stored)
		{
			if (stored == nullptr)
				throw CommandError("nothing to paste: copy or cut a range first");
			require(stored->sampleRate == project.sampleRate,
				"the project's sample rate changed since the range was copied: copy it again");
			return *stored;
		}

		Json pasteRange(Project& project, CommandContext& context, const RangeClipboard* stored)
		{
			const RangeClipboard& clipboard = pasteable(project, stored);
			const Json& parameters = context.parameters();
			const bool given = parameters.contains("position") || parameters.contains("positionTicks");
			// Paste at Origin (reference manual p. 270): where the range was copied from.
			const bool origin = parameters.value("origin", false);
			require(!(origin && given), "give origin or a position, not both");
			// Paste Relative to Cursor (p. 270): as far from the cursor as the range was when it was copied.
			const bool relative = parameters.value("relative", false);
			require(!(relative && (origin || given)), "give relative or origin or a position, not both");
			std::optional<time::Samples> fallback;
			if (origin)
				fallback = clipboard.start;
			else if (!given)
				fallback = context.call("transport.get").at("position").get<time::Samples>() +
					(relative ? clipboard.start - clipboard.cursor : 0);
			Destination to = destinationFrom(project, parameters, fallback);
			// Paste (p. 270): a clipboard of events lands with its first audio event's snap point at the position.
			const bool snapped = parameters.value("snap", false);
			require(!snapped || (!parameters.contains("positionTicks") && !origin && !relative),
				"give snap with position or the project cursor");
			if (snapped && clipboard.events)
			{
				const AudioEvent* first = nullptr;
				for (const AudioEvent& event : clipboard.audioEvents)
					if (event.part == 0)
					{
						// As pasteClipboard refuses it, before the event's span needs the clip.
						require(project.clips.count(event.clip) != 0, "the clip of a copied audio event is gone");
						if (first == nullptr || eventSpan(project, event).start < eventSpan(project, *first).start)
							first = &event;
					}
				if (first != nullptr)
				{
					time::Samples snap = eventSpan(project, *first).start;
					if (first->snapPoint && *first->snapPoint >= first->offset &&
						*first->snapPoint < first->offset + first->length)
						snap += std::llround(
							eventSamples(project, *first, static_cast<double>(*first->snapPoint - first->offset)));
					to.at -= snap - clipboard.start;
					require(to.at >= 0, "position must not be before the project start");
				}
			}
			const time::Samples at = to.at;
			const std::vector<ObjectId> tracks = landingTracks(project, clipboard, parameters);
			if (parameters.value("time", false))
				insertSpace(project, tracks, clipboard.busses, at,
					{clipboard.end - clipboard.start, clipboard.endTicks - clipboard.startTicks}, false, context);
			return {{"events", idsOf(pasteClipboard(project, clipboard, tracks, at, to.tick, context))}};
		}

		// Fill Range from Clipboard (reference manual p. 273): copies of the clipboard one after the other from the
		// range's start, as pasteClipboard puts each, the last one cut at its end. Where the clipboard has an event on
		// a musical track, the copies follow each other in ticks, so that they stay on the beat across tempo changes:
		// the length is the copied range's, whose edges in ticks lie up to half a sample off the notes they were set
		// on, so a length and a start that close to a multiple of a quarter's 96th are that, and the copies don't
		// drift.
		Json fillRange(Project& project, CommandContext& context, const RangeClipboard* stored)
		{
			const RangeClipboard& clipboard = pasteable(project, stored);
			const Json& parameters = context.parameters();
			const std::pair<time::Samples, time::Samples> range = startAndEnd(context);
			const time::Samples start = range.first;
			const time::Samples end = range.second;
			require(start >= 0 && end > start && end <= time::g_maxPosition,
				"the range must start at or after 0 and end after its start");
			const bool splitNotes = parameters.value("splitNotes", false);
			const std::vector<ObjectId> tracks = landingTracks(project, clipboard, parameters);
			const auto onMusical = [](const auto& items)
			{
				return std::any_of(items.begin(), items.end(),
					[](const auto& item) { return item.position.base == time::TimeBase::Musical; });
			};
			const bool musical = onMusical(clipboard.audioEvents) || onMusical(clipboard.audioParts) ||
				onMusical(clipboard.midiParts) || onMusical(clipboard.videoEvents);
			const time::Samples length = clipboard.end - clipboard.start;
			require(length > 0 && clipboard.endTicks > clipboard.startTicks, "what was copied is too short to repeat");
			const auto onGrid = [](time::Ticks value, double tolerance)
			{
				constexpr time::Ticks grid = time::g_ticksPerQuarter / 96;
				const time::Ticks nearest = (value + (grid / 2)) / grid * grid;
				return std::abs(static_cast<double>(nearest - value)) <= tolerance ? nearest : value;
			};
			const auto inTicks = [&project](time::Samples at) { return ticks(project, {time::TimeBase::Linear, at}); };
			const time::Ticks copied = clipboard.endTicks - clipboard.startTicks;
			const time::Ticks step = onGrid(copied, static_cast<double>(copied) / static_cast<double>(length));
			const time::Ticks first =
				onGrid(inTicks(start), static_cast<double>(inTicks(start + 1) - inTicks(start)) / 2);
			const auto startOf = [&](int64_t copy)
			{
				return musical ? samples(project, {time::TimeBase::Musical, first + (copy * step)})
							   : start + (copy * length);
			};
			require(startOf(1000) >= end, "the range holds more than 1000 copies");
			std::vector<Item> filled;
			for (int64_t copy = 0; startOf(copy) < end; ++copy)
			{
				const time::Samples at = startOf(copy);
				const std::optional<time::Ticks> tick =
					musical ? std::optional<time::Ticks>(first + (copy * step)) : std::nullopt;
				if (startOf(copy + 1) <= end)
				{
					const std::vector<Item> pasted = pasteClipboard(project, clipboard, tracks, at, tick, context);
					filled.insert(filled.end(), pasted.begin(), pasted.end());
					continue;
				}
				RangeClipboard last = clipboard;
				const Gap rest{end - at, inTicks(end) - tick.value_or(inTicks(at))};
				for (AutomationLane& lane : last.automation)
					cutCopied(project, lane, rest);
				for (const Item& item : pasteClipboard(project, last, tracks, at, tick, context))
				{
					if (dropAfter(project, item, end, splitNotes, context))
					{
						announce(project, context, item, "changed");
					}
					else if (after(project, item, end))
					{
						removeItem(project, item, 0, context);
						continue;
					}
					filled.push_back(item);
				}
			}
			return {{"events", idsOf(filled)}};
		}

		// Makes the parts of a section pasted again shared copies of those its first paste made, one by one: the same
		// clipboard pastes the same items in the same order. A MIDI part takes the first one's notes and controllers,
		// with their ids; an audio part's events are already alike.
		void shareWith(
			Project& project, const std::vector<Item>& first, const std::vector<Item>& again, CommandContext& context)
		{
			for (size_t i = 0; i < std::min(first.size(), again.size()); ++i)
			{
				if (first[i].part != nullptr && again[i].part != nullptr)
				{
					if (first[i].part->shared == 0)
						first[i].part->shared = project.newId();
					again[i].part->shared = first[i].part->shared;
					copyContents(*first[i].part, *again[i].part);
				}
				else if (first[i].audioPart != nullptr && again[i].audioPart != nullptr)
				{
					if (first[i].audioPart->shared == 0)
						first[i].audioPart->shared = project.newId();
					again[i].audioPart->shared = first[i].audioPart->shared;
				}
				else
				{
					continue;
				}
				announce(project, context, first[i], "changed");
				announce(project, context, again[i], "changed");
			}
		}

		// Flatten Chain (#167, reference manual pp. 407-411): from the start of the chain's first event on, the project
		// becomes what the chain plays, every step's event repeated, one after the other. What lies before stays.
		// Returns where the flattened chain starts and ends, in samples. The notes that cross a section's edges are cut
		// there, or with dontSplit (Don't Split Events, p. 408) a section has only the notes that start and end in it.
		// With keepTrack and renameEvents (Rename Arranger Events) each section's event has its event's name and how
		// often that event came so far: A 1, B 1, A 2.
		Json flattenChain(Project& project, CommandContext& context, bool keepTrack)
		{
			const Json& parameters = context.parameters();
			const bool dontSplit = parameters.value("dontSplit", false);
			const bool rename = parameters.value("renameEvents", false);
			const ArrangerChain* chain = activeArrangerChain(project);
			if (parameters.contains("chain"))
			{
				const auto id = parameters.at("chain").get<ObjectId>();
				const auto found = std::find_if(project.arranger.chains.begin(), project.arranger.chains.end(),
					[id](const ArrangerChain& candidate) { return candidate.id == id; });
				require(found != project.arranger.chains.end(), "no arranger chain " + std::to_string(id));
				chain = &*found;
			}
			require(chain != nullptr && !chain->steps.empty(), "the arranger chain is empty");
			struct Section
			{
				const ArrangerEvent* event = nullptr;
				time::Samples start = 0;
				time::Samples end = 0;
			};
			std::vector<Section> sections;
			for (const ArrangerStep& step : chain->steps)
				for (const ArrangerEvent& event : project.arranger.events)
					if (event.id == step.event)
						for (int r = 0; r < step.repeats; ++r)
							sections.push_back({&event, samples(project, event.position), samples(project, event.end)});
			require(!sections.empty(), "the arranger chain is empty");
			const Project original = project;
			const std::vector<ObjectId> tracks = project.trackOrder();
			// Everything from the chain's start on goes, up to the end of the last thing in the project.
			time::Samples last = 0;
			for (const Item& item : itemsOn(project, tracks, true))
				last = std::max(last, samples(project, endOf(project, item)));
			for (const auto& [id, lane] : project.automation)
				for (const auto& [pointId, point] : lane.points)
					last = std::max(last, samples(project, point.position));
			for (const Section& section : sections)
				last = std::max(last, section.end);
			const time::Samples start = sections.front().start;
			deleteRange(project, {start, last + 1, tracks, !dontSplit, busIds(project)}, false, context);
			// ponytail: sections follow each other in samples; on musical tracks with tempo changes a section may land
			// a few ticks off its beat. Chain the positions in ticks if that matters.
			time::Samples at = start;
			std::vector<ArrangerEvent> placed;
			std::map<ObjectId, int> count; // of each event's sections so far
			// What each event's first section pasted, whose shared copies its other sections' parts become without
			// realCopies (Make Real Event Copies, p. 408).
			const bool real = parameters.value("realCopies", false);
			std::map<ObjectId, std::vector<Item>> firstPasted;
			for (const Section& section : sections)
			{
				RangeClipboard copied =
					copyRange(original, {section.start, section.end, tracks, !dontSplit, busIds(original)}, true);
				// Uncut, the notes that started before the section stayed before it; those that end after it go.
				if (dontSplit)
					for (MidiPart& part : copied.midiParts)
					{
						const time::Ticks end =
							ticks(original, {time::TimeBase::Linear, section.end}) - ticks(original, part.position);
						for (auto note = part.notes.begin(); note != part.notes.end();)
							note = note->second.position + note->second.length > end ? part.notes.erase(note)
																					 : std::next(note);
					}
				const std::vector<Item> pasted = pasteClipboard(project, copied, tracks, at, std::nullopt, context);
				if (const auto [first, isFirst] = firstPasted.try_emplace(section.event->id, pasted); !real && !isFirst)
					shareWith(project, first->second, pasted, context);
				const time::TimeBase base = section.event->position.base;
				const int number = ++count[section.event->id];
				placed.push_back(
					{project.newId(), rename ? section.event->name + " " + std::to_string(number) : section.event->name,
						rebased(project, {time::TimeBase::Linear, at}, base),
						rebased(project, {time::TimeBase::Linear, at + (section.end - section.start)}, base)});
				at += section.end - section.start;
			}
			if (keepTrack) // the events where they now are, in a chain that plays them in order
			{
				ArrangerChain flat{chain->id, chain->name, {}};
				for (ArrangerEvent& event : placed)
				{
					keepMinimumLength(project, event);
					flat.steps.push_back({event.id, 1, ArrangerRepeat::Normal});
				}
				project.arranger = {placed, {flat}};
				project.arrangerChain = flat.id;
				context.emit("arranger.changed", arrangerJson(project));
			}
			return {{"start", start}, {"end", at}};
		}

		// The file a flattened chain's new project goes to (Flatten Options' Destination New Project, reference manual
		// pp. 408-409): folder/name.dawproject, and with addNumber, or with the plain name taken (as the project's own
		// file is when it is saved next to itself), the first free "<name> <n>.dawproject" after the numbers in folder
		// and in taken, the folded names of the files this run has made so far, n from 1.
		std::filesystem::path flattenProjectFile(
			const std::filesystem::path& folder, const std::string& name, bool addNumber, std::set<std::string>& taken)
		{
			namespace fs = std::filesystem;
			static const std::regex numbered(R"((.*) (\d{1,9})$)");
			std::error_code error;
			fs::path plain = folder / fs::u8path(name + g_projectExtension);
			if (!addNumber && taken.count(foldedName(plain.filename())) == 0 && !fs::exists(plain, error))
				return plain;
			int highest = 0;
			std::smatch match;
			const std::string key = foldedName(fs::u8path(name));
			const auto numbers = [&](const std::string& stem, const std::string& extension)
			{
				if (foldedName(fs::u8path(extension)) != g_projectExtension)
					return;
				if (std::regex_match(stem, match, numbered) && foldedName(fs::u8path(match[1].str())) == key)
					highest = std::max(highest, std::stoi(match[2].str()));
			};
			for (const fs::directory_entry& entry : fs::directory_iterator(folder, error))
				numbers(foldedName(entry.path().stem()), foldedName(entry.path().extension()));
			error.clear();
			for (const std::string& file : taken)
			{
				const fs::path path = fs::u8path(file);
				numbers(foldedName(path.stem()), foldedName(path.extension()));
			}
			for (int number = highest + 1;; ++number)
			{
				const fs::path candidate =
					folder / fs::u8path(name + " " + std::to_string(number) + g_projectExtension);
				if (taken.count(foldedName(candidate.filename())) == 0 && !fs::exists(candidate, error))
					return candidate;
			}
		}

		// Copying automation to other tracks (reference manual pp. 878-879).

		// The lanes with points that automation.copy copies: those of the tracks, or the lanes, or else every lane.
		std::vector<const AutomationLane*> lanesToCopy(const Project& project, const Json& parameters)
		{
			const bool byLanes = parameters.contains("lanes");
			const bool byTracks = parameters.contains("tracks");
			require(!(byLanes && byTracks), "give tracks or lanes, not both");
			const auto lanes = parameters.value("lanes", std::set<ObjectId>());
			for (const ObjectId id : lanes)
				require(project.automation.count(id) != 0, "no automation lane " + std::to_string(id));
			std::vector<const AutomationLane*> copied;
			for (const ObjectId owner : automationOwners(project, parameters))
				for (const auto& [id, lane] : project.automation)
					if (automationOwner(lane) == owner && !lane.points.empty() && (!byLanes || lanes.count(id) != 0))
						copied.push_back(&lane);
			return copied;
		}

		AutomationClipboard copyAutomation(const Project& edited, CommandContext& context)
		{
			// What the lanes play, trim curves frozen into the points of a copy of the project, as copyRange (#2485).
			Project project = edited;
			for (auto& [id, lane] : project.automation)
				freezeLaneTrim(project, lane);
			const std::vector<const AutomationLane*> lanes = lanesToCopy(project, context.parameters());
			const auto [start, end] = startAndEnd(context);
			require(start >= 0 && end >= start, "the range must start at or after 0 and not end before its start");
			require(end > start, "the range is empty");
			AutomationClipboard clipboard;
			clipboard.start = start;
			clipboard.startTicks = ticks(project, {time::TimeBase::Linear, start});
			clipboard.sampleRate = project.sampleRate;
			// The given tracks keep those without automation too, so that a paste onto tracks follows their order.
			const bool given = context.parameters().contains("tracks");
			if (given)
				clipboard.tracks = automationOwners(project, context.parameters());
			for (const AutomationLane* lane : lanes)
			{
				const time::TimeBase base = automationTimeBase(project, *lane);
				AutomationClipboard::Lane copied{
					automationWithin(project, *lane, inBase(project, start, base), inBase(project, end, base)), 0, {}};
				if (!given && !contains(clipboard.tracks, automationOwner(*lane)))
					clipboard.tracks.push_back(automationOwner(*lane));
				if (lane->bus != 0)
				{
					if (lane->target.type == AutomationTargetType::Plugin)
						if (const InsertChain chain = insertChain(project, lane->bus))
						{
							copied.slot = chain.indexOf(lane->target.slot);
							copied.processor = project.slots.at(lane->target.slot).plugin;
						}
					clipboard.lanes.push_back(std::move(copied));
					continue;
				}
				const Channel& channel = project.channels.at(project.trackById.at(lane->track).channel);
				if (lane->target.type == AutomationTargetType::Plugin)
				{
					copied.slot =
						static_cast<size_t>(std::find(channel.slots.begin(), channel.slots.end(), lane->target.slot) -
							channel.slots.begin());
					copied.processor = project.slots.at(lane->target.slot).plugin;
				}
				if (lane->target.type == AutomationTargetType::Instrument)
					if (const Channel* played = instrumentChannelOf(project, project.trackById.at(lane->track)))
						copied.processor = played->instrument;
				if (lane->target.type == AutomationTargetType::MidiEffect)
					copied.processor = midiEffectSlot(channel, lane->target.number).effect;
				clipboard.lanes.push_back(std::move(copied));
			}
			return clipboard;
		}

		// A copied lane's parameter on a track, if the track has it: a plugin's in the slot at the same place, which
		// must hold the same plugin (reference manual p. 878), an instrument's on a track with the same instrument. A
		// bus has the strip's (#2761), its plugins' in the slot at the same place (#3045), and a top-level output bus
		// the direct routing switches (#108).
		std::optional<AutomationTarget> parameterOn(
			const Project& project, const AutomationClipboard::Lane& copied, ObjectId id)
		{
			AutomationTarget target = copied.lane.target;
			for (const Bus& bus : project.busses)
				if (bus.id == id)
				{
					if ((target.type == AutomationTargetType::Strip && !isSurroundPan(target.parameter)) ||
						(target.type == AutomationTargetType::DirectRoute && hasHardwareRouting(bus)))
						return target;
					if (target.type == AutomationTargetType::Plugin)
						if (const ConstInsertChain chain = insertChain(project, bus.id); chain &&
							copied.slot < chain.slots->size() &&
							project.slots.at((*chain.slots)[copied.slot]).plugin == copied.processor)
						{
							target.slot = (*chain.slots)[copied.slot];
							return target;
						}
					return std::nullopt;
				}
			const Track& track = project.trackById.at(id);
			if (track.channel == 0)
				return std::nullopt;
			const Channel& channel = project.channels.at(track.channel);
			bool has = false;
			switch (target.type)
			{
			case AutomationTargetType::Volume:
			case AutomationTargetType::Pan:
			case AutomationTargetType::PanLeft:
			case AutomationTargetType::PanRight:
				// automationLane.add's rule: a VCA track has a volume lane, but no pan (#110)
				has = channel.format != ChannelFormat::None ||
					(track.type == TrackType::Vca && target.type == AutomationTargetType::Volume);
				break;
			case AutomationTargetType::Mute:
			case AutomationTargetType::Strip:
			case AutomationTargetType::SendOn:
			case AutomationTargetType::SendPreFader:
			case AutomationTargetType::SendLevel:
			case AutomationTargetType::DirectRoute:
				has = channel.format != ChannelFormat::None;
				break;
			case AutomationTargetType::Instrument:
			{
				const Channel* played = instrumentChannelOf(project, track);
				has = played != nullptr && played->instrument == copied.processor;
				break;
			}
			case AutomationTargetType::Plugin:
				has = copied.slot < channel.slots.size() &&
					project.slots.at(channel.slots[copied.slot]).plugin == copied.processor;
				if (has)
					target.slot = channel.slots[copied.slot];
				break;
			case AutomationTargetType::Controller:
			case AutomationTargetType::PitchBend:
			case AutomationTargetType::ChannelPressure:
			case AutomationTargetType::PolyPressure:
				has = track.type == TrackType::Midi || track.type == TrackType::Instrument;
				break;
			case AutomationTargetType::MidiEffect: // the same effect in the same slot
				has = (track.type == TrackType::Midi || track.type == TrackType::Instrument) &&
					midiEffectSlot(channel, target.number).effect == copied.processor;
				break;
			}
			return has ? std::optional<AutomationTarget>(target) : std::nullopt;
		}

		// Pastes a copied lane into a lane, moved by shift, up to end (project samples): it replaces the curve there
		// (reference manual p. 879). A copy longer than that is cut at the curve's value at end; up to the end of a
		// longer range its last value holds.
		void pasteCopiedLane(Project& project, AutomationLane& lane, const AutomationLane& copied, const Gap& shift,
			time::Samples end, CommandContext& context)
		{
			const time::TimeBase base = automationTimeBase(project, lane);
			const int64_t to = inBase(project, end, base);
			AutomationLane fitted = copied; // where it lands, in the lane's time base
			for (auto& [id, point] : fitted.points)
				point.position =
					rebased(project, shifted(project, point.position, shift.shift(point.position.base, 1), true), base);
			const std::optional<AutomationPoint> before = shapingPoint(fitted, to, false);
			std::optional<AutomationPoint> held;
			if (before && !anyPoint(fitted, to, to + 1))
				held = makePoint(base, to, valueAt(fitted, to, true), std::nullopt, before->terminator);
			// The held end cuts the segment at to short: it keeps its bend over what remains of it (#3065).
			std::optional<AutomationPoint> shaper;
			double curve = 0.0;
			if (before)
			{
				if (const std::optional<AutomationPoint> segmentEnd = afterPoint(fitted, before->position.value);
					segmentEnd && segmentEnd->position.value > to)
				{
					shaper = before;
					curve = cutCurve(before->curve, to - before->position.value,
						segmentEnd->position.value - before->position.value);
				}
			}
			for (auto point = fitted.points.begin(); point != fitted.points.end();)
				point = point->second.position.value > to ? fitted.points.erase(point) : std::next(point);
			if (shaper)
				fitted.points.at(shaper->id).curve = curve;
			if (held)
			{
				const ObjectId last = fitted.points.empty() ? 0 : fitted.points.rbegin()->first;
				fitted.points[last + 1] = *held; // after the others at its position
			}
			pasteAutomation(project, lane, fitted, Gap{}, context);
		}

		// The lane of a track or bus (its owner) for a parameter, added if it has none.
		AutomationLane& laneFor(
			Project& project, ObjectId owner, const AutomationTarget& target, CommandContext& context)
		{
			for (auto& [id, lane] : project.automation)
				if (automationOwner(lane) == owner && lane.target == target)
					return lane;
			AutomationLane lane;
			lane.id = project.newId();
			(isBus(project, owner) ? lane.bus : lane.track) = owner;
			lane.target = target;
			context.emit("automationLane.added", {{"lane", toJson(lane)}});
			return project.automation[lane.id] = std::move(lane);
		}

		Json pasteCopiedAutomation(
			Project& project, CommandContext& context, const std::optional<AutomationClipboard>& stored)
		{
			if (!stored)
				throw CommandError("nothing to paste: copy automation first");
			const AutomationClipboard& clipboard = *stored;
			require(clipboard.sampleRate == project.sampleRate,
				"the project's sample rate changed since the automation was copied: copy it again");
			const Json& parameters = context.parameters();
			require(
				!(parameters.contains("tracks") && (parameters.contains("lanes") || parameters.contains("targets"))),
				"give tracks or lanes and targets, not both");
			const auto [start, end] = startAndEnd(context);
			require(start >= 0 && end >= start, "the range must start at or after 0 and not end before its start");
			require(end > start, "the range is empty");
			// Which copied lanes go onto which tracks: onto their own tracks; onto the tracks, from the top, one
			// copied track onto each, or the one copied track onto all; or onto the lanes of the same parameter and
			// onto parameters of tracks without their lanes, as unadded automation tracks show them (#2018), each
			// getting the copied lane of its parameter, if there is one, so that a lane comes only where it pastes.
			std::vector<std::pair<const AutomationClipboard::Lane*, ObjectId>> pastes;
			std::vector<std::pair<ObjectId, Json>> onto; // the tracks and targets of lanes and targets
			for (const ObjectId id : parameters.value("lanes", std::set<ObjectId>()))
			{
				require(project.automation.count(id) != 0, "no automation lane " + std::to_string(id));
				const AutomationLane& lane = project.automation.at(id);
				onto.emplace_back(automationOwner(lane), toJson(lane.target));
			}
			for (const Json& given : parameters.value("targets", Json::array()))
			{
				const bool bus = given.contains("bus");
				require(bus != given.contains("track"), "give either a track or a bus of each target");
				const auto owner = given.at(bus ? "bus" : "track").get<ObjectId>();
				require(bus ? isBus(project, owner) : project.trackById.count(owner) != 0,
					(bus ? "no bus " : "no track ") + std::to_string(owner));
				onto.emplace_back(owner, given.at("target"));
			}
			for (const auto& [track, target] : onto)
			{
				const auto same = std::find_if(clipboard.lanes.begin(), clipboard.lanes.end(),
					[&project, track = track, &target = target](const AutomationClipboard::Lane& copied)
					{
						const std::optional<AutomationTarget> has = parameterOn(project, copied, track);
						if (!has)
							return false;
						Json json = toJson(*has);
						if (!target.contains("channel") && has->channel == 0)
							json.erase("channel"); // automationLane.add's default
						return json == target;
					});
				if (same != clipboard.lanes.end())
					pastes.emplace_back(&*same, track);
			}
			if (parameters.contains("tracks"))
			{
				const std::vector<ObjectId> tracks = automationOwners(project, parameters);
				for (size_t i = 0; i < tracks.size() && (clipboard.tracks.size() == 1 || i < clipboard.tracks.size());
					++i)
				{
					const ObjectId source = clipboard.tracks.size() == 1 ? clipboard.tracks[0] : clipboard.tracks[i];
					for (const AutomationClipboard::Lane& copied : clipboard.lanes)
						if (automationOwner(copied.lane) == source)
							pastes.emplace_back(&copied, tracks[i]);
				}
			}
			else if (!parameters.contains("lanes") && !parameters.contains("targets"))
			{
				for (const AutomationClipboard::Lane& copied : clipboard.lanes)
					if (const ObjectId owner = automationOwner(copied.lane);
						project.trackById.count(owner) != 0 || isBus(project, owner))
						pastes.emplace_back(&copied, owner);
			}
			const Gap shift{
				start - clipboard.start, ticks(project, {time::TimeBase::Linear, start}) - clipboard.startTicks};
			Json pasted = Json::array();
			for (const auto& [copied, track] : pastes)
				if (const std::optional<AutomationTarget> target = parameterOn(project, *copied, track))
				{
					AutomationLane& lane = laneFor(project, track, *target, context);
					freezeTrimBeforeEdit(project, lane, context); // the copy plays what it was, not trimmed again
					pasteCopiedLane(project, lane, copied->lane, shift, end, context);
					pasted.push_back(lane.id);
				}
			return {{"lanes", std::move(pasted)}};
		}

		// The schemas of the commands below.

		Json integer()
		{
			return {{"type", "integer"}};
		}

		Json boolean()
		{
			return {{"type", "boolean"}};
		}

		Json stringSchema()
		{
			return {{"type", "string"}};
		}

		Json enumSchema(const std::vector<std::string>& values)
		{
			return {{"type", "string"}, {"enum", values}};
		}

		Json schema(Json properties, const std::vector<std::string>& required)
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		Json events()
		{
			return {{"type", "array"}, {"items", integer()}};
		}

		Json eventsResult()
		{
			return schema({{"events", {{"type", "array"}, {"items", integer()}}}}, {"events"});
		}
	}

	namespace
	{
		// An event as the shared copies of its audio part share it: placed from the part's start, without what stays
		// each copy's own, its track, its place in the stack (front, rank) and a crossfade from an event outside the
		// part.
		AudioEvent sharedOf(const std::map<ObjectId, AudioEvent>& events, AudioEvent event, const AudioPart& part)
		{
			event.position.value -= part.position.value;
			event.track = 0;
			event.front = 0;
			event.rank = 0;
			if (const auto from = events.find(event.crossfade.from);
				from == events.end() || from->second.part != part.id)
				event.crossfade = Crossfade();
			return event;
		}

		// The events of the shared audio parts by part, in id order: one pass over the events for all parts.
		using EventsByPart = std::map<ObjectId, std::vector<const AudioEvent*>>;
		EventsByPart byPart(const std::map<ObjectId, AudioEvent>& events, const std::map<ObjectId, AudioPart>& parts)
		{
			EventsByPart found;
			if (std::none_of(parts.begin(), parts.end(), [](const auto& part) { return part.second.shared != 0; }))
				return found; // most projects: no pass over the events after every command
			for (const auto& [id, event] : events)
				if (const auto part = parts.find(event.part); part != parts.end() && part->second.shared != 0)
					found[event.part].push_back(&event);
			return found;
		}

		// What the shared copies of an audio part share: its events by id.
		std::vector<AudioEvent> contentsOf(
			const std::map<ObjectId, AudioEvent>& events, const EventsByPart& index, const AudioPart& part)
		{
			std::vector<AudioEvent> contents;
			if (const auto found = index.find(part.id); found != index.end())
				for (const AudioEvent* event : found->second)
					contents.push_back(sharedOf(events, *event, part));
			return contents;
		}

		// The events of two copies of a group, which were alike, paired: each of from's with the one of to's in the
		// same place in the order of what they share. The position from the part's start is in its track's time base,
		// which can differ between the copies, so it orders as a number after the rest, as rebasing keeps the order.
		// The slice information and the quantize origin are left out, as the copies don't keep them alike: only the
		// part that was sliced keeps the first, and a save keeps the second only in the event's own time base.
		std::map<ObjectId, ObjectId> pairedEvents(const std::map<ObjectId, AudioEvent>& fromEvents,
			const AudioPart& from, const std::map<ObjectId, AudioEvent>& toEvents, const AudioPart& to)
		{
			const auto sorted = [](const std::map<ObjectId, AudioEvent>& events, const AudioPart& part)
			{
				std::vector<std::tuple<std::string, int64_t, ObjectId>> keys;
				for (const auto& [id, event] : events)
					if (event.part == part.id)
					{
						AudioEvent shared = sharedOf(events, event, part);
						const int64_t position = shared.position.value;
						shared.id = 0;
						shared.part = 0;
						shared.crossfade.from = 0;
						shared.position = {};
						noSliceOrigin(shared);
						shared.quantizeOrigin.reset();
						keys.emplace_back(toJson(shared).dump(), position, id);
					}
				std::sort(keys.begin(), keys.end());
				return keys;
			};
			const auto fromKeys = sorted(fromEvents, from);
			const auto toKeys = sorted(toEvents, to);
			std::map<ObjectId, ObjectId> pairs;
			for (size_t i = 0; i < std::min(fromKeys.size(), toKeys.size()); ++i)
				pairs[std::get<2>(fromKeys[i])] = std::get<2>(toKeys[i]);
			return pairs;
		}

		// An audio part's events become like source's, at the same places from its start: each changes in place,
		// keeping its id, its place in the stack and its crossfades with events outside the part, and what source
		// added or removed is added or removed. Added events come in front, as copyOf adds them, unless they have
		// the place of an event that is paired, as the pieces of a split do, or was, as a bounced event does (#2871).
		void copyContents(const SharedParts& before, Project& project, const AudioPart& source, const AudioPart& part,
			CommandContext& context)
		{
			const auto inPart = [&project](ObjectId event, const AudioPart& of)
			{
				const auto found = project.audioEvents.find(event);
				return found != project.audioEvents.end() && found->second.part == of.id;
			};
			// Paired as they were before the command, or as they are for a part that joined the group in it.
			const std::map<ObjectId, AudioEvent>* was = &project.audioEvents;
			const AudioPart* wasPart = &part;
			if (const auto old = before.audioParts.find(part.id);
				old != before.audioParts.end() && old->second.shared == part.shared)
			{
				was = &before.audioEvents;
				wasPart = &old->second;
			}
			const std::map<ObjectId, ObjectId> pairs =
				pairedEvents(before.audioEvents, before.audioParts.at(source.id), *was, *wasPart);
			const std::vector<AudioEvent*> events = stackedIn(project, source.id);
			std::map<ObjectId, ObjectId> ids;
			std::map<ObjectId, ObjectId> places;
			std::set<ObjectId> kept;
			for (const AudioEvent* event : events)
				if (const auto pair = pairs.find(event->id); pair != pairs.end() && inPart(pair->second, part))
				{
					ids[event->id] = pair->second;
					kept.insert(pair->second);
					places[frontOf(*event)] = frontOf(project.audioEvents.at(pair->second));
				}
			for (const auto& [from, to] : pairs) // the places of the events that source removed
				places.emplace(frontOf(before.audioEvents.at(from)), frontOf(was->at(to)));
			std::vector<ObjectId> removed;
			for (const AudioEvent* event : eventsIn(project, part.id))
				if (kept.count(event->id) == 0)
					removed.push_back(event->id);
			for (const ObjectId id : removed)
				removeItem(project, audioItem(project.audioEvents.at(id)), 0, context);
			for (const AudioEvent* event : events)
				if (ids.count(event->id) == 0)
					ids[event->id] = project.newId();
			const Gap gap{samples(project, part.position) - samples(project, source.position),
				ticks(project, part.position) - ticks(project, source.position)};
			for (const AudioEvent* event : events)
			{
				AudioEvent copy = *event;
				copy.id = ids.at(event->id);
				copy.track = part.track;
				copy.part = part.id;
				copy.position = rebased(project,
					shifted(project, copy.position, gap.shift(copy.position.base, 1), false), part.position.base);
				// It keeps the source's quantize origin with the crossfades from the copies of the events (#2166). As
				// for a moved part, the origin counts only where quantizing left the source: in the same place.
				remapCopiedEvent(copy, ids);
				noSliceOrigin(copy);
				const auto existing = project.audioEvents.find(copy.id);
				if (const auto from = ids.find(event->crossfade.from); from != ids.end())
					copy.crossfade.from = from->second;
				else if (existing != project.audioEvents.end() && !inPart(existing->second.crossfade.from, part))
					copy.crossfade = existing->second.crossfade;
				else
					copy.crossfade = Crossfade();
				if (existing != project.audioEvents.end())
				{
					copy.front = existing->second.front;
					copy.rank = existing->second.rank;
					if (!(copy == existing->second))
					{
						existing->second = copy;
						context.emit("audioEvent.changed", {{"event", toJson(copy)}});
					}
					continue;
				}
				const auto place = places.find(frontOf(*event));
				copy.front = place != places.end() ? place->second : 0;
				context.emit("audioEvent.added", {{"event", toJson(copy)}});
				project.audioEvents[copy.id] = copy;
			}
		}
	}

	void removeEvents(Project& project, const std::vector<ObjectId>& events, CommandContext& context)
	{
		for (const Item& item : itemsFrom(project, {{"events", events}}, true))
			removeItem(project, item, 0, context);
	}

	void syncSharedParts(const SharedParts& before, Project& project, CommandContext& context)
	{
		// The first part of each group whose contents changed is what the group now holds.
		std::map<ObjectId, const AudioPart*> audioSources;
		std::map<ObjectId, int> audioMembers;
		const EventsByPart wasIn = byPart(before.audioEvents, before.audioParts);
		const EventsByPart isIn = byPart(project.audioEvents, project.audioParts);
		for (const auto& [id, part] : project.audioParts)
		{
			if (part.shared == 0)
				continue;
			++audioMembers[part.shared];
			const auto old = before.audioParts.find(id);
			if (old != before.audioParts.end() && old->second.shared == part.shared &&
				audioSources.count(part.shared) == 0 &&
				contentsOf(before.audioEvents, wasIn, old->second) != contentsOf(project.audioEvents, isIn, part))
				audioSources[part.shared] = &part;
		}
		for (auto& [id, part] : project.audioParts)
		{
			if (part.shared == 0)
				continue;
			if (audioMembers[part.shared] < 2)
			{
				part.shared = 0; // the last of its copies is a part like any other
				context.emit("audioPart.changed", {{"part", toJson(part)}});
			}
			else if (const auto source = audioSources.find(part.shared);
				source != audioSources.end() && source->second != &part)
			{
				copyContents(before, project, *source->second, part, context);
			}
		}
		std::map<ObjectId, const MidiPart*> sources;
		std::map<ObjectId, int> members;
		for (const auto& [id, part] : project.midiParts)
		{
			if (part.shared == 0)
				continue;
			++members[part.shared];
			const auto old = before.midiParts.find(id);
			if (old != before.midiParts.end() && old->second.shared == part.shared && sources.count(part.shared) == 0 &&
				!sameContents(old->second, part))
				sources[part.shared] = &part;
		}
		for (auto& [id, part] : project.midiParts)
		{
			if (part.shared == 0)
				continue;
			bool changed = false;
			if (members[part.shared] < 2)
			{
				part.shared = 0; // the last of its copies is a part like any other
				changed = true;
			}
			else if (const auto source = sources.find(part.shared);
				source != sources.end() && source->second != &part && !sameContents(*source->second, part))
			{
				copyContents(*source->second, part);
				changed = true;
			}
			if (changed)
				context.emit("midiPart.changed", {{"part", toJson(part)}});
		}
	}

	void syncStashedSharedParts(Track& track)
	{
		for (TrackVersion& version : track.versions)
		{
			std::map<ObjectId, AudioEvent> events;
			for (const AudioEvent& event : version.audioEvents)
				events[event.id] = event;
			std::map<ObjectId, const AudioPart*> sources; // the copy with the lowest id of each group
			for (const AudioPart& part : version.audioParts)
				if (part.shared != 0)
					if (const AudioPart*& source = sources[part.shared]; source == nullptr || part.id < source->id)
						source = &part;
			for (const AudioPart& part : version.audioParts)
			{
				if (part.shared == 0 || sources.at(part.shared) == &part)
					continue;
				const AudioPart& source = *sources.at(part.shared);
				for (const auto& [from, to] : pairedEvents(events, source, events, part))
					events.at(to).position.value =
						part.position.value + events.at(from).position.value - source.position.value;
			}
			for (AudioEvent& event : version.audioEvents)
				event = events.at(event.id);
		}
	}

	SharedParts sharedPartsOf(const Project& project)
	{
		SharedParts shared;
		for (const auto& [id, part] : project.midiParts)
			if (part.shared != 0)
				shared.midiParts.emplace_hint(shared.midiParts.end(), id, part);
		for (const auto& [id, part] : project.audioParts)
			if (part.shared != 0)
				shared.audioParts.emplace_hint(shared.audioParts.end(), id, part);
		if (!shared.audioParts.empty())
			for (const auto& [id, event] : project.audioEvents)
				if (shared.audioParts.count(event.part) != 0)
					shared.audioEvents.emplace_hint(shared.audioEvents.end(), id, event);
		return shared;
	}

	void ProjectModel::registerEventEditCommands(Engine& engine)
	{
		const Json shift = {{"delta", integer()}, {"ticks", integer()}};
		Json moveParameters = shift;
		moveParameters["events"] = events();
		moveParameters["track"] = integer();
		moveParameters["tracks"] = events();
		moveParameters["wholeGroups"] = boolean();
		const std::string wholeGroups =
			" With wholeGroups, the other events of their groups (event.group) too, as the project window edits them.";
		addEdit(engine,
			{"event.move", 1,
				"Moves audio events, MIDI parts and video events (events, by id) by delta project samples or by "
				"ticks, which are "
				"exact on musical tracks, keeping their positions relative to each other, and onto track if given, or "
				"each onto its own of tracks, which must be of their type. Locked events don't move." +
					wholeGroups + " Those stay on their tracks. Returns the events.",
				schema(moveParameters, {"events"}), eventsResult(), false},
			"Move", [this](Project& project, CommandContext& context)
			{ return moveEvents(project, context, m_automationSettings.followsEvents); });

		Json copyParameters = moveParameters;
		copyParameters["shared"] = boolean();
		addEdit(engine,
			{"event.copy", 1,
				"Copies audio events, MIDI parts and video events, moved by delta project samples or by ticks and onto "
				"track as "
				"event.move moves them. Copies of audio events play the same clip; shared copies of MIDI parts share "
				"their notes and controllers with the original, those of audio parts their events, so that editing "
				"one edits all. Copies of several events of a group form a group of their own." +
					wholeGroups + " Returns the copies.",
				schema(copyParameters, {"events"}), eventsResult(), false},
			"Copy", copyEvents);

		addEdit(engine,
			{"event.duplicate", 1,
				"Duplicates audio events, MIDI parts and video events count times (default 1, at most 1000; Edit > "
				"Repeat) "
				"one after the other, from the end of the last one, keeping their positions relative to each other; "
				"shared makes shared copies of parts. Each round's copies of a group form a group of their own." +
					wholeGroups + " Returns the copies.",
				schema({{"events", events()}, {"count", integer()}, {"shared", boolean()}, {"wholeGroups", boolean()}},
					{"events"}),
				eventsResult(), false},
			"Duplicate", duplicateEvents);

		addEdit(engine,
			{"event.fillLoop", 1,
				"Fills the range from start to end (project samples, default the locators) with copies of audio "
				"events, MIDI parts and video events, one after the other on the grid of their length, cutting the "
				"last one at "
				"end. shared makes shared copies of parts. Each round's copies of a group form a group of their own." +
					wholeGroups + " Returns the copies.",
				schema({{"events", events()}, {"start", integer()}, {"end", integer()}, {"shared", boolean()},
						   {"wholeGroups", boolean()}},
					{"events"}),
				eventsResult(), false},
			"Fill Loop", fillLoop);

		Json resizeParameters = shift;
		resizeParameters["events"] = events();
		resizeParameters["edge"] = {{"type", "string"}, {"enum", {"start", "end"}}};
		resizeParameters["mode"] = {{"type", "string"}, {"enum", {"normal", "moveContents", "timeStretch"}}};
		resizeParameters["zeroCrossing"] = boolean();
		resizeParameters["takes"] = boolean();
		resizeParameters["wholeGroups"] = boolean();
		addEdit(engine,
			{"event.resize", 1,
				"Moves the start or the end (edge) of audio events, MIDI parts and video events by delta project "
				"samples or by ticks, within the clip and at least a sample frame or a tick long. normal sizing (the "
				"default) "
				"reveals or hides content; moveContents moves the content with the edge; for a video event, trimming "
				"the start advances or retreats its offset by whole frames, never before the video's first frame, and "
				"timeStretch is refused. A MIDI part's notes and "
				"controllers that end up before its start are hidden (hiddenNotes and hiddenControllers in "
				"project.get, at negative positions): they don't play and nothing edits them until the part is sized "
				"so that they start in it again; a pattern event's pattern stays in place "
				"(patternOffset) as its notes do. timeStretch stretches the content to the new length: an audio event "
				"plays the same section of its clip slower or faster at the same pitch, by the stretch of its clip's "
				"warp, and stops where its audio would play more than 4 times or less than a quarter as long (0.1 "
				"to 100 times with the spectral presets); a clip "
				"that other events play too is copied first, so that they don't change. An audio part's events and a "
				"MIDI part's notes, controllers and note expression move and stretch with it; pattern events size "
				"normally. With zeroCrossing, normal sizing moves audio "
				"events' edges to the nearest point within 50 ms where the audio crosses zero. Locked events don't "
				"change. With takes, as the comp tool sizes them (reference manual p. 229), the edge moves on every "
				"unlocked event and part on the track that starts and ends with a named one, on any lane, and where "
				"others lie right beside it, as after a split, their facing edges move too, all to the same place; it "
				"stops at the next take, so that none come to overlap. takes sizes normally and leaves zeroCrossing "
				"out." +
					wholeGroups + " Returns the events, with takes all those sized.",
				schema(resizeParameters, {"events", "edge"}), eventsResult(), false},
			"Resize", resizeEvents);

		const Json objects = {{"type", "array"}, {"items", {{"type", "object"}}}};
		addEdit(engine,
			{"event.previewResize", 1,
				"Tells what event.resize with the same parameters would make of the events, without changing them: "
				"the audio events, audio parts (with their audio events), MIDI parts and video events as project.get "
				"lists them. An event whose clip timeStretch would copy names the clip it plays now. The event display "
				"shows it while an edge is dragged. Fails where event.resize would.",
				schema(resizeParameters, {"events", "edge"}),
				schema({{"audioEvents", objects}, {"audioParts", objects}, {"midiParts", objects},
						   {"videoEvents", objects}},
					{"audioEvents", "audioParts", "midiParts", "videoEvents"}),
				true},
			{}, [](Project& project, CommandContext& context) { return preview(project, context, resizeEvents); });

		Json slipParameters = shift;
		slipParameters["events"] = events();
		slipParameters["wholeGroups"] = boolean();
		addEdit(engine,
			{"event.slip", 1,
				"Slip Event Content: moves the content of audio events, audio parts, MIDI parts and video events by "
				"delta project samples or by ticks, later (above 0) or earlier, while they start and end where they "
				"do; a video event's offset moves by whole frames, within the video. An audio "
				"event's content stops where its clip starts or ends, so one that plays its whole clip doesn't change; "
				"an audio part's events move, none before the project start; a MIDI part's notes, controllers and note "
				"expression move, hidden while they lie before its start (event.resize), and a pattern event's "
				"pattern. "
				"An audio part or MIDI part leaves its shared copies. Locked events don't change." +
					wholeGroups + " Returns the events.",
				schema(slipParameters, {"events"}), eventsResult(), false},
			"Slip Event Content", slipEvents);

		addEdit(engine,
			{"event.previewSlip", 1,
				"Tells what event.slip with the same parameters would make of the events, without changing them, as "
				"event.previewResize does for event.resize. Fails where event.slip would.",
				schema(slipParameters, {"events"}),
				schema({{"audioEvents", objects}, {"audioParts", objects}, {"midiParts", objects},
						   {"videoEvents", objects}},
					{"audioEvents", "audioParts", "midiParts", "videoEvents"}),
				true},
			{}, [](Project& project, CommandContext& context) { return preview(project, context, slipEvents); });

		addEdit(engine,
			{"event.split", 1,
				"Splits audio events, MIDI parts and video events at positions (project samples): events, or without "
				"it every unlocked one that a position cuts; the piece of a video event after the split starts the "
				"frames further into the video where the cut lies. A MIDI part's notes stay in the part they start in, "
				"or with "
				"splitNotes are cut in two, the rest with the expression from the cut on. With zeroCrossing, audio "
				"events split at the nearest point within 50 ms "
				"and inside the event where their audio crosses zero. The pieces of a pattern event continue its "
				"pattern (patternOffset). The piece of a quantized audio event after the split keeps where it "
				"was before quantizing, shifted by the split, so that quantize.reset puts both pieces back, or "
				"removes the piece after a split past the original's length, which has nothing of it. "
				"Where a position cuts several events of a group (event.group), the pieces after it form a group of "
				"their own." +
					wholeGroups + " Returns the new events after the splits.",
				schema({{"events", events()}, {"positions", {{"type", "array"}, {"items", integer()}}},
						   {"splitNotes", boolean()}, {"zeroCrossing", boolean()}, {"wholeGroups", boolean()}},
					{"positions"}),
				eventsResult(), false},
			"Split", splitEvents);

		addEdit(engine,
			{"event.glue", 1,
				"Glues audio events and parts or MIDI parts of one track together; video events can't be glued. Audio "
				"events that continue each "
				"other in the same clip, as after a split, become one event; other audio events and audio parts "
				"become one audio part from the first start to the last end, the first of the parts or a new one, "
				"holding all their events. MIDI parts become the first of them, from the first start to the last "
				"end, with all their notes and controllers; it keeps its transpose and velocity, and the notes of the "
				"others get the difference of the transpose and velocity their part plays them with — the transpose at "
				"each note's position, as Keep Transpose in Octave Range folds a part's own transpose into the global "
				"transposition it plays with, and the velocity divided by the track's velocity compression — so that "
				"they play as before as far as velocities from 1 to 127 allow; their poly pressure moves with the note "
				"it presses (refused if that would transpose a note or poly pressure beyond 0 to 127). Pattern events "
				"that continue the first one's pattern, as the pieces of a split do, stay that pattern event; "
				"otherwise the pattern events' steps become notes of the glued part, as they played. "
				"Refused for audio events that continue each other but follow global transpose differently, by their "
				"root key or Global Transpose, transpose differently by their own transpose, or have a different "
				"phase, and for MIDI parts that follow global transpose differently: the glued event or part keeps "
				"the first one's, so the others would play at another pitch, or with the other sign (audioEvent.set, "
				"midiPart.set). Returns the event or part.",
				schema({{"events", events()}}, {"events"}), schema({{"event", integer()}}, {"event"}), false},
			"Glue", glueEvents);

		addEdit(engine,
			{"event.set", 1,
				"Mutes or unmutes, locks or unlocks, colors and renames (name) audio events and parts; video events "
				"take "
				"only lock (mute, name, color, lane and invertPhase are refused for them). An audio "
				"event's name is its own, shown instead of its clip's; an empty one shows its clip's again. Muted "
				"ones don't play; "
				"locked ones can't be moved, resized, split, glued or removed by the event commands. color (#rrggbb) "
				"is a color of their own; null makes them follow their track's color again. lane puts them on that "
				"lane of their track, from 0, as cycle recordings put their takes (recording.add); audio events in an "
				"audio part on that lane of the part, as the audio part editor shows them. Locked ones stay on their "
				"lane: lane is refused for them unless lock false unlocks them in the same call. invertPhase inverts "
				"the phase of the audio events among them, or gives them their phase back (reference manual pp. "
				"276-277); parts and MIDI parts have no phase of their own and stay as they are." +
					wholeGroups + " Returns the events.",
				schema(
					{{"events", events()}, {"mute", boolean()}, {"lock", boolean()}, {"name", {{"type", "string"}}},
						{"color", {{"type", {"string", "null"}}}}, {"invertPhase", boolean()},
						{"lane", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000}}}, {"wholeGroups", boolean()}},
					{"events"}),
				eventsResult(), false},
			"Change events", setEvents);

		addEdit(engine,
			{"event.group", 1,
				"Groups audio events, audio parts and MIDI parts on the same or different tracks (Edit > Group), with "
				"the events they are grouped with already: they get a new group id (group in project.get). The project "
				"window selects and edits them together, and so do the event commands with wholeGroups, but for events "
				"on tracks in a folder with Group Editing, which overrides groups. Audio events in an audio part can't "
				"be grouped, the part can. Needs at least two events. Returns the group's id and events.",
				schema({{"events", events()}}, {"events"}),
				schema({{"group", integer()}, {"events", events()}}, {"group", "events"}), false},
			"Group", groupEvents);

		addEdit(engine,
			{"event.ungroup", 1,
				"Dissolves the groups that the events are in (Edit > Ungroup). Fails if none of them is grouped. "
				"Returns the events that were grouped.",
				schema({{"events", events()}}, {"events"}), eventsResult(), false},
			"Ungroup", ungroupEvents);

		addEdit(engine,
			{"event.toFront", 1,
				"Brings takes to the front (To Front, the comp tool's click): audio events, and the audio events of "
				"audio parts, play where they overlap other events on their track, as if added last (their front in "
				"project.get), keeping the order they were stacked in among them; MIDI parts are unmuted, and the MIDI "
				"parts on their track's other lanes that they overlap are muted. Returns the events.",
				schema({{"events", events()}}, {"events"}), eventsResult(), false},
			"To Front", bringToFront);

		addEdit(engine,
			{"event.toBack", 1,
				"Sends audio events, and the audio events of audio parts, behind every other event on their track "
				"(Events to Back), so that the others play where they overlap (their front and rank in project.get), "
				"keeping the order they were stacked in among them. MIDI parts all play where they overlap, so they "
				"stay as they are. Returns the events.",
				schema({{"events", events()}}, {"events"}), eventsResult(), false},
			"To Back", sendToBack);

		addEdit(engine,
			{"event.comp", 1,
				"Comps a track's takes (the comp tool's drag on a lane): splits every unlocked audio event and part "
				"and MIDI part on track at start and end (project samples), then brings what lies on lane between "
				"them to the front, as event.toFront does. Audio takes on the lane that go on in each other there, "
				"without a gap, a fade or a difference between them, become one, and those on the other lanes too if "
				"the lane's cover the whole range, so a comp glues the splits in it. With part (an audio part on the "
				"track), only that part's "
				"events split and come to the front, and the part stays whole (the comp tool in the audio part "
				"editor). Returns the events brought to the front.",
				schema({{"track", integer()}, {"lane", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000}}},
						   {"start", integer()}, {"end", integer()}, {"part", integer()}},
					{"track", "lane", "start", "end"}),
				eventsResult(), false},
			"Comp", comp);

		addEdit(engine,
			{"event.remove", 1,
				"Removes audio events, MIDI parts and video events. Locked ones can't be removed." + wholeGroups,
				schema({{"events", events()}, {"wholeGroups", boolean()}}, {"events"}), {{"type", "object"}}, false},
			"Delete", removeCommand);

		addEdit(engine,
			{"event.get", 1,
				"Tells where audio events and parts are, as the info line shows them: for each its kind (audio, "
				"audioPart, midi or video), track, name (an audio event's clip's; a video event's media file's), "
				"start, "
				"end and length in project samples, "
				"start and end "

				"in ticks, mute, lock, lane, its shared copies' group (shared, 0: none), its group "
				"(event.group, 0: none), its own color (null: it follows its "
				"track's) and, for an audio event, whether its phase is inverted.",
				schema({{"events", events()}}, {"events"}),
				schema({{"events", {{"type", "array"}, {"items", {{"type", "object"}}}}}}, {"events"}), true},
			{}, eventInfo);

		addEdit(engine,
			{"event.setSnapPoint", 1,
				"Sets audio events' snap point at position (project samples, default the project cursor), which "
				"must be inside each of them (Snap Point to Cursor): where the event snaps to the grid when it moves, "
				"and attracts other events. It is a point in the clip, so it stays with the audio when the event is "
				"resized or split. Returns the events.",
				schema({{"events", events()}, {"position", integer()}}, {"events"}), eventsResult(), false},
			"Snap Point to Cursor", setSnapPoints);

		addEdit(engine,
			{"event.shuffle", 1,
				"Shuffle (snap type shuffle): events that adjoin each other on one track change places with the "
				"events that adjoin them. They go where position (project samples, where the first of them would "
				"start) puts them: after each other event whose middle it is past. The others close up and make room, "
				"so the row keeps its start and has no gaps. Locked events end the row. Returns the events.",
				schema({{"events", events()}, {"position", integer()}}, {"events", "position"}), eventsResult(), false},
			"Shuffle", shuffleEvents);

		addEdit(engine,
			{"event.toPart", 1,
				"Events to Part (Audio menu): puts audio events (events, by id) into a new audio part on their track, "
				"from the first start to the last end; events on several tracks make a part on each. Events already "
				"in a part, and locked ones, are refused. The part is on the track's first lane, and the events keep "
				"their lane numbers, now lanes of the part (the audio part editor's). Returns the parts in events.",
				schema({{"events", events()}}, {"events"}), eventsResult(), false},
			"Events to Part", eventsToPart);

		addEdit(engine,
			{"event.dissolvePart", 1,
				"Dissolve Part (Audio menu): removes audio parts (events, by id) and makes their audio events events "
				"of their own on the track, cut at the part's edges so that they play as they did, muted if the part "
				"was; events the part hid entirely are removed. Locked parts are refused. The events keep their lane "
				"numbers, now lanes of the "
				"track. Returns the events.",
				schema({{"events", events()}}, {"events"}), eventsResult(), false},
			"Dissolve Part", dissolveParts);

		addEdit(engine,
			{"event.toRealCopy", 1,

				"Converts shared copies to real copies: a MIDI part gets notes and controllers of its own, an audio "
				"event a clip of its own, and an audio part leaves its shared copies and gives each of its events one. "
				"Returns the events.",
				schema({{"events", events()}}, {"events"}), eventsResult(), false},
			"Convert to Real Copy", toRealCopy);

		// Locate Next and Previous Event (reference manual p. 302).
		for (const bool next : {true, false})
			addControl(engine,
				{next ? "event.locateNext" : "event.locatePrevious", 1,
					next ? "Moves the project cursor to the next start or end after it of an audio event or part or a "
						   "MIDI part on tracks (ids, at least one), such as the selected ones (N, reference manual "
						   "p. 302). Without one the cursor stays and event is null. Returns the event and the cursor "
						   "in samples."
						 : "Moves the project cursor to the previous start or end before it of an audio event or part "
						   "or a MIDI part on tracks (B, reference manual p. 302), like event.locateNext.",
					schema({{"tracks", {{"type", "array"}, {"items", integer()}, {"minItems", 1}}}}, {"tracks"}),
					schema(
						{{"event", {{"type", {"integer", "null"}}}}, {"position", integer()}}, {"event", "position"}),
					false},
				[this, next](CommandContext& context) { return locateEvent(m_project, context, next); });

		registerRangeEditCommands(engine);
	}

	Json ProjectModel::setRangeClipboard(RangeClipboard clipboard, CommandContext& context)
	{
		// The project cursor when the clipboard was copied, for range.paste relative.
		clipboard.cursor = context.call("transport.get").at("position").get<time::Samples>();
		Json result = clipboardInfo(clipboard);
		m_clipboard = std::make_shared<const RangeClipboard>(std::move(clipboard));
		// The notes it copied are what a paste on a controller lane makes modulation of (#737, p. 1180).
		m_laneClipboard = std::make_shared<const LaneClipboard>(LaneClipboard{{}, m_clipboard->midiParts});
		context.emit("rangeClipboard.changed", result);
		return result;
	}

	void ProjectModel::registerRangeEditCommands(Engine& engine)
	{
		const std::string range = "the range from start to end (project samples, default the locators; an end past "
								  "2^48 means up to it) on tracks (ids, default every track and bus; a folder track "
								  "with the tracks inside it, an input or output bus with its automation)";
		const Json rangeParameters = {
			{"start", integer()}, {"end", integer()}, {"tracks", events()}, {"splitNotes", boolean()}};
		Json withTime = rangeParameters;
		withTime["time"] = boolean();
		const Json copiedResult = schema({{"events", integer()}, {"lanes", integer()}}, {"events", "lanes"});
		// range.copy and range.cut take events instead of a range (#1910).
		Json copyParameters = rangeParameters;
		copyParameters["events"] = events();
		Json cutParameters = withTime;
		cutParameters["events"] = events();
		const std::string named =
			" With events (ids) instead of a range it takes those audio events and parts, MIDI parts and video events "
			"whole, as a range from the first one's start to the last one's end on their "
			"tracks would, but without the other events there and without automation.";
		addEdit(engine,
			{"range.split", 1,
				"Splits the audio events, MIDI parts and video events on " + range +
					" at its edges; a range of no length splits at its start. Locked events stay whole; splitNotes "
					"cuts notes across an edge in two, as event.split does. The piece of a MIDI part after a cut "
					"starts with the value each controller curve (control change, poly pressure, pitch bend, channel "
					"pressure) has there, so the curves stay as they were (reference manual p. 288); this holds for "
					"every range command that cuts, but event.split doesn't add them. Returns the new events after the "
					"splits.",
				schema(rangeParameters, {}), eventsResult(), false},
			"Split Range", splitRange);

		addEdit(engine,
			{"range.crop", 1,
				"Crops the audio events, MIDI parts and video events that cross an edge of " + range +
					" to it, removing what lies outside; events entirely inside or outside it stay as they are, and "
					"so do locked ones. splitNotes as in range.split. Returns the cropped events.",
				schema(rangeParameters, {}), eventsResult(), false},
			"Crop Range", cropRange);

		// Range Tool Splits Partly Selected Events (#1910): the event display's Mute, Unmute and Invert Phase On
		// and Off on a range.
		Json withSet = rangeParameters;
		withSet["mute"] = boolean();
		withSet["invertPhase"] = boolean();
		withSet["whole"] = boolean();
		addEdit(engine,
			{"range.set", 1,
				"Splits the audio events and MIDI parts on " + range +
					" at its edges as range.split does (splitNotes too), then sets those in it as event.set does: "
					"mute or unmute them, or invert the phase of the audio events among them (invertPhase), which "
					"Mute, Unmute and Invert Phase On/Off on a selection range with Range Tool Splits Partly "
					"Selected Events do (reference manual pp. 276-277, 293, 1595). Locked events stay whole and are "
					"set only when they lie wholly in the range. whole true splits nothing and sets every event and "
					"part the range reaches into, whole, as Mute Source Events of a range does with that preference "
					"off (p. 1476). Those on locked tracks (track.set lock) stay as they are; a range that reaches "
					"only such ones is refused. Video events are left as they are and not split, since they can't be "
					"muted or phase-inverted. Returns the events it set.",
				schema(withSet, {}), eventsResult(), false},
			"Change events",
			[this](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				require(parameters.contains("mute") || parameters.contains("invertPhase"),
					"range.set needs mute or invertPhase");
				const Range range = rangeFrom(project, context, true);
				const bool whole = parameters.value("whole", false);
				if (!whole)
					splitRangeEvents(project, range, false, context);
				Json set = Json::array();
				std::string locked; // the name of a locked track the range reaches
				for (const Item& item : itemsOn(project, range.tracks, true, false))
				{
					const time::Samples start = samples(project, item.position());
					const time::Samples end = samples(project, endOf(project, item));
					const bool reached = start < range.end && end > range.start;
					if (trackLocked(project, item.track()))
					{
						if (reached)
							locked = project.trackById.at(item.track()).name;
						continue;
					}
					if (whole ? reached
							  : after(project, item, range.start) && !after(project, item, range.end) &&
								(!item.lock() || (start >= range.start && end <= range.end)))
						set.push_back(item.id());
				}
				require(!set.empty() || locked.empty(), locked + " is locked");
				if (set.empty())
					return Json{{"events", set}};
				Json changes = {{"events", set}};
				for (const char* name : {"mute", "invertPhase"})
					if (const auto found = parameters.find(name); found != parameters.end())
						changes[name] = *found;
				return runEdit("event.set", project, changes, context);
			});

		addEdit(engine,
			{"range.delete", 1,
				"Deletes what lies in " + range +
					": the audio events, MIDI parts and video events in it, cut at its edges (splitNotes as in "
					"range.split), and the "
					"automation in it: its points, and the curve between two points that goes across it. The "
					"automation outside keeps its curve: the value it arrives at the start with holds up to the end; "
					"with virgin territory (automation.set) the range becomes a gap instead, the point at its start a "
					"terminator. time (Delete Time) closes the gap: what comes after the range on its tracks moves "
					"back by its length, in ticks on musical tracks, and the transpose events in the range go with it, "
					"those after it moving back too, and the transposition in force at its end goes on from its "
					"start, unless the transpose track is locked. Locked events stay. Without "
					"time it also takes the range out of the markers on the marker tracks among its tracks, as out of "
					"events (reference manual p. 425): the position and cycle markers in it go, a cycle marker that "
					"reaches across one of its edges gets shorter, and one that reaches across both is split in two. "
					"The piece after the range keeps the marker's id and number, the piece before it is a new cycle "
					"marker with the first free number and the same name and color. With time every marker stays.",
				schema(withTime, {}), {{"type", "object"}}, false},
			"Delete",
			[](Project& project, CommandContext& context)
			{
				const Range range = rangeFrom(project, context, true);
				const bool closes = context.parameters().value("time", false);
				deleteRange(project, range, closes, context);
				if (!closes)
					cutMarkers(project, range, context);
				return Json::object();
			});

		add(engine,
			{"automation.delete", 1,
				"Deletes automation (the automation panel's Automation Functions menu, reference manual p. 889), one "
				"undo step. With start and end (project samples, default the locators), the automation in the range "
				"of the lanes of tracks (ids of tracks and of input and output busses, default every one) or of lanes "
				"(ids of automation lanes, instead of tracks) is cut out as range.delete cuts it: its points, "
				"and the curve between two points that goes across it, the automation outside keeping its curve, "
				"the value it arrives at the start with holding up to the end; with virgin territory (automation.set) "
				"the range becomes a gap instead, the point at its start a terminator. Without start and end, the "
				"lanes themselves go with their points (Delete All Automation in Project, Delete "
				"Automation of Selected Tracks, Delete Automation in Range). A range that deletes nothing changes "
				"nothing and leaves no undo step.",
				schema(
					{{"tracks", {{"type", "array"}, {"items", integer()}}},
						{"lanes", {{"type", "array"}, {"items", integer()}}}, {"start", integer()}, {"end", integer()}},
					{}),
				Json::object(), false},
			deleteAutomation);

		addEdit(engine,
			{"automation.fillGaps", 1,
				"Fills the gaps in the automation curves of tracks (ids of tracks and of input and output busses, "
				"default every one), the automation panel's "
				"Fill Gaps on Selected Tracks and Fill Gaps with Current Value (Selected Tracks) (reference manual "
				"p. 889), one undo step. A gap between two sections of a lane's curve, from a terminator point to the "
				"next point, gets the value of the terminator, which no longer ends the curve, written across it up to "
				"one millisecond before the next section's first point, from where the curve ramps to it. With "
				"currentValue (default false) the gap gets the parameter's current value (its static value, as "
				"automationLane.targets lists it) instead, the curve jumping to it at the gap's start; a MIDI "
				"channel's CC 7 and CC 10 lanes that play on its MIDI channel get its midiVolume and midiPan "
				"(channel.set, 0 to "
				"1 as the lane's values) when they are set, and other lanes of MIDI controllers, pitch bend and "
				"pressure, which have no static value, keep the terminator's value. A lane with a gap to fill gets "
				"its trim curve frozen first (automation.freezeTrim), so that the gap plays that value; lanes without "
				"one keep theirs. Gaps before a lane's first and "
				"after its last point (virgin territory, automation.set) stay. Returns how many gaps it filled; with "
				"none it changes nothing and leaves no undo step.",
				schema({{"tracks", {{"type", "array"}, {"items", integer()}}}, {"currentValue", {{"type", "boolean"}}}},
					{}),
				{{"type", "object"}, {"properties", {{"gaps", integer()}}}, {"required", {"gaps"}}}, false},
			"Fill Automation Gaps", fillAutomationGaps);

		addEdit(engine,
			{"range.insertSilence", 1,
				"Inserts silence as long as " + range +
					" at its start: what lies on its tracks from the start on, cut there, moves later by the range's "
					"length, in ticks on musical tracks, and the automation holds the value it arrives at the start "
					"with over the silence. The transpose events from the start on move later too, unless the "
					"transpose track is locked. Locked events stay.",
				schema(rangeParameters, {}), {{"type", "object"}}, false},
			"Insert Silence", insertSilence);

		addControl(engine,
			{"range.copy", 1,
				"Copies " + range +
					" to the range clipboard for range.paste: the audio events, MIDI parts and video events in it, cut "
					"at its edges "
					"(splitNotes as in range.split), and the automation in it with the curve's values at the edges. "
					"Without start, end and tracks it is Global Copy: everything between the locators." +
					named +
					" Changes nothing in the project. Returns how many events and parts and automation lanes it "
					"copied, which rangeClipboard.changed announces.",
				schema(copyParameters, {}), copiedResult, false},
			[this](CommandContext& context)
			{
				return setRangeClipboard(context.parameters().contains("events")
						? clipboardOf(m_project, namedEvents(m_project, context, false))
						: copyRange(m_project, rangeFrom(m_project, context, true), true),
					context);
			});

		addEdit(engine,
			{"range.cut", 1,
				"Copies " + range +
					" to the range clipboard as range.copy does, then deletes it as range.delete does; time (Cut Time) "
					"closes the gap. Without time it takes the range out of the markers as range.delete does; markers "
					"don't go to the clipboard. Locked events stay where they are and "
					"aren't copied." +
					named +
					" It removes them as event.remove does, and refuses locked ones. Returns how many events and "
					"parts and automation lanes it copied, which rangeClipboard.changed announces.",
				schema(cutParameters, {}), copiedResult, false},
			"Cut",
			[this](Project& project, CommandContext& context)
			{
				if (context.parameters().contains("events"))
				{
					const std::vector<Item> items = namedEvents(project, context, true);
					RangeClipboard clipboard = clipboardOf(project, items);
					for (const Item& item : items)
						removeItem(project, item, 0, context);
					return setRangeClipboard(std::move(clipboard), context);
				}
				const Range cut = rangeFrom(project, context, true);
				const bool closes = context.parameters().value("time", false);
				// Locked events stay where they are, so they aren't cut: a paste would add them again.
				RangeClipboard clipboard = copyRange(project, cut, false);
				deleteRange(project, cut, closes, context);
				if (!closes)
					cutMarkers(project, cut, context);
				return setRangeClipboard(std::move(clipboard), context);
			});

		addEdit(engine,
			{"range.paste", 1,
				"Pastes the range clipboard (range.copy, range.cut) at position (project samples, default the project "
				"cursor), or at positionTicks, a tick of the tempo map, or with origin (Paste at Origin) where it was "
				"copied from, or with relative (Paste Relative to Cursor, reference manual p. 270) at the project "
				"cursor plus the distance it had from the cursor when it was copied: onto the tracks it was copied "
				"from, or onto "
				"track and the tracks below it in the project's order that aren't hidden (trackVisibility.set), one "
				"for each copied track, which must take the copied events; a folded folder (trackLayout.set) counts "
				"as one track there, and the tracks inside one that were copied go into the tracks inside the one "
				"they land on, in their order. What started where the copied range starts "
				"lands at position exactly (of several, the first in ticks), at positionTicks on that tick, and "
				"everything on musical tracks moves by the same ticks, keeping its distance from that on every track. "
				"Audio events and MIDI parts come as unlocked real copies; automation replaces the curve where it "
				"lands, on a lane of the same parameter, that of a bus on the bus. time (Paste Time) first makes room "
				"as long as the copied "
				"range, as range.insertSilence does. Paste (p. 270) goes onto the selected track: selectedTrack, "
				"instead of track, pastes from it on as track does, but a copied track that finds no track there, or "
				"one that can't take what was copied from it, goes onto the track it came from. With snap a "
				"clipboard of events (range.copy with events) lands with the snap point of its first audio event that "
				"isn't in a part, or that event's start, at position or the cursor; snap with positionTicks, origin or "
				"relative is refused. A clipboard copied at another sample rate than the project's is refused. "
				"Returns the new events.",
				schema({{"position", integer()}, {"positionTicks", integer()}, {"origin", boolean()},
						   {"relative", boolean()}, {"track", integer()}, {"selectedTrack", integer()},
						   {"snap", boolean()}, {"time", boolean()}},
					{}),
				eventsResult(), false},
			"Paste", [this](Project& project, CommandContext& context)
			{ return pasteRange(project, context, m_clipboard.get()); });

		const Json fillParameters = {{"start", integer()}, {"end", integer()}, {"splitNotes", boolean()},
			{"track", integer()}, {"selectedTrack", integer()}};
		addEdit(engine,
			{"range.fill", 1,
				"Fill Range from Clipboard (reference manual p. 273): fills the range from start to end (project "
				"samples, "
				"default the locators) with copies of the range clipboard (range.copy, range.cut), one after the other "
				"from the range's start, as many as fit; the last one is cut at the range's end (splitNotes as in "
				"range.split). Each copy is pasted as range.paste pastes, onto the tracks it was copied from or from "
				"track or selectedTrack on down, over what is there, its automation replacing the curve. Copies with "
				"an event on a musical track follow each other in ticks, others in samples. At most 1000 copies. "
				"Returns the new events.",
				schema(fillParameters, {}), eventsResult(), false},
			"Fill Range", [this](Project& project, CommandContext& context)
			{ return fillRange(project, context, m_clipboard.get()); });

		const Json cutSideSchema = schema(
			{{"position", integer()}, {"tracks", events()}, {"events", events()}, {"splitNotes", boolean()}}, {});
		const auto cutSideText = [](const std::string& name, const std::string& side, const std::string& edge)
		{
			return name + " (reference manual p. 269): deletes everything " + side +
				" position (project samples, default the project cursor; for a selection range its " + edge +
				") on tracks (ids, default every track and bus; a folder track with the tracks inside it, a bus with "
				"its automation) as range.delete does: the audio events, MIDI parts and video events there, those that "
				"cross the "
				"position cut to what is left (splitNotes as in range.split), the automation, and the markers of the "
				"marker tracks among the tracks. With events (ids) instead of tracks it takes only those audio events "
				"and parts and MIDI parts, no automation and no markers. Locked events stay as they are. Returns the "
				"events left of those it takes.";
		};
		addEdit(engine,
			{"range.cutHead", 1, cutSideText("Cut Head", "before", "start"), cutSideSchema, eventsResult(), false},
			"Cut Head", [](Project& project, CommandContext& context) { return cutSide(project, context, false); });
		addEdit(engine,
			{"range.cutTail", 1, cutSideText("Cut Tail", "after", "end"), cutSideSchema, eventsResult(), false},
			"Cut Tail", [](Project& project, CommandContext& context) { return cutSide(project, context, true); });

		Json withPosition = rangeParameters;
		withPosition["position"] = integer();
		withPosition["positionTicks"] = integer();
		withPosition["copy"] = boolean();
		withPosition["track"] = integer();
		addEdit(engine,
			{"range.move", 1,
				"Moves what lies in " + range +
					" to position (project samples), or to positionTicks, a tick of the tempo map, as dragging a "
					"selection range does (reference manual p. 291), without the range clipboard: on the same tracks, "
					"or with track onto other tracks, the range's top track onto track and each of the others as many "
					"tracks further on in the project's order of tracks that aren't hidden (trackVisibility.set), "
					"which must take the events moved there; a folded folder (trackLayout.set) counts as one track "
					"there, and the range's tracks inside one go into the tracks inside the one they land on, in their "
					"order. Cut at its edges (splitNotes as in range.split), what "
					"lies in it moves by position minus start, in ticks on musical tracks (video events on video "
					"tracks too), where what starts at start "
					"lands at position exactly (of several, the first in ticks), at positionTicks on that tick, and "
					"everything on musical tracks moves by the same ticks, keeping its distance from that on every "
					"track. Give position or positionTicks. What moves keeps its id, but the cuts make new pieces: of "
					"an event or part that starts before the range the piece in it is new, of one that ends after it "
					"the piece after the range. The crossfades between moved events stay, and so do shared copies of "
					"MIDI parts that the range holds whole; a crossfade between a moved event and one that stays ends, "
					"and a shared copy cut at an edge becomes a real copy. The automation in it is cut out as "
					"range.delete does and pasted at position as range.paste does. copy (Alt, p. 432) leaves the range "
					"as it is and pastes a copy as range.paste does: real copies with new ids. Either way the audio "
					"that lands comes in front of the events there, in the order it was stacked. Locked events stay "
					"where they are and aren't copied. Returns the moved events, or the copies.",
				schema(withPosition, {}), eventsResult(), false},
			"Move Range",
			[](Project& project, CommandContext& context)
			{
				const Range range = rangeFrom(project, context, true);
				const Json& parameters = context.parameters();
				const Destination to = destinationFrom(project, parameters, std::nullopt);
				const std::vector<ObjectId> onto = parameters.contains("track")
					? movedTracks(project, range.tracks, parameters.at("track").get<ObjectId>())
					: range.tracks;
				if (!parameters.value("copy", false))
					return moveRange(project, range, to.at, to.tick, onto, context);
				// Locked events aren't copied, as they don't move; nor are the events of a locked audio part.
				const RangeClipboard copied = copyRange(project, range, false);
				return Json{{"events", idsOf(pasteClipboard(project, copied, onto, to.at, to.tick, context))}};
			});

		addEdit(engine,
			{"arranger.flatten", 1,
				"Flatten Chain (#167): makes the project play the arranger chain (default: the active one) linearly. "
				"From the start of the chain's first event on, every track's events, parts and automation and "
				"the busses' automation are replaced by the chain's sections, each step's event as often as it "
				"repeats, one after the other; "
				"what lies before stays, and so do locked events. The parts of an event's repeats are shared copies "
				"of those of its first section, or with realCopies (Make Real Event Copies) real copies. MIDI notes "
				"that cross a "
				"section's edges are cut there; with dontSplit (Don't Split Events) a section has only the notes "
				"that start and end in it. Without keepTrack (Keep Arranger Track) the arranger track goes; with it, "
				"it has an event per section where it now is and one chain that plays them in order, and with "
				"renameEvents (Rename Arranger Events) each of those events has a number after its name, how often "
				"its event came so far (A 1, B 1, A 2). One undo step. Returns where the flattened chain starts and "
				"ends, in samples. "
				"The flatten options' Source and Destination (reference manual pp. 408-409) say which chains are "
				"flattened and where the result goes: source current (the default; with chain, that chain) flattens "
				"into this project, source checked (with chains, the ids of the checked chains) or all flattens each "
				"of those chains, and with destination newProject each into a new project of its own instead: a copy "
				"of the project, flattened, saved as a .dawproject file in folder (default: the project file's "
				"folder, else the settings folder, and the project must have a file or folder be given), with "
				"embedMedia as project.save has it. The new project is named after the project's file, or after the "
				"project itself when it has none, with useChainName after its chain, with appendChainName with the "
				"chain name appended, and with addNumber with the next "
				"free number after its name (also when the plain name is taken, so that the project's own file is "
				"never overwritten). The open project stays as it is: opening a new file goes through the UI's open "
				"path, which asks about unsaved changes first. "
				"destination current (Current Project) goes with source current only. Returns also projects, the new "
				"files as {file, name, chain}, empty for destination current.",
				schema({{"chain", integer()}, {"keepTrack", boolean()}, {"dontSplit", boolean()},
						   {"renameEvents", boolean()}, {"realCopies", boolean()},
						   {"source", enumSchema({"current", "checked", "all"})}, {"chains", events()},
						   {"destination", enumSchema({"current", "newProject"})}, {"appendChainName", boolean()},
						   {"useChainName", boolean()}, {"addNumber", boolean()}, {"folder", stringSchema()},
						   {"embedMedia", boolean()}},
					{}),
				schema(
					{{"start", integer()}, {"end", integer()},
						{"projects",
							{{"type", "array"},
								{"items",
									schema({{"file", stringSchema()}, {"name", stringSchema()}, {"chain", integer()}},
										{"file", "name", "chain"})}}}},
					{"start", "end", "projects"}),
				false},
			"Flatten arranger chain",
			[this](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string source = parameters.value("source", std::string("current"));
				const std::string destination = parameters.value("destination", std::string("current"));
				const bool newProject = destination == "newProject";
				// The chains to flatten, in order.
				std::vector<const ArrangerChain*> chains;
				if (source == "current")
				{
					require(!parameters.contains("chains"), "chains goes with source checked");
					const ArrangerChain* chain = activeArrangerChain(project);
					if (parameters.contains("chain"))
					{
						const auto id = parameters.at("chain").get<ObjectId>();
						const auto found = std::find_if(project.arranger.chains.begin(), project.arranger.chains.end(),
							[id](const ArrangerChain& candidate) { return candidate.id == id; });
						require(found != project.arranger.chains.end(), "no arranger chain " + std::to_string(id));
						chain = &*found;
					}
					require(chain != nullptr && !chain->steps.empty(), "the arranger chain is empty");
					chains.push_back(chain);
				}
				else
				{
					require(!parameters.contains("chain"), "chain goes with source current");
					std::vector<ObjectId> ids;
					if (source == "checked")
					{
						ids = parameters.value("chains", std::vector<ObjectId>());
						require(!ids.empty(), "no chains checked");
					}
					else
					{
						for (const ArrangerChain& chain : project.arranger.chains)
							ids.push_back(chain.id);
					}
					for (const ObjectId id : ids)
					{
						const auto found = std::find_if(project.arranger.chains.begin(), project.arranger.chains.end(),
							[id](const ArrangerChain& candidate) { return candidate.id == id; });
						require(found != project.arranger.chains.end(), "no arranger chain " + std::to_string(id));
						require(!found->steps.empty(), "the arranger chain is empty");
						chains.push_back(&*found);
					}
				}
				if (!newProject)
				{
					require(source == "current",
						"Current Project as the destination goes with Current Chain as the source");
					for (const char* option : {"appendChainName", "useChainName", "addNumber", "folder", "embedMedia"})
						require(!parameters.contains(option),
							std::string("the new project options go with destination newProject: ") + option);
				}

				if (!newProject) // into this project, one undo step
				{
					const bool keep = parameters.value("keepTrack", false);
					Json result = flattenChain(project, context, keep);
					result["projects"] = Json::array();
					const auto track = std::find_if(project.trackById.begin(), project.trackById.end(),
						[](const auto& entry) { return entry.second.type == TrackType::Arranger; });
					if (!keep && track != project.trackById.end())
						runEdit("track.remove", project, {{"track", track->first}}, context);
					return result;
				}

				// destination newProject: every chain into a new project of its own, this one stays as it is.
				namespace fs = std::filesystem;
				fs::path folder;
				if (parameters.contains("folder"))
					folder = fs::u8path(parameters.at("folder").get<std::string>());
				else if (!projectFolder().empty())
					folder = projectFolder();
				else
					folder = m_settingsDirectory;
				require(!folder.empty(), "the project has no file yet: give folder for the new projects");
				std::error_code error;
				fs::create_directories(folder, error);
				require(!error, "can't create " + folder.u8string() + ": " + error.message());
				DawProjectSaveOptions options;
				options.embedMedia = parameters.value("embedMedia", true);
				// The new projects are named after the project's file, or after the project itself without one.
				const std::string projectName = backupName();
				const bool useChainName = parameters.value("useChainName", false);
				const bool appendChainName = parameters.value("appendChainName", false);
				const bool addNumber = parameters.value("addNumber", false);
				std::set<std::string> taken; // the folded names of the files this run makes
				Json projects = Json::array();
				Json first;
				Project saved = project;
				useSaved(saved);
				for (const ArrangerChain* chain : chains)
				{
					Project copy = saved;
					const Json inner = {{"chain", chain->id}, {"keepTrack", parameters.value("keepTrack", false)},
						{"dontSplit", parameters.value("dontSplit", false)},
						{"renameEvents", parameters.value("renameEvents", false)},
						{"realCopies", parameters.value("realCopies", false)}};
					const Json range = runEdit("arranger.flatten", copy, inner, context);
					std::string name = useChainName ? chain->name : projectName;
					if (appendChainName && !useChainName)
						name += " " + chain->name;
					name = safeFileName(name);
					const fs::path file = flattenProjectFile(folder, name, addNumber, taken);
					taken.insert(foldedName(file.filename()));
					copy.name = file.stem().u8string();
					try
					{
						saveDawProject(copy, file.u8string(), options);
					}
					catch (const std::exception& problem)
					{
						throw CommandError(problem.what());
					}
					// The new project plays this project's media and freeze files where they are: closing this one
					// without saving must not delete them while it needs them (#3318).
					if (!options.embedMedia)
						keepUsedFiles(copy);
					projects.push_back({{"file", file.u8string()}, {"name", copy.name}, {"chain", chain->id}});
					if (first.empty())
						first = range;
				}
				// The edits ran on copies: what they announced says nothing about this project.
				for (const std::string& name : context.eventNames())
					context.discardEvents(name);
				Json flattened = {{"start", first.at("start")}, {"end", first.at("end")}};
				flattened["projects"] = std::move(projects);
				return flattened;
			});

		// Copying automation to other tracks (reference manual pp. 878-879).
		const std::string between = "between start and end (project samples, default the locators)";
		addControl(engine,
			{"automation.copy", 1,
				"Copies the automation " + between +
					" for automation.paste: of every track and input and output bus (Copy Automation of All "
					"Tracks), of tracks (ids of tracks and busses, Copy Automation of Selected Tracks) or of lanes "
					"(ids, Copy Automation of Selected Parameters), each lane with points with the curve's values at "
					"the range's edges, as it plays with its trim curve. It has a clipboard of its own, "
					"apart from range.copy's, which a new or loaded project empties. Changes nothing in the project. "
					"Returns how many lanes it copied, which the event automation.copied has too.",
				schema({{"start", integer()}, {"end", integer()}, {"tracks", events()}, {"lanes", events()}}, {}),
				schema({{"lanes", integer()}}, {"lanes"}), false},
			[this](CommandContext& context)
			{
				AutomationClipboard clipboard = copyAutomation(m_project, context);
				Json result = {{"lanes", clipboard.lanes.size()}};
				m_automationClipboard = std::move(clipboard);
				context.emit("automation.copied", result);
				return result;
			});
		addEdit(engine,
			{"automation.paste", 1,
				"Pastes what automation.copy copied " + between +
					", where it replaces the automation: without tracks, lanes and targets each lane onto its own "
					"track (Paste Automation of All Tracks); onto tracks (ids), the copied tracks from the top one "
					"onto each, or one copied track onto all of them; or onto lanes (ids) and targets (parameters of "
					"tracks or busses, {track, target} or {bus, target} as automationLane.add takes them), each "
					"getting the copied lane of its "
					"parameter if there is one, a target adding its lane only then. A track takes the parameters it "
					"has, adding their lanes: a plugin's needs the same plugin in the slot at the same place, an "
					"instrument's the same instrument; the others are left out. An input or output bus counts as a "
					"track below the others, by its id in tracks, and has strip parameters and its insert plugins' "
					"parameters in the slot at the same place, a top-level output bus also direct routing switches. A "
					"shorter range cuts the copy at the "
					"curve's value there, in a longer one its last value "
					"holds up to the end. A lane it lands in gets its trim curve frozen first (automation.freezeTrim), "
					"also with Trim on, so that it plays what was copied. A copy made at another sample rate than the "
					"project's is refused. Returns "
					"the lanes it pasted into.",
				schema({{"start", integer()}, {"end", integer()}, {"tracks", events()}, {"lanes", events()},
						   {"targets",
							   {{"type", "array"},
								   {"items",
									   schema({{"track", integer()}, {"bus", integer()},
												  {"target", automationTargetSchema()}},
										   {"target"})}}}},
					{}),
				schema({{"lanes", events()}}, {"lanes"}), false},
			"Paste Automation", [this](Project& project, CommandContext& context)
			{ return pasteCopiedAutomation(project, context, m_automationClipboard); });
	}
}
