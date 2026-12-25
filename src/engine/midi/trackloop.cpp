// SPDX-License-Identifier: GPL-3.0-or-later
// The events of a MIDI part in the editors' Independent Track Loop (#719, reference manual pp. 700-701, 1142).
#include "engine/midi/trackloop.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace gnubase::engine::midi
{
	namespace
	{
		time::Ticks ticksOf(const Project& project, time::TimeBase base, int64_t value)
		{
			return time::toTicks(time::Position{base, value}, project.tempo, project.sampleRate);
		}

		// What an event replaces while it is in effect: the controller of its channel, or the direction of its name.
		using Kind = std::tuple<ControllerType, uint8_t, uint16_t, std::string>;

		Kind kindOf(const Controller& event)
		{
			return {
				event.type, event.channel, lanePerNumber(event.type) ? event.number : uint16_t{0}, event.articulation};
		}

		// Whether an event stays in effect after its position: SysEx and meta events don't.
		bool holds(const Controller& event)
		{
			return !event.muted &&
				(hasChannel(event.type) || event.type == ControllerType::Articulation ||
					event.type == ControllerType::Dynamics);
		}

		// What is in effect where a loop starts and changes in it, in the order it came: the last event of each kind
		// before the loop, but of a kind whose own event lies at the loop's start. A loop with a direction needs those
		// of every name, as only their map knows which are of its group.
		std::vector<const Controller*> heldEvents(
			const MidiPart& part, time::Ticks start, const std::vector<const Controller*>& loop)
		{
			std::set<Kind> changing;
			std::set<Kind> atStart;
			bool directions = false;
			for (const Controller* event : loop)
				if (holds(*event))
				{
					changing.insert(kindOf(*event));
					directions = directions || event->type == ControllerType::Articulation;
					if (event->position == start)
						atStart.insert(kindOf(*event));
				}
			std::vector<const Controller*> before;
			for (const auto& [id, event] : part.controllers)
				if (event.position < start && holds(event) && atStart.count(kindOf(event)) == 0 &&
					(changing.count(kindOf(event)) != 0 || (directions && event.type == ControllerType::Articulation)))
					before.push_back(&event);
			std::stable_sort(before.begin(), before.end(),
				[](const Controller* a, const Controller* b) { return a->position < b->position; });
			std::set<Kind> found;
			std::vector<const Controller*> held;
			for (auto event = before.rbegin(); event != before.rend(); ++event)
				if (found.insert(kindOf(**event)).second)
					held.push_back(*event);
			std::reverse(held.begin(), held.end());
			return held;
		}
	}

	MidiPart repeatedLoop(const MidiPart& part, time::Ticks start, time::Ticks end, time::Ticks until,
		const std::optional<std::pair<time::Ticks, time::Ticks>>& cycle)
	{
		std::vector<const Note*> notes;
		std::vector<const Controller*> controllers;
		MidiPart looped = part;
		looped.notes.clear();
		looped.controllers.clear();
		for (const auto& [id, note] : part.notes)
			if (note.position < start)
				looped.notes[id] = note;
			else if (note.position < end)
				notes.push_back(&note);
		for (const auto& [id, event] : part.controllers)
			if (event.position < start)
				looped.controllers[id] = event;
			else if (event.position < end)
				controllers.push_back(&event);
		const std::vector<const Controller*> held = heldEvents(part, start, controllers);

		// Of events at one position the one with the higher id comes later, so the repeats' ids go up in the order of
		// the loop's, whose map has them by id.
		ObjectId nextId = g_lastEventId;
		// The loop from one position on, once and again up to another.
		const auto repeat = [&](time::Ticks from, time::Ticks to)
		{
			for (time::Ticks at = from; at < to; at += end - start)
			{
				const time::Ticks moved = at - start;
				const time::Ticks stop = std::min(at + end - start, to);
				std::map<ObjectId, ObjectId> newIds; // the notes' in this repeat
				for (const Note* note : notes)
					if (note->position + moved < stop)
					{
						Note again = *note;
						if (moved != 0)
							again.id = newIds[note->id] = ++nextId;
						moveWithOrigin(again, moved);
						again.length = std::min(note->length, stop - again.position);
						// A cut note has no release phase, whose points would be the rest of its own.
						again.releaseLength = std::min(note->releaseLength, stop - again.position - again.length);
						looped.notes[again.id] = std::move(again);
					}
				// Before the loop's own events there, which count.
				if (moved != 0)
					for (const Controller* event : held)
					{
						Controller again = *event;
						again.id = ++nextId;
						again.position = at;
						again.curve = ControllerCurve::Step;
						again.quantizeOrigin.reset();
						looped.controllers[again.id] = std::move(again);
					}
				for (const Controller* event : controllers)
					if (event->position + moved < stop)
					{
						Controller again = *event;
						moveWithOrigin(again, moved);
						if (moved != 0)
						{
							again.id = ++nextId;
							followNote(again, newIds);
							// A ramp to the loop's start came from before the loop, not from the repeat before.
							if (event->position == start)
								again.curve = ControllerCurve::Step;
						}
						looped.controllers[again.id] = std::move(again);
					}
			}
		};
		if (cycle && cycle->first > start && cycle->first < until)
		{
			repeat(start, cycle->first);
			repeat(cycle->first, std::min(cycle->second, until));
			repeat(cycle->second, until);
		}
		else
		{
			repeat(start, until);
		}
		return looped;
	}

	std::optional<MidiPart> playedLoop(const Project& project, const MidiPart& part)
	{
		const auto loop =
			std::find_if(project.trackLoops.begin(), project.trackLoops.end(), [&part](const TrackLoop& each)
				{ return std::find(each.parts.begin(), each.parts.end(), part.id) != each.parts.end(); });
		if (loop == project.trackLoops.end())
			return std::nullopt;
		const time::Ticks start = ticksOf(project, part.position.base, part.position.value);
		const time::Ticks partEnd = ticksOf(project, part.position.base, part.position.value + part.length);
		time::Ticks until = project.tempo.toTicks(project.setup.length);
		std::optional<std::pair<time::Ticks, time::Ticks>> cycle;
		if (project.cycle && project.cycle->first < project.cycle->second)
		{
			const time::Ticks left = project.tempo.toTicks(project.cycle->first, project.sampleRate);
			const time::Ticks right = project.tempo.toTicks(project.cycle->second, project.sampleRate);
			until = std::max(until, right);
			cycle.emplace(left - start, right - start);
		}
		// No longer than a project can be, as the locators can lie far behind that.
		until = std::max(partEnd, std::min(until, project.tempo.toTicks(g_maxProjectLength)));
		// The part hides what lies past its end, in the loop too.
		MidiPart shown = part;
		for (auto note = shown.notes.begin(); note != shown.notes.end();)
		{
			const time::Ticks left = partEnd - start - note->second.position;
			note->second.length = std::min(note->second.length, left);
			note->second.releaseLength = std::min(note->second.releaseLength, left - note->second.length);
			note = note->second.position >= partEnd - start ? shown.notes.erase(note) : std::next(note);
		}
		for (auto event = shown.controllers.begin(); event != shown.controllers.end();)
			event = event->second.position >= partEnd - start ? shown.controllers.erase(event) : std::next(event);
		MidiPart looped = repeatedLoop(shown, loop->start - start, loop->end - start, until - start, cycle);
		looped.position = {time::TimeBase::Musical, start};
		looped.length = until - start;
		return looped;
	}
}
