// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cmath>
#include <vector>

// Monophonic audio for the tests of what finds and changes its notes (#183, #184).
namespace gnubase::test
{
	struct Tone
	{
		double pitch = 0.0; // a MIDI note, 0 for a pause
		double seconds = 0.5;
		double vibrato = 0.0; // semitones either way, 5.5 times a second
		double from = 0.0;    // the MIDI note it slides from, 0 for none
	};

	// Tones with ten harmonics, one after the other without a gap in the phase, as a voice sings a line.
	inline std::vector<float> sing(const std::vector<Tone>& tones, double rate = 48000.0)
	{
		constexpr double pi = 3.14159265358979323846;
		std::vector<float> audio;
		double phase = 0.0;
		for (const Tone& tone : tones)
		{
			const auto frames = static_cast<int>(std::lround(tone.seconds * rate));
			for (int i = 0; i < frames; ++i)
			{
				const double slide = tone.from > 0.0 ? (1.0 + std::cos(pi * i / frames)) / 2.0 : 0.0; // 1 to 0
				const double pitch = tone.pitch + (slide * (tone.from - tone.pitch)) +
					(tone.vibrato * std::sin(2.0 * pi * 5.5 * i / rate));
				phase += 440.0 * std::exp2((pitch - 69.0) / 12.0) / rate;
				double sample = 0.0;
				for (int k = 1; tone.pitch > 0.0 && k <= 10; ++k)
					sample += std::sin(2.0 * pi * k * phase) / k;
				audio.push_back(static_cast<float>(0.2 * sample));
			}
		}
		return audio;
	}
}
