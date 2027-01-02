// SPDX-License-Identifier: GPL-3.0-or-later
// Modulators (#187, docs/features/modulators.md): what each type plays, how it moves the parameters it is connected to,
// and the commands.
#include "engine/audio/automation.h"
#include "engine/audio/modulation.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/modulators.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/stripparameters.h"
#include "engine/engine.h"
#include "engine/graph/graph.h"
#include "engine/processors/drummachine.h"
#include "engine/processors/testsynth.h"
#include "platform/files.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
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
			const uint32_t total = left;
			// The audio buffers cover the whole run; what the test set stays, the rest is silence.
			for (auto& channel : own)
				if (channel.size() < total)
					channel.resize(total, 0.0f);
			for (auto& bus : chain)
				for (auto& channel : bus)
					if (channel.size() < total)
						channel.resize(total, 0.0f);
			mOffset = 0;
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
				graph::EventBuffer& events = targetBuffer();
				events.clear();
				for (const graph::ProcessEvent& event : automation)
					events.add(event);
				automation.clear();
				process(transport, frames);
				for (uint32_t at = 0; at < frames; at += g_modulationInterval)
				{
					for (const graph::ProcessEvent& event : events)
						if (event.offset >= at && event.offset < at + g_modulationInterval)
						{
							CHECK(event.parameter == 3);
							CHECK(event.key == (route() == ModulationRoute::Plugin ? 1 : 0));
							last = event.parameterValue;
						}
					result.push_back(last);
				}
				left -= frames;
			}
			return result;
		}

		// The first target's route. A plan without targets still sends plugins the values they go back to.
		ModulationRoute route() const { return plan.targets.empty() ? ModulationRoute::Plugin : plan.targets[0].route; }

		// The buffer of the target's route: what the strip gives the source, the fader or the plugins.
		graph::EventBuffer& targetBuffer()
		{
			switch (route())
			{
			case ModulationRoute::Source:
				return source;
			case ModulationRoute::Fader:
				return fader;
			default:
				return plugins;
			}
		}
		void process(const graph::TransportBlock& transport, uint32_t frames, bool fresh = false)
		{
			ChannelAutomation played;
			played.revision = revision;
			played.modulation = plan;
			played.lanes = lanes;
			// The player gets the block's audio: the buffers hold the whole run, so the block's start is mOffset.
			for (auto& channel : own)
				if (channel.size() < mOffset + frames)
					channel.resize(mOffset + frames, 0.0f);
			std::array<const float*, 2> ownNow = {own[0].data() + mOffset, own[1].data() + mOffset};
			sideChainCount = 0;
			for (const PlayedModulator& modulator : plan.modulators)
				if (modulator.sideChainPort >= 0)
					sideChainCount = std::max(sideChainCount, modulator.sideChainPort + 1);
			for (int p = 0; p < sideChainCount; ++p)
			{
				auto& buses = chain[static_cast<size_t>(p)];
				for (auto& channel : buses)
					if (channel.size() < mOffset + frames)
						channel.resize(mOffset + frames, 0.0f);
				chainAudio[static_cast<size_t>(p)] = {buses[0].data() + mOffset, buses[1].data() + mOffset};
				sideChainBuses[static_cast<size_t>(p)] = {chainAudio[static_cast<size_t>(p)].data(), 2};
			}
			const graph::AudioBus* buses = sideChainCount > 0 ? sideChainBuses.data() : nullptr;
			// The pass before the source: the modulators that don't take the track's own audio.
			player.process(played, fresh, transport, buses, sideChainCount, frames, g_rate, {5, 7},
				{nullptr, nullptr, &processor}, delays, source, fader, plugins);
			// The pass after the source: the followers that take the track's own audio, with what they move.
			player.processLate(played, transport, ownNow.data(), static_cast<int>(ownNow.size()), buses, sideChainCount,
				frames, g_rate, {5, 7}, {nullptr, nullptr, &processor}, delays, source, lateSource, fader, plugins);
			mOffset += frames;
		}

		// The audio the player takes as the channel's own (own, per channel) and as side-chain buses (chain, by port,
		// per channel); run keeps what is set and pads with silence.
		std::array<std::vector<float>, 2> own;
		std::array<std::array<std::vector<float>, 2>, 9> chain;
		std::array<std::array<float*, 2>, 9> chainAudio;
		std::array<graph::AudioBus, 9> sideChainBuses{};
		int sideChainCount = 0;
		uint32_t mOffset = 0; // where the next block starts in own and chain

		// The parameter's value at each frame of blocks as the fader or the plugin plays the events, the first block
		// with automation's.
		std::vector<double> heard(size_t blocks, uint32_t frames = 128)
		{
			std::vector<double> result;
			graph::EventBuffer& events = targetBuffer();
			mOffset = 0;
			for (size_t block = 0; block < blocks; ++block)
			{
				events.clear();
				for (const graph::ProcessEvent& event : automation)
					events.add(event);
				automation.clear();
				process(graph::TransportBlock{}, frames);
				double from = -1.0; // where the last event was
				const graph::ProcessEvent* next = events.begin();
				for (uint32_t frame = 0; frame < frames; ++frame)
				{
					for (; next != events.end() && next->offset == frame; ++next)
					{
						ramp.set(next->parameterValue, next->ramp);
						from = frame;
					}
					double value = ramp.next();
					if (plan.targets[0].interpolates && next != events.end())
						value += (next->parameterValue - value) * (frame - from) / (next->offset - from);
					result.push_back(value);
				}
			}
			return result;
		}

		void automate(uint32_t offset, double value, uint32_t glide = 0)
		{
			graph::ProcessEvent event;
			event.type = graph::ProcessEvent::Type::Parameter;
			event.parameter = 3;
			event.key = route() == ModulationRoute::Plugin ? 1 : 0;
			event.offset = offset;
			event.parameterValue = value;
			event.ramp = glide;
			automation.add(event);
		}

		// The plugin in slot 7.
		struct Plugin : graph::Processor
		{
			void process(const graph::ProcessContext& /*context*/) noexcept override {}
			uint64_t settingsSerial() const noexcept override { return serial; }
			uint64_t serial = 1;
		};

		ModulationPlan plan;
		std::vector<PlayedLane> lanes;
		Plugin processor;
		ModulationPlayer player;
		AutomationDelays delays;
		ParameterRamp ramp;
		uint64_t revision = 1;
		double last = -1.0;
		graph::EventBuffer automation{64};
		graph::EventBuffer source{64};
		graph::EventBuffer lateSource{64}; // what the late pass makes for the source, to come with the next block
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

TEST_CASE("the envelope follower follows the level of its audio input", "[unit]")
{
	// An almost instant attack and release make the output the input's level of the step.
	{
		Rig rig(ModulatorType::EnvelopeFollower,
			{{P::EnvelopeAttack, 0.01}, {P::EnvelopeRelease, 0.01}, {P::EnvelopeGain, 1.0}});
		rig.own[0].assign(static_cast<size_t>(2) * g_modulationInterval, 1.0F);
		rig.own[0].resize(static_cast<size_t>(4) * g_modulationInterval, 0.0F);
		checkValues(rig.run(4), {1.0, 1.0, 0.0, 0.0});
	}
	// The gain scales the output, and only levels above the threshold are processed (p. 1052).
	{
		Rig rig(ModulatorType::EnvelopeFollower,
			{{P::EnvelopeAttack, 0.01}, {P::EnvelopeRelease, 0.01}, {P::EnvelopeThreshold, -6.0},
				{P::EnvelopeGain, 0.5}});
		rig.own[0].assign(static_cast<size_t>(4) * g_modulationInterval, 0.5F); // -6.02 dB, below the threshold
		checkValues(rig.run(4), {0.0, 0.0, 0.0, 0.0});
	}
	{
		Rig rig(ModulatorType::EnvelopeFollower,
			{{P::EnvelopeAttack, 0.01}, {P::EnvelopeRelease, 0.01}, {P::EnvelopeThreshold, -7.0},
				{P::EnvelopeGain, 0.5}});
		rig.own[0].assign(static_cast<size_t>(4) * g_modulationInterval, 0.5F);
		checkValues(rig.run(4), {0.25, 0.25, 0.25, 0.25});
	}
	// The attack and release smooth the level over the steps (p. 1052).
	{
		Rig rig(ModulatorType::EnvelopeFollower,
			{{P::EnvelopeAttack, 1.0}, {P::EnvelopeRelease, 1.0}, {P::EnvelopeGain, 1.0}});
		rig.own[0].assign(static_cast<size_t>(4) * g_modulationInterval, 1.0F);
		rig.own[0].resize(static_cast<size_t>(8) * g_modulationInterval, 0.0F);
		const double coefficient = 1.0 - std::exp(-(static_cast<double>(g_modulationInterval) / g_rate) / 0.001);
		std::vector<double> expected;
		double envelope = 0.0;
		for (size_t step = 0; step < 8; ++step)
		{
			const double target = step < 4 ? 1.0 : 0.0;
			envelope += (target - envelope) * coefficient;
			expected.push_back(envelope);
		}
		checkValues(rig.run(8), expected);
	}
	// With a side-chain source, the side-chain signal is the input, not the track's own audio (pp. 1075-1076).
	{
		Rig rig(ModulatorType::EnvelopeFollower,
			{{P::EnvelopeAttack, 0.01}, {P::EnvelopeRelease, 0.01}, {P::EnvelopeGain, 1.0}});
		rig.plan.modulators.back().sideChainPort = 1;
		rig.own[0].assign(static_cast<size_t>(4) * g_modulationInterval, 0.5F);
		rig.chain[1][0].assign(static_cast<size_t>(2) * g_modulationInterval, 1.0F);
		rig.chain[1][0].resize(static_cast<size_t>(4) * g_modulationInterval, 0.0F);
		checkValues(rig.run(4), {1.0, 1.0, 0.0, 0.0});
	}
}

TEST_CASE("a side-chained sample and hold takes the side-chain signal once per cycle", "[unit]")
{
	Rig rig(ModulatorType::SampleHold, {{P::Frequency, g_perStep}, {P::SampleHoldInput, 0.3}});
	rig.plan.modulators.back().sideChainPort = 1;
	for (size_t step = 0; step < 4; ++step)
		rig.chain[1][0].insert(
			rig.chain[1][0].end(), static_cast<size_t>(g_modulationInterval), step % 2 == 0 ? 0.9F : 0.2F);
	// The side-chain signal, sampled at each cycle's start, not the Input parameter.
	checkValues(rig.run(4), {0.9, 0.2, 0.9, 0.2});
	// Without a side-chain source, the Input parameter is the input (p. 1062).
	Rig own(ModulatorType::SampleHold, {{P::Frequency, g_perStep}, {P::SampleHoldInput, 0.3}});
	own.own[0].assign(static_cast<size_t>(4) * g_modulationInterval, 1.0F);
	checkValues(own.run(4), {0.3, 0.3, 0.3, 0.3});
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
	// A note restarts the cycle of one that is held, not its output.
	set(P::Hold, 1.0);
	rig.plan.modulators[0].triggers = {64};
	set(P::Retriggering, mode(RetriggerMode::Midi));
	checkValues(rig.run(4, 0), {0.75, 0.75, 0.75, 0.75});
	set(P::Hold, 0.0);
	checkValues(rig.run(1, 256), {0.875});

	Rig notes(ModulatorType::Shaper,
		{{P::Frequency, g_perStep / 4}, {P::Retriggering, mode(RetriggerMode::Midi)}, {P::ShaperLoop, 0.0}});
	notes.plan.modulators[0].nodes = {{0.0, 0.0, 0.0}, {0.5, 1.0, 0.0}, {1.0, 0.0, 0.0}};
	notes.plan.modulators[0].triggers = {130, 700};
	// Once per note, at its end before the first one.
	checkValues(notes.run(16, 0), {0, 0, 0, .5, 1, .5, 0, 0, 0, 0, 0, .5, 1, .5, 0, 0});
}

