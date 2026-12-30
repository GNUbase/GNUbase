// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/sampleloader.h"
#include "engine/audio/warploader.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/graph/graph.h"
#include "engine/processors/builtin.h"
#include "engine/processors/sampler.h"
#include "engine/time/tempomap.h"
#include "platform/log.h"
#include "testutils/heldjob.h"
#include "testutils/stopandjoin.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using namespace gnubase::engine::graph;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;
using processors::Sample;
using processors::Sampler;

namespace
{
	constexpr double g_sampleRate = 48000.0;
	constexpr double g_pi = 3.14159265358979323846;

	// A mono sample whose frame i is (i + 1) / 1024: every frame different, so where a voice reads shows.
	std::unique_ptr<const Sample> ramp(int64_t frames, double sampleRate = g_sampleRate)
	{
		auto sample = std::make_unique<Sample>();
		sample->sampleRate = sampleRate;
		for (int64_t i = 0; i < frames; ++i)
			sample->left.push_back(static_cast<float>(i + 1) / 1024.0f);
		return sample;
	}

	float rampAt(double frame)
	{
		return static_cast<float>(frame + 1.0) / 1024.0f;
	}

	ProcessEvent parameter(uint32_t offset, uint32_t id, double value)
	{
		ProcessEvent event;
		event.offset = offset;
		event.type = ProcessEvent::Type::Parameter;
		event.parameter = id;
		event.parameterValue = value;
		return event;
	}

	ProcessEvent note(uint32_t offset, bool on, uint8_t pitch, uint16_t velocity = 0xffff)
	{
		ProcessEvent event;
		event.offset = offset;
		event.type = on ? ProcessEvent::Type::NoteOn : ProcessEvent::Type::NoteOff;
		event.key = pitch;
		event.velocity = velocity;
		return event;
	}

	// Runs a sampler on its own: stereo blocks with the given events.
	class Bench
	{
	public:
		explicit Bench(Sampler& sampler, uint32_t frames = 64) : m_sampler(sampler), m_frames(frames)
		{
			sampler.prepareFor(g_sampleRate, frames);
			m_samples.resize(2 * static_cast<size_t>(frames));
			m_pointers = {m_samples.data(), m_samples.data() + frames};
			// No release, so note-offs end voices at once unless a test sets one.
			add(parameter(0, Sampler::Release, 0.0));
		}

		void add(const ProcessEvent& event) { REQUIRE(m_events.add(event)); }

		// Processes blocks and returns the left and right channels.
		std::pair<std::vector<float>, std::vector<float>> run(int blocks)
		{
			std::vector<float> left;
			std::vector<float> right;
			for (int b = 0; b < blocks; ++b)
			{
				m_out.clear();
				m_sampler.process({m_pointers.data(), 2, m_frames, m_events, m_out, TransportBlock{}});
				m_events.clear();
				left.insert(left.end(), m_samples.begin(), m_samples.begin() + m_frames);
				right.insert(right.end(), m_samples.begin() + m_frames, m_samples.end());
			}
			return {left, right};
		}

		std::vector<float> left(int blocks) { return run(blocks).first; }

	private:
		Sampler& m_sampler;
		uint32_t m_frames;
		std::vector<float> m_samples;
		std::vector<float*> m_pointers;
		EventBuffer m_events{g_maxEventsPerBlock};
		EventBuffer m_out{g_maxEventsPerBlock};
	};

	std::vector<float> expected(const std::vector<double>& frames)
	{
		std::vector<float> values;
		values.reserve(frames.size());
		for (const double frame : frames)
			values.push_back(rampAt(frame));
		return values;
	}

	std::vector<float> first(const std::vector<float>& values, size_t count)
	{
		return {values.begin(), values.begin() + static_cast<std::ptrdiff_t>(std::min(count, values.size()))};
	}

	// Sets a sampler's envelope nodes directly, as the engine hands them over with the channel's values.
	void setNodes(Sampler& sampler, int envelope, const std::vector<std::pair<double, double>>& nodes, int sustain = -1)
	{
		std::map<uint32_t, double> values;
		values[processors::envelopeNodeCount(envelope)] = static_cast<double>(nodes.size());
		if (sustain >= 0)
			values[processors::envelopeSustainNode(envelope)] = static_cast<double>(sustain);
		for (size_t i = 0; i < nodes.size(); ++i)
		{
			values[processors::envelopeNodeTime(envelope, static_cast<int>(i))] = nodes[i].first;
			values[processors::envelopeNodeLevel(envelope, static_cast<int>(i))] = nodes[i].second;
		}
		sampler.setModulationValues(values);
	}
}

TEST_CASE("the sampler plays its sample unchanged at the root key and an octave faster an octave higher", "[unit]")
{
	Sampler sampler;
	sampler.setSample(ramp(256));
	Bench bench(sampler);
	bench.add(note(0, true, 60));
	const auto [left, right] = bench.run(2);
	CHECK(first(left, 4) == expected({0, 1, 2, 3}));
	CHECK(left == right);
	CHECK(left[127] == rampAt(127));

	Sampler higher;
	higher.setSample(ramp(256));
	Bench octave(higher);
	octave.add(note(0, true, 72));
	const std::vector<float> played = octave.left(3);
	CHECK(first(played, 4) == expected({0, 2, 4, 6}));
	// It ends with the sample: 128 frames at twice the speed.
	CHECK(played[127] == rampAt(254));
	CHECK(played[128] == 0.0f);
	CHECK(higher.activeVoices() == 0);
}

TEST_CASE(
	"the sampler tunes by octave, coarse and fine, follows the sample's rate and can play at a fixed pitch", "[unit]")
{
	SECTION("a sample at half the rate plays half as fast")
	{
		Sampler sampler;
		sampler.setSample(ramp(256, g_sampleRate / 2.0));
		Bench bench(sampler);
		bench.add(note(0, true, 72));
		CHECK(first(bench.left(1), 3) == expected({0, 1, 2}));
	}
	SECTION("octave and coarse")
	{
		Sampler sampler;
		sampler.setSample(ramp(256));
		Bench bench(sampler);
		bench.add(parameter(0, Sampler::Octave, 1.0));
		bench.add(parameter(0, Sampler::Coarse, -12.0));
		bench.add(note(0, true, 72));
		CHECK(first(bench.left(1), 3) == expected({0, 2, 4}));
	}
	SECTION("fixed pitch ignores the key")
	{
		Sampler sampler;
		sampler.setSample(ramp(256));
		Bench bench(sampler);
		bench.add(parameter(0, Sampler::FixedPitch, 1.0));
		bench.add(note(0, true, 40));
		CHECK(first(bench.left(1), 3) == expected({0, 1, 2}));
	}
	SECTION("the root key moves the pitch")
	{
		Sampler sampler;
		sampler.setSample(ramp(256));
		Bench bench(sampler);
		bench.add(parameter(0, Sampler::RootKey, 48.0));
		bench.add(note(0, true, 60));
		CHECK(first(bench.left(1), 3) == expected({0, 2, 4}));
	}
	SECTION("pitch bend over its range")
	{
		Sampler sampler;
		sampler.setSample(ramp(256));
		Bench bench(sampler);
		bench.add(parameter(0, Sampler::PitchBendRange, 12.0));
		ProcessEvent bend;
		bend.type = ProcessEvent::Type::PitchBend;
		bend.value = 0xffffffffU;
		bench.add(bend);
		bench.add(note(0, true, 60));
		const std::vector<float> played = bench.left(1);
		CHECK_THAT(played[1], WithinAbs(rampAt(2.0), 1e-6));
	}
}

TEST_CASE("All Sound Off stops the sampler's voices on its channel, Reset All Controllers its pitch bend", "[unit]")
{
	const auto controller = [](uint8_t channel, uint8_t number)
	{
		ProcessEvent event;
		event.type = ProcessEvent::Type::Controller;
		event.channel = channel;
		event.key = number;
		return event;
	};
	Sampler sampler;
	sampler.setSample(ramp(4096));
	Bench bench(sampler);
	// One shot plays on past the note-off: only MIDI Reset stops it (reference manual p. 716).
	bench.add(parameter(0, Sampler::OneShot, 1.0));
	bench.add(note(0, true, 60));
	ProcessEvent other = note(0, true, 62);
	other.channel = 1;
	bench.add(other);
	bench.add(note(1, false, 60));
	bench.run(1);
	REQUIRE(sampler.activeVoices() == 2);
	bench.add(controller(0, 120));
	bench.run(1);
	CHECK(sampler.activeVoices() == 1);
	bench.add(controller(1, 120));
	CHECK(bench.left(1) == std::vector<float>(64, 0.0f));
	CHECK(sampler.activeVoices() == 0);

	// A bend up an octave, then Reset All Controllers: the next note plays at its own pitch.
	bench.add(parameter(0, Sampler::PitchBendRange, 12.0));
	ProcessEvent bend;
	bend.type = ProcessEvent::Type::PitchBend;
	bend.value = 0xffffffffU;
	bench.add(bend);
	bench.add(controller(0, 121));
	bench.add(note(0, true, 60));
	const std::vector<float> played = bench.left(1);
	CHECK_THAT(played[1], WithinAbs(rampAt(1.0), 1e-6));

	// All Sound Off forgets the held keys: in monophonic mode a stuck key doesn't play again when another key ends.
	Sampler mono;
	mono.setSample(ramp(4096));
	Bench monoBench(mono);
	monoBench.add(parameter(0, Sampler::Monophonic, 1.0));
	monoBench.add(note(0, true, 60));
	monoBench.run(1);
	monoBench.add(controller(0, 120));
	monoBench.run(1);
	REQUIRE(mono.activeVoices() == 0);
	monoBench.add(note(0, true, 62));
	monoBench.run(1);
	REQUIRE(mono.activeVoices() == 1);
	monoBench.add(note(0, false, 62));
	monoBench.run(1);
	CHECK(mono.activeVoices() == 0);
	CHECK(monoBench.left(1) == std::vector<float>(64, 0.0f));
}

TEST_CASE("the sampler plays only the keys in its key range", "[unit]")
{
	Sampler sampler;
	sampler.setSample(ramp(256));
	Bench bench(sampler);
	bench.add(parameter(0, Sampler::KeyLow, 50.0));
	bench.add(parameter(0, Sampler::KeyHigh, 70.0));
	bench.add(note(0, true, 49));
	bench.add(note(0, true, 71));
	bench.run(1);
	CHECK(sampler.activeVoices() == 0);
	bench.add(note(0, true, 50));
	bench.add(note(0, true, 70));
	bench.run(1);
	CHECK(sampler.activeVoices() == 2);
}

TEST_CASE("the sampler plays from its start to its end, reversed if set", "[unit]")
{
	SECTION("start and end")
	{
		Sampler sampler;
		sampler.setSample(ramp(100));
		Bench bench(sampler);
		bench.add(parameter(0, Sampler::Start, 0.25));
		bench.add(parameter(0, Sampler::End, 0.5));
		bench.add(note(0, true, 60));
		const std::vector<float> played = bench.left(1);
		CHECK(first(played, 2) == expected({25, 26}));
		CHECK(played[24] == rampAt(49));
		CHECK(played[25] == 0.0f);
	}
	SECTION("reverse")
	{
		Sampler sampler;
		sampler.setSample(ramp(100));
		Bench bench(sampler);
		bench.add(parameter(0, Sampler::Reverse, 1.0));
		bench.add(parameter(0, Sampler::Start, 0.25)); // from the end: frame 74 is the first
		bench.add(note(0, true, 60));
		CHECK(first(bench.left(1), 3) == expected({74, 73, 72}));
	}
}

TEST_CASE("a trimmed sampler plays only its part of the file, whose shares its positions are", "[unit]")
{
	// Trim Sample (reference manual p. 715, #1122): frames 20 to 59 of the file are the sample.
	Sampler sampler;
	sampler.setSample(ramp(100));
	sampler.setModulationValues({{processors::g_samplerTrimStart, 0.2}, {processors::g_samplerTrimEnd, 0.6}});
	Bench bench(sampler);
	SECTION("forwards")
	{
		bench.add(parameter(0, Sampler::Start, 0.25)); // the trimmed sample's frame 10, the file's 30
		bench.add(note(0, true, 60));
		const std::vector<float> played = bench.left(1);
		CHECK(first(played, 2) == expected({30, 31}));
		CHECK(played[29] == rampAt(59));
		CHECK(played[30] == 0.0f);
	}
	SECTION("reversed")
	{
		bench.add(parameter(0, Sampler::Reverse, 1.0));
		bench.add(note(0, true, 60));
		const std::vector<float> played = bench.left(1);
		CHECK(first(played, 3) == expected({59, 58, 57}));
		CHECK(played[39] == rampAt(20));
		CHECK(played[40] == 0.0f);
	}
}

TEST_CASE("the sampler's loop modes", "[unit]")
{
	// A sample of 32 frames, its loop from frame 8 to 16.
	const auto loopBench = [](Sampler& sampler, Sampler::Loop mode)
	{
		sampler.setSample(ramp(32));
		auto bench = std::make_unique<Bench>(sampler, 64);
		bench->add(parameter(0, Sampler::LoopMode, static_cast<double>(mode)));
		bench->add(parameter(0, Sampler::LoopStart, 0.25));
		bench->add(parameter(0, Sampler::LoopEnd, 0.5));
		bench->add(note(0, true, 60));
		return bench;
	};

	SECTION("no loop plays once")
	{
		Sampler sampler;
		const auto bench = loopBench(sampler, Sampler::Loop::None);
		const std::vector<float> played = bench->left(1);
		CHECK(played[31] == rampAt(31));
		CHECK(played[32] == 0.0f);
	}
	SECTION("continuous loops until the voice ends")
	{
		Sampler sampler;
		const auto bench = loopBench(sampler, Sampler::Loop::Continuous);
		const std::vector<float> played = bench->left(1);
		CHECK(first(played, 18) == expected({0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 8, 9}));
		CHECK(played[63] == rampAt(8 + ((63 - 8) % 8)));
		bench->add(note(0, false, 60));
		CHECK(bench->left(1)[0] == 0.0f);
	}
	SECTION("alternate plays the loop forwards and backwards")
	{
		Sampler sampler;
		const auto bench = loopBench(sampler, Sampler::Loop::Alternate);
		const std::vector<float> played = bench->left(1);
		CHECK(std::vector<float>(played.begin() + 14, played.begin() + 26) ==
			expected({14, 15, 16, 15, 14, 13, 12, 11, 10, 9, 8, 9}));
	}
	SECTION("once loops one time, then plays to the end")
	{
		Sampler sampler;
		const auto bench = loopBench(sampler, Sampler::Loop::Once);
		const std::vector<float> played = bench->left(1);
		CHECK(std::vector<float>(played.begin() + 15, played.begin() + 18) == expected({15, 8, 9}));
		CHECK(played[39] == rampAt(31));
		CHECK(played[40] == 0.0f);
	}
	SECTION("until release loops while the key is held, then plays to the end")
	{
		Sampler sampler;
		const auto bench = loopBench(sampler, Sampler::Loop::UntilRelease);
		bench->add(parameter(0, Sampler::Release, 1000.0));
		bench->add(note(20, false, 60)); // at frame 12, on the second pass through the loop
		const std::vector<float> played = bench->left(1);
		CHECK(std::vector<float>(played.begin() + 15, played.begin() + 17) == expected({15, 8}));
		// After the release it plays on past the loop's end to the sample's, fading out slowly.
		CHECK_THAT(played[24], WithinAbs(rampAt(16), 1e-4));
		CHECK_THAT(played[39], WithinAbs(rampAt(31), 1e-4));
		CHECK(played[40] == 0.0f);
	}
	SECTION("one shot ignores loops and note-offs")
	{
		Sampler sampler;
		const auto bench = loopBench(sampler, Sampler::Loop::Continuous);
		bench->add(parameter(0, Sampler::OneShot, 1.0));
		bench->add(note(4, false, 60));
		const std::vector<float> played = bench->left(1);
		CHECK(played[16] == rampAt(16));
		CHECK(played[31] == rampAt(31));
		CHECK(played[32] == 0.0f);
	}
}

TEST_CASE("in slice mode each key from the root key plays a slice at the sample's pitch", "[unit]")
{
	Sampler sampler;
	sampler.setSample(ramp(64));
	Bench bench(sampler);
	bench.add(parameter(0, Sampler::PlaybackMode, 1.0));
	bench.add(parameter(0, Sampler::Slices, 4.0));
	bench.add(note(0, true, 59)); // below the root key: no slice
	bench.add(note(0, true, 62)); // the third slice, frames 32 to 47
	const std::vector<float> played = bench.left(1);
	CHECK(first(played, 2) == expected({32, 33}));
	CHECK(played[15] == rampAt(47));
	CHECK(played[16] == 0.0f);
	bench.add(note(0, true, 64));
	bench.run(1);
	CHECK(sampler.activeVoices() == 0);
}

TEST_CASE("grid slicing cuts the range at the sample tempo's grid", "[unit]")
{
	// Reference manual p. 720: Grid mode sets the hitpoints by the grid resolution. 4800 frames at 48 kHz are 0.1 s;
	// a 1/32 note at 120 BPM lasts 0.0625 s, so a boundary falls at frame 3000.
	Sampler sampler;
	sampler.setSample(ramp(4800));
	Bench bench(sampler);
	bench.add(parameter(0, Sampler::PlaybackMode, 1.0));
	bench.add(parameter(0, Sampler::SliceMode, 1.0)); // Grid
	bench.add(parameter(0, Sampler::SampleTempo, 120.0));
	bench.add(parameter(0, Sampler::Grid, 1.0)); // 1/32
	bench.add(note(0, true, 61));                // the second slice, frames 3000 to 4799
	const std::vector<float> played = bench.left(1);
	CHECK(first(played, 2) == expected({3000, 3001}));
	CHECK(played[63] == rampAt(3063));

	// At 60 BPM the step is 0.125 s, longer than the sample: one slice only, so key 61 plays nothing and key 60 plays
	// the whole sample.
	bench.add(parameter(0, Sampler::SampleTempo, 60.0));
	bench.add(note(0, true, 61));
	bench.run(1);
	CHECK(sampler.activeVoices() == 1); // the voice of the first note plays on
	Sampler single;
	single.setSample(ramp(4800));
	Bench other(single);
	other.add(parameter(0, Sampler::PlaybackMode, 1.0));
	other.add(parameter(0, Sampler::SliceMode, 1.0));
	other.add(parameter(0, Sampler::SampleTempo, 60.0));
	other.add(parameter(0, Sampler::Grid, 1.0));
	other.add(note(0, true, 61));
	other.run(1);
	CHECK(single.activeVoices() == 0);
	other.add(note(0, true, 60));
	CHECK(first(other.left(1), 2) == expected({0, 1}));
}

TEST_CASE("manual slice markers cut the sample where the user puts them", "[unit]")
{
	// Reference manual p. 720: Manual mode takes the slice markers as they are, sorted. The shares are of the sample,
	// like Start and End, and count from its end when reversed.
	// A note on a key of the sample, with the markers and the range: the first frames it plays and the voices it
	// leaves.
	const auto play = [](uint8_t key, const std::vector<double>& markers, double start, double end)
	{
		Sampler sampler;
		sampler.setSample(ramp(4000));
		std::map<uint32_t, double> values{{processors::g_samplerSliceMarkerCount, static_cast<double>(markers.size())}};
		for (size_t index = 0; index < markers.size(); ++index)
			values[processors::samplerSliceMarker(static_cast<int>(index))] = markers[index];
		sampler.setModulationValues(values);
		Bench bench(sampler);
		bench.add(parameter(0, Sampler::PlaybackMode, 1.0));
		bench.add(parameter(0, Sampler::SliceMode, 2.0)); // Manual
		bench.add(parameter(0, Sampler::Start, start));
		bench.add(parameter(0, Sampler::End, end));
		bench.add(note(0, true, key));
		return std::make_pair(first(bench.left(1), 2), sampler.activeVoices());
	};
	const std::vector<double> markers{0.5, 0.25, 0.75};                 // sorted: 0.25, 0.5 and 0.75: four slices
	CHECK(play(60, markers, 0.0, 1.0).first == expected({0, 1}));       // frames 0 to 999
	CHECK(play(61, markers, 0.0, 1.0).first == expected({1000, 1001})); // frames 1000 to 1999
	CHECK(play(62, markers, 0.0, 1.0).first == expected({2000, 2001})); // frames 2000 to 2999
	CHECK(play(63, markers, 0.0, 1.0).first == expected({3000, 3001})); // frames 3000 to 3999
	CHECK(play(64, markers, 0.0, 1.0).second == 0);                     // no fifth key

	// Start and End bound the slices: a marker outside them is left out, and the first and last slices start and stop
	// at Start and End.
	const std::vector<double> outside{0.1, 0.5};
	CHECK(play(60, outside, 0.2, 0.8).first == expected({800, 801}));   // frames 800 to 1999
	CHECK(play(61, outside, 0.2, 0.8).first == expected({2000, 2001})); // frames 2000 to 3199
}

TEST_CASE("the slices' fades shape every slice, in milliseconds", "[unit]")
{
	// Reference manual p. 720: Fade-In and Fade-Out for all slices.
	auto constant = std::make_unique<Sample>();
	constant->left.assign(960, 0.5f);
	Sampler sampler;
	sampler.setSample(std::move(constant));
	Bench bench(sampler);
	bench.add(parameter(0, Sampler::PlaybackMode, 1.0));
	bench.add(parameter(0, Sampler::Slices, 4.0));      // 240 frames each
	bench.add(parameter(0, Sampler::SliceFadeIn, 1.0)); // 48 frames
	bench.add(parameter(0, Sampler::SliceFadeOut, 2.0));
	bench.add(parameter(0, Sampler::FadeIn, 0.5)); // the sample's fades don't fade slices
	bench.add(note(0, true, 61));
	const std::vector<float> played = bench.left(4);
	CHECK(played[0] == 0.0f);
	CHECK_THAT(played[24], WithinAbs(0.25, 1e-6));
	CHECK_THAT(played[100], WithinAbs(0.5, 1e-6));
	CHECK_THAT(played[192], WithinAbs(0.25, 1e-6));
	CHECK(played[240] == 0.0f);
}

namespace
{
	// A mono sine of frequency Hz at 48 kHz, 4800 frames at half scale.
	std::unique_ptr<const Sample> sine(double frequency)
	{
		auto sample = std::make_unique<Sample>();
		for (int i = 0; i < 4800; ++i)
			sample->left.push_back(static_cast<float>(0.5 * std::sin(2.0 * g_pi * frequency * i / g_sampleRate)));
		return sample;
	}

	// The level of a sine played at key with a quality, from frame 256 to 2048.
	double level(double quality, double frequency, uint8_t key)
	{
		Sampler sampler;
		sampler.setSample(sine(frequency));
		Bench bench(sampler);
		bench.add(parameter(0, Sampler::Quality, quality));
		bench.add(note(0, true, key));
		const std::vector<float> played = bench.left(32);
		double sum = 0.0;
		for (size_t i = 256; i < played.size(); ++i)
			sum += static_cast<double>(played[i]) * played[i];
		return std::sqrt(sum / static_cast<double>(played.size() - 256));
	}

	// How often the played values change in their first frames.
	int changes(const std::vector<float>& played, size_t frames)
	{
		int count = 0;
		for (size_t i = 1; i < frames; ++i)
			count += played[i] != played[i - 1] ? 1 : 0;
		return count;
	}
}

TEST_CASE(
	"High, Best and Extreme quality keep the sample at the root key and filter what transposing up aliases", "[unit]")
{
	// Reference manual p. 718: the higher the quality, the better the suppression of artifacts.
	for (const double quality : {1.0, 2.0, 3.0})
	{
		INFO("quality " << quality);
		Sampler sampler;
		sampler.setSample(ramp(256));
		Bench bench(sampler);
		bench.add(parameter(0, Sampler::Quality, quality));
		bench.add(note(0, true, 60));
		const std::vector<float> played = bench.left(2);
		CHECK(first(played, 4) == expected({0, 1, 2, 3}));
		CHECK(played[127] == rampAt(127));
	}
	// 18 kHz an octave up is above the Nyquist frequency: Standard plays it back as 12 kHz, the sinc filters it out.
	const double standard = level(0.0, 18000.0, 72);
	CHECK(standard > 0.3);
	CHECK(level(1.0, 18000.0, 72) < standard * 0.7);
	CHECK(level(2.0, 18000.0, 72) < standard * 0.1);
	CHECK(level(3.0, 18000.0, 72) < standard * 0.01);
	// 1 kHz passes at every quality, an octave up too.
	for (const double quality : {0.0, 1.0, 2.0, 3.0})
	{
		INFO("quality " << quality);
		CHECK_THAT(level(quality, 1000.0, 72), WithinAbs(0.5 / std::sqrt(2.0), 0.01));
	}
}

