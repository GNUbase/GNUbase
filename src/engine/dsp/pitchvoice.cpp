// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/dsp/pitchvoice.h"

#include "engine/dsp/timestretch.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace gnubase::engine::dsp
{
	namespace
	{
		constexpr double g_pi = 3.14159265358979323846;
		constexpr double g_fadeSeconds = 0.006;
		constexpr double g_contextSeconds = 0.05; // the audio around a note that the stretcher gets too

		// The signal between two samples: a 16-point windowed sinc.
		float between(const std::vector<float>& samples, double position)
		{
			constexpr int reach = 8;
			const auto index = static_cast<std::ptrdiff_t>(std::floor(position));
			const double fraction = position - static_cast<double>(index);
			const auto count = static_cast<std::ptrdiff_t>(samples.size());
			if (fraction < 1e-9)
				return index >= 0 && index < count ? samples[static_cast<size_t>(index)] : 0.0F;
			const double sine = std::sin(g_pi * fraction);
			double sum = 0.0;
			for (int k = 1 - reach; k <= reach; ++k)
			{
				const std::ptrdiff_t at = index + k;
				if (at < 0 || at >= count)
					continue;
				const double distance = fraction - k;
				const double window = 0.5 + (0.5 * std::cos(g_pi * distance / reach));
				sum += samples[static_cast<size_t>(at)] * window * (k % 2 == 0 ? sine : -sine) / (g_pi * distance);
			}
			return static_cast<float>(sum);
		}
	}

	Channels reduceVibrato(const Channels& audio, const analysis::PitchCurve& curve,
		const std::vector<analysis::PitchSegment>& notes, double amount, const std::function<void()>& checkCancelled)
	{
		Channels result = audio;
		if (amount <= 0.0)
			return result;
		std::vector<double> positions;
		for (const analysis::PitchSegment& note : notes)
		{
			// Where each sample of the flattened note comes from: on through the note, slower where it is sharp.
			positions.clear();
			double position = 0.0;
			for (int64_t i = note.steadyStart; i < note.steadyEnd; ++i)
			{
				positions.push_back(position);
				const double pitch = curve.at(static_cast<double>(note.steadyStart) + position);
				position += pitch == 0.0 ? 1.0 : std::exp2(-amount * (pitch - note.pitch) / 12.0);
			}
			// The steady part ends where it did.
			const double scale = static_cast<double>(note.steadyEnd - note.steadyStart) / position;
			for (size_t c = 0; c < audio.size(); ++c)
				for (size_t i = 0; i < positions.size(); ++i)
				{
					if (checkCancelled && i % 4096 == 0)
						checkCancelled();
					result[c][static_cast<size_t>(note.steadyStart) + i] =
						between(audio[c], static_cast<double>(note.steadyStart) + (positions[i] * scale));
				}
		}
		return result;
	}

	Channels shiftNotes(const Channels& audio, double sampleRate, const std::vector<ShiftedNote>& notes,
		const std::function<void()>& checkCancelled, const std::function<void(double)>& progress)
	{
		Channels result = audio;
		if (audio.empty())
			return result;
		const auto length = static_cast<int64_t>(audio.front().size());
		// Notes next to each other that move alike are shifted as one, without a seam between them.
		std::vector<ShiftedNote> runs;
		for (const ShiftedNote& note : notes)
		{
			if (!runs.empty() && runs.back().end == note.start && runs.back().semitones == note.semitones)
				runs.back().end = note.end;
			else
				runs.push_back(note);
		}
		const auto half = std::max<int64_t>(1, std::llround(sampleRate * g_fadeSeconds / 2.0));
		const int64_t context = std::max(half, static_cast<int64_t>(std::llround(sampleRate * g_contextSeconds)));
		for (const ShiftedNote& run : runs)
		{
			if (run.semitones != 0.0)
			{
				const int64_t from = std::max<int64_t>(0, run.start - context);
				const int64_t to = std::min(length, run.end + context);
				Channels part;
				part.reserve(audio.size());
				for (const std::vector<float>& channel : audio)
					part.emplace_back(channel.begin() + from, channel.begin() + to);
				StretchSettings settings;
				settings.channels = static_cast<int>(audio.size());
				settings.sampleRate = sampleRate;
				settings.semitones = run.semitones;
				settings.preserveFormants = true;
				const Channels shifted = stretch(part, settings, checkCancelled);
				const auto ramp = [half](int64_t distance)
				{ return std::clamp((static_cast<double>(distance) + 0.5) / static_cast<double>(2 * half), 0.0, 1.0); };
				for (int64_t i = std::max(from, run.start - half); i < std::min(to, run.end + half); ++i)
				{
					const double in = run.start == 0 ? 1.0 : ramp(i - (run.start - half));
					const double out = run.end == length ? 1.0 : ramp(run.end + half - 1 - i);
					const auto weight = static_cast<float>(in * out);
					for (size_t c = 0; c < audio.size(); ++c)
						result[c][static_cast<size_t>(i)] +=
							weight * (shifted[c].at(static_cast<size_t>(i - from)) - audio[c][static_cast<size_t>(i)]);
				}
			}
			if (progress)
				progress(static_cast<double>(run.end) / static_cast<double>(length));
		}
		return result;
	}
}