TEST_CASE("the notes that play around a cycle jump within a step restart a modulator", "[unit]")
{
	const auto play = [](int64_t note)
	{
		Rig rig(ModulatorType::Lfo,
			{{P::Frequency, g_perStep / 8}, {P::LfoWave, lfo(LfoWaveform::Ramp)},
				{P::Retriggering, mode(RetriggerMode::Midi)}});
		rig.plan.modulators[0].triggers = {note};
		// The cycle from 1000 to 1160 jumps in the third step.
		const std::array<graph::TransportSegment, 2> segments = {
			graph::TransportSegment{0, 160, 1000}, graph::TransportSegment{160, 96, 1000}};
		graph::TransportBlock transport;
		transport.playing = true;
		transport.position = 1000;
		transport.segments = segments.data();
		transport.segmentCount = segments.size();
		rig.process(transport, 256);
		std::vector<double> values;
		for (const graph::ProcessEvent& event : rig.plugins)
			values.push_back(event.parameterValue);
		return values;
	};
	checkValues(play(1000), {0.0, 0.125, 0.0, 0.125});  // at the left locator
	checkValues(play(1159), {0.0, 0.125, 0.0, 0.125});  // the last frame that plays
	checkValues(play(1160), {0.0, 0.125, 0.25, 0.375}); // at the right locator: it doesn't
	checkValues(play(1170), {0.0, 0.125, 0.25, 0.375});
}

TEST_CASE("a parameter whose audio arrives late gets the signal of that many frames ago", "[unit]")
{
	const auto play = [](const LfoWaveform waveform, uint32_t delay, uint32_t block, ModulationRoute route)
	{
		Rig rig(ModulatorType::Lfo, {{P::Frequency, g_perStep / 7}, {P::LfoWave, lfo(waveform)}, {P::LfoShape, 0.5}});
		rig.plan.targets[0].route = route;
		rig.plan.targets[0].glides = route == ModulationRoute::Fader;
		rig.delays.fader = delay;
		rig.delays.slots[1] = delay;
		return rig.heard(3072 / block, block);
	};
	for (const uint32_t block : {64U, 96U, 512U})
		for (const uint32_t delay : {64U, 100U, 1000U})
		{
			CAPTURE(block, delay);
			const std::vector<double> jumps = play(LfoWaveform::Pulse, 0, block, ModulationRoute::Plugin);
			const std::vector<double> lateJumps = play(LfoWaveform::Pulse, delay, block, ModulationRoute::Plugin);
			const std::vector<double> glides = play(LfoWaveform::Sine, 0, block, ModulationRoute::Fader);
			const std::vector<double> lateGlides = play(LfoWaveform::Sine, delay, block, ModulationRoute::Fader);
			bool same = true;
			for (size_t i = delay; i < jumps.size(); ++i)
				same = same && lateJumps[i] == jumps[i - delay];
			CHECK(same);
			double difference = 0.0;
			for (size_t i = delay + 64; i < glides.size(); ++i)
				difference = std::max(difference, std::abs(lateGlides[i] - glides[i - delay]));
			CHECK(difference < 1e-9);
		}
}

TEST_CASE("a plugin that interpolates between changes gets what the signal and the automation play", "[unit]")
{
	// High for 128 frames, low for 128.
	Rig rig(
		ModulatorType::Lfo, {{P::Frequency, g_perStep / 4}, {P::LfoWave, lfo(LfoWaveform::Pulse)}, {P::LfoShape, 0.5}});
	rig.plan.targets[0].interpolates = true;
	rig.plan.links[0].amount = 0.25;
	const auto check = [&rig](const std::vector<double>& base)
	{
		const std::vector<double> values = rig.heard(1, 512);
		REQUIRE(values.size() == base.size());
		for (size_t i = 0; i < values.size(); ++i)
			if (std::abs(values[i] - (base[i] + (i / 128 % 2 == 0 ? 0.25 : 0.0))) > 1e-9)
			{
				INFO("frame " << i << " is " << values[i] << " around " << base[i]);
				FAIL_CHECK("the plugin ramps where the signal jumps, or doesn't where the automation ramps");
				break;
			}
	};
	std::vector<double> base(512, 0.0);
	check(base);
	CHECK(rig.plugins.size() == 7); // three jumps, each with a hold point

	// A ramp from the first to the last frame, as AutomationPlayer sends it.
	for (size_t i = 0; i < base.size(); ++i)
		base[i] = static_cast<double>(i) / 1022.0;
	rig.automate(0, 0.0);
	rig.automate(511, 0.5);
	check(base);

	// A step within a step of the signal, with its hold point.
	std::fill(base.begin(), base.begin() + 300, 0.5);
	std::fill(base.begin() + 300, base.end(), 0.1);
	rig.automate(299, 0.5);
	rig.automate(300, 0.1);
	check(base);
	std::fill(base.begin(), base.end(), 0.1);
	check(base);
}

TEST_CASE("the values set in a block without frames are what the next one's move around", "[unit]")
{
	Rig rig(ModulatorType::Macro, {{P::MacroValue, 0.5}});
	rig.plan.links[0].amount = 0.2;
	checkValues(rig.run(1), {0.1});
	rig.plugins.clear();
	rig.automate(0, 0.7);
	rig.plugins.add(rig.automation[0]);
	rig.automation.clear();
	rig.process(graph::TransportBlock{}, 0);
	CHECK(rig.plugins.empty());
	checkValues(rig.run(2), {0.8, 0.8});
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
}

TEST_CASE("an automated instrument parameter meets an LFO's modulation of it in the same block", "[unit]")
{
	// The source route: an instrument's own parameter, which the source takes before it renders. The modulators run
	// before the source, so the lane's events and the moved values meet in the same block, not one block later.
	Rig rig(
		ModulatorType::Lfo, {{P::Frequency, g_perStep / 4}, {P::LfoWave, lfo(LfoWaveform::Pulse)}, {P::LfoShape, 0.5}});
	rig.plan.targets[0].route = ModulationRoute::Source;
	rig.plan.targets[0].automated = true;
	rig.plan.targets[0].minimum = 0.0;
	rig.plan.targets[0].maximum = 1.0;
	rig.plan.links[0].amount = 0.5;
	// High for two steps, low for two: 1 for the first half of each 256-frame cycle, 0 for the second.
	rig.automate(0, 0.2);
	checkValues(rig.run(4), {0.7, 0.7, 0.2, 0.2});
	// A jump of the lane at the block's start moves with the signal there, in the same block.
	rig.automate(0, 0.6);
	checkValues(rig.run(4), {1.0, 1.0, 0.6, 0.6});
}