TEST_CASE("Vintage quality plays 12 bits at a lower rate, lower still from a faster turntable", "[unit]")
{
	// Reference manual p. 718: Vintage lowers the bit rate and the sample rate, Turntable 45 and 78 rpm more so.
	const auto played = [](double turntable, std::unique_ptr<const Sample> sample)
	{
		Sampler sampler;
		sampler.setSample(std::move(sample));
		Bench bench(sampler);
		bench.add(parameter(0, Sampler::Quality, 4.0));
		bench.add(parameter(0, Sampler::Turntable, turntable));
		bench.add(note(0, true, 60));
		return bench.left(16);
	};
	// 12 bits: multiples of 1/2048.
	const std::vector<float> bits = played(0.0, sine(1000.0));
	bool quantized = true;
	for (const float value : bits)
		quantized = quantized && std::abs((value * 2048.0) - std::round(value * 2048.0)) < 1e-3;
	CHECK(quantized);
	CHECK(std::any_of(bits.begin(), bits.end(), [](float value) { return value > 0.4f; }));
	// A ramp changes once per frame of the lower rate: 26 040 Hz at 33 rpm, slowed by 45 and 78 to 33 1/3 rpm.
	for (const auto& [turntable, speed] : {std::pair{0.0, 1.0}, std::pair{1.0, 1.35}, std::pair{2.0, 2.34}})
	{
		INFO("turntable " << turntable);
		const double held = 1000.0 * 26040.0 / speed / g_sampleRate; // the lower rate's frames in 1000 frames
		CHECK(std::abs(changes(played(turntable, ramp(1100)), 1000) - held) <= 2.0);
	}
}

namespace
{
	// Keeps a warp's stretch until the test completes it, as the engine's WarpLoader runs it off the command thread.
	class HeldWarp : public processors::WarpWorker
	{
	public:
		void request(std::shared_ptr<const Sample> source, const processors::WarpStyle& style) override
		{
			const std::scoped_lock lock(m_mutex);
			if (m_source == nullptr)
			{
				m_source = std::move(source);
				m_ratio = style.ratio;
			}
		}

		std::shared_ptr<const Sample> result(const Sample* source, const processors::WarpStyle& style) const override
		{
			const std::scoped_lock lock(m_mutex);
			if (m_result == nullptr || source != m_source.get() || style.ratio != m_ratio)
				return nullptr;
			return m_result;
		}

		bool asked() const
		{
			const std::scoped_lock lock(m_mutex);
			return m_source != nullptr;
		}

		double ratio() const
		{
			const std::scoped_lock lock(m_mutex);
			return m_ratio;
		}

		void complete(std::shared_ptr<const Sample> result)
		{
			const std::scoped_lock lock(m_mutex);
			m_result = std::move(result);
		}

	private:
		mutable std::mutex m_mutex;
		std::shared_ptr<const Sample> m_source;
		std::shared_ptr<const Sample> m_result;
		double m_ratio = 1.0;
	};
}

TEST_CASE("a warped sample keeps playing until its stretch is ready, then continues proportionally", "[unit]")
{
	// Reference manual p. 718 with #1122: the stretch runs off the command thread. The sampler plays the sample
	// before until it is ready, and a sounding note continues at the same place in the new, longer buffer.
	auto source = std::make_shared<const Sample>(*ramp(1000));
	HeldWarp worker;
	Sampler sampler;
	sampler.setWarpWorker(&worker);
	sampler.setSample(source);
	std::map<uint32_t, double> values;
	values[Sampler::Warp] = 1.0;
	values[Sampler::WarpSync] = 0.0;
	values[Sampler::WarpSpeed] = 50.0; // twice as long
	sampler.setModulationValues(values, 120.0);
	REQUIRE(worker.asked());
	CHECK(worker.ratio() == 2.0);

	// Until the stretch is ready, the source plays as it is.
	Bench bench(sampler);
	bench.add(note(0, true, 60));
	const std::vector<float> before = bench.left(1);
	CHECK_THAT(before[10], WithinAbs(rampAt(10), 1e-6));
	CHECK_THAT(before[63], WithinAbs(rampAt(63), 1e-6));

	// The stretch is twice as long: its frame k is the source at k / 2. The voice was 64 frames into the source,
	// so it continues at frame 128 of the stretch, not at frame 64.
	auto stretched = std::make_shared<Sample>();
	stretched->sampleRate = g_sampleRate;
	for (int64_t k = 0; k < 2000; ++k)
		stretched->left.push_back(rampAt(static_cast<double>(k) / 2.0));
	worker.complete(stretched);
	sampler.publishWarpedSample();
	const std::vector<float> after = bench.left(1);
	CHECK_THAT(after[0], WithinAbs(rampAt(64.0), 1e-6));
	CHECK_THAT(after[63], WithinAbs(rampAt(95.5), 1e-6));
}

TEST_CASE("Quality and Turntable don't apply while Warp is on", "[unit]")
{
	// Reference manual p. 718: Quality, and Turntable with it, are only available while Warp is off. With Warp
	// on, the engine transposes the stretched sample with Standard, so a ramp comes out exactly.
	Sampler sampler;
	sampler.setSample(ramp(1000));
	std::map<uint32_t, double> values;
	values[Sampler::Warp] = 1.0;
	values[Sampler::WarpSync] = 0.0;
	values[Sampler::WarpSpeed] = 100.0; // the sample plays as it is
	values[Sampler::Quality] = 4.0;     // Vintage
	values[Sampler::Turntable] = 2.0;   // 78 rpm
	sampler.setModulationValues(values, 120.0);
	Bench bench(sampler);
	bench.add(note(0, true, 60));
	const std::vector<float> played = bench.left(1);
	for (int frame = 0; frame < 64; ++frame)
	{
		INFO("frame " << frame);
		CHECK_THAT(played[static_cast<size_t>(frame)], WithinAbs(rampAt(frame), 1e-6));
	}
}

TEST_CASE("warp plays the sample time-stretched, in sync with the project tempo or at a speed", "[unit]")
{
	// Reference manual p. 718: Warp time-stretches the sample; Sync follows the project tempo, else Speed sets the
	// playback rate. The pitch stays the sample's, so a 440 Hz sine still crosses zero 440 times a second, over twice
	// the length at half speed.
	const auto played = [](double sync, double tempo, double speed, double projectTempo)
	{
		Sampler sampler;
		sampler.setSample(sine(440.0)); // 4800 frames, 0.1 s
		std::map<uint32_t, double> values;
		values[Sampler::Warp] = 1.0;
		values[Sampler::WarpSync] = sync;
		values[Sampler::WarpTempo] = tempo;
		values[Sampler::WarpSpeed] = speed;
		sampler.setModulationValues(values, projectTempo);
		Bench bench(sampler);
		bench.add(note(0, true, 60));
		return bench.left(150); // 9600 frames, 0.2 s
	};
	const auto crossings = [](const std::vector<float>& values)
	{
		int count = 0;
		for (size_t i = 1; i < values.size(); ++i)
			count += (values[i - 1] < 0.0f) != (values[i] < 0.0f) ? 1 : 0;
		return count;
	};
	SECTION("sync to half the project tempo stretches it to twice its length at the same pitch")
	{
		const std::vector<float> stretched = played(1.0, 120.0, 100.0, 60.0);
		CHECK(std::abs(crossings(stretched) - 176) <= 20); // 440 Hz over 0.2 s
		const auto late = std::max_element(
			stretched.begin() + 9000, stretched.end(), [](float x, float y) { return std::abs(x) < std::abs(y); });
		CHECK(std::abs(*late) > 0.1f);
	}
	SECTION("speed 50% stretches it the same without sync")
	{
		const std::vector<float> stretched = played(0.0, 120.0, 50.0, 120.0);
		CHECK(std::abs(crossings(stretched) - 176) <= 20);
	}
	SECTION("speed 100% plays it as it is")
	{
		const std::vector<float> same = played(0.0, 120.0, 100.0, 120.0);
		CHECK(std::abs(crossings(same) - 88) <= 10); // 0.1 s
		CHECK(std::all_of(same.begin() + 4800, same.end(), [](float value) { return value == 0.0f; }));
	}
}

TEST_CASE("every warp mode stretches the sample at its pitch, and formants shift in the modes but Music", "[unit]")
{
	// Reference manual pp. 718-719 (#1122): the warp modes pick the stretching algorithm; the Formant setting shifts
	// the spectral envelope, in every mode but Music.
	const auto played = [](double mode, double speed, double formant, const std::shared_ptr<const Sample>& source)
	{
		Sampler sampler;
		sampler.setSample(source);
		std::map<uint32_t, double> values;
		values[Sampler::Warp] = 1.0;
		values[Sampler::WarpSync] = 0.0;
		values[Sampler::WarpSpeed] = speed;
		values[Sampler::WarpMode] = mode;
		values[Sampler::WarpFormant] = formant;
		sampler.setModulationValues(values, 120.0);
		Bench bench(sampler);
		bench.add(note(0, true, 60));
		return bench.left(150); // 9600 frames
	};
	const auto crossings = [](const std::vector<float>& values)
	{
		int count = 0;
		for (size_t i = 1; i < values.size(); ++i)
			count += (values[i - 1] < 0.0f) != (values[i] < 0.0f) ? 1 : 0;
		return count;
	};
	const std::shared_ptr<const Sample> tone = sine(440.0);
	for (const double mode : {0.0, 1.0, 2.0, 3.0, 4.0})
	{
		INFO("mode " << mode);
		CHECK(std::abs(crossings(played(mode, 50.0, 0.0, tone)) - 176) <= 20); // twice as long, the same pitch
	}

	// A sawtooth's harmonics fall off with their number: a formant shift up an octave changes the waveform, which
	// a pure sine would hide. At speed 100% nothing is stretched, so without a shift the sample plays as it is.
	auto saw = std::make_shared<Sample>();
	for (int i = 0; i < 4800; ++i)
		saw->left.push_back(static_cast<float>(0.5 * (((i % 218) / 109.0) - 1.0)));
	const auto difference = [&](double mode, double formant)
	{
		const std::vector<float> shifted = played(mode, 100.0, formant, saw);
		float largest = 0.0f;
		for (size_t i = 1000; i < 3000; ++i)
			largest = std::max(largest, std::abs(shifted[i] - saw->left[i]));
		return largest;
	};
	CHECK(difference(2.0, 0.0) <= 1e-6f);  // Spectral, no shift: as it is
	CHECK(difference(2.0, 12.0) > 0.05f);  // Spectral, an octave up
	CHECK(difference(1.0, -12.0) > 0.05f); // Solo, an octave down
	CHECK(difference(0.0, 12.0) <= 1e-6f); // Music has no formant settings: as it is
}

TEST_CASE("every warp mode stretches a sample of a few milliseconds", "[unit]")
{
	// #3188: stretching so little audio read past a buffer in Music mode and gave silence in the other modes.
	for (int mode = 0; mode < 5; ++mode)
		for (const int64_t frames : {200, 4096})
		{
			CAPTURE(mode, frames);
			processors::WarpStyle style;
			style.mode = mode;
			style.ratio = frames < 1000 ? 0.8 : 8.0;
			Sample tone;
			for (int64_t i = 0; i < frames; ++i)
				tone.left.push_back(
					static_cast<float>(0.5 * std::cos(2.0 * g_pi * 440.0 * static_cast<double>(i) / g_sampleRate)));
			const std::shared_ptr<const Sample> stretched = processors::stretchedSample(tone, style);
			CHECK(stretched->frames() == std::llround(static_cast<double>(frames) * style.ratio));
			float peak = 0.0f;
			for (const float value : stretched->left)
				peak = std::max(peak, std::abs(value));
			CHECK(peak > 0.1f);
			CHECK(peak < 1.5f);
		}
}

TEST_CASE("the warp loader stretches a sample once for each warp style", "[unit]")
{
	// A new mode or formant is a new stretch of the same sample at the same ratio (#1122).
	std::atomic<int> stretches = 0;
	WarpLoader loader({},
		[&stretches](const Sample& source, const processors::WarpStyle&)
		{
			++stretches;
			return std::make_shared<const Sample>(source);
		});
	const auto source = std::make_shared<const Sample>(*sine(440.0));
	processors::WarpStyle music;
	music.ratio = 2.0;
	music.mode = 0;
	processors::WarpStyle spectral = music;
	spectral.mode = 2;
	processors::WarpStyle shifted = spectral;
	shifted.formant = 3.0;
	for (const processors::WarpStyle& style : {music, spectral, shifted, music})
		loader.request(source, style);
	REQUIRE(loader.waitUntilStretched(std::chrono::seconds(10)));
	CHECK(stretches == 3);
	for (const processors::WarpStyle& style : {music, spectral, shifted})
		CHECK(loader.result(source.get(), style) != nullptr);
}

TEST_CASE("the transient slice modes play the slices their markers make", "[unit]")
{
	// Reference manual p. 720 (#1122): sampler.slices finds the markers; the sampler plays them as manual ones.
	Sampler sampler;
	sampler.setSample(ramp(4000));
	std::map<uint32_t, double> values{{processors::g_samplerSliceMarkerCount, 1.0}};
	values[processors::samplerSliceMarker(0)] = 0.25;
	sampler.setModulationValues(values);
	Bench bench(sampler);
	bench.add(parameter(0, Sampler::PlaybackMode, 1.0));
	bench.add(parameter(0, Sampler::SliceMode, 3.0)); // Transient
	bench.add(note(0, true, 61));
	CHECK(first(bench.left(1), 2) == expected({1000, 1001})); // the second slice starts at the marker
}

TEST_CASE("in monophonic mode a new note takes over and a held note plays again when it ends", "[unit]")
{
	Sampler sampler;
	sampler.setSample(ramp(1000));
	Bench bench(sampler);
	bench.add(parameter(0, Sampler::Monophonic, 1.0));
	bench.add(note(0, true, 60));
	bench.add(note(10, true, 72));
	std::vector<float> played = bench.left(1);
	// The note taken over fades out in 5 ms (240 frames) instead of stopping with a click.
	CHECK(sampler.activeVoices() == 2);
	CHECK_THAT(played[10], WithinAbs(rampAt(0) + rampAt(10), 1e-4));
	CHECK_THAT(played[11], WithinAbs(rampAt(2) + (rampAt(11) * (1.0 - (2.0 / 240.0))), 1e-4));
	played = bench.left(4);
	CHECK(sampler.activeVoices() == 1);
	CHECK(played[255] == rampAt(2.0 * (54 + 255)));
	bench.add(note(0, false, 72));
	played = bench.left(5);
	CHECK(sampler.activeVoices() == 1);
	CHECK(played[300] == rampAt(300)); // 60 again, from the start
	bench.add(note(0, false, 60));
	bench.run(1);
	CHECK(sampler.activeVoices() == 0);

	SECTION("legato only changes the pitch")
	{
		bench.add(parameter(0, Sampler::Legato, 1.0));
		bench.add(note(0, true, 60));
		bench.add(note(10, true, 72));
		played = bench.left(1);
		CHECK(played[10] == rampAt(10));
		CHECK(played[11] == rampAt(12));
	}
}

TEST_CASE("notes held from polyphonic mode end when monophonic mode is switched on meanwhile", "[unit]")
{
	Sampler sampler;
	sampler.setSample(ramp(32));
	Bench bench(sampler);
	bench.add(parameter(0, Sampler::LoopMode, static_cast<double>(Sampler::Loop::Continuous)));
	bench.add(parameter(0, Sampler::LoopStart, 0.25));
	bench.add(parameter(0, Sampler::LoopEnd, 0.5));
	bench.add(note(0, true, 60));
	bench.add(note(0, true, 64));
	bench.add(note(0, true, 67));
	bench.run(1);
	CHECK(sampler.activeVoices() == 3);
	bench.add(parameter(0, Sampler::Monophonic, 1.0));
	bench.add(note(0, false, 64));
	bench.add(note(0, false, 60));
	bench.add(note(0, false, 67));
	bench.run(1);
	CHECK(sampler.activeVoices() == 0);
}

TEST_CASE("a legato note after switching to monophonic mode ends the other notes held from polyphonic mode", "[unit]")
{
	Sampler sampler;
	sampler.setSample(ramp(32));
	Bench bench(sampler);
	bench.add(parameter(0, Sampler::LoopMode, static_cast<double>(Sampler::Loop::Continuous)));
	bench.add(parameter(0, Sampler::LoopStart, 0.25));
	bench.add(parameter(0, Sampler::LoopEnd, 0.5));
	bench.add(note(0, true, 60));
	bench.add(note(0, true, 64));
	bench.run(1);
	CHECK(sampler.activeVoices() == 2);
	bench.add(parameter(0, Sampler::Monophonic, 1.0));
	bench.add(parameter(0, Sampler::Legato, 1.0));
	bench.add(note(0, true, 67));
	bench.run(5); // the note it doesn't take over fades out in 5 ms (240 frames)
	CHECK(sampler.activeVoices() == 1);
	// The keys still held from polyphonic mode are known as held: releasing goes back to the latest of them (#1180).
	bench.add(note(0, false, 67));
	bench.run(1);
	CHECK(sampler.activeVoices() == 1);
	bench.add(note(0, false, 64));
	bench.run(1);
	CHECK(sampler.activeVoices() == 1);
	bench.add(note(0, false, 60));
	bench.run(1);
	CHECK(sampler.activeVoices() == 0);
}

TEST_CASE("a monophonic note that took over a key held from polyphonic mode goes back to it when it ends", "[unit]")
{
	Sampler sampler;
	sampler.setSample(ramp(1000));
	Bench bench(sampler);
	bench.add(note(0, true, 60));
	bench.run(1);
	bench.add(parameter(0, Sampler::Monophonic, 1.0));
	bench.add(note(0, true, 72));
	bench.run(5); // 60 fades out in 5 ms (240 frames)
	CHECK(sampler.activeVoices() == 1);
	bench.add(note(0, false, 72));
	const std::vector<float> played = bench.left(5);
	CHECK(sampler.activeVoices() == 1);
	CHECK(played[300] == rampAt(300)); // 60 again, from the start
	bench.add(note(0, false, 60));
	bench.run(1);
	CHECK(sampler.activeVoices() == 0);
}

TEST_CASE("a key held from polyphonic mode that still sounds isn't played twice in monophonic mode", "[unit]")
{
	Sampler sampler;
	sampler.setSample(ramp(32));
	Bench bench(sampler);
	bench.add(parameter(0, Sampler::LoopMode, static_cast<double>(Sampler::Loop::Continuous)));
	bench.add(parameter(0, Sampler::LoopStart, 0.25));
	bench.add(parameter(0, Sampler::LoopEnd, 0.5));
	bench.add(note(0, true, 60));
	bench.add(note(0, true, 64));
	bench.run(1);
	bench.add(parameter(0, Sampler::Monophonic, 1.0));
	// 64 plays the monophonic note; once it ends, 60 sounds on in its own voice.
	bench.add(note(0, false, 64));
	bench.run(1);
	CHECK(sampler.activeVoices() == 1);
	bench.add(note(0, false, 60));
	bench.run(1);
	CHECK(sampler.activeVoices() == 0);
}

TEST_CASE("a key released in polyphonic mode doesn't play again when monophonic mode is back", "[unit]")
{
	Sampler sampler;
	sampler.setSample(ramp(32));
	Bench bench(sampler);
	bench.add(parameter(0, Sampler::LoopMode, static_cast<double>(Sampler::Loop::Continuous)));
	bench.add(parameter(0, Sampler::LoopStart, 0.25));
	bench.add(parameter(0, Sampler::LoopEnd, 0.5));
	bench.add(parameter(0, Sampler::Monophonic, 1.0));
	bench.add(note(0, true, 60));
	bench.run(1);
	bench.add(parameter(0, Sampler::Monophonic, 0.0));
	bench.add(note(0, false, 60));
	bench.run(1);
	CHECK(sampler.activeVoices() == 0);
	bench.add(parameter(0, Sampler::Monophonic, 1.0));
	bench.add(note(0, true, 64));
	bench.run(1);
	bench.add(note(0, false, 64));
	bench.run(1);
	CHECK(sampler.activeVoices() == 0);
}

TEST_CASE("a loop shorter than a step stays a loop at high pitches", "[unit]")
{
	// A loop of two frames, from frame 8 to 10, played five octaves up: 32 frames a step.
	const auto play = [](Sampler::Loop mode)
	{
		Sampler sampler;
		sampler.setSample(ramp(64));
		Bench bench(sampler);
		bench.add(parameter(0, Sampler::LoopMode, static_cast<double>(mode)));
		bench.add(parameter(0, Sampler::LoopStart, 0.125));
		bench.add(parameter(0, Sampler::LoopEnd, 10.0 / 64.0));
		bench.add(parameter(0, Sampler::Octave, 5.0));
		bench.add(note(0, true, 60));
		const std::vector<float> played = bench.left(2);
		CHECK(sampler.activeVoices() == 1);
		for (size_t i = 1; i < played.size(); ++i)
		{
			INFO("frame " << i);
			CHECK(played[i] >= rampAt(7.0) - 1e-6f);
			CHECK(played[i] <= rampAt(11.0) + 1e-6f);
		}
	};
	play(Sampler::Loop::Continuous);
	play(Sampler::Loop::Alternate);
}

TEST_CASE("glide bends the pitch from the note before, with Fingered only between legato notes", "[unit]")
{
	// The step between two frames of the ramp shows the pitch: 1 / 1024 at the root key, twice that an octave up.
	const auto stepAt = [](const std::vector<float>& played, size_t i)
	{ return static_cast<double>(played[i + 1] - played[i]) * 1024.0; };
	Sampler sampler;
	sampler.setSample(ramp(4096));
	Bench bench(sampler);
	bench.add(parameter(0, Sampler::Glide, 10.0)); // 480 frames

	SECTION("a legato note glides over the glide time, then plays at its pitch")
	{
		bench.add(parameter(0, Sampler::Monophonic, 1.0));
		bench.add(parameter(0, Sampler::Legato, 1.0));
		bench.add(note(0, true, 60));
		bench.add(note(10, true, 72));
		const std::vector<float> played = bench.left(10);
		CHECK_THAT(stepAt(played, 5), WithinAbs(1.0, 1e-3));
		CHECK(stepAt(played, 12) > 1.0);
		CHECK(stepAt(played, 12) < 1.01);
		// Halfway, six semitones up.
		CHECK_THAT(stepAt(played, 250), WithinAbs(std::pow(2.0, 0.5), 0.01));
		CHECK_THAT(stepAt(played, 600), WithinAbs(2.0, 1e-3));
	}
	SECTION("a note after one released glides too, unless Fingered")
	{
		bench.add(note(0, true, 60));
		bench.add(note(10, false, 60));
		bench.add(note(20, true, 72));
		std::vector<float> played = bench.left(2);
		CHECK(sampler.activeVoices() == 1);
		CHECK(stepAt(played, 21) < 1.01);

		bench.add(parameter(0, Sampler::Fingered, 1.0));
		bench.add(note(0, false, 72));
		bench.add(note(20, true, 60));
		played = bench.left(1);
		CHECK_THAT(stepAt(played, 21), WithinAbs(1.0, 1e-3));
		CHECK_THAT(stepAt(played, 60), WithinAbs(1.0, 1e-3));
	}
	SECTION("with Fingered a note played while another is held glides")
	{
		bench.add(parameter(0, Sampler::Fingered, 1.0));
		bench.add(parameter(0, Sampler::Monophonic, 1.0));
		bench.add(parameter(0, Sampler::Legato, 1.0));
		bench.add(note(0, true, 72));
		bench.add(note(10, true, 60));
		const std::vector<float> played = bench.left(1);
		CHECK(stepAt(played, 12) > 1.99);
		CHECK(stepAt(played, 12) < 2.0);
	}
	SECTION("without glide time the pitch changes at once")
	{
		bench.add(parameter(0, Sampler::Glide, 0.0));
		bench.add(parameter(0, Sampler::Monophonic, 1.0));
		bench.add(parameter(0, Sampler::Legato, 1.0));
		bench.add(note(0, true, 60));
		bench.add(note(10, true, 72));
		CHECK_THAT(stepAt(bench.left(1), 11), WithinAbs(2.0, 1e-3));
	}
}

TEST_CASE("the sample's fades count from its start and end", "[unit]")
{
	auto constant = std::make_unique<Sample>();
	constant->left.assign(1000, 0.5f);
	Sampler sampler;
	sampler.setSample(std::move(constant));
	Bench bench(sampler, 100);
	bench.add(parameter(0, Sampler::FadeIn, 0.1));
	bench.add(parameter(0, Sampler::FadeOut, 0.2));

	SECTION("from the whole sample")
	{
		bench.add(note(0, true, 60));
		const std::vector<float> played = bench.left(10);
		CHECK(played[0] == 0.0f);
		CHECK_THAT(played[50], WithinAbs(0.25, 1e-6));
		CHECK_THAT(played[100], WithinAbs(0.5, 1e-6));
		CHECK_THAT(played[799], WithinAbs(0.5, 1e-6));
		CHECK_THAT(played[900], WithinAbs(0.25, 1e-6));
	}
	SECTION("from Start")
	{
		bench.add(parameter(0, Sampler::Start, 0.5));
		bench.add(note(0, true, 60));
		const std::vector<float> played = bench.left(5);
		CHECK(played[0] == 0.0f);
		CHECK_THAT(played[50], WithinAbs(0.25, 1e-6));
		CHECK_THAT(played[200], WithinAbs(0.5, 1e-6));
		CHECK_THAT(played[400], WithinAbs(0.25, 1e-6));
	}
}

