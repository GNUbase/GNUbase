// SPDX-License-Identifier: GPL-3.0-or-later
// Modulators (#187, docs/features/modulators.md): what each type plays, how it moves the parameters it is connected to,
// and the commands.
#include "engine/audio/modulation.h"
#include "engine/document/modulators.h"
#include "engine/engine.h"
#include "engine/graph/graph.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;

namespace
{
	constexpr double g_rate = 48000.0;
	constexpr double g_perStep = g_rate / g_modulationInterval; // the frequency of a cycle per step

	// Modulators that move one parameter from 0 by the first one's whole signal; run returns its value at each step.
	struct Rig
	{
		explicit Rig(ModulatorType type, std::initializer_list<std::pair<uint32_t, double>> values)
		{
			add(type, values);
			ModulationTarget target;
			target.route = ModulationRoute::Plugin;
			target.slot = 7;
			target.parameter = 3;
			plan.targets.push_back(target);
			ModulationLink link;
			link.target = 0;
			link.amount = 1.0;
			plan.links.push_back(link);
		}

		void add(ModulatorType type, std::initializer_list<std::pair<uint32_t, double>> values)
		{
			PlayedModulator modulator;
			modulator.id = 100 + plan.modulators.size();
			modulator.type = type;
			for (const auto& [parameter, value] : values)
				modulator.values.at(parameter) = value;
			plan.modulators.push_back(modulator);
		}

		// Each value goes out at a step's start, unless it is the one before.
		std::vector<double> run(size_t steps, int64_t position = -1, uint32_t block = 128)
		{
			std::vector<double> result;
			uint32_t left = static_cast<uint32_t>(steps) * g_modulationInterval;
			while (left > 0)
			{
				const uint32_t frames = std::min(block, left);
				graph::TransportBlock transport;
				const graph::TransportSegment segment{0, frames, position, false};
				if (position >= 0)
				{
					transport.playing = true;
					transport.position = position;
					transport.segments = &segment;
					transport.segmentCount = 1;
					position += frames;
				}
				plugins.clear();
				for (const graph::ProcessEvent& event : automation)
					plugins.add(event);
				automation.clear();
				player.process(plan, revision, false, transport, frames, g_rate, {5, 7}, source, fader, plugins);
				for (uint32_t at = 0; at < frames; at += g_modulationInterval)
				{
					for (const graph::ProcessEvent& event : plugins)
						if (event.offset >= at && event.offset < at + g_modulationInterval)
						{
							CHECK(event.parameter == 3);
							CHECK(event.key == 1); // the slot's index
							last = event.parameterValue;
						}
					result.push_back(last);
				}
				left -= frames;
			}
			return result;
		}

		ModulationPlan plan;
		ModulationPlayer player;
		uint64_t revision = 1;
		double last = -1.0;
		graph::EventBuffer automation{64};
		graph::EventBuffer source{64};
		graph::EventBuffer fader{64};
		graph::EventBuffer plugins{64};
	};

	void checkValues(const std::vector<double>& values, const std::vector<double>& expected)
	{
		REQUIRE(values.size() == expected.size());
		for (size_t i = 0; i < values.size(); ++i)
		{
			INFO("step " << i);
			CHECK(values[i] == Approx(expected[i]).margin(1e-9));
		}
	}

	using P = ModulatorParameter;

	double lfo(LfoWaveform waveform)
	{
		return static_cast<double>(waveform);
	}

	double mode(RetriggerMode retrigger)
	{
		return static_cast<double>(retrigger);
	}
}

