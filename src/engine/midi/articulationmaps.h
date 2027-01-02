// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/schema.h"

#include <map>

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;

	// The map as project.get lists it.
	Json toJson(const ArticulationMap& map);
}

// Articulation maps (#175, reference manual pp. 1262-1292): docs/features/articulation-maps.md describes them.
namespace gnubase::engine::midi
{
	// The articulation map a track's notes play through, or none.
	const ArticulationMap* articulationMapOf(const Project& project, ObjectId track);

	// The sound slot each of a part's notes plays, by note id, for the notes that have one: the slot whose
	// articulations are those of the note (its attributes and the directions in effect at its start), else the
	// closest match, the slot that matches the most important groups, else the first one, the default slot. A slot
	// is looked up for an articulation in the order the map says (#3381, p. 1277): the articulation itself, the
	// one its alias names, one with its playback technique, then one with its fallback's technique.
	std::map<ObjectId, size_t> soundSlots(const ArticulationMap& map, const MidiPart& part);
	// The same for a map and a part as project.get lists them, which the sound slots lane shows (#1112, p. 1287).
	std::map<ObjectId, size_t> soundSlots(const Json& map, const Json& part);
	// The add-on slots (pp. 1272, 1281) each note of a part plays besides its sound slot, by note id, for the notes
	// that have any: those whose articulations are all in effect for the note.
	std::map<ObjectId, std::vector<size_t>> addOnSlots(const ArticulationMap& map, const MidiPart& part);

	// A note's velocity (16 bits) as a slot plays it: by its velocity percent, then in its velocity range (#1113).
	// Real-time safe.
	uint16_t slotVelocity(const SoundSlot& slot, uint16_t velocity) noexcept;

	// A sound slot's MIDI 2.0 note-on attribute (#1862): the orchestral articulation profile's classification
	// (0x10-0x1F) and 16-bit data; type 0 for none. Real-time safe.
	struct NoteAttribute
	{
		uint8_t type = 0;
		uint16_t data = 0;
	};

	// The attribute the slot's output mapping sends, or {0, 0}; a map has at most one attribute output per slot.
	NoteAttribute slotAttribute(const SoundSlot& slot) noexcept;

	// The first sound slot whose output mapping sends the attribute, or -1. Real-time safe.
	int slotWithAttribute(const ArticulationMap& map, uint8_t type, uint16_t data) noexcept;

	// Whether two slots have articulations of a group in common. Real-time safe.
	bool shareGroup(const ArticulationMap& map, const SoundSlot& a, const SoundSlot& b) noexcept;

	// Remote triggers (pp. 1263, 1268) in what a recording brings to a track with the map, as recording.add takes
	// it: notes and controllers with positions in samples. Takes the notes (key switches) or program changes that
	// trigger slots out and adds directions (articulation controller events) where they select a slot, and the
	// attributes of the slot that is selected where a note starts to the note.
	void applyRemoteTriggers(const ArticulationMap& map, Json& notes, Json& controllers);

	// Applies the fields json has to map. Throws std::invalid_argument naming the field, for a value a map can't have.
	ArticulationMap articulationMapFromJson(const Json& json, ArticulationMap map);

	// A new map (Add Map, p. 1280): one group and neither articulations nor sound slots.
	ArticulationMap newArticulationMap();

	// The symbols an articulation may show in place of its name (#3381, p. 1277), by id: the UI draws the one a
	// map names, resources/icons/articulation-<id>.svg.
	const std::vector<std::string>& articulationSymbols();

	// The playback techniques a project can name (#3381, p. 1277), by id: what an articulation means musically,
	// whichever map it is in, which the UI offers where one is chosen. An articulation names one of them or its own.
	const std::vector<std::string>& articulationTechniques();

	// What an articulation means musically: its playback technique, else its name, since a preset articulation's
	// technique is its name (#3381, p. 1277).
	std::string techniqueOf(const Articulation& articulation);

	// Keeps with the note what its articulations mean (Note::articulationTechniques), which map is the track's: a
	// map that doesn't know an articulation's name later plays the articulation of that technique instead, also
	// after the map that knew it is gone (#3381, pp. 1277-1278).
	void keepTechniques(Note& note, const ArticulationMap* map);

	// Registers articulationMap.add, articulationMap.set, articulationMap.remove, articulationMap.export,
	// articulationMap.import, articulationMap.soundSlots, articulationMap.remoteTriggers and
	// articulationMap.setTriggerMode.
	void registerArticulationMapCommands(ProjectModel& model, Engine& engine);
}
