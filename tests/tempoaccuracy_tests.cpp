// SPDX-License-Identifier: GPL-3.0-or-later
// How well tempo detection finds the beats of hard material (#1863, docs/features/tempo-detection.md): performances
// synthesized with beats known to the sample, by category, each scored by the beats found and the tempo's error.
#include "engine/analysis/tempodetect.h"

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;

namespace
{
	constexpr double g_pi = 3.14159265358979323846;
	constexpr double g_rate = 24000.0;
	constexpr double g_tolerance = 0.07; // seconds: how far a found beat may be off, as beat tracking is judged
	constexpr double g_secondsPerMinute = 60.0;

	// Reproducible numbers from -1 to 1.
	class Random
	{
	public:
		explicit Random(uint32_t seed) : m_state(seed) {}
		double next()
		{
			m_state = (m_state * 1664525U) + 1013904223U;
			return (static_cast<double>(m_state >> 8U) / 8388608.0) - 1.0;
		}

	private:
		uint32_t m_state;
	};

	// Someone playing: the beats, and the audio, to which each method adds a sound.
	struct Performance
	{
		std::string name;
		std::string category;
		std::vector<double> beats;
		std::vector<float> audio;

		// The time of a beat between beats, such as 3.5.
		double at(double beat) const
		{
			const auto i = std::min(static_cast<size_t>(beat), beats.size() - 2);
			return beats[i] + ((beat - static_cast<double>(i)) * (beats[i + 1] - beats[i]));
		}
		template <typename Sound> void add(double start, double seconds, Sound sound)
		{
			const auto first = static_cast<size_t>(std::llround(std::max(0.0, start) * g_rate));
			for (size_t n = 0; n < static_cast<size_t>(seconds * g_rate) && first + n < audio.size(); ++n)
				audio[first + n] += static_cast<float>(sound(static_cast<double>(n) / g_rate));
		}
		void kick(double start, double level = 0.8)
		{
			add(start, 0.25,
				[level](double t)
				{
					return level * std::sin(2.0 * g_pi * ((50.0 * t) + (3.0 * (1.0 - std::exp(-t / 0.03))))) *
						std::exp(-t / 0.1);
				});
		}
		void noise(double start, double level, double decay)
		{
			Random random(static_cast<uint32_t>(start * 1000.0) + 7);
			add(start, decay * 6.0, [&](double t) { return level * random.next() * std::exp(-t / decay); });
		}
		void snare(double start, double level = 0.5) { noise(start, level, 0.06); }
		void hat(double start, double level = 0.15) { noise(start, level, 0.015); }
		// A tone with harmonics: struck strings for a short attack, bowed ones for a long one.
		void tone(double start, double seconds, double frequency, double level, double attack, bool struck)
		{
			add(start, seconds,
				[=](double t)
				{
					const double envelope = std::min(1.0, t / attack) * std::min(1.0, (seconds - t) / 0.05) *
						(struck ? std::exp(-t / 0.5) : 1.0);
					double value = 0.0;
					for (int h = 1; h <= 5; ++h)
						value += std::sin(2.0 * g_pi * frequency * h * t) / (h * h);
					return level * envelope * value;
				});
		}
	};

	double pitch(int step)
	{
		constexpr int scale[] = {0, 2, 4, 5, 7, 9, 11, 12};
		return 220.0 * std::pow(2.0, scale[static_cast<size_t>(step) % 8] / 12.0);
	}

	// A performance of 32 seconds or so whose tempo (BPM) at each beat is given.
	template <typename Tempo> Performance perform(std::string name, std::string category, Tempo tempo)
	{
		Performance made{std::move(name), std::move(category), {0.4}, {}};
		while (made.beats.back() < 32.0)
			made.beats.push_back(made.beats.back() + (60.0 / tempo(static_cast<double>(made.beats.size() - 1))));
		made.audio.assign(static_cast<size_t>((made.beats.back() + 0.2) * g_rate), 0.0F);
		return made;
	}