TEST_CASE("a value that only the plugin knows is what the signal moves, and goes back to it", "[unit]")
{
	Rig rig(ModulatorType::Macro, {{P::MacroValue, 0.5}});
	rig.plan.links[0].amount = 0.2;
	ModulationTarget& target = rig.plan.targets[0];
	target.reported = true;
	target.value = 0.3;
	checkValues(rig.run(1), {0.4});
	// The plugin changed it. Its lanes don't go out again for that.
	const ModulationPlan before = rig.plan;
	target.value = 0.6;
	CHECK(!(rig.plan == before));
	CHECK(rig.plan.sameButReported(before));
	++rig.revision;
	checkValues(rig.run(1), {0.7});
	// With points, the lane's value stays the one that is moved.
	target.automated = true;
	CHECK(!rig.plan.sameButReported(before));
	++rig.revision;
	rig.automate(0, 0.1);
	checkValues(rig.run(1), {0.2});
	target.value = 0.8;
	++rig.revision;
	checkValues(rig.run(1), {0.2});
	target.automated = false;
	++rig.revision;
	checkValues(rig.run(1), {0.9});

	// Values that the plugin got otherwise, such as a state's: the same moved value goes out again, but none while the
	// plugin loads.
	rig.run(1);
	CHECK(rig.plugins.empty());
	++rig.processor.serial;
	rig.run(1);
	REQUIRE(rig.plugins.size() == 1);
	CHECK(rig.plugins[0].parameterValue == Approx(0.9));
	rig.processor.serial = 0;
	rig.plan.links[0].amount = 0.1;
	++rig.revision;
	rig.run(4);
	CHECK(rig.plugins.empty());
	rig.processor.serial = 5;
	checkValues(rig.run(1), {0.85});

	// When the connection goes, the plugin gets what it has by now, also if the player never moved that.
	PlayedLane lane{{AutomationTargetType::Plugin, 3, 0, 0, 7}, PlayedLane::Kind::Plugin, 3, 0.55, 0.0, 1.0, {}};
	lane.reported = true;
	PlayedLane other = lane;
	other.target.slot = 5;
	other.staticValue = 0.2;
	rig.lanes = {other, lane};
	rig.plan.links.clear();
	rig.plan.targets.clear();
	++rig.revision;
	checkValues(rig.run(1), {0.55});
	CHECK(rig.plugins.size() == 1);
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

		// What the modulator plays: its render modulator.
		RenderModulator rendered()
		{
			for (const RenderChannel& render : engine.renderSnapshots().acquire().channels)
				for (const RenderModulator& each : render.modulators)
					if (each.modulator.id == modulator)
						return each;
			return {};
		}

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

TEST_CASE("an envelope follower side-chained from another track moves the track's volume", "[integration]")
{
	// The source track passes the device's sine on; the modulated track's Envelope Follower takes it as its
	// side-chain input (pp. 1075-1076) and opens the fader by what it hears there, not by its own audio.
	Modulated track("envelopeFollower", {{"attack", 0.01}, {"release", 0.01}, {"gain", 1.0}});
	const Json source = run(track.client, "track.add", {{"type", "audio"}}).at("track");
	const ObjectId sourceChannel = source.at("channel").get<ObjectId>();
	// The source track is monitored, so that it plays the device's sine into the side-chain, and has no output,
	// so that the sine doesn't play into the main mix on top of the modulated track as well.
	run(track.client, "channel.set", {{"channel", sourceChannel}, {"monitor", true}, {"output", 0}});
	run(track.client, "channel.set", {{"channel", track.channel}, {"volume", -144.0}});
	run(track.client, "modulator.set",
		{{"modulator", track.modulator},
			{"sideChain", {{{"channel", sourceChannel}, {"level", 6.0}}}}}); // the sine's 0.5, doubled
	// The follower's port on its channel's node is past the hosted instrument's side-chain inputs.
	const RenderModulator rendered = track.rendered();
	REQUIRE(rendered.sideChain.size() == 1);
	CHECK(rendered.sideChain.at(0).input == static_cast<int>(g_maxSideChainInputs));
	CHECK(rendered.sideChain.at(0).channel >= 0);
	const double top = std::pow(10.0, 6.0 / 20.0);
	track.connect({{"type", "volume"}}, 1.0 / top);
	run(track.client, "transport.play");
	const std::vector<float> samples = track.render(48000);
	// The side-chain's level of 1.0 opens the fader to 0 dB: the track's own 0.5 sine plays at 0.5.
	CHECK(loudest(samples, 24000, 47000) == Approx(0.5F).margin(0.01));

	// At 0 dB the side-chain's 0.5 moves the fader half way up: -6 dB, so the sine plays at 0.25.
	run(track.client, "modulator.set",
		{{"modulator", track.modulator}, {"sideChain", {{{"channel", sourceChannel}, {"level", 0.0}}}}});
	run(track.client, "audio.render", {{"frames", 24000}});
	const std::vector<float> quieter =
		run(track.client, "audio.capture", {{"channel", 0}, {"start", 49000}, {"frames", 23000}})
			.at("samples")
			.get<std::vector<float>>();
	CHECK(loudest(quieter, 0, quieter.size()) == Approx(0.25F).margin(0.01));

	// Without the side-chain source, the track's own audio is the input (p. 1051): the same 0.5.
	run(track.client, "modulator.set", {{"modulator", track.modulator}, {"sideChain", nullptr}});
	run(track.client, "audio.render", {{"frames", 24000}});
	const std::vector<float> own =
		run(track.client, "audio.capture", {{"channel", 0}, {"start", 73000}, {"frames", 23000}})
			.at("samples")
			.get<std::vector<float>>();
	CHECK(loudest(own, 0, own.size()) == Approx(0.25F).margin(0.01));
	CHECK(track.rendered().sideChain.empty());
}

TEST_CASE("an envelope follower hears what its own track plays: a clip, an instrument, not an unmonitored input",
	"[integration]")
{
	// A clip of a constant 0.25 on the track, whose device input (a sine of 0.5) is not monitored: the follower's
	// input is the clip alone (p. 1051), so the fader opens to 0.25 (-12 dB) and the clip plays at 0.0625.
	const gnubase::test::TempDir dir;
	gnubase::test::Audio audio;
	audio.channels = 1;
	audio.samples.assign(96000, 0.25F); // long enough for the capture after the first render too
	gnubase::test::writeWav(dir.path() / "level.wav", audio);
	const double top = std::pow(10.0, 6.0 / 20.0); // the fader's, whose range the depth is a part of

	const auto clipOn = [&dir](Client& client, ObjectId track)
	{
		const Json media = run(client, "media.add", {{"path", (dir.path() / "level.wav").u8string()}});
		const Json clip = run(client, "clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id");
		run(client, "audioEvent.add",
			{{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 96000}});
	};
	const auto follower = [](Client& client, ObjectId track, ObjectId& modulator)
	{
		modulator = run(client, "modulator.add",
			{{"track", track}, {"type", "envelopeFollower"},
				{"parameters", {{"attack", 0.01}, {"release", 0.01}, {"gain", 1.0}}}})
						.at("modulator")
						.at("id")
						.get<ObjectId>();
	};
	const auto captureFrom = [](Client& client, int64_t start)
	{
		run(client, "audio.render", {{"frames", 48000}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", start}, {"frames", 40000}})
			.at("samples")
			.get<std::vector<float>>();
	};

	// A clip: with no input monitored, the follower hears only the clip.
	{
		Modulated track("envelopeFollower", {{"attack", 0.01}, {"release", 0.01}, {"gain", 1.0}});
		run(track.client, "channel.set", {{"channel", track.channel}, {"monitor", false}});
		clipOn(track.client, track.track);
		run(track.client, "channel.set", {{"channel", track.channel}, {"volume", -144.0}});
		track.connect({{"type", "volume"}}, 1.0 / top);
		run(track.client, "transport.play");
		const std::vector<float> samples = track.render(48000);
		CHECK(loudest(samples, 24000, 47000) == Approx(0.0625F).margin(0.01));
		// While the input is monitored, the follower hears it too: the clip and the sine together open the fader
		// further, and the sine plays as well.
		run(track.client, "channel.set", {{"channel", track.channel}, {"monitor", true}});
		const std::vector<float> monitored = captureFrom(track.client, 49000);
		CHECK(loudest(monitored, 0, monitored.size()) > 0.3F);
	}

	// An instrument: the follower on the instrument track hears the synth's notes, and with the threshold above
	// their level nothing is processed.
	{
		Engine engine;
		Client client{engine};
		run(client, "audio.setDevice", {{"blockSize", 128}, {"captureSeconds", 2}});
		const Json added = run(client, "track.add", {{"type", "instrument"}}).at("track");
		const ObjectId track = added.at("id").get<ObjectId>();
		const ObjectId channel = added.at("channel").get<ObjectId>();
		run(client, "channel.set", {{"channel", channel}, {"instrument", "testSynth"}});
		constexpr int64_t beat = 1720320;
		const Json part =
			run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * beat}}).at("part");
		run(client, "note.add",
			{{"part", part.at("id")},
				{"notes", {{{"position", 0}, {"length", 4 * beat}, {"pitch", 60}, {"velocity", 1.0}}}}});
		ObjectId modulator = 0;
		follower(client, track, modulator);
		run(client, "channel.set", {{"channel", channel}, {"volume", -144.0}});
		run(client, "modulator.connect",
			{{"modulator", modulator}, {"target", {{"type", "volume"}}}, {"depth", 1.0 / top}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 48000}});
		const std::vector<float> samples =
			run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 48000}})
				.at("samples")
				.get<std::vector<float>>();
		// The synth plays at 0.25: the follower hears it, opens the fader to 0.25 and the note plays at 0.0625.
		CHECK(loudest(samples, 24000, 47000) == Approx(0.0625F).margin(0.02));
		// A threshold above the note's level processes nothing: silence.
		run(client, "modulator.set", {{"modulator", modulator}, {"parameters", {{"threshold", 0.0}}}});
		const std::vector<float> silent = captureFrom(client, 49000);
		CHECK(loudest(silent, 0, silent.size()) < 1e-4F);
	}
}

TEST_CASE("a bypassed modulator's side-chain source still counts in the routing loop check", "[unit]")
{
	Modulated track("envelopeFollower");
	const Json effect = run(track.client, "track.add", {{"type", "effect"}}).at("track");
	const ObjectId effectChannel = effect.at("channel").get<ObjectId>();
	// Side-chain the follower from the effect channel: no loop yet, the track doesn't route there.
	run(track.client, "modulator.set",
		{{"modulator", track.modulator}, {"sideChain", {{{"channel", effectChannel}, {"level", 0.0}}}}});
	CHECK(run(track.client, "modulator.list").at("modulators").at(0).at("sideChain").size() == 1);
	// Bypass the modulator, then route the track to the effect channel: refused, the bypassed modulator's source
	// would close a loop once the bypass goes off.
	run(track.client, "modulator.set", {{"modulator", track.modulator}, {"bypass", true}});
	CHECK_THAT(reject(track.client, "channel.set", {{"channel", track.channel}, {"output", effectChannel}}),
		ContainsSubstring("loop"));
	// The same while it is on.
	run(track.client, "modulator.set", {{"modulator", track.modulator}, {"bypass", false}});
	CHECK_THAT(reject(track.client, "channel.set", {{"channel", track.channel}, {"output", effectChannel}}),
		ContainsSubstring("loop"));
	// Setting a source that would loop is refused while the modulator is bypassed too: with the source off, the
	// track can route to the effect channel, and a side-chain from it then loops.
	run(track.client, "modulator.set", {{"modulator", track.modulator}, {"sideChain", Json::array()}});
	run(track.client, "channel.set", {{"channel", track.channel}, {"output", effectChannel}});
	run(track.client, "modulator.set", {{"modulator", track.modulator}, {"bypass", true}});
	const Json looping = {{{"channel", effectChannel}, {"level", 0.0}}};
	CHECK_THAT(reject(track.client, "modulator.set", {{"modulator", track.modulator}, {"sideChain", looping}}),
		ContainsSubstring("loop"));
	// With the track routed away again, the source fits and switching the bypass off is accepted.
	run(track.client, "channel.set", {{"channel", track.channel}, {"output", 0}});
	run(track.client, "modulator.set", {{"modulator", track.modulator}, {"sideChain", looping}});
	run(track.client, "modulator.set", {{"modulator", track.modulator}, {"bypass", false}});
	CHECK(run(track.client, "modulator.list").at("modulators").at(0).at("bypass") == false);
}