TEST_CASE("the LFO's waveforms and their shapes", "[unit]")
{
	const auto cycle = [](LfoWaveform waveform, double shape)
	{
		return Rig(
			ModulatorType::Lfo, {{P::Frequency, g_perStep / 8}, {P::LfoWave, lfo(waveform)}, {P::LfoShape, shape}})
			.run(8);
	};
	const double r = 0.5 * std::sqrt(0.5);
	checkValues(cycle(LfoWaveform::Sine, 0.0), {0.5, 0.5 + r, 1.0, 0.5 + r, 0.5, 0.5 - r, 0.0, 0.5 - r});
	checkValues(cycle(LfoWaveform::Triangle, 0.0), {0.5, 0.75, 1.0, 0.75, 0.5, 0.25, 0.0, 0.25});
	checkValues(cycle(LfoWaveform::Triangle, 1.0), {0.5, 1.0, 1.0, 1.0, 0.5, 0.0, 0.0, 0.0}); // a trapezoid
	checkValues(cycle(LfoWaveform::Saw, 0.0), {1.0, 0.875, 0.75, 0.625, 0.5, 0.375, 0.25, 0.125});
	checkValues(cycle(LfoWaveform::Saw, 0.5), {0.0, 0.25, 0.5, 0.75, 1.0, 0.75, 0.5, 0.25});
	checkValues(cycle(LfoWaveform::Saw, 1.0), {0.0, 0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875});
	checkValues(cycle(LfoWaveform::Pulse, 0.5), {1.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0});
	checkValues(cycle(LfoWaveform::Pulse, 0.25), {1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0});
	checkValues(cycle(LfoWaveform::Ramp, 0.5), {0.0, 0.0, 0.0, 0.0, 0.0, 0.25, 0.5, 0.75});
	checkValues(cycle(LfoWaveform::Log, 0.5), {0.0, 0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875});
	CHECK(cycle(LfoWaveform::Log, 1.0).at(4) > 0.9);
	CHECK(cycle(LfoWaveform::Log, 0.0).at(4) < 0.1);
}

TEST_CASE("sample and hold waveforms hold a random value per cycle, the same in every render", "[unit]")
{
	const auto play = [](LfoWaveform waveform)
	{ return Rig(ModulatorType::Lfo, {{P::Frequency, g_perStep / 4}, {P::LfoWave, lfo(waveform)}}).run(64); };
	const std::vector<double> held = play(LfoWaveform::SampleHold1);
	CHECK(held == play(LfoWaveform::SampleHold1));
	CHECK(std::set<double>(held.begin(), held.end()).size() == 16);
	for (size_t i = 0; i < held.size(); ++i)
		CHECK(held[i] == held[i / 4 * 4]);
	const std::vector<double> alternating = play(LfoWaveform::SampleHold2);
	for (size_t i = 0; i < alternating.size(); ++i)
		CHECK((alternating[i] >= 0.5) == (i / 4 % 2 == 0));
}

TEST_CASE("the step modulator plays its levels, with ramps on the edges its slope names", "[unit]")
{
	const auto play = [](StepSlope slope)
	{
		return Rig(ModulatorType::Step,
			{{P::Frequency, g_perStep / 4}, {P::StepCount, 3}, {P::StepSlopes, static_cast<double>(slope)},
				{P::StepSlopeAmount, 0.5}, {P::StepLevels, 0.0}, {P::StepLevels + 1, 1.0}, {P::StepLevels + 2, 0.4}})
			.run(16);
	};
	checkValues(play(StepSlope::None), {0, 0, 0, 0, 1, 1, 1, 1, .4, .4, .4, .4, 0, 0, 0, 0});
	checkValues(play(StepSlope::Rising), {0, 0, 0, 0, 0, .5, 1, 1, .4, .4, .4, .4, 0, 0, 0, 0});
	checkValues(play(StepSlope::Falling), {.4, .2, 0, 0, 1, 1, 1, 1, 1, .7, .4, .4, .4, .2, 0, 0});
	checkValues(play(StepSlope::All), {.4, .2, 0, 0, 0, .5, 1, 1, 1, .7, .4, .4, .4, .2, 0, 0});
}