TEST_CASE("a loop's crossfade blends its end into what comes before its start", "[unit]")
{
	Sampler sampler;
	sampler.setSample(ramp(1000));
	Bench bench(sampler, 100);
	bench.add(parameter(0, Sampler::LoopMode, static_cast<double>(Sampler::Loop::Continuous)));
	bench.add(parameter(0, Sampler::LoopStart, 0.4));
	bench.add(parameter(0, Sampler::LoopEnd, 0.6));
	bench.add(parameter(0, Sampler::LoopCrossfade, 0.1));
	bench.add(note(0, true, 60));
	const std::vector<float> played = bench.left(10);
	CHECK(played[499] == rampAt(499));
	CHECK_THAT(played[550], WithinAbs((0.5 * rampAt(550)) + (0.5 * rampAt(350)), 1e-6));
	CHECK_THAT(played[599], WithinAbs((0.01 * rampAt(599)) + (0.99 * rampAt(399)), 1e-6));
	// Past the loop's end it goes on with what it faded into.
	CHECK(played[600] == rampAt(400));
	CHECK_THAT(played[750], WithinAbs((0.5 * rampAt(550)) + (0.5 * rampAt(350)), 1e-6));

	SECTION("no longer than what comes before the loop's start")
	{
		bench.add(parameter(0, Sampler::LoopStart, 0.05));
		bench.add(parameter(0, Sampler::LoopCrossfade, 0.2));
		bench.add(note(0, false, 60));
		bench.add(note(0, true, 60));
		const std::vector<float> again = bench.left(6);
		CHECK(again[549] == rampAt(549));
		CHECK_THAT(again[575], WithinAbs((0.5 * rampAt(575)) + (0.5 * rampAt(25)), 1e-6));
	}
	SECTION("no longer than what lies between Start and the loop's start")
	{
		bench.add(parameter(0, Sampler::Start, 0.3));
		bench.add(parameter(0, Sampler::LoopCrossfade, 0.2));
		bench.add(note(0, false, 60));
		bench.add(note(0, true, 60));
		const std::vector<float> after = bench.left(4); // frame i plays position 300 + i
		CHECK(after[199] == rampAt(499));
		CHECK_THAT(after[250], WithinAbs((0.5 * rampAt(550)) + (0.5 * rampAt(350)), 1e-6));
		// With Start inside the loop, the loop starts at Start and nothing comes before it to blend in.
		bench.add(parameter(0, Sampler::Start, 0.5));
		bench.add(note(0, false, 60));
		bench.add(note(0, true, 60));
		const std::vector<float> inside = bench.left(2); // frame i plays position 500 + i
		CHECK(inside[50] == rampAt(550));
		CHECK(inside[99] == rampAt(599));
	}
	SECTION("only while the loop wraps: Once not after its round")
	{
		bench.add(parameter(0, Sampler::LoopMode, static_cast<double>(Sampler::Loop::Once)));
		bench.add(note(0, false, 60));
		bench.add(note(0, true, 60));
		const std::vector<float> once = bench.left(10);
		CHECK_THAT(once[550], WithinAbs((0.5 * rampAt(550)) + (0.5 * rampAt(350)), 1e-6));
		CHECK(once[600] == rampAt(400));
		// The second pass doesn't wrap, so it plays the sample as it is, on past the loop's end.
		CHECK(once[750] == rampAt(550));
		CHECK(once[800] == rampAt(600));
	}
}

TEST_CASE("drive is part of the filter: off with it", "[unit]")
{
	const auto peak = [](bool filter)
	{
		auto ones = std::make_unique<Sample>();
		ones->left.assign(4800, 0.9f);
		Sampler sampler;
		sampler.setSample(std::move(ones));
		Bench bench(sampler, 480);
		bench.add(parameter(0, Sampler::FilterOn, filter ? 1.0 : 0.0));
		bench.add(parameter(0, Sampler::Cutoff, 20000.0));
		bench.add(parameter(0, Sampler::Drive, 24.0));
		bench.add(note(0, true, 60));
		return bench.left(1)[479];
	};
	CHECK(peak(false) == 0.9f);
	CHECK(peak(true) > 0.99f); // tanh(0.9 * 15.8) is about 1, through a low pass that lets DC through
}

TEST_CASE("the sampler frees the sample it played once a hot swap is through", "[unit]")
{
	Sampler sampler;
	std::shared_ptr<const Sample> old = ramp(64);
	const std::weak_ptr<const Sample> played = old;
	sampler.setSample(std::move(old));
	Bench bench(sampler);
	bench.run(1);
	sampler.setSample(ramp(64));
	sampler.collect();
	CHECK(!played.expired()); // the audio thread may still play it
	bench.run(1);
	sampler.collect();
	CHECK(played.expired());
}

TEST_CASE("the sampler plays a whole block with the modulations it started with (#3290)", "[unit]")
{
	// Two sets of modulations: a pitch envelope held at its top or at its bottom, and other slice markers.
	const auto modulations = [](double level)
	{
		return std::map<uint32_t, double>{
			{processors::envelopeNodeCount(processors::PitchEnvelope), 2.0},
			{processors::envelopeNodeTime(processors::PitchEnvelope, 0), 0.0},
			{processors::envelopeNodeLevel(processors::PitchEnvelope, 0), level},
			{processors::envelopeNodeTime(processors::PitchEnvelope, 1), 1.0},
			{processors::envelopeNodeLevel(processors::PitchEnvelope, 1), level},
			{processors::g_samplerSliceMarkerCount, 1.0},
			{processors::samplerSliceMarker(0), 0.5 + (0.25 * level)},
		};
	};
	const auto up = modulations(1.0);
	const auto flat = modulations(0.0);
	constexpr uint32_t frames = 512;
	Sampler sampler;
	sampler.setSample(ramp(8000));
	Bench bench(sampler, frames);
	bench.add(parameter(0, Sampler::PlaybackMode, 1.0));
	bench.add(parameter(0, Sampler::SliceMode, 2.0)); // Manual
	bench.add(parameter(0, Sampler::PitchEnvAmount, 12.0));
	// Plays the first slice afresh in a block of many stretches. The notes between them start nothing, as they are
	// above the slices, but look the markers up.
	const auto play = [&bench]
	{
		ProcessEvent soundOff;
		soundOff.type = ProcessEvent::Type::Controller;
		soundOff.key = 120;
		bench.add(soundOff);
		bench.add(note(0, true, 60));
		for (uint32_t offset = 4; offset < frames; offset += 4)
			bench.add(note(offset, true, 100));
		return bench.left(1);
	};
	sampler.setModulationValues(up);
	const std::vector<float> playedUp = play();
	sampler.setModulationValues(flat);
	const std::vector<float> playedFlat = play();
	REQUIRE(playedUp != playedFlat);

	// The command thread publishes one after the other while the blocks run. A stretch that took the newest would mix
	// them, and let the ones the block still uses be freed, which the sanitizers report.
	std::atomic<bool> stop{false};
	std::thread publisher(
		[&]
		{
			while (!stop)
			{
				sampler.setModulationValues(up);
				sampler.setModulationValues(flat);
			}
		});
	const gnubase::test::StopAndJoin join(stop, publisher);
	int mixed = 0;
	for (int block = 0; block < 200; ++block)
	{
		const std::vector<float> played = play();
		if (played != playedUp && played != playedFlat)
			++mixed;
	}
	CHECK(mixed == 0);
}

TEST_CASE("sharedSample reads a file once while something uses its sample", "[unit]")
{
	const gnubase::test::TempDir folder;
	gnubase::test::Audio audio;
	audio.channels = 2;
	audio.samples = {0.5f, -0.5f, 0.25f, -0.25f};
	gnubase::test::writeWav(folder.path() / "two.wav", audio);
	const std::string path = (folder.path() / "two.wav").u8string();
	std::shared_ptr<const Sample> first = processors::sharedSample(path);
	REQUIRE(first->frames() == 2);
	CHECK(first->right[1] == -0.25f);
	CHECK(processors::sharedSample(path) == first);
	const std::weak_ptr<const Sample> kept = first;
	first.reset();
	CHECK(kept.expired());
	CHECK(processors::sharedSample((folder.path() / "missing.wav").u8string())->frames() == 0);
}

TEST_CASE("sharedSample reads a file again after a failed read when it is good again (#3222)", "[unit]")
{
	const gnubase::test::TempDir folder;
	gnubase::test::Audio audio;
	audio.channels = 1;
	audio.samples.assign(4800, 0.5f);
	const std::filesystem::path file = folder.path() / "sample.wav";
	gnubase::test::writeWav(file, audio);
	const auto bytes = [&file]
	{
		std::ifstream stream(file, std::ios::binary);
		return std::vector<char>(std::istreambuf_iterator<char>(stream), {});
	};
	const std::vector<char> good = bytes();
	REQUIRE(good.size() > 10);
	const std::filesystem::file_time_type written = std::filesystem::last_write_time(file);
	{
		const std::vector<char> damaged(good.size(), 0);
		std::ofstream stream(file, std::ios::binary | std::ios::trunc);
		stream.write(damaged.data(), static_cast<std::streamsize>(damaged.size()));
	}
	std::filesystem::last_write_time(file, written);
	const std::shared_ptr<const Sample> broken = processors::sharedSample(file.u8string());
	REQUIRE(broken->status == processors::SampleStatus::Unreadable);
	{
		std::ofstream stream(file, std::ios::binary | std::ios::trunc);
		stream.write(good.data(), static_cast<std::streamsize>(good.size()));
	}
	std::filesystem::last_write_time(file, written);
	const std::shared_ptr<const Sample> loaded = processors::sharedSample(file.u8string());
	CHECK(loaded != broken);
	CHECK(loaded->status == processors::SampleStatus::Loaded);
	CHECK(loaded->frames() == 4800);
}

TEST_CASE("a sample tells whether its file is loaded, missing or can't be read (#3222)", "[unit]")
{
	const gnubase::test::TempDir folder;
	gnubase::test::Audio audio;
	audio.channels = 1;
	audio.samples.assign(4800, 0.5f);
	const std::filesystem::path good = folder.path() / "good.wav";
	gnubase::test::writeWav(good, audio);
	const std::shared_ptr<const Sample> loaded = processors::sharedSample(good.u8string());
	REQUIRE(loaded->frames() == 4800);
	CHECK(loaded->status == processors::SampleStatus::Loaded);

	const std::shared_ptr<const Sample> missing = processors::sharedSample((folder.path() / "missing.wav").u8string());
	CHECK(missing->frames() == 0);
	CHECK(missing->status == processors::SampleStatus::Missing);

	const std::filesystem::path damaged = folder.path() / "damaged.wav";
	gnubase::test::writeWav(damaged, audio);
	std::filesystem::resize_file(damaged, 10);
	const std::shared_ptr<const Sample> broken = processors::sharedSample(damaged.u8string());
	CHECK(broken->status == processors::SampleStatus::Unreadable);

	const std::filesystem::path early = folder.path() / "early.flac";
	WriteOptions options;
	options.format = AudioFormat::Flac;
	options.sampleFormat = SampleFormat::Int16;
	options.channels = 1;
	options.sampleRate = 48000.0;
	{
		const std::unique_ptr<AudioFileWriter> writer = AudioFileWriter::create(early.u8string(), options);
		writer->write(audio.samples.data(), audio.samples.size());
		writer->close();
	}
	std::filesystem::resize_file(early, std::filesystem::file_size(early) / 2);
	const std::shared_ptr<const Sample> cut = processors::sharedSample(early.u8string());
	CHECK(cut->status == processors::SampleStatus::Unreadable);
	CHECK(cut->frames() < 4800);
}

TEST_CASE("the sample loader reads each file once on a thread of its own", "[unit]")
{
	std::mutex mutex;
	std::condition_variable wake;
	bool open = false;
	std::atomic<int> reads{0};
	std::atomic<int> loaded{0};
	SampleLoader loader([&] { ++loaded; },
		[&](const std::string& path)
		{
			std::unique_lock lock(mutex);
			wake.wait(lock, [&] { return open; });
			++reads;
			auto sample = std::make_shared<Sample>();
			sample->left.assign(path.size(), 0.5f);
			return std::shared_ptr<const Sample>(std::move(sample));
		});
	// Asking returns while the file is read; a file asked for again is read once.
	loader.request("a.wav");
	loader.request("a.wav");
	loader.request("bb.wav");
	CHECK(loader.sample("a.wav") == nullptr);
	CHECK(!loader.waitUntilRead(std::chrono::milliseconds(20)));
	{
		const std::scoped_lock lock(mutex);
		open = true;
	}
	wake.notify_all();
	REQUIRE(loader.waitUntilRead(std::chrono::seconds(30)));
	CHECK(reads == 2);
	CHECK(loaded == 2);
	const std::shared_ptr<const Sample> a = loader.sample("a.wav");
	REQUIRE(a != nullptr);
	CHECK(a->frames() == 5);
	loader.keepOnly({"bb.wav"});
	CHECK(loader.sample("a.wav") == nullptr);
	CHECK(loader.sample("bb.wav") != nullptr);
	loader.request("a.wav"); // read again once let go of
	REQUIRE(loader.waitUntilRead(std::chrono::seconds(30)));
	CHECK(reads == 3);
}

TEST_CASE("the sample loader drops the files waiting that nothing wants any more", "[unit]")
{
	std::mutex mutex;
	std::condition_variable wake;
	bool open = false;
	bool reading = false;
	std::vector<std::string> read;
	SampleLoader loader({},
		[&](const std::string& path)
		{
			std::unique_lock lock(mutex);
			reading = true;
			wake.notify_all();
			wake.wait(lock, [&] { return open; });
			read.push_back(path);
			return std::make_shared<const Sample>();
		});
	loader.request("a.wav");
	loader.request("b.wav");
	loader.request("c.wav");
	// Once a.wav is being read, b.wav waits, and isn't read once nothing wants it.
	{
		std::unique_lock lock(mutex);
		REQUIRE(wake.wait_for(lock, std::chrono::seconds(30), [&] { return reading; }));
	}
	loader.keepOnly({"c.wav"});
	{
		const std::scoped_lock lock(mutex);
		open = true;
	}
	wake.notify_all();
	REQUIRE(loader.waitUntilRead(std::chrono::seconds(30)));
	const std::scoped_lock lock(mutex);
	CHECK(read == std::vector<std::string>{"a.wav", "c.wav"});
	CHECK(loader.sample("b.wav") == nullptr);
	CHECK(loader.sample("c.wav") != nullptr);
}

TEST_CASE("a read that throws leaves the sample loader running with an empty sample", "[unit]")
{
	std::atomic<int> reads{0};
	SampleLoader loader({},
		[&](const std::string& path) -> std::shared_ptr<const Sample>
		{
			if (++reads == 1)
				throw std::runtime_error("can't read " + path);
			return ramp(8);
		});
	loader.request("bad.wav");
	loader.request("good.wav");
	REQUIRE(loader.waitUntilRead(std::chrono::seconds(30)));
	const std::shared_ptr<const Sample> bad = loader.sample("bad.wav");
	REQUIRE(bad != nullptr);
	CHECK(bad->frames() == 0);
	CHECK(bad->status == processors::SampleStatus::Unreadable);
	const std::shared_ptr<const Sample> good = loader.sample("good.wav");
	REQUIRE(good != nullptr);
	CHECK(good->frames() == 8);
	CHECK(good->status == processors::SampleStatus::Loaded);
}

TEST_CASE("a file asked for again while its callback runs, after it was let go, is read again", "[unit]")
{
	std::atomic<int> reads{0};
	std::atomic<int> calls{0};
	SampleLoader* self = nullptr;
	SampleLoader loader(
		[&]
		{
			// As an update on the command thread would, while the loader thread is still in the callback.
			if (++calls == 1)
			{
				self->keepOnly({});
				self->request("a.wav");
			}
		},
		[&](const std::string&)
		{
			++reads;
			return ramp(4);
		});
	self = &loader;
	loader.request("a.wav");
	REQUIRE(loader.waitUntilRead(std::chrono::seconds(30)));
	CHECK(reads == 2);
	CHECK(loader.sample("a.wav") != nullptr);
}

TEST_CASE("a callback that throws leaves the sample loader running", "[unit]")
{
	std::atomic<int> calls{0};
	SampleLoader loader(
		[&]
		{
			if (++calls == 1)
				throw std::runtime_error("no update");
		},
		[](const std::string&) { return ramp(4); });
	loader.request("a.wav");
	loader.request("b.wav");
	REQUIRE(loader.waitUntilRead(std::chrono::seconds(30)));
	CHECK(calls == 2);
	CHECK(loader.sample("a.wav") != nullptr);
	CHECK(loader.sample("b.wav") != nullptr);
}

TEST_CASE("the sample loader waits only for the files asked for, and its end for the file it reads", "[unit]")
{
	std::mutex mutex;
	std::condition_variable wake;
	bool open = false;
	bool reading = false;
	std::vector<std::string> read;
	auto loader = std::make_unique<SampleLoader>(std::function<void()>{},
		[&](const std::string& path)
		{
			std::unique_lock lock(mutex);
			if (path == "slow.wav")
			{
				reading = true;
				wake.notify_all();
				wake.wait(lock, [&] { return open; });
			}
			read.push_back(path);
			return ramp(4);
		});
	loader->request("slow.wav");
	{
		std::unique_lock lock(mutex);
		REQUIRE(wake.wait_for(lock, std::chrono::seconds(30), [&] { return reading; }));
	}
	loader->request("next.wav");
	// Not ending yet: the wait for the end gives up rather than hanging the run (#1337).
	CHECK(!loader->waitUntilEnding(std::chrono::milliseconds(0)));
	// No wait for a file that is read but not asked for (#1180); one for the file behind it.
	CHECK(loader->waitUntilRead(std::chrono::milliseconds(0), {"other.wav"}));
	CHECK(!loader->waitUntilRead(std::chrono::milliseconds(20), {"next.wav"}));

	// Its end waits for the file it reads and leaves the others unread. The read stays held back until the end has
	// begun, so that the check doesn't rely on the ending thread winning a race against a sleep (#1272).
	SampleLoader* const endingLoader = loader.get();
	std::thread ending([&loader] { loader.reset(); });
	// The read is let go whether the wait failed or not, so that a lost notify fails the test rather than hanging it.
	const bool ended = endingLoader->waitUntilEnding(std::chrono::seconds(30));
	{
		const std::scoped_lock lock(mutex);
		open = true;
	}
	wake.notify_all();
	ending.join();
	REQUIRE(ended);
	CHECK(read == std::vector<std::string>{"slow.wav"});
}

TEST_CASE("sharedSample reads a file asked for while it is read once", "[unit]")
{
	const gnubase::test::TempDir folder;
	gnubase::test::Audio audio;
	audio.samples.assign(static_cast<size_t>(10 * g_sampleRate), 0.25f); // long enough for the reads to meet
	gnubase::test::writeWav(folder.path() / "long.wav", audio);
	const std::string path = (folder.path() / "long.wav").u8string();
	std::array<std::shared_ptr<const Sample>, 4> samples;
	std::vector<std::thread> threads;
	threads.reserve(samples.size());
	for (std::shared_ptr<const Sample>& sample : samples)
		threads.emplace_back([&sample, &path] { sample = processors::sharedSample(path); });
	for (std::thread& thread : threads)
		thread.join();
	CHECK(samples[0]->frames() == static_cast<int64_t>(audio.samples.size()));
	for (const std::shared_ptr<const Sample>& sample : samples)
		CHECK(sample == samples[0]);
}

TEST_CASE("the sampler's amp section: volume, pan, sample gain, velocity and envelope", "[unit]")
{
	auto constant = std::make_unique<Sample>();
	constant->left.assign(48000, 0.5f);
	constant->right.assign(48000, 0.25f);
	Sampler sampler;
	sampler.setSample(std::move(constant));
	Bench bench(sampler, 480);
	bench.add(parameter(0, Sampler::Volume, -6.0));
	bench.add(parameter(0, Sampler::Gain, 6.0));
	bench.add(parameter(0, Sampler::Pan, 0.5));
	bench.add(note(0, true, 60, 0x8000));
	auto [left, right] = bench.run(1);
	const double velocity = 0x8000 / 65535.0;
	CHECK_THAT(left[0], WithinAbs(0.5 * velocity * 0.5, 1e-6));
	CHECK_THAT(right[0], WithinAbs(0.25 * velocity, 1e-6));

	SECTION("attack, decay to the sustain level, release")
	{
		Sampler shaped;
		auto ones = std::make_unique<Sample>();
		ones->left.assign(48000, 1.0f);
		shaped.setSample(std::move(ones));
		Bench envelope(shaped, 480);
		envelope.add(parameter(0, Sampler::Attack, 5.0)); // 240 frames
		envelope.add(parameter(0, Sampler::Decay, 5.0));  // 240 frames
		envelope.add(parameter(0, Sampler::Sustain, 50.0));
		envelope.add(parameter(0, Sampler::Release, 5.0)); // 240 frames
		envelope.add(note(0, true, 60));
		const std::vector<float> played = envelope.left(2);
		CHECK_THAT(played[119], WithinAbs(0.5, 0.01));
		CHECK_THAT(played[239], WithinAbs(1.0, 0.01));
		CHECK_THAT(played[359], WithinAbs(0.75, 0.01));
		CHECK_THAT(played[959], WithinAbs(0.5, 1e-9));
		envelope.add(note(0, false, 60));
		const std::vector<float> released = envelope.left(1);
		CHECK_THAT(released[119], WithinAbs(0.25, 0.01));
		CHECK(released[240] == 0.0f);
		CHECK(shaped.activeVoices() == 0);
	}
}

TEST_CASE(
	"the sampler's pitch envelope bends the pitch over time, scaled by its amount and the key's velocity", "[unit]")
{
	// At full level with an amount of an octave, a note at the root key plays an octave up.
	Sampler full;
	full.setSample(ramp(4800));
	Bench bench(full);
	bench.add(parameter(0, Sampler::PitchEnvAmount, 12.0));
	setNodes(full, processors::PitchEnvelope, {{0.0, 0.0}, {0.0, 1.0}});
	bench.add(note(0, true, 60));
	CHECK(first(bench.left(2), 4) == expected({0, 2, 4, 6}));

	// Rising over 10 ms, the pitch glides up as the envelope goes: each frame's step is 2^(level).
	Sampler rising;
	rising.setSample(ramp(4800));
	Bench gliding(rising);
	gliding.add(parameter(0, Sampler::PitchEnvAmount, 12.0));
	setNodes(rising, processors::PitchEnvelope, {{0.0, 0.0}, {0.01, 1.0}});
	gliding.add(note(0, true, 60));
	const std::vector<float> played = gliding.left(2);
	double position = 0.0;
	for (size_t i = 0; i < played.size(); ++i)
	{
		// While a modulation is active the pitch updates every 32 frames, counted per voice, so a frame
		// takes the level of the last multiple of 32 before it.
		const double at = 32.0 * std::floor(static_cast<double>(i) / 32.0);
		const double level = std::min((at + 1.0) / g_sampleRate / 0.01, 1.0);
		INFO("frame " << i);
		CHECK_THAT(played[i], WithinAbs((position + 1.0) / 1024.0, 1e-6));
		position += std::pow(2.0, level);
	}

	// The velocity scales the envelope's level: half the velocity, half the amount.
	Sampler soft;
	soft.setSample(ramp(4800));
	Bench quiet(soft);
	quiet.add(parameter(0, Sampler::PitchEnvAmount, 12.0));
	quiet.add(parameter(0, Sampler::PitchEnvVelocity, 100.0));
	setNodes(soft, processors::PitchEnvelope, {{0.0, 0.0}, {0.0, 1.0}});
	quiet.add(note(0, true, 60, 0x8000));
	const std::vector<float> hushed = quiet.left(1);
	// The key's velocity halves both the voice's amplitude and the envelope's level.
	CHECK_THAT(hushed[0], WithinAbs(0.5 * rampAt(0.0), 1e-6));
	CHECK_THAT(hushed[1], WithinAbs(0.5 * rampAt(std::sqrt(2.0)), 1e-6));
}

TEST_CASE("the sampler's filter envelope moves the cutoff over time", "[unit]")
{
	// A 5 kHz sine through a low pass at 2 kHz; the envelope opens the cutoff to 8 kHz at full level (24 st up).
	const auto peak = [](double amount, size_t from, size_t to)
	{
		auto sine = std::make_unique<Sample>();
		for (int i = 0; i < 48000; ++i)
			sine->left.push_back(static_cast<float>(0.5 * std::sin(2.0 * g_pi * 5000.0 * i / g_sampleRate)));
		Sampler sampler;
		sampler.setSample(std::move(sine));
		Bench bench(sampler, 4800);
		bench.add(parameter(0, Sampler::FilterOn, 1.0));
		bench.add(parameter(0, Sampler::Cutoff, 2000.0));
		bench.add(parameter(0, Sampler::FilterEnvAmount, amount));
		setNodes(sampler, processors::FilterEnvelope, {{0.0, 0.0}, {0.01, 1.0}});
		bench.add(note(0, true, 60));
		const std::vector<float> played = bench.left(2);
		float level = 0.0f;
		for (size_t i = from; i < std::min(to, played.size()); ++i)
			level = std::max(level, std::abs(played[i]));
		return level;
	};
	// Early in the envelope the cutoff is still low, late it is open.
	CHECK(peak(24.0, 50, 150) < 0.2f);
	CHECK(peak(24.0, 4400, 4700) > 0.4f);
	// Without an amount the envelope does nothing.
	CHECK(peak(0.0, 4400, 4700) < 0.2f);
}

