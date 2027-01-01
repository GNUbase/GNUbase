// SPDX-License-Identifier: GPL-3.0-or-later
// Time-stretching and pitch-shifting (#142, #1858): the wrapper around Rubber Band Library and the spectral
// presets in its offline and real-time modes, measured on test signals, and the media.stretch command.
#include "engine/audiofile/audiofile.h"
#include "engine/dsp/timestretch.h"
#include "engine/engine.h"
#include "platform/rt/realtime.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using Catch::Generators::from_range;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;
using namespace gnubase::engine;
using namespace gnubase::engine::dsp;
namespace test = gnubase::test;

namespace
{
	constexpr double g_pi = 3.14159265358979323846;
	constexpr double g_rate = 48000.0;

	using Channels = std::vector<std::vector<float>>;

	std::vector<float> sine(double frequency, size_t frames, double amplitude = 0.5)
	{
		std::vector<float> samples(frames);
		for (size_t i = 0; i < frames; ++i)
			samples[i] =
				static_cast<float>(amplitude * std::sin(2.0 * g_pi * frequency * static_cast<double>(i) / g_rate));
		return samples;
	}

	// Eight harmonics of 220 Hz at falling levels: a steady tone with a waveform the phases of its partials shape.
	std::vector<float> harmonicTone(size_t frames)
	{
		std::vector<float> samples(frames);
		for (size_t i = 0; i < frames; ++i)
		{
			double value = 0.0;
			for (int harmonic = 1; harmonic <= 8; ++harmonic)
				value += std::sin(2.0 * g_pi * 220.0 * harmonic * static_cast<double>(i) / g_rate) / harmonic;
			samples[i] = static_cast<float>(0.25 * value);
		}
		return samples;
	}

	double rms(const std::vector<float>& samples, size_t begin, size_t end)
	{
		double sum = 0.0;
		for (size_t i = begin; i < end; ++i)
			sum += static_cast<double>(samples[i]) * samples[i];
		return std::sqrt(sum / static_cast<double>(end - begin));
	}

	double decibels(double ratio)
	{
		return 20.0 * std::log10(ratio);
	}

	// The frequency of a sine from its rising zero crossings between begin and end, interpolated between samples.
	double frequency(const std::vector<float>& samples, size_t begin, size_t end)
	{
		double first = -1.0;
		double last = -1.0;
		int crossings = 0;
		for (size_t i = begin + 1; i < end; ++i)
			if (samples[i - 1] < 0.0f && samples[i] >= 0.0f)
			{
				const double at = static_cast<double>(i - 1) + (-samples[i - 1] / (samples[i] - samples[i - 1]));
				if (crossings == 0)
					first = at;
				last = at;
				++crossings;
			}
		REQUIRE(crossings > 2);
		return (crossings - 1) / (last - first) * g_rate;
	}

	double cents(double measured, double expected)
	{
		return 1200.0 * std::log2(measured / expected);
	}

	// The presets that keep what sounds when: all but smear.
	std::vector<std::string> tonalPresets()
	{
		std::vector<std::string> names = stretchPresetNames();
		names.erase(std::remove(names.begin(), names.end(), "smear"), names.end());
		return names;
	}

	StretchSettings settingsFor(StretchMode mode, int channels = 1)
	{
		StretchSettings settings;
		settings.channels = channels;
		settings.sampleRate = g_rate;
		settings.mode = mode;
		return settings;
	}

	// Plays input through a real-time stretcher the way an audio track pulls it: blockFrames output frames per block,
	// input fed as the stretcher asks for it, with the start pad before and silence after it. Every buffer is
	// allocated up front; the block loop runs in a real-time context, so the RT checker sees every allocation there.
	// beforeBlock may change the stretcher's settings between blocks. Returns outputFrames frames per channel after
	// the latency.
	Channels playRealtime(TimeStretcher& stretcher, const Channels& input, size_t outputFrames, size_t blockFrames,
		const std::function<void(TimeStretcher&, size_t)>& beforeBlock = {})
	{
		const size_t channels = input.size();
		const size_t inputFrames = input.front().size();
		const size_t maxBlock = stretcher.settings().maxBlockFrames;
		const size_t latency = stretcher.latency();
		Channels output(channels, std::vector<float>(latency + outputFrames));
		Channels scratch(channels, std::vector<float>(maxBlock));
		std::vector<const float*> in(channels);
		std::vector<float*> out(channels);
		// Input position, counting the start pad: frame inputPosition - pad of the input is next.
		size_t inputPosition = 0;
		const size_t pad = stretcher.startPad();
		size_t produced = 0;
		{
			const gnubase::rt::ScopedRealtimeContext realtime;
			for (size_t block = 0; produced < output.front().size(); ++block)
			{
				if (beforeBlock)
					beforeBlock(stretcher, block);
				const size_t wanted = std::min(blockFrames, output.front().size() - produced);
				while (stretcher.available() < wanted)
				{
					const size_t frames = std::clamp<size_t>(stretcher.inputRequired(), 1, maxBlock);
					for (size_t channel = 0; channel < channels; ++channel)
					{
						for (size_t i = 0; i < frames; ++i)
						{
							const size_t position = inputPosition + i;
							scratch[channel][i] =
								position >= pad && position - pad < inputFrames ? input[channel][position - pad] : 0.0f;
						}
						in[channel] = scratch[channel].data();
					}
					stretcher.process(in.data(), frames, false);
					inputPosition += frames;
				}
				for (size_t channel = 0; channel < channels; ++channel)
					out[channel] = output[channel].data() + produced;
				produced += stretcher.retrieve(out.data(), wanted);
			}
		}
		for (std::vector<float>& channel : output)
			channel.erase(channel.begin(), channel.begin() + static_cast<std::ptrdiff_t>(latency));
		return output;
	}

	std::atomic<int> g_violations{0};

	void countViolation(const char* /*what*/) noexcept
	{
		++g_violations;
	}
}