	std::vector<Performance> performances()
	{
		std::vector<Performance> set;
		const auto steady = [](double bpm) { return [bpm](double) { return bpm; }; };
		// A beat's drums: kick on 1 and 3, snare on 2 and 4, a hi-hat on it and off it.
		const auto rock = [](Performance& to, double off = 0.5)
		{
			for (size_t beat = 0; beat + 1 < to.beats.size(); ++beat)
			{
				if (beat % 2 == 0)
					to.kick(to.beats[beat]);
				else
					to.snare(to.beats[beat]);
				to.hat(to.beats[beat]);
				to.hat(to.at(static_cast<double>(beat) + off));
			}
		};
		{
			Performance each = perform("rock 138", "steady", steady(138.0));
			rock(each);
			set.push_back(std::move(each));
		}
		{
			Performance each = perform("syncopated 92", "steady", steady(92.0));
			for (size_t beat = 0; beat + 1 < each.beats.size(); ++beat)
			{
				const auto b = static_cast<double>(beat);
				for (const double off : {0.0, 0.25, 0.5, 0.75})
					each.hat(each.at(b + off), off == 0.0 ? 0.2 : 0.12);
				if (beat % 4 == 0)
					each.kick(each.at(b));
				if (beat % 4 == 1)
					each.kick(each.at(b + 0.75), 0.6);
				if (beat % 4 == 2)
					each.kick(each.at(b + 0.5), 0.7);
				if (beat % 2 == 1)
					each.snare(each.at(b));
			}
			set.push_back(std::move(each));
		}
		{
			Performance each = perform(
				"speeding up 88 to 132", "changing", [](double beat) { return std::min(132.0, 88.0 + (beat * 0.8)); });
			rock(each);
			set.push_back(std::move(each));
		}
		{
			Performance each = perform(
				"slowing down 160 to 95", "changing", [](double beat) { return std::max(95.0, 160.0 - (beat * 1.1)); });
			rock(each);
			set.push_back(std::move(each));
		}
		{
			Performance each =
				perform("from 100 to 144 at once", "changing", [](double beat) { return beat < 28.0 ? 100.0 : 144.0; });
			rock(each);
			set.push_back(std::move(each));
		}
		for (const uint32_t seed : {11U, 29U, 47U})
		{
			// Phrases of eight beats that hurry in the middle and hold back at the end, the hands not quite together.
			Random random(seed);
			const double bpm = 70.0 + (seed * 0.8);
			Performance each = perform("rubato " + std::to_string(seed), "rubato",
				[bpm](double beat)
				{
					const double phrase = std::fmod(beat, 8.0) / 8.0;
					return bpm * (1.0 + (0.14 * std::sin(2.0 * g_pi * (phrase + 0.0))) - (phrase > 0.8 ? 0.12 : 0.0));
				});
			for (size_t beat = 0; beat + 1 < each.beats.size(); ++beat)
			{
				const auto b = static_cast<double>(beat);
				each.tone(each.at(b) + (0.008 * random.next()), 0.9, pitch(static_cast<int>(beat * 3)) / 2.0, 0.3,
					0.004, true);
				if (beat % 3 != 1)
					each.tone(each.at(b + 0.5) + (0.008 * random.next()), 0.6, pitch(static_cast<int>(beat * 5) + 2),
						0.18, 0.004, true);
			}
			set.push_back(std::move(each));
		}
		for (const double bpm : {112.0, 168.0})
		{
			// Ride: every beat, and the last triplet of every other one; kick lightly, hi-hat foot on 2 and 4.
			Performance each = perform("swing " + std::to_string(static_cast<int>(bpm)), "swing", steady(bpm));
			for (size_t beat = 0; beat + 1 < each.beats.size(); ++beat)
			{
				const auto b = static_cast<double>(beat);
				each.noise(each.at(b), 0.25, 0.05);
				if (beat % 2 == 1)
				{
					each.noise(each.at(b + (2.0 / 3.0)), 0.22, 0.05);
					each.hat(each.at(b), 0.3);
				}
				if (beat % 4 == 0)
					each.kick(each.at(b), 0.35);
			}
			set.push_back(std::move(each));
		}
		for (const uint32_t seed : {5U, 77U})
		{
			// Fewer than two of three beats sound, some offbeats among them.
			Random random(seed);
			Performance each = perform("sparse " + std::to_string(seed), "sparse", steady(seed == 5U ? 96.0 : 124.0));
			for (size_t beat = 0; beat + 1 < each.beats.size(); ++beat)
			{
				const auto b = static_cast<double>(beat);
				if (random.next() < (beat % 4 == 0 ? 0.8 : 0.1))
					each.kick(each.at(b), 0.7);
				if (random.next() < -0.6)
					each.snare(each.at(b + 0.5), 0.3);
			}
			set.push_back(std::move(each));
		}
		for (const double bpm : {76.0, 108.0})
		{
			// Bowed strings, legato: one note goes over into the next, slowly.
			Performance each =
				perform("strings " + std::to_string(static_cast<int>(bpm)), "no percussion", steady(bpm));
			for (size_t beat = 0; beat + 1 < each.beats.size(); ++beat)
			{
				const auto b = static_cast<double>(beat);
				const double next = each.at(b + 1.0);
				each.tone(each.at(b), next - each.at(b) + 0.05, pitch(static_cast<int>(beat * 3)), 0.25, 0.06, false);
				if (beat % 4 == 0)
					each.tone(each.at(b), 4.0 * (next - each.at(b)), pitch(static_cast<int>(beat / 4 * 5)) / 2.0, 0.2,
						0.08, false);
			}
			set.push_back(std::move(each));
		}
		return set;
	}

