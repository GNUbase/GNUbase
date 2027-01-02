// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/stripsections.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/engine.h"
#include "engine/graph/events.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

// The channel strip's dynamics with their side-chains, de-esser, envelope shaper, saturation and limiters, and its
// presets (#3370, docs/features/channel-strip.md).
using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;

namespace
{
	constexpr double g_rate = 48000.0;
	constexpr uint32_t g_block = 256;
	using Samples = std::vector<float>;

	double db(double gain)
	{
		return dsp::gainToDb(gain);
	}

	Samples sine(double frequency, double level, size_t frames = 24000)
	{
		Samples samples(frames);
		for (size_t i = 0; i < frames; ++i)
			samples[i] = static_cast<float>(
				dsp::dbToGain(level) * std::sin(2.0 * dsp::g_pi * frequency * static_cast<double>(i) / g_rate));
		return samples;
	}

	// The strip's sections after the plugin slots by themselves, fed with blocks.
	class Modules
	{
	public:
		// With a lane of the limiter's switch, a limiter that is off runs bypassed.
		explicit Modules(bool switchLane = false) : m_switchLane(switchLane) { m_sections.prepare(g_rate, g_block); }

		// Changes channel.set's strip from the next block on.
		void set(const Json& strip) { m_settings = sectionsFromJson({{"strip", strip}}, m_settings); }

		// sideChain: what every module's side-chain input gets, as long as the audio, or nothing.
		Samples play(Samples audio, Samples sideChain = {}, uint32_t block = g_block)
		{
			for (size_t at = 0; at < audio.size(); at += block)
			{
				graph::EventBuffer events(256);
				for (const processors::ParameterInfo& info : stripParameters())
				{
					graph::ProcessEvent event;
					event.type = graph::ProcessEvent::Type::Parameter;
					event.parameter = g_stripEvents + info.id;
					event.parameterValue = stripValue(m_settings, info.id);
					events.add(event);
				}
				float* const channels[1] = {audio.data() + at};
				const auto frames = static_cast<uint32_t>(std::min<size_t>(block, audio.size() - at));
				float* const sources[1] = {sideChain.empty() ? nullptr : sideChain.data() + at};
				const graph::AudioBus input = {sources, sideChain.empty() ? 0 : 1};
				const std::array<graph::AudioBus, g_stripSideChains.size()> inputs = {input, input, input};
				m_sections.processPost(events, m_settings.limiter.on || m_switchLane, channels, 1, frames, nullptr,
					inputs.data(), static_cast<int>(inputs.size()));
			}
			return audio;
		}

		float reduction(StripModule module) { return m_sections.reductions().readFrame().at(module).value_or(-1.0F); }

	private:
		StripSections m_sections;
		ChannelSections m_settings;
		bool m_switchLane;
	};

	Samples play(const Json& strip, const Samples& audio, const Samples& sideChain = {}, uint32_t block = g_block)
	{
		Modules modules;
		modules.set(strip);
		return modules.play(audio, sideChain, block);
	}

	double peak(const Samples& samples, size_t from, size_t to)
	{
		float highest = 0.0F;
		for (size_t i = from; i < to; ++i)
			highest = std::max(highest, std::abs(samples.at(i)));
		return db(highest);
	}

	// The level of a frequency in the second half of the samples, in dB: whole periods of 10 Hz multiples.
	double levelAt(const Samples& samples, double frequency)
	{
		double re = 0.0;
		double im = 0.0;
		const size_t from = samples.size() / 2;
		for (size_t i = from; i < samples.size(); ++i)
		{
			const double phase = 2.0 * dsp::g_pi * frequency * static_cast<double>(i) / g_rate;
			re += samples[i] * std::cos(phase);
			im += samples[i] * std::sin(phase);
		}
		return db(2.0 * std::hypot(re, im) / static_cast<double>(samples.size() - from));
	}

	Json deEsser(Json settings)
	{
		return {{"tools", {{"on", true}, {"type", "deEsser"}}}, {"deEsser", std::move(settings)}};
	}

	Json shaper(Json settings)
	{
		return {{"tools", {{"on", true}, {"type", "envelopeShaper"}}}, {"envelopeShaper", std::move(settings)}};
	}

	Json saturation(Json settings)
	{
		settings["on"] = true;
		return {{"saturation", std::move(settings)}};
	}

	Json gate(Json settings)
	{
		settings["on"] = true;
		return {{"gate", std::move(settings)}};
	}

	// A compressor of a type with its settings, which for the standard one are in compressor itself.
	Json compressor(const std::string& type, Json settings)
	{
		if (type == "standard")
		{
			settings["on"] = true;
			return {{"compressor", std::move(settings)}};
		}
		return {{"compressor", {{"on", true}, {"type", type}}}, {type + "Compressor", std::move(settings)}};
	}

	Json standardLimiter(Json settings)
	{
		return {{"limiter", {{"on", true}, {"type", "standard"}}}, {"standardLimiter", std::move(settings)}};
	}

	Json maximizer(Json settings)
	{
		return {{"limiter", {{"on", true}, {"type", "maximizer"}}}, {"maximizer", std::move(settings)}};
	}

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	// A noise burst, a chord and a quiet tail, a quarter of a second.
	Samples phrase()
	{
		Samples samples(12000);
		dsp::Random random(3370);
		for (size_t i = 0; i < samples.size(); ++i)
		{
			const double time = static_cast<double>(i) / g_rate;
			const double noise = time < 0.04 ? 0.4 * ((2.0 * random.uniform()) - 1.0) : 0.0;
			const double chord = std::sin(2.0 * dsp::g_pi * 220.0 * time) + std::sin(2.0 * dsp::g_pi * 554.0 * time);
			samples[i] = static_cast<float>(noise + (0.35 * chord * std::exp(-time * 12.0)));
		}
		return samples;
	}

	// The settings of a strip with something changed in each of its modules.
	Json changedStrip()
	{
		return {{"gate", {{"on", true}, {"threshold", -33.0}, {"filter", true}, {"filterFrequency", 900.0}}},
			{"compressor", {{"type", "vintage"}, {"autoMakeup", true}, {"sideChain", true}}},
			{"tubeCompressor", {{"drive", 4.0}, {"filterType", "highPass"}, {"ratio", "high"}}},
			{"vintageCompressor", {{"input", 12.0}, {"ratio", "8:1"}, {"punch", true}}},
			{"standardLimiter", {{"input", -3.0}, {"autoRelease", true}}},
			{"tools", {{"on", true}, {"type", "envelopeShaper"}}},
			{"deEsser", {{"autoThreshold", true}, {"lowFrequency", 4000.0}}}, {"envelopeShaper", {{"attack", 7.0}}},
			{"saturation", {{"on", true}, {"type", "tube"}, {"drive", 11.0}, {"autoGain", false}}},
			{"limiter", {{"type", "maximizer"}}},
			{"maximizer", {{"optimize", 5.0}, {"softClip", true}, {"mode", "modern"}}}};
	}
}