TEST_CASE("pitch scales come from semitones and cents", "[unit]")
{
	CHECK(pitchScale(0.0, 0.0) == 1.0);
	CHECK_THAT(pitchScale(12.0, 0.0), WithinAbs(2.0, 1e-12));
	CHECK_THAT(pitchScale(-12.0, 0.0), WithinAbs(0.5, 1e-12));
	CHECK_THAT(pitchScale(7.0, 0.0), WithinAbs(std::pow(2.0, 7.0 / 12.0), 1e-12));
	CHECK_THAT(pitchScale(0.0, 100.0), WithinAbs(pitchScale(1.0, 0.0), 1e-12));
	CHECK_THAT(pitchScale(2.0, -50.0), WithinAbs(pitchScale(1.5, 0.0), 1e-12));
	CHECK(stretchedLength(48000, 1.5) == 72000);
	CHECK(stretchedLength(3, 0.5) == 2); // rounded
}

TEST_CASE("modes and presets have names", "[unit]")
{
	for (const std::string& name : stretchPresetNames())
	{
		const auto preset = stretchPresetFromString(name);
		REQUIRE(preset.has_value());
		CHECK(toString(preset.value_or(StretchPreset::Quality)) == name);
	}
	for (const std::string& name : stretchModeNames())
	{
		const auto mode = stretchModeFromString(name);
		REQUIRE(mode.has_value());
		CHECK(toString(mode.value_or(StretchMode::Offline)) == name);
	}
	CHECK(stretchPresetNames().size() == 10);
	CHECK(stretchPresetNames().front() == "quality");
	CHECK(stretchModeNames() == std::vector<std::string>{"realtime", "offline"});
	CHECK_FALSE(stretchPresetFromString("unknown").has_value());
	CHECK_FALSE(stretchModeFromString("").has_value());
}

TEST_CASE("invalid settings are refused", "[unit]")
{
	StretchSettings settings = settingsFor(StretchMode::Offline);
	SECTION("ratio")
	{
		settings.ratio = 0.0;
	}
	SECTION("ratio too large")
	{
		settings.ratio = g_maxStretchRatio * 2.0;
	}
	SECTION("pitch")
	{
		settings.semitones = 60.0;
	}
	SECTION("channels")
	{
		settings.channels = 0;
	}
	SECTION("sample rate")
	{
		settings.sampleRate = 0.0;
	}
	SECTION("block size")
	{
		settings.maxBlockFrames = 0;
	}
	SECTION("real-time ratio")
	{
		settings.mode = StretchMode::RealTime;
		settings.ratio = g_maxRealtimeRatio * 1.5;
	}
	SECTION("real-time pitch")
	{
		settings.mode = StretchMode::RealTime;
		settings.semitones = -30.0;
	}
	CHECK_THROWS_AS(TimeStretcher(settings), std::invalid_argument);
}

TEST_CASE("stretched audio has the stretched duration", "[unit]")
{
	const StretchMode mode = GENERATE(StretchMode::Offline, StretchMode::RealTime);
	const double ratio = GENERATE(0.5, 0.8, 1.5, 2.0);
	CAPTURE(toString(mode), ratio);
	const size_t frames = 48000;
	const std::vector<float> input = sine(440.0, frames);
	StretchSettings settings = settingsFor(mode);
	settings.ratio = ratio;
	const Channels output = stretch({input}, settings);
	REQUIRE(output.size() == 1);
	const auto expected = static_cast<size_t>(stretchedLength(static_cast<int64_t>(frames), ratio));
	REQUIRE(output.front().size() == expected);
	// The sine fills the output from start to end: aligned at the start, not cut short or padded with silence.
	const double inputLevel = rms(input, 0, frames);
	const size_t edge = 4800; // 100 ms
	CHECK(decibels(rms(output.front(), 0, edge) / inputLevel) > -3.0);
	CHECK(decibels(rms(output.front(), expected - edge, expected) / inputLevel) > -3.0);
	CHECK(std::abs(decibels(rms(output.front(), edge, expected - edge) / inputLevel)) < 1.0);
	// Same pitch.
	CHECK(std::abs(cents(frequency(output.front(), edge, expected - edge), 440.0)) < 2.0);
}

// Where events land in time: an input of short tone bursts ("clicks"), stretched, must have each burst where the ratio
// puts it. Measured as the centre of the burst's energy, which the smearing of a phase vocoder spreads but doesn't
// move.
TEST_CASE("clicks land where the ratio puts them", "[unit][slow]")
{
	const StretchMode mode = GENERATE(StretchMode::Offline, StretchMode::RealTime);
	const std::string name = GENERATE(from_range(tonalPresets()));
	struct Change
	{
		double ratio;
		double semitones;
	};
	const Change change = GENERATE(Change{1.0, 0.0}, Change{1.0, -7.0}, Change{1.0, 5.0}, Change{1.0, 12.0},
		Change{0.8, 0.0}, Change{1.5, 0.0}, Change{1.25, -7.0}, Change{2.0, 12.0});
	CAPTURE(toString(mode), name, change.ratio, change.semitones);
	const StretchPreset preset = stretchPresetFromString(name).value_or(StretchPreset::Quality);
	// 5 ms of 1.5 kHz under a Hann window, centred half a frame before each of these frames.
	const std::vector<size_t> clicks{6000, 18000, 30001, 41999};
	constexpr size_t burst = 240;
	std::vector<float> input(48000);
	for (const size_t click : clicks)
		for (size_t i = 0; i < burst; ++i)
		{
			const double t = (static_cast<double>(i) + 0.5) / burst;
			const double envelope = 0.5 - (0.5 * std::cos(2.0 * g_pi * t));
			const double phase = 2.0 * g_pi * 1500.0 * (static_cast<double>(i) - ((burst - 1) / 2.0)) / g_rate;
			input[click - (burst / 2) + i] = static_cast<float>(envelope * std::sin(phase));
		}
	StretchSettings settings = settingsFor(mode);
	settings.preset = preset;
	settings.ratio = change.ratio;
	settings.semitones = change.semitones;
	const Channels output = stretch({input}, settings);
	REQUIRE(output.front().size() == static_cast<size_t>(stretchedLength(48000, change.ratio)));
	// Unchanged, the output is the input, sample-aligned in both modes: the real-time start pad and latency are
	// compensated exactly. A stretch or shift moves transients by up to 10 ms, as phase vocoders do: windows and phase
	// resets fall on a grid of hops, not on the transient. The pads preset smooths its transients most. In real time,
	// the faster engine's presets lag by a constant 16 ms (pads 23 ms) when ratio times pitch scale reaches 4: its
	// reported latency is short there (docs/time-stretch.md).
	const bool unchanged = change.ratio == 1.0 && change.semitones == 0.0;
	const bool faster =
		preset != StretchPreset::Quality && preset != StretchPreset::Efficient && preset != StretchPreset::Spectral;
	const bool lagging =
		faster && mode == StretchMode::RealTime && change.ratio * pitchScale(change.semitones, 0.0) >= 4.0;
	double tolerance = 480.0;
	if (unchanged)
		tolerance = 2.0;
	else if (lagging)
		tolerance = 1200.0;
	else if (preset == StretchPreset::Pads)
		tolerance = 960.0;
	for (const size_t click : clicks)
	{
		const double expected = (static_cast<double>(click) - 0.5) * change.ratio;
		const auto centre = static_cast<size_t>(std::lround(expected));
		constexpr size_t reach = 2400; // 50 ms either side
		double energy = 0.0;
		double moment = 0.0;
		for (size_t i = centre - reach; i < centre + reach; ++i)
		{
			const double square = static_cast<double>(output.front()[i]) * output.front()[i];
			energy += square;
			moment += square * static_cast<double>(i);
		}
		REQUIRE(energy > 0.0);
		const double offset = (moment / energy) - expected;
		CAPTURE(click, offset);
		CHECK(std::abs(offset) <= tolerance);
	}
}

