// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

// Drum tracks (#182, docs/features/drum-track.md): instrument tracks that play the built-in drum machine, with its
// pads' names and samples in their channel.
namespace gnubase::engine
{
	class CommandContext;
	class Engine;
	class ProjectModel;

	// drum.create, drum.loadPad, drum.setPad, drum.copyPad and drum.resetPad.
	void registerDrumCommands(ProjectModel& model, Engine& engine);

	// The channel's drum machine pads that play something (their instrument isn't Off), from the lowest note up.
	std::vector<int> playingDrumPads(const Channel& channel);

	// A pad's name: its own, else its sample's clip's, else the General MIDI sound's of its note or of the note it
	// goes by (DrumPad::sound).
	std::string drumPadName(const Project& project, const Channel& channel, int pad);

	// Renames the lanes of the track's drum patterns that play the pad, or every pad with a negative one, after it,
	// emitting pattern.changed.
	void syncDrumLanes(Project& project, const Channel& channel, CommandContext& context, int pad = -1);

	// The pool folder Drum Machine at the pool's top, where the pads' samples go (reference manual p. 980), made if the
	// pool has none; emitting poolFolder.added then, with a context.
	ObjectId drumPoolFolder(Project& project, CommandContext* context);

	// The drum machine's channel of a drum track, or nullptr for any other track.
	const Channel* drumChannelOf(const Project& project, ObjectId track);

	// The channel of the built-in drum machine the track plays: a drum track's own, or the instrument track's that a
	// MIDI track plays to; nullptr for none.
	const Channel* playedDrums(const Project& project, ObjectId track);

	// The sounds of the instrument a track plays (reference manual p. 1234), its own or the one a MIDI track plays to:
	// the drum machine's pads that play something, or the keys a plugin instrument names.
	struct InstrumentSounds
	{
		ObjectId track = 0;               // the instrument's
		std::map<int, std::string> names; // by pitch
	};
	// None for an instrument that can't tell.
	std::optional<InstrumentSounds> instrumentSounds(const Project& project, ObjectId track);
}