TEST_CASE("the strip's de-esser lowers its band while that is loud and leaves the rest as it is", "[unit]")
{
	const Json settings = {{"threshold", -30.0}, {"reduction", 50.0}};
	const auto level = [](const Json& strip, double frequency, double dbfs)
	{ return levelAt(play(strip, sine(frequency, dbfs)), frequency); };

	// 20 dB over the threshold in the band's middle: half of them go.
	const double half = level(deEsser(settings), 7750.0, -10.0);
	CHECK_THAT(half, WithinAbs(-20.0, 1.0));
	CHECK(level(deEsser({{"threshold", -30.0}, {"reduction", 100.0}}), 7750.0, -10.0) < half - 6.0);
	CHECK_THAT(level(deEsser({{"reduction", 0.0}}), 7750.0, -10.0), WithinAbs(-10.0, 0.01));
	CHECK_THAT(level(deEsser(settings), 7750.0, -35.0), WithinAbs(-35.0, 0.01)); // below the threshold
	CHECK_THAT(level(deEsser(settings), 500.0, -10.0), WithinAbs(-10.0, 0.1));   // below the band
	// The band goes where its edges are.
	CHECK_THAT(
		level(deEsser({{"threshold", -30.0}, {"lowFrequency", 1500.0}, {"highFrequency", 3000.0}}), 2120.0, -10.0),
		WithinAbs(-20.0, 1.0));

	// The automatic threshold follows the level, and leaves a signal below -30 dB alone.
	const Json automatic = deEsser({{"autoThreshold", true}, {"reduction", 100.0}});
	const double loud = level(automatic, 7750.0, -6.0) + 6.0;
	CHECK(loud < -6.0);
	CHECK_THAT(level(automatic, 7750.0, -24.0) + 24.0, WithinAbs(loud, 0.1));
	CHECK_THAT(level(automatic, 7750.0, -40.0), WithinAbs(-40.0, 0.01));

	// Solo plays the band only, Diff what is taken away.
	Json solo = settings;
	solo["solo"] = true;
	CHECK(level(deEsser(solo), 500.0, -10.0) < -45.0);
	CHECK_THAT(level(deEsser(solo), 7750.0, -10.0), WithinAbs(-10.0, 1.5));
	Json diff = settings;
	diff["diff"] = true;
	CHECK(level(deEsser(diff), 500.0, -10.0) < -40.0);
	CHECK_THAT(dsp::dbToGain(level(deEsser(diff), 7750.0, -10.0)),
		WithinAbs(dsp::dbToGain(-10.0) - dsp::dbToGain(half), 0.01));

	// It lets go over its release.
	Samples burst = sine(7750.0, -10.0, 24000);
	for (size_t i = 12000; i < burst.size(); ++i)
		burst[i] *= 0.05F; // below the threshold
	const auto after = [&burst](double release)
	{ return peak(play(deEsser({{"reduction", 100.0}, {"release", release}}), burst), 14400, 16800); };
	CHECK(after(1000.0) < after(1.0) - 6.0);

	Modules modules;
	modules.set(deEsser(settings));
	modules.play(sine(7750.0, -10.0));
	CHECK_THAT(modules.reduction(ToolsModule), WithinAbs(10.0, 1.0));
}

TEST_CASE("the strip's envelope shaper changes the attacks, the ends and the level of sounds", "[unit]")
{
	// A sound that starts at once and rings out.
	Samples hit = sine(1000.0, -20.0);
	for (size_t i = 0; i < hit.size(); ++i)
		hit[i] *= static_cast<float>(std::exp(-static_cast<double>(i) / 4800.0));
	const auto start = [](const Samples& samples) { return peak(samples, 0, 240); };
	const auto end = [](const Samples& samples) { return peak(samples, 14400, 16800); };
	const Samples plain = play(shaper({{"attack", 0.0}}), hit);
	CHECK(plain == hit);

	const Samples hard = play(shaper({{"attack", 12.0}}), hit);
	CHECK(start(hard) > start(hit) + 6.0);
	CHECK_THAT(end(hard), WithinAbs(end(hit), 0.5));
	CHECK(start(play(shaper({{"attack", 20.0}}), hit)) > start(hard) + 3.0);
	CHECK(start(play(shaper({{"attack", -20.0}}), hit)) < start(hit) - 6.0);
	const Samples longer = play(shaper({{"attack", 12.0}, {"attackLength", 200.0}}), hit);
	CHECK(peak(longer, 2400, 2880) > peak(hard, 2400, 2880) + 2.0);

	const Samples ringing = play(shaper({{"release", 12.0}}), hit);
	CHECK(end(ringing) > end(hit) + 3.0);
	CHECK_THAT(start(ringing), WithinAbs(start(hit), 0.5));
	CHECK(end(play(shaper({{"release", -20.0}}), hit)) < end(hit) - 6.0);
	CHECK_THAT(start(play(shaper({{"output", -9.0}}), hit)), WithinAbs(start(hit) - 9.0, 0.01));
}