TEST_CASE("the limits of the ratio and the pitch shift work", "[unit]")
{
	const StretchMode mode = GENERATE(StretchMode::Offline, StretchMode::RealTime);
	const bool realtime = mode == StretchMode::RealTime;
	const double minRatio = realtime ? g_minRealtimeRatio : g_minStretchRatio;
	const double maxRatio = realtime ? g_maxRealtimeRatio : g_maxStretchRatio;
	const double maxSemitones = realtime ? g_maxRealtimePitchSemitones : g_maxPitchSemitones;
	struct Limit
	{
		double ratio;
		double semitones;
	};
	const Limit limit = GENERATE_COPY(Limit{minRatio, 0.0}, Limit{maxRatio, 0.0}, Limit{1.0, maxSemitones},
		Limit{1.0, -maxSemitones}, Limit{minRatio, -maxSemitones}, Limit{maxRatio, maxSemitones});
	CAPTURE(toString(mode), limit.ratio, limit.semitones);
	// A tone whose shifted pitch stays well inside the audible range at either end.
	const double pitch = 1000.0 * pitchScale(-limit.semitones / 2.0, 0.0);
	// At least half a second of output.
	const auto frames = static_cast<size_t>(std::lround(24000.0 / std::min(limit.ratio, 1.0)));
	const std::vector<float> input = sine(pitch, frames);
	StretchSettings settings = settingsFor(mode);
	settings.ratio = limit.ratio;
	settings.semitones = limit.semitones;
	const Channels output = stretch({input}, settings);
	const auto expected = static_cast<size_t>(stretchedLength(static_cast<int64_t>(frames), limit.ratio));
	REQUIRE(output.front().size() == expected);
	// The stretcher delivers the whole length itself: the last 10 % hold the tone, not silence padded on.
	const double inputLevel = rms(input, 0, frames);
	const size_t tail = expected / 10;
	CAPTURE(decibels(rms(output.front(), expected - tail, expected) / inputLevel));
	CHECK(decibels(rms(output.front(), expected - tail, expected) / inputLevel) > -6.0);
	CHECK(std::abs(decibels(rms(output.front(), tail, expected - tail) / inputLevel)) < 3.0);
	const double shifted = pitch * pitchScale(limit.semitones, 0.0);
	CHECK(std::abs(cents(frequency(output.front(), tail, expected - tail), shifted)) < 5.0);
}

TEST_CASE("a pitch shift moves a sine by the interval", "[unit]")
{
	const StretchMode mode = GENERATE(StretchMode::Offline, StretchMode::RealTime);
	struct Shift
	{
		double semitones;
		double cents;
	};
	const Shift shift =
		GENERATE(Shift{7.0, 0.0}, Shift{-5.0, 0.0}, Shift{12.0, 0.0}, Shift{0.0, 50.0}, Shift{-12.0, -30.0});
	CAPTURE(toString(mode), shift.semitones, shift.cents);
	const size_t frames = 96000;
	StretchSettings settings = settingsFor(mode);
	settings.semitones = shift.semitones;
	settings.cents = shift.cents;
	const Channels output = stretch({sine(440.0, frames)}, settings);
	REQUIRE(output.front().size() == frames);
	const double expected = 440.0 * pitchScale(shift.semitones, shift.cents);
	CHECK(std::abs(cents(frequency(output.front(), 9600, frames - 9600), expected)) < 1.0);
}

TEST_CASE("every preset but smear stretches and shifts", "[unit]")
{
	const StretchMode mode = GENERATE(StretchMode::Offline, StretchMode::RealTime);
	const std::string name = GENERATE(from_range(tonalPresets()));
	CAPTURE(toString(mode), name);
	const size_t frames = 48000;
	StretchSettings settings = settingsFor(mode, 2);
	settings.preset = stretchPresetFromString(name).value_or(StretchPreset::Quality);
	settings.ratio = 1.25;
	settings.semitones = 3.0;
	const std::vector<float> input = sine(330.0, frames);
	const Channels output = stretch({input, input}, settings);
	REQUIRE(output.size() == 2);
	const size_t expected = 60000;
	REQUIRE(output[0].size() == expected);
	REQUIRE(output[1].size() == expected);
	// Short windows and phase resets keep the timing of drums at the expense of pitch accuracy.
	const double tolerance = settings.preset == StretchPreset::Drums ? 30.0 : 5.0;
	CHECK(std::abs(cents(frequency(output[0], 9600, expected - 9600), 330.0 * pitchScale(3.0, 0.0))) < tolerance);
	CHECK(std::abs(decibels(rms(output[1], 9600, expected - 9600) / rms(input, 0, frames))) < 1.5);
}