TEST_CASE("the sampler's amp envelope plays its nodes in every mode", "[unit]")
{
	const auto ones = []
	{
		auto sample = std::make_unique<Sample>();
		sample->left.assign(48000, 1.0f);
		return sample;
	};

	// One shot: the attack, decay, sustain and release nodes play through even while the key is held.
	Sampler oneShot;
	oneShot.setSample(ones());
	Bench shot(oneShot, 480);
	shot.add(parameter(0, Sampler::AmpEnvMode, 2.0)); // One shot
	shot.add(parameter(0, Sampler::Attack, 5.0));
	shot.add(parameter(0, Sampler::Decay, 5.0));
	shot.add(parameter(0, Sampler::Sustain, 50.0));
	shot.add(parameter(0, Sampler::Release, 5.0));
	shot.add(note(0, true, 60));
	const std::vector<float> played = shot.left(2);
	CHECK_THAT(played[119], WithinAbs(0.5, 0.01));
	CHECK_THAT(played[359], WithinAbs(0.75, 0.01));
	CHECK_THAT(played[479], WithinAbs(0.5, 0.01));
	CHECK(played[719] == 0.0f); // the release node, while the key is still down
	CHECK(oneShot.activeVoices() == 0);

	// Sustain: holds at the sustain node while the key is down, then follows the nodes after it on release.
	Sampler held;
	held.setSample(ones());
	Bench sustain(held, 480);
	sustain.add(parameter(0, Sampler::Attack, 1.0));
	sustain.add(parameter(0, Sampler::Release, 1.0));
	setNodes(held, processors::AmpEnvelope,
		{{0.0, 0.0}, {0.001, 1.0}, {0.001, 1.0}, {0.002, 0.0}, {0.01, 0.6}, {0.02, 0.0}}, 4);
	sustain.add(note(0, true, 60));
	const std::vector<float> sounding = sustain.left(1);
	CHECK_THAT(sounding[479], WithinAbs(0.6, 0.01)); // held at the sustain node
	sustain.add(note(0, false, 60));
	const std::vector<float> released = sustain.left(1);
	CHECK_THAT(released[239], WithinAbs(0.3, 0.01));
	CHECK(released[479] == 0.0f);
	CHECK(held.activeVoices() == 0);

	// Nodes beyond the attack, sustain and release ones play too: with Attack 1 ms and a fifth node at 50 ms.
	Sampler extra;
	extra.setSample(ones());
	Bench fifth(extra, 480);
	fifth.add(parameter(0, Sampler::Attack, 1.0));
	fifth.add(parameter(0, Sampler::Release, 10.0));
	fifth.add(parameter(0, Sampler::AmpEnvMode, 2.0));
	setNodes(extra, processors::AmpEnvelope, {{0.0, 0.0}, {0.001, 1.0}, {0.001, 1.0}, {0.011, 0.0}, {0.05, 0.9}}, 2);
	fifth.add(note(0, true, 60));
	const std::vector<float> withFifth = fifth.left(6);
	CHECK_THAT(withFifth[1439], WithinAbs(0.9 * (0.03 - 0.011) / 0.039, 0.01));
	CHECK_THAT(withFifth[2399], WithinAbs(0.9, 0.01));
}
TEST_CASE("a key released before the sustain node continues after it from its level, over the release time", "[unit]")
{
	auto ones = std::make_unique<Sample>();
	ones->left.assign(48000, 1.0f);
	Sampler sampler;
	sampler.setSample(std::move(ones));
	Bench bench(sampler, 480);
	bench.add(parameter(0, Sampler::Attack, 5.0));  // 240 frames
	bench.add(parameter(0, Sampler::Release, 5.0)); // 240 frames
	bench.add(note(0, true, 60));
	bench.add(note(120, false, 60));
	const std::vector<float> played = bench.left(2);
	// The key goes up half way through the attack, at a level of 0.5; the envelope continues with the stages
	// after the sustain node from that level (p. 724), so it fades over the release's 240 frames instead of
	// swelling to 1 after the key went up.
	CHECK_THAT(played[119], WithinAbs(0.5, 0.01));
	CHECK_THAT(played[120], WithinAbs(0.5, 0.01));
	CHECK_THAT(played[240], WithinAbs(0.25, 0.01));
	CHECK_THAT(played[359], WithinAbs(0.5 / 240.0, 0.01));
	CHECK(played[360] == 0.0f);
	CHECK(played[479] == 0.0f);
	CHECK(sampler.activeVoices() == 0);
}

TEST_CASE(
	"in Shaper mode the pitch and filter envelopes keep looping after the release, the amp envelope stops at once",
	"[unit]")
{
	SECTION("the pitch envelope keeps looping after the release")
	{
		Sampler sampler;
		sampler.setSample(ramp(4800));
		Bench bench(sampler, 480);
		bench.add(parameter(0, Sampler::Release, 1000.0)); // the amp envelope fades slowly, the note sounds on
		bench.add(parameter(0, Sampler::PitchEnvAmount, 12.0));
		bench.add(parameter(0, Sampler::PitchEnvMode, 3.0)); // Shaper
		setNodes(sampler, processors::PitchEnvelope, {{0.0, 0.0}, {0.005, 1.0}, {0.01, 0.0}});
		bench.add(note(0, true, 60));
		bench.left(1);
		bench.add(note(0, false, 60));
		const std::vector<float> released = bench.left(2); // frames 480 to 1439
		// The loop of 10 ms between the root key and an octave up goes on after the key went up: the steps the
		// frames take, from the ramp's positions, still range from 1 to 2.
		double lowest = 2.0;
		double highest = 0.0;
		// Past frame 960, where an envelope that played through once after the release would have ended.
		for (size_t i = 520; i + 1 < released.size(); ++i)
		{
			const double step = 1024.0 * (static_cast<double>(released[i + 1]) - released[i]);
			lowest = std::min(lowest, step);
			highest = std::max(highest, step);
		}
		CHECK(lowest < 1.5);
		CHECK(highest > 1.5);
	}
	SECTION("the filter envelope keeps looping after the release")
	{
		auto sine = std::make_unique<Sample>();
		for (int i = 0; i < 48000; ++i)
			sine->left.push_back(static_cast<float>(0.5 * std::sin(2.0 * g_pi * 5000.0 * i / g_sampleRate)));
		Sampler sampler;
		sampler.setSample(std::move(sine));
		Bench bench(sampler, 480);
		bench.add(parameter(0, Sampler::Release, 1000.0));
		bench.add(parameter(0, Sampler::FilterOn, 1.0));
		bench.add(parameter(0, Sampler::Cutoff, 2000.0));
		bench.add(parameter(0, Sampler::FilterEnvAmount, 24.0));
		bench.add(parameter(0, Sampler::FilterEnvMode, 3.0)); // Shaper
		setNodes(sampler, processors::FilterEnvelope, {{0.0, 0.0}, {0.0025, 1.0}, {0.005, 0.0}});
		bench.add(note(0, true, 60));
		bench.left(1);
		bench.add(note(0, false, 60));
		const std::vector<float> released = bench.left(2); // frames 480 to 1439
		const auto peak = [&](size_t from, size_t to)
		{
			float level = 0.0f;
			for (size_t i = from; i < std::min(to, released.size()); ++i)
				level = std::max(level, std::abs(released[i]));
			return level;
		};
		// The loop of 5 ms opens the cutoff to 8 kHz and closes it to 2 kHz, and goes on after the release: at
		// frame 1088 the cutoff is open, at frame 1200 it is closed.
		CHECK(peak(1088 - 480, 1120 - 480) > 0.3f);
		CHECK(peak(1200 - 480, 1232 - 480) < 0.2f);
	}
	SECTION("the amp envelope stops playing at once on the release")
	{
		auto ones = std::make_unique<Sample>();
		ones->left.assign(48000, 1.0f);
		Sampler sampler;
		sampler.setSample(std::move(ones));
		Bench bench(sampler, 480);
		bench.add(parameter(0, Sampler::Attack, 1.0));
		bench.add(parameter(0, Sampler::Release, 10.0));
		bench.add(parameter(0, Sampler::AmpEnvMode, 3.0)); // Shaper
		setNodes(
			sampler, processors::AmpEnvelope, {{0.0, 0.0}, {0.001, 1.0}, {0.001, 1.0}, {0.011, 0.0}, {0.05, 0.9}}, 2);
		bench.add(note(0, true, 60));
		CHECK(bench.left(2)[100] > 0.5f); // playing while the key is down
		bench.add(note(0, false, 60));
		const std::vector<float> released = bench.left(1);
		CHECK(std::all_of(released.begin(), released.end(), [](float value) { return value == 0.0f; }));
		CHECK(sampler.activeVoices() == 0);
	}
}

TEST_CASE("the sampler's two LFOs modulate all voices at once, retriggered and scaled by the wheel", "[unit]")
{
	const auto ones = []
	{
		auto sample = std::make_unique<Sample>();
		sample->left.assign(48000, 1.0f);
		return sample;
	};
	const auto lfo = [](Bench& bench, int which, double waveform, double shape, double frequency)
	{
		bench.add(parameter(0, Sampler::lfoParameter(which, Sampler::LfoWaveform), waveform));
		bench.add(parameter(0, Sampler::lfoParameter(which, Sampler::LfoShape), shape));
		bench.add(parameter(0, Sampler::lfoParameter(which, Sampler::LfoFrequency), frequency));
	};

	// Volume LFO: a pulse at 100 Hz (a period of 480 frames) with a depth of -6 dB alternates the gain.
	Sampler tremolo;
	tremolo.setSample(ones());
	Bench bench(tremolo, 480);
	bench.add(parameter(0, Sampler::VolumeLfo, 1.0)); // LFO 1
	bench.add(parameter(0, Sampler::VolumeLfoDepth, -6.0));
	lfo(bench, 0, 3.0, 0.5, 100.0); // Pulse, even
	bench.add(note(0, true, 60));
	const std::vector<float> played = bench.left(2);
	CHECK_THAT(played[0], WithinAbs(std::pow(10.0, -6.0 / 20.0), 0.01));
	CHECK_THAT(played[300], WithinAbs(std::pow(10.0, 6.0 / 20.0), 0.01));

	// Pitch LFO: a sine at 100 Hz with a depth of an octave moves each frame's step.
	Sampler vibrato;
	vibrato.setSample(ramp(4800));
	Bench bent(vibrato);
	bent.add(parameter(0, Sampler::PitchLfo, 2.0)); // LFO 2
	bent.add(parameter(0, Sampler::PitchLfoDepth, 12.0));
	lfo(bent, 1, 0.0, 0.0, 100.0); // Sine
	bent.add(note(0, true, 60));
	const std::vector<float> wobble = bent.left(2);
	double position = 0.0;
	for (size_t i = 0; i < wobble.size(); ++i)
	{
		// The pitch updates every 32 frames while the LFO is active: the phase of the last multiple of 32.
		const double phase = ((32.0 * std::floor(static_cast<double>(i) / 32.0)) + 1.0) / 480.0;
		INFO("frame " << i);
		CHECK_THAT(wobble[i], WithinAbs((position + 1.0) / 1024.0, 1e-5));
		position += std::pow(2.0, std::sin(2.0 * g_pi * phase));
	}

	// The modulation updates on the same frames whatever the block size: the same note rendered in blocks of
	// 64 and of 96 frames gives the same output.
	SECTION("the modulation's update frames don't depend on the block size")
	{
		const auto renderAt = [](uint32_t frames)
		{
			Sampler sampler;
			sampler.setSample(ramp(4800));
			Bench bench(sampler, frames);
			bench.add(parameter(0, Sampler::PitchLfo, 1.0)); // LFO 1
			bench.add(parameter(0, Sampler::PitchLfoDepth, 12.0));
			bench.add(parameter(0, Sampler::lfoParameter(0, Sampler::LfoWaveform), 0.0)); // Sine
			bench.add(parameter(0, Sampler::lfoParameter(0, Sampler::LfoFrequency), 100.0));
			bench.add(note(0, true, 60));
			return bench.left(static_cast<int>(960 / frames));
		};
		CHECK(renderAt(64) == renderAt(96));
	}

	// Retrigger: each note restarts the LFO at its phase, here 0.5, the pulse's low half.
	Sampler retriggered;
	retriggered.setSample(ones());
	Bench again(retriggered, 480);
	again.add(parameter(0, Sampler::VolumeLfo, 1.0));
	again.add(parameter(0, Sampler::VolumeLfoDepth, -6.0));
	lfo(again, 0, 3.0, 0.5, 100.0);
	again.add(parameter(0, Sampler::lfoParameter(0, Sampler::LfoRetrigger), 2.0)); // Each note
	again.add(parameter(0, Sampler::lfoParameter(0, Sampler::LfoPhase), 0.5));
	again.add(note(0, true, 60));
	CHECK_THAT(again.left(2)[0], WithinAbs(std::pow(10.0, 6.0 / 20.0), 0.01));
	again.add(note(0, false, 60));
	again.add(note(0, true, 60)); // at frame 960: the LFO starts at 0.5 again, not where it went
	CHECK_THAT(again.left(1)[0], WithinAbs(std::pow(10.0, 6.0 / 20.0), 0.01));

	// The modulation wheel scales the LFO's output: all the way down, no modulation.
	Sampler wheel;
	wheel.setSample(ones());
	Bench modulated(wheel, 480);
	modulated.add(parameter(0, Sampler::VolumeLfo, 1.0));
	modulated.add(parameter(0, Sampler::VolumeLfoDepth, -6.0));
	lfo(modulated, 0, 3.0, 0.5, 100.0);
	modulated.add(parameter(0, Sampler::lfoParameter(0, Sampler::LfoModWheel), 100.0));
	ProcessEvent wheelDown;
	wheelDown.type = ProcessEvent::Type::Controller;
	wheelDown.key = 1;
	wheelDown.value = 0;
	modulated.add(wheelDown);
	modulated.add(note(0, true, 60));
	const std::vector<float> hushed = modulated.left(1);
	CHECK_THAT(hushed[300], WithinAbs(1.0, 1e-6));

	// Tempo sync: a quarter note at 120 BPM is 2 Hz, so half a second in, the pulse's other half.
	Sampler synced;
	synced.setSample(ones());
	Bench inTime(synced, 4800);
	inTime.add(parameter(0, Sampler::VolumeLfo, 1.0));
	inTime.add(parameter(0, Sampler::VolumeLfoDepth, -6.0));
	lfo(inTime, 0, 3.0, 0.5, 1.0);
	inTime.add(parameter(0, Sampler::lfoParameter(0, Sampler::LfoSync), 1.0));
	inTime.add(parameter(0, Sampler::lfoParameter(0, Sampler::LfoNote), 10.0)); // 1/4
	inTime.add(note(0, true, 60));
	const std::vector<float> onBeat = inTime.left(3);
	CHECK_THAT(onBeat[100], WithinAbs(std::pow(10.0, -6.0 / 20.0), 0.01));
	CHECK_THAT(onBeat[12100], WithinAbs(std::pow(10.0, 6.0 / 20.0), 0.01));
}

TEST_CASE("the sampler's LFOs are deterministic: the same settings and notes give the same output", "[unit]")
{
	const auto run = [](int waveform)
	{
		auto sample = std::make_unique<Sample>();
		sample->left.assign(48000, 1.0f);
		Sampler sampler;
		sampler.setSample(std::move(sample));
		Bench bench(sampler, 64);
		bench.add(parameter(0, Sampler::VolumeLfo, 1.0));
		bench.add(parameter(0, Sampler::VolumeLfoDepth, -12.0));
		bench.add(parameter(0, Sampler::lfoParameter(0, Sampler::LfoWaveform), static_cast<double>(waveform)));
		bench.add(parameter(0, Sampler::lfoParameter(0, Sampler::LfoShape), 0.5));
		bench.add(parameter(0, Sampler::lfoParameter(0, Sampler::LfoFrequency), 100.0));
		bench.add(parameter(0, Sampler::lfoParameter(0, Sampler::LfoRandomPhase), 1.0));
		bench.add(parameter(0, Sampler::lfoParameter(0, Sampler::LfoRetrigger), 2.0));
		bench.add(note(0, true, 60));
		return bench.left(8);
	};
	CHECK(run(6) == run(6)); // S&H 1
	CHECK(run(7) == run(7)); // S&H 2
	CHECK(run(6) != run(7));
}
TEST_CASE("the sampler's filter: low pass with key follow, high pass and band pass", "[unit]")
{
	// A 5 kHz sine through each filter at 500 Hz: the low pass and band pass take it down, the high pass doesn't.
	const auto level = [](double type, double cutoff, uint8_t key, double keyFollow)
	{
		auto sine = std::make_unique<Sample>();
		for (int i = 0; i < 48000; ++i)
			sine->left.push_back(static_cast<float>(0.5 * std::sin(2.0 * g_pi * 5000.0 * i / g_sampleRate)));
		Sampler sampler;
		sampler.setSample(std::move(sine));
		Bench bench(sampler, 4800);
		bench.add(parameter(0, Sampler::FixedPitch, 1.0));
		bench.add(parameter(0, Sampler::FilterOn, 1.0));
		bench.add(parameter(0, Sampler::FilterType, type));
		bench.add(parameter(0, Sampler::Cutoff, cutoff));
		bench.add(parameter(0, Sampler::KeyFollow, keyFollow));
		bench.add(note(0, true, key));
		const std::vector<float> played = bench.left(2);
		float peak = 0.0f;
		for (size_t i = 4800; i < played.size(); ++i)
			peak = std::max(peak, std::abs(played[i]));
		return peak;
	};
	CHECK(level(0.0, 500.0, 60, 0.0) < 0.01f);
	CHECK(level(1.0, 500.0, 60, 0.0) > 0.45f);
	CHECK(level(2.0, 500.0, 60, 0.0) < 0.1f);
	CHECK(level(0.0, 20000.0, 60, 0.0) > 0.45f);
	// Three octaves up with full key follow, the cutoff is at 4 kHz: the sine comes through far louder.
	CHECK(level(0.0, 500.0, 96, 100.0) > 0.2f);
}

TEST_CASE("a sampler without a sample plays nothing, and a new sample plays from the next note", "[unit]")
{
	Sampler sampler;
	Bench bench(sampler);
	bench.add(note(0, true, 60));
	const std::vector<float> silent = bench.left(1);
	CHECK(std::all_of(silent.begin(), silent.end(), [](float value) { return value == 0.0f; }));
	CHECK(sampler.activeVoices() == 0);
	sampler.setSample(ramp(256));
	bench.add(note(0, true, 60));
	CHECK(first(bench.left(1), 2) == expected({0, 1}));
}

TEST_CASE("processor.list has the sampler, an instrument", "[unit]")
{
	const processors::BuiltinInfo* info = processors::findBuiltin("sampler");
	REQUIRE(info != nullptr);
	CHECK(info->instrument);
	// The scalar parameters first (the LFOs' ids have room between them), then the three envelopes' node
	// parameters, in strides from g_samplerNodeBase.
	const auto scalars = static_cast<size_t>(std::count_if(info->parameters.begin(), info->parameters.end(),
		[](const processors::ParameterInfo& parameter) { return parameter.id < processors::g_samplerNodeBase; }));
	// The two of Trim Sample last, then manual slicing's marker count and markers.
	const size_t trim = scalars + (static_cast<size_t>(3) * processors::g_samplerEnvelopeStride);
	const size_t markers = 1 + static_cast<size_t>(processors::g_samplerMaxSliceMarkers);
	REQUIRE(info->parameters.size() == trim + 2 + markers);
	bool sorted = true;
	for (size_t i = 1; i < info->parameters.size(); ++i)
		sorted = sorted && info->parameters[i].id > info->parameters[i - 1].id;
	CHECK(sorted);
	CHECK(info->parameters[scalars].id == processors::g_samplerNodeBase);
	CHECK(info->parameters[Sampler::LoopMode].options.size() == 6);
	CHECK(info->parameters[scalars].name == "Pitch envelope node count");
	CHECK(info->parameters[scalars + 2].name == "Pitch envelope node 0 time");
	CHECK(info->parameters[scalars + 3].name == "Pitch envelope node 0 level");
	CHECK(info->parameters[trim - 1].id ==
		processors::envelopeNodeLevel(processors::AmpEnvelope, processors::g_samplerEnvelopeNodes - 1));
	CHECK(info->parameters[trim].id == processors::g_samplerTrimStart);
	CHECK(info->parameters[trim].name == "Trim start");
	CHECK(info->parameters[trim + 1].id == processors::g_samplerTrimEnd);
	CHECK(info->parameters[trim + 1].defaultValue == 1.0);
	CHECK(info->parameters[trim + 2].id == processors::g_samplerSliceMarkerCount);
	CHECK(info->parameters.back().id == processors::samplerSliceMarker(processors::g_samplerMaxSliceMarkers - 1));
	CHECK(info->parameters.back().defaultValue == 0.0);
}

namespace
{
	namespace fs = std::filesystem;

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		if (result.value.contains("job") &&
			(command == "track.freeze" || command == "track.renderInPlace" || command == "mixdown.export"))
		{
			const Json job = gnubase::test::waitForJob(client, result.value.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			return job.at("result");
		}
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		if (result.ok() && result.value.contains("job"))
		{
			const Json job = gnubase::test::waitForJob(client, result.value.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "failed");
			return job.at("error").get<std::string>();
		}
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	double instrumentParameter(const Json& channel, uint32_t id)
	{
		for (const Json& item : channel.at("instrumentParameters"))
			if (item.at("parameter") == id)
				return item.at("value").get<double>();
		return -1.0;
	}

	// A project with a mono sample in the pool: a 220 Hz sine, one second at 48 kHz, decaying.
	class Session
	{
	public:
		Session()
		{
			run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 10}});
			gnubase::test::Audio audio;
			audio.channels = 1;
			for (int i = 0; i < 48000; ++i)
				audio.samples.push_back(static_cast<float>(
					0.5 * std::exp(-3.0 * i / g_sampleRate) * std::sin(2.0 * g_pi * 220.0 * i / g_sampleRate)));
			file = folder.path() / "sine.wav";
			gnubase::test::writeWav(file, audio);
			const Json media = run(client, "media.add", {{"path", file.u8string()}});
			clip = run(client, "clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id").get<ObjectId>();
		}

		gnubase::test::TempDir folder;
		Engine engine{gnubase::audio::makeBackends(), folder.path() / "settings"}; // for track presets
		Client client{engine};
		fs::path file;
		ObjectId clip = 0;
	};

	// Renders the main mix from the project start, interleaved stereo, after the notes that sounded before have
	// faded out.
	gnubase::test::Audio render(Client& client, int64_t frames)
	{
		const auto start = run(client, "audio.render", {{"frames", 12000}}).at("capturedFrames").get<int64_t>();
		run(client, "transport.locate", {{"position", 0}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", frames}});
		run(client, "transport.stop");
		const Json parameters = {{"start", start}, {"frames", frames}};
		Json left = parameters;
		left["channel"] = 0;
		Json right = parameters;
		right["channel"] = 1;
		const auto l = run(client, "audio.capture", left).at("samples").get<std::vector<float>>();
		const auto r = run(client, "audio.capture", right).at("samples").get<std::vector<float>>();
		gnubase::test::Audio audio;
		audio.channels = 2;
		audio.sampleRate = static_cast<int>(g_sampleRate);
		for (size_t i = 0; i < l.size(); ++i)
		{
			audio.samples.push_back(l[i]);
			audio.samples.push_back(r[i]);
		}
		return audio;
	}

	// A part at the project start with notes: pitch, start and length in quarter notes (24000 frames at the
	// default 120 BPM).
	void addNotes(Client& client, ObjectId track, const std::vector<std::array<int64_t, 3>>& notes)
	{
		const int64_t quarter = gnubase::time::g_ticksPerQuarter;
		const Json part =
			run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 16 * quarter}}).at("part");
		Json list = Json::array();
		for (const auto& [pitch, position, length] : notes)
			list.push_back(
				{{"pitch", pitch}, {"position", position * quarter}, {"length", length * quarter}, {"velocity", 1.0}});
		run(client, "note.add", {{"part", part.at("id")}, {"notes", list}});
	}
}