TEST_CASE("the strip's saturation makes a tape's or a tube's overtones", "[unit]")
{
	const Samples tone = sine(1000.0, -12.0);
	const Samples tape = play(saturation({{"drive", 12.0}}), tone);
	CHECK(levelAt(tape, 3000.0) > levelAt(tape, 1000.0) - 30.0);
	CHECK(levelAt(tape, 2000.0) < -100.0); // odd ones only
	const Samples tube = play(saturation({{"type", "tube"}, {"drive", 12.0}}), tone);
	CHECK(levelAt(tube, 2000.0) > levelAt(tube, 1000.0) - 30.0);
	double sum = 0.0; // it leaves no offset
	for (size_t i = 12000; i < tube.size(); ++i)
		sum += tube[i];
	CHECK_THAT(sum / 12000.0, WithinAbs(0.0, 0.01));

	// More drive makes more of them, and so do two tape machines from the same drive.
	CHECK(levelAt(play(saturation({{"drive", 24.0}}), tone), 3000.0) > levelAt(tape, 3000.0) + 6.0);
	CHECK(levelAt(play(saturation({{"drive", 12.0}, {"dual", true}}), tone), 3000.0) != levelAt(tape, 3000.0));

	// Auto Gain takes half of the drive back; a quiet signal shows it, as the curve doesn't lower that.
	const Samples quiet = sine(1000.0, -60.0);
	CHECK_THAT(levelAt(play(saturation({{"drive", 12.0}}), quiet), 1000.0), WithinAbs(-54.0, 0.01));
	CHECK_THAT(levelAt(play(saturation({{"drive", 12.0}, {"dual", true}}), quiet), 1000.0), WithinAbs(-54.0, 0.01));
	CHECK_THAT(
		levelAt(play(saturation({{"drive", 12.0}, {"autoGain", false}}), quiet), 1000.0), WithinAbs(-48.0, 0.01));
	CHECK_THAT(levelAt(play(saturation({{"type", "tube"}, {"drive", 12.0}, {"output", -6.0}}), quiet), 1000.0),
		WithinAbs(-54.0, 0.02));

	// The filters after the curve: a shelf at 100 Hz and a cut of 12 dB per octave.
	const auto filtered = [](double frequency, Json settings)
	{
		settings["drive"] = 0.0;
		return levelAt(play(saturation(std::move(settings)), sine(frequency, -60.0)), frequency) + 60.0;
	};
	CHECK_THAT(filtered(30.0, {{"lowFilter", 6.0}}), WithinAbs(6.0, 0.6));
	CHECK_THAT(filtered(2000.0, {{"lowFilter", 6.0}}), WithinAbs(0.0, 0.1));
	CHECK_THAT(filtered(4000.0, {{"highFilter", 2000.0}}), WithinAbs(-12.3, 1.0));
	CHECK_THAT(filtered(15000.0, {{"highFilter", 20000.0}}), WithinAbs(0.0, 0.001));

	Modules modules;
	modules.set(saturation({{"drive", 24.0}}));
	modules.play(sine(1000.0, 0.0));
	CHECK_THAT(modules.reduction(SaturationModule), WithinAbs(24.0, 0.1));
}

TEST_CASE("the strip's maximizer raises the level up to its output", "[unit]")
{
	const Samples tone = sine(1000.0, -12.0);
	const auto level = [](const Samples& samples) { return peak(samples, samples.size() / 2, samples.size()); };
	CHECK_THAT(level(play(maximizer({{"optimize", 6.0}}), tone)), WithinAbs(-6.0, 0.01));
	const Samples loud = play(maximizer({{"optimize", 24.0}, {"output", -3.0}}), tone);
	CHECK_THAT(level(loud), WithinAbs(-3.0, 0.01));
	CHECK(peak(loud, 0, loud.size()) <= -3.0 + 1e-4);
	// Its settings aren't the brickwall limiter's.
	Json strip = maximizer({{"optimize", 6.0}});
	strip["limiter"]["threshold"] = -30.0;
	CHECK_THAT(level(play(strip, tone)), WithinAbs(-6.0, 0.01));
	strip["limiter"]["type"] = "brickwall";
	CHECK_THAT(level(play(strip, tone)), WithinAbs(-30.0, 0.01));

	// The mix is between the limited signal and the input, both 1 ms late.
	const Samples dry = play(maximizer({{"optimize", 24.0}, {"mix", 0.0}}), tone);
	for (size_t i = 0; i < 1000; ++i)
		CHECK_THAT(dry[i], WithinAbs(i < 48 ? 0.0F : tone[i - 48], 1e-6));
	const double mixed = level(play(maximizer({{"optimize", 24.0}, {"mix", 50.0}, {"output", 0.0}}), tone));
	CHECK_THAT(dsp::dbToGain(mixed), WithinAbs((1.0 + dsp::dbToGain(-12.0)) / 2.0, 0.01));

	// Soft Clip makes overtones below the output, never leaves it, and passes quiet signals.
	const Samples soft = play(maximizer({{"optimize", 12.0}, {"softClip", true}}), tone);
	const Samples hard = play(maximizer({{"optimize", 12.0}}), tone);
	CHECK(levelAt(soft, 3000.0) > levelAt(hard, 3000.0) + 20.0);
	CHECK(peak(play(maximizer({{"optimize", 24.0}, {"softClip", true}, {"output", -3.0}}), tone), 0, tone.size()) <=
		-3.0 + 1e-4);
	CHECK_THAT(level(play(maximizer({{"softClip", true}}), sine(1000.0, -50.0))), WithinAbs(-50.0, 0.01));
}

TEST_CASE("a change of the maximizer's Optimize leaves the input's share alone", "[unit]")
{
	// The input alone, 1 ms late: mixed in at 100 %, or past a limiter that a lane of its switch holds off.
	const bool bypassed = GENERATE(false, true);
	CAPTURE(bypassed);
	const Samples tone = sine(1000.0, -12.0, 9600);
	Json strip = maximizer({{"optimize", 0.0}, {"mix", bypassed ? 100.0 : 0.0}});
	strip["limiter"]["on"] = !bypassed;
	Modules modules(true);
	modules.set(strip);
	Samples played = modules.play(tone);
	for (const double optimize : {24.0, 0.0})
	{
		modules.set({{"maximizer", {{"optimize", optimize}}}});
		const Samples next = modules.play(tone); // whole periods, so it goes on where the last one ended
		played.insert(played.end(), next.begin(), next.end());
	}
	Samples expected(48, 0.0F);
	for (int i = 0; i < 3; ++i)
		expected.insert(expected.end(), tone.begin(), tone.end());
	expected.resize(played.size());
	CHECK((played == expected)); // bit for bit; in brackets, so that a failure does not list every sample
}

TEST_CASE("the strip's tube and vintage compressors are driven by their input gain", "[unit]")
{
	const auto type = GENERATE(as<std::string>{}, "tube", "vintage");
	CAPTURE(type);
	// The steady level of a sine at -40 dB, which with an input gain of 40 dB is 20 dB over the threshold of -20 dB.
	const Samples tone = sine(1000.0, -40.0);
	const auto level = [&](Json settings)
	{
		settings.merge_patch({{"release", 1000.0}, {"mix", settings.value("mix", 100.0)}});
		if (type == "tube")
			settings["drive"] = settings.value("drive", 0.0);
		return levelAt(play(compressor(type, settings), tone), 1000.0);
	};
	CHECK_THAT(level({{"input", 0.0}}), WithinAbs(-40.0, 0.01)); // not over it
	const std::vector<std::pair<const char*, double>> ratios = type == "tube"
		? std::vector<std::pair<const char*, double>>{{"low", 3.0}, {"high", 10.0}}
		: std::vector<std::pair<const char*, double>>{{"2:1", 2.0}, {"4:1", 4.0}, {"8:1", 8.0}, {"20:1", 20.0}};
	for (const auto& [name, ratio] : ratios)
	{
		CAPTURE(name);
		CHECK_THAT(level({{"input", 40.0}, {"ratio", name}}), WithinAbs(-20.0 + (20.0 / ratio), 0.5));
	}
	CHECK_THAT(level({{"input", 0.0}, {"output", -12.0}}), WithinAbs(-52.0, 0.01));
	CHECK_THAT(level({{"input", 40.0}, {"mix", 0.0}}), WithinAbs(-40.0, 0.01));

	Modules modules;
	modules.set(compressor(type, {{"input", 40.0}, {"release", 1000.0}}));
	modules.play(tone);
	CHECK_THAT(modules.reduction(CompressorModule), WithinAbs(type == "tube" ? 13.3 : 10.0, 0.6));

	// The threshold stays at -20 dB behind an input gain that lowers: a full level at -24 dB loses what -24 dB does.
	const auto lowered = [&type](double tone, double input)
	{
		Json settings = {
			{"input", input}, {"ratio", type == "tube" ? "high" : "20:1"}, {"release", 1000.0}, {"mix", 100.0}};
		if (type == "tube")
			settings["drive"] = 0.0;
		return levelAt(play(compressor(type, settings), sine(1000.0, tone)), 1000.0);
	};
	CHECK_THAT(lowered(0.0, -24.0), WithinAbs(lowered(-24.0, 0.0), 0.01));
}