TEST_CASE("formant preservation keeps the shifted pitch and changes the timbre", "[unit]")
{
	const StretchMode mode = GENERATE(StretchMode::Offline, StretchMode::RealTime);
	CAPTURE(toString(mode));
	const size_t frames = 48000;
	const std::vector<float> input = harmonicTone(frames);
	StretchSettings settings = settingsFor(mode);
	settings.semitones = 5.0;
	const Channels shifted = stretch({input}, settings);
	settings.preserveFormants = true;
	const Channels preserved = stretch({input}, settings);
	REQUIRE(preserved.front().size() == frames);
	CHECK(shifted != preserved);
	// The spectral envelope stays put, so the level stays close to the input's.
	CHECK(std::abs(decibels(rms(preserved.front(), 4800, frames - 4800) / rms(input, 0, frames))) < 3.0);
}

TEST_CASE("the unity ratio is near-transparent", "[unit]")
{
	const StretchMode mode = GENERATE(StretchMode::Offline, StretchMode::RealTime);
	CAPTURE(toString(mode));
	const size_t frames = 48000;
	const std::vector<float> tone = harmonicTone(frames);
	const std::vector<float> sine440 = sine(440.0, frames);
	for (const std::vector<float>* input : {&tone, &sine440})
	{
		const Channels output = stretch({*input}, settingsFor(mode));
		REQUIRE(output.front().size() == frames);
		std::vector<float> residual(frames);
		for (size_t i = 0; i < frames; ++i)
			residual[i] = output.front()[i] - (*input)[i];
		const size_t edge = 4800;
		const double level = decibels(rms(residual, edge, frames - edge) / rms(*input, edge, frames - edge));
		CAPTURE(level);
		// In real time the pitch path runs through a resampler even without a shift, so pitch can change while
		// playing; it leaves a delay of a fraction of a sample, which a null test sees (docs/time-stretch.md).
		CHECK(level < (mode == StretchMode::Offline ? -40.0 : -25.0));
		CHECK(std::abs(decibels(rms(output.front(), edge, frames - edge) / rms(*input, edge, frames - edge))) < 0.5);
	}
}

TEST_CASE("stretching is deterministic in both modes", "[unit]")
{
	const StretchMode mode = GENERATE(StretchMode::Offline, StretchMode::RealTime);
	CAPTURE(toString(mode));
	const std::vector<float> tone = harmonicTone(24000);
	const std::vector<float> high = sine(1234.5, 24000);
	StretchSettings settings = settingsFor(mode, 2);
	settings.ratio = 1.3;
	settings.semitones = -2.0;
	settings.cents = 17.0;
	const Channels first = stretch({tone, high}, settings);
	const Channels second = stretch({tone, high}, settings);
	CHECK(first == second);
}

TEST_CASE("a reset stretcher plays what a new one plays", "[unit][slow]")
{
	// #3145: some of the stretcher's state survived a reset, in both of Rubber Band's engines and in its resampler.
	const std::string name = GENERATE(from_range(stretchPresetNames()));
	CAPTURE(name);
	const std::vector<float> tone = harmonicTone(24000);
	std::vector<float> other = sine(95.0, 24000);
	for (size_t i = 0; i < other.size(); i += 6000)
		other[i] = 0.9f; // clicks: transients
	StretchSettings settings = settingsFor(StretchMode::RealTime, 2);
	settings.preset = stretchPresetFromString(name).value_or(StretchPreset::Quality);

	SECTION("in real time, after ratio and pitch changed while it played")
	{
		const auto play = [&](TimeStretcher& stretcher)
		{
			stretcher.setRatio(1.25);
			stretcher.setPitch(3.0, 0.0);
			return playRealtime(stretcher, {tone, other}, 14000, 512);
		};
		TimeStretcher fresh(settings);
		const Channels expected = play(fresh);
		TimeStretcher used(settings);
		playRealtime(used, {other, other}, 14000, 512,
			[](TimeStretcher& stretcher, size_t block)
			{
				stretcher.setRatio(block % 16 < 8 ? 1.0 : 0.8);
				stretcher.setPitch(block % 16 < 8 ? 0.0 : -5.0, 0.0);
			});
		used.reset();
		CHECK(play(used) == expected);
	}

	SECTION("offline")
	{
		settings.mode = StretchMode::Offline;
		settings.ratio = 1.25;
		settings.semitones = 3.0;
		const auto play =
			[](TimeStretcher& stretcher, const std::vector<float>& left, const std::vector<float>& right, size_t frames)
		{
			const size_t block = stretcher.settings().maxBlockFrames;
			Channels output(2);
			Channels scratch(2, std::vector<float>(block));
			for (const bool studying : {true, false})
				for (size_t at = 0; at < frames; at += block)
				{
					const std::vector<const float*> in{left.data() + at, right.data() + at};
					const size_t count = std::min(block, frames - at);
					const bool final = at + count == frames;
					if (studying)
					{
						stretcher.study(in.data(), count, final);
						continue;
					}
					stretcher.process(in.data(), count, final);
					while (const size_t available = stretcher.available())
					{
						const std::vector<float*> out{scratch[0].data(), scratch[1].data()};
						const size_t got = stretcher.retrieve(out.data(), std::min(available, block));
						for (size_t c = 0; c < 2; ++c)
							output[c].insert(output[c].end(), scratch[c].begin(),
								scratch[c].begin() + static_cast<std::ptrdiff_t>(got));
					}
				}
			return output;
		};
		// The short one is less than a window, which the last chunk before the reset had filled.
		const size_t frames = GENERATE(size_t{12000}, size_t{600});
		CAPTURE(frames);
		TimeStretcher fresh(settings);
		const Channels expected = play(fresh, tone, other, frames);
		TimeStretcher used(settings);
		play(used, other, other, 12000); // with other onsets, which the engines find in the mean of the channels
		used.reset();
		CHECK(play(used, tone, other, frames) == expected);
	}
}