	struct Score
	{
		double beats = 0.0; // the F-measure of the beats found within the tolerance, 0 to 1
		double tempo = 0.0; // the median relative error of the tempo from beat to beat
	};

	Score score(const std::vector<double>& found, const std::vector<double>& truth)
	{
		size_t hits = 0;
		std::vector<double> errors;
		for (size_t i = 0; i < truth.size(); ++i)
		{
			const auto near = std::min_element(found.begin(), found.end(),
				[&](double a, double b) { return std::abs(a - truth[i]) < std::abs(b - truth[i]); });
			if (near == found.end())
				continue;
			hits += std::abs(*near - truth[i]) <= g_tolerance ? 1 : 0;
			if (i + 1 < truth.size() && near + 1 != found.end())
				errors.push_back(std::abs(((truth[i + 1] - truth[i]) / (*(near + 1) - *near)) - 1.0));
		}
		if (errors.empty())
			return {0.0, 1.0};
		std::nth_element(errors.begin(), errors.begin() + static_cast<std::ptrdiff_t>(errors.size() / 2), errors.end());
		return {2.0 * static_cast<double>(hits) / static_cast<double>(found.size() + truth.size()),
			errors[errors.size() / 2]};
	}

	double seconds(const Performance& performance)
	{
		return static_cast<double>(performance.audio.size()) / g_rate;
	}

	// The audio's pulses, fed to the detector in blocks of block samples.
	std::vector<engine::analysis::Pulse> pulsesOf(const Performance& performance, size_t block = 65536)
	{
		engine::analysis::PulseDetector detector(g_rate, 1);
		for (size_t at = 0; at < performance.audio.size(); at += block)
			detector.feed(performance.audio.data() + at, std::min(block, performance.audio.size() - at));
		return detector.finish();
	}

	// The middle of the gaps of a level of beats, seconds.
	double gapOf(const std::vector<double>& beats)
	{
		std::vector<double> gaps;
		gaps.reserve(beats.size());
		for (size_t i = 0; i + 1 < beats.size(); ++i)
			gaps.push_back(beats[i + 1] - beats[i]);
		if (gaps.empty())
			return 0.0;
		std::nth_element(gaps.begin(), gaps.begin() + static_cast<std::ptrdiff_t>(gaps.size() / 2), gaps.end());
		return gaps[gaps.size() / 2];
	}

