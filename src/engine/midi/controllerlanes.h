// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;
}

// The controller lanes (#128, reference manual pp. 1157-1188): docs/features/controller-lanes.md describes them.
namespace gnubase::engine::midi
{
	// What a controller lane shows: a property of the notes, or the controller events of a type. The controller
	// types have controller.add's names. articulations is the Articulations lane (#1112, reference manual p. 1287):
	// the directions and the notes' attributes of the track's articulation map, which controller.line doesn't draw.
	// Nor does it draw the events of the sysEx and dynamics lanes (#737, p. 1158), which have no value.
	inline constexpr std::array<const char*, 14> g_laneTypes = {"velocity", "offVelocity", "probability",
		"velocityVariance", "controller", "pitchBend", "channelPressure", "polyPressure", "program", "articulations",
		"registered", "assignable", "sysEx", "dynamics"};

	bool isLaneType(const std::string& type);
	// Whether the lane shows a property of the notes rather than controller events.
	bool isNoteLane(const std::string& type);

	// A point of a line: a position and a value, in the lane's range for controller.line.
	struct LinePoint
	{
		time::Ticks position = 0;
		double value = 0.0;
	};

	// The pitchbend controller lane's semitones grid (#737, reference manual pp. 1173-1176): a pitchbend value 0-1
	// as semitones, from the grid's down at the lane's bottom to its up at the top, and the value at a semitone, 0-1;
	// and a value snapped to the nearest semitone, which changes nothing while Snap Pitchbend Events is off.
	double pitchbendSemitones(const PitchbendGrid& grid, double value);
	double pitchbendValueAtSemitone(const PitchbendGrid& grid, double semitones);
	double pitchbendSnap(const PitchbendGrid& grid, double value);

	// Nothing plays before the project's start: controllers that a negative track delay (#2930) moved there, to
	// positions below 0, go out at the start, of each kind only the last, as at a jump, so that those of up to two
	// seconds don't fill a block's event buffer. The parameter numbers (CC 96 to 101) and data entries (CC 6 and 38)
	// all go out, as they only mean something in their order, and so do the events without a channel, such as SysEx.
	// controllerOf gives an event's controller (of a const one too), kindOf what else tells its kind besides the type,
	// number and channel.
	template <typename Event, typename ControllerOf, typename KindOf>
	void startAtZero(std::vector<Event>& events, ControllerOf controllerOf, KindOf kindOf)
	{
		std::stable_sort(events.begin(), events.end(), [&controllerOf](const Event& a, const Event& b)
			{ return controllerOf(a).position < controllerOf(b).position; });
		std::set<std::tuple<ControllerType, uint16_t, uint8_t, uint64_t>> sent;
		std::vector<Event> kept; // from the last to the first
		for (auto each = events.rbegin(); each != events.rend(); ++each)
		{
			auto& controller = controllerOf(*each);
			const bool parameter = controller.type == ControllerType::Control &&
				(controller.number == 6 || controller.number == 38 ||
					(controller.number >= 96 && controller.number <= 101));
			if (controller.position < 0 && hasChannel(controller.type) && !parameter &&
				!sent.insert({controller.type, controller.number, controller.channel, kindOf(*each)}).second)
				continue;
			controller.position = std::max<int64_t>(controller.position, 0);
			kept.push_back(std::move(*each));
		}
		std::reverse(kept.begin(), kept.end());
		events = std::move(kept);
	}

	// Ramps between controller events (reference manual pp. 1181-1182): an event's value at MIDI 1.0's resolution,
	// 0-127, a pitch bend's 0-16383, or a registered or assignable controller's 14 bits; and the value of a ramp from
	// one event to the next at a share of the way, 0 at the first and 1 at the second, along the straight line or, with
	// a bend (-1 to 1) from the handle on the ramp, a curve that bulges toward higher values for a positive bend and
	// lower ones for a negative one, whichever way the ramp goes.
	uint32_t curveMidi1Value(ControllerType type, uint32_t value);
	uint32_t rampValue(uint32_t from, uint32_t to, double share, double bend = 0.0);
	// The share of the ramp's travel, 0-1, that the value has made at a share of the way; a falling ramp is
	// not rising. rampBend is the bend that puts the curve's middle an offset (a share of the ramp's travel, up
	// positive) away from the straight line: the handle's drag; it stops at the bend's limits of 1 and -1.
	double rampShare(double share, double bend, bool rising);
	double rampBend(double offset);