TEST_CASE("the real-time process path neither allocates nor blocks", "[unit][slow]")
{
	const std::string name = GENERATE(from_range(stretchPresetNames()));
	CAPTURE(name);
	StretchSettings settings = settingsFor(StretchMode::RealTime, 2);
	settings.preset = stretchPresetFromString(name).value_or(StretchPreset::Quality);
	settings.maxBlockFrames = 2048;
	TimeStretcher stretcher(settings);
	// Long enough for the whole sweep at the shortest ratio, so the stretcher never runs on silence.
	static const std::vector<float> tone = harmonicTone(size_t{1} << 20);
	const auto previous = gnubase::rt::setViolationHandler(&countViolation);
	g_violations = 0;
	// Ratio and pitch sweep the whole real-time range while it plays, as automation and tempo changes will: first the
	// ratio up and down every 24 blocks while the pitch rises slowly from the lowest to the highest, then the other way
	// round. That crosses every change of the window and FFT sizes, in both directions and at many pitches; the
	// formant option toggles too.
	constexpr size_t sweepBlocks = 480;
	const auto triangle = [](size_t block, size_t period)
	{
		const double phase = static_cast<double>(block % period) / static_cast<double>(period);
		return phase < 0.5 ? 2.0 * phase : 2.0 - (2.0 * phase);
	};
	const StretchLimits limits = stretchLimits(settings.preset, StretchMode::RealTime);
	const auto ratioAt = [&limits](double position)
	{ return limits.minRatio * std::pow(limits.maxRatio / limits.minRatio, position); };
	const auto semitonesAt = [&limits](double position) { return limits.maxSemitones * ((2.0 * position) - 1.0); };
	const Channels output = playRealtime(stretcher, {tone, tone}, 2 * sweepBlocks * 256, 256,
		[&](TimeStretcher& s, size_t block)
		{
			const double slow = static_cast<double>(block % sweepBlocks) / static_cast<double>(sweepBlocks - 1);
			const double fast = triangle(block, 24);
			const bool ratioFast = block < sweepBlocks;
			s.setRatio(ratioAt(ratioFast ? fast : slow));
			s.setPitch(semitonesAt(ratioFast ? slow : fast), 0.0);
			s.setPreserveFormants(block % 2 == 0);
		});
	gnubase::rt::setViolationHandler(previous);
	CHECK(g_violations == 0);
	CHECK(output.front().size() == 2 * sweepBlocks * 256);
}

TEST_CASE("real-time playback in blocks matches the latency-compensated whole", "[unit]")
{
	StretchSettings settings = settingsFor(StretchMode::RealTime);
	settings.ratio = 1.5;
	settings.semitones = 4.0;
	const std::vector<float> input = sine(440.0, 48000);
	TimeStretcher stretcher(settings);
	const Channels played = playRealtime(stretcher, {input}, 72000, 512);
	// Same latency compensation, same samples, whatever the block size the player pulls.
	TimeStretcher again(settings);
	const Channels inBigBlocks = playRealtime(again, {input}, 72000, 4096);
	CHECK(played == inBigBlocks);
	CHECK(std::abs(cents(frequency(played.front(), 9600, 72000 - 9600), 440.0 * pitchScale(4.0, 0.0))) < 1.0);
	CHECK(stretcher.latency() > 0);
}

TEST_CASE("the spectral preset keeps tones clean up to 100 times as long", "[unit]")
{
	const double ratio = GENERATE(0.1, 8.0, 100.0);
	const double semitones = GENERATE(-24.0, 7.0);
	CAPTURE(ratio, semitones);
	StretchSettings settings = settingsFor(StretchMode::Offline);
	settings.preset = StretchPreset::Spectral;
	settings.ratio = ratio;
	settings.semitones = semitones;
	settings.spectral.window = 50.0;
	const size_t frames = ratio < 1.0 ? 192000 : 7200;
	const std::vector<float> input = sine(440.3, frames);
	const std::vector<float> output = stretch({input}, settings).front();
	REQUIRE(output.size() == static_cast<size_t>(stretchedLength(static_cast<int64_t>(frames), ratio)));
	const size_t quarter = output.size() / 4;
	CHECK(std::abs(cents(frequency(output, quarter, 3 * quarter), 440.3 * pitchScale(semitones, 0.0))) < 1.0);
	for (size_t at = quarter; at + 2400 <= 3 * quarter; at += quarter / 2)
		CHECK(std::abs(decibels(rms(output, at, at + 2400) / rms(input, 0, frames))) < 0.7);

	settings.ratio = 101.0;
	CHECK_THROWS_AS(TimeStretcher(settings), std::invalid_argument);
	settings.ratio = 1.0;
	settings.spectral.window = 1.0;
	CHECK_THROWS_AS(TimeStretcher(settings), std::invalid_argument);
}

TEST_CASE("the smear preset holds what sounded as long as its smear says, and freezes it at 100 %", "[unit]")
{
	StretchSettings settings = settingsFor(StretchMode::Offline, 2);
	settings.preset = StretchPreset::Smear;
	settings.ratio = 2.0;
	settings.formantShift = GENERATE(0.0, 4.0);
	settings.preserveFormants = GENERATE(false, true);
	CAPTURE(settings.formantShift, settings.preserveFormants);
	// Half a second of a tone, then a second and a half of silence.
	std::vector<float> input = sine(440.0, 24000);
	input.resize(96000);
	const double level = rms(input, 0, 24000);
	const auto after = [&](double smear)
	{
		settings.spectral.smear = smear;
		const Channels output = stretch({input, input}, settings);
		CHECK(output[0] == output[1]); // what is in both channels stays in the middle
		CHECK(std::abs(decibels(rms(output[0], 12000, 36000) / level)) < 3.0);
		return decibels(std::max(1e-9, rms(output[0], 144000, 180000)) / level);
	};
	CHECK(after(0.0) < -100.0);
	const double some = after(50.0); // a second and a half after the tone at 60 dB in 2 seconds
	CHECK(some < -30.0);
	CHECK(some > -90.0);
	CHECK(after(100.0) > -3.0);
}

