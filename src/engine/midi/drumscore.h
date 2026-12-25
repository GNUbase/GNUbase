// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"

#include <array>
#include <string>

// The drum maps' score settings (#1838, reference manual p. 1237): docs/features/drum-editor.md describes them.
namespace gnubase::engine::midi
{
	// The notehead sets (DrumScore::notehead): each has a head for quarter and shorter notes and one for longer ones.
	inline constexpr std::array<const char*, 12> g_drumNoteheads = {"default", "circled", "x", "circleX", "plus",
		"diamond", "triangleUp", "triangleDown", "triangleLeft", "triangleRight", "slash", "rectangular"};
	// The voices (DrumScore::voice): Stem Up 1, Stem Down 1, Stem Up 2, Stem Down 2.
	inline constexpr std::array<const char*, 4> g_drumVoices = {"up1", "down1", "up2", "down2"};
	// The unpitched percussion instruments (DrumScore::instrumentType).
	inline constexpr std::array<const char*, 33> g_drumInstrumentTypes = {"none", "bassDrum", "snareDrum", "tom",
		"floorTom", "hiHat", "crashCymbal", "rideCymbal", "chinaCymbal", "splashCymbal", "gong", "handClap",
		"fingerSnap", "sticks", "tambourine", "cowbell", "vibraslap", "bongos", "congas", "timbales", "agogo", "cabasa",
		"maracas", "shaker", "whistle", "guiro", "claves", "woodBlock", "cuica", "triangle", "castanets", "sleighBells",
		"surdo"};
	// The playing techniques (DrumScore::technique).
	inline constexpr std::array<const char*, 11> g_drumTechniques = {
		"none", "open", "halfOpen", "closed", "foot", "sideStick", "rimShot", "rim", "bell", "mute", "scrape"};

	// The score settings that a drum sound's name says, such as a snare drum's for "Snare 2", with the display notes,
	// noteheads and voices usual for a drum set on a five-line staff; for other names no instrument type and fallback
	// as the display note.
	DrumScore drumScoreFor(const std::string& name, uint8_t fallback);
	// Gives a map's sound of the pitch the score settings of its name.
	void setDrumScore(DrumMap& map, int pitch);
}