TEST_CASE("the strip's tube compressor makes a tube's overtones, which Character moves to the highs", "[unit]")
{
	const auto overtone = [](double frequency, Json settings)
	{
		settings.merge_patch({{"mix", 100.0}, {"release", 1000.0}});
		const Samples played = play(compressor("tube", settings), sine(frequency, -20.0));
		return levelAt(played, 2.0 * frequency) - levelAt(played, frequency);
	};
	CHECK(overtone(1000.0, {{"drive", 0.0}}) < -90.0);
	CHECK(overtone(1000.0, {{"drive", 12.0}}) > -40.0);
	CHECK(overtone(1000.0, {{"drive", 20.0}}) > overtone(1000.0, {{"drive", 12.0}}) + 6.0);
	CHECK(overtone(50.0, {{"drive", 12.0}, {"character", 100.0}}) < overtone(50.0, {{"drive", 12.0}}) - 6.0);
	CHECK(overtone(6000.0, {{"drive", 12.0}, {"character", 100.0}}) > overtone(6000.0, {{"drive", 12.0}}) + 2.0);
}

TEST_CASE("the strip's vintage compressor lets the start of a sound through with Punch", "[unit]")
{
	const auto played = [](bool punch)
	{
		return play(compressor("vintage", {{"input", 20.0}, {"ratio", "20:1"}, {"attack", 0.1}, {"punch", punch}}),
			sine(1000.0, -20.0));
	};
	const Samples plain = played(false);
	const Samples punchy = played(true);
	CHECK(peak(punchy, 0, 240) > peak(plain, 48, 240) + 6.0);
	CHECK_THAT(peak(punchy, 12000, 24000), WithinAbs(peak(plain, 12000, 24000), 0.1));
}

TEST_CASE("the strip's automatic release is short after a hit and long after a held sound", "[unit]")
{
	// A loud sound of some length, then a quiet one that the compressor or limiter doesn't touch: how much of it is
	// missing 50 ms on. The gate lets the loud one in only: how much of the quiet one is still heard then.
	const auto after = [](const Json& strip, size_t length)
	{
		Samples samples = sine(1000.0, 0.0, 28800);
		for (size_t i = 0; i < samples.size(); ++i)
			samples[i] *= i < length ? 1.0F : 0.01F;
		const Samples played = play(strip, samples);
		return peak(played, length + 2400, length + 2640) + 40.0;
	};
	const auto automatic = [](Json strip, const char* module)
	{
		strip[module]["autoRelease"] = true;
		return strip;
	};
	constexpr size_t hit = 480;
	constexpr size_t held = 24000;
	for (const auto& [name, strip, module] :
		{std::tuple{"standard", compressor("standard", {{"threshold", -30.0}, {"attack", 0.1}, {"release", 2000.0}}),
			 "compressor"},
			std::tuple{"tube", compressor("tube", {{"input", 20.0}, {"mix", 100.0}, {"attack", 0.1}, {"drive", 0.0}}),
				"tubeCompressor"},
			std::tuple{"vintage", compressor("vintage", {{"input", 20.0}, {"ratio", "8:1"}, {"attack", 0.1}}),
				"vintageCompressor"},
			std::tuple{
				"brickwall", Json{{"limiter", {{"on", true}, {"threshold", -20.0}, {"release", 1000.0}}}}, "limiter"},
			std::tuple{
				"standard limiter", standardLimiter({{"output", -20.0}, {"release", 1000.0}}), "standardLimiter"}})
	{
		CAPTURE(name);
		const Json released = automatic(strip, module);
		CHECK(after(released, hit) > after(released, held) + 3.0);
		CHECK(after(released, hit) > after(strip, hit) + 1.0);
	}
	const Json closing = automatic(gate({{"threshold", -20.0}, {"release", 4000.0}}), "gate");
	CHECK(after(closing, hit) < after(closing, held) - 3.0);
}

TEST_CASE("the strip's automatic makeup gives back half of what a full level loses", "[unit]")
{
	Json settings = {{"threshold", -20.0}, {"ratio", 4.0}, {"makeup", 20.0}, {"autoMakeup", true}};
	const Samples quiet = sine(1000.0, -60.0);
	CHECK_THAT(levelAt(play(compressor("standard", settings), quiet), 1000.0), WithinAbs(-52.5, 0.01));
	settings["autoMakeup"] = false;
	CHECK_THAT(levelAt(play(compressor("standard", settings), quiet), 1000.0), WithinAbs(-40.0, 0.01));
}

TEST_CASE("the strip's gate and tube compressor detect what their filter lets through, and Listen plays it", "[unit]")
{
	const auto played = [](const Json& strip, double frequency)
	{ return levelAt(play(strip, sine(frequency, -10.0)), frequency); };
	const Json filter = {{"filter", true}, {"filterFrequency", 4000.0}, {"filterQ", 4.0}};
	Json gated = gate({{"threshold", -20.0}, {"range", -60.0}});
	CHECK_THAT(played(gated, 100.0), WithinAbs(-10.0, 0.1));
	gated["gate"].update(filter);
	CHECK_THAT(played(gated, 100.0), WithinAbs(-70.0, 0.5));
	CHECK_THAT(played(gated, 4000.0), WithinAbs(-10.0, 0.1));
	gated["gate"]["listen"] = true;
	CHECK(played(gated, 100.0) < -40.0);
	CHECK(played(gated, 100.0) > -60.0); // not the gate's output
	CHECK_THAT(played(gated, 4000.0), WithinAbs(-10.0, 0.1));

	// The low-pass filter keeps the highs from compressing, the high-pass filter the lows.
	Json tube = compressor("tube", {{"input", 20.0}, {"mix", 100.0}, {"drive", 0.0}, {"ratio", "high"}});
	const double compressed = played(tube, 200.0);
	tube["tubeCompressor"].update({{"filter", true}, {"filterFrequency", 1000.0}, {"filterType", "lowPass"}});
	CHECK_THAT(played(tube, 200.0), WithinAbs(compressed, 0.5));
	CHECK_THAT(played(tube, 12000.0), WithinAbs(10.0, 0.5));
	tube["tubeCompressor"]["filterType"] = "highPass";
	CHECK_THAT(played(tube, 100.0), WithinAbs(10.0, 0.5));
	CHECK_THAT(played(tube, 12000.0), WithinAbs(compressed, 0.5));
}