TEST_CASE("the spectral presets shift the formants on their own", "[unit]")
{
	const StretchPreset preset = GENERATE(StretchPreset::Spectral, StretchPreset::Smear);
	const std::vector<float> input = harmonicTone(48000);
	StretchSettings settings = settingsFor(StretchMode::Offline);
	settings.preset = preset;
	// How steep the waveform is for its level: higher the more its high partials have.
	const auto brightness = [&](double formantShift)
	{
		settings.formantShift = formantShift;
		const std::vector<float> output = stretch({input}, settings).front();
		std::vector<float> steps(output.size());
		for (size_t i = 1; i < output.size(); ++i)
			steps[i] = output[i] - output[i - 1];
		return rms(steps, 9600, 38400) / rms(output, 9600, 38400);
	};
	const double plain = brightness(0.0);
	CHECK(brightness(12.0) > plain * 1.2);
	CHECK(brightness(-12.0) < plain * 0.9);
}

TEST_CASE("a partial that the formant shift makes much quieter stays a clean tone", "[unit]")
{
	StretchSettings settings = settingsFor(StretchMode::Offline);
	settings.preset = StretchPreset::Spectral;
	settings.ratio = 8.0;
	settings.formantShift = -24.0;
	// Two octaves down, the envelope at 4 kHz is the one at 1 kHz: 34 dB below that partial, and the one at 4 kHz goes.
	std::vector<float> input = sine(1000.0, 12000);
	const std::vector<float> high = sine(4000.0, 12000, 0.01);
	for (size_t i = 0; i < input.size(); ++i)
		input[i] += high[i];
	const std::vector<float> output = stretch({input}, settings).front();
	const size_t quarter = output.size() / 4;
	CHECK(std::abs(cents(frequency(output, quarter, 3 * quarter), 1000.0)) < 1.0);
	for (size_t at = quarter; at + 2400 <= 3 * quarter; at += 2400)
		CHECK(std::abs(decibels(rms(output, at, at + 2400) / rms(high, 0, high.size()))) < 1.0);
}

TEST_CASE("the spectral presets give the same whatever blocks they play in", "[unit]")
{
	StretchSettings settings = settingsFor(StretchMode::RealTime);
	settings.preset = GENERATE(StretchPreset::Spectral, StretchPreset::Smear);
	settings.ratio = GENERATE(0.3, 7.3);
	settings.semitones = 4.0;
	const std::vector<float> input = harmonicTone(48000);
	TimeStretcher stretcher(settings);
	const Channels played = playRealtime(stretcher, {input}, 14000, 512);
	TimeStretcher again(settings);
	CHECK(playRealtime(again, {input}, 14000, 4096) == played);
	StretchSettings offline = settings;
	offline.mode = StretchMode::Offline;
	std::vector<float> whole = stretch({input}, offline).front();
	whole.resize(14000);
	CHECK(whole == played.front());
}

TEST_CASE("the spectral presets sound as they did", "[unit]")
{
	// A sweep from 80 Hz to 8 kHz, and a kick and a snare: a quarter of a second each.
	constexpr size_t frames = 12000;
	std::vector<float> sweep(frames);
	double phase = 0.0;
	for (size_t i = 0; i < frames; ++i)
	{
		phase += 2.0 * g_pi * 80.0 * std::pow(100.0, static_cast<double>(i) / frames) / g_rate;
		sweep[i] = static_cast<float>(0.5 * std::sin(phase));
	}
	std::vector<float> drums(frames);
	uint32_t noise = 5;
	for (size_t i = 0; i < frames; ++i)
	{
		const double t = static_cast<double>(i % (frames / 2)) / g_rate;
		noise = (noise * 1664525U) + 1013904223U;
		drums[i] = static_cast<float>(i < frames / 2
				? 0.8 * std::sin(2.0 * g_pi * ((50.0 * t) + (3.0 * (1.0 - std::exp(-t / 0.03))))) * std::exp(-t / 0.08)
				: 0.5 * ((static_cast<double>(noise >> 8U) / 8388608.0) - 1.0) * std::exp(-t / 0.03));
	}
	struct Render
	{
		StretchPreset preset;
		double ratio;
		double semitones;
		double formantShift;
	};
	for (const auto& [name, input] : {std::pair{"spectral-sweep", &sweep}, std::pair{"spectral-drums", &drums}})
	{
		// One file with the renders one after the other.
		test::Audio audio;
		for (const Render& each : {Render{StretchPreset::Spectral, 6.0, 0.0, 0.0},
				 Render{StretchPreset::Spectral, 1.0, 7.0, 0.0}, Render{StretchPreset::Spectral, 0.5, -5.0, 4.0},
				 Render{StretchPreset::Smear, 4.0, 0.0, 0.0}, Render{StretchPreset::Smear, 1.0, 12.0, 0.0}})
		{
			StretchSettings settings = settingsFor(StretchMode::Offline);
			settings.preset = each.preset;
			settings.ratio = each.ratio;
			settings.semitones = each.semitones;
			settings.formantShift = each.formantShift;
			const std::vector<float> output = stretch({*input}, settings).front();
			audio.samples.insert(audio.samples.end(), output.begin(), output.end());
		}
		const test::AudioDiff diff = test::compareWithGolden(name, audio, 1e-4F);
		INFO(diff.report);
		CHECK(diff.equal);
	}
}