	// Pulses of 31 seconds of material whose beats are at bpm: a sound on every beat, and one between each two of them
	// at the offbeat's weight, such as piano eighths in a slow song, unless something is left out: a stretch of seconds
	// with nothing in it, every sixth and eighth beat, or a share of them by chance, with its sound between them
	// (#1863's hard cases for the level of the beats).
	struct LevelCase
	{
		double bpm = 120.0;
		double offbeat = 0.0;        // the weight of a sound between each two beats, 0 for none
		double leaveOut = 0.0;       // seconds without a sound, from the twelfth
		std::vector<uint32_t> rests; // beats left out, with their between sound, whose index is a multiple of these
		double chance = 0.0;         // the share of the other beats that rest, by the series of seed, 0 for none
		uint32_t seed = 0;
	};

	std::vector<engine::analysis::Pulse> pulsesOf(const LevelCase& each, double seconds = 31.0)
	{
		std::vector<engine::analysis::Pulse> pulses;
		const double beat = g_secondsPerMinute / each.bpm;
		Random random(each.seed);
		for (size_t i = 0;; ++i)
		{
			const double at = 0.5 + (static_cast<double>(i) * beat);
			if (at > 0.5 + seconds)
				break;
			if (each.chance > 0.0 && random.next() < (2.0 * each.chance) - 1.0)
				continue;
			if (each.leaveOut > 0.0 && at >= 12.0 && at < 12.0 + each.leaveOut)
				continue;
			if (std::any_of(each.rests.begin(), each.rests.end(), [i](uint32_t n) { return i % n == 0; }))
				continue;
			pulses.push_back({at, 1.0});
			if (each.offbeat > 0.0)
				pulses.push_back({at + (0.5 * beat), each.offbeat});
		}
		return pulses;
	}

	double tempoOf(const std::vector<engine::analysis::Pulse>& pulses, double length = 31.5)
	{
		return g_secondsPerMinute / gapOf(engine::analysis::detectBeats(pulses, length));
	}
}

TEST_CASE("tempo detection beats its first algorithm on hard material", "[unit][slow]")
{
	// The least each category may score on average, and what #158's algorithm scored: one tempo for all of the
	// material, and only the onsets of hitpoint detection.
	struct Mark
	{
		double least;
		double first;
	};
	const std::map<std::string, Mark> marks{{"steady", {0.99, 1.0}}, {"changing", {0.98, 0.70}},
		{"rubato", {0.95, 0.60}}, {"swing", {0.99, 0.83}}, {"sparse", {0.98, 1.0}}, {"no percussion", {0.95, 0.07}}};
	std::map<std::string, std::vector<double>> scores;
	double sum = 0.0;
	double tempoError = 0.0;
	const std::vector<Performance> set = performances();
	for (const Performance& each : set)
	{
		std::vector<double> truth = each.beats;
		truth.pop_back(); // nothing sounds on the last one
		const Score result = score(engine::analysis::detectBeats(pulsesOf(each), seconds(each)), truth);
		UNSCOPED_INFO(each.name << ": beats " << result.beats << ", tempo error " << result.tempo);
		scores[each.category].push_back(result.beats);
		// Half or twice as fast is one click in the dialog, but no small error: only the right level counts.
		if (result.beats > 0.9)
			tempoError = std::max(tempoError, result.tempo);
		sum += result.beats;
	}
	CHECK(scores.size() == marks.size());
	double first = 0.0;
	for (const auto& [category, beats] : scores)
	{
		const double mean = std::accumulate(beats.begin(), beats.end(), 0.0) / static_cast<double>(beats.size());
		INFO(category << ": " << mean);
		CHECK(mean >= marks.at(category).least);
		first += marks.at(category).first * static_cast<double>(beats.size());
	}
	CHECK(sum / static_cast<double>(set.size()) > (first / static_cast<double>(set.size())) + 0.2);
	CHECK(tempoError < 0.03);
}