TEST_CASE("the strip's dynamics go by their side-chain input while that is on and has a source", "[unit]")
{
	const Samples quiet = sine(7750.0, -50.0);
	const Samples loud = sine(7750.0, -6.0);
	// Each module leaves the quiet signal as it is, or shut out, unless the loud one drives it.
	for (const auto& [name, strip, module, change] :
		{std::tuple{"gate", gate({{"threshold", -20.0}, {"range", -40.0}}), "gate", 40.0},
			std::tuple{"compressor",
				compressor("standard", {{"threshold", -26.0}, {"ratio", 20.0}, {"release", 1000.0}}), "compressor",
				-19.0},
			std::tuple{
				"tube", compressor("tube", {{"mix", 100.0}, {"drive", 0.0}, {"ratio", "high"}}), "compressor", -12.6},
			std::tuple{"vintage", compressor("vintage", {{"ratio", "20:1"}}), "compressor", -13.3},
			std::tuple{"de-esser", deEsser({{"threshold", -26.0}, {"reduction", 50.0}}), "tools", -10.0}})
	{
		CAPTURE(name);
		const double alone = levelAt(play(strip, quiet), 7750.0);
		CHECK(play(strip, quiet, loud) == play(strip, quiet)); // off
		Json on = strip;
		on[module]["sideChain"] = true;
		CHECK(play(on, quiet) == play(strip, quiet)); // without a source
		CHECK_THAT(levelAt(play(on, quiet, loud), 7750.0) - alone, WithinAbs(change, 1.0));
	}
	// The envelope shaper raises what plays while the side-chain's sound starts.
	Samples start(24000, 0.0F);
	std::copy(loud.begin(), loud.begin() + 12000, start.begin() + 12000);
	Json shaped = shaper({{"attack", 20.0}});
	shaped["tools"]["sideChain"] = true;
	const Samples played = play(shaped, quiet, start);
	CHECK(peak(played, 12000, 12240) > peak(quiet, 12000, 12240) + 6.0);
	CHECK_THAT(peak(played, 9600, 11900), WithinAbs(-50.0, 0.1));
	// The gate's filter is on the side-chain input too.
	Json filtered = gate({{"threshold", -20.0}, {"range", -40.0}, {"sideChain", true}, {"filter", true},
		{"filterFrequency", 200.0}, {"filterQ", 2.0}});
	CHECK_THAT(levelAt(play(filtered, quiet, loud), 7750.0), WithinAbs(-90.0, 1.0));
	filtered["gate"]["filterFrequency"] = 7750.0;
	CHECK_THAT(levelAt(play(filtered, quiet, loud), 7750.0), WithinAbs(-50.0, 0.1));
}

TEST_CASE("the strip's standard limiter raises by its input gain and holds its output", "[unit]")
{
	const Samples tone = sine(1000.0, -12.0);
	const auto level = [](const Samples& samples) { return peak(samples, samples.size() / 2, samples.size()); };
	CHECK_THAT(level(play(standardLimiter({{"input", 6.0}}), tone)), WithinAbs(-6.0, 0.01));
	CHECK_THAT(level(play(standardLimiter({{"input", -6.0}}), tone)), WithinAbs(-18.0, 0.01));
	const Samples loud = play(standardLimiter({{"input", 24.0}, {"output", -3.0}, {"autoRelease", true}}), tone);
	CHECK_THAT(level(loud), WithinAbs(-3.0, 0.05));
	CHECK(peak(loud, 0, loud.size()) <= -3.0 + 1e-4);
}

TEST_CASE("the strip's maximizer recovers faster in its modern mode", "[unit]")
{
	// A loud start, then a level that needs no limiting.
	Samples burst = sine(1000.0, 0.0, 9600);
	for (size_t i = 2400; i < burst.size(); ++i)
		burst[i] *= 0.1F;
	const auto played = [&burst](const char* mode, double release, double recover)
	{
		return play(maximizer({{"optimize", 12.0}, {"mode", mode}, {"release", release}, {"recover", recover}}), burst);
	};
	const auto behind = [](const Samples& samples) { return peak(samples, 3360, 3600); };
	const Samples classic = played("classic", 500.0, 100.0); // which has neither setting
	CHECK((classic == played("modern", 50.0, 0.0)));
	CHECK(behind(played("modern", 500.0, 0.0)) < behind(classic) - 2.0);
	const Samples recovered = played("modern", 500.0, 80.0);
	CHECK(behind(recovered) > behind(played("modern", 500.0, 0.0)) + 3.0);
	CHECK(peak(recovered, 0, recovered.size()) <= 1e-4);
}

TEST_CASE("the strip's dynamics play the same in blocks of any size, and as in their golden file", "[unit]")
{
	const Samples source = phrase();
	const Samples sideChain(source.rbegin(), source.rend());
	Samples all;
	Json gated = gate({{"threshold", -18.0}, {"autoRelease", true}, {"filter", true}, {"filterFrequency", 300.0}});
	gated["gate"]["sideChain"] = true;
	for (const Json& strip :
		{gated, compressor("standard", {{"threshold", -24.0}, {"autoRelease", true}, {"autoMakeup", true}}),
			compressor("tube",
				{{"input", 12.0}, {"drive", 9.0}, {"character", 60.0}, {"mix", 80.0}, {"filter", true},
					{"filterType", "highPass"}, {"output", -6.0}}),
			compressor("vintage",
				{{"input", 15.0}, {"output", -6.0}, {"ratio", "8:1"}, {"attack", 0.5}, {"punch", true},
					{"autoRelease", true}}),
			standardLimiter({{"input", 12.0}, {"output", -2.0}, {"autoRelease", true}}),
			maximizer({{"optimize", 12.0}, {"output", -1.0}, {"mode", "modern"}, {"release", 200.0}})})
	{
		INFO(strip.dump());
		const Samples played = play(strip, source, sideChain);
		CHECK((play(strip, source, sideChain, 100) == played));
		all.insert(all.end(), played.begin(), played.end());
	}
	const gnubase::test::AudioDiff diff =
		gnubase::test::compareWithGolden("strip-dynamics", {all, 1, static_cast<int>(g_rate)}, 1e-5F);
	INFO(diff.report);
	CHECK(diff.equal);
}

