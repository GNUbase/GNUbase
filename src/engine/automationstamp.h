// SPDX-License-Identifier: GPL-3.0-or-later
// Where playback was when the audio thread queued a write, carried with the write so that the command thread
// judges it by that state and not by a later transport (#70, #2502).
#pragma once

#include <cstdint>
#include <optional>

namespace gnubase::engine
{
	struct FaderWritePosition
	{
		uint32_t delay = 0;
		int64_t start = -1;    // project sample where the current continuous run began
		int64_t position = -1; // the sample at the fader, or -1 until this run reaches it
	};

	// What playback had at a frame: where it played, its cycle lap with the right locator the lap jumped from, and
	// the arranger turns with where the last one jumped from.
	struct TransportStamp
	{
		bool playing = false;
		int64_t position = -1;         // project samples of the frame; -1 while not playing
		uint64_t lap = 0;              // transport.get's laps at the frame
		uint64_t arrangerJumps = 0;    // transport.get's arrangerJumps at the frame
		uint64_t locates = 0;          // transport.get's locates at the frame
		int64_t lapFrom = -1;          // the right locator of the lap the frame played in, -1 before a lap
		int64_t arrangerJumpFrom = -1; // where the last arranger turn before the frame jumped from, -1 before one
	};

	// A write that a command thread applies later than it happened: a plugin's own gesture (#70) or MIDI
	// controller input (#2502). Without a stamp the write is at the transport as it is now, and held is whether it
	// touches a control that stays held until it is released; controller input and gesture-less changes don't.
	struct AutomationWrite
	{
		std::optional<TransportStamp> stamp;
		bool held = true;
		// The value before the write, if it is known (controller input's isn't): a lane without points keeps it from
		// the project's start up to the write (initial values).
		std::optional<double> before;
		// False for one write of many: the caller announces the lane once they are all written, as each announcement
		// has all of the lane's points (#3172).
		bool announce = true;
	};
}
