// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/cpr/cpr.h"
#include "engine/document/document.h"
#include "engine/time/tempomap.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// What a project file holds, in the engine's terms: the tracks of its track list with the parts on them and the notes
// in those parts, plus its tempo and time signatures. Nothing here has an id yet and nothing is added to a project;
// that is the importer's step (cprcommands.cpp), and tests use this one on its own.
namespace gnubase::engine::cprconvert
{
	// A project file counts 480 ticks to the quarter note; the engine counts g_ticksPerQuarter.
	int64_t toTicks(double ticks);

	struct Part
	{
		std::string name;
		time::Ticks position = 0; // on the timeline, in ticks
		time::Ticks length = 0;
		std::vector<Note> notes;
		std::vector<Controller> controllers;
	};

	struct Track
	{
		std::string name;
		TrackType type = TrackType::Midi;
		std::vector<Part> parts;
		std::vector<Track> tracks; // a folder track's tracks
	};

	struct Content
	{
		std::vector<Track> tracks;
		std::vector<time::TempoPoint> tempo;
		std::vector<time::SignatureChange> signatures;
		// Parts that are missing or that the reader stopped inside: they are left out rather than imported as they
		// read.
		std::size_t incompleteParts = 0;
		// Tracks of the conductor (tempo, time signature, markers, chord, transpose, ...): their content is the
		// project's tempo and signatures, which come out of `tempo` and `signatures`, so they get no track.
		std::size_t conductorTracks = 0;
		// Tracks of a class this reader does not know. They get no track either, since what they hold is a guess.
		std::size_t unknownTracks = 0;
		// Parts that no track of the file encloses. They are left out, since nothing says which track they are on.
		std::size_t unownedParts = 0;
		// Events that are neither notes nor the controllers this reader maps, per part, including the object a part
		// skips over. They are left out of the parts.
		std::size_t skippedEvents = 0;
	};

	// The arrangement of a project file as the engine's tracks, parts and notes. Throws nothing: what it cannot map
	// it counts.
	Content convert(const cpr::Arrangement& arrangement);
}