TEST_CASE("tempo detection finds the same beats whatever blocks the audio comes in", "[unit]")
{
	std::vector<Performance> set = performances();
	for (const size_t index : {size_t{2}, set.size() - 1}) // drums, and strings that only the spectrum shows
	{
		Performance& each = set[index];
		each.audio.resize(static_cast<size_t>(10.0 * g_rate));
		INFO(each.name);
		const std::vector<double> beats = engine::analysis::detectBeats(pulsesOf(each), seconds(each));
		CHECK(beats.size() > 10);
		for (const size_t block : {size_t{127}, size_t{4096}})
			CHECK(engine::analysis::detectBeats(pulsesOf(each, block), seconds(each)) == beats);
	}
}

TEST_CASE("beat tracking goes on from the beats kept", "[unit]")
{
	using engine::analysis::detectBeats;
	using engine::analysis::Pulse;
	// Eighths, all as loud: which of them are the beats is for the listener to say.
	std::vector<Pulse> pulses;
	pulses.reserve(80);
	for (int i = 0; i < 80; ++i)
		pulses.push_back({0.5 + (i * 0.3), 1.0});
	const std::vector<double> found = detectBeats(pulses, 25.0);
	REQUIRE(found.size() > 10);

	// The fifth beat corrected to the offbeat after it, and every beat from there on it.
	std::vector<double> kept(found.begin(), found.begin() + 5);
	const double gap = found[1] - found[0];
	CHECK(std::abs(gap - 0.6) < 1e-9);
	kept.back() += 0.3;
	kept[3] += 0.3;
	const std::vector<double> corrected = detectBeats(pulses, 25.0, kept);
	REQUIRE(corrected.size() > 20);
	CHECK(std::equal(kept.begin(), kept.end(), corrected.begin()));
	for (size_t i = kept.size(); i < corrected.size(); ++i)
	{
		INFO("beat " << i);
		CHECK(std::abs(corrected[i] - (kept.back() + (static_cast<double>(i - kept.size() + 1) * 0.6))) < 1e-6);
	}
	// Two beats kept an eighth apart make the eighths the beats.
	const std::vector<double> eighths = detectBeats(pulses, 25.0, {0.5, 0.8});
	REQUIRE(eighths.size() > 70);
	CHECK(std::abs(eighths[40] - (0.5 + (40 * 0.3))) < 1e-6);
	// Nothing after the last one: the beats kept stay.
	CHECK(detectBeats(pulses, 25.0, {0.5, 24.2}) == std::vector<double>{0.5, 24.2});
}

TEST_CASE("tempo detection hears the tempo the material is at, not twice or half of it", "[unit][slow]")
{
	// The level an ear hears (#1863): fast swing is not heard at every other beat, and a slow phrase not at its
	// eighths, whichever of the two the periods fitted better.
	const std::vector<Performance> set = performances();
	for (const Performance& each : set)
	{
		std::vector<double> truth = each.beats;
		truth.pop_back(); // nothing sounds on the last one
		const double expected = g_secondsPerMinute / gapOf(truth);
		const std::vector<double> beats = engine::analysis::detectBeats(pulsesOf(each), seconds(each));
		const double found = g_secondsPerMinute / gapOf(beats);
		UNSCOPED_INFO(each.name << ": " << found << " BPM, the material at " << expected);
		CHECK(std::abs((found / expected) - 1.0) < 0.03);
	}
}

TEST_CASE("the level of the beats stays where the beats kept put it", "[unit]")
{
	using engine::analysis::detectBeats;
	using engine::analysis::Pulse;
	// Eighths of which every other one is louder, at 200 BPM: the level an ear hears is for the listener to say.
	std::vector<Pulse> pulses;
	pulses.reserve(80);
	for (int i = 0; i < 80; ++i)
		pulses.push_back({0.5 + (i * 0.3), i % 2 == 0 ? 1.0 : 0.45});
	// The first two beats kept a quarter apart say the beats are the louder eighths: the detection goes on at them.
	const std::vector<double> kept{0.5, 1.1};
	const std::vector<double> beats = detectBeats(pulses, 24.5, kept);
	REQUIRE(beats.size() > 30);
	CHECK(std::equal(kept.begin(), kept.end(), beats.begin()));
	for (size_t i = kept.size(); i < beats.size(); ++i)
	{
		INFO("beat " << i);
		CHECK(std::abs((beats[i] - beats[i - 1]) - 0.6) < 0.02);
	}
}