TEST_CASE("sampler.create makes a sampler track from a clip, an event's section or nothing", "[integration]")
{
	Session session;
	Client& client = session.client;
	const Json empty = run(client, "sampler.create");
	CHECK(empty.at("track").at("name") == "Sampler 01");
	CHECK(empty.at("track").at("type") == "instrument");
	CHECK(empty.at("channel").at("instrument") == "sampler");
	CHECK(empty.at("channel").at("sample") == 0);

	const Json whole = run(client, "sampler.create", {{"clip", session.clip}, {"name", "Sine"}});
	CHECK(whole.at("track").at("name") == "Sine");
	CHECK(whole.at("channel").at("sample") == session.clip);
	CHECK(whole.at("channel").at("instrumentParameters").empty());

	const Json section = run(client, "sampler.create", {{"clip", session.clip}, {"start", 12000}, {"end", 36000}});
	CHECK(section.at("track").at("name") == "Sampler 02");
	CHECK(instrumentParameter(section.at("channel"), Sampler::Start) == 0.25);
	CHECK(instrumentParameter(section.at("channel"), Sampler::End) == 0.75);

	// From an audio event: its section of the clip.
	const auto audio = run(client, "track.add", {{"type", "audio"}}).at("track").at("id");
	const auto event = run(client, "audioEvent.add",
		{{"track", audio}, {"clip", session.clip}, {"position", 0}, {"offset", 24000}, {"length", 24000}})
						   .at("event")
						   .at("id");
	const Json fromEvent = run(client, "sampler.create", {{"event", event}});
	CHECK(fromEvent.at("channel").at("sample") == session.clip);
	CHECK(instrumentParameter(fromEvent.at("channel"), Sampler::Start) == 0.5);
	CHECK(instrumentParameter(fromEvent.at("channel"), Sampler::End) == -1.0); // the default, the clip's end

	// The first number no track has: with Sampler 01 gone, Sampler 01 again, then Sampler 04.
	run(client, "track.remove", {{"track", empty.at("track").at("id")}});
	CHECK(run(client, "sampler.create").at("track").at("name") == "Sampler 01");
	CHECK(run(client, "sampler.create").at("track").at("name") == "Sampler 04");

	CHECK_THAT(reject(client, "sampler.create", {{"clip", session.clip}, {"start", 0}, {"end", 48001}}),
		ContainsSubstring("within the clip"));
	CHECK_THAT(reject(client, "sampler.create", {{"clip", 999}}), ContainsSubstring("no clip 999"));
	CHECK_THAT(reject(client, "sampler.create", {{"start", 5}}), ContainsSubstring("need event, clip or path"));

	// From a file, which goes into the pool, below a track and into a bus as track.add places tracks.
	const Json project = run(client, "project.get");
	Json output;
	for (const Json& bus : project.at("busses"))
		if (bus.at("direction") == "output")
			output = bus.at("id");
	const Json fromFile = run(client, "sampler.create",
		{{"path", session.file.u8string()}, {"parent", 0}, {"index", 0}, {"output", output}, {"start", 4800}});
	CHECK(fromFile.at("channel").at("sample") != session.clip);
	CHECK(fromFile.at("channel").at("output") == output);
	CHECK(instrumentParameter(fromFile.at("channel"), Sampler::Start) == 0.1);
	const Json withFile = run(client, "project.get");
	CHECK(withFile.at("tracks").at(0).at("id") == fromFile.at("track").at("id"));
	CHECK(withFile.at("clips").size() == project.at("clips").size() + 1);
	CHECK_THAT(reject(client, "sampler.create", {{"path", session.file.u8string()}, {"clip", session.clip}}),
		ContainsSubstring("one of event, clip and path"));
	CHECK(!run(client, "history.get").at("steps").empty());
	run(client, "history.undo"); // the clip and media file go with the track
	CHECK(run(client, "project.get").at("clips").size() == project.at("clips").size());

	// One undo step each.
	const size_t tracks = run(client, "project.get").at("tracks").size();
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("tracks").size() == tracks - 1);
}

TEST_CASE("sampler.create takes the track's MIDI input", "[integration]")
{
	// The Add Track dialog's Input Routing (reference manual p. 144): all MIDI inputs by default.
	Session session;
	Client& client = session.client;
	CHECK(run(client, "sampler.create").at("channel").at("midiInput") == "all");
	const Json none = run(client, "sampler.create", {{"midiInput", "none"}});
	CHECK(none.at("channel").at("midiInput") == "none");
	const auto channel = none.at("channel").at("id");
	const Json project = run(client, "project.get");
	for (const Json& each : project.at("channels"))
		if (each.at("id") == channel)
			CHECK(each.at("midiInput") == "none");
	CHECK(run(client, "sampler.create", {{"midiInput", "chordPads"}}).at("channel").at("midiInput") == "chordPads");
	// A single MIDI input port, as channel.set takes it (p. 348, #2182).
	CHECK(run(client, "sampler.create", {{"midiInput", "dummy/in/Keys"}}).at("channel").at("midiInput") ==
		"dummy/in/Keys");
	CHECK_THAT(reject(client, "sampler.create", {{"midiInput", "keys"}}), ContainsSubstring("midiInput"));
	// One undo step with the track.
	const size_t tracks = run(client, "project.get").at("tracks").size();
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("tracks").size() == tracks - 1);
}

TEST_CASE("sampler.load swaps the sample, resetting the settings unless they are kept", "[integration]")
{
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create");
	const auto track = created.at("track").at("id").get<ObjectId>();
	const auto channel = created.at("channel").at("id").get<ObjectId>();
	const auto setParameter = [&](uint32_t id, double value)
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", id}}}, {"value", value}});
	};
	setParameter(Sampler::Volume, -12.0);
	setParameter(Sampler::RootKey, 48.0);
	setParameter(Sampler::FadeIn, 0.1);
	setParameter(Sampler::Glide, 100.0);

	Json loaded = run(client, "sampler.load", {{"track", track}, {"clip", session.clip}, {"keepSettings", true}});
	CHECK(loaded.at("channel").at("sample") == session.clip);
	CHECK(instrumentParameter(loaded.at("channel"), Sampler::Volume) == -12.0);
	CHECK(instrumentParameter(loaded.at("channel"), Sampler::Glide) == 100.0);
	// The sample's own settings, its fades among them, are the new sample's (p. 715).
	CHECK(instrumentParameter(loaded.at("channel"), Sampler::RootKey) == -1.0);
	CHECK(instrumentParameter(loaded.at("channel"), Sampler::FadeIn) == -1.0);

	setParameter(Sampler::Volume, -12.0);
	loaded = run(client, "sampler.load", {{"track", track}, {"clip", session.clip}, {"end", 24000}});
	CHECK(instrumentParameter(loaded.at("channel"), Sampler::Volume) == -1.0);
	CHECK(instrumentParameter(loaded.at("channel"), Sampler::End) == 0.5);

	// A file goes into the pool first, in the same undo step.
	const size_t clips = run(client, "project.get").at("clips").size();
	loaded = run(client, "sampler.load", {{"track", track}, {"path", session.file.u8string()}});
	CHECK(loaded.at("channel").at("sample") != session.clip);
	CHECK(run(client, "project.get").at("clips").size() == clips + 1);
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("clips").size() == clips);
	CHECK_THAT(
		reject(client, "sampler.load", {{"track", track}, {"path", (session.folder.path() / "none.wav").u8string()}}),
		ContainsSubstring("none.wav"));

	const auto audio = run(client, "track.add", {{"type", "audio"}}).at("track").at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "sampler.load", {{"track", audio}, {"clip", session.clip}}),
		ContainsSubstring("no sampler track"));
	CHECK_THAT(reject(client, "sampler.load", {{"track", track}}), ContainsSubstring("one of event, clip and path"));

	// Another instrument drops the sample.
	run(client, "channel.set", {{"channel", channel}, {"instrument", "testSynth"}});
	const Json channels = run(client, "project.get").at("channels");
	for (const Json& item : channels)
		if (item.at("id") == channel)
			CHECK(item.at("sample") == 0);
}

TEST_CASE("a file that a sampler loads goes into the pool folder Sampler Tracks", "[integration]")
{
	// The pool lists the samples loaded into samplers in a folder of their own (reference manual p. 710, #1122).
	Session session;
	Client& client = session.client;
	const auto folderOf = [&](const Json& clipId)
	{
		const Json pool = run(client, "pool.get");
		for (const Json& clip : pool.at("clips"))
			if (clip.at("id") == clipId)
				for (const Json& folder : pool.at("folders"))
					if (folder.at("id") == clip.at("folder"))
						return folder;
		return Json();
	};
	const Json created = run(client, "sampler.create", {{"path", session.file.u8string()}});
	const Json folder = folderOf(created.at("channel").at("sample"));
	REQUIRE(folder.is_object());
	CHECK(folder.at("name") == "Sampler Tracks");
	CHECK(folder.at("parent") == 0);
	// A second file shares the folder; a clip of the pool stays where it is.
	const auto track = created.at("track").at("id");
	Json loaded = run(client, "sampler.load", {{"track", track}, {"path", session.file.u8string()}});
	CHECK(folderOf(loaded.at("channel").at("sample")) == folder);
	loaded = run(client, "sampler.load", {{"track", track}, {"clip", session.clip}});
	CHECK(folderOf(session.clip).is_null());
	// The folder comes and goes with the first file's undo step.
	run(client, "history.undo");
	run(client, "history.undo");
	run(client, "history.undo");
	CHECK(run(client, "pool.get").at("folders").empty());

	// A sampler track imported into another project brings its sample into that project's folder.
	run(client, "history.redo");
	const fs::path archive = session.folder.path() / "sampler.dawproject";
	run(client, "track.export", {{"tracks", {track}}, {"path", archive.u8string()}, {"copyMedia", false}});
	run(client, "project.new");
	run(client, "track.import", {{"path", archive.u8string()}});
	const Json channels = run(client, "project.get").at("channels");
	const auto sampler = std::find_if(
		channels.begin(), channels.end(), [](const Json& channel) { return channel.at("instrument") == "sampler"; });
	REQUIRE(sampler != channels.end());
	CHECK(folderOf(sampler->at("sample")).value("name", std::string()) == "Sampler Tracks");

	// A track preset loaded onto a sampler track of a new project, and the tracks of a preset added to one.
	const auto samplerFolder = [&]
	{
		const Json project = run(client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("instrument") == "sampler")
				return folderOf(channel.at("sample")).value("name", std::string());
		return std::string();
	};
	run(client, "project.new");
	const auto saved = run(client, "sampler.create", {{"path", session.file.u8string()}}).at("track").at("id");
	run(client, "track.savePreset", {{"tracks", Json::array({saved})}, {"name", "Sine"}});
	run(client, "project.new");
	const auto empty = run(client, "sampler.create").at("track").at("id");
	run(client, "track.loadPreset", {{"tracks", Json::array({empty})}, {"name", "Sine"}});
	CHECK(samplerFolder() == "Sampler Tracks");
	run(client, "project.new");
	run(client, "track.addFromPreset", {{"name", "Sine"}});
	CHECK(samplerFolder() == "Sampler Tracks");
}

TEST_CASE("sampler.normalize sets the sample gain so that the peak reaches the level", "[integration]")
{
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create", {{"clip", session.clip}});
	const auto track = created.at("track").at("id");
	const Json normalized = run(client, "sampler.normalize", {{"track", track}, {"level", -6.0}});
	// The sine's peak is just under 0.5 (-6 dBFS), near its start.
	CHECK_THAT(instrumentParameter(normalized.at("channel"), Sampler::Gain), WithinAbs(0.0, 0.1));
	const Json full = run(client, "sampler.normalize", {{"track", track}});
	CHECK_THAT(instrumentParameter(full.at("channel"), Sampler::Gain), WithinAbs(6.02, 0.1));

	// Reversed, Start and End count from the sample's end: Start 0.5 plays the loud first half, End 0.5 the second
	// half, about 13 dB quieter (the sine decays by exp(-1.5) in half a second).
	const auto channel = created.at("channel").at("id");
	const auto setParameter = [&](uint32_t id, double value)
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", id}}}, {"value", value}});
	};
	setParameter(Sampler::Reverse, 1.0);
	setParameter(Sampler::Start, 0.5);
	const Json reversed = run(client, "sampler.normalize", {{"track", track}});
	CHECK_THAT(instrumentParameter(reversed.at("channel"), Sampler::Gain), WithinAbs(6.02, 0.1));
	setParameter(Sampler::Start, 0.0);
	setParameter(Sampler::End, 0.5);
	const Json reversedEnd = run(client, "sampler.normalize", {{"track", track}});
	CHECK_THAT(instrumentParameter(reversedEnd.at("channel"), Sampler::Gain), WithinAbs(6.02 + 13.03, 0.2));

	const auto empty = run(client, "sampler.create").at("track").at("id");
	CHECK_THAT(reject(client, "sampler.normalize", {{"track", empty}}), ContainsSubstring("no sample"));

	// A missing file isn't silent.
	fs::remove(session.file);
	CHECK_THAT(reject(client, "sampler.normalize", {{"track", track}}), ContainsSubstring("missing"));
}

TEST_CASE("sampler.switchSettings switches between the A and B settings, which the project keeps", "[integration]")
{
	// Switch between A/B Settings (reference manual p. 713, #1122).
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create", {{"clip", session.clip}});
	const auto track = created.at("track").at("id");
	const auto channel = created.at("channel").at("id");
	CHECK(created.at("channel").at("settingsB") == false);
	const auto setParameter = [&](uint32_t id, double value)
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", id}}}, {"value", value}});
	};
	const auto channelOf = [&](const Json& project)
	{
		for (const Json& item : project.at("channels"))
			if (item.at("id") == channel)
				return item;
		return Json();
	};
	setParameter(Sampler::Volume, -12.0);

	// B starts as a copy of A; each keeps its own changes.
	Json switched = run(client, "sampler.switchSettings", {{"track", track}});
	CHECK(switched.at("channel").at("settingsB") == true);
	CHECK(instrumentParameter(switched.at("channel"), Sampler::Volume) == -12.0);
	setParameter(Sampler::Volume, -6.0);
	switched = run(client, "sampler.switchSettings", {{"track", track}});
	CHECK(switched.at("channel").at("settingsB") == false);
	CHECK(instrumentParameter(switched.at("channel"), Sampler::Volume) == -12.0);
	switched = run(client, "sampler.switchSettings", {{"track", track}});
	CHECK(instrumentParameter(switched.at("channel"), Sampler::Volume) == -6.0);

	// One undo step each.
	run(client, "history.undo");
	Json now = channelOf(run(client, "project.get"));
	CHECK(now.at("settingsB") == false);
	CHECK(instrumentParameter(now, Sampler::Volume) == -12.0);
	run(client, "history.redo");

	// The project keeps both.
	const std::string path = (session.folder.path() / "ab.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.new");
	run(client, "project.load", {{"path", path}});
	now = channelOf(run(client, "project.get"));
	CHECK(now.at("settingsB") == true);
	CHECK(instrumentParameter(now, Sampler::Volume) == -6.0);
	switched = run(client, "sampler.switchSettings", {{"track", track}});
	CHECK(instrumentParameter(switched.at("channel"), Sampler::Volume) == -12.0);

	// Loading a sample sets the settings anew: A again, and B starts as a copy of it.
	setParameter(Sampler::Volume, -3.0);
	run(client, "sampler.switchSettings", {{"track", track}});
	Json loaded = run(client, "sampler.load", {{"track", track}, {"clip", session.clip}});
	CHECK(loaded.at("channel").at("settingsB") == false);
	CHECK(loaded.at("channel").at("otherParameters").is_null());
	// With Lock Parameter Settings both keep what isn't the sample's.
	setParameter(Sampler::RootKey, 48.0);
	run(client, "sampler.switchSettings", {{"track", track}});
	setParameter(Sampler::Volume, -9.0);
	loaded = run(client, "sampler.load", {{"track", track}, {"clip", session.clip}, {"keepSettings", true}});
	CHECK(loaded.at("channel").at("settingsB") == true);
	CHECK(instrumentParameter(loaded.at("channel"), Sampler::Volume) == -9.0);
	CHECK(instrumentParameter(loaded.at("channel"), Sampler::RootKey) == -1.0);
	switched = run(client, "sampler.switchSettings", {{"track", track}});
	CHECK(instrumentParameter(switched.at("channel"), Sampler::Volume) == -1.0);
	CHECK(instrumentParameter(switched.at("channel"), Sampler::RootKey) == -1.0);

	// Another instrument drops both.
	run(client, "channel.set", {{"channel", channel}, {"instrument", "testSynth"}});
	now = channelOf(run(client, "project.get"));
	CHECK(now.at("settingsB") == false);
	CHECK(now.at("otherParameters").is_null());
	CHECK_THAT(reject(client, "sampler.switchSettings", {{"track", track}}), ContainsSubstring("no sampler track"));
}

TEST_CASE("a sampler's envelope nodes and LFO settings are parameters, kept with its settings and the project",
	"[integration]")
{
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create", {{"clip", session.clip}});
	const auto track = created.at("track").at("id");
	const auto channel = created.at("channel").at("id");
	const auto setParameter = [&](uint32_t id, double value)
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", id}}}, {"value", value}});
	};
	const auto channelOf = [&](const Json& project)
	{
		for (const Json& item : project.at("channels"))
			if (item.at("id") == channel)
				return item;
		return Json();
	};

	// The nodes and the LFO settings are parameters like the others, set with parameter.set.
	setParameter(processors::envelopeNodeCount(processors::PitchEnvelope), 3.0);
	setParameter(processors::envelopeNodeTime(processors::PitchEnvelope, 2), 0.5);
	setParameter(processors::envelopeNodeLevel(processors::PitchEnvelope, 2), 0.7);
	setParameter(Sampler::lfoParameter(0, Sampler::LfoWaveform), 3.0);
	setParameter(Sampler::PitchLfoDepth, 6.0);
	Json now = channelOf(run(client, "project.get"));
	CHECK(instrumentParameter(now, processors::envelopeNodeCount(processors::PitchEnvelope)) == 3.0);
	CHECK(instrumentParameter(now, processors::envelopeNodeTime(processors::PitchEnvelope, 2)) == 0.5);
	CHECK(instrumentParameter(now, processors::envelopeNodeLevel(processors::PitchEnvelope, 2)) == 0.7);
	CHECK(instrumentParameter(now, Sampler::lfoParameter(0, Sampler::LfoWaveform)) == 3.0);

	// Switch between A/B Settings keeps them on both sides.
	run(client, "sampler.switchSettings", {{"track", track}});
	now = channelOf(run(client, "project.get"));
	CHECK(now.at("settingsB") == true);
	CHECK(instrumentParameter(now, processors::envelopeNodeTime(processors::PitchEnvelope, 2)) == 0.5);

	// The project keeps them.
	const std::string path = (session.folder.path() / "nodes.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.new");
	run(client, "project.load", {{"path", path}});
	now = channelOf(run(client, "project.get"));
	CHECK(instrumentParameter(now, processors::envelopeNodeCount(processors::PitchEnvelope)) == 3.0);
	CHECK(instrumentParameter(now, processors::envelopeNodeTime(processors::PitchEnvelope, 2)) == 0.5);
	CHECK(instrumentParameter(now, Sampler::lfoParameter(0, Sampler::LfoWaveform)) == 3.0);

	// They reach the instrument that plays: with the pitch envelope at full level and an amount of an octave,
	// a note at the root key plays the sample an octave up.
	setParameter(Sampler::PitchEnvAmount, 12.0);
	setParameter(processors::envelopeNodeCount(processors::PitchEnvelope), 2.0);
	setParameter(processors::envelopeNodeTime(processors::PitchEnvelope, 1), 0.0);
	setParameter(processors::envelopeNodeLevel(processors::PitchEnvelope, 1), 1.0);
	addNotes(client, track.get<ObjectId>(), {{60, 0, 1}});
	const gnubase::test::Audio bent = render(client, 9600);
	const gnubase::test::Audio sample = gnubase::test::readWav(session.file);
	for (size_t frame = 0; frame < 4800; frame += 97)
	{
		INFO("frame " << frame);
		CHECK_THAT(bent.samples[2 * frame], WithinAbs(sample.samples[2 * frame], 1e-6));
	}
}
TEST_CASE("a track preset saved while the sampler plays B gives B's settings as A", "[integration]")
{
	// A preset's settings are A, whichever preset command takes them (#1122).
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create", {{"clip", session.clip}});
	const auto track = created.at("track").at("id");
	const auto setVolume = [&](const Json& channel, double value)
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", Sampler::Volume}}},
				{"value", value}});
	};
	setVolume(created.at("channel").at("id"), -12.0);
	run(client, "sampler.switchSettings", {{"track", track}});
	setVolume(created.at("channel").at("id"), -6.0);
	run(client, "track.savePreset", {{"tracks", Json::array({track})}, {"name", "B"}});
	const auto samplers = [&]
	{
		std::vector<Json> found;
		const Json project = run(client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("instrument") == "sampler")
				found.push_back(channel);
		return found;
	};
	const auto checkA = [](const Json& channel)
	{
		CHECK(channel.at("settingsB") == false);
		CHECK(channel.at("otherParameters").is_null());
		CHECK(instrumentParameter(channel, Sampler::Volume) == -6.0);
	};

	// Loaded onto a sampler track that plays B.
	run(client, "project.new");
	const Json other = run(client, "sampler.create", {{"path", session.file.u8string()}});
	run(client, "sampler.switchSettings", {{"track", other.at("track").at("id")}});
	setVolume(other.at("channel").at("id"), -3.0);
	run(client, "track.loadPreset", {{"tracks", Json::array({other.at("track").at("id")})}, {"name", "B"}});
	std::vector<Json> channels = samplers();
	REQUIRE(channels.size() == 1);
	checkA(channels[0]);

	// Added as a track of its own.
	run(client, "project.new");
	run(client, "track.addFromPreset", {{"name", "B"}});
	channels = samplers();
	REQUIRE(channels.size() == 1);
	checkA(channels[0]);
}

TEST_CASE("sampler.zeroCrossings moves positions to where the sample crosses zero", "[integration]")
{
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create", {{"clip", session.clip}});
	const auto track = created.at("track").at("id");
	// The 220 Hz sine crosses zero every 48000 / 440 frames: frame 5040 (0.105) is nearest to the 46th crossing, at
	// 5018.2. 0.1 lies on the 44th and 0 on the first; the end goes to the last, the 439th at 47890.9.
	const auto snapped = [&]
	{
		return run(client, "sampler.zeroCrossings", {{"track", track}, {"positions", {0.105, 0.1, 0.0, 1.0}}})
			.at("positions")
			.get<std::vector<double>>();
	};
	std::vector<double> positions = snapped();
	REQUIRE(positions.size() == 4);
	CHECK_THAT(positions[0] * 48000.0, WithinAbs(5018.0, 1e-6));
	CHECK_THAT(positions[1] * 48000.0, WithinAbs(4800.0, 1e-6));
	CHECK(positions[2] == 0.0);
	CHECK_THAT(positions[3] * 48000.0, WithinAbs(47891.0, 1e-6));

	// Reversed, positions count from the sample's end: 0.105 is frame 42960, nearest to the 394th crossing at 42981.8.
	run(client, "parameter.set",
		{{"channel", created.at("channel").at("id")},
			{"target", {{"type", "instrument"}, {"parameter", Sampler::Reverse}}}, {"value", 1.0}});
	const size_t steps = run(client, "history.get").at("steps").size();
	positions = snapped();
	CHECK_THAT((1.0 - positions[0]) * 48000.0, WithinAbs(42982.0, 1e-6));
	CHECK(run(client, "history.get").at("steps").size() == steps); // a query: no undo step

	const auto empty = run(client, "sampler.create").at("track").at("id");
	CHECK_THAT(reject(client, "sampler.zeroCrossings", {{"track", empty}, {"positions", {0.5}}}),
		ContainsSubstring("no sample"));
}