TEST_CASE("the random modulator's models", "[unit]")
{
	const auto play = [](RandomModel model)
	{
		return Rig(
			ModulatorType::Random, {{P::Frequency, g_perStep / 16}, {P::RandomModels, static_cast<double>(model)}})
			.run(512);
	};
	const std::vector<double> steps = play(RandomModel::Steps);
	CHECK(std::set<double>(steps.begin(), steps.end()).size() == 32);
	for (const RandomModel model : {RandomModel::Smooth, RandomModel::Drift})
	{
		const std::vector<double> line = play(model);
		CHECK(line == play(model));
		double jump = 0.0;
		for (size_t i = 1; i < line.size(); ++i)
			jump = std::max(jump, std::abs(line[i] - line[i - 1]));
		CHECK(jump < 0.1); // no steps
		const auto [low, high] = std::minmax_element(line.begin(), line.end());
		CHECK(*low >= 0.0);
		CHECK(*high <= 1.0);
		CHECK(*high - *low > 0.3);
	}
}

TEST_CASE("the shaper, the attack-decay envelope and the morph and wavefold LFOs", "[unit]")
{
	Rig shaper(ModulatorType::Shaper, {{P::Frequency, g_perStep / 8}, {P::ShaperLoop, 1.0}});
	shaper.plan.modulators[0].nodes = {{0.0, 0.2, 0.0}, {0.5, 1.0, 1.0}, {1.0, 0.2, 0.0}};
	const std::vector<double> shape = shaper.run(16);
	CHECK(shape.at(0) == Approx(0.2));
	CHECK(shape.at(2) == Approx(0.6));
	CHECK(shape.at(4) == Approx(1.0));
	CHECK(shape.at(5) < 0.5);           // the bent segment falls fast
	CHECK(shape.at(10) == Approx(0.6)); // loops

	const double sixteenth = 18.0; // of a quarter: 6000 frames at 120 BPM
	const auto envelope = [sixteenth](double skew)
	{
		return Rig(ModulatorType::AttackDecay, {{P::SyncMode, 1.0}, {P::Note, sixteenth}, {P::AttackDecaySkew, skew}})
			.run(94);
	};
	const auto top = [](const std::vector<double>& values)
	{ return std::max_element(values.begin(), values.end()) - values.begin(); };
	CHECK(top(envelope(0.5)) == 47);
	CHECK(top(envelope(0.25)) == 24);
	CHECK(envelope(0.5).at(0) == Approx(0.0).margin(1e-9));

	const auto morph = [](double amount)
	{
		return Rig(ModulatorType::MorphLfo,
			{{P::SyncMode, 1.0}, {P::Note, 18.0}, {P::MorphNote2, 15.0}, {P::MorphAmount, amount},
				{P::MorphCurve1, static_cast<double>(MorphCurve::Ramp)},
				{P::MorphCurve2, static_cast<double>(MorphCurve::Square)}})
			.run(90);
	};
	CHECK(morph(0.0).at(60) == Approx(60 * 64 / 6000.0));
	CHECK(morph(1.0).at(60) == 1.0); // an eighth: 12000 frames, high for 6000
	CHECK(morph(0.25).at(60) == Approx((0.75 * 60 * 64 / 6000.0) + 0.25));

	const auto folded = [](double fold)
	{
		const std::vector<double> values =
			Rig(ModulatorType::WavefoldLfo, {{P::SyncMode, 1.0}, {P::Note, 18.0}, {P::FoldAmount, fold}}).run(94);
		int turns = 0;
		for (size_t i = 2; i < values.size(); ++i)
			turns += (values[i] > values[i - 1]) != (values[i - 1] > values[i - 2]) ? 1 : 0;
		return turns;
	};
	CHECK(folded(0.0) == 2); // a sine
	CHECK(folded(1.0) > 6);
}

TEST_CASE("in sync with the project a modulator's phase is the position's, from wherever playback starts", "[unit]")
{
	const auto make = []
	{
		return Rig(ModulatorType::Lfo,
			{{P::Retriggering, mode(RetriggerMode::Sync)}, {P::Note, 18.0}, {P::LfoWave, lfo(LfoWaveform::Ramp)},
				{P::Phase, 0.25}});
	};
	const auto at = [](int64_t position)
	{
		const double phase = (static_cast<double>(position) / 6000.0) + 0.25;
		return phase - std::floor(phase);
	};
	const std::vector<double> whole = make().run(200, 0);
	const std::vector<double> later = make().run(100, 6400, 512);
	for (size_t i = 0; i < later.size(); ++i)
	{
		CHECK(later[i] == Approx(at(6400 + (static_cast<int64_t>(i) * 64))).margin(1e-9));
		CHECK(later[i] == Approx(whole[i + 100]).margin(1e-9));
	}
}

