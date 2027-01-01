// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

// Hermode tuning (#3375, reference manual pp. 130, 1101-1103, docs/features/midi-modifiers.md): retunes sounding
// notes towards pure thirds, fifths and, in one mode, natural sevenths, within the limits of the project's HMT Type
// and HMT Depth. It only changes the notes' tuning as they sound, not the notes themselves. Octaves are pure, so the
// offsets are solved directly for the pitch classes that sound.
namespace gnubase::engine::midi
{
	enum class HmtType : uint8_t
	{
		None,
		Reference, // pure 3/5
		Classic,   // pure 3/5, equalized a little towards 12-tone equal temperament
		PopJazz,   // 3/5/7
		Baroque,   // 3/5 adaptive: follows the harmony heard before
	};

	inline constexpr std::array<const char*, 5> g_hmtTypes = {"none", "reference", "classic", "popJazz", "baroque"};
	inline constexpr int g_hmtMaxDepth = 100;

	// How far a note may leave 12-tone equal temperament, in cents, before the depth scales it.
	inline constexpr double g_hmtMaxCents = 50.0;

	const char* toString(HmtType type);
	std::optional<HmtType> hmtTypeFromString(const std::string& name);

	// A note sounding in a Hermode calculation. Analysis notes give the harmony; tuned notes receive a retuning;
	// an analysis note that isn't tuned stays at 0 cents and gives the others their reference. Notes an octave apart
	// share one offset.
	struct HmtNote
	{
		int pitch = 60; // MIDI key, 0 to 127
		bool analysis = false;
		bool tuned = false;
	};

	// Writes the offsets from 12-tone equal temperament, in cents, of each note to offsets, no allocation. notes has
	// count entries, of any number. previousByPitch, when given, holds 128 offsets from the harmony before, before
	// the depth is applied, in cents, which Baroque mode adapts to. Without analysis notes, or when the type is None
	// or the depth 0, every offset is 0. When no analysis note stays at 0, the offsets of the harmony are centered on
	// equal temperament, their sum 0.
	void hermodeOffsets(const HmtNote* notes, size_t count, HmtType type, int depthPercent,
		const double* previousByPitch, double* offsets) noexcept;
}