TEST_CASE(
	"sampler.trim trims the sample to a range or its start and end, and reverts to the full sample", "[integration]")
{
	// Trim Sample and Revert to Full Sample (reference manual p. 715, #1122).
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create", {{"clip", session.clip}});
	const auto track = created.at("track").at("id");
	const auto channel = created.at("channel").at("id");
	const auto setParameter = [&](uint32_t id, double value)
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", id}}}, {"value", value}});
	};
	const auto check = [](const Json& changed, const std::map<uint32_t, double>& values)
	{
		for (const auto& [id, value] : values)
		{
			INFO("parameter " << id);
			CHECK_THAT(instrumentParameter(changed.at("channel"), id), WithinAbs(value, 1e-9));
		}
	};
	setParameter(Sampler::Start, 0.25);
	setParameter(Sampler::End, 0.75);
	setParameter(Sampler::LoopStart, 0.5);
	setParameter(Sampler::LoopEnd, 0.6);
	setParameter(Sampler::FadeIn, 0.1);
	const size_t steps = run(client, "history.get").at("steps").size();

	// To Start and End: the positions stay where they are in the file, the fade keeps its length.
	check(run(client, "sampler.trim", {{"track", track}}),
		{{processors::g_samplerTrimStart, 0.25}, {processors::g_samplerTrimEnd, 0.75}, {Sampler::Start, 0.0},
			{Sampler::End, 1.0}, {Sampler::LoopStart, 0.5}, {Sampler::LoopEnd, 0.7}, {Sampler::FadeIn, 0.2}});
	// To a range of the trimmed sample: its second half, the file's 0.5 to 0.75. Start goes to the new start.
	check(run(client, "sampler.trim", {{"track", track}, {"start", 0.5}, {"end", 1.0}}),
		{{processors::g_samplerTrimStart, 0.5}, {processors::g_samplerTrimEnd, 0.75}, {Sampler::Start, 0.0},
			{Sampler::End, 1.0}, {Sampler::LoopStart, 0.0}, {Sampler::LoopEnd, 0.4}, {Sampler::FadeIn, 0.4}});
	CHECK(run(client, "history.get").at("steps").size() == steps + 2);
	const auto channelNow = [&]
	{
		const Json project = run(client, "project.get");
		for (const Json& item : project.at("channels"))
			if (item.at("id") == channel)
				return Json{{"channel", item}};
		return Json();
	};
	run(client, "history.undo");
	check(channelNow(),
		{{processors::g_samplerTrimStart, 0.25}, {processors::g_samplerTrimEnd, 0.75}, {Sampler::LoopStart, 0.5},
			{Sampler::FadeIn, 0.2}});
	run(client, "history.redo");

	// Normalize Sample and Snap to Zero Crossing measure the trimmed sample: the file's quieter part from 0.5 on
	// (13 dB under the first half), and 0.105 of it is the file's frame 25260, nearest to the 232nd crossing at
	// 25309.1.
	setParameter(Sampler::End, 0.5);
	CHECK_THAT(instrumentParameter(run(client, "sampler.normalize", {{"track", track}}).at("channel"), Sampler::Gain),
		WithinAbs(6.02 + 13.03, 0.2));
	const std::vector<double> positions =
		run(client, "sampler.zeroCrossings", {{"track", track}, {"positions", {0.105}}})
			.at("positions")
			.get<std::vector<double>>();
	CHECK_THAT(24000.0 + (positions.at(0) * 12000.0), WithinAbs(25309.0, 1e-6));

	// Revert to Full Sample: the positions are the file's again.
	check(run(client, "sampler.trim", {{"track", track}, {"full", true}}),
		{{processors::g_samplerTrimStart, 0.0}, {processors::g_samplerTrimEnd, 1.0}, {Sampler::Start, 0.5},
			{Sampler::End, 0.625}, {Sampler::LoopStart, 0.5}, {Sampler::LoopEnd, 0.6}, {Sampler::FadeIn, 0.1}});

	// Reversed, the range counts from the sample's end: its last half from the end is the file's first half. Both
	// settings, A and B, play the trimmed sample.
	setParameter(Sampler::Reverse, 1.0);
	run(client, "sampler.switchSettings", {{"track", track}}); // B: a copy of A
	run(client, "sampler.switchSettings", {{"track", track}});
	run(client, "sampler.trim", {{"track", track}, {"start", 0.5}, {"end", 1.0}});
	check(run(client, "sampler.switchSettings", {{"track", track}}),
		{{processors::g_samplerTrimStart, 0.0}, {processors::g_samplerTrimEnd, 0.5}});

	// A new sample plays whole.
	check(run(client, "sampler.load", {{"track", track}, {"clip", session.clip}, {"keepSettings", true}}),
		{{processors::g_samplerTrimStart, -1.0}, {processors::g_samplerTrimEnd, -1.0}});

	CHECK_THAT(reject(client, "sampler.trim", {{"track", track}, {"start", 0.5}, {"end", 0.5}}),
		ContainsSubstring("start before end"));
	CHECK_THAT(
		reject(client, "sampler.trim", {{"track", track}, {"full", true}, {"start", 0.5}}), ContainsSubstring("full"));
	setParameter(Sampler::PlaybackMode, 1.0);
	CHECK_THAT(reject(client, "sampler.trim", {{"track", track}}), ContainsSubstring("Slice"));
	const auto empty = run(client, "sampler.create").at("track").at("id");
	CHECK_THAT(reject(client, "sampler.trim", {{"track", empty}}), ContainsSubstring("no sample"));
}

TEST_CASE("sampler.slicePhrase makes a MIDI part that plays the slices in their order", "[integration]")
{
	// Drag MIDI Phrase to Project (reference manual pp. 720, 735-736, #1122).
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create", {{"clip", session.clip}});
	const auto track = created.at("track").at("id");
	const auto channel = created.at("channel").at("id");
	const auto setParameter = [&](uint32_t id, double value)
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", id}}}, {"value", value}});
	};
	CHECK_THAT(reject(client, "sampler.slicePhrase", {{"track", track}}), ContainsSubstring("Slice"));
	setParameter(Sampler::PlaybackMode, 1.0);
	setParameter(Sampler::Slices, 4.0);
	setParameter(Sampler::Start, 0.25);
	setParameter(Sampler::RootKey, 48.0);

	// From Start to End, 0.75 s at the sample's rate: four slices of 0.1875 s, 3/8 of a quarter note at 120 BPM.
	const int64_t quarter = gnubase::time::g_ticksPerQuarter;
	const int64_t slice = 3 * quarter / 8;
	const int64_t bar = 4 * quarter;
	const size_t steps = run(client, "history.get").at("steps").size();
	const Json part = run(client, "sampler.slicePhrase", {{"track", track}, {"position", bar}}).at("part");
	CHECK(part.at("track") == track);
	CHECK(part.at("position") == bar);
	CHECK(part.at("length") == 4 * slice);
	const Json& notes = part.at("notes");
	REQUIRE(notes.size() == 4);
	for (size_t i = 0; i < notes.size(); ++i)
	{
		INFO("slice " << i);
		CHECK(notes[i].at("pitch") == 48 + static_cast<int>(i));
		CHECK(notes[i].at("position") == static_cast<int64_t>(i) * slice);
		CHECK(notes[i].at("length") == slice);
		CHECK(notes[i].at("velocity") == 1.0);
	}
	CHECK(run(client, "history.get").at("steps").size() == steps + 1); // one undo step
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("midiParts").empty());

	// On a MIDI track in linear time base the part's position and length are in samples: 2 s and 0.75 s at 48 kHz.
	const auto linear = run(client, "track.add", {{"type", "midi"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json inSamples =
		run(client, "sampler.slicePhrase", {{"track", track}, {"target", linear}, {"position", bar}}).at("part");
	CHECK(inSamples.at("track") == linear);
	CHECK(inSamples.at("position") == 96000);
	CHECK(inSamples.at("length") == 36000);
	run(client, "history.undo");

	// At the cursor, onto another track, at the tempo there: 60 BPM from the second bar, where a slice of 0.125 s is
	// 1/8 of a quarter note. The trimmed sample's slices are shares of what Trim Sample leaves.
	run(client, "project.set", {{"tempoTrackActive", true}});
	run(client, "tempo.add", {{"position", bar}, {"bpm", 60.0}, {"ramp", false}});
	run(client, "transport.locate", {{"position", 96000}}); // 2 s: the second bar
	const auto midi = run(client, "track.add", {{"type", "midi"}}).at("track").at("id");
	setParameter(Sampler::Start, 0.0);
	setParameter(processors::g_samplerTrimEnd, 0.5);
	const Json there = run(client, "sampler.slicePhrase", {{"track", track}, {"target", midi}}).at("part");
	CHECK(there.at("track") == midi);
	CHECK(there.at("position") == bar);
	CHECK(there.at("length") == quarter / 2); // 0.5 s
	CHECK(there.at("notes").at(3).at("position") == 3 * quarter / 8);

	// Slices above key 127 have no note.
	setParameter(Sampler::RootKey, 126.0);
	CHECK(run(client, "sampler.slicePhrase", {{"track", track}}).at("part").at("notes").size() == 2);

	const auto audio = run(client, "track.add", {{"type", "audio"}}).at("track").at("id");
	CHECK_THAT(reject(client, "sampler.slicePhrase", {{"track", track}, {"target", audio}}),
		ContainsSubstring("MIDI or instrument track"));
	CHECK_THAT(reject(client, "sampler.slicePhrase", {{"track", midi}}), ContainsSubstring("no sampler track"));
	const auto empty = run(client, "sampler.create").at("track").at("id");
	CHECK_THAT(reject(client, "sampler.slicePhrase", {{"track", empty}}), ContainsSubstring("no sample"));
}

TEST_CASE("sampler.slices sets grid and manual slicing, and the phrase follows them", "[integration]")
{
	// The slice modes (reference manual p. 720): a grid at the sample's tempo, and manual markers, which the phrase
	// follows (#1122).
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create", {{"clip", session.clip}});
	const auto track = created.at("track").at("id");
	const auto channel = created.at("channel").at("id");
	const auto setParameter = [&](uint32_t id, double value)
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", id}}}, {"value", value}});
	};
	const int64_t quarter = gnubase::time::g_ticksPerQuarter;
	const int64_t bar = 4 * quarter;
	setParameter(Sampler::PlaybackMode, 1.0);

	// A 1/16 grid at 120 BPM: 0.125 s each, so eight slices of the one-second sample, a quarter of a quarter note.
	const size_t steps = run(client, "history.get").at("steps").size();
	const Json grid =
		run(client, "sampler.slices", {{"track", track}, {"mode", "grid"}, {"tempo", 120.0}, {"grid", "1/16"}});
	CHECK(run(client, "history.get").at("steps").size() == steps + 1);
	CHECK(instrumentParameter(grid.at("channel"), Sampler::SliceMode) == 1.0);
	Json part = run(client, "sampler.slicePhrase", {{"track", track}, {"position", bar}}).at("part");
	REQUIRE(part.at("notes").size() == 8);
	for (int slice = 0; slice < 8; ++slice)
	{
		CHECK(part.at("notes").at(slice).at("pitch") == 60 + slice);
		CHECK(part.at("notes").at(slice).at("position") == slice * (quarter / 4));
		CHECK(part.at("notes").at(slice).at("length") == quarter / 4);
	}
	CHECK(part.at("length") == 2 * quarter); // 1 s
	run(client, "history.undo");

	// At 60 BPM the same note value is 0.25 s: four slices.
	run(client, "sampler.slices", {{"track", track}, {"tempo", 60.0}});
	part = run(client, "sampler.slicePhrase", {{"track", track}, {"position", bar}}).at("part");
	REQUIRE(part.at("notes").size() == 4);
	CHECK(part.at("notes").at(3).at("position") == 3 * (quarter / 2));
	CHECK(part.at("notes").at(3).at("length") == quarter / 2);
	run(client, "history.undo");

	// Manual markers, unsorted on the way in: two of them make three slices of 0.25 s, 0.5 s and 0.25 s at 120 BPM.
	const Json settings = run(
		client, "sampler.slices", {{"track", track}, {"mode", "manual"}, {"tempo", 120.0}, {"markers", {0.75, 0.25}}});
	CHECK(instrumentParameter(settings.at("channel"), processors::g_samplerSliceMarkerCount) == 2.0);
	CHECK(instrumentParameter(settings.at("channel"), processors::samplerSliceMarker(0)) == 0.25);
	CHECK(instrumentParameter(settings.at("channel"), processors::samplerSliceMarker(1)) == 0.75);
	part = run(client, "sampler.slicePhrase", {{"track", track}, {"position", bar}}).at("part");
	REQUIRE(part.at("notes").size() == 3);
	CHECK(part.at("notes").at(0).at("position") == 0);
	CHECK(part.at("notes").at(0).at("length") == quarter / 2);
	CHECK(part.at("notes").at(1).at("position") == quarter / 2);
	CHECK(part.at("notes").at(1).at("length") == quarter);
	CHECK(part.at("notes").at(2).at("position") == (quarter / 2) + quarter);
	CHECK(part.at("notes").at(2).at("length") == quarter / 2);
	run(client, "history.undo");

	// Trimming keeps the markers where they are in the file, within the new sample (in Normal playback mode, where
	// Trim Sample is available, p. 715).
	run(client, "sampler.slices", {{"track", track}, {"markers", {0.25, 0.75}}});
	setParameter(Sampler::PlaybackMode, 0.0);
	CHECK(
		instrumentParameter(run(client, "sampler.trim", {{"track", track}, {"start", 0.5}, {"end", 1.0}}).at("channel"),
			processors::samplerSliceMarker(1)) == 0.5);
	// Loading a sample goes back to none, also with the settings kept.
	CHECK(instrumentParameter(
			  run(client, "sampler.load", {{"track", track}, {"clip", session.clip}, {"keepSettings", true}})
				  .at("channel"),
			  processors::g_samplerSliceMarkerCount) == -1.0);

	// The command's checks.
	CHECK_THAT(reject(client, "sampler.slices", {{"track", track}}), ContainsSubstring("give"));
	CHECK_THAT(
		reject(client, "sampler.slices", {{"track", track}, {"mode", "bogus"}}), ContainsSubstring("must be one of"));
	CHECK_THAT(reject(client, "sampler.slices", {{"track", track}, {"slices", 129}}), ContainsSubstring("1 to 128"));
	CHECK_THAT(reject(client, "sampler.slices", {{"track", track}, {"tempo", 400.0}}), ContainsSubstring("10 to 300"));
	CHECK_THAT(
		reject(client, "sampler.slices", {{"track", track}, {"grid", "1/64"}}), ContainsSubstring("must be one of"));
	CHECK_THAT(reject(client, "sampler.slices", {{"track", track}, {"markers", {1.5}}}), ContainsSubstring("0 to 1"));
}

TEST_CASE("a track preset with another instrument takes the sampler's sample away", "[integration]")
{
	const gnubase::test::TempDir settings;
	Engine engine(gnubase::audio::makeBackends(), settings.path() / "settings");
	Client client(engine);
	const auto synth = run(client, "track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	run(client, "track.savePreset", {{"tracks", Json::array({synth.at("track").at("id")})}, {"name", "Synth"}});
	gnubase::test::Audio audio;
	audio.samples.assign(480, 0.5f);
	gnubase::test::writeWav(settings.path() / "dc.wav", audio);
	const Json media = run(client, "media.add", {{"path", (settings.path() / "dc.wav").u8string()}});
	const auto clip = run(client, "clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id");
	const Json sampler = run(client, "sampler.create", {{"clip", clip}});
	CHECK(run(client, "pool.get").at("clips").at(0).at("used") == 1);
	run(client, "track.loadPreset", {{"tracks", Json::array({sampler.at("track").at("id")})}, {"name", "Synth"}});
	const Json project = run(client, "project.get");
	for (const Json& item : project.at("channels"))
		if (item.at("id") == sampler.at("channel").at("id"))
		{
			CHECK(item.at("instrument") == "testSynth");
			CHECK(item.at("sample") == 0);
		}
	CHECK(run(client, "pool.get").at("clips").at(0).at("used") == 0);
}

TEST_CASE("a sampler's track preset brings its sample, embedded in the preset, into the pool once", "[integration]")
{
	const gnubase::test::TempDir settings;
	Engine engine(gnubase::audio::makeBackends(), settings.path() / "settings");
	Client client(engine);
	gnubase::test::Audio audio;
	audio.samples.assign(480, 0.5f);
	const fs::path file = settings.path() / "dc.wav";
	gnubase::test::writeWav(file, audio);
	const Json media = run(client, "media.add", {{"path", file.u8string()}});
	const auto clip = run(client, "clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id");
	const Json sampler = run(client, "sampler.create", {{"clip", clip}});
	run(client, "track.savePreset", {{"tracks", Json::array({sampler.at("track").at("id")})}, {"name", "DC"}});

	// The preset has the file in it: it loads after the file is gone.
	run(client, "project.new");
	fs::remove(file);
	const Json empty = run(client, "sampler.create");
	const auto synth = run(client, "track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const auto loadOnto = [&](const Json& track)
	{
		run(client, "track.loadPreset", {{"tracks", Json::array({track.at("track").at("id")})}, {"name", "DC"}});
		const Json project = run(client, "project.get");
		Json sample;
		for (const Json& item : project.at("channels"))
			if (item.at("id") == track.at("channel").at("id"))
				sample = item.at("sample");
		REQUIRE(project.at("clips").size() == 1); // the same clip again, not a copy
		const Json& loaded = project.at("clips").at(0);
		CHECK(sample == loaded.at("id"));
		REQUIRE(project.at("media").size() == 1);
		const fs::path extracted = fs::u8path(project.at("media").at(0).at("path").get<std::string>());
		CHECK(extracted != file);
		CHECK(fs::is_regular_file(extracted));
		return extracted;
	};
	const fs::path extracted = loadOnto(empty);

	// Loading it again leaves the extracted file alone, also while a reader has it open, which reads all of it.
	const fs::file_time_type written = fs::last_write_time(extracted) - std::chrono::hours(1);
	fs::last_write_time(extracted, written);
	const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(extracted.u8string());
	CHECK(loadOnto(empty) == extracted);
	CHECK(loadOnto(synth) == extracted);
	// Compared outside CHECK: libc++'s file clock counts in __int128, which Catch2 can't print.
	const bool untouched = fs::last_write_time(extracted) == written;
	CHECK(untouched);
	std::vector<float> samples(static_cast<size_t>(1000 * reader->info().channels));
	CHECK(reader->read(samples.data(), 1000) == 480);
}

TEST_CASE("a track preset shares the project's file, keeps the files it extracted before and refers to a missing one",
	"[integration]")
{
	const gnubase::test::TempDir settings;
	Engine engine(gnubase::audio::makeBackends(), settings.path() / "settings");
	Client client(engine);
	const auto clipOf = [&](const fs::path& file, float value, size_t frames)
	{
		gnubase::test::Audio audio;
		audio.samples.assign(frames, value);
		fs::create_directories(file.parent_path());
		gnubase::test::writeWav(file, audio);
		const Json media = run(client, "media.add", {{"path", file.u8string()}});
		return run(client, "clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id");
	};
	const auto save = [&](const Json& sampler, const std::string& name)
	{
		return run(
			client, "track.savePreset", {{"tracks", Json::array({sampler.at("track").at("id")})}, {"name", name}});
	};
	// Loads the preset onto a new sampler track and returns the media file it plays.
	const auto load = [&](const std::string& name)
	{
		const Json sampler = run(client, "sampler.create");
		run(client, "track.loadPreset", {{"tracks", Json::array({sampler.at("track").at("id")})}, {"name", name}});
		const Json project = run(client, "project.get");
		Json clip;
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == sampler.at("channel").at("id"))
				clip = channel.at("sample");
		for (const Json& item : project.at("clips"))
			if (item.at("id") == clip)
				for (const Json& media : project.at("media"))
					if (media.at("id") == item.at("media"))
						return media;
		return Json(); // the sampler plays no media file: at("path") throws
	};

	// Loaded in the project it was saved in, the preset plays the project's file and clip: the pool stays as it is.
	const fs::path first = settings.path() / "a" / "dc.wav";
	save(run(client, "sampler.create", {{"clip", clipOf(first, 0.5f, 480)}}), "DC");
	CHECK(fs::equivalent(fs::u8path(load("DC").at("path").get<std::string>()), first));
	CHECK(run(client, "project.get").at("clips").size() == 1);
	CHECK(run(client, "project.get").at("media").size() == 1);

	// Saved again with another file of the same name, it leaves the file that it extracted before, which a project
	// may play, as it is, and extracts the new one beside it.
	run(client, "project.new");
	const fs::path earlier = fs::u8path(load("DC").at("path").get<std::string>());
	CHECK(!fs::equivalent(earlier, first));
	run(client, "project.new");
	save(run(client, "sampler.create", {{"clip", clipOf(settings.path() / "b" / "dc.wav", 0.25f, 960)}}), "DC");
	run(client, "project.new");
	const Json later = load("DC");
	CHECK(later.at("length") == 960);
	CHECK(!fs::equivalent(fs::u8path(later.at("path").get<std::string>()), earlier));
	CHECK(AudioFileReader::open(earlier.u8string())->info().frames == 480);
	// Loaded again, it plays the file it extracted the last time.
	run(client, "project.new");
	CHECK(fs::equivalent(
		fs::u8path(load("DC").at("path").get<std::string>()), fs::u8path(later.at("path").get<std::string>())));

	// A sample whose file is missing doesn't keep the track from being saved: the preset refers to the file where it
	// was, and the result lists it (#1736).
	run(client, "project.new");
	const fs::path gone = fs::absolute(settings.path() / "c" / "gone.wav").lexically_normal();
	const Json missing = run(client, "sampler.create", {{"clip", clipOf(gone, 0.5f, 480)}});
	fs::remove(gone);
	const Json saved = save(missing, "Gone");
	REQUIRE(saved.at("missing").size() == 1);
	CHECK(fs::u8path(saved.at("missing")[0].get<std::string>()) == gone);
	run(client, "project.new");
	CHECK(fs::u8path(load("Gone").at("path").get<std::string>()) == gone);
}

TEST_CASE(
	"a sampler track's clip counts as used in the pool, and the sample is saved with the project", "[integration]")
{
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create", {{"clip", session.clip}, {"start", 4800}});
	const Json pool = run(client, "pool.get");
	CHECK(pool.at("clips").at(0).at("used") == 1);
	CHECK(run(client, "pool.removeUnused").at("clips").empty());

	const std::string path = (session.folder.path() / "sampler.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.new");
	run(client, "project.load", {{"path", path}});
	const auto channel = created.at("channel").at("id");
	const Json loaded = run(client, "project.get");
	for (const Json& item : loaded.at("channels"))
		if (item.at("id") == channel)
		{
			CHECK(item.at("sample") == session.clip);
			CHECK(instrumentParameter(item, Sampler::Start) == 0.1);
		}
}

TEST_CASE("a sampler's clip can't be removed, and a missing one leaves the sampler empty", "[integration]")
{
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create", {{"clip", session.clip}});
	const auto track = created.at("track").at("id");
	CHECK_THAT(reject(client, "clip.remove", {{"clip", session.clip}}), ContainsSubstring("sampler track"));

	fs::remove(session.file);
	const Json removed = run(client, "media.removeMissing");
	CHECK(removed.at("clips") == Json::array({session.clip}));
	const Json project = run(client, "project.get");
	for (const Json& item : project.at("channels"))
		if (item.at("id") == created.at("channel").at("id"))
			CHECK(item.at("sample") == 0);
	CHECK_THAT(reject(client, "sampler.normalize", {{"track", track}}), ContainsSubstring("no sample"));
	run(client, "history.undo");
	CHECK(run(client, "pool.get").at("clips").at(0).at("used") == 1);
}

TEST_CASE("track.export and track.import take a sampler track's sample along", "[integration]")
{
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create", {{"clip", session.clip}, {"start", 4800}});
	const fs::path archive = session.folder.path() / "sampler.dawproject";
	run(client, "track.export",
		{{"tracks", {created.at("track").at("id")}}, {"path", archive.u8string()}, {"copyMedia", false}});
	const std::string project = (session.folder.path() / "project.dawproject").u8string();
	run(client, "project.save", {{"path", project}});

	// Into a project whose own clips have other ids.
	for (const std::string& path : {archive.u8string(), project})
	{
		INFO(path);
		run(client, "project.new");
		gnubase::test::Audio other;
		other.samples.assign(480, 0.0f);
		const fs::path silent = session.folder.path() / "other.wav";
		gnubase::test::writeWav(silent, other);
		const Json media = run(client, "media.add", {{"path", silent.u8string()}});
		const auto mine = run(client, "clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id");
		run(client, "track.import", {{"path", path}});
		const Json loaded = run(client, "project.get");
		const auto channel = std::find_if(loaded.at("channels").begin(), loaded.at("channels").end(),
			[](const Json& item) { return item.at("instrument") == "sampler"; });
		REQUIRE(channel != loaded.at("channels").end());
		CHECK(channel->at("sample") != mine);
		CHECK(instrumentParameter(*channel, Sampler::Start) == 0.1);
		// The sampler's clip plays the sine, a second long.
		int64_t frames = 0;
		for (const Json& clip : loaded.at("clips"))
			if (clip.at("id") == channel->at("sample"))
				for (const Json& file : loaded.at("media"))
					if (file.at("id") == clip.at("media"))
						frames = file.at("length").get<int64_t>();
		CHECK(frames == 48000);
	}
}

TEST_CASE("a sampler track renders its sample from MIDI notes, and swaps it while playing", "[integration]")
{
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create", {{"clip", session.clip}});
	const auto track = created.at("track").at("id").get<ObjectId>();
	const auto channel = created.at("channel").at("id").get<ObjectId>();
	const auto setParameter = [&](uint32_t id, double value)
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", id}}}, {"value", value}});
	};

	// At the root key the sample plays as it is, from the note's start.
	addNotes(client, track, {{60, 0, 1}});
	const gnubase::test::Audio original = render(client, 9600);
	const gnubase::test::Audio sample = gnubase::test::readWav(session.file);
	for (size_t frame = 0; frame < 9600; frame += 97)
	{
		INFO("frame " << frame);
		CHECK_THAT(original.samples[2 * frame], WithinAbs(sample.samples[frame], 1e-6));
		CHECK(original.samples[(2 * frame) + 1] == original.samples[2 * frame]);
	}

	// A phrase with a looped, filtered and panned sample, then a fifth and an octave up.
	setParameter(Sampler::LoopMode, 1.0);
	setParameter(Sampler::LoopStart, 0.1);
	setParameter(Sampler::LoopEnd, 0.2);
	setParameter(Sampler::FilterOn, 1.0);
	setParameter(Sampler::Cutoff, 1500.0);
	setParameter(Sampler::Resonance, 40.0);
	setParameter(Sampler::Attack, 20.0);
	setParameter(Sampler::Release, 100.0);
	setParameter(Sampler::Pan, -0.3);
	addNotes(client, track, {{67, 2, 1}, {72, 3, 2}});
	const gnubase::test::Audio phrase = render(client, int64_t{2} * 48000);
	const gnubase::test::AudioDiff diff = gnubase::test::compareWithGolden("sampler-track-phrase", phrase, 1e-5f);
	INFO(diff.report);
	CHECK(diff.equal);

	// Loading another sample swaps it in the instrument that plays: silence here.
	gnubase::test::Audio silence;
	silence.samples.assign(4800, 0.0f);
	const fs::path silent = session.folder.path() / "silence.wav";
	gnubase::test::writeWav(silent, silence);
	const Json media = run(client, "media.add", {{"path", silent.u8string()}});
	const Json clip = run(client, "clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id");
	run(client, "sampler.load", {{"track", track}, {"clip", clip}});
	const gnubase::test::Audio swapped = render(client, 4800);
	CHECK(std::all_of(swapped.samples.begin(), swapped.samples.end(), [](float value) { return value == 0.0f; }));
	run(client, "history.undo");
	CHECK(render(client, 4800).samples == std::vector<float>(phrase.samples.begin(), phrase.samples.begin() + 9600));
}

TEST_CASE("a warped sampler track fills its sample's beats at the project's tempo", "[integration]")
{
	// Reference manual p. 718: with Warp and Sync the sample plays at the project tempo. A 1 s sample at 120 BPM is 2
	// beats; at 60 BPM those 2 beats are 2 s, so the sample plays twice as long at the same pitch.
	Session session;
	Client& client = session.client;
	gnubase::test::Audio tone;
	tone.channels = 1;
	for (int i = 0; i < 48000; ++i)
		tone.samples.push_back(static_cast<float>(0.5 * std::sin(2.0 * g_pi * 440.0 * i / g_sampleRate)));
	const fs::path file = session.folder.path() / "tone.wav";
	gnubase::test::writeWav(file, tone);
	const Json media = run(client, "media.add", {{"path", file.u8string()}});
	const auto clip = run(client, "clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id");
	const Json created = run(client, "sampler.create", {{"clip", clip}});
	const auto track = created.at("track").at("id").get<ObjectId>();
	run(client, "sampler.warp", {{"track", track}, {"warp", true}, {"sync", true}, {"tempo", 120.0}});
	run(client, "project.set", {{"tempo", 60.0}});
	addNotes(client, track, {{60, 0, 2}}); // two quarters: 2 s at 60 BPM

	const gnubase::test::Audio rendered = render(client, 120000);
	const auto peak = [&rendered](size_t from, size_t frames)
	{
		double highest = 0.0;
		for (size_t i = from; i < from + frames && i < rendered.frames(); ++i)
			highest = std::max(highest, std::abs(static_cast<double>(rendered.samples[2 * i])));
		return highest;
	};
	CHECK(peak(4800, 4800) > 0.2);    // still sounding after the sample's 1 s at 120 BPM would have ended
	CHECK(peak(90000, 4800) > 0.2);   // through the second second
	CHECK(peak(100000, 4800) == 0.0); // silence after the two beats at 60 BPM
	// The pitch is the sample's: 440 Hz crosses zero twice a period, over the first second.
	int crossings = 0;
	for (size_t i = 1; i < 48000; ++i)
		crossings += (rendered.samples[2 * (i - 1)] < 0.0f) != (rendered.samples[2 * i] < 0.0f) ? 1 : 0;
	CHECK(std::abs(crossings - 880) <= 40);
}

TEST_CASE("sampler.slicePhrase follows the warped sample's tempo", "[integration]")
{
	// A warped sample plays longer or shorter than its file, so its slices and the phrase at that tempo do too.
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create", {{"clip", session.clip}});
	const auto track = created.at("track").at("id");
	const auto channel = created.at("channel").at("id");
	const auto setParameter = [&](uint32_t id, double value)
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", id}}}, {"value", value}});
	};
	setParameter(Sampler::PlaybackMode, 1.0);
	setParameter(Sampler::Slices, 4.0);
	run(client, "sampler.warp", {{"track", track}, {"warp", true}, {"sync", true}, {"tempo", 120.0}});
	run(client, "project.set", {{"tempo", 60.0}});
	// The 1 s sample is 2 beats at 120 BPM and 2 beats at 60 BPM, but 2 s long: four slices of half a quarter each.
	const Json part = run(client, "sampler.slicePhrase", {{"track", track}, {"position", 0}}).at("part");
	CHECK(part.at("length") == 2 * gnubase::time::g_ticksPerQuarter);
	CHECK(part.at("notes").size() == 4);
	run(client, "sampler.warp", {{"track", track}, {"warp", false}});
	const Json plain = run(client, "sampler.slicePhrase", {{"track", track}, {"position", 0}}).at("part");
	CHECK(plain.at("length") == gnubase::time::g_ticksPerQuarter); // one quarter at 60 BPM
}