TEST_CASE("a macro knob moves a built-in plugin's parameter and the pan", "[integration]")
{
	Modulated track("macro", {{"value", 1.0}});
	const ObjectId slot =
		run(track.client, "plugin.insert", {{"channel", track.channel}, {"plugin", "builtin:gainPan"}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	gnubase::test::waitForPlugin(track.client, slot);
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

TEST_CASE("a modulator's waveform says what it plays over its cycle", "[unit]")
{
	Engine engine;
	Client client(engine);
	const auto track = run(client, "track.add", {{"type", "audio"}}).at("track").at("id").get<ObjectId>();
	const auto add = [&client, track](const std::string& type, const Json& parameters)
	{
		return run(client, "modulator.add", {{"track", track}, {"type", type}, {"parameters", parameters}})
			.at("modulator");
	};
	const auto wave = [](const Json& modulator) { return modulator.at("waveform").get<std::vector<double>>(); };

	// A sine goes from the middle up to its top a quarter through the cycle and down to its bottom three quarters
	// through it (p. 1049), as it plays.
	const Json lfo = add("lfo", {{"syncMode", 0}, {"frequency", 1.0}, {"shape", 0.0}});
	const std::vector<double> sine = wave(lfo);
	REQUIRE(sine.size() == g_modulatorWaveformPoints);
	CHECK(sine.at(0) == Approx(0.52).margin(0.03));
	CHECK(sine.at(sine.size() / 4) == Approx(1.0).margin(0.01));
	CHECK(sine.at(sine.size() / 2) == Approx(0.5).margin(0.05));
	CHECK(sine.at((3 * sine.size()) / 4) == Approx(0.0).margin(0.01));
	// The list says the same, and a change of the parameters changes what it says.
	CHECK(
		run(client, "modulator.list", {{"track", track}}).at("modulators").at(0).at("waveform") == lfo.at("waveform"));
	const Json pulsed = run(
		client, "modulator.set", {{"modulator", lfo.at("id")}, {"parameters", {{"waveform", 3.0}, {"shape", 0.25}}}})
							.at("modulator");
	const std::vector<double> pulse = wave(pulsed);
	for (size_t i = 0; i < pulse.size(); ++i)
		CHECK(pulse.at(i) == (i < pulse.size() / 4 ? 1.0 : 0.0));

	// A Step Modulator's whole sequence of steps, each one a part of the cycle's length.
	const Json step = add("step",
		{{"numberOfSteps", 4}, {"step1", 0.0}, {"step2", 0.25}, {"step3", 0.5}, {"step4", 0.75}, {"slope", 0.0}});
	const std::vector<double> steps = wave(step);
	const size_t perStep = steps.size() / 4;
	for (size_t i = 0; i < steps.size(); ++i)
	{
		const size_t stepIndex = i / perStep;
		CHECK(steps.at(i) == Approx(0.25 * static_cast<double>(stepIndex)));
	}

	// A Shaper's envelope, its start and end levels linked (p. 1055).
	const ObjectId shaper = add("shaper", {{"syncMode", 0}, {"frequency", 1.0}}).at("id").get<ObjectId>();
	const Json shaped = run(client, "modulator.set",
		{{"modulator", shaper},
			{"nodes",
				Json::array({{{"position", 0.0}, {"value", 0.0}}, {{"position", 0.5}, {"value", 1.0}},
					{{"position", 1.0}, {"value", 0.0}}})}})
							.at("modulator");
	const std::vector<double> shape = wave(shaped);
	CHECK(shape.front() == Approx(0.0).margin(0.02));
	CHECK(shape.at(shape.size() / 2) == Approx(1.0).margin(0.02));
	CHECK(shape.back() == Approx(0.0).margin(0.02));
	for (size_t i = 1; i <= shape.size() / 2; ++i)
		CHECK(shape.at(i) >= shape.at(i - 1));
	CHECK(shape.at(shape.size() / 4) > 0.4);

	// What doesn't move within a cycle is one value all along, and an Envelope Follower's output, which only the audio
	// it hears decides, has none.
	const std::vector<double> macro = wave(add("macro", {{"value", 0.25}}));
	CHECK(std::count(macro.begin(), macro.end(), 0.25) == static_cast<ptrdiff_t>(macro.size()));
	CHECK(!add("envelopeFollower", Json::object()).contains("waveform"));
}

TEST_CASE("modulators are added, changed, moved, connected and removed, each in one undo step", "[unit]")
{
	Modulated track("lfo");
	const Json types = run(track.client, "modulator.types").at("types");
	CHECK(types.size() == 11);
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
	// Assign to Modulator > Add Modulator (p. 1072): a new one with its connection, in one step.
	const Json assigned = step("modulator.add",
		{{"track", track.track}, {"type", "random"},
			{"connections", Json::array({{{"target", {{"type", "pan"}}}, {"depth", 0.5}}})}});
	CHECK(assigned.at("modulator") == states.back().back());
	CHECK(states.back().back().at("connections").at(0).at("target") == Json{{"type", "pan"}});
	CHECK(states.back().back().at("connections").at(0).at("depth") == 0.5);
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

TEST_CASE("a connection says the range its depth and polarity move its destination over", "[unit]")
{
	Modulated track("lfo");
	// The project's top is 6 dB, so the fader's gain is 1 at that point: a quarter of its range is 0.4988 of gain.
	// The engine adds the depth to the linear gain, not to the decibels, which would show 6 dB here.
	run(track.client, "channel.set", {{"channel", track.channel}, {"volume", -6.0}});
	const ObjectId volume = track.connect({{"type", "volume"}}, 0.25);
	const auto connection = [&](ObjectId id)
	{
		for (const Json& modulator : track.list())
			for (const Json& each : modulator.at("connections"))
				if (each.at("id") == id)
					return each;
		return Json::object();
	};
	const auto lowest = [&](ObjectId id) { return connection(id).at("lowest").get<double>(); };
	const auto highest = [&](ObjectId id) { return connection(id).at("highest").get<double>(); };
	CHECK(lowest(volume) == Approx(-6.0));
	CHECK(highest(volume) == Approx(0.0).margin(1e-3));
	// Bipolar, the same depth takes it down by the same gain: about -52.5 dB, not -43.5 dB, which the decibels would
	// give, and the panel showed.
	run(track.client, "modulator.setConnection", {{"connection", volume}, {"bipolar", true}});
	CHECK(lowest(volume) == Approx(-52.5).margin(0.01));
	CHECK(highest(volume) == Approx(0.0).margin(1e-3));
	// -12 dB with a depth of 0.1 reaches about -6.9 dB, not 3 dB.
	run(track.client, "modulator.setConnection", {{"connection", volume}, {"bipolar", false}, {"depth", 0.1}});
	run(track.client, "channel.set", {{"channel", track.channel}, {"volume", -12.0}});
	CHECK(lowest(volume) == Approx(-12.0));
	CHECK(highest(volume) == Approx(-6.92).margin(0.01));
	// A send's level is one of the three: from silence, as the fader.
	const ObjectId effect =
		run(track.client, "track.add", {{"type", "effect"}}).at("track").at("channel").get<ObjectId>();
	run(track.client, "channel.set",
		{{"channel", track.channel}, {"sends", {{{"send", 1}, {"destination", effect}, {"on", true}, {"level", -6.0}}}},
			{"volume", 0.0}});
	const ObjectId send = track.connect({{"type", "sendLevel"}, {"number", 1}}, 0.25);
	CHECK(lowest(send) == Approx(-6.0));
	CHECK(highest(send) == Approx(0.0).margin(1e-3));
	// The strip's pre gain plays as a gain too, from its bottom, -24 dB: a tenth of that range from 0 dB reaches about
	// 8.2 dB, where a tenth of the decibels would be 4.8 dB. The top clamps at the parameter's own 24 dB.
	run(track.client, "channel.set", {{"channel", track.channel}, {"pre", {{"gain", 0.0}}}});
	const ObjectId preGain = track.connect({{"type", "strip"}, {"parameter", 0}}, 0.1);
	CHECK(lowest(preGain) == Approx(0.0));
	CHECK(highest(preGain) == Approx(8.23).margin(0.01));
	run(track.client, "modulator.setConnection", {{"connection", preGain}, {"depth", 1.0}});
	CHECK(highest(preGain) == Approx(24.0));
	// Other destinations have the depth move their value as it is: the pan's own range is -1 to 1.
	run(track.client, "channel.set", {{"channel", track.channel}, {"pan", 0.5}});
	const ObjectId pan = track.connect({{"type", "pan"}}, 0.25);
	CHECK(lowest(pan) == Approx(0.5));
	CHECK(highest(pan) == Approx(1.0));
	run(track.client, "modulator.setConnection", {{"connection", pan}, {"bipolar", true}});
	CHECK(lowest(pan) == Approx(0.0));
	CHECK(highest(pan) == Approx(1.0));
	// And so does another modulator's parameter, in that modulator's range: a macro knob's value is 0 to 1.
	const ObjectId knob = track.add("macro", {{"value", 0.5}});
	const ObjectId toKnob = track.connect({{"type", "modulator"}, {"modulator", knob}, {"parameter", "value"}}, 0.25);
	CHECK(lowest(toKnob) == Approx(0.5));
	CHECK(highest(toKnob) == Approx(0.75));
}

TEST_CASE("a modulator's A/B settings switch, apply, keep their banks on load and in presets", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json track = run(client, "track.add", {{"type", "audio"}}).at("track");
	const ObjectId lfo = run(client, "modulator.add", {{"track", track.at("id")}, {"type", "lfo"}})
							 .at("modulator")
							 .at("id")
							 .get<ObjectId>();
	const ObjectId shaper = run(client, "modulator.add", {{"track", track.at("id")}, {"type", "shaper"}})
								.at("modulator")
								.at("id")
								.get<ObjectId>();
	const auto list = [&](ObjectId id)
	{
		const Json modulators = run(client, "modulator.list").at("modulators");
		for (const Json& each : modulators)
			if (each.at("id") == id)
				return each;
		return Json::object();
	};
	const auto frequency = [&](ObjectId id) { return list(id).at("parameters").at("frequency").get<double>(); };
	const auto nodes = [&](ObjectId id) { return list(id).at("nodes"); };
	std::atomic<int> announced = 0;
	const Listener listener(
		engine, [&announced](const Event& event) { announced += event.name == "modulators.changed" ? 1 : 0; });
	run(client, "modulator.set", {{"modulator", lfo}, {"parameters", {{"frequency", 4.5}}}});
	std::vector<Json> states = {run(client, "modulator.list").at("modulators")};
	const auto step = [&](const std::string& command, const Json& parameters)
	{
		const int before = run(client, "history.get").at("position").get<int>();
		const Json result = run(client, command, parameters);
		CHECK(run(client, "history.get").at("position") == before + 1);
		states.push_back(run(client, "modulator.list").at("modulators"));
		return result;
	};

	// A starts without B; the first switch copies A into B and makes B active (the settings stay the same).
	CHECK(list(lfo).value("settingsB", false) == false);
	const Json first = step("modulator.compare", {{"modulator", lfo}});
	CHECK(first.at("modulator").at("settingsB") == true);
	CHECK(first.at("modulator").at("parameters").at("frequency") == 4.5);
	// Changes go to the active bank B; switching back restores A and switches again restores B.
	step("modulator.set", {{"modulator", lfo}, {"parameters", {{"frequency", 9.0}}}});
	CHECK(frequency(lfo) == 9.0);
	const Json back = step("modulator.compare", {{"modulator", lfo}});
	CHECK(back.at("modulator").at("settingsB") == false);
	CHECK(back.at("modulator").at("parameters").at("frequency") == 4.5);
	step("modulator.compare", {{"modulator", lfo}});
	CHECK(list(lfo).at("settingsB") == true);
	CHECK(frequency(lfo) == 9.0);
	// Apply Current Settings to A and B copies the active bank to the other one and stays on it.
	const Json applied = step("modulator.applyCompare", {{"modulator", lfo}});
	CHECK(applied.at("modulator").at("settingsB") == true);
	CHECK(applied.at("modulator").at("parameters").at("frequency") == 9.0);
	step("modulator.set", {{"modulator", lfo}, {"parameters", {{"frequency", 3.0}}}});
	step("modulator.compare", {{"modulator", lfo}});
	CHECK(frequency(lfo) == 9.0);
	step("modulator.compare", {{"modulator", lfo}});
	CHECK(frequency(lfo) == 3.0);

	// A shaper's nodes are part of its settings as well.
	const Json nodesA = Json::array({{{"position", 0.0}, {"value", 0.2}}, {{"position", 0.5}, {"value", 0.8}},
		{{"position", 1.0}, {"value", 0.2}}});
	const Json nodesB = Json::array({{{"position", 0.0}, {"value", 0.6}}, {{"position", 0.5}, {"value", 0.1}},
		{{"position", 1.0}, {"value", 0.6}}});
	step("modulator.set", {{"modulator", shaper}, {"nodes", nodesA}});
	step("modulator.compare", {{"modulator", shaper}});
	CHECK(nodes(shaper).at(0).at("value") == 0.2);
	step("modulator.set", {{"modulator", shaper}, {"nodes", nodesB}});
	step("modulator.compare", {{"modulator", shaper}});
	CHECK(nodes(shaper).at(0).at("value") == 0.2);
	CHECK(nodes(shaper).at(1).at("value") == 0.8);
	step("modulator.compare", {{"modulator", shaper}});
	CHECK(nodes(shaper).at(0).at("value") == 0.6);

	// Undo and redo walk through every state.
	for (size_t i = states.size() - 1; i > 0; --i)
	{
		run(client, "history.undo");
		CHECK(run(client, "modulator.list").at("modulators") == states[i - 1]);
	}
	for (size_t i = 1; i < states.size(); ++i)
	{
		run(client, "history.redo");
		CHECK(run(client, "modulator.list").at("modulators") == states[i]);
	}

	// Both banks go into the project file, and the active bank is what a duplicate starts with.
	const Json before = run(client, "modulator.list").at("modulators");
	const std::string file = (dir.path() / "ab.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	CHECK(run(client, "modulator.list").at("modulators").empty());
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "modulator.list").at("modulators") == before);
	CHECK(list(lfo).at("settingsB") == true);
	CHECK(frequency(lfo) == 3.0);
	run(client, "modulator.compare", {{"modulator", lfo}});
	CHECK(frequency(lfo) == 9.0); // the other bank came back too
	run(client, "modulator.compare", {{"modulator", lfo}});
	const Json copy = run(client, "modulator.add", {{"copy", lfo}}).at("modulator");
	CHECK(copy.at("settingsB") == true);
	CHECK(copy.at("parameters").at("frequency") == 3.0);
	run(client, "modulator.compare", {{"modulator", copy.at("id")}});
	CHECK(frequency(copy.at("id").get<ObjectId>()) == 9.0);

	// A preset keeps the active settings only: loading it leaves the other bank and the active bank's side alone.
	const Json saved = run(client, "modulator.savePreset", {{"modulator", lfo}, {"name", "Bank"}});
	const std::string text = gnubase::files::readFile(saved.at("file").get<std::string>()).value_or("");
	const Json preset = Json::parse(text, nullptr, false);
	REQUIRE(preset.is_object());
	CHECK(preset.at("parameters").at("frequency") == 3.0);
	CHECK(!preset.contains("settingsB"));
	CHECK(!preset.contains("otherParameters"));
	CHECK(!preset.contains("otherNodes"));
	const ObjectId other = run(client, "modulator.add", {{"track", track.at("id")}, {"type", "lfo"}})
							   .at("modulator")
							   .at("id")
							   .get<ObjectId>();
	run(client, "modulator.set", {{"modulator", other}, {"parameters", {{"frequency", 2.0}}}});
	run(client, "modulator.compare", {{"modulator", other}});
	run(client, "modulator.loadPreset", {{"modulator", other}, {"name", "Bank"}});
	CHECK(list(other).at("settingsB") == true);
	CHECK(frequency(other) == 3.0);
	run(client, "modulator.compare", {{"modulator", other}});
	CHECK(list(other).at("settingsB") == false);
	CHECK(frequency(other) == 2.0);
	CHECK(announced > 0);
}

TEST_CASE("a modulator's side-chain input is set, refused, saved and copied with it", "[unit]")
{
	Modulated track("envelopeFollower");
	const Json source = run(track.client, "track.add", {{"type", "audio"}}).at("track");
	const ObjectId sourceChannel = source.at("channel").get<ObjectId>();
	const Json midi = run(track.client, "track.add", {{"type", "midi"}}).at("track");
	const ObjectId midiChannel = midi.at("channel").get<ObjectId>();
	const Json macro =
		run(track.client, "modulator.add", {{"track", track.track}, {"type", "macro"}}).at("modulator").at("id");
	const auto set = [&](const Json& sideChain)
	{ return run(track.client, "modulator.set", {{"modulator", track.modulator}, {"sideChain", sideChain}}); };
	const auto refused = [&](const Json& sideChain, const std::string& why)
	{
		CHECK_THAT(reject(track.client, "modulator.set", {{"modulator", track.modulator}, {"sideChain", sideChain}}),
			ContainsSubstring(why));
	};

	// Only an Envelope Follower or Sample & Hold has a side-chain input (pp. 1075-1076).
	CHECK_THAT(reject(track.client, "modulator.set",
				   {{"modulator", macro}, {"sideChain", Json::array({{{"channel", sourceChannel}}})}}),
		ContainsSubstring("side-chain input"));
	set({{{"channel", sourceChannel}, {"level", -6.0}, {"preFader", true}}});
	const Json listed = track.list().at(0).at("sideChain");
	REQUIRE(listed.size() == 1);
	CHECK(listed.at(0).at("channel") == sourceChannel);
	CHECK(listed.at(0).at("level") == -6.0);
	CHECK(listed.at(0).at("preFader") == true);
	set(Json::array()); // off again
	CHECK(track.list().at(0).at("sideChain").empty());

	refused({{{"channel", midiChannel}}}, "MIDI channel");
	refused({{{"channel", 999}}}, "no channel");
	refused({{{"channel", sourceChannel}, {"level", 100.0}}}, "dB");
	refused({{{"channel", sourceChannel}, {"level", -200.0}}}, "dB");
	Json nine = Json::array();
	for (int i = 0; i < 9; ++i)
		nine.push_back({{"channel", sourceChannel}});
	refused(nine, "at most 8");
	// A source that would come back to the modulator's channel through routing is refused as a loop: the source
	// channel records an effect channel the modulator's channel plays to (pp. 1075-1076).
	const ObjectId loopedChannel =
		run(track.client, "track.add", {{"type", "audio"}}).at("track").at("channel").get<ObjectId>();
	const ObjectId effectChannel =
		run(track.client, "track.add", {{"type", "effect"}}).at("track").at("channel").get<ObjectId>();
	run(track.client, "channel.set", {{"channel", track.channel}, {"output", effectChannel}});
	run(track.client, "channel.set", {{"channel", loopedChannel}, {"input", effectChannel}});
	refused({{{"channel", loopedChannel}}}, "loop");
	run(track.client, "channel.set", {{"channel", loopedChannel}, {"input", 0}});
	run(track.client, "channel.set", {{"channel", track.channel}, {"output", 0}});
	set({{{"channel", sourceChannel}, {"level", -3.0}}});

	// It goes into the project file, and a copy of the track keeps it, pointing at the same source.
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "sidechain.dawproject").u8string();
	run(track.client, "project.save", {{"path", file}});
	const Json before = track.list();
	const Json copy = run(track.client, "track.duplicate", {{"track", track.track}}).at("track");
	const Json copied = run(track.client, "modulator.list", {{"track", copy.at("id")}}).at("modulators");
	REQUIRE(copied.size() == 2);
	CHECK(copied.at(0).at("sideChain") == before.at(0).at("sideChain"));
	run(track.client, "project.new");
	run(track.client, "project.load", {{"path", file}});
	CHECK(track.list() == before);
	// The source track's removal takes the side-chain source along.
	run(track.client, "track.remove", {{"track", source.at("id")}});
	CHECK(track.list().at(0).at("sideChain").empty());
	run(track.client, "history.undo");
	CHECK(track.list() == before);
}

TEST_CASE("modulator presets are saved, listed, loaded, removed and made the default", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 128}, {"captureSeconds", 1}});
	const Json track = run(client, "track.add", {{"type", "audio"}}).at("track");
	const ObjectId modulator = run(client, "modulator.add", {{"track", track.at("id")}, {"type", "lfo"}})
								   .at("modulator")
								   .at("id")
								   .get<ObjectId>();
	run(client, "modulator.set",
		{{"modulator", modulator}, {"parameters", {{"frequency", 3.5}, {"waveform", 2}, {"shape", 0.25}}}});

	// Nothing yet, then a saved preset, listed with its file.
	CHECK(run(client, "modulator.presets", {{"type", "lfo"}}).at("presets").empty());
	std::atomic<int> changed = 0;
	const Listener listener(
		engine, [&changed](const Event& event) { changed += event.name == "modulator.presetsChanged" ? 1 : 0; });
	const Json saved = run(client, "modulator.savePreset", {{"modulator", modulator}, {"name", "Wobble"}});
	CHECK(saved.at("name") == "Wobble");
	CHECK(std::filesystem::is_regular_file(saved.at("file").get<std::string>()));
	const Json listed = run(client, "modulator.presets", {{"type", "lfo"}}).at("presets");
	REQUIRE(listed.size() == 1);
	CHECK(listed.at(0).at("name") == "Wobble");
	CHECK(listed.at(0).at("file") == saved.at("file"));
	CHECK(listed.at(0).at("default") == false);
	CHECK(changed == 1);

	// Loading it applies the settings, in one undo step, but not the connections.
	run(client, "modulator.connect", {{"modulator", modulator}, {"target", {{"type", "volume"}}}, {"depth", 0.5}});
	const int position = run(client, "history.get").at("position").get<int>();
	run(client, "modulator.set", {{"modulator", modulator}, {"parameters", {{"frequency", 1.0}}}});
	const Json loaded = run(client, "modulator.loadPreset", {{"modulator", modulator}, {"name", "Wobble"}});
	CHECK(loaded.at("modulator").at("parameters").at("frequency") == 3.5);
	CHECK(loaded.at("modulator").at("parameters").at("waveform") == 2);
	CHECK(loaded.at("modulator").at("connections").size() == 1);
	CHECK(run(client, "history.get").at("position") == position + 2);
	run(client, "history.undo");
	CHECK(run(client, "modulator.list").at("modulators").at(0).at("parameters").at("frequency") == 1.0);

	// Another type's preset doesn't load, and a missing one doesn't either.
	const ObjectId shaper = run(client, "modulator.add", {{"track", track.at("id")}, {"type", "shaper"}})
								.at("modulator")
								.at("id")
								.get<ObjectId>();
	CHECK_THAT(reject(client, "modulator.loadPreset", {{"modulator", shaper}, {"name", "Wobble"}}),
		ContainsSubstring("another modulator type"));
	CHECK_THAT(reject(client, "modulator.loadPreset", {{"modulator", modulator}, {"name", "None"}}),
		ContainsSubstring("no lfo preset"));
	CHECK_THAT(reject(client, "modulator.presets", {{"type", "wobble"}}), ContainsSubstring("no modulator type"));

	// The default preset, which a new modulator of the type starts with (p. 1075).
	CHECK(run(client, "modulator.defaultPresets").at("defaults").empty());
	run(client, "modulator.setDefaultPreset", {{"type", "lfo"}, {"name", "Wobble"}});
	const Json defaults = run(client, "modulator.defaultPresets").at("defaults");
	REQUIRE(defaults.size() == 1);
	CHECK(defaults.at(0).at("type") == "lfo");
	CHECK(defaults.at(0).at("name") == "Wobble");
	CHECK(run(client, "modulator.presets", {{"type", "lfo"}}).at("presets").at(0).at("default") == true);
	const Json added = run(client, "modulator.add", {{"track", track.at("id")}, {"type", "lfo"}});
	CHECK(added.at("modulator").at("parameters").at("frequency") == 3.5);
	CHECK(added.at("modulator").at("parameters").at("shape") == 0.25);
	// Given parameters win over the default preset's.
	const Json explicitParameters = run(
		client, "modulator.add", {{"track", track.at("id")}, {"type", "lfo"}, {"parameters", {{"frequency", 9.0}}}});
	CHECK(explicitParameters.at("modulator").at("parameters").at("frequency") == 9.0);
	CHECK(explicitParameters.at("modulator").at("parameters").at("shape") == 0.25);
	// savePreset with default true does the same as setDefaultPreset.
	run(client, "modulator.set", {{"modulator", modulator}, {"parameters", {{"frequency", 2.0}}}});
	run(client, "modulator.savePreset", {{"modulator", modulator}, {"name", "Slow"}, {"default", true}});
	CHECK(run(client, "modulator.defaultPresets").at("defaults").at(0).at("name") == "Slow");
	const Json withDefault = run(client, "modulator.add", {{"track", track.at("id")}, {"type", "lfo"}});
	CHECK(withDefault.at("modulator").at("parameters").at("frequency") == 2.0);
	run(client, "modulator.clearDefaultPreset", {{"type", "lfo"}});
	CHECK(run(client, "modulator.defaultPresets").at("defaults").empty());
	const Json plain = run(client, "modulator.add", {{"track", track.at("id")}, {"type", "lfo"}});
	CHECK(plain.at("modulator").at("parameters").at("frequency") == 1.0);
	// Removing the preset clears the default too.
	run(client, "modulator.setDefaultPreset", {{"type", "lfo"}, {"name", "Wobble"}});
	run(client, "modulator.removePreset", {{"type", "lfo"}, {"name", "Wobble"}});
	CHECK(run(client, "modulator.presets", {{"type", "lfo"}}).at("presets").size() == 1);
	CHECK(run(client, "modulator.defaultPresets").at("defaults").empty());
	CHECK(!std::filesystem::is_regular_file(saved.at("file").get<std::string>()));
	CHECK(changed >= 5);
	// A name that can't be a file name is refused.
	CHECK_THAT(
		reject(client, "modulator.savePreset", {{"modulator", modulator}, {"name", "a/b"}}), ContainsSubstring("name"));
}