TEST_CASE("audio shorter than a window stretches offline", "[unit]")
{
	// #3188: a single analysis window read past a buffer in the presets of Rubber Band's faster engine, and its finer
	// engine gave silence for what is shorter than a hop. Without the input length, which makes the hops shorter,
	// a short input is a single window.
	const std::string name = GENERATE(from_range(tonalPresets()));
	CAPTURE(name);
	StretchSettings settings = settingsFor(StretchMode::Offline);
	settings.preset = stretchPresetFromString(name).value_or(StretchPreset::Quality);

	SECTION("without its length")
	{
		if (name == "spectral")
			return; // works the same in both modes, without a study pass
		settings.ratio = 1.25;
		for (const size_t frames : {1, 100, 300})
		{
			CAPTURE(frames);
			TimeStretcher stretcher(settings);
			const std::vector<float> input(frames, 0.5f);
			const float* in = input.data();
			stretcher.study(&in, frames, true);
			stretcher.process(&in, frames, true);
			std::vector<float> output(1000);
			const std::vector<float*> out{output.data()};
			const size_t got = stretcher.retrieve(out.data(), std::min(stretcher.available(), output.size()));
			CHECK(got >= frames);
			CHECK(std::all_of(output.begin(), output.end(), [](float sample) { return std::isfinite(sample); }));
		}
	}

	SECTION("unchanged, it keeps its level")
	{
		for (const size_t frames : {1, 2, 10, 100, 300, 600})
		{
			CAPTURE(frames);
			std::vector<float> input = harmonicTone(frames + 20);
			input.erase(input.begin(), input.begin() + 20); // doesn't start with silence
			const Channels output = stretch({input}, settings);
			REQUIRE(output.front().size() == frames);
			CHECK(std::abs(decibels(rms(output.front(), 0, frames) / rms(input, 0, frames))) < 6.0);
		}
	}
}

TEST_CASE("offline stretching is the same whatever the size of its blocks", "[unit]")
{
	// #3188: with a length that is a multiple of the block, the end of the audio wasn't studied. At 192 kHz, 4096
	// frames are less than a window of the pads preset: nothing was studied, and the audio wasn't stretched at all.
	const std::string name = GENERATE(from_range(stretchPresetNames()));
	const double sampleRate = GENERATE(48000.0, 192000.0);
	CAPTURE(name, sampleRate);
	std::vector<float> tone = harmonicTone(4096);
	for (size_t i = 3000; i < tone.size(); ++i)
		tone[i] = i % 7 < 3 ? 0.8f : -0.8f; // an attack near the end
	StretchSettings settings = settingsFor(StretchMode::Offline);
	settings.sampleRate = sampleRate;
	settings.preset = stretchPresetFromString(name).value_or(StretchPreset::Quality);
	settings.ratio = 1.5;
	settings.maxBlockFrames = 4096;
	const Channels whole = stretch({tone}, settings);
	settings.maxBlockFrames = 1000;                       // not a divisor of the length
	const bool same = whole == stretch({tone}, settings); // not in CHECK, which would print every sample
	CHECK(same);
}

TEST_CASE("media.stretch writes a stretched and shifted copy", "[integration]")
{
	const test::TempDir dir;
	const std::string input = (dir.path() / "take.wav").u8string();
	const std::string output = (dir.path() / "take stretched.wav").u8string();
	{
		WriteOptions options;
		options.sampleRate = g_rate;
		options.channels = 1;
		const auto writer = AudioFileWriter::create(input, options);
		const std::vector<float> samples = sine(440.0, 48000);
		writer->write(samples.data(), samples.size());
		writer->close();
	}
	Engine engine;
	Client client(engine);
	const Result added = client.call("media.add", {{"path", input}});
	REQUIRE(added.ok());
	const Json source = added.value.at("media").at("id");
	const Result stretched = client.call("media.stretch",
		{{"media", source}, {"path", output}, {"ratio", 1.5}, {"semitones", 12}, {"preset", "efficient"}});
	INFO(stretched.error);
	REQUIRE(stretched.ok());
	const Json& media = stretched.value.at("media");
	CHECK(media.at("length") == 72000);
	CHECK(media.at("channels") == 1);
	CHECK(media.at("path") == output);
	CHECK(media.at("id") != source);

	const auto reader = AudioFileReader::open(output);
	CHECK(reader->info().sampleFormat == SampleFormat::Float32);
	REQUIRE(reader->info().frames == 72000);
	std::vector<float> samples(72000);
	REQUIRE(reader->read(samples.data(), samples.size()) == samples.size());
	CHECK(std::abs(cents(frequency(samples, 9600, 72000 - 9600), 880.0)) < 2.0);

	// The new media file is one undo step.
	CHECK(client.call("project.get").value.at("media").size() == 2);
	REQUIRE(client.call("history.undo").ok());
	CHECK(client.call("project.get").value.at("media").size() == 1);

	CHECK_FALSE(client.call("media.stretch", {{"media", 999}, {"path", output}}).ok());
	CHECK_FALSE(client.call("media.stretch", {{"media", source}, {"path", output}, {"ratio", 0}}).ok());
	CHECK_FALSE(client.call("media.stretch", {{"media", source}, {"path", output}, {"semitones", 100}}).ok());
	CHECK_FALSE(client.call("media.stretch", {{"media", source}, {"path", output}, {"preset", "fast"}}).ok());
	CHECK_FALSE(client.call("media.stretch", {{"media", source}, {"path", ""}}).ok());
	const std::string other = (dir.path() / "take faster.wav").u8string();
	CHECK_FALSE(
		client.call("media.stretch", {{"media", source}, {"path", other}, {"ratio", 8}, {"mode", "realtime"}}).ok());
	const Result realtime = client.call("media.stretch",
		{{"media", source}, {"path", other}, {"ratio", 0.5}, {"mode", "realtime"}, {"formants", true}});
	INFO(realtime.error);
	REQUIRE(realtime.ok());
	CHECK(realtime.value.at("media").at("length") == 24000);

	// The spectral presets go up to 100 times, with parameters of their own.
	Json spectral{{"media", source}, {"path", (dir.path() / "take spectral.wav").u8string()}, {"preset", "spectral"},
		{"window", 50}, {"formantShift", 2}};
	const auto refused = [&](const char* name, double value)
	{
		Json parameters = spectral;
		parameters[name] = value;
		return client.call("media.stretch", parameters).error;
	};
	CHECK_THAT(refused("ratio", 101.0), ContainsSubstring("between 0.1 and 100"));
	CHECK_THAT(refused("window", 5.0), ContainsSubstring("window"));
	CHECK_THAT(refused("smear", 101.0), ContainsSubstring("smear"));
	CHECK_THAT(refused("formantShift", 25.0), ContainsSubstring("formantShift"));
	spectral["ratio"] = 12;
	const Result longer = client.call("media.stretch", spectral);
	INFO(longer.error);
	REQUIRE(longer.ok());
	CHECK(longer.value.at("media").at("length") == 576000);
}