TEST_CASE("tempo detection hears the level of material it was not fitted to", "[unit][slow]")
{
	// #1863: the rule for the level of the beats was fitted to the 14 performances above, so it is held here to
	// material it was not fitted to: eighths between quarter beats at 60 to 90 BPM (a slow song with piano or guitar
	// in eighths) and at 120 to 180 BPM, of which some have a break of five seconds and some rests on every sixth and
	// eighth beat, with the eighths at 0.5 to 0.9 of the beats' weight. Each must give the tempo the material is at,
	// or keep the level the periods fit before the rule, where they hear the eighths as the beats of their own:
	// plain eighths as loud as the beats are not the rule's to move, and neither is a rested quarter, which leaves
	// the stronger beats two beats from the beats without a sound where a phrase's eighths leave their weaker
	// offbeats. The table gives that level, 0 where it is the material's own tempo.
	enum class Kind : uint8_t
	{
		Plain,
		Broken,
		Rests,
		Count
	};
	const char* const names[] = {"straight eighths", "a break of five seconds", "rests on every sixth and eighth beat"};
	constexpr double weights[] = {0.5, 0.6, 0.7, 0.8, 0.9};
	struct Periods
	{
		Kind kind;
		double bpm;
		double main[5]; // what the periods fit before the rule, by weight, 0 for the material's own tempo
	};
	const std::vector<Periods> heard{{Kind::Plain, 60.0, {120.0, 120.0, 120.0, 120.0, 120.0}},
		{Kind::Plain, 72.0, {144.0, 144.0, 144.0, 144.0, 144.0}}, {Kind::Plain, 84.0, {0.0, 0.0, 0.0, 0.0, 168.0}},
		{Kind::Plain, 90.0, {0.0, 0.0, 0.0, 0.0, 0.0}}, {Kind::Plain, 120.0, {0.0, 0.0, 0.0, 0.0, 0.0}},
		{Kind::Plain, 138.0, {0.0, 0.0, 0.0, 0.0, 0.0}}, {Kind::Plain, 150.0, {0.0, 0.0, 0.0, 0.0, 100.0}},
		{Kind::Plain, 168.0, {0.0, 0.0, 112.0, 112.0, 112.0}}, {Kind::Plain, 180.0, {90.0, 90.0, 120.0, 120.0, 120.0}},
		{Kind::Broken, 60.0, {120.0, 120.0, 120.0, 120.0, 120.0}},
		{Kind::Broken, 72.0, {144.0, 144.0, 144.0, 144.0, 144.0}}, {Kind::Broken, 84.0, {0.0, 0.0, 0.0, 168.0, 168.0}},
		{Kind::Broken, 90.0, {0.0, 0.0, 0.0, 0.0, 0.0}}, {Kind::Broken, 120.0, {0.0, 0.0, 0.0, 0.0, 0.0}},
		{Kind::Broken, 138.0, {0.0, 0.0, 0.0, 0.0, 0.0}}, {Kind::Broken, 150.0, {0.0, 0.0, 0.0, 0.0, 0.0}},
		{Kind::Broken, 168.0, {0.0, 0.0, 112.0, 112.0, 112.0}},
		{Kind::Broken, 180.0, {90.0, 90.0, 120.0, 120.0, 120.0}},
		{Kind::Rests, 60.0, {120.0, 120.0, 120.0, 120.0, 120.0}},
		{Kind::Rests, 72.0, {144.0, 144.0, 144.0, 144.0, 144.0}},
		{Kind::Rests, 84.0, {168.0, 168.0, 168.0, 168.0, 168.0}},
		{Kind::Rests, 90.0, {0.0, 180.0, 180.0, 180.0, 180.0}}, {Kind::Rests, 120.0, {0.0, 0.0, 0.0, 0.0, 0.0}},
		{Kind::Rests, 138.0, {0.0, 0.0, 0.0, 92.0, 92.0}}, {Kind::Rests, 150.0, {0.0, 0.0, 100.0, 100.0, 100.0}},
		{Kind::Rests, 168.0, {84.0, 84.0, 84.0, 112.0, 112.0}}, {Kind::Rests, 180.0, {90.0, 90.0, 90.0, 90.0, 120.0}}};
	REQUIRE(heard.size() == static_cast<size_t>(Kind::Count) * 9);
	for (const Periods& each : heard)
	{
		for (size_t w = 0; w < std::size(weights); ++w)
		{
			LevelCase material{each.bpm, weights[w], 0.0, {}};
			if (each.kind == Kind::Broken)
				material.leaveOut = 5.0;
			if (each.kind == Kind::Rests)
				material.rests = {6, 8};
			const double found = tempoOf(pulsesOf(material));
			const double expected = each.main[w] > 0.0 ? each.main[w] : each.bpm;
			UNSCOPED_INFO(names[static_cast<size_t>(each.kind)] << " at " << each.bpm << " BPM with the eighths at "
																<< weights[w] << ": " << found << " BPM, at most "
																<< expected);
			CHECK(std::abs((found / expected) - 1.0) < 0.03);
		}
	}
}