TEST_CASE("Load next and Load previous Program step through a modulator's type's presets", "[unit]")
{
	// Reference manual p. 1069: the presets of the type in their order, around from an end to the other, each step one
	// undo step.
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 128}, {"captureSeconds", 1}});
	const Json track = run(client, "track.add", {{"type", "audio"}}).at("track");
	const ObjectId modulator = run(client, "modulator.add", {{"track", track.at("id")}, {"type", "lfo"}})
								   .at("modulator")
								   .at("id")
								   .get<ObjectId>();
	const auto frequency = [&client]
	{ return run(client, "modulator.list").at("modulators").at(0).at("parameters").at("frequency"); };
	const auto step = [&client, modulator](int direction)
	{ return run(client, "modulator.stepPreset", {{"modulator", modulator}, {"direction", direction}}); };
	// No preset of the type: refused.
	CHECK_THAT(reject(client, "modulator.stepPreset", {{"modulator", modulator}, {"direction", 1}}),
		ContainsSubstring("no lfo preset"));
	// Three presets, which the list orders by name.
	for (const auto& [name, hertz] : {std::pair<const char*, double>{"Slow", 2.0}, {"Medium", 4.0}, {"Fast", 8.0}})
	{
		run(client, "modulator.set", {{"modulator", modulator}, {"parameters", {{"frequency", hertz}}}});
		run(client, "modulator.savePreset", {{"modulator", modulator}, {"name", name}});
	}
	// The first one, then forward, and around from the last to the first.
	const Json first = step(1);
	CHECK(first.at("name") == "Fast");
	CHECK(first.at("modulator").at("parameters").at("frequency") == 8.0);
	CHECK(frequency() == 8.0);
	CHECK(step(1).at("name") == "Medium");
	CHECK(step(1).at("name") == "Slow");
	CHECK(step(1).at("name") == "Fast");
	// Backward, and around the other way.
	CHECK(step(-1).at("name") == "Slow");
	CHECK(frequency() == 2.0);
	CHECK(step(-1).at("name") == "Medium");
	// A modulator that loaded none yet starts at the last one backward.
	const ObjectId other = run(client, "modulator.add", {{"track", track.at("id")}, {"type", "lfo"}})
							   .at("modulator")
							   .at("id")
							   .get<ObjectId>();
	CHECK(run(client, "modulator.stepPreset", {{"modulator", other}, {"direction", -1}}).at("name") == "Slow");
	// Each step is one undo step, and a direction other than 1 and -1 is refused.
	const int position = run(client, "history.get").at("position").get<int>();
	step(1);
	CHECK(run(client, "history.get").at("position") == position + 1);
	CHECK_THAT(reject(client, "modulator.stepPreset", {{"modulator", modulator}, {"direction", 2}}),
		ContainsSubstring("direction"));

	// A project that is made or loaded starts at the first preset again: another project's modulator has the same id,
	// and the place this one stood in is no longer its own.
	step(1);
	step(1); // the first preset again, whose next is the second one
	run(client, "project.new");
	const Json again = run(client, "track.add", {{"type", "audio"}}).at("track");
	const Json same = run(client, "modulator.add", {{"track", again.at("id")}, {"type", "lfo"}}).at("modulator");
	CHECK(same.at("id") == modulator);
	CHECK(run(client, "modulator.stepPreset", {{"modulator", same.at("id")}, {"direction", 1}}).at("name") == "Fast");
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
	// With a refused connection, after one that is taken, it adds nothing (Assign to Modulator > Add Modulator).
	const Json before = track.list();
	const Json position = run(track.client, "history.get").at("position");
	refused("modulator.add",
		{{"track", track.track}, {"type", "random"},
			{"connections", Json::array({{{"target", {{"type", "pan"}}}}, {{"target", {{"type", "mute"}}}}})}},
		"target.type");
	CHECK(track.list() == before);
	CHECK(run(track.client, "history.get").at("position") == position);
	refused("modulator.set", {{"modulator", track.modulator}, {"parameters", {{"frequency", 100.0}}}}, "frequency");
	refused("modulator.set", {{"modulator", track.modulator}, {"parameters", {{"speed", 1.0}}}}, "speed");
	refused("modulator.set", {{"modulator", track.modulator}, {"nodes", Json::array()}}, "shaper");
	refused("modulator.set", {{"modulator", track.modulator}, {"trigger", other}}, "MIDI or instrument");
	const auto connect = [&](const Json& target, const std::string& why)
	{ refused("modulator.connect", {{"modulator", track.modulator}, {"target", target}}, why); };
	connect({{"type", "mute"}}, "target.type");
	for (const uint32_t parameter : {uint32_t{StripParameter::LimiterOn}, uint32_t{StripParameter::Phase},
			 uint32_t{StripParameter::LowCutSlope}, StripParameter::band(1, StripParameter::BandType)})
		connect({{"type", "strip"}, {"parameter", parameter}}, "switches");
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

	// A trigger track that isn't duplicated along triggers the copy too.
	const Json midi = run(track.client, "track.add", {{"type", "midi"}}).at("track").at("id");
	run(track.client, "modulator.set", {{"modulator", macro}, {"trigger", midi}});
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
	CHECK(copied.at(1).at("trigger") == midi);
	CHECK(copied.at(0).at("trigger") == 0);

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

