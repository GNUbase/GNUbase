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
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

// The channel strip's de-esser, envelope shaper, saturation and maximizer, and its presets (#3370,
// docs/features/channel-strip.md).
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

		Samples play(Samples audio)
		{
			for (size_t at = 0; at < audio.size(); at += g_block)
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
				const auto frames = static_cast<uint32_t>(std::min<size_t>(g_block, audio.size() - at));
				m_sections.processPost(events, m_settings.limiter.on || m_switchLane, channels, 1, frames);
			}
			return audio;
		}

		float reduction(StripModule module) { return m_sections.reductions().readFrame().at(module).value_or(-1.0F); }

	private:
		StripSections m_sections;
		ChannelSections m_settings;
		bool m_switchLane;
	};

	Samples play(const Json& strip, const Samples& audio)
	{
		Modules modules;
		modules.set(strip);
		return modules.play(audio);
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

	// The settings of a strip with something changed in each of its modules.
	Json changedStrip()
	{
		return {{"gate", {{"on", true}, {"threshold", -33.0}}}, {"tools", {{"on", true}, {"type", "envelopeShaper"}}},
			{"deEsser", {{"autoThreshold", true}, {"lowFrequency", 4000.0}}}, {"envelopeShaper", {{"attack", 7.0}}},
			{"saturation", {{"on", true}, {"type", "tube"}, {"drive", 11.0}, {"autoGain", false}}},
			{"limiter", {{"type", "maximizer"}}}, {"maximizer", {{"optimize", 5.0}, {"softClip", true}}}};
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
	Json other = tools;
	other["tools"]["type"] = "envelopeShaper";
	for (const Json& settings : {tools, other, Json{{"tools", {{"on", false}}}, {"saturation", {{"on", false}}}}})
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
	// A noise burst, a chord and a quiet tail, a quarter of a second, through each module.
	Samples phrase(12000);
	dsp::Random random(3370);
	for (size_t i = 0; i < phrase.size(); ++i)
	{
		const double time = static_cast<double>(i) / g_rate;
		const double noise = time < 0.04 ? 0.4 * ((2.0 * random.uniform()) - 1.0) : 0.0;
		const double chord = std::sin(2.0 * dsp::g_pi * 220.0 * time) + std::sin(2.0 * dsp::g_pi * 554.0 * time);
		phrase[i] = static_cast<float>(noise + (0.35 * chord * std::exp(-time * 12.0)));
	}
	Samples all;
	for (const Json& strip : {deEsser({{"threshold", -36.0}, {"reduction", 80.0}}), deEsser({{"autoThreshold", true}}),
			 shaper({{"attack", 9.0}, {"release", -6.0}, {"output", -3.0}}),
			 saturation({{"drive", 14.0}, {"dual", true}, {"lowFilter", 3.0}, {"highFilter", 9000.0}}),
			 saturation({{"type", "tube"}, {"drive", 10.0}, {"output", -8.0}}),
			 maximizer({{"optimize", 9.0}, {"output", -1.0}}),
			 maximizer({{"optimize", 9.0}, {"output", -1.0}, {"softClip", true}, {"mix", 70.0}})})
	{
		const Samples played = play(strip, phrase);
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
	CHECK(strip.at("tools") == Json{{"on", false}, {"type", "deEsser"}});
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
	CHECK(!call({{"maximizer", {{"release", 1.0}}}}).ok());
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
	for (const char* module : {"tools", "deEsser", "envelopeShaper", "saturation", "maximizer"})
		legacy["strip"].erase(module);
	legacy["strip"]["limiter"].erase("type");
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