TEST_CASE("the eighths between the beats of a piece are heard as eighths", "[unit][slow]")
{
	// The cases the review of #1863 named: eighths at 0.7 and 0.8 of the beats' weight at 84 and 88 BPM are plain
	// eighths, not fast swing, and a break of five seconds leaves the tempo of quarters at 124, 138 and 150 BPM and of
	// eighths at 0.4 at 150 BPM as it is, as it is heard without the rule for the level of the beats.
	for (const double bpm : {84.0, 88.0})
	{
		for (const double offbeat : {0.7, 0.8})
		{
			const double found = tempoOf(pulsesOf({bpm, offbeat, 0.0, {}}));
			UNSCOPED_INFO("eighths at " << offbeat << " at " << bpm << " BPM: " << found);
			CHECK(std::abs((found / bpm) - 1.0) < 0.03);
		}
	}
	for (const double bpm : {124.0, 138.0, 150.0})
	{
		const double found = tempoOf(pulsesOf({bpm, 0.0, 5.0, {}}));
		UNSCOPED_INFO("quarters with a break at " << bpm << " BPM: " << found);
		CHECK(std::abs((found / bpm) - 1.0) < 0.03);
	}
	{
		const double found = tempoOf(pulsesOf({150.0, 0.4, 5.0, {}}));
		UNSCOPED_INFO("eighths at 0.4 with a break at 150 BPM: " << found);
		CHECK(std::abs((found / 150.0) - 1.0) < 0.03);
	}
}

TEST_CASE("quarters that rest now and then are heard at their own tempo", "[unit][slow]")
{
	// The second review of #1863: quarters of one weight with nothing between them, a kick on every beat that leaves
	// a gap every two bars, are heard at their own tempo and not at half of it, however their rests lie: on every
	// sixth beat, on every eighth, or at random at about 15 %, at 124, 138 and 150 BPM. The beats without a sound of
	// a phrase's eighths have the weaker sounds of the offbeats around them, and these have sounds of their own
	// weight one beat and two beats around them.
	struct Kind
	{
		const char* name;
		LevelCase material;
	};
	for (const double bpm : {124.0, 138.0, 150.0})
	{
		const Kind kinds[] = {{"without rests", {bpm, 0.0, 0.0, {}}},
			{"resting on every sixth beat", {bpm, 0.0, 0.0, {6}}},
			{"resting on every eighth beat", {bpm, 0.0, 0.0, {8}}},
			{"resting at random at 15 per cent", {bpm, 0.0, 0.0, {}, 0.15, 7U}}};
		for (const Kind& each : kinds)
		{
			const double found = tempoOf(pulsesOf(each.material));
			UNSCOPED_INFO("quarters " << each.name << " at " << bpm << " BPM: " << found);
			CHECK(std::abs((found / bpm) - 1.0) < 0.03);
		}
	}
}