TEST_CASE(
	"track.loadPreset gives tracks the preset's modulators, with their connections and sources remapped", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json source = run(client, "track.add", {{"type", "audio"}, {"name", "Source"}}).at("track");
	const ObjectId sourceTrack = source.at("id").get<ObjectId>();
	const ObjectId sourceChannel = source.at("channel").get<ObjectId>();
	const Json side = run(client, "track.add", {{"type", "audio"}, {"name", "Side"}}).at("track");
	const ObjectId sideTrack = side.at("id").get<ObjectId>();
	const ObjectId sideChannel = side.at("channel").get<ObjectId>();
	const Json trigger = run(client, "track.add", {{"type", "midi"}, {"name", "Trigger"}}).at("track");
	const ObjectId triggerTrack = trigger.at("id").get<ObjectId>();
	const ObjectId slot = run(client, "plugin.insert", {{"channel", sourceChannel}, {"plugin", "builtin:gainPan"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	const ObjectId lfo = run(client, "modulator.add",
		{{"track", sourceTrack}, {"type", "lfo"}, {"name", "Wobble"},
			{"parameters", {{"frequency", 4.5}, {"retriggerMode", 2}}}})
							 .at("modulator")
							 .at("id")
							 .get<ObjectId>();
	run(client, "modulator.set", {{"modulator", lfo}, {"trigger", triggerTrack}});
	run(client, "modulator.connect",
		{{"modulator", lfo}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}}, {"depth", 0.5}});
	run(client, "modulator.connect", {{"modulator", lfo}, {"target", {{"type", "volume"}}}, {"depth", 0.25}});
	const ObjectId macro = run(client, "modulator.add", {{"track", sourceTrack}, {"type", "macro"}, {"name", "Knob"}})
							   .at("modulator")
							   .at("id")
							   .get<ObjectId>();
	run(client, "modulator.connect",
		{{"modulator", macro}, {"target", {{"type", "modulator"}, {"modulator", lfo}, {"parameter", "frequency"}}},
			{"depth", 0.5}});
	const ObjectId follower = run(client, "modulator.add", {{"track", sourceTrack}, {"type", "envelopeFollower"}})
								  .at("modulator")
								  .at("id")
								  .get<ObjectId>();
	run(client, "modulator.set",
		{{"modulator", follower}, {"sideChain", {{{"channel", sideChannel}, {"level", 3.0}}}}});
	run(client, "track.savePreset", {{"tracks", {sourceTrack, sideTrack, triggerTrack}}, {"name", "Modulated"}});

	const Json target = run(client, "track.add", {{"type", "audio"}, {"name", "Target"}}).at("track");
	const ObjectId targetTrack = target.at("id").get<ObjectId>();
	const ObjectId targetChannel = target.at("channel").get<ObjectId>();
	const Json targetSide = run(client, "track.add", {{"type", "audio"}, {"name", "Target Side"}}).at("track");
	const ObjectId targetSideTrack = targetSide.at("id").get<ObjectId>();
	const ObjectId targetSideChannel = targetSide.at("channel").get<ObjectId>();
	const Json targetTrigger = run(client, "track.add", {{"type", "midi"}, {"name", "Target Trigger"}}).at("track");
	const ObjectId targetTriggerTrack = targetTrigger.at("id").get<ObjectId>();
	const ObjectId old = run(client, "modulator.add", {{"track", targetTrack}, {"type", "random"}})
							 .at("modulator")
							 .at("id")
							 .get<ObjectId>();
	run(client, "modulator.connect", {{"modulator", old}, {"target", {{"type", "volume"}}}, {"depth", 0.5}});
	const Json before = run(client, "modulator.list", {{"track", targetTrack}}).at("modulators");
	const size_t steps = run(client, "history.get").at("steps").size();
	run(client, "track.loadPreset",
		{{"tracks", {targetTrack, targetSideTrack, targetTriggerTrack}}, {"name", "Modulated"}});
	CHECK(run(client, "history.get").at("steps").size() == steps + 1);

	Json modulators = run(client, "modulator.list", {{"track", targetTrack}}).at("modulators");
	REQUIRE(modulators.size() == 3);
	CHECK(modulators.at(0).at("type") == "lfo");
	CHECK(modulators.at(0).at("name") == "Wobble");
	CHECK(modulators.at(0).at("parameters").at("frequency") == 4.5);
	CHECK(modulators.at(0).at("trigger") == targetTriggerTrack);
	const ObjectId targetSlot =
		run(client, "plugin.list", {{"channel", targetChannel}}).at("slots").at(0).at("id").get<ObjectId>();
	REQUIRE(modulators.at(0).at("connections").size() == 2);
	CHECK(modulators.at(0).at("connections").at(0).at("target") ==
		Json{{"type", "plugin"}, {"slot", targetSlot}, {"parameter", 0}});
	CHECK(modulators.at(0).at("connections").at(1).at("target") == Json{{"type", "volume"}});
	CHECK(modulators.at(1).at("type") == "macro");
	CHECK(modulators.at(1).at("connections").at(0).at("target") ==
		Json{{"type", "modulator"}, {"modulator", modulators.at(0).at("id")}, {"parameter", "frequency"}});
	CHECK(modulators.at(2).at("type") == "envelopeFollower");
	REQUIRE(modulators.at(2).at("sideChain").size() == 1);
	CHECK(modulators.at(2).at("sideChain").at(0).at("channel") == targetSideChannel);
	CHECK(modulators.at(2).at("sideChain").at(0).at("level") == 3.0);
	CHECK(run(client, "modulator.list", {{"track", targetSideTrack}}).at("modulators").empty());

	// One undo step takes the preset's modulators back off and gives the track its own again.
	run(client, "history.undo");
	CHECK(run(client, "modulator.list", {{"track", targetTrack}}).at("modulators") == before);
}

TEST_CASE("track.loadPreset leaves out a side-chain source that would close a routing loop", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json first = run(client, "track.add", {{"type", "group"}, {"name", "First"}}).at("track");
	const ObjectId firstTrack = first.at("id").get<ObjectId>();
	const Json second = run(client, "track.add", {{"type", "group"}, {"name", "Second"}}).at("track");
	const ObjectId secondTrack = second.at("id").get<ObjectId>();
	const ObjectId secondChannel = second.at("channel").get<ObjectId>();
	const ObjectId follower = run(client, "modulator.add", {{"track", firstTrack}, {"type", "envelopeFollower"}})
								  .at("modulator")
								  .at("id")
								  .get<ObjectId>();
	run(client, "modulator.set",
		{{"modulator", follower}, {"sideChain", {{{"channel", secondChannel}, {"level", 0.0}}}}});
	run(client, "track.savePreset", {{"tracks", {firstTrack, secondTrack}}, {"name", "Groups"}});

	// The first group plays into the second: a side-chain from the second's channel would close a loop.
	const Json a = run(client, "track.add", {{"type", "group"}, {"name", "A"}}).at("track");
	const ObjectId aTrack = a.at("id").get<ObjectId>();
	const ObjectId aChannel = a.at("channel").get<ObjectId>();
	const Json b = run(client, "track.add", {{"type", "group"}, {"name", "B"}}).at("track");
	const ObjectId bTrack = b.at("id").get<ObjectId>();
	const ObjectId bChannel = b.at("channel").get<ObjectId>();
	run(client, "channel.set", {{"channel", aChannel}, {"output", bChannel}});
	run(client, "track.loadPreset", {{"tracks", {aTrack, bTrack}}, {"name", "Groups"}});
	Json modulators = run(client, "modulator.list", {{"track", aTrack}}).at("modulators");
	REQUIRE(modulators.size() == 1);
	CHECK(modulators.at(0).at("type") == "envelopeFollower");
	CHECK(modulators.at(0).at("sideChain").empty());

	// The other way around, the source comes along.
	const Json c = run(client, "track.add", {{"type", "group"}, {"name", "C"}}).at("track");
	const ObjectId cTrack = c.at("id").get<ObjectId>();
	const ObjectId cChannel = c.at("channel").get<ObjectId>();
	const Json d = run(client, "track.add", {{"type", "group"}, {"name", "D"}}).at("track");
	const ObjectId dTrack = d.at("id").get<ObjectId>();
	const ObjectId dChannel = d.at("channel").get<ObjectId>();
	run(client, "channel.set", {{"channel", dChannel}, {"output", cChannel}});
	run(client, "track.loadPreset", {{"tracks", {cTrack, dTrack}}, {"name", "Groups"}});
	modulators = run(client, "modulator.list", {{"track", cTrack}}).at("modulators");
	REQUIRE(modulators.size() == 1);
	REQUIRE(modulators.at(0).at("sideChain").size() == 1);
	CHECK(modulators.at(0).at("sideChain").at(0).at("channel") == dChannel);
}

TEST_CASE("track.loadPreset leaves out a side-chain source that loops together with another of the preset", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json first = run(client, "track.add", {{"type", "group"}, {"name", "First"}}).at("track");
	const ObjectId firstTrack = first.at("id").get<ObjectId>();
	const ObjectId firstChannel = first.at("channel").get<ObjectId>();
	const Json second = run(client, "track.add", {{"type", "group"}, {"name", "Second"}}).at("track");
	const ObjectId secondTrack = second.at("id").get<ObjectId>();
	const ObjectId secondChannel = second.at("channel").get<ObjectId>();
	const Json third = run(client, "track.add", {{"type", "group"}, {"name", "Third"}}).at("track");
	const ObjectId thirdTrack = third.at("id").get<ObjectId>();
	const ObjectId firstFollower = run(client, "modulator.add", {{"track", firstTrack}, {"type", "envelopeFollower"}})
									   .at("modulator")
									   .at("id")
									   .get<ObjectId>();
	run(client, "modulator.set",
		{{"modulator", firstFollower}, {"sideChain", {{{"channel", secondChannel}, {"level", 0.0}}}}});
	const ObjectId thirdFollower = run(client, "modulator.add", {{"track", thirdTrack}, {"type", "envelopeFollower"}})
									   .at("modulator")
									   .at("id")
									   .get<ObjectId>();
	run(client, "modulator.set",
		{{"modulator", thirdFollower}, {"sideChain", {{{"channel", firstChannel}, {"level", 0.0}}}}});
	run(client, "track.savePreset", {{"tracks", {firstTrack, secondTrack, thirdTrack}}, {"name", "Groups"}});

	// The third group plays into the second: the first group's side-chain from the second makes the second feed
	// the first, and then the third's side-chain from the first closes the loop through the third group.
	const Json a = run(client, "track.add", {{"type", "group"}, {"name", "A"}}).at("track");
	const ObjectId aTrack = a.at("id").get<ObjectId>();
	const Json b = run(client, "track.add", {{"type", "group"}, {"name", "B"}}).at("track");
	const ObjectId bTrack = b.at("id").get<ObjectId>();
	const ObjectId bChannel = b.at("channel").get<ObjectId>();
	const Json c = run(client, "track.add", {{"type", "group"}, {"name", "C"}}).at("track");
	const ObjectId cTrack = c.at("id").get<ObjectId>();
	const ObjectId cChannel = c.at("channel").get<ObjectId>();
	run(client, "channel.set", {{"channel", cChannel}, {"output", bChannel}});
	run(client, "track.loadPreset", {{"tracks", {aTrack, bTrack, cTrack}}, {"name", "Groups"}});
	Json modulators = run(client, "modulator.list", {{"track", aTrack}}).at("modulators");
	REQUIRE(modulators.size() == 1);
	REQUIRE(modulators.at(0).at("sideChain").size() == 1);
	CHECK(modulators.at(0).at("sideChain").at(0).at("channel") == bChannel);
	modulators = run(client, "modulator.list", {{"track", cTrack}}).at("modulators");
	REQUIRE(modulators.size() == 1);
	CHECK(modulators.at(0).at("sideChain").empty());
}

TEST_CASE("a folder's modulators go with its group channel", "[integration]")
{
	Modulated track("lfo");
	const Json folder =
		run(track.client, "track.add", {{"type", "folder"}, {"groupChannel", true}}).at("track").at("id");
	const Json macro =
		run(track.client, "modulator.add", {{"track", folder}, {"type", "macro"}}).at("modulator").at("id");
	run(track.client, "modulator.connect", {{"modulator", macro}, {"target", {{"type", "volume"}}}, {"depth", 0.5}});
	const Json before = track.list();
	REQUIRE(before.size() == 2);
	int announced = 0;
	const Listener listener(
		track.engine, [&announced](const Event& event) { announced += event.name == "modulators.changed" ? 1 : 0; });
	run(track.client, "track.set", {{"track", folder}, {"groupChannel", false}});
	CHECK(track.list().size() == 1);
	CHECK(announced == 1);
	run(track.client, "track.add", {{"type", "audio"}}); // the project still plays
	run(track.client, "history.undo");
	run(track.client, "history.undo");
	CHECK(track.list() == before);
	run(track.client, "history.redo");
	CHECK(track.list().size() == 1);
	CHECK(announced == 3);
}

TEST_CASE("a modulator opens a send that has no automation lane", "[integration]")
{
	Modulated track("lfo", {{"retriggerMode", 1}, {"waveform", 3}, {"shape", 0.5}});
	const ObjectId effect = run(track.client, "track.add", {{"type", "effect"}}).at("channel").at("id").get<ObjectId>();
	run(track.client, "channel.set",
		{{"channel", track.channel}, {"volume", -144.0},
			{"sends", {{{"send", 1}, {"destination", effect}, {"on", true}, {"level", -144.0}, {"preFader", true}}}}});
	const ObjectId connection = track.connect({{"type", "sendLevel"}, {"number", 1}}, 1.0 / std::pow(10.0, 6.0 / 20.0));
	run(track.client, "transport.play");
	const std::vector<float> samples = track.render(48000);
	CHECK(loudest(samples, 1000, 11000) == Approx(0.5F).margin(0.01));
	CHECK(loudest(samples, 12200, 23900) < 1e-4F);
	CHECK(loudest(samples, 25000, 35000) == Approx(0.5F).margin(0.01));
	run(track.client, "modulator.disconnect", {{"connection", connection}});
	run(track.client, "audio.render", {{"frames", 9600}});
	const std::vector<float> after =
		run(track.client, "audio.capture", {{"channel", 0}, {"start", 50000}, {"frames", 7000}})
			.at("samples")
			.get<std::vector<float>>();
	CHECK(loudest(after, 0, after.size()) < 1e-4F);
}

TEST_CASE("a modulator moves a drum machine pad's parameter", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json drums = run(client, "drum.create");
	const Json track = drums.at("track").at("id");
	constexpr int64_t beat = 1720320;
	const Json part =
		run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * beat}}).at("part").at("id");
	run(client, "note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", beat / 4}, {"pitch", 36}, {"velocity", 1.0}}}}});
	const auto render = [&client]
	{
		run(client, "transport.locate", {{"position", 0}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 9600}});
		run(client, "transport.stop");
		const int64_t end = run(client, "audio.get").at("capturedFrames").get<int64_t>();
		return run(client, "audio.capture", {{"channel", 0}, {"start", end - 9600}, {"frames", 9600}})
			.at("samples")
			.get<std::vector<float>>();
	};
	const std::vector<float> unmodulated = render();
	const float full = loudest(unmodulated, 0, unmodulated.size());
	REQUIRE(full > 0.05F);
	const Json macro =
		run(client, "modulator.add", {{"track", track}, {"type", "macro"}, {"parameters", {{"value", 1.0}}}})
			.at("modulator")
			.at("id");
	run(client, "modulator.connect",
		{{"modulator", macro}, {"depth", -1.0},
			{"target",
				{{"type", "instrument"},
					{"parameter", processors::DrumMachine::padParameter(36, processors::DrumMachine::Level)}}}});
	// The instrument's own parameters are needed before the source renders, and the modulators run before it, so
	// the automation and the modulation of them meet in the same block: the first block already plays moved.
	const std::vector<float> after = render();
	CHECK(loudest(after, 0, after.size()) < 0.1F * full);
}