TEST_CASE("the strip's modules fade in and out, and a tool gives way to the other", "[unit]")
{
	const Samples tone = sine(7750.0, -10.0, 9600);
	const auto largestStep = [](const Samples& before, const Samples& after)
	{
		double largest = std::abs(after.front() - before.back());
		for (size_t i = 1; i < after.size(); ++i)
			largest = std::max(largest, static_cast<double>(std::abs(after[i] - after[i - 1])));
		return largest;
	};
	Modules modules;
	modules.set({{"tools", {{"on", false}}}});
	const Samples off = modules.play(tone);
	CHECK(off == tone); // nothing that is off touches the sound
	const double allowed = largestStep(tone, tone) * 1.3;
	Samples last = off;
	Json tools = deEsser({{"reduction", 100.0}});
	tools["saturation"] = {{"on", true}, {"drive", 0.0}};
	tools["envelopeShaper"] = {{"output", -12.0}};
	tools.update(compressor("standard", {{"threshold", -30.0}}));
	Json other = tools;
	other["tools"]["type"] = "envelopeShaper";
	other.update(compressor("tube", {{"output", -6.0}}));
	Json third = other;
	third.update(compressor("vintage", {{"output", -12.0}}));
	const Json none = {{"tools", {{"on", false}}}, {"saturation", {{"on", false}}}, {"compressor", {{"on", false}}}};
	for (const Json& settings : {tools, other, third, none})
	{
		INFO(settings.dump());
		modules.set(settings);
		const Samples next = modules.play(tone);
		CHECK(largestStep(last, next) < allowed);
		last = next;
	}
	CHECK(std::equal(last.end() - 4800, last.end(), tone.end() - 4800)); // off again, bit for bit
}

TEST_CASE("the strip's modules sound as in their golden file", "[unit]")
{
	Samples all;
	for (const Json& strip : {deEsser({{"threshold", -36.0}, {"reduction", 80.0}}), deEsser({{"autoThreshold", true}}),
			 shaper({{"attack", 9.0}, {"release", -6.0}, {"output", -3.0}}),
			 saturation({{"drive", 14.0}, {"dual", true}, {"lowFilter", 3.0}, {"highFilter", 9000.0}}),
			 saturation({{"type", "tube"}, {"drive", 10.0}, {"output", -8.0}}),
			 maximizer({{"optimize", 9.0}, {"output", -1.0}}),
			 maximizer({{"optimize", 9.0}, {"output", -1.0}, {"softClip", true}, {"mix", 70.0}})})
	{
		const Samples played = play(strip, phrase());
		all.insert(all.end(), played.begin(), played.end());
	}
	const gnubase::test::AudioDiff diff =
		gnubase::test::compareWithGolden("strip-modules", {all, 1, static_cast<int>(g_rate)}, 1e-5F);
	INFO(diff.report);
	CHECK(diff.equal);
}

TEST_CASE("channel.set and bus.set change, check, undo and save the strip's modules", "[integration]")
{
	Engine engine;
	Client client(engine);
	const Json channel = run(client, "track.add", {{"type", "audio"}}).at("channel");
	const Json bus = run(client, "project.get").at("busses").at(0);
	const bool onBus = GENERATE(false, true);
	const char* const command = onBus ? "bus.set" : "channel.set";
	const char* const key = onBus ? "bus" : "channel";
	const Json& initial = onBus ? bus : channel;
	const Json strip = initial.at("strip");
	CHECK(strip.at("tools") == Json{{"on", false}, {"type", "deEsser"}, {"sideChain", false}});
	CHECK(strip.at("compressor").at("type") == "standard");
	CHECK(strip.at("saturation").at("type") == "tape");
	CHECK(strip.at("limiter").at("type") == "brickwall");

	const auto call = [&](const Json& settings)
	{ return client.call(command, {{key, initial.at("id")}, {"strip", settings}}); };
	const Json changed = call(changedStrip()).value.at(key).at("strip");
	Json expected = strip;
	expected.merge_patch(changedStrip());
	CHECK(changed == expected);
	const Json project = run(client, "project.get");

	CHECK_THAT(call({{"tools", {{"type", "gate"}}}}).error, ContainsSubstring("strip.tools.type"));
	CHECK_THAT(call({{"deEsser", {{"reduction", 101.0}}}}).error,
		ContainsSubstring("strip.deEsser.reduction must be at most 100"));
	CHECK_THAT(call({{"envelopeShaper", {{"attackLength", 1.0}}}}).error, ContainsSubstring("must be at least 5"));
	CHECK_THAT(call({{"saturation", {{"dual", 1}}}}).error, ContainsSubstring("strip.saturation.dual must be boolean"));
	CHECK(!call({{"maximizer", {{"ratio", 1.0}}}}).ok());
	CHECK_THAT(call({{"compressor", {{"type", "opto"}}}}).error, ContainsSubstring("strip.compressor.type"));
	CHECK(run(client, "project.get") == project);
	run(client, "history.undo");
	CHECK(run(client, "project.get").at(onBus ? "busses" : "channels").at(0).at("strip") == strip);
	run(client, "history.redo");

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "modules.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at(onBus ? "busses" : "channels").at(0).at("strip") == changed);
	// A project from before them has them off.
	Json legacy = {{"strip", changed}};
	for (const char* module : {"tools", "deEsser", "envelopeShaper", "saturation", "maximizer", "tubeCompressor",
			 "vintageCompressor", "standardLimiter"})
		legacy["strip"].erase(module);
	for (const char* setting :
		{"type", "autoRelease", "autoMakeup", "filter", "filterFrequency", "filterQ", "listen", "sideChain"})
		for (const char* module : {"gate", "compressor", "limiter"})
			legacy["strip"][module].erase(setting);
	CHECK(sectionsFromJson(legacy).modules == StripModules{});
}