	// Snaps a controller event's value to its part's track's semitones grid, when the track has Snap Pitchbend Events
	// on and the event is a pitchbend one (pp. 1173-1176): Snap Pitchbend Events restricts their vertical movement and
	// positioning to the grid, except in the controller event editor, which controller.transform serves.
	void snapPitchbendValue(const Project& project, const MidiPart& part, Controller& event);

	// What the line tool draws in a mode (reference manual pp. 1186, 1213), from one point to another, from <= to:
	// controller.line's values, and the key editor's notes along a line (#679). line goes straight from the start value
	// to the end value; parabola starts slowly, with reverse fast; sine, triangle and square go from the start value
	// to the end value and back once every period ticks, counted from the start. The line tool's modifier keys (p.
	// 1186) shape it further: exponent is the parabola's (Shift), phase the periodic modes' starting phase as a share
	// of a period (Ctrl), offset moves the whole curve's values (Alt) and pulse is where the triangle peaks and the
	// square's pulse ends, as a share of a period (Shift+Ctrl, sawtooth curves).
	struct LineShape
	{
		std::string mode;
		LinePoint from;
		LinePoint to;
		bool reverse = false;
		time::Ticks period = 1;
		double exponent = 2.0;
		double phase = 0.0;
		double offset = 0.0;
		double pulse = 0.5;

		double at(time::Ticks position) const;
	};

	// Whether a note of a part plays: notePlays if it isn't muted and its play probability draws it,
	// probabilityPlays by the probability alone. And the velocity it plays with, by its velocity variance. The draws
	// are a number from 0 to 1 that the part's, the note's, the purpose and the pass fix: the same for any number of
	// threads and on every playback of the same pass, so rendering stays deterministic (reference manual pp. 1171,
	// 1173). Each cycle pass draws anew; pass 0 is the first, which note.apply makes permanent, keeping muted notes
	// and their mute.
	uint64_t rollSeed(ObjectId part, ObjectId note) noexcept;
	double rollChance(uint64_t seed, uint64_t purpose, uint64_t pass) noexcept;
	bool notePlays(const Note& note, ObjectId part, uint64_t pass = 0);
	bool probabilityPlays(const Note& note, ObjectId part, uint64_t pass = 0);
	uint16_t playedVelocity(const Note& note, ObjectId part, uint64_t pass = 0);

	// The notes of a part by key, for its poly pressure: find gives the note whose key a poly pressure event presses,
	// of the notes of its pitch and channel the one that sounds at its position, the latest started if several do, or
	// null if none does. The pressure plays where that note plays, after the MIDI modifiers and the transposition
	// (docs/features/midi-modifiers.md). anyChannel, for a track with a MIDI channel of its own, which plays both on
	// it: of its pitch on any channel. The notes must outlive it.
	class PressedNotes
	{
	public:
		PressedNotes(const std::map<ObjectId, Note>& notes, bool anyChannel);
		const Note* find(const Controller& pressure) const;

	private:
		// A key's notes by start, and for each the latest end of it and those before it.
		struct Key
		{
			std::vector<const Note*> notes;
			std::vector<time::Ticks> ends;
		};
		uint16_t keyOf(uint8_t channel, uint8_t pitch) const noexcept;

		bool m_anyChannel = false;
		std::map<uint16_t, Key> m_keys; // by channel * 128 + pitch, channel 0 with m_anyChannel
	};

	// Registers note.apply and controller.line, controller.transform (the controller event editor's smart controls,
	// p. 1187), and the lane context menu's controller.copy, controller.cut and controller.paste (pp. 1160, 1180).
	void registerControllerLaneCommands(ProjectModel& model, Engine& engine);
}
