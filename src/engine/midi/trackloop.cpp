// SPDX-License-Identifier: GPL-3.0-or-later
// The events of a MIDI part in the editors' Independent Track Loop (#719, reference manual pp. 700-701, 1142).
#include "engine/midi/trackloop.h"

#include <algorithm>
#include <iterator>
#include <set>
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

		// What an event's value replaces: the controller of its channel.
		using Kind = std::tuple<ControllerType, uint8_t, uint16_t>;

		Kind kindOf(const Controller& event)
		{
			return {event.type, event.channel, lanePerNumber(event.type) ? event.number : uint16_t{0}};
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
		// What is in effect where the loop starts, of what changes in it: the last value of each controller, and all
		// directions, whose groups their map knows.
		std::set<Kind> changing;
		for (const Controller* event : controllers)
			changing.insert(kindOf(*event));
		std::vector<const Controller*> before;
		for (const auto& [id, event] : part.controllers)
			if (event.position < start && !event.muted && changing.count(kindOf(event)) != 0)
				before.push_back(&event);
		std::stable_sort(before.begin(), before.end(),
			[](const Controller* a, const Controller* b) { return a->position < b->position; });
		std::vector<const Controller*> held; // the latest first
		std::set<Kind> found;
		for (auto event = before.rbegin(); event != before.rend(); ++event)
			if (found.insert(kindOf(**event)).second || (*event)->type == ControllerType::Articulation)
				held.push_back(*event);

		ObjectId nextId = std::numeric_limits<ObjectId>::max();
		// The loop from one position on, once and again up to another.
		const auto repeat = [&](time::Ticks from, time::Ticks to)
		{
			for (time::Ticks at = from; at < to; at += end - start)
			{
				const time::Ticks moved = at - start;
				const time::Ticks stop = std::min(at + end - start, to);
				for (const Controller* event : controllers)
					if (event->position + moved < stop)
					{
						Controller again = *event;
						again.id = moved == 0 ? event->id : nextId--;
						again.position += moved;
						looped.controllers[again.id] = std::move(again);
					}
				// With lower ids than the loop's own events there, which come after them and count.
				if (moved != 0)
					for (const Controller* event : held)
					{
						Controller again = *event;
						again.id = nextId--;
						again.position = at;
						again.curve = ControllerCurve::Step;
						looped.controllers[again.id] = std::move(again);
					}
				for (const Note* note : notes)
					if (note->position + moved < stop)
					{
						Note again = *note;
						again.id = moved == 0 ? note->id : nextId--;
						again.position += moved;
						again.length = std::min(note->length, stop - again.position);
						looped.notes[again.id] = std::move(again);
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
		time::Ticks until = std::max(partEnd, project.tempo.toTicks(project.setup.length));
		std::optional<std::pair<time::Ticks, time::Ticks>> cycle;
		if (project.cycle && project.cycle->first < project.cycle->second)
		{
			const time::Ticks left = project.tempo.toTicks(project.cycle->first, project.sampleRate);
			const time::Ticks right = project.tempo.toTicks(project.cycle->second, project.sampleRate);
			until = std::max(until, right);
			cycle.emplace(left - start, right - start);
		}
		// The part hides what lies past its end, in the loop too.
		MidiPart shown = part;
		for (auto note = shown.notes.begin(); note != shown.notes.end();)
		{
			note->second.length = std::min(note->second.length, partEnd - start - note->second.position);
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