TEST_CASE("the strip's modules are parameters that automation plays and link groups pass on", "[integration]")
{
	Engine engine;
	Client client(engine);
	const auto addTrack = [&client] { return run(client, "track.add", {{"type", "audio"}}); };
	const Json track = addTrack();
	const Json channel = track.at("channel").at("id");
	const Json other = addTrack().at("channel").at("id");
	const auto target = [](uint32_t id) { return Json{{"type", "strip"}, {"parameter", id}}; };

	// Every setting has a parameter, whose value is the setting's.
	run(client, "channel.set", {{"channel", channel}, {"strip", changedStrip()}});
	const Json strip = run(client, "project.get").at("channels").at(0).at("strip");
	const Json parameters = run(client, "parameter.list", {{"channel", channel}}).at("parameters");
	for (const StripField& field : g_stripFields)
	{
		INFO(field.module << "." << field.key);
		const auto found = std::find_if(parameters.begin(), parameters.end(),
			[&](const Json& each)
			{
				return each.at("target") ==
					run(client, "parameter.get", {{"channel", channel}, {"target", target(field.id)}})
						.at("parameter")
						.at("target");
			});
		REQUIRE(found != parameters.end());
		const Json& setting = strip.at(field.module).at(field.key);
		if (setting.is_string())
			CHECK(field.choices.at(found->at("value").get<size_t>()) == setting.get<std::string>());
		else if (setting.is_boolean())
			CHECK((found->at("value") == 1.0) == setting.get<bool>());
		else
			CHECK(found->at("value") == setting);
	}

	run(client, "linkGroup.add", {{"channels", {channel, other}}, {"dynamics", true}});
	run(client, "parameter.set",
		{{"channel", channel}, {"target", target(StripParameter::SaturationDrive)}, {"value", 15.0}});
	run(client, "parameter.set", {{"channel", channel}, {"target", target(StripParameter::ToolsType)}, {"value", 0.0}});
	const Json linked = run(client, "project.get").at("channels").at(1).at("strip");
	CHECK(linked.at("saturation").at("drive") == 10.0); // by as much as it moved
	CHECK(linked.at("tools").at("type") == "deEsser");

	// Its lanes are among the strip's targets, and a switch's lane plays: the shaper's output takes the level down.
	const Json targets = run(client, "automationLane.targets", {{"track", track.at("track").at("id")}}).at("targets");
	const auto tools =
		std::find_if(targets.begin(), targets.end(), [](const Json& each) { return each.at("name") == "Tools"; });
	REQUIRE(tools != targets.end());
	CHECK(tools->at("group") == "Strip");
	CHECK(tools->at("parameterGroup") == "dynamics");
}

TEST_CASE("a lane of a strip module's switch switches it at its points", "[integration]")
{
	Engine engine;
	Client client(engine);
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const Json channel = added.at("channel").at("id");
	run(client, "channel.set",
		{{"channel", channel}, {"monitor", true},
			{"strip", {{"tools", {{"type", "envelopeShaper"}}}, {"envelopeShaper", {{"output", -12.0}}}}}});
	const Json lane = run(client, "automationLane.add",
		{{"track", added.at("track").at("id")},
			{"target", {{"type", "strip"}, {"parameter", StripParameter::ToolsOn}}}})
						  .at("lane")
						  .at("id");
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}}, {{"position", gnubase::test::ticks(24000)}, {"value", 1.0}}}}});
	run(client, "audio.setDevice",
		{{"sampleRate", g_rate}, {"blockSize", g_block}, {"captureSeconds", 10},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 1000.0}, {"Level", 0.5}}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 48000}});
	const auto level = [&client](int64_t start)
	{
		return run(client, "audio.analyze", {{"channels", {0}}, {"start", start}, {"frames", 9600}})
			.at("channels")
			.at(0)
			.at("peak")
			.get<double>();
	};
	const auto captured = run(client, "audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>();
	CHECK_THAT(level(captured - 36000), WithinAbs(0.5, 0.001));
	CHECK_THAT(level(captured - 12000), WithinAbs(0.5 * dsp::dbToGain(-12.0), 0.001));
}

TEST_CASE("channel.setSideChain gives a strip's dynamics sources, which play, save and go with their channel",
	"[integration]")
{
	Engine engine;
	Client client(engine);
	const auto addTrack = [&client](const char* type = "audio")
	{ return run(client, "track.add", {{"type", type}}).at("channel").at("id"); };
	const Json source = addTrack();
	const Json channel = addTrack();
	const Json midi = addTrack("midi");
	const Json bus = run(client, "project.get").at("busses").at(0).at("id");
	const auto sources = [](const Json& from, uint32_t input = 1, bool preFader = false)
	{ return Json::array({{{"input", input}, {"channel", from}, {"level", 0.0}, {"preFader", preFader}}}); };
	const auto set = [&](const Json& sideChain, const Json& to)
	{ return client.call("channel.setSideChain", {{"channel", to}, {"sideChain", sideChain}}); };
	const auto stored = [&client](const Json& id)
	{
		const Json project = run(client, "project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id") == id)
				return each.value("stripSideChain", Json::array());
		return Json();
	};

	// Both tracks play the input's sine, the second one 24 dB lower and compressed by the first one, which is silent.
	run(client, "channel.set", {{"channel", source}, {"monitor", true}, {"output", 0}});
	run(client, "channel.set",
		{{"channel", channel}, {"monitor", true}, {"pre", {{"gain", -24.0}}},
			{"strip",
				{{"compressor",
					{{"on", true}, {"threshold", -20.0}, {"ratio", 20.0}, {"attack", 1.0}, {"release", 100.0},
						{"sideChain", true}}}}}});
	run(client, "audio.setDevice",
		{{"sampleRate", g_rate}, {"blockSize", g_block}, {"captureSeconds", 20},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 1000.0}, {"Level", 0.5}}}}}});
	const auto level = [&client]
	{
		run(client, "audio.render", {{"frames", 48000}});
		const auto captured = run(client, "audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>();
		return db(run(client, "audio.analyze", {{"channels", {0}}, {"start", captured - 9600}, {"frames", 9600}})
				.at("channels")
				.at(0)
				.at("peak")
				.get<double>());
	};
	const double alone = level();
	CHECK_THAT(alone, WithinAbs(db(0.5) - 24.0, 0.1));
	const double reduction = (20.0 + db(0.5)) * 0.95;
	REQUIRE(set(sources(source), channel).ok());
	CHECK_THAT(level(), WithinAbs(alone - reduction, 0.5));
	// A source before its channel's fader doesn't follow that.
	run(client, "channel.set", {{"channel", source}, {"volume", -100.0}});
	CHECK_THAT(level(), WithinAbs(alone, 0.1));
	REQUIRE(set(sources(source, 1, true), channel).ok());
	CHECK_THAT(level(), WithinAbs(alone - reduction, 0.5));
	// Another module's source isn't the compressor's.
	REQUIRE(set(sources(source, 0, true), channel).ok());
	CHECK_THAT(level(), WithinAbs(alone, 0.1));
	run(client, "history.undo");

	const Json routing = run(client, "channel.sideChainRouting", {{"channel", channel}});
	REQUIRE(routing.at("inputs").size() == 3);
	CHECK(routing.at("inputs").at(1) == Json{{"input", 1}, {"name", "compressor"}, {"enabled", true}});
	CHECK(routing.at("inputs").at(2).at("enabled") == false);
	REQUIRE(routing.at("routes").size() == 1);
	CHECK(routing.at("routes").at(0).at("channel") == source);

	const Json before = run(client, "project.get");
	const auto refused = [&](const Json& sideChain, const Json& to, const char* reason)
	{ CHECK_THAT(set(sideChain, to).error, ContainsSubstring(reason)); };
	refused(sources(source, 3), channel, "inputs 0 to 2");
	refused(sources(channel), source, "would make a loop");
	refused(sources(channel), channel, "would make a loop");
	refused(sources(midi), channel, "MIDI channel");
	refused(sources(source), midi, "has no audio");
	refused(sources(source), bus, "no channel");
	CHECK(!client.call("channel.set", {{"channel", channel}, {"output", source}}).ok());
	CHECK(run(client, "project.get") == before);

	// The copy of a track has none; a saved project has them, and they go with their channel.
	const Json kept = stored(channel);
	REQUIRE(kept.size() == 1);
	const auto trackOf = [&before](const Json& id)
	{
		for (const Json& each : before.at("channels"))
			if (each.at("id") == id)
				return each.at("track");
		return Json();
	};
	const Json copied = run(client, "track.duplicate", {{"track", trackOf(channel)}}).at("track").at("channel");
	CHECK(stored(copied).empty());
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "sidechain.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(stored(channel) == kept);
	run(client, "track.remove", {{"track", trackOf(source)}});
	CHECK(stored(channel).empty());
	run(client, "history.undo");
	CHECK(stored(channel) == kept);
}