TEST_CASE("Hold freezes a modulator, Retrigger and the trigger track's notes restart it", "[unit]")
{
	Rig rig(ModulatorType::Lfo, {{P::Frequency, g_perStep / 8}, {P::LfoWave, lfo(LfoWaveform::Ramp)}});
	const auto set = [&rig](uint32_t parameter, double value)
	{
		rig.plan.modulators[0].values.at(parameter) = value;
		++rig.revision;
	};
	checkValues(rig.run(3), {0.0, 0.125, 0.25});
	set(P::Hold, 1.0);
	checkValues(rig.run(3), {0.25, 0.25, 0.25});
	set(P::Hold, 0.0); // the cycle went on meanwhile
	checkValues(rig.run(1), {0.75});
	set(P::Phase, 0.5); // taken when it restarts
	checkValues(rig.run(1), {0.875});
	set(P::Retrigger, 1.0);
	checkValues(rig.run(3), {0.5, 0.625, 0.75});

	Rig notes(ModulatorType::Shaper,
		{{P::Frequency, g_perStep / 4}, {P::Retriggering, mode(RetriggerMode::Midi)}, {P::ShaperLoop, 0.0}});
	notes.plan.modulators[0].nodes = {{0.0, 0.0, 0.0}, {0.5, 1.0, 0.0}, {1.0, 0.0, 0.0}};
	notes.plan.modulators[0].triggers = {130, 700};
	// Once per note, at its end before the first one.
	checkValues(notes.run(16, 0), {0, 0, 0, .5, 1, .5, 0, 0, 0, 0, 0, .5, 1, .5, 0, 0});
}

TEST_CASE("modulators move the parameters of other modulators", "[unit]")
{
	Rig rig(
		ModulatorType::Crossfader, {{P::CrossfaderFade, 0.75}, {P::CrossfaderInput1, 0.0}, {P::CrossfaderInput2, 0.4}});
	rig.add(ModulatorType::Macro, {{P::MacroValue, 0.5}});
	ModulationLink link;
	link.modulator = 1;
	link.modulated = 0;
	link.parameter = P::CrossfaderInput1;
	link.amount = 1.0;
	rig.plan.links.push_back(link);
	// The macro runs after the crossfader, which gets its value a step later.
	checkValues(rig.run(3), {0.1, 0.475, 0.475});

	Rig held(ModulatorType::SampleHold, {{P::Frequency, g_perStep / 4}});
	held.add(ModulatorType::Lfo, {{P::Frequency, g_perStep / 16}, {P::LfoWave, lfo(LfoWaveform::Ramp)}});
	link.parameter = P::SampleHoldInput;
	held.plan.links.push_back(link);
	checkValues(
		held.run(13), {0, 0, 0, 0, 3 / 16., 3 / 16., 3 / 16., 3 / 16., 7 / 16., 7 / 16., 7 / 16., 7 / 16., 11 / 16.});
}

