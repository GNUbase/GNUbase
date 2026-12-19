// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"

#include <array>
#include <cstdint>
#include <string>

namespace gnubase::engine
{
	class AudioEngine;
	class Engine;
	class ProjectModel;
}

// Drum maps (#129, reference manual pp. 1235-1240): docs/features/drum-editor.md describes them.
namespace gnubase::engine::midi
{
	// The GM Map (p. 1237): General MIDI's percussion names, every I-note and O-note its own pitch, channel 10 and a
	// 1/16 snap. Its id is 0 until it gets the project's (0 is no map).
	DrumMap gmDrumMap();
	// New Map (p. 1236): "Empty Map", the sounds named Sound 1, Sound 2 and so on, on the track's channel.
	DrumMap emptyDrumMap();

	// The drum map a track's notes play through, or none.
	const DrumMap* drumMapOf(const Project& project, ObjectId track);
	// The pitch that a note played in on a track becomes: the first sound, by pitch, whose I-note it is, or itself.
	uint8_t inputPitch(const Project& project, ObjectId track, uint8_t played);
	// inputPitch for each of the 128 notes played in, through the map.
	std::array<uint8_t, g_drumSounds> inputPitches(const DrumMap& map);

	// A drum map file (.drm): XML with the map's name, its sounds and their order.
	std::string writeDrumMapFile(const DrumMap& map);
	// Throws std::runtime_error if the text isn't one.
	DrumMap readDrumMapFile(const std::string& text);

	// Registers drumMap.add, drumMap.fromInstrument, drumMap.set, drumMap.remove, drumMap.export and drumMap.import.
	void registerDrumMapCommands(ProjectModel& model, Engine& engine);
	// Registers drumMap.audition, which plays a sound on a MIDI output port right away, so it needs the audio
	// engine's MIDI ports; call it where the audio engine exists (Engine's constructor).
	void registerDrumMapAuditionCommand(ProjectModel& model, Engine& engine, AudioEngine& audio);
}