TEST_CASE("strip presets keep a channel's strip and give it to others", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json source = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id");
	const Json channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id");
	const Json bus = run(client, "project.get").at("busses").at(0).at("id");
	const Json midi = run(client, "track.add", {{"type", "midi"}}).at("channel").at("id");
	CHECK(run(client, "channel.stripPresets").at("presets").empty());

	run(client, "channel.set", {{"channel", source}, {"strip", changedStrip()}});
	const Json strip = run(client, "project.get").at("channels").at(0).at("strip");
	const Json position = run(client, "history.get").at("position");
	const Json saved = run(client, "channel.saveStripPreset", {{"channel", source}, {"name", "Vocal"}});
	run(client, "channel.saveStripPreset", {{"channel", bus}, {"name", "Clean"}});
	CHECK(run(client, "history.get").at("position") == position);
	const auto file = std::filesystem::u8path(saved.at("file").get<std::string>());
	CHECK(file == dir.path() / "settings" / "Strip Presets" / "Vocal.strippreset");
	const Json listed = run(client, "channel.stripPresets").at("presets");
	REQUIRE(listed.size() == 2);
	CHECK(listed.at(0).at("name") == "Clean");
	CHECK(listed.at(1) == saved);

	// Loading takes all of the strip, in one undo step, and leaves the equalizer and the pre section.
	run(client, "channel.set",
		{{"channel", channel}, {"pre", {{"gain", 3.0}}}, {"eq", {{"bypass", true}}},
			{"strip", {{"compressor", {{"on", true}}}}}});
	const Json before = run(client, "project.get");
	const Json loaded = run(client, "channel.loadStripPreset", {{"channel", channel}, {"name", "Vocal"}}).at("channel");
	CHECK(loaded.at("strip") == strip);
	CHECK(loaded.at("pre").at("gain") == 3.0);
	CHECK(loaded.at("eq").at("bypass") == true);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Load strip preset");
	run(client, "history.undo");
	CHECK(run(client, "project.get") == before);
	CHECK(run(client, "channel.loadStripPreset", {{"channel", bus}, {"name", "Vocal"}}).at("bus").at("strip") == strip);

	// What a preset leaves out has its default; one that GNUbase can't read is refused.
	const auto write = [&file](const std::string& name, const std::string& text)
	{ std::ofstream(file.parent_path() / (name + ".strippreset"), std::ios::binary) << text; };
	write("Short", R"({"version": 1, "strip": {"gate": {"on": true}}})");
	const Json reset = run(client, "channel.loadStripPreset", {{"channel", source}, {"name", "Short"}}).at("channel");
	Json expected = toJson(ChannelSections{}).at("strip");
	expected["gate"]["on"] = true;
	CHECK(reset.at("strip") == expected);
	const auto refused = [&client](const char* command, const Json& parameters, const char* reason)
	{ CHECK_THAT(client.call(command, parameters).error, ContainsSubstring(reason)); };
	write("Broken", "{");
	refused("channel.loadStripPreset", {{"channel", source}, {"name", "Broken"}}, "isn't readable");
	write("Later", R"({"version": 2, "strip": {}})");
	refused("channel.loadStripPreset", {{"channel", source}, {"name", "Later"}}, "has another version");
	write("Wrong", R"({"version": 1, "strip": {"saturation": {"drive": 99}}})");
	refused("channel.loadStripPreset", {{"channel", source}, {"name", "Wrong"}}, "strip.saturation.drive");
	refused("channel.loadStripPreset", {{"channel", source}, {"name", "Absent"}}, "there is no strip preset Absent");
	refused("channel.saveStripPreset", {{"channel", midi}, {"name", "Midi"}}, "has no audio");
	CHECK(!client.call("channel.saveStripPreset", {{"channel", source}, {"name", "a/b"}}).ok());

	// On a channel in a link group with dynamics, the others follow by as much as it moved, in the same undo step.
	run(client, "channel.set", {{"channel", channel}, {"strip", {{"saturation", {{"drive", 1.0}}}}}});
	run(client, "linkGroup.add", {{"channels", {source, channel}}, {"dynamics", true}});
	const Json unlinked = run(client, "project.get");
	run(client, "channel.loadStripPreset", {{"channel", source}, {"name", "Vocal"}});
	const Json linked = run(client, "project.get").at("channels");
	CHECK(linked.at(0).at("strip") == strip);
	const Json& follower = linked.at(1).at("strip");
	CHECK(follower.at("tools") == strip.at("tools"));
	CHECK(follower.at("limiter").at("type") == "maximizer");
	CHECK(follower.at("saturation").at("type") == "tube");
	CHECK(follower.at("saturation").at("drive") ==
		1.0 + strip.at("saturation").at("drive").get<double>() - expected.at("saturation").at("drive").get<double>());
	run(client, "history.undo");
	CHECK(run(client, "project.get") == unlinked);

	run(client, "channel.removeStripPreset", {{"name", "Vocal"}});
	CHECK(!std::filesystem::exists(file));
	refused("channel.removeStripPreset", {{"name", "Vocal"}}, "there is no strip preset Vocal");
}