TEST_CASE("the signal moves the automation's value by its depth and polarity, within the parameter's range", "[unit]")
{
	Rig rig(ModulatorType::Macro, {{P::MacroValue, 0.75}});
	rig.plan.targets[0].minimum = -10.0;
	rig.plan.targets[0].maximum = 10.0;
	rig.plan.targets[0].value = 2.0;
	rig.plan.links[0].amount = 0.2;
	const auto change = [&rig](double amount, bool bipolar)
	{
		rig.plan.links[0].amount = amount;
		rig.plan.links[0].bipolar = bipolar;
		++rig.revision;
		return rig.run(1).at(0);
	};
	CHECK(change(0.2, false) == Approx(5.0)); // 2 + 0.2 * 0.75 * 20
	CHECK(change(0.2, true) == Approx(4.0));
	CHECK(change(-0.2, true) == Approx(0.0).margin(1e-9));
	CHECK(change(1.0, false) == Approx(10.0));
	// The automation's own events are what it moves, and don't reach the plugin.
	graph::ProcessEvent event;
	event.type = graph::ProcessEvent::Type::Parameter;
	event.parameter = 3;
	event.key = 1;
	event.offset = 70;
	event.parameterValue = -4.0;
	rig.plan.links[0].amount = 0.2;
	++rig.revision;
	rig.automation.add(event);
	checkValues(rig.run(2), {5.0, -1.0});
	CHECK(rig.plugins[rig.plugins.size() - 1].offset == 70); // where the automation jumps
	// A parameter whose value only the plugin knows gets it back when the connection goes.
	rig.plan.targets[0].reported = true;
	++rig.revision;
	rig.run(1);
	rig.plan.links.clear();
	rig.plan.targets.clear();
	++rig.revision;
	checkValues(rig.run(1), {-4.0});
}

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	// An audio track that passes on the dummy device's input, a sine, with a modulator.
	struct Modulated
	{
		explicit Modulated(const std::string& type, const Json& parameters = Json::object(), int threads = 1)
		{
			run(client, "audio.setDevice",
				{{"blockSize", 128}, {"captureSeconds", 2},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
			run(client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
			const Json added = run(client, "track.add", {{"type", "audio"}}).at("track");
			track = added.at("id").get<ObjectId>();
			channel = added.at("channel").get<ObjectId>();
			run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
			modulator = add(type, parameters);
		}

		ObjectId add(const std::string& type, const Json& parameters = Json::object())
		{
			return run(client, "modulator.add", {{"track", track}, {"type", type}, {"parameters", parameters}})
				.at("modulator")
				.at("id")
				.get<ObjectId>();
		}

		ObjectId connect(const Json& target, double depth, bool bipolar = false)
		{
			return run(client, "modulator.connect",
				{{"modulator", modulator}, {"target", target}, {"depth", depth}, {"bipolar", bipolar}})
				.at("connection")
				.at("id")
				.get<ObjectId>();
		}

		std::vector<float> render(int64_t frames)
		{
			run(client, "audio.render", {{"frames", frames}});
			return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", frames}})
				.at("samples")
				.get<std::vector<float>>();
		}

		Json list() { return run(client, "modulator.list").at("modulators"); }

		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
		ObjectId modulator = 0;
	};

	float loudest(const std::vector<float>& samples, size_t begin, size_t end)
	{
		float result = 0.0F;
		for (size_t i = begin; i < end; ++i)
			result = std::max(result, std::abs(samples.at(i)));
		return result;
	}
}

TEST_CASE("an LFO in sync with the project chops a track's volume", "[integration]")
{
	// High for the first half of each quarter note, 24000 frames: the fader goes from silence to 0 dB.
	const Json pulse = {{"retriggerMode", 1}, {"waveform", 3}, {"shape", 0.5}};
	Modulated track("lfo", pulse);
	run(track.client, "channel.set", {{"channel", track.channel}, {"volume", -144.0}});
	const double top = std::pow(10.0, 6.0 / 20.0); // the fader's, whose range the depth is a part of
	const ObjectId connection = track.connect({{"type", "volume"}}, 1.0 / top);
	run(track.client, "transport.play");
	const std::vector<float> samples = track.render(48000);
	const float level = loudest(samples, 1000, 11000);
	CHECK(level == Approx(0.5F).margin(0.01));
	CHECK(loudest(samples, 12200, 23900) < 1e-4F);
	CHECK(loudest(samples, 25000, 35000) == Approx(level).margin(0.01));
	CHECK(loudest(samples, 36200, 47900) < 1e-4F);

	// The same for any number of processing threads.
	for (const int threads : {2, 8})
	{
		Modulated other("lfo", pulse, threads);
		run(other.client, "channel.set", {{"channel", other.channel}, {"volume", -144.0}});
		other.connect({{"type", "volume"}}, 1.0 / top);
		run(other.client, "transport.play");
		CHECK(other.render(48000) == samples);
	}

	// Without its connection the fader is back where it was, and with a bypassed one.
	SECTION("disconnected")
	{
		run(track.client, "modulator.disconnect", {{"connection", connection}});
	}
	SECTION("the connection is bypassed")
	{
		run(track.client, "modulator.setConnection", {{"connection", connection}, {"bypass", true}});
	}
	SECTION("the modulator is bypassed")
	{
		run(track.client, "modulator.set", {{"modulator", track.modulator}, {"bypass", true}});
	}
	run(track.client, "audio.render", {{"frames", 48000}});
	const std::vector<float> after =
		run(track.client, "audio.capture", {{"channel", 0}, {"start", 49000}, {"frames", 40000}})
			.at("samples")
			.get<std::vector<float>>();
	CHECK(loudest(after, 0, after.size()) < 1e-4F);
}

TEST_CASE("a macro knob moves a built-in plugin's parameter and the pan", "[integration]")
{
	Modulated track("macro", {{"value", 1.0}});
	const ObjectId slot =
		run(track.client, "plugin.insert", {{"channel", track.channel}, {"plugin", "builtin:gainPan"}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	// Its Gain, from -96 to 12 dB and 0 dB at first: down to -20 dB.
	const Json gain = {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}};
	track.connect(gain, -20.0 / 108.0);
	CHECK(loudest(track.render(9600), 4800, 9600) == Approx(0.05F).margin(0.003));

	run(track.client, "modulator.set", {{"modulator", track.modulator}, {"parameters", {{"value", 0.0}}}});
	run(track.client, "audio.render", {{"frames", 9600}});
	const auto later = [&track](int output, int64_t start)
	{
		const std::vector<float> samples =
			run(track.client, "audio.capture", {{"channel", output}, {"start", start}, {"frames", 4000}})
				.at("samples")
				.get<std::vector<float>>();
		return loudest(samples, 0, samples.size());
	};
	CHECK(later(0, 14000) == Approx(0.5F).margin(0.01));

	// Hard right at the knob's end.
	track.connect({{"type", "pan"}}, 0.5);
	run(track.client, "modulator.disconnect", {{"connection", track.list().at(0).at("connections").at(0).at("id")}});
	run(track.client, "modulator.set", {{"modulator", track.modulator}, {"parameters", {{"value", 1.0}}}});
	run(track.client, "audio.render", {{"frames", 9600}});
	CHECK(later(0, 24000) < 1e-4F);
	CHECK(later(1, 24000) > 0.4F);

	// Removing the plugin takes the connections to it along.
	track.connect(gain, 0.5);
	CHECK(track.list().at(0).at("connections").size() == 2);
	run(track.client, "plugin.remove", {{"slot", slot}});
	CHECK(track.list().at(0).at("connections").size() == 1);
	run(track.client, "history.undo");
	CHECK(track.list().at(0).at("connections").size() == 2);
}

TEST_CASE("notes of a MIDI track restart a modulator", "[integration]")
{
	// A shaper that opens the fader for 0.1 s from each note.
	Modulated track("shaper", {{"loop", 0}, {"retriggerMode", 2}, {"frequency", 10.0}});
	run(track.client, "modulator.set",
		{{"modulator", track.modulator},
			{"nodes",
				{{{"position", 0.0}, {"value", 0.0}}, {{"position", 0.01}, {"value", 1.0}},
					{{"position", 0.99}, {"value", 1.0}}, {{"position", 1.0}, {"value", 0.0}}}}});
	run(track.client, "channel.set", {{"channel", track.channel}, {"volume", -144.0}});
	track.connect({{"type", "volume"}}, 0.5);
	const ObjectId notes = run(track.client, "track.add", {{"type", "midi"}}).at("track").at("id").get<ObjectId>();
	constexpr int64_t beat = 1720320;
	const Json part =
		run(track.client, "midiPart.add", {{"track", notes}, {"position", 0}, {"length", 4 * beat}}).at("part");
	run(track.client, "note.add",
		{{"part", part.at("id")},
			{"notes", {{{"position", beat}, {"length", beat / 4}, {"pitch", 60}, {"velocity", 0.5}}}}});
	run(track.client, "modulator.set", {{"modulator", track.modulator}, {"trigger", notes}});
	run(track.client, "transport.play");
	const std::vector<float> samples = track.render(48000);
	CHECK(loudest(samples, 0, 23900) < 1e-4F);
	CHECK(loudest(samples, 24300, 28500) > 0.4F);
	CHECK(loudest(samples, 29000, 48000) < 1e-4F);
	run(track.client, "track.remove", {{"track", notes}});
	CHECK(track.list().at(0).at("trigger") == 0);
}

TEST_CASE("modulators are added, changed, moved, connected and removed, each in one undo step", "[unit]")
{
	Modulated track("lfo");
	const Json types = run(track.client, "modulator.types").at("types");
	CHECK(types.size() == 10);
	std::atomic<int> announced = 0;
	const Listener listener(
		track.engine, [&announced](const Event& event) { announced += event.name == "modulators.changed" ? 1 : 0; });
	std::vector<Json> states = {track.list()};
	const auto step = [&](const std::string& command, const Json& parameters)
	{
		const int before = run(track.client, "history.get").at("position").get<int>();
		const Json result = run(track.client, command, parameters);
		CHECK(run(track.client, "history.get").at("position") == before + 1);
		states.push_back(track.list());
		return result;
	};
	const Json second = step("modulator.add", {{"track", track.track}, {"type", "macro"}, {"name", "Riser"}});
	const Json riser = second.at("modulator").at("id");
	CHECK(states.back().at(1).at("name") == "Riser");
	CHECK(states.back().at(1).at("parameters") == Json{{"value", 0.0}});
	step("modulator.set", {{"modulator", riser}, {"index", 0}, {"parameters", {{"value", 0.5}}}});
	CHECK(states.back().at(0).at("parameters").at("value") == 0.5);
	step(
		"modulator.connect", {{"modulator", riser}, {"target", {{"type", "pan"}}}, {"depth", -0.5}, {"bipolar", true}});
	step("modulator.connect",
		{{"modulator", riser}, {"depth", 1.0},
			{"target", {{"type", "modulator"}, {"modulator", track.modulator}, {"parameter", "frequency"}}}});
	const Json connections = states.back().at(0).at("connections");
	CHECK(connections.at(0).at("target") == Json{{"type", "pan"}});
	CHECK(connections.at(0).at("bipolar") == true);
	CHECK(connections.at(1).at("target").at("parameter") == "frequency");
	step("modulator.setConnection",
		{{"connection", connections.at(0).at("id")}, {"target", {{"type", "volume"}}}, {"depth", 0.25}});
	const Json copy = step("modulator.add", {{"copy", riser}});
	CHECK(states.back().size() == 3);
	CHECK(states.back().at(1).at("id") == copy.at("modulator").at("id"));
	CHECK(states.back().at(1).at("parameters").at("value") == 0.5);
	CHECK(states.back().at(1).at("connections").empty());
	step("modulator.remove", {{"modulator", track.modulator}});
	CHECK(states.back().at(0).at("connections").size() == 1); // the one to its frequency went along
	step("modulator.disconnect", {{"connection", connections.at(0).at("id")}});
	step("modulator.remove", {{"track", track.track}});
	CHECK(states.back().empty());
	CHECK(announced == static_cast<int>(states.size()) - 1);
	for (size_t i = states.size() - 1; i > 0; --i)
	{
		run(track.client, "history.undo");
		CHECK(track.list() == states[i - 1]);
	}
	for (size_t i = 1; i < states.size(); ++i)
	{
		run(track.client, "history.redo");
		CHECK(track.list() == states[i]);
	}
	CHECK(announced == 3 * (static_cast<int>(states.size()) - 1));
}

TEST_CASE("modulator commands refuse what doesn't fit", "[unit]")
{
	Modulated track("lfo");
	const auto refused = [&track](const std::string& command, const Json& parameters, const std::string& why)
	{ CHECK_THAT(reject(track.client, command, parameters), ContainsSubstring(why)); };
	const Json midi = run(track.client, "track.add", {{"type", "midi"}}).at("track").at("id");
	const Json other = run(track.client, "track.add", {{"type", "audio"}}).at("track").at("id");
	const Json elsewhere =
		run(track.client, "modulator.add", {{"track", other}, {"type", "lfo"}}).at("modulator").at("id");
	refused("modulator.add", {{"track", midi}, {"type", "lfo"}}, "audio channel");
	refused("modulator.add", {{"track", track.track}, {"type", "wobble"}}, "wobble");
	refused("modulator.set", {{"modulator", track.modulator}, {"parameters", {{"frequency", 100.0}}}}, "frequency");
	refused("modulator.set", {{"modulator", track.modulator}, {"parameters", {{"speed", 1.0}}}}, "speed");
	refused("modulator.set", {{"modulator", track.modulator}, {"nodes", Json::array()}}, "shaper");
	refused("modulator.set", {{"modulator", track.modulator}, {"trigger", other}}, "MIDI or instrument");
	const auto connect = [&](const Json& target, const std::string& why)
	{ refused("modulator.connect", {{"modulator", track.modulator}, {"target", target}}, why); };
	connect({{"type", "mute"}}, "target.type");
	connect({{"type", "instrument"}, {"parameter", 0}}, "");
	connect({{"type", "modulator"}, {"modulator", track.modulator}, {"parameter", "phase"}}, "itself");
	connect({{"type", "modulator"}, {"modulator", elsewhere}, {"parameter", "phase"}}, "same track");
	for (int i = 0; i < 7; ++i)
		track.add("macro");
	refused("modulator.add", {{"track", track.track}, {"type", "macro"}}, "at most 8");
}

TEST_CASE("modulators are saved, loaded and copied with their tracks", "[integration]")
{
	const gnubase::test::TempDir dir;
	Modulated track("step", {{"numberOfSteps", 4}, {"step2", 0.75}});
	const Json slot = run(track.client, "plugin.insert", {{"channel", track.channel}, {"plugin", "builtin:gainPan"}})
						  .at("slot")
						  .at("id");
	track.connect({{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}, 0.5, true);
	const ObjectId macro = track.add("macro");
	run(track.client, "modulator.connect",
		{{"modulator", macro}, {"depth", 0.5},
			{"target", {{"type", "modulator"}, {"modulator", track.modulator}, {"parameter", "frequency"}}}});
	run(track.client, "modulator.add",
		{{"track", track.track}, {"type", "shaper"},
			{"nodes", {{{"position", 0.0}, {"value", 1.0}}, {{"position", 1.0}, {"value", 0.0}, {"curve", 0.5}}}}});
	const Json before = track.list();
	CHECK(before.at(2).at("nodes").at(1).at("value") == 1.0); // linked with the first one's
	const std::string file = (dir.path() / "modulators.dawproject").u8string();
	run(track.client, "project.save", {{"path", file}});

	const Json copy = run(track.client, "track.duplicate", {{"track", track.track}}).at("track");
	const Json copied = run(track.client, "modulator.list", {{"track", copy.at("id")}}).at("modulators");
	REQUIRE(copied.size() == 3);
	CHECK(copied.at(0).at("parameters") == before.at(0).at("parameters"));
	CHECK(copied.at(0).at("id") != before.at(0).at("id"));
	const Json target = copied.at(0).at("connections").at(0).at("target");
	CHECK(target.at("slot") != slot); // the copy's own plugin
	const Json slots = run(track.client, "plugin.list", {{"channel", copy.at("channel")}}).at("slots");
	CHECK(target.at("slot") == slots.at(0).at("id"));
	CHECK(copied.at(1).at("connections").at(0).at("target").at("modulator") == copied.at(0).at("id"));

	run(track.client, "project.new");
	CHECK(track.list().empty());
	run(track.client, "track.import", {{"path", file}});
	REQUIRE(track.list().size() == 3);
	CHECK(track.list().at(0).at("parameters") == before.at(0).at("parameters"));
	run(track.client, "project.load", {{"path", file}});
	CHECK(track.list() == before);
	run(track.client, "track.remove", {{"track", track.track}});
	CHECK(track.list().empty());
	run(track.client, "history.undo");
	CHECK(track.list() == before);
}