TEST_CASE("an LFO on an instrument's parameter renders the same whatever the block size", "[integration]")
{
	// The modulators run before the source, so the moved values of the instrument's parameter go to it in the
	// same block and the samples don't depend on the device's block size.
	const auto render = [](uint32_t blockSize)
	{
		Engine engine;
		Client client{engine};
		run(client, "audio.setDevice", {{"blockSize", blockSize}, {"inputChannels", 0}, {"captureSeconds", 2}});
		const Json added = run(client, "track.add", {{"type", "instrument"}}).at("track");
		const ObjectId track = added.at("id").get<ObjectId>();
		const ObjectId channel = added.at("channel").get<ObjectId>();
		run(client, "channel.set", {{"channel", channel}, {"instrument", "testSynth"}});
		constexpr int64_t beat = 1720320;
		const Json part =
			run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * beat}}).at("part");
		run(client, "note.add",
			{{"part", part.at("id")},
				{"notes", {{{"position", 0}, {"length", 4 * beat}, {"pitch", 60}, {"velocity", 1.0}}}}});
		// A pulse of 1 Hz: high for the first 24000 frames, so the Level moves from 0.25 to 1 and back.
		const ObjectId lfo = run(client, "modulator.add",
			{{"track", track}, {"type", "lfo"},
				{"parameters", {{"waveform", 3}, {"shape", 0.5}, {"frequency", 1.0}, {"syncMode", 0}}}})
								 .at("modulator")
								 .at("id")
								 .get<ObjectId>();
		run(client, "modulator.connect",
			{{"modulator", lfo}, {"depth", 1.0},
				{"target", {{"type", "instrument"}, {"parameter", processors::TestSynth::Level}}}});
		run(client, "transport.locate", {{"position", 0}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 48000}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 48000}})
			.at("samples")
			.get<std::vector<float>>();
	};
	const std::vector<float> small = render(128);
	const std::vector<float> large = render(2048);
	REQUIRE(small.size() == large.size());
	REQUIRE(loudest(small, 0, small.size()) > 0.05F);
	CHECK(small == large);
}