TEST_CASE("sampler.warp sets the warp settings, which save with the project and undo in one step", "[integration]")
{
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create", {{"clip", session.clip}});
	const auto track = created.at("track").at("id");
	const auto channel = created.at("channel").at("id");
	const auto channelNow = [&]()
	{
		const Json project = run(client, "project.get");
		for (const Json& item : project.at("channels"))
			if (item.at("id") == channel)
				return item;
		return Json();
	};
	const Json warped = run(client, "sampler.warp",
		{{"track", track}, {"warp", true}, {"sync", true}, {"tempo", 90.0}, {"speed", 50.0}, {"mode", "spectralVocal"},
			{"formant", -3.5}});
	CHECK(instrumentParameter(warped.at("channel"), Sampler::WarpMode) == 4.0);
	CHECK(instrumentParameter(warped.at("channel"), Sampler::WarpFormant) == -3.5);
	CHECK(instrumentParameter(warped.at("channel"), Sampler::Warp) == 1.0);
	CHECK(instrumentParameter(warped.at("channel"), Sampler::WarpSync) == 1.0);
	CHECK(instrumentParameter(warped.at("channel"), Sampler::WarpTempo) == 90.0);
	CHECK(instrumentParameter(warped.at("channel"), Sampler::WarpSpeed) == 50.0);

	// One undo step for the settings that were set together.
	run(client, "history.undo");
	Json now = channelNow();
	CHECK(instrumentParameter(now, Sampler::Warp) == -1.0); // not set: the parameter's default
	run(client, "history.redo");

	// The project keeps them.
	const std::string path = (session.folder.path() / "warp.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.new");
	run(client, "project.load", {{"path", path}});
	now = channelNow();
	CHECK(instrumentParameter(now, Sampler::Warp) == 1.0);
	CHECK(instrumentParameter(now, Sampler::WarpSync) == 1.0);
	CHECK(instrumentParameter(now, Sampler::WarpTempo) == 90.0);
	CHECK(instrumentParameter(now, Sampler::WarpSpeed) == 50.0);
	CHECK(instrumentParameter(now, Sampler::WarpMode) == 4.0);
	CHECK(instrumentParameter(now, Sampler::WarpFormant) == -3.5);

	CHECK_THAT(reject(client, "sampler.warp", {{"track", track}, {"tempo", 400.0}}), ContainsSubstring("10 to 300"));
	CHECK_THAT(reject(client, "sampler.warp", {{"track", track}, {"speed", 5.0}}), ContainsSubstring("12.5 to 400"));
	CHECK_THAT(
		reject(client, "sampler.warp", {{"track", track}, {"mode", "bogus"}}), ContainsSubstring("must be one of"));
	CHECK_THAT(reject(client, "sampler.warp", {{"track", track}, {"formant", 30.0}}), ContainsSubstring("-24 to 24"));
	CHECK_THAT(reject(client, "sampler.warp", {{"track", track}}),
		ContainsSubstring("give warp, sync, tempo, speed, mode or formant"));
}

namespace
{
	// A second of silence with a burst (a 2 kHz sine that decays in 5 ms) at each of the seconds given, as loud as its
	// amplitude, written to file, which goes into the project as a clip.
	ObjectId burstClip(Client& client, const fs::path& file, const std::vector<std::pair<double, double>>& bursts)
	{
		gnubase::test::Audio audio;
		audio.channels = 1;
		audio.samples.assign(48000, 0.0f);
		for (const auto& [at, amplitude] : bursts)
			for (int i = 0; i < 960; ++i)
			{
				const double time = i / g_sampleRate;
				audio.samples[static_cast<size_t>(at * g_sampleRate) + static_cast<size_t>(i)] =
					static_cast<float>(amplitude * std::sin(2.0 * g_pi * 2000.0 * time) * std::exp(-time / 0.005));
			}
		gnubase::test::writeWav(file, audio);
		const Json media = run(client, "media.add", {{"path", file.u8string()}});
		return run(client, "clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id").get<ObjectId>();
	}

	std::vector<double> sliceMarkers(const Json& channel)
	{
		std::vector<double> markers;
		const int count = static_cast<int>(instrumentParameter(channel, processors::g_samplerSliceMarkerCount));
		markers.reserve(static_cast<size_t>(std::max(count, 0)));
		for (int index = 0; index < count; ++index)
			markers.push_back(instrumentParameter(channel, processors::samplerSliceMarker(index)));
		return markers;
	}

	bool markersAt(const std::vector<double>& markers, const std::vector<double>& expected)
	{
		if (markers.size() != expected.size())
			return false;
		for (size_t i = 0; i < markers.size(); ++i)
			if (std::abs(markers[i] - expected[i]) > 0.01)
				return false;
		return true;
	}
}

TEST_CASE("sampler.slices finds the slice markers at the sample's transients", "[integration]")
{
	// Reference manual p. 720 (#1122): Transient mode puts the markers where transients above the Threshold are, at
	// least Min length apart; Transient + Grid only those near the grid, within Grid catch.
	Session session;
	Client& client = session.client;
	// Bursts at 0.1 s, 0.16 s and 0.35 s, loud, and one at 0.6 s at -26 dBFS.
	const ObjectId clip =
		burstClip(client, session.folder.path() / "bursts.wav", {{0.1, 0.8}, {0.16, 0.9}, {0.35, 0.8}, {0.6, 0.05}});
	const Json created = run(client, "sampler.create", {{"clip", clip}});
	const auto track = created.at("track").at("id");
	const auto markers = [&](Json parameters)
	{
		parameters["track"] = track;
		return sliceMarkers(run(client, "sampler.slices", parameters).at("channel"));
	};

	// The default Threshold of -40 dBFS takes all four, and so does the default Min length of 50 ms. It is one undo
	// step.
	const size_t steps = run(client, "history.get").at("steps").size();
	const Json found = run(client, "sampler.slices", {{"track", track}, {"mode", "transient"}});
	CHECK(run(client, "history.get").at("steps").size() == steps + 1);
	CHECK(instrumentParameter(found.at("channel"), Sampler::SliceMode) == 3.0);
	CHECK(markersAt(sliceMarkers(found.at("channel")), {0.1, 0.16, 0.35, 0.6}));
	run(client, "history.undo");
	const Json project = run(client, "project.get");
	for (const Json& item : project.at("channels"))
		if (item.at("id") == created.at("channel").at("id"))
			CHECK(sliceMarkers(item).empty());
	run(client, "history.redo");

	// A higher Threshold leaves the quiet one out, a longer Min length the one 60 ms after the first.
	CHECK(markersAt(markers({{"threshold", -20.0}}), {0.1, 0.16, 0.35}));
	CHECK(markersAt(markers({{"threshold", -40.0}, {"minLength", 100.0}}), {0.1, 0.35, 0.6}));
	CHECK(markersAt(markers({{"minLength", 50.0}}), {0.1, 0.16, 0.35, 0.6}));

	// Transient + Grid at 120 BPM with a quarter-note grid, lines every 0.5 s: within 25% of a quarter, 0.125 s, are
	// the bursts at 0.1 s and 0.6 s, and within 40% the ones at 0.16 s and 0.35 s too.
	CHECK(markersAt(markers({{"mode", "transientGrid"}, {"tempo", 120.0}, {"grid", "1/4"}}), {0.1, 0.6}));
	CHECK(markersAt(markers({{"gridCatch", 40.0}}), {0.1, 0.16, 0.35, 0.6}));

	// Only between Start and End, counted from the sample's end while Reverse is on.
	const auto channel = created.at("channel").at("id");
	const auto setParameter = [&](uint32_t id, double value)
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", id}}}, {"value", value}});
	};
	run(client, "sampler.slices", {{"track", track}, {"mode", "transient"}});
	setParameter(Sampler::End, 0.5);
	CHECK(markersAt(markers({{"detect", true}}), {0.1, 0.16, 0.35}));
	setParameter(Sampler::End, 1.0);
	setParameter(Sampler::Reverse, 1.0);
	CHECK(markersAt(markers({{"detect", true}}), {0.4, 0.65, 0.84, 0.9}));
	setParameter(Sampler::Reverse, 0.0);

	// The phrase follows: a note per slice, one more than the markers.
	setParameter(Sampler::PlaybackMode, 1.0);
	CHECK(markers({{"detect", true}}).size() == 4);
	CHECK(run(client, "sampler.slicePhrase", {{"track", track}}).at("part").at("notes").size() == 5);

	// Markers given in a transient mode are the user's: they stay, and replace the transients.
	CHECK(markersAt(markers({{"markers", {0.2}}}), {0.2}));
	CHECK(instrumentParameter(run(client, "sampler.slices", {{"track", track}, {"slices", 8}}).at("channel"),
			  Sampler::SliceMode) == 3.0);

	// The command's checks.
	CHECK_THAT(
		reject(client, "sampler.slices", {{"track", track}, {"mode", "bogus"}}), ContainsSubstring("must be one of"));
	CHECK_THAT(reject(client, "sampler.slices", {{"track", track}, {"threshold", 3.0}}), ContainsSubstring("-60 to 0"));
	CHECK_THAT(
		reject(client, "sampler.slices", {{"track", track}, {"minLength", 5.0}}), ContainsSubstring("20 to 2000"));
	CHECK_THAT(
		reject(client, "sampler.slices", {{"track", track}, {"gridCatch", 101.0}}), ContainsSubstring("0 to 100"));
	const auto empty = run(client, "sampler.create").at("track").at("id");
	CHECK_THAT(
		reject(client, "sampler.slices", {{"track", empty}, {"mode", "transient"}}), ContainsSubstring("no sample"));
}

TEST_CASE("sampler.load with keepSettings finds the new sample's transients in a transient slice mode", "[integration]")
{
	// Reference manual p. 720 (#1122): slice playback slices the sample automatically, so the loaded sample's markers
	// are where its bursts are, in A and in B.
	Session session;
	Client& client = session.client;
	const ObjectId first = burstClip(client, session.folder.path() / "first.wav", {{0.1, 0.8}, {0.35, 0.8}});
	const auto track = run(client, "sampler.create", {{"clip", first}}).at("track").at("id");
	run(client, "sampler.slices", {{"track", track}, {"mode", "transient"}});
	run(client, "sampler.switchSettings", {{"track", track}}); // B, a copy of A

	const ObjectId second =
		burstClip(client, session.folder.path() / "second.wav", {{0.2, 0.8}, {0.5, 0.8}, {0.7, 0.8}});
	const auto load = [&](bool keep)
	{ return run(client, "sampler.load", {{"track", track}, {"clip", second}, {"keepSettings", keep}}).at("channel"); };
	const Json kept = load(true);
	CHECK(instrumentParameter(kept, Sampler::SliceMode) == 3.0);
	CHECK(markersAt(sliceMarkers(kept), {0.2, 0.5, 0.7})); // B
	const Json a = run(client, "sampler.switchSettings", {{"track", track}}).at("channel");
	CHECK(markersAt(sliceMarkers(a), {0.2, 0.5, 0.7}));

	// Without keepSettings the settings are the defaults: Equal slicing, no markers.
	const Json reset = load(false);
	CHECK(instrumentParameter(reset, Sampler::SliceMode) == -1.0); // unset: Equal
	CHECK(sliceMarkers(reset).empty());
}

namespace
{
	// Reads the samplers' samples as the engine does, but holds the read of one file back until release.
	class HeldRead
	{
	public:
		HeldRead(Engine& engine, const fs::path& file) : m_state(std::make_shared<State>())
		{
			m_state->file = file.filename();
			engine.setSampleReader(
				[state = m_state](const std::string& path)
				{
					if (fs::u8path(path).filename() == state->file)
					{
						std::unique_lock lock(state->mutex);
						state->reading = true;
						state->wake.notify_all();
						state->wake.wait(lock, [&state] { return state->open; });
					}
					std::shared_ptr<const processors::Sample> sample = processors::sharedSample(path);
					const std::scoped_lock lock(state->mutex);
					state->reads.push_back(fs::u8path(path).filename());
					return sample;
				});
		}
		~HeldRead() { release(); } // so that the engine's loader can stop
		HeldRead(const HeldRead&) = delete;
		HeldRead& operator=(const HeldRead&) = delete;
		HeldRead(HeldRead&&) = delete;
		HeldRead& operator=(HeldRead&&) = delete;

		// Whether the file is being read, waiting for it at most 30 s.
		bool reading()
		{
			std::unique_lock lock(m_state->mutex);
			return m_state->wake.wait_for(lock, std::chrono::seconds(30), [this] { return m_state->reading; });
		}

		// The names of the files read so far, in order.
		std::vector<fs::path> reads()
		{
			const std::scoped_lock lock(m_state->mutex);
			return m_state->reads;
		}

		void release()
		{
			{
				const std::scoped_lock lock(m_state->mutex);
				m_state->open = true;
			}
			m_state->wake.notify_all();
		}

	private:
		struct State
		{
			fs::path file;
			std::mutex mutex;
			std::condition_variable wake;
			bool reading = false;
			bool open = false;
			std::vector<fs::path> reads;
		};
		std::shared_ptr<State> m_state;
	};

	// Stretches the samplers' warped samples as the engine does, but holds the stretch back until released, at most
	// 10 s, so that a command that waited for it would show.
	class HeldStretch
	{
	public:
		explicit HeldStretch(Engine& engine) : m_state(std::make_shared<State>())
		{
			engine.setWarpStretcher(
				[state = m_state](const processors::Sample& source, const processors::WarpStyle& /*style*/)
				{
					{
						std::unique_lock lock(state->mutex);
						++state->stretches;
						state->waiting = true;
						state->wake.notify_all();
						state->wake.wait_for(lock, std::chrono::seconds(10), [&state] { return state->open; });
						state->waiting = false;
					}
					return std::make_shared<const processors::Sample>(source); // as it is, so its length stays
				});
		}
		~HeldStretch() { release(); } // so that the engine's loader can stop
		HeldStretch(const HeldStretch&) = delete;
		HeldStretch& operator=(const HeldStretch&) = delete;
		HeldStretch(HeldStretch&&) = delete;
		HeldStretch& operator=(HeldStretch&&) = delete;

		// How often a stretch ran.
		int stretches()
		{
			const std::scoped_lock lock(m_state->mutex);
			return m_state->stretches;
		}

		// Waits until more than after stretches ran, waiting at most 30 s.
		bool stretched(int after)
		{
			std::unique_lock lock(m_state->mutex);
			return m_state->wake.wait_for(
				lock, std::chrono::seconds(30), [this, after] { return m_state->stretches > after; });
		}

		// Whether a stretch waits for release now.
		bool holding()
		{
			const std::scoped_lock lock(m_state->mutex);
			return m_state->waiting;
		}

		void release()
		{
			{
				const std::scoped_lock lock(m_state->mutex);
				m_state->open = true;
			}
			m_state->wake.notify_all();
		}

	private:
		struct State
		{
			std::mutex mutex;
			std::condition_variable wake;
			bool waiting = false;
			bool open = false;
			int stretches = 0;
		};
		std::shared_ptr<State> m_state;
	};

	// The dummy device's output frames so far, on its own thread in real time (audio.start).
	int64_t captured(Client& client)
	{
		return run(client, "audio.get").at("capturedFrames").get<int64_t>();
	}

	// Waits until the device has played frames more than from, at most 20 s, and returns the frames played.
	int64_t playOn(Client& client, int64_t from, int64_t frames)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (captured(client) < from + frames && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		return captured(client);
	}

	// Whether the main mix's left channel is silent from frame start to end.
	bool silent(Client& client, int64_t start, int64_t end)
	{
		const auto samples = run(client, "audio.capture", {{"channel", 0}, {"start", start}, {"frames", end - start}})
								 .at("samples")
								 .get<std::vector<float>>();
		return std::all_of(samples.begin(), samples.end(), [](float value) { return value == 0.0f; });
	}

	// Waits until the main mix sounds after frame from, while the device plays on, at most 20 s.
	bool soundsAfter(Client& client, int64_t from)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (std::chrono::steady_clock::now() < deadline)
		{
			const int64_t end = captured(client);
			if (end > from && !silent(client, from, end))
				return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		return false;
	}

	// Waits until the main mix's left channel is silent for 4800 frames after frame from, while the device plays on, at
	// most 20 s; returns the frame where that silence ends, or -1.
	int64_t silentAfter(Client& client, int64_t from)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (std::chrono::steady_clock::now() < deadline)
		{
			const int64_t end = captured(client);
			if (end >= from + 4800 && silent(client, end - 4800, end))
				return end;
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		return -1;
	}

	// A new pool clip of a file with audio.
	ObjectId addClip(Client& client, const fs::path& file, const gnubase::test::Audio& audio)
	{
		gnubase::test::writeWav(file, audio);
		const Json media = run(client, "media.add", {{"path", file.u8string()}});
		return run(client, "clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id").get<ObjectId>();
	}

	// A quarter note at the root key on every quarter of 16, so that the sampler starts its sample again and again.
	void addRepeatedNotes(Client& client, ObjectId track)
	{
		std::vector<std::array<int64_t, 3>> notes;
		notes.reserve(16);
		for (int64_t quarter = 0; quarter < 16; ++quarter)
			notes.push_back({60, quarter, 1});
		addNotes(client, track, notes);
	}
}

TEST_CASE("a sampler gets the sample read while it plays from the posted update alone", "[integration][slow][realtime]")
{
	Session session;
	Client& client = session.client;
	HeldRead held(session.engine, session.file);
	const auto track = run(client, "sampler.create").at("track").at("id").get<ObjectId>();
	addRepeatedNotes(client, track);
	run(client, "audio.start");
	run(client, "transport.play");

	// sampler.load answers while the file is read on the loader's thread, and later commands run.
	run(client, "sampler.load", {{"track", track}, {"clip", session.clip}});
	REQUIRE(held.reading());
	run(client, "transport.get");
	// Meanwhile the sampler plays the sample it had: none.
	const int64_t start = captured(client);
	const int64_t played = playOn(client, start, 9600);
	CHECK(silent(client, start, played));

	// Once the file is read, the audio.updateSamples the loader posts hands the sample over: no play, locate or
	// render runs in between.
	held.release();
	CHECK(soundsAfter(client, played));
	run(client, "audio.stop");
}

TEST_CASE("a sampler of a project loaded plays nothing until its own sample is read", "[integration][slow][realtime]")
{
	Session session;
	Client& client = session.client;
	const auto track = run(client, "sampler.create", {{"clip", session.clip}}).at("track").at("id").get<ObjectId>();
	addRepeatedNotes(client, track);
	const fs::path first = session.folder.path() / "first.dawproject";
	run(client, "project.save", {{"path", first.u8string()}});
	// A second version of the project, whose sampler, on the channel of the same id, plays another file.
	gnubase::test::Audio audio = gnubase::test::readWav(session.file);
	for (float& value : audio.samples)
		value = -value;
	const fs::path other = session.folder.path() / "other.wav";
	gnubase::test::writeWav(other, audio);
	const Json media = run(client, "media.add", {{"path", other.u8string()}});
	const Json clip = run(client, "clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id");
	run(client, "sampler.load", {{"track", track}, {"clip", clip}});
	const fs::path second = session.folder.path() / "second.dawproject";
	run(client, "project.save", {{"path", second.u8string()}});

	// The first version, its sample read.
	run(client, "project.load", {{"path", first.u8string()}});
	run(client, "audio.render", {{"frames", 64}});
	// The second one while its file is read: the first version's sample doesn't play meanwhile.
	HeldRead held(session.engine, other);
	run(client, "project.load", {{"path", second.u8string()}});
	REQUIRE(held.reading());
	run(client, "audio.start");
	run(client, "transport.play"); // waits for the samples in vain
	const int64_t start = captured(client);
	const int64_t played = playOn(client, start, 9600);
	CHECK(silent(client, start, played));
	held.release();
	CHECK(soundsAfter(client, played));
	run(client, "audio.stop");
}