TEST_CASE("media.stretch stretches extremely short files", "[integration]")
{
	// #3188
	const std::string preset = GENERATE(from_range(stretchPresetNames()));
	CAPTURE(preset);
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	int outputs = 0;
	struct Case
	{
		double ratio;
		double semitones;
	};
	const std::vector<Case> cases{{0.5, 0.0}, {10.0, 0.0}, {1.5, -12.0}};
	for (const size_t frames : {1, 2, 10, 100, 300, 600, 4096}) // 4096: a whole block
	{
		const size_t channels = frames % 100 == 0 ? 2 : 1;
		const std::string input = (dir.path() / (std::to_string(frames) + ".wav")).u8string();
		{
			WriteOptions options;
			options.sampleRate = g_rate;
			options.channels = static_cast<int>(channels);
			const auto writer = AudioFileWriter::create(input, options);
			std::vector<float> samples;
			for (size_t i = 0; i < frames; ++i)
				samples.insert(samples.end(), channels,
					static_cast<float>(0.5 * std::cos(2.0 * g_pi * 1000.0 * static_cast<double>(i) / g_rate)));
			writer->write(samples.data(), frames);
			writer->close();
		}
		const Result added = client.call("media.add", {{"path", input}});
		REQUIRE(added.ok());
		for (const Case& item : cases)
		{
			CAPTURE(frames, item.ratio, item.semitones);
			const std::string output = (dir.path() / ("out" + std::to_string(outputs++) + ".wav")).u8string();
			const Result stretched = client.call("media.stretch",
				{{"media", added.value.at("media").at("id")}, {"path", output}, {"ratio", item.ratio},
					{"semitones", item.semitones}, {"preset", preset}});
			INFO(stretched.error);
			REQUIRE(stretched.ok());
			const auto length = static_cast<size_t>(stretchedLength(static_cast<int64_t>(frames), item.ratio));
			CHECK(stretched.value.at("media").at("length") == length);
			std::vector<float> samples(length * channels);
			const auto reader = AudioFileReader::open(output);
			REQUIRE(reader->info().frames == static_cast<int64_t>(length));
			REQUIRE(reader->read(samples.data(), length) == length);
			CHECK(std::all_of(samples.begin(), samples.end(), [](float sample) { return std::isfinite(sample); }));
			float peak = 0.0f;
			for (const float sample : samples)
				peak = std::max(peak, std::abs(sample));
			CHECK(peak < 2.0f);
			if (preset != "smear" && frames >= 300) // less may come out much quieter
				CHECK(peak > 0.1f);
		}
	}
}

TEST_CASE("media.stretch never writes over a file of the project", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path& folder = dir.path();
	const std::string input = (folder / "take.wav").u8string();
	const std::vector<float> samples = sine(440.0, 4800);
	{
		WriteOptions options;
		options.sampleRate = g_rate;
		options.channels = 1;
		const auto writer = AudioFileWriter::create(input, options);
		writer->write(samples.data(), samples.size());
		writer->close();
	}
	Engine engine;
	Client client(engine);
	const Result added = client.call("media.add", {{"path", input}});
	REQUIRE(added.ok());
	const Json source = added.value.at("media").at("id");
	const std::string stretched = (folder / "take stretched.wav").u8string();
	REQUIRE(client.call("media.stretch", {{"media", source}, {"path", stretched}, {"ratio", 2}}).ok());

	// The source itself, by its own path or another one, and any other media file of the project: undo couldn't bring
	// them back.
	std::filesystem::create_directory(folder / "sub");
	for (const std::string& path :
		{input, (folder / "sub" / ".." / "take.wav").u8string(), (folder / "." / "take.wav").u8string(), stretched})
	{
		CAPTURE(path);
		const Result result = client.call("media.stretch", {{"media", source}, {"path", path}, {"ratio", 1.5}});
		CHECK(!result.ok());
	}
	const auto reader = AudioFileReader::open(input);
	REQUIRE(reader->info().frames == 4800);
	std::vector<float> read(samples.size());
	REQUIRE(reader->read(read.data(), read.size()) == read.size());
	float difference = 0.0f; // written as integer samples, so rounded
	for (size_t i = 0; i < samples.size(); ++i)
		difference = std::max(difference, std::abs(read[i] - samples[i]));
	CHECK(difference < 1e-4f);
	CHECK(AudioFileReader::open(stretched)->info().frames == 9600);

	// Another file is replaced, and only once the new one is complete: no partial file stays behind.
	const std::string other = (folder / "other.wav").u8string();
	std::filesystem::copy_file(std::filesystem::u8path(input), std::filesystem::u8path(other));
	const Result replaced = client.call("media.stretch", {{"media", source}, {"path", other}, {"ratio", 0.5}});
	INFO(replaced.error);
	REQUIRE(replaced.ok());
	CHECK(AudioFileReader::open(other)->info().frames == 2400);
	// The peak cache keeps its peak files next to the audio files, and writes them in the background.
	int files = 0;
	for (const auto& entry : std::filesystem::directory_iterator(folder))
		files +=
			entry.is_regular_file() && entry.path().filename().u8string().find(".gbpeaks") == std::string::npos ? 1 : 0;
	CHECK(files == 3); // take, take stretched, other
}

TEST_CASE("offline stretching checks cancellation between blocks", "[unit]")
{
	const int cancelAt = GENERATE(1, 4, 20);
	const std::vector<std::vector<float>> input(1, std::vector<float>(48000, 0.5F));
	StretchSettings settings;
	settings.ratio = 1.5;
	int blocks = 0;
	CHECK_THROWS_WITH(stretch(input, settings,
						  [&]
						  {
							  if (++blocks == cancelAt)
								  throw std::runtime_error("cancel stretch");
						  }),
		"cancel stretch");
	CHECK(blocks == cancelAt);
}