TEST_CASE("an LFO on a follower's gain renders the same whatever the block size", "[integration]")
{
	// The follower hears its own track, so it runs after the source, over the block's steps that run made, and
	// takes the LFO's output from the step: the samples don't depend on the device's block size.
	const auto render = [](uint32_t blockSize)
	{
		Engine engine;
		Client client{engine};
		run(client, "audio.setDevice",
			{{"blockSize", blockSize}, {"captureSeconds", 2},
				{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
		const Json added = run(client, "track.add", {{"type", "audio"}}).at("track");
		const ObjectId track = added.at("id").get<ObjectId>();
		const ObjectId channel = added.at("channel").get<ObjectId>();
		// The track passes the device's sine on, which the follower hears and opens the fader by.
		run(client, "channel.set", {{"channel", channel}, {"monitor", true}, {"volume", -144.0}});
		// A pulse of 1 Hz: high for the first 24000 frames, so the follower's Gain moves from 1 to 2 and back.
		const ObjectId lfo = run(client, "modulator.add",
			{{"track", track}, {"type", "lfo"},
				{"parameters", {{"waveform", 3}, {"shape", 0.5}, {"frequency", 1.0}, {"syncMode", 0}}}})
								 .at("modulator")
								 .at("id")
								 .get<ObjectId>();
		const ObjectId follower = run(client, "modulator.add",
			{{"track", track}, {"type", "envelopeFollower"},
				{"parameters", {{"attack", 0.01}, {"release", 0.01}, {"gain", 1.0}}}})
									  .at("modulator")
									  .at("id")
									  .get<ObjectId>();
		run(client, "modulator.connect",
			{{"modulator", lfo}, {"depth", 1.0},
				{"target", {{"type", "modulator"}, {"modulator", follower}, {"parameter", "gain"}}}});
		const double top = std::pow(10.0, 6.0 / 20.0); // the fader's, whose range the depth is a part of
		run(client, "modulator.connect",
			{{"modulator", follower}, {"depth", 1.0 / top}, {"target", {{"type", "volume"}}}});
		run(client, "transport.locate", {{"position", 0}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 48000}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 48000}})
			.at("samples")
			.get<std::vector<float>>();
	};
	const std::vector<float> small = render(128);
	const std::vector<float> large = render(2048);
	REQUIRE(small.size() == large.size());
	REQUIRE(loudest(small, 0, small.size()) > 0.05F);
	CHECK(small == large);
}

namespace
{
	constexpr int64_t g_beatTicks = 1720320; // a quarter note, 24000 samples at 120 BPM

	void addNote(Client& client, const Json& track, int64_t position, int64_t length)
	{
		const Json part =
			run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * g_beatTicks}}).at("part");
		run(client, "note.add",
			{{"part", part.at("id")},
				{"notes", {{{"position", position}, {"length", length}, {"pitch", 60}, {"velocity", 0.8}}}}});
	}

	Json finished(Client& client, const Json& started)
	{
		const Json job = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		return job.at("result");
	}
}

TEST_CASE("a trigger track's notes restart a modulator while solo silences or a freeze replaces them", "[integration]")
{
	Modulated track("lfo", {{"retriggerMode", 2}});
	const Json added = run(track.client, "track.add", {{"type", "midi"}});
	const Json notes = added.at("track").at("id");
	addNote(track.client, notes, g_beatTicks, g_beatTicks / 4);
	const std::vector<int64_t> expected = {24000};
	run(track.client, "modulator.set", {{"modulator", track.modulator}, {"trigger", notes}});
	CHECK(track.rendered().triggers == expected);
	run(track.client, "channel.set", {{"channel", track.channel}, {"solo", true}});
	CHECK(track.rendered().triggers == expected);
	run(track.client, "channel.set", {{"channel", track.channel}, {"solo", false}});
	// Its mute button or its disabled track silences the notes themselves.
	run(track.client, "channel.set", {{"channel", added.at("channel").at("id")}, {"mute", true}});
	CHECK(track.rendered().triggers.empty());
	run(track.client, "channel.set", {{"channel", added.at("channel").at("id")}, {"mute", false}});
	run(track.client, "track.set", {{"track", notes}, {"enabled", false}});
	CHECK(track.rendered().triggers.empty());
	run(track.client, "track.set", {{"track", notes}, {"enabled", true}});
	CHECK(track.rendered().triggers == expected);
}

TEST_CASE(
	"freezing an instrument track keeps what restarts its modulators and leaves out what its file has", "[integration]")
{
	const gnubase::test::TempDir dir;
	Modulated track("lfo", {{"retriggerMode", 2}});
	run(track.client, "project.save", {{"path", (dir.path() / "freeze.dawproject").u8string()}});
	const Json synth = run(track.client, "track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json id = synth.at("track").at("id");
	addNote(track.client, id, g_beatTicks, g_beatTicks / 4);
	track.track = id.get<ObjectId>();
	track.modulator = track.add("lfo", {{"retriggerMode", 2}});
	const Json fader = {{"type", "volume"}};
	track.connect(fader, -0.5);
	track.connect({{"type", "strip"}, {"parameter", uint32_t{StripParameter::PreGain}}}, -0.5);
	track.connect({{"type", "strip"}, {"parameter", uint32_t{StripParameter::GateThreshold}}}, -0.5);
	const RenderModulator before = track.rendered();
	REQUIRE(before.triggers == std::vector<int64_t>{24000});
	REQUIRE(before.modulator.connections.size() == 3);
	finished(track.client, run(track.client, "track.freeze", {{"tracks", {id}}}));
	const RenderModulator frozen = track.rendered();
	CHECK(frozen.triggers == before.triggers);
	REQUIRE(frozen.modulator.connections.size() == 2); // the pre gain is in the file
	CHECK(frozen.modulator.connections[0].target == before.modulator.connections[0].target);
	CHECK(frozen.modulator.connections[1].target == before.modulator.connections[2].target);
	run(track.client, "track.unfreeze", {{"tracks", {id}}});
	CHECK(track.rendered().modulator.connections.size() == 3);
}

TEST_CASE("renders in place of a modulated track have the notes that restart its modulators", "[integration]")
{
	const gnubase::test::TempDir dir;
	// A shaper that opens the track for 0.1 s from each note of another track.
	Modulated track("lfo");
	run(track.client, "project.save", {{"path", (dir.path() / "render.dawproject").u8string()}});
	const Json synth = run(track.client, "track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json id = synth.at("track").at("id");
	addNote(track.client, id, 0, 2 * g_beatTicks);
	track.track = id.get<ObjectId>();
	track.modulator = track.add("shaper", {{"loop", 0}, {"retriggerMode", 2}, {"frequency", 10.0}});
	const Json notes = run(track.client, "track.add", {{"type", "midi"}}).at("track").at("id");
	addNote(track.client, notes, g_beatTicks, g_beatTicks / 4);
	run(track.client, "modulator.set",
		{{"modulator", track.modulator}, {"trigger", notes},
			{"nodes",
				{{{"position", 0.0}, {"value", 0.0}}, {{"position", 0.01}, {"value", 1.0}},
					{{"position", 0.99}, {"value", 1.0}}, {{"position", 1.0}, {"value", 0.0}}}}});
	Json request = {{"tracks", {id}}, {"folder", dir.path().u8string()}, {"sampleFormat", "float32"}};
	SECTION("the complete signal path")
	{
		run(track.client, "channel.set", {{"channel", synth.at("channel").at("id")}, {"volume", -144.0}});
		track.connect({{"type", "volume"}}, 0.5);
		request["processing"] = "completeSignalPath";
	}
	SECTION("the track's own part alone")
	{
		run(track.client, "channel.set", {{"channel", synth.at("channel").at("id")}, {"pre", {{"gain", -24.0}}}});
		track.connect({{"type", "strip"}, {"parameter", uint32_t{StripParameter::PreGain}}}, 0.5);
		request["mode"] = "separateEvents";
	}
	const Json result = finished(track.client, run(track.client, "track.renderInPlace", request));
	std::vector<float> samples;
	const Json project = run(track.client, "project.get");
	for (const Json& media : project.at("media"))
		if (media.at("id") == result.at("media").at(0))
		{
			const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(media.at("path").get<std::string>());
			std::vector<float> read(static_cast<size_t>(reader->info().frames * reader->info().channels));
			reader->read(read.data(), static_cast<size_t>(reader->info().frames));
			for (size_t i = 0; i < read.size(); i += static_cast<size_t>(reader->info().channels))
				samples.push_back(read[i]);
		}
	REQUIRE(samples.size() >= 47000);
	const float open = loudest(samples, 24300, 28500);
	CHECK(open > 0.05F);
	CHECK(loudest(samples, 1000, 23900) < 0.1F * open);
	CHECK(loudest(samples, 29000, 47000) < 0.1F * open);
}