TEST_CASE("a sampler that sounds plays its sample on while the one loaded is read", "[integration][slow][realtime]")
{
	Session session;
	Client& client = session.client;
	const auto track = run(client, "sampler.create", {{"clip", session.clip}}).at("track").at("id").get<ObjectId>();
	addRepeatedNotes(client, track);
	run(client, "audio.render", {{"frames", 64}}); // the sine is read
	gnubase::test::Audio silence;
	silence.samples.assign(4800, 0.0f);
	const fs::path quiet = session.folder.path() / "silence.wav";
	const ObjectId clip = addClip(client, quiet, silence);
	HeldRead held(session.engine, quiet);
	run(client, "audio.start");
	run(client, "transport.play");
	const int64_t playing = captured(client);

	// The hot swap of a sampler of the same project has no gap: the sine plays on until the new file is read.
	run(client, "sampler.load", {{"track", track}, {"clip", clip}});
	REQUIRE(held.reading());
	const int64_t start = captured(client);
	const int64_t played = playOn(client, start, 9600);
	CHECK(!silent(client, start, played));
	held.release();
	const int64_t quietEnd = silentAfter(client, played);
	CHECK(quietEnd > 0);
	CHECK(quietEnd < playing + (int64_t{16} * 24000)); // before the notes end
	run(client, "audio.stop");
}

TEST_CASE("a project loaded while the one before still reads a sample plays its own sample", "[integration]")
{
	Session session;
	Client& client = session.client;
	const auto track = run(client, "sampler.create", {{"clip", session.clip}}).at("track").at("id").get<ObjectId>();
	addNotes(client, track, {{60, 0, 1}});
	const fs::path first = session.folder.path() / "first.dawproject";
	run(client, "project.save", {{"path", first.u8string()}});
	gnubase::test::Audio inverted = gnubase::test::readWav(session.file);
	for (float& value : inverted.samples)
		value = -value;
	const ObjectId clip = addClip(client, session.folder.path() / "inverted.wav", inverted);
	run(client, "sampler.load", {{"track", track}, {"clip", clip}});
	run(client, "audio.render", {{"frames", 64}}); // read before the read is held
	const fs::path second = session.folder.path() / "second.dawproject";
	run(client, "project.save", {{"path", second.u8string()}});

	// The first project's sine is still being read when the second one loads: read late, it stays out.
	HeldRead held(session.engine, session.file);
	run(client, "project.load", {{"path", first.u8string()}});
	REQUIRE(held.reading());
	run(client, "project.load", {{"path", second.u8string()}});
	held.release();
	const gnubase::test::Audio rendered = render(client, 4800);
	for (size_t frame = 0; frame < 4800; frame += 97)
	{
		INFO("frame " << frame);
		CHECK_THAT(rendered.samples[2 * frame], WithinAbs(inverted.samples[frame], 1e-6));
	}
	CHECK(held.reads() == std::vector<fs::path>{"sine.wav", "inverted.wav"});
}

TEST_CASE(
	"starting playback waits for the samples, locating doesn't, and an undo drops a file waiting", "[integration]")
{
	Session session;
	Client& client = session.client;
	const auto track = run(client, "sampler.create").at("track").at("id").get<ObjectId>();
	HeldRead held(session.engine, session.file);
	run(client, "sampler.load", {{"track", track}, {"clip", session.clip}});
	REQUIRE(held.reading());
	// Another file asked for behind it, then undone: it leaves the loader's queue unread.
	const gnubase::test::Audio audio = gnubase::test::readWav(session.file);
	const ObjectId undone = addClip(client, session.folder.path() / "undone.wav", audio);
	run(client, "sampler.load", {{"track", track}, {"clip", undone}});
	run(client, "history.undo");

	// Locating doesn't wait for a sample being read (#1180).
	const auto before = std::chrono::steady_clock::now();
	run(client, "transport.locate", {{"position", 4800}});
	CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(1));
	// Starting playback does: it answers only after the release.
	const auto releaseStart = std::chrono::steady_clock::now();
	std::thread releasing(
		[&held]
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			held.release();
		});
	const gnubase::test::StopAndJoin joinRelease(releasing);
	run(client, "transport.play");
	const auto answered = std::chrono::steady_clock::now();
	joinRelease.join();
	CHECK(answered - releaseStart >= std::chrono::milliseconds(100));
	CHECK(held.reads() == std::vector<fs::path>{"sine.wav"});
	run(client, "transport.stop");

	// A file asked for after the undo is read next, so the undone one was never read.
	const ObjectId later = addClip(client, session.folder.path() / "later.wav", audio);
	run(client, "sampler.load", {{"track", track}, {"clip", later}});
	run(client, "audio.render", {{"frames", 64}});
	CHECK(held.reads() == std::vector<fs::path>{"sine.wav", "later.wav"});
}

TEST_CASE("recording from stop waits for the samples like starting playback, a count-in doesn't", "[integration]")
{
	Session session;
	Client& client = session.client;
	const auto track = run(client, "sampler.create").at("track").at("id").get<ObjectId>();
	HeldRead held(session.engine, session.file);
	run(client, "sampler.load", {{"track", track}, {"clip", session.clip}});
	REQUIRE(held.reading());

	// With a count-in, recording answers while the file is read: the count-in plays meanwhile.
	run(client, "metronome.set", {{"countIn", {{"enabled", true}}}});
	const auto before = std::chrono::steady_clock::now();
	run(client, "transport.record");
	CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(1));
	CHECK(held.reads().empty());
	run(client, "transport.stop");

	// Without one, playback starts at once, so recording waits for the sample as transport.play does (#1200).
	run(client, "metronome.set", {{"countIn", {{"enabled", false}}}});
	const auto releaseStart = std::chrono::steady_clock::now();
	std::thread releasing(
		[&held]
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			held.release();
		});
	const gnubase::test::StopAndJoin joinRelease(releasing);
	run(client, "transport.record");
	const auto answered = std::chrono::steady_clock::now();
	joinRelease.join();
	CHECK(answered - releaseStart >= std::chrono::milliseconds(100));
	CHECK(held.reads() == std::vector<fs::path>{"sine.wav"});
	run(client, "transport.stop");
}

TEST_CASE("an offline render logs a warning naming the file at every round of its wait for a sample", "[integration]")
{
	Session session;
	const fs::path logFile = session.folder.path() / "gnubase.log";
	const gnubase::logging::Session log(logFile);
	Client& client = session.client;
	const auto track = run(client, "sampler.create").at("track").at("id").get<ObjectId>();
	// Rounds of 50 ms instead of 30 s, and the read is held back until the log shows two warnings (#1407): their
	// count doesn't depend on when the render starts to wait, and the 20 rounds after which it gives up leave a
	// second for the polling.
	session.engine.setOfflineSampleWait(std::chrono::milliseconds(50));
	HeldRead held(session.engine, session.file);
	run(client, "sampler.load", {{"track", track}, {"clip", session.clip}});
	REQUIRE(held.reading());
	// The warnings in the log so far, each with the file it names.
	const auto warnings = [&logFile]
	{
		gnubase::logging::flush();
		const std::string text = gnubase::test::readText(logFile);
		const std::string warning = "The render still waits for the samplers' samples to be read: ";
		std::vector<std::string> files;
		for (size_t at = text.find(warning); at != std::string::npos; at = text.find(warning, at + 1))
		{
			const size_t start = at + warning.size();
			files.push_back(text.substr(start, text.find('\n', start) - start));
		}
		return files;
	};
	std::atomic<bool> stop{false};
	std::thread releasing(
		[&held, &warnings, &stop]
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (!stop && warnings().size() < 2 && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			held.release();
		});
	const gnubase::test::StopAndJoin joinRelease(stop, releasing);
	run(client, "audio.render", {{"frames", 64}});
	joinRelease.join();
	CHECK(held.reads() == std::vector<fs::path>{"sine.wav"});
	const std::vector<std::string> files = warnings();
	CHECK(files.size() >= 2);
	for (const std::string& file : files)
		CHECK_THAT(file, ContainsSubstring("sine.wav"));
}

TEST_CASE("a warp's stretch runs off the command thread and offline renders wait for it", "[integration]")
{
	// #1122 and reference manual p. 718: turning Warp on returns at once while the whole sample is stretched on the
	// loader's thread, and an offline render waits for that stretch instead of playing without it.
	Session session;
	Client& client = session.client;
	const auto track = run(client, "sampler.create", {{"clip", session.clip}}).at("track").at("id").get<ObjectId>();
	run(client, "audio.render", {{"frames", 64}}); // the file is read before the stretch is held
	HeldStretch held(session.engine);
	const int before = held.stretches();
	const auto start = std::chrono::steady_clock::now();
	run(client, "sampler.warp", {{"track", track}, {"warp", true}, {"sync", true}, {"tempo", 240.0}});
	CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
	REQUIRE(held.stretched(before));
	CHECK(held.holding()); // the command didn't wait for it
	// Other commands run meanwhile.
	run(client, "transport.get");
	// The render waits for the stretch: it returns only once the stretch is released.
	std::thread releasing(
		[&held]
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(300));
			held.release();
		});
	const gnubase::test::StopAndJoin joinRelease(releasing);
	const auto renderStart = std::chrono::steady_clock::now();
	run(client, "audio.render", {{"frames", 4800}});
	const auto waited = std::chrono::steady_clock::now() - renderStart;
	joinRelease.join();
	CHECK(waited >= std::chrono::milliseconds(150));
}

TEST_CASE("an offline render gives up with an error after its last round of waiting for a sample", "[integration]")
{
	Session session;
	Client& client = session.client;
	const auto track = run(client, "sampler.create").at("track").at("id").get<ObjectId>();
	// 20 rounds of 20 ms instead of 30 s: a read that stalls fails the render after 400 ms, not 10 minutes.
	session.engine.setOfflineSampleWait(std::chrono::milliseconds(20));
	HeldRead held(session.engine, session.file);
	run(client, "sampler.load", {{"track", track}, {"clip", session.clip}});
	REQUIRE(held.reading());
	const auto before = std::chrono::steady_clock::now();
	const std::string error = reject(client, "audio.render", {{"frames", 64}});
	CHECK_THAT(error, ContainsSubstring("the render gave up waiting for the samplers' samples to be read: "));
	CHECK_THAT(error, ContainsSubstring("sine.wav")); // where to look (#1414)
	CHECK(std::chrono::steady_clock::now() - before >= std::chrono::milliseconds(400));
	// Once the read ends, a render works again.
	held.release();
	run(client, "audio.render", {{"frames", 64}});
	CHECK(held.reads() == std::vector<fs::path>{"sine.wav"});
}

TEST_CASE(
	"an export that gives up waiting for a sample leaves no files and puts the transport back", "[integration][slow]")
{
	// The render's limit fails mixdown.export inside the render, where the error leaves through what puts the
	// transport, its settings and the device back and removes the part files (#1414). It takes about 2.5 seconds:
	// before its render the export starts playback, which waits the 2 seconds transport.play gives the samples.
	Session session;
	Client& client = session.client;
	const auto track = run(client, "sampler.create").at("track").at("id").get<ObjectId>();
	addNotes(client, track, {{60, 0, 1}});
	session.engine.setOfflineSampleWait(std::chrono::milliseconds(20));
	HeldRead held(session.engine, session.file);
	run(client, "sampler.load", {{"track", track}, {"clip", session.clip}});
	REQUIRE(held.reading());
	run(client, "transport.locate", {{"position", 777}});
	run(client, "transport.set", {{"left", 1000}, {"right", 5000}, {"cycle", true}, {"preRoll", true}});
	run(client, "audio.start");
	const gnubase::test::TempDir out;
	const std::string error = reject(
		client, "mixdown.export", {{"folder", out.path().u8string()}, {"name", "mix"}, {"start", 0}, {"end", 4800}});
	CHECK_THAT(error, ContainsSubstring("the render gave up waiting for the samplers' samples to be read: "));
	CHECK_THAT(error, ContainsSubstring("sine.wav"));
	CHECK(fs::directory_iterator(out.path()) == fs::directory_iterator());
	const Json transport = run(client, "transport.get");
	CHECK(transport.at("position") == 777);
	CHECK(transport.at("playing") == false);
	// The export renders without cycle and pre-roll; the settings come back with the rest.
	CHECK(transport.at("cycle") == true);
	CHECK(transport.at("preRoll") == true);
	// The device that ran runs again.
	CHECK(run(client, "audio.get").at("running") == true);
	const int64_t start = captured(client);
	CHECK(playOn(client, start, 480) >= start + 480);
	run(client, "audio.stop");
}

TEST_CASE("an offline render waits for a sample whose file takes long to read", "[integration]")
{
	Session session;
	Client& client = session.client;
	const auto track = run(client, "sampler.create").at("track").at("id").get<ObjectId>();
	addNotes(client, track, {{60, 0, 1}});
	HeldRead held(session.engine, session.file);
	run(client, "sampler.load", {{"track", track}, {"clip", session.clip}});
	REQUIRE(held.reading());
	std::thread releasing(
		[&held]
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			held.release();
		});
	const gnubase::test::StopAndJoin joinRelease(releasing);
	run(client, "audio.render", {{"frames", 64}});
	joinRelease.join();
	CHECK(held.reads() == std::vector<fs::path>{"sine.wav"});
	// The update the loader posts runs on its own and stays out of the command log.
	run(client, "transport.get");
	const Json log = run(client, "engine.commandLog").at("commands");
	CHECK(std::none_of(
		log.begin(), log.end(), [](const Json& entry) { return entry.at("command") == "audio.updateSamples"; }));
	CHECK(std::any_of(log.begin(), log.end(), [](const Json& entry) { return entry.at("command") == "sampler.load"; }));
}

TEST_CASE("cancelling a background export does not wait for a sampler read", "[integration]")
{
	Session session;
	Client& client = session.client;
	const auto track = run(client, "sampler.create").at("track").at("id").get<ObjectId>();
	addNotes(client, track, {{60, 0, 1}});
	HeldRead held(session.engine, session.file);
	run(client, "sampler.load", {{"track", track}, {"clip", session.clip}});
	REQUIRE(held.reading());
	const gnubase::test::TempDir out;
	const Result started = client.call(
		"mixdown.export", {{"folder", out.path().u8string()}, {"name", "mix"}, {"start", 0}, {"end", 4800}});
	REQUIRE(started.ok());
	const auto id = started.value.at("job").at("id").get<uint64_t>();
	run(client, "job.cancel", {{"job", id}});
	const Json finished = gnubase::test::waitForJob(client, id);
	CHECK(finished.at("state") == "cancelled");
	CHECK(fs::directory_iterator(out.path()) == fs::directory_iterator());
	CHECK(held.reads().empty());
}

TEST_CASE("sampler.undo and sampler.redo act only on steps that changed a sampler's settings", "[integration]")
{
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create");
	const auto track = created.at("track").at("id").get<ObjectId>();
	const auto channel = created.at("channel").at("id").get<ObjectId>();
	const auto setParameter = [&](uint32_t id, double value)
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", {{"type", "instrument"}, {"parameter", id}}}, {"value", value}});
	};
	const auto flags = [&]
	{
		std::vector<bool> result;
		const Json history = run(client, "history.get");
		for (const Json& step : history.at("steps"))
			result.push_back(step.at("sampler").get<bool>());
		return result;
	};
	const int64_t first = run(client, "history.get").at("position").get<int64_t>(); // the session's own steps
	setParameter(Sampler::Volume, -12.0);                                           // a sampler setting
	run(client, "track.set", {{"track", track}, {"name", "Keys"}});                 // not
	run(client, "channel.set", {{"channel", channel}, {"volume", -3.0}}); // the track's fader, not the sampler's
	run(client, "sampler.switchSettings", {{"track", track}});            // A/B Settings are the sampler's
	const std::vector<bool> shown = flags();
	CHECK(std::vector<bool>(shown.begin() + first, shown.end()) == std::vector<bool>{true, false, false, true});

	// The last step is the sampler's: undo and redo take it back and forth, and the plain history agrees.
	CHECK(run(client, "sampler.undo", {{"track", track}}).at("position") == first + 3);
	CHECK(run(client, "sampler.redo", {{"track", track}}).at("position") == first + 4);
	// The step before it isn't, so two steps are refused, and so is going on after one.
	CHECK_THAT(reject(client, "sampler.undo", {{"track", track}, {"steps", 2}}), ContainsSubstring("sampler"));
	CHECK(run(client, "sampler.undo", {{"track", track}}).at("position") == first + 3);
	CHECK_THAT(reject(client, "sampler.undo", {{"track", track}}), ContainsSubstring("sampler"));
	CHECK(run(client, "history.get").at("position") == first + 3);
	CHECK(run(client, "sampler.redo", {{"track", track}}).at("position") == first + 4);
	CHECK_THAT(reject(client, "sampler.redo", {{"track", track}}), ContainsSubstring("nothing to redo"));

	// Only the last 20 steps are the sampler's own history (p. 730): older ones are left to the project's.
	for (int i = 0; i < 20; ++i)
		setParameter(Sampler::Volume, -20.0 + i);
	CHECK(run(client, "sampler.undo", {{"track", track}, {"steps", 20}}).at("position") == first + 4);
	CHECK_THAT(reject(client, "sampler.undo", {{"track", track}}), ContainsSubstring("20"));
	CHECK(run(client, "sampler.redo", {{"track", track}, {"steps", 20}}).at("position") == first + 24);
}

TEST_CASE("sampler.undo and sampler.redo never move a step of another sampler track", "[integration]")
{
	Session session;
	Client& client = session.client;
	const Json first = run(client, "sampler.create");
	const Json second = run(client, "sampler.create");
	const auto firstTrack = first.at("track").at("id").get<ObjectId>();
	const auto secondTrack = second.at("track").at("id").get<ObjectId>();
	const auto position = [&] { return run(client, "history.get").at("position").get<int64_t>(); };
	const int64_t before = position();
	run(client, "parameter.set",
		{{"channel", first.at("channel").at("id")},
			{"target", {{"type", "instrument"}, {"parameter", Sampler::Volume}}}, {"value", -12.0}});
	const Json history = run(client, "history.get");
	const Json& step = history.at("steps").back();
	CHECK(step.at("sampler") == true);
	CHECK(step.at("samplerTrack") == firstTrack);

	// The second track's panel sees no step of its own, so its Undo is refused and nothing moves.
	CHECK_THAT(reject(client, "sampler.undo", {{"track", secondTrack}}), ContainsSubstring("sampler track"));
	CHECK(position() == before + 1);
	CHECK(run(client, "sampler.undo", {{"track", firstTrack}}).at("position") == before);
	CHECK_THAT(reject(client, "sampler.redo", {{"track", secondTrack}}), ContainsSubstring("sampler track"));
	CHECK(position() == before);
	CHECK(run(client, "sampler.redo", {{"track", firstTrack}}).at("position") == before + 1);
}

TEST_CASE("sampler.undo and sampler.redo refuse a track that is no sampler track", "[integration]")
{
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create");
	const auto track = created.at("track").at("id").get<ObjectId>();
	// A step that is no sampler step has no sampler track (0), which must not match a track of 0.
	run(client, "track.set", {{"track", track}, {"name", "Keys"}});
	const Json history = run(client, "history.get");
	REQUIRE(history.at("steps").back().at("samplerTrack") == 0);
	const int64_t position = history.at("position").get<int64_t>();
	CHECK_THAT(reject(client, "sampler.undo", {{"track", 0}}), ContainsSubstring("sampler track"));
	CHECK(run(client, "history.get").at("position") == position);
	run(client, "history.undo");
	CHECK_THAT(reject(client, "sampler.redo", {{"track", 0}}), ContainsSubstring("sampler track"));
	CHECK(run(client, "history.get").at("position") == position - 1);
}

TEST_CASE(
	"the first sample imported into a sampler track is a sampler step that sampler.undo takes back", "[integration]")
{
	// The load adds the pool's folder for the sampler tracks when the project has none (p. 730).
	Session session;
	Client& client = session.client;
	const Json created = run(client, "sampler.create");
	const auto track = created.at("track").at("id").get<ObjectId>();
	REQUIRE(run(client, "pool.get").at("folders").empty());
	run(client, "sampler.load", {{"track", track}, {"path", session.file.u8string()}});
	REQUIRE(!run(client, "pool.get").at("folders").empty());
	const Json history = run(client, "history.get");
	CHECK(history.at("steps").back().at("sampler") == true);
	CHECK(history.at("steps").back().at("samplerTrack") == track);
	const int64_t position = history.at("position").get<int64_t>();
	CHECK(run(client, "sampler.undo", {{"track", track}}).at("position") == position - 1);
	CHECK(run(client, "pool.get").at("folders").empty());
}

TEST_CASE("sampler.envelope sets an envelope's nodes as the instrument's parameters, in one undo step", "[integration]")
{
	// Reference manual pp. 722-727.
	Session session;
	Client& client = session.client;
	const auto track = run(client, "sampler.create").at("track").at("id").get<ObjectId>();
	const auto edit = [&](const char* envelope, const Json& nodes, const Json& more = Json::object())
	{
		Json parameters = {{"track", track}, {"envelope", envelope}, {"nodes", nodes}};
		parameters.update(more);
		return run(client, "sampler.envelope", parameters).at("channel");
	};
	const auto node = [](double time, double level) { return Json{{"time", time}, {"level", level}}; };
	const auto channelOf = [&](const Json& project)
	{
		for (const Json& each : project.at("channels"))
			if (each.at("instrument") == "sampler")
				return each;
		return Json();
	};
	const auto pitch = processors::PitchEnvelope;
	const auto amp = processors::AmpEnvelope;

	Json channel = edit("pitch", {node(0, 0), node(0.25, 1), node(0.5, 0.5)}, {{"sustain", 1}});
	CHECK(instrumentParameter(channel, processors::envelopeNodeCount(pitch)) == 3.0);
	CHECK(instrumentParameter(channel, processors::envelopeSustainNode(pitch)) == 1.0);
	CHECK(instrumentParameter(channel, processors::envelopeNodeTime(pitch, 1)) == 0.25);
	CHECK(instrumentParameter(channel, processors::envelopeNodeLevel(pitch, 2)) == 0.5);
	// Fewer nodes take the ones that went away out, and the sustain node stays within them.
	channel = edit("pitch", {node(0, 0), node(1, 1)});
	CHECK(instrumentParameter(channel, processors::envelopeNodeCount(pitch)) == 2.0);
	CHECK(instrumentParameter(channel, processors::envelopeSustainNode(pitch)) == 1.0);
	CHECK(instrumentParameter(channel, processors::envelopeNodeTime(pitch, 2)) == -1.0);
	run(client, "history.undo");
	CHECK(instrumentParameter(channelOf(run(client, "project.get")), processors::envelopeNodeCount(pitch)) == 3.0);

	// The amp envelope's first four nodes are Attack, Decay, Sustain and Release.
	channel = edit("amp", {node(0, 0), node(0.1, 1), node(0.3, 0.5), node(0.8, 0), node(1.0, 0.25)}, {{"sustain", 2}});
	CHECK_THAT(instrumentParameter(channel, Sampler::Attack), WithinAbs(100.0, 1e-6));
	CHECK_THAT(instrumentParameter(channel, Sampler::Decay), WithinAbs(200.0, 1e-6));
	CHECK_THAT(instrumentParameter(channel, Sampler::Sustain), WithinAbs(50.0, 1e-6));
	CHECK_THAT(instrumentParameter(channel, Sampler::Release), WithinAbs(500.0, 1e-6));
	CHECK(instrumentParameter(channel, processors::envelopeNodeCount(amp)) == 5.0);
	CHECK(instrumentParameter(channel, processors::envelopeNodeTime(amp, 4)) == 1.0);
	CHECK(instrumentParameter(channel, processors::envelopeNodeTime(amp, 1)) == -1.0);

	// What it refuses leaves everything as it was.
	const Json before = run(client, "project.get");
	const auto refused = [&](const char* envelope, const Json& nodes, const Json& more = Json::object())
	{
		Json parameters = {{"track", track}, {"envelope", envelope}, {"nodes", nodes}};
		parameters.update(more);
		return reject(client, "sampler.envelope", parameters);
	};
	CHECK_THAT(refused("amp", {node(0, 0), node(0.1, 1), node(0.3, 0.5)}), ContainsSubstring("nodes"));
	CHECK_THAT(refused("amp", {node(0, 0), node(0.1, 0.5), node(0.3, 0.5), node(0.8, 0)}), ContainsSubstring("amp"));
	CHECK_THAT(refused("pitch", {node(0.5, 0), node(0.1, 1)}), ContainsSubstring("decrease"));
	CHECK_THAT(refused("pitch", {node(0, 0), node(0.1, 1.5)}), ContainsSubstring("level"));
	CHECK_THAT(refused("pitch", {node(0, 0), node(101, 1)}), ContainsSubstring("time"));
	CHECK_THAT(refused("pitch", {node(0, 0), node(1, 1)}, {{"sustain", 2}}), ContainsSubstring("sustain"));
	CHECK_THAT(refused("filter", Json::array()), ContainsSubstring("nodes"));
	CHECK_THAT(refused("amp", {node(0, 0), node(11, 1), node(12, 0.5), node(13, 0)}), ContainsSubstring("10 seconds"));
	CHECK(run(client, "project.get") == before);
}
