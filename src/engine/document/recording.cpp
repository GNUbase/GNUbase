// SPDX-License-Identifier: GPL-3.0-or-later
// Audio and MIDI recording (#96, #97, reference manual pp. 344-345, 350-353): recording.add puts what a recording
// wrote into the project as one undo step, through the commands a client would send, and applies the audio and MIDI
// record modes to the events and parts the takes overlap. The engine runs it when a recording ends (Recorder in
// src/engine/audio/recorder.h).
#include "engine/audio/transport.h"
#include "engine/document/chordtrack.h"
#include "engine/document/document.h"
#include "engine/document/hitpoints.h"
#include "engine/document/projectmodel.h"
#include "engine/document/renderinplace.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/midi/articulationmaps.h"
#include "engine/midi/drummaps.h"
#include "engine/time/signaturemap.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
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
		using Run = std::function<Json(const char* command, const Json& parameters)>;

		constexpr int g_lastLane = 1000;        // event.set's: the takes beyond it share it
		constexpr int g_resetControllers = 121; // the control change Reset All Controllers

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		struct Take
		{
			time::Samples position = 0; // project samples
			time::Samples offset = 0;   // in the file
			time::Samples length = 0;
		};

		// The bar line at or before tick, and with up the one at or after it.
		time::Ticks barLine(const time::SignatureMap& bars, time::Ticks tick, bool up)
		{
			const int64_t bar = bars.toBarsBeats(tick).bar;
			const time::Ticks start = bars.barStart(bar);
			return up && start < tick ? bars.barStart(bar + 1) : start;
		}

		// A MIDI or audio part's start and end in the project's samples.
		template <typename Part>
		std::pair<time::Samples, time::Samples> partSpan(const Project& project, const Part& part)
		{
			const time::Position end{part.position.base, part.position.value + part.length};
			return {time::toSamples(part.position, project.tempo, project.sampleRate),
				time::toSamples(end, project.tempo, project.sampleRate)};
		}

		// A MIDI track's take: where it was recorded and what was recorded in it, positions in project samples.
		struct MidiTake
		{
			time::Samples position = 0;
			time::Samples length = 0;
			std::vector<Json> notes;
			std::vector<Json> controllers;

			bool empty() const { return notes.empty() && controllers.empty(); }
			time::Samples end() const { return position + length; }
		};

		// The lane after the highest one that the track's events or parts in [start, end) are on, or 0 if there are
		// none: where a cycle recording's takes go. The lane of an audio event in an audio part is one of the part's,
		// not of the track: the part's lane counts instead.
		int firstFreeLane(const Project& project, ObjectId track, time::Samples start, time::Samples end)
		{
			int lane = 0;
			for (const auto& [id, event] : project.audioEvents)
			{
				const EventSpan span = eventSpan(project, event);
				if (event.track == track && event.part == 0 && span.start < end && span.end > start)
					lane = std::max(lane, event.lane + 1);
			}
			const auto partLanes = [&](const auto& parts)
			{
				for (const auto& [id, part] : parts)
				{
					const auto [partStart, partEnd] = partSpan(project, part);
					if (part.track == track && partStart < end && partEnd > start)
						lane = std::max(lane, part.lane + 1);
				}
			};
			partLanes(project.midiParts);
			partLanes(project.audioParts);
			return lane;
		}

		// How a MIDI recording goes into the project.
		struct MidiPlacing
		{
			std::string mode; // the MIDI record mode
			bool snap = false;
			ObjectId part = 0; // Record in Editor (reference manual pp. 349-350): the part it goes into, or 0
			// The user settings midi.replaceInEditors, midi.lengthAdjustment and midi.insertResetEvents.
			std::string replaceInEditors = "none";
			time::Ticks gap = 0;
			bool reset = false;
		};

		// Length Adjustment (reference manual p. 1610): shortens the notes added to the part (ids, as played: notes)
		// so that they end gap ticks before the next one played after them with their pitch and channel.
		void keepGaps(
			const Project& project, const Run& run, ObjectId part, const Json& notes, const Json& ids, time::Ticks gap)
		{
			const auto start = [&notes](size_t index) { return notes[index].at("position").get<time::Samples>(); };
			std::vector<size_t> order(notes.size());
			std::iota(order.begin(), order.end(), size_t{0});
			std::stable_sort(order.begin(), order.end(), [&start](size_t a, size_t b) { return start(a) < start(b); });
			std::map<std::pair<int, int>, size_t> last; // by channel and pitch
			Json changes = Json::array();
			for (const size_t index : order)
			{
				const std::pair<int, int> key(notes[index].value("channel", 0), notes[index].at("pitch").get<int>());
				const auto [found, first] = last.try_emplace(key, index);
				const size_t before = std::exchange(found->second, index);
				// Notes that sounded together, of several laps, are no repetition.
				if (first || start(before) + notes[before].at("length").get<time::Samples>() > start(index))
					continue;
				const std::map<ObjectId, Note>& added = project.midiParts.at(part).notes;
				const Note& note = added.at(ids[before].at("id").get<ObjectId>());
				const Note& next = added.at(ids[index].at("id").get<ObjectId>());
				const time::Ticks longest = next.position - gap - note.position;
				if (next.position > note.position && note.length > longest)
					changes.push_back({{"id", note.id}, {"length", std::max<time::Ticks>(longest, 1)}});
			}
			if (!changes.empty())
				run("note.set", {{"part", part}, {"notes", changes}});
		}

		// Insert Reset Events after Record (reference manual p. 1610): a Reset All Controllers (CC 121) on the last
		// sample before the part's end, on each MIDI channel that was recorded and has none there yet. The part's last
		// tick would play at its end, where the next part's first controllers are.
		void insertReset(
			const Project& project, const Run& run, ObjectId id, const Json& notes, const Json& controllers)
		{
			const MidiPart& part = project.midiParts.at(id);
			const time::Ticks last =
				std::max<time::Ticks>(project.tempo.toTicks(partSpan(project, part).second - 1, project.sampleRate) -
						time::toTicks(part.position, project.tempo, project.sampleRate),
					0);
			std::set<int> channels;
			for (const Json& note : notes)
				channels.insert(note.value("channel", 0));
			for (const Json& controller : controllers)
				if (const std::string type = controller.value("type", std::string("controller"));
					type != "articulation" && type != "sysEx")
					channels.insert(controller.value("channel", 0));
			for (const auto& entry : part.controllers)
				if (entry.second.type == ControllerType::Control && entry.second.number == g_resetControllers &&
					entry.second.position == last)
					channels.erase(entry.second.channel);
			Json resets = Json::array();
			for (const int channel : channels)
				resets.push_back({{"type", "controller"}, {"number", g_resetControllers}, {"channel", channel},
					{"value", 0}, {"position", last}, {"curve", "step"}});
			if (!resets.empty())
				run("controller.add", {{"part", id}, {"controllers", resets}});
		}

		// Adds a MIDI track's recorded notes and controller events (positions and lengths in project samples),
		// recorded from start to takesEnd, by the MIDI record mode: a part of their own over that range (to whole
		// bars with snapToBars), or, merging or replacing, into the first unlocked part they overlap, which grows to
		// hold them. Replacing first removes the notes that start and the controller events that lie in that range
		// from every unlocked part it overlaps. Record in Editor's part (how.part) takes them wherever it is, and grows
		// only to where they lie. With the project's auto quantize, the notes are quantized. Returns the part.
		ObjectId addMidi(Project& project, const Run& run, const Track& track, time::Samples start,
			time::Samples takesEnd, const Json& notes, const Json& controllers, const MidiPlacing& how)
		{
			const auto& tempo = project.tempo;
			const double rate = project.sampleRate;
			time::Samples begin = start; // where the part begins at the latest, and where it ends at the earliest
			time::Samples end = takesEnd;
			if (how.part != 0)
			{
				begin = std::numeric_limits<time::Samples>::max();
				for (const Json* items : {&notes, &controllers})
					for (const Json& item : *items)
						begin = std::min(begin, item.at("position").get<time::Samples>());
				if (notes.empty() && controllers.empty())
					return how.part;
				end = begin + 1;
				for (const Json& controller : controllers)
					end = std::max(end, controller.at("position").get<time::Samples>() + 1);
			}
			for (const Json& note : notes)
				end = std::max(end, note.at("position").get<time::Samples>() + note.at("length").get<time::Samples>());
			require(begin < end, "a MIDI track's recording needs a take");

			// The takes' range picks the overlapped parts and what replace removes; snapping to bars only lengthens
			// the part the recording adds or grows (reference manual pp. 352, 1616).
			const time::Ticks takesStartTick = tempo.toTicks(start, rate);
			const time::Ticks takesEndTick = tempo.toTicks(takesEnd, rate);
			const time::Ticks beginTick = tempo.toTicks(begin, rate);
			time::Ticks startTick = beginTick;
			time::Ticks endTick = tempo.toTicks(end, rate);
			if (how.snap)
			{
				startTick = barLine(project.signatures, startTick, false);
				endTick = barLine(project.signatures, endTick, true);
			}
			const bool linear = track.timeBase == time::TimeBase::Linear;
			const auto inBase = [&](time::Ticks tick)
			{ return linear ? tempo.toSamples(tick, rate) : tick; }; // in the track's time base

			std::vector<ObjectId> overlapping; // unlocked parts the recording overlaps, by position
			if (how.part != 0)
			{
				overlapping.push_back(how.part);
			}
			else if (how.mode != "newParts")
			{
				const time::Samples from = start;
				const time::Samples to = takesEnd;
				std::vector<std::pair<time::Samples, ObjectId>> found;
				for (const auto& [id, part] : project.midiParts)
				{
					const auto [partStart, partEnd] = partSpan(project, part);
					if (part.track == track.id && !part.lock && partStart < to && partEnd > from)
						found.emplace_back(partStart, id);
				}
				std::sort(found.begin(), found.end());
				for (const auto& [position, id] : found)
					overlapping.push_back(id);
			}
			if (how.mode == "replace" && (how.part == 0 || how.replaceInEditors != "none"))
			{
				const bool replacesNotes = how.part == 0 || how.replaceInEditors == "all";
				for (const ObjectId id : overlapping)
				{
					const MidiPart& part = project.midiParts.at(id);
					const time::Ticks partTick = time::toTicks(part.position, tempo, rate);
					const auto inside = [&](time::Ticks position)
					{
						const time::Ticks at = partTick + position;
						return at >= takesStartTick && at < takesEndTick;
					};
					Json removedNotes = Json::array();
					for (const auto& [noteId, note] : part.notes)
						if (replacesNotes && inside(note.position))
							removedNotes.push_back(noteId);
					Json removedControllers = Json::array();
					for (const auto& [controllerId, controller] : part.controllers)
						if (inside(controller.position))
							removedControllers.push_back(controllerId);
					if (!removedNotes.empty())
						run("note.remove", {{"part", id}, {"notes", removedNotes}});
					if (!removedControllers.empty())
						run("controller.remove", {{"part", id}, {"controllers", removedControllers}});
				}
			}

			ObjectId part = 0;
			if (overlapping.empty())
			{
				const time::Ticks from = inBase(startTick);
				part =
					run("midiPart.add", {{"track", track.id}, {"position", from}, {"length", inBase(endTick) - from}})
						.at("part")
						.at("id")
						.get<ObjectId>();
				// Recorded parts follow global transpose with the project root key, or with transpose events are
				// independent of it (#168, reference manual p. 420).
				const bool transposed = !project.transpose.events.empty();
				if (transposed || project.rootKey >= 0)
					run("midiPart.set",
						{{"part", part}, {"rootKey", transposed ? std::string() : rootKeyName(project.rootKey)},
							{"globalTranspose", transposed ? "independent" : "follow"}});
			}
			else
			{
				part = overlapping.front();
				const MidiPart& target = project.midiParts.at(part);
				const time::Ticks partStart = time::toTicks(target.position, tempo, rate);
				const time::Ticks partEnd =
					time::toTicks({target.position.base, target.position.value + target.length}, tempo, rate);
				// Normal sizing keeps the part's events where they are. It grows only where the recording reaches
				// past it, then to the bar line with snapToBars.
				if (beginTick < partStart)
					run("event.resize",
						{{"events", Json::array({part})}, {"edge", "start"}, {"ticks", startTick - partStart}});
				if (tempo.toTicks(end, rate) > partEnd)
					run("event.resize",
						{{"events", Json::array({part})}, {"edge", "end"}, {"ticks", endTick - partEnd}});
			}

			// Positions from the part's start, in ticks.
			const time::Ticks origin = time::toTicks(project.midiParts.at(part).position, tempo, rate);
			const auto ticksAt = [&](const Json& item)
			{ return tempo.toTicks(item.at("position").get<time::Samples>(), rate); };
			if (!notes.empty())
			{
				Json added = Json::array();
				for (const Json& note : notes)
				{
					const time::Ticks at = ticksAt(note);
					const time::Ticks noteEnd = tempo.toTicks(
						note.at("position").get<time::Samples>() + note.at("length").get<time::Samples>(), rate);
					Json item = note;
					item["position"] = at - origin;
					item["length"] = std::max<time::Ticks>(noteEnd - at, 1);
					// Expression points from the note's start.
					if (item.contains("expressions"))
						for (Json& point : item.at("expressions"))
							point["position"] = std::max<time::Ticks>(ticksAt(point) - at, 0);
					added.push_back(std::move(item));
				}
				const Json result = run("note.add", {{"part", part}, {"notes", added}});
				if (project.autoQuantize)
				{
					Json ids = Json::array();
					for (const Json& note : result.at("notes"))
						ids.push_back(note.at("id"));
					run("quantize.apply", {{"part", part}, {"notes", ids}});
				}
				if (how.gap > 0)
					keepGaps(project, run, part, notes, result.at("notes"), how.gap);
			}
			if (!controllers.empty())
			{
				Json added = Json::array();
				for (const Json& controller : controllers)
				{
					Json item = controller;
					item["position"] = ticksAt(controller) - origin;
					if (item.value("type", std::string("controller")) == "controller")
					{
						// Bank select (0 and 32), sustain (64), the parameter numbers of registered and assignable
						// controllers (98 to 101) and the channel mode messages (120 to 122) are always recorded as
						// steps (reference manual p. 1159, #737): they are switches or only mean something in their
						// order.
						const int number = item.value("number", 0);
						if (number == 0 || number == 32 || number == 64 || (number >= 98 && number <= 101) ||
							(number >= 120 && number <= 122))
							item["curve"] = "step";
					}
					added.push_back(std::move(item));
				}
				run("controller.add", {{"part", part}, {"controllers", added}});
			}
			if (how.reset)
				insertReset(project, run, part, notes, controllers);
			return part;
		}

		// Drops what earlier takes recorded from where a later take's input starts to that take's end: the
		// Overwrite cycle mode.
		void overwrite(std::vector<MidiTake>& takes)
		{
			const auto at = [](const Json& item) { return item.at("position").get<time::Samples>(); };
			for (size_t later = 1; later < takes.size(); ++later)
			{
				const time::Samples end = takes[later].end();
				time::Samples from = end;
				for (const std::vector<Json>* items : {&takes[later].notes, &takes[later].controllers})
					for (const Json& item : *items)
						from = std::min(from, at(item));
				for (size_t earlier = 0; earlier < later; ++earlier)
					for (std::vector<Json>* items : {&takes[earlier].notes, &takes[earlier].controllers})
					{
						std::vector<Json> kept;
						for (Json& item : *items)
							if (at(item) < from || at(item) >= end)
								kept.push_back(std::move(item));
						*items = std::move(kept);
					}
			}
		}

		// The take the Keep Last cycle mode keeps: the last complete one that recorded anything, or, if none did, the
		// last one that did. All but the last take ended with a jump back to the left locator; the last one is
		// complete if it ends where an earlier one ends, at the right locator, and not where recording stopped.
		std::optional<size_t> keptTake(const std::vector<MidiTake>& takes)
		{
			const time::Samples lastEnd = takes.back().end();
			const bool lastComplete = std::any_of(
				takes.begin(), takes.end() - 1, [lastEnd](const MidiTake& take) { return take.end() == lastEnd; });
			std::optional<size_t> found;
			for (size_t index = takes.size(); index-- > 0;)
				if (!takes[index].empty())
				{
					if (index + 1 < takes.size() || lastComplete)
						return index;
					found = found.value_or(index);
				}
			return found;
		}

		// Adds what a MIDI or instrument track recorded, by the MIDI cycle record mode (reference manual pp.
		// 352-353): mix puts every take into one part, by the MIDI record mode (addMidi); overwrite and keepLast do
		// too, after overwrite dropped what input in a later take overwrote and keepLast kept only one take
		// (keptTake); stacked and mixStacked add a new part per take that recorded anything, each on a lane of its
		// own (firstFreeLane), and stacked mutes all of them but the last. The cycle record mode applies only to a
		// cycle recording of several takes: the takes of a linear one, which a locate starts, all stay. With Record
		// in Editor (the entry's part, while it is there and unlocked) all go into that part (p. 352). Returns the
		// parts.
		Json addMidiRecording(Project& project, const Run& run, const Track& track, const Json& entry, MidiPlacing how,
			std::string cycleMode)
		{
			std::vector<MidiTake> takes;
			for (const Json& take : entry.at("takes"))
			{
				MidiTake next;
				next.position = take.at("position").get<time::Samples>();
				next.length = take.at("length").get<time::Samples>();
				require(next.position >= 0 && next.length > 0, "a take must have a position and a length");
				takes.push_back(std::move(next));
			}
			require(!takes.empty(), "a MIDI track's recording needs a take");
			const auto distribute = [&](const Json& items, std::vector<Json> MidiTake::* into)
			{
				for (Json item : items)
				{
					const auto index = item.value("take", size_t{0});
					require(index < takes.size(), "a note or controller event names a take that isn't there");
					item.erase("take");
					// Notes played into a track with a drum map take the pitch of the sound whose I-note they are
					// (#129, reference manual p. 1239).
					if (const Json pitch = item.value("pitch", Json()); into == &MidiTake::notes &&
						pitch.is_number_integer() && pitch.get<int64_t>() >= 0 && pitch.get<int64_t>() <= 127)
						item["pitch"] = midi::inputPitch(project, track.id, pitch.get<uint8_t>());
					(takes[index].*into).push_back(std::move(item));
				}
			};
			// Remote triggers select sound slots of the track's articulation map instead of playing (#175, reference
			// manual p. 1263): they become directions and the notes' attributes.
			Json played = entry.value("notes", Json::array());
			Json playedControllers = entry.value("controllers", Json::array());
			if (const ArticulationMap* map = midi::articulationMapOf(project, track.id))
				midi::applyRemoteTriggers(*map, played, playedControllers);
			for (Json& note : played)
				note.erase("midi2Attribute");
			distribute(played, &MidiTake::notes);
			distribute(playedControllers, &MidiTake::controllers);
			const auto edited = project.midiParts.find(entry.value("part", ObjectId{0}));
			if (edited != project.midiParts.end() && edited->second.track == track.id && !edited->second.lock)
				how.part = edited->first;
			if (takes.size() < 2 || how.part != 0)
				cycleMode = "mix"; // mixing a single take adds it by the MIDI record mode alone

			if (cycleMode == "stacked" || cycleMode == "mixStacked")
			{
				std::vector<const MidiTake*> recorded;
				time::Samples from = std::numeric_limits<time::Samples>::max();
				time::Samples to = std::numeric_limits<time::Samples>::min();
				for (const MidiTake& take : takes)
					if (!take.empty())
					{
						recorded.push_back(&take);
						from = std::min(from, take.position);
						to = std::max(to, take.end());
					}
				if (!recorded.empty())
				{
					if (how.snap) // the parts take whole bars, and so do the lanes they need
					{
						const auto& tempo = project.tempo;
						const double rate = project.sampleRate;
						from = tempo.toSamples(barLine(project.signatures, tempo.toTicks(from, rate), false), rate);
						to = tempo.toSamples(barLine(project.signatures, tempo.toTicks(to, rate), true), rate);
					}
					const int lane = firstFreeLane(project, track.id, from, to);
					how.mode = "newParts";
					Json parts = Json::array();
					for (size_t index = 0; index < recorded.size(); ++index)
					{
						const MidiTake& take = *recorded[index];
						const ObjectId part = addMidi(project, run, track, take.position, take.end(), Json(take.notes),
							Json(take.controllers), how);
						run("event.set",
							{{"events", Json::array({part})},
								{"lane", std::min(lane + static_cast<int>(index), g_lastLane)},
								{"mute", cycleMode == "stacked" && index + 1 < recorded.size()}});
						parts.push_back(part);
					}
					return parts;
				}
			}
			if (cycleMode == "overwrite")
				overwrite(takes);
			if (cycleMode == "keepLast")
				if (const std::optional<size_t> kept = keptTake(takes))
					takes = {takes[*kept]};

			time::Samples start = std::numeric_limits<time::Samples>::max();
			time::Samples end = std::numeric_limits<time::Samples>::min();
			std::vector<Json> notes;
			std::vector<Json> controllers;
			for (const MidiTake& take : takes)
			{
				start = std::min(start, take.position);
				end = std::max(end, take.end());
				notes.insert(notes.end(), take.notes.begin(), take.notes.end());
				controllers.insert(controllers.end(), take.controllers.begin(), take.controllers.end());
			}
			return Json::array({addMidi(project, run, track, start, end, Json(notes), Json(controllers), how)});
		}
	}

	namespace
	{
		// Overdub Note Exp. (#1515, reference manual p. 1307): what a track's takes recorded of its assigned messages
		// becomes the expression of the notes of its unlocked parts that play there, their release phases included,
		// take after take. In each note an expression's new points replace the old ones from the first to the last
		// new one; with the latch buffer (latched) a value holds, for the notes that start later too, until the take
		// ends or the buffer is reset (p. 1308), but not poly pressure's, which the buffer leaves out. The notes are
		// where they were heard: moved by the track's delay (#2930), as compile moves them. Returns whether it changed
		// a note.
		// ponytail: a sound slot's Attack Compensation and the modifiers' random position don't count, nor do the
		// delays of the layers of a layered instrument, which play the notes at several positions.
		bool overdubExpression(const Project& project, const Run& run, const Track& track, const Json& entry)
		{
			struct Point
			{
				time::Samples heard = 0;
				time::Ticks position = 0; // where that is for a note, without its shift (Moved)
				std::string type;         // empty: the latch buffer was reset
				double value = 0.0;
				int pitch = -1; // poly pressure's key, or -1 for every note
			};
			// A take as it lies to the notes that play a number of samples later than they are.
			struct Moved
			{
				time::Ticks from = 0;
				time::Ticks to = 0;
				std::vector<Point> points;
			};
			const auto ticks = [&project](time::Samples samples)
			{ return project.tempo.toTicks(samples, project.sampleRate); };
			const time::Samples delay = delaySamples(project, project.channels.at(track.channel));
			const bool latched = entry.value("latched", false);
			const Json& takes = entry.at("takes");
			std::vector<std::vector<Point>> points(takes.size());
			for (const Json& item : entry.at("overdub"))
				if (const auto take = item.value("take", size_t{0}); take < points.size())
					points[take].push_back({item.at("position").get<time::Samples>(), 0,
						item.value("type", std::string()), item.value("value", 0.0), item.value("pitch", -1)});
			bool changed = false;
			for (size_t i = 0; i < takes.size(); ++i)
			{
				const auto takeStart = takes[i].at("position").get<time::Samples>();
				const time::Samples takeEnd = takeStart + takes[i].at("length").get<time::Samples>();
				std::stable_sort(points[i].begin(), points[i].end(),
					[](const Point& a, const Point& b) { return a.heard < b.heard; });
				std::map<time::Samples, Moved> byShift; // the delay, and those of the notes held at the start
				const auto movedBy = [&](time::Samples shift) -> const Moved&
				{
					const auto [found, added] = byShift.try_emplace(shift);
					Moved& moved = found->second;
					if (added)
					{
						moved = {ticks(takeStart - shift), ticks(takeEnd - shift), points[i]};
						for (Point& point : moved.points)
							point.position = ticks(point.heard - shift);
					}
					return moved;
				};
				std::set<std::string> types;
				for (const Point& point : points[i])
					if (!point.type.empty())
						types.insert(point.type);
				std::vector<std::tuple<ObjectId, std::string, Json>> edits; // per part and expression
				for (const auto& [partId, part] : project.midiParts)
				{
					if (part.track != track.id || part.mute || part.lock)
						continue;
					const time::Ticks partStart = time::toTicks(part.position, project.tempo, project.sampleRate);
					const time::Ticks partEnd = time::toTicks(
						{part.position.base, part.position.value + part.length}, project.tempo, project.sampleRate);
					for (const std::string& type : types)
					{
						Json notes = Json::array();
						for (const auto& each : part.notes)
						{
							const Note& note = each.second;
							const time::Ticks noteStart = partStart + note.position;
							// A negative delay plays no note before the project's start.
							const time::Samples earliest =
								std::min<time::Samples>(-project.tempo.toSamples(noteStart, project.sampleRate), 0);
							const Moved& take = movedBy(std::max(delay, earliest));
							const time::Ticks first = std::max(noteStart, take.from);
							// Up to its last tick: what comes with its end, or with the take's, is no longer its.
							const time::Ticks last =
								std::min({noteStart + note.length + note.releaseLength, partEnd, take.to}) - 1;
							if (note.mute || last < first)
								continue;
							// A span of new points: from its first one, or where the note or the take starts, on.
							std::optional<time::Ticks> open;
							bool holds = false; // a latched value goes on
							Json added = Json::array();
							time::Ticks end = 0;
							const auto close = [&](time::Ticks at)
							{
								if (open)
									notes.push_back({{"id", note.id}, {"from", *open - noteStart},
										{"to", at - noteStart}, {"points", std::exchange(added, Json::array())}});
								open.reset();
							};
							for (const Point& point : take.points)
							{
								if (point.position > last)
									break;
								const bool resets = point.type.empty();
								if (!resets && (point.type != type || (point.pitch >= 0 && point.pitch != note.pitch)))
									continue;
								const bool latches = latched && !resets && point.pitch < 0;
								if (point.position < first)
								{
									if (!latches && !resets)
										continue;
									open.reset(); // the latest value before it is what it starts with
									added = Json::array();
								}
								const time::Ticks at = std::max(point.position, first);
								if (resets)
								{
									if (std::exchange(holds, false))
										close(std::max(at - 1, open.value_or(at)));
									continue;
								}
								holds = holds || latches;
								if (!open)
									open = at;
								added.push_back({{"position", at - noteStart}, {"value", point.value}});
								end = at;
							}
							close(holds ? last : end);
						}
						if (!notes.empty())
							edits.emplace_back(partId, type, std::move(notes));
					}
				}
				for (const auto& [part, type, notes] : edits)
					changed = !run("note.replaceExpression", {{"part", part}, {"type", type}, {"notes", notes}})
								   .at("notes")
								   .empty() ||
						changed;
			}
			return changed;
		}
	}

	void ProjectModel::registerRecordingCommands(Engine& engine, Jobs& jobs)
	{
		const Json integer = {{"type", "integer"}};
		const Json number = {{"type", "number"}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		const Json take = {{"type", "object"}, {"additionalProperties", false},
			{"properties",
				{{"position", integer}, {"offset", integer}, {"length", integer},
					{"continues", {{"type", "boolean"}}}}},
			{"required", {"position", "length"}}};
		const Json takeIndex = {{"type", "integer"}, {"minimum", 0}};
		const Json note = {{"type", "object"}, {"additionalProperties", false},
			{"properties",
				{{"position", integer}, {"length", integer}, {"pitch", integer}, {"velocity", number},
					{"releaseVelocity", number}, {"channel", integer}, {"take", takeIndex},
					{"midi2Attribute",
						{{"type", "object"}, {"additionalProperties", false}, {"required", {"type", "data"}},
							{"properties",
								{{"type", {{"type", "integer"}, {"minimum", 16}, {"maximum", 31}}},
									{"data", {{"type", "integer"}, {"minimum", 0}, {"maximum", 65535}}}}}}},
					{"expressions", expressionsSchema()}}},
			{"required", {"position", "length", "pitch", "velocity"}}};
		const Json controller = {{"type", "object"}, {"properties", {{"take", takeIndex}}}, {"required", {"position"}}};
		const Json overdubbed = {{"type", "object"}, {"additionalProperties", false}, {"required", {"position"}},
			{"properties",
				{{"position", integer}, {"take", takeIndex}, {"type", expressionTypeSchema()}, {"value", number},
					{"pitch", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}}}}};
		const Json track = {{"type", "object"}, {"additionalProperties", false},
			{"properties",
				{{"track", integer}, {"path", {{"type", "string"}}}, {"takes", {{"type", "array"}, {"items", take}}},
					{"notes", {{"type", "array"}, {"items", note}}},
					{"controllers", {{"type", "array"}, {"items", controller}}}, {"chordsOnly", {{"type", "boolean"}}},
					{"part", integer}, {"overdub", {{"type", "array"}, {"items", overdubbed}}},
					{"latched", {{"type", "boolean"}}}}},
			{"required", {"track", "takes"}}};

		add(engine,
			{"recording.add", 1,
				"Adds what a recording wrote, as the engine does when a recording ends. Per audio track its file "
				"(path) as a media file and clip, and an audio event per take. A take is a run of the file (offset "
				"and length in its frames) recorded at position (project samples), such as a cycle lap; a file may "
				"start with audio pre-record before its first take. A track may come with several files, as a "
				"recording split at 4 GB "
				"makes: they are one recording, whose takes mode and the lanes apply to together. mode, the audio "
				"record mode (transport.set), says "
				"what happens to the track's unlocked events where the takes overlap them: keepHistory (the default) "
				"keeps them, cycleHistoryReplace cuts them out and keeps every take, replace cuts out what each take "
				"overlaps, also of the takes before it. With keepHistory and cycleHistoryReplace, the events of the "
				"takes that overlap another take go onto lanes of their own (event.set's lane), one per take from the "
				"lane after the highest one that the track's events where they lie are on, up to lane 1000; the last "
				"take plays where they overlap. With cycle, the clip gets a region per take (clip.addRegion), Take 1 "
				"on, numbered across the track's files. A take with continues goes on from the last take of the "
				"track's file before, as where a split at 4 GB cut a cycle lap: the two are one lap, on one lane and "
				"with one region number. Per MIDI or instrument track the takes (position and length) "
				"and what was recorded, all in project samples: notes as note.add takes them and controllers as "
				"controller.add does, with positions and lengths in project samples (a note's expression points' "
				"too), and each with take, the index "
				"of the take it was recorded in (0 by default). They go into a MIDI part from "
				"the first take's start to the last one's end, whole bars with snapToBars, by midiMode, the MIDI "
				"record mode: newParts (the default) adds a part of their own; merge adds them to the first unlocked "
				"part they overlap, which grows to hold them; replace does too, after it removed the notes that "
				"start and the controller events that lie in that range from the unlocked parts it overlaps. "
				"part, a MIDI part of the track (Record in Editor, editor.set recordInEditor, pp. 349-350): what was "
				"recorded goes into that part instead, the takes of a cycle all mixed, and the part grows to hold it; "
				"with replace it replaces there what the user setting midi.replaceInEditors says. A part that is "
				"gone or locked is left out of account. The user settings midi.lengthAdjustment and "
				"midi.insertResetEvents apply to what is recorded into every MIDI part. "
				"cycleMode, the MIDI cycle record mode, says what becomes of the takes: mix (the default) puts them "
				"all into the part; overwrite first drops what earlier takes recorded from where a take's first note "
				"or controller event lies to that take's end; keepLast keeps only the last complete take that "
				"recorded anything (the last take is complete if it ends where an earlier one does), or the last that "
				"recorded anything if none is complete; stacked adds a new part per take that recorded anything, "
				"each on a lane of its own as for audio, after those of the parts in its whole bars with snapToBars, "
				"and mutes all of them but the last; mixStacked does too "
				"without muting. cycleMode applies only with cycle, which the engine gives a recording in cycle mode "
				"(a take that starts at the left locator where the one before ended at the right one): without it, "
				"and for a single take, the takes go in by midiMode alone, as do those that a locate starts during a "
				"linear recording. With the project's auto quantize (quantize.set) the recorded notes are quantized. "
				"On a track with an articulation map (track.set articulationMap), the remote triggers of its sound "
				"slots aren't recorded: the notes whose pitch is a slot's trigger (remoteTrigger keySwitch) or the "
				"program changes whose program is one (programChange) select their slot instead, as directions "
				"(articulation controller events) where they come and as the slot's attributes on the notes that "
				"start while it is selected; without latch the default slot comes back where the key is released. "
				"A note with a MIDI 2.0 note-on attribute (midi2Attribute: {type, data}, as a MIDI 2.0 input sends "
				"it) selects the slot whose attribute output sends it: the slot's attribute articulations become the "
				"note's articulations, and its direction articulations directions from its start to its end. "
				"With the chord track record-enabled (chord.setTrack recordEnable, reference manual p. 1345), the "
				"chords that each take's notes make replace the chord events over that take, take after take; a MIDI "
				"or instrument track with chordsOnly only monitored while the chord track recorded: its notes make "
				"chord events and no part. A MIDI or instrument track with overdub, which it has with Overdub Note "
				"Exp. "
				"on (noteExpression.set overdub, reference manual p. 1307), gets no part: overdub's points, each a "
				"value of an expression of note.add's at position, become the expression of the notes of its unmuted, "
				"unlocked parts that play there, up to the end of their release phases, or with pitch of those of that "
				"pitch, and replace the expression's points from the first to the last new one in each note. With "
				"latched, the latch buffer's, a value without a pitch holds for the notes that start after it too, and "
				"replaces their points up to the take's end or a point without a type, a reset of the buffer. "
				"chordEvents false (midi.insertRetrospective) makes none. "
				"discarded: Re-Record (transport.set recordMode) threw the recording away: its files only go to the "
				"pool, as media files and clips without events, MIDI tracks are left out, recording.discarded is "
				"announced instead of recording.added, and the engine's own call records no undo step. "
				"One undo step. "
				"Announces recording.added with the result: the media files, clips and events added and the MIDI "
				"parts recorded into. project, as project.revision reports it, is the project the recording was made "
				"in: if another project is open by now, nothing is added and recording.failed is announced. A track "
				"that is gone is skipped and announced with recording.failed; the others are added. So is one that was "
				"locked (track.set lock) meanwhile, with project; without it, a locked track refuses the command. A "
				"recording that "
				"adds nothing leaves the project as it was, not modified, and records no undo step.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"project", integer}, {"mode", {{"type", "string"}, {"enum", g_audioRecordModes}}},
							{"midiMode", {{"type", "string"}, {"enum", g_midiRecordModes}}},
							{"cycleMode", {{"type", "string"}, {"enum", g_midiCycleRecordModes}}},
							{"cycle", {{"type", "boolean"}}}, {"snapToBars", {{"type", "boolean"}}},
							{"chordEvents", {{"type", "boolean"}}}, {"discarded", {{"type", "boolean"}}},
							{"tracks", {{"type", "array"}, {"items", track}}}}},
					{"required", {"tracks"}}},
				{{"type", "object"}, {"properties", {{"media", ids}, {"clips", ids}, {"events", ids}, {"parts", ids}}},
					{"required", {"media", "clips", "events", "parts"}}},
				false},
			[this, &jobs](Project& project, CommandContext& context) { return addRecording(project, context, jobs); });
	}

	void ProjectModel::registerSelectionCommands(Engine& engine)
	{
		addControl(engine,
			{"recording.followSelection", 1,
				"Tells which tracks are selected, as the project window does whenever its track selection changes. "
				"With the user settings editing.recordSelectedMidi (on by default, MIDI and instrument tracks) and "
				"editing.recordSelectedAudio (off by default, audio tracks), the tracks of that kind that are newly "
				"selected are record-enabled, and those that this enabled go off again once they are no longer "
				"selected (reference manual pp. 336, 1600). A track enabled with its button (channel.set "
				"recordEnable) stays enabled, and one switched off with it stays off until it is selected anew; "
				"frozen tracks are left alone. While the transport records or counts in, the tracks stay as they are "
				"until the recording ends. Record enable that follows the selection is no undo step, isn't saved and "
				"doesn't mark the project as modified. Returns the tracks enabled this way, and whether the selection "
				"waits for a recording's end.",
				Json::parse(
					R"({"type": "object", "additionalProperties": false, "required": ["tracks"], "properties": {
					"tracks": {"type": "array", "items": {"type": "integer"}}}})"),
				Json::parse(R"({"type": "object", "required": ["tracks", "waiting"], "properties": {
					"tracks": {"type": "array", "items": {"type": "integer"}}, "waiting": {"type": "boolean"}}})"),
				false},
			[this](CommandContext& context)
			{
				const auto tracks = context.parameters().at("tracks").get<std::set<ObjectId>>();
				m_waitingSelection.reset();
				if (m_records && m_records())
					m_waitingSelection = tracks;
				else
					followSelection(tracks, context);
				return Json{{"tracks", m_followedTracks}, {"waiting", m_waitingSelection.has_value()}};
			});
	}

	void ProjectModel::followSelection(const std::set<ObjectId>& tracks, CommandContext& context)
	{
		const auto follows = [&context](const char* key)
		{ return context.call("settings.get", {{"key", key}}).at("value").get<bool>(); };
		const bool midi = follows("editing.recordSelectedMidi");
		const bool audio = follows("editing.recordSelectedAudio");
		std::set<ObjectId> followed;
		for (const ObjectId id : tracks)
		{
			const auto track = m_project.trackById.find(id);
			if (track == m_project.trackById.end())
				continue;
			const TrackType type = track->second.type;
			const bool notes = type == TrackType::Midi || type == TrackType::Instrument;
			// A track that stays selected keeps what its button made of it since, unless the setting came on.
			const bool selected = m_selectedTracks.count(id) != 0 && (notes ? m_midiFollows : m_audioFollows);
			if ((notes ? midi : audio && type == TrackType::Audio) && (!selected || m_followedTracks.count(id) != 0))
				followed.insert(id);
		}
		m_selectedTracks = tracks;
		m_followedTracks = std::move(followed);
		m_midiFollows = midi;
		m_audioFollows = audio;
		if (!showFollowed(&context))
			return;
		const bool saved = m_savedRevision == m_revision;
		const bool autoSaved = m_autoSavedRevision == m_revision;
		publish();
		if (saved)
			m_savedRevision = m_revision;
		if (autoSaved)
			m_autoSavedRevision = m_revision;
		announceHistory(context, true); // so that views take the channels in; the history stays as it was
	}

	bool ProjectModel::showFollowed(CommandContext* context)
	{
		bool changed = false;
		for (auto& [id, channel] : m_project.channels)
		{
			const bool armed = channel.armed();
			channel.recordFollows = m_followedTracks.count(channel.track) != 0 && !lockedByFreeze(m_project, channel);
			if (channel.armed() == armed)
				continue;
			changed = true;
			if (context != nullptr)
				context->emit("channel.changed", {{"channel", toJson(channel)}});
		}
		return changed;
	}

	Json ProjectModel::addRecording(Project& project, CommandContext& context, Jobs& jobs)
	{
		const Json& parameters = context.parameters();
		const std::string mode = parameters.value("mode", std::string(g_audioRecordModes[0]));
		const bool cycle = parameters.value("cycle", false);
		const std::string cycleMode =
			cycle ? parameters.value("cycleMode", std::string(g_midiCycleRecordModes[0])) : std::string("mix");
		const auto setting = [&context](const char* key)
		{ return context.call("settings.get", {{"key", key}}).at("value"); };
		MidiPlacing placing;
		placing.mode = parameters.value("midiMode", std::string(g_midiRecordModes[0]));
		placing.snap = parameters.value("snapToBars", false);
		placing.replaceInEditors = setting("midi.replaceInEditors").get<std::string>();
		placing.gap = setting("midi.lengthAdjustment").get<time::Ticks>() *
			(time::g_ticksPerQuarter / 4 / time::g_defaultDisplayTicksPerSixteenth);
		placing.reset = setting("midi.insertResetEvents").get<bool>();
		const bool discarded = parameters.value("discarded", false);
		const Run run = [this, &project, &context](const char* command, const Json& commandParameters)
		{ return runEdit(command, project, commandParameters, context); };

		// Cuts the track's unlocked audio events out of [start, end).
		const auto replace = [&project, &run](ObjectId track, time::Samples start, time::Samples end)
		{
			const auto overlapping = [&](bool inside)
			{
				Json found = Json::array();
				for (const auto& [id, event] : project.audioEvents)
				{
					const EventSpan span = eventSpan(project, event);
					if (event.track == track && !event.lock && span.start < end && span.end > start &&
						(!inside || (span.start >= start && span.end <= end)))
						found.push_back(id);
				}
				return found;
			};
			if (const Json cut = overlapping(false); !cut.empty())
				run("event.split", {{"events", cut}, {"positions", {start, end}}});
			if (const Json inside = overlapping(true); !inside.empty())
				run("event.remove", {{"events", inside}});
		};

		Json media = Json::array();
		Json clips = Json::array();
		Json events = Json::array();
		Json parts = Json::array();
		if (parameters.contains("project") && parameters.at("project").get<uint64_t>() != m_openedRevision)
		{
			context.emit("recording.failed",
				{{"reason", "the recording isn't added: another project was opened while it was recorded"}});
			context.markUnchanged(); // the project isn't modified (#546)
			return {{"media", media}, {"clips", clips}, {"events", events}, {"parts", parts}};
		}
		bool changed = false; // a track is there to add to, or chord events were recorded
		struct AudioTake
		{
			ObjectId track = 0;
			ObjectId clip = 0;
			Take take;
			time::Samples end = 0; // project samples
			size_t lap = 0;        // the track's laps before it: the pieces of a take that a split cut share it
		};
		std::vector<AudioTake> audio;         // the audio tracks' takes, added once every entry's file is
		std::map<ObjectId, size_t> lapCounts; // per audio track, how many laps its entries hold so far
		std::map<ObjectId, size_t> takeCount;
		for (const Json& entry : parameters.at("tracks"))
			takeCount[entry.at("track").get<ObjectId>()] += entry.at("takes").size();
		for (const Json& entry : parameters.at("tracks"))
		{
			const auto trackId = entry.at("track").get<ObjectId>();
			const auto found = project.trackById.find(trackId);
			if (found == project.trackById.end())
			{
				context.emit("recording.failed",
					{{"reason",
						"track " + std::to_string(trackId) + " was removed, so its recording " +
							entry.value("path", std::string("of MIDI")) + " isn't added"}});
				continue;
			}
			// Locked while it recorded: the other tracks' recordings are added. Any other command that adds to a
			// locked track is refused (requireLockedKept).
			if (found->second.lock && parameters.contains("project") && !entry.value("chordsOnly", false))
			{
				context.emit("recording.failed",
					{{"reason",
						found->second.name + " is locked, so its recording " +
							entry.value("path", std::string("of MIDI")) + " isn't added"}});
				continue;
			}
			const TrackType type = found->second.type;
			if ((type == TrackType::Midi || type == TrackType::Instrument) && entry.contains("overdub"))
			{
				changed = (!discarded && overdubExpression(project, run, found->second, entry)) || changed;
				continue;
			}
			changed = true;
			if (type == TrackType::Midi || type == TrackType::Instrument)
			{
				require(!entry.contains("path"),
					"track " + std::to_string(trackId) + " isn't an audio track: it records MIDI, not a file");
				if (entry.value("chordsOnly", false) || discarded)
					continue; // its notes only make chord events, below
				for (const Json& part : addMidiRecording(project, run, found->second, entry, placing, cycleMode))
					parts.push_back(part);
				continue;
			}
			require(type == TrackType::Audio, "track " + std::to_string(trackId) + " isn't an audio or MIDI track");
			require(entry.contains("path"), "audio track " + std::to_string(trackId) + " needs the path of its file");
			require(!entry.contains("notes") && !entry.contains("controllers"),
				"audio track " + std::to_string(trackId) + " records audio, not MIDI");
			const Json added = run("media.add", {{"path", entry.at("path")}}).at("media");
			const auto frames = added.at("length").get<time::Samples>();
			const double ratio = project.sampleRate / added.at("sampleRate").get<double>();
			std::vector<Take> takes;
			std::vector<size_t> takeLaps;
			for (const Json& item : entry.at("takes"))
			{
				size_t& lapCount = lapCounts[trackId];
				if (!item.value("continues", false) || lapCount == 0)
					++lapCount;
				takeLaps.push_back(lapCount - 1);
				const Take next{item.at("position").get<time::Samples>(), item.value("offset", time::Samples{0}),
					item.at("length").get<time::Samples>()};
				require(
					next.position >= 0 && next.offset >= 0 && next.length > 0 && next.offset + next.length <= frames,
					"a take must lie in its file, which has " + std::to_string(frames) + " frames");
				takes.push_back(next);
			}
			const ObjectId clip = run("clip.add", {{"media", added.at("id")}}).at("clip").at("id").get<ObjectId>();
			// Enable Automatic Hitpoint Detection (editing.automaticHitpointDetection, reference manual p. 1598):
			// the recorded file's clip gets its hitpoints detected in a job of its own, as an imported file does,
			// but with no undo step of its own — the detected hitpoints are analysis of the clip, which goes with
			// the clip when the recording is undone.
			if (automaticHitpointDetection(context))
				startDetectHitpointsJob(*this, jobs, clip, false);
			media.push_back(added.at("id"));
			clips.push_back(clip);
			if (discarded)
				continue;
			// A cycle recording divides its clip into regions, one per take (reference manual p. 226), named by lap.
			if (cycle && takeCount[trackId] > 1)
				for (size_t index = 0; index < takes.size(); ++index)
					run("clip.addRegion",
						{{"clip", clip}, {"start", takes[index].offset},
							{"end", takes[index].offset + takes[index].length},
							{"name", "Take " + std::to_string(takeLaps[index] + 1)}});

			for (size_t index = 0; index < takes.size(); ++index)
				audio.push_back({trackId, clip, takes[index],
					takes[index].position +
						static_cast<time::Samples>(std::llround(static_cast<double>(takes[index].length) * ratio)),
					takeLaps[index]});
		}
		// All entries of a track are one recording: a recording split into several files (#580) sends one per file,
		// and the cuts and lanes of each file's takes must not touch the events of the others.
		if (mode == "cycleHistoryReplace")
			for (const AudioTake& each : audio) // before any take is added, so that every take stays
				replace(each.track, each.take.position, each.end);
		// Keeping the takes, a cycle recording puts them on lanes of their own (reference manual p. 226): those that
		// overlap another take of the track, as laps do; one that a locate during recording started may overlap none.
		std::vector<bool> stacked(audio.size(), false);
		if (mode != "replace")
			for (size_t i = 0; i < audio.size(); ++i)
				for (size_t j = i + 1; j < audio.size(); ++j)
					if (audio[i].track == audio[j].track && audio[i].lap != audio[j].lap &&
						audio[i].take.position < audio[j].end && audio[j].take.position < audio[i].end)
						stacked[i] = stacked[j] = true;
		for (size_t i = 0; i < audio.size(); ++i) // a lap's pieces all stack if one does
			for (size_t j = i + 1; j < audio.size(); ++j)
				if (audio[i].track == audio[j].track && audio[i].lap == audio[j].lap && (stacked[i] || stacked[j]))
					stacked[i] = stacked[j] = true;
		std::map<ObjectId, std::pair<time::Samples, time::Samples>> stackedSpans; // per track
		for (size_t i = 0; i < audio.size(); ++i)
			if (stacked[i])
			{
				auto& span =
					stackedSpans.try_emplace(audio[i].track, audio[i].take.position, audio[i].end).first->second;
				span = {std::min(span.first, audio[i].take.position), std::max(span.second, audio[i].end)};
			}
		std::map<ObjectId, int> lanes; // the next lane per track
		for (const auto& [track, span] : stackedSpans)
			lanes[track] = firstFreeLane(project, track, span.first, span.second);
		std::map<std::pair<ObjectId, size_t>, int> lapLanes; // per track and lap
		for (size_t i = 0; i < audio.size(); ++i)
		{
			const AudioTake& each = audio[i];
			if (mode == "replace")
				replace(each.track, each.take.position, each.end);
			const time::Position at = time::rebase({time::TimeBase::Linear, each.take.position},
				project.trackById.at(each.track).timeBase, project.tempo, project.sampleRate);
			const Json event = run("audioEvent.add",
				{{"track", each.track}, {"clip", each.clip}, {"position", at.value}, {"offset", each.take.offset},
					{"length", each.take.length}})
								   .at("event")
								   .at("id");
			// Recorded events follow global transpose with the project root key, or with transpose events are
			// independent of it, as recorded MIDI parts (#1368, reference manual p. 420).
			const bool transposed = !project.transpose.events.empty();
			if (transposed || project.rootKey >= 0)
				run("audioEvent.set",
					{{"event", event}, {"rootKey", transposed ? std::string() : rootKeyName(project.rootKey)},
						{"globalTranspose", transposed ? "independent" : "follow"}});
			if (stacked[i])
			{
				const auto [lane, inserted] = lapLanes.try_emplace({each.track, each.lap}, lanes[each.track]);
				if (inserted)
					++lanes[each.track];
				run("event.set", {{"events", Json::array({event})}, {"lane", std::min(lane->second, g_lastLane)}});
			}
			events.push_back(event);
		}
		// Recording chord events (#933, reference manual p. 1345): with the chord track record-enabled, the chords
		// that the notes recorded in each take make replace the chord events over that take, so that the laps of a
		// cycle recording don't mix and the last lap that recorded notes wins.
		if (project.chords.recordEnable && parameters.value("chordEvents", true) && !discarded)
		{
			struct Lap
			{
				std::vector<ChordNote> notes;
				time::Samples from = std::numeric_limits<time::Samples>::max();
				time::Samples to = std::numeric_limits<time::Samples>::min();
			};
			std::vector<Lap> laps;
			const auto ticks = [&project](time::Samples samples)
			{ return project.tempo.toTicks(samples, project.sampleRate); };
			for (const Json& entry : parameters.at("tracks"))
			{
				const Json& takes = entry.at("takes");
				if (laps.size() < takes.size())
					laps.resize(takes.size());
				for (size_t i = 0; i < takes.size(); ++i)
				{
					const auto position = takes[i].at("position").get<time::Samples>();
					laps[i].from = std::min(laps[i].from, position);
					laps[i].to = std::max(laps[i].to, position + takes[i].at("length").get<time::Samples>());
				}
				for (const Json& note : entry.value("notes", Json::array()))
				{
					const auto take = note.value("take", size_t{0});
					const auto position = note.at("position").get<time::Samples>();
					if (take < takes.size())
						laps[take].notes.push_back({ticks(position),
							ticks(position + note.at("length").get<time::Samples>()), note.at("pitch").get<int>()});
				}
			}
			for (const Lap& lap : laps)
				if (!lap.notes.empty())
				{
					recordChordEvents(project, lap.notes, ticks(lap.from), ticks(lap.to), context);
					changed = true;
				}
		}
		if (!changed)
			context.markUnchanged(); // every track is gone: the project isn't modified (#546)
		Json result = {{"media", media}, {"clips", clips}, {"events", events}, {"parts", parts}};
		if (discarded)
		{
			context.markUnrecorded(); // undo doesn't bring it back (reference manual p. 340)
			ProjectChange added;
			for (const Json& id : media)
				added.media.push_back({id.get<ObjectId>(), std::nullopt, project.media.at(id.get<ObjectId>())});
			noteNewFiles(added, context.internal()); // as an undo step would (project.newFiles)
		}
		context.emit(discarded ? "recording.discarded" : "recording.added", result);
		return result;
	}
}
