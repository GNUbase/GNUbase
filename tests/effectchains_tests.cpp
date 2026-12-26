// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/dsp/chains.h"
#include "engine/dsp/dsp.h"
#include "engine/engine.h"
#include "engine/processors/builtin.h"
#include "engine/processors/builtinplugin.h"
#include "platform/audio/device.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The drum and the voice chain (#1873). effects_tests.cpp has them in its checks of every mixing effect: the reset, the
// same output at every block size and the decay to silence; rtcheck_tests.cpp runs every built-in processor over its
// parameters' whole range.
using namespace gnubase::engine;
using Catch::Matchers::WithinAbs;
using dsp::DrumChain;
using dsp::VoiceChain;

namespace
{
	constexpr double g_rate = 48000.0;
	constexpr uint32_t g_block = 256;

	using Values = std::vector<std::pair<uint32_t, double>>;
	using Samples = std::vector<float>;

	struct Change
	{
		size_t frame = 0; // the start of a block
		uint32_t id = 0;
		double value = 0.0;
	};

	// Processes a mono signal in blocks, with values set first and changes at their frames.
	template <typename Chain>
	Samples play(Chain& chain, Samples signal, const Values& values, const std::vector<Change>& changes = {})
	{
		chain.prepare(g_rate, g_block);
		for (const auto& [id, value] : values)
			chain.setParameter(id, value);
		for (size_t start = 0; start < signal.size(); start += g_block)
		{
			for (const Change& change : changes)
				if (change.frame == start)
					chain.setParameter(change.id, change.value);
			const std::array<float*, 1> audio{signal.data() + start};
			chain.process(audio.data(), 1, 0, static_cast<uint32_t>(std::min<size_t>(g_block, signal.size() - start)));
		}
		return signal;
	}

	// All of a chain's sections off, then the values.
	Values onlyWith(const std::vector<uint32_t>& sections, const Values& values)
	{
		Values result;
		for (const uint32_t section : sections)
			result.emplace_back(section, 0.0);
		result.insert(result.end(), values.begin(), values.end());
		return result;
	}

	const std::vector<uint32_t>& drumSections()
	{
		static const std::vector<uint32_t> sections = {DrumChain::TransientOn, DrumChain::CompressorOn,
			DrumChain::SaturationOn, DrumChain::EqOn, DrumChain::ParallelOn};
		return sections;
	}

	const std::vector<uint32_t>& vocalSections()
	{
		static const std::vector<uint32_t> sections = {VoiceChain::LowCutOn, VoiceChain::DeEsserOn,
			VoiceChain::CompressorOn, VoiceChain::EqOn, VoiceChain::SaturationOn, VoiceChain::DelayOn,
			VoiceChain::ReverbOn};
		return sections;
	}

	Samples sine(size_t frames, double frequency, double amplitude)
	{
		Samples samples(frames);
		for (size_t i = 0; i < frames; ++i)
			samples[i] =
				static_cast<float>(amplitude * std::sin(2.0 * dsp::g_pi * frequency * static_cast<double>(i) / g_rate));
		return samples;
	}

	double peakDb(const Samples& samples, size_t begin, size_t end)
	{
		double peak = 0.0;
		for (size_t i = begin; i < end; ++i)
			peak = std::max(peak, static_cast<double>(std::abs(samples[i])));
		return dsp::gainToDb(peak);
	}

	// How much a chain with these values changes a tone's level once it has settled, in dB.
	template <typename Chain> double toneGain(double frequency, double level, const Values& values)
	{
		const Samples input = sine(24000, frequency, level);
		Chain chain;
		return peakDb(play(chain, input, values), 19200, 24000) - peakDb(input, 19200, 24000);
	}

	// Checks the compressor whose threshold has this id, followed by its ratio, attack, release and makeup, in a chain
	// with nothing else on: constant levels below, above and below the threshold again show the gain without ripple.
	template <typename Chain> void checkCompressor(uint32_t threshold, Values values)
	{
		values.insert(values.end(),
			{{threshold, -20.0}, {threshold + 1, 4.0}, {threshold + 2, 50.0}, {threshold + 3, 500.0},
				{threshold + 4, 6.0}});
		Samples input(96000, 0.01f);
		std::fill(input.begin() + 24000, input.begin() + 72000, 1.0f);
		Chain chain;
		const Samples output = play(chain, input, values);
		const auto gainAt = [&](size_t frame)
		{ return peakDb(output, frame, frame + 1) - peakDb(input, frame, frame + 1); };
		const double left = std::exp(-1.0); // of a change after its attack or release time
		CHECK_THAT(gainAt(23999), WithinAbs(6.0, 0.05));
		CHECK_THAT(gainAt(24000 + 2400), WithinAbs(6.0 - (15.0 * (1.0 - left)), 0.05));
		CHECK_THAT(gainAt(71999), WithinAbs(6.0 - 15.0, 0.05));
		CHECK_THAT(gainAt(72000 + 23999), WithinAbs(6.0 - (15.0 * left), 0.05));
	}

	// Checks the equalizer in a chain with these sections.
	template <typename Chain> void checkEqualizer(const std::vector<uint32_t>& sections)
	{
		// The tones lie where the bands at their default frequencies would raise them by half as much, or not at all.
		constexpr std::array<double, 3> tones = {100.0, 1000.0, 8000.0};
		constexpr std::array<uint32_t, 3> gains = {Chain::LowGain, Chain::MidGain, Chain::HighGain};
		const Values frequencies = {{Chain::EqOn, 1.0}, {Chain::LowFrequency, 200.0}, {Chain::MidFrequency, 1000.0},
			{Chain::MidQ, 4.0}, {Chain::HighFrequency, 4000.0}};
		for (size_t band = 0; band < gains.size(); ++band)
		{
			Values values = onlyWith(sections, frequencies);
			values.emplace_back(gains.at(band), 12.0);
			for (size_t tone = 0; tone < tones.size(); ++tone)
			{
				INFO("band " << band << ", tone " << tone);
				const double gain = toneGain<Chain>(tones.at(tone), 0.1, values);
				if (tone == band)
					CHECK_THAT(gain, WithinAbs(12.0, 1.5));
				else
					CHECK_THAT(gain, WithinAbs(0.0, 0.5));
			}
		}
		const auto besideMid = [&](double q)
		{
			return toneGain<Chain>(1500.0, 0.1,
				onlyWith(sections,
					{{Chain::EqOn, 1.0}, {Chain::MidFrequency, 1000.0}, {Chain::MidGain, 12.0}, {Chain::MidQ, q}}));
		};
		CHECK(besideMid(0.5) > 9.0);
		CHECK(besideMid(8.0) < 2.0);
	}

	// Adds a sound of a tone that falls in pitch and level, and noise that falls in level, from a frame on.
	void hit(Samples& samples, size_t at, double frequency, double tone, double noise, double seconds)
	{
		dsp::Random random(static_cast<uint32_t>(at) + 1);
		double phase = 0.0;
		for (size_t i = at; i < samples.size(); ++i)
		{
			const double time = static_cast<double>(i - at) / g_rate;
			phase += 2.0 * dsp::g_pi * frequency * (1.0 + (2.0 * std::exp(-time / 0.01))) / g_rate;
			samples[i] += static_cast<float>(
				std::exp(-time / seconds) * ((tone * std::sin(phase)) + (noise * ((2.0 * random.uniform()) - 1.0))));
		}
	}

	// A bar of kick, snare and hi-hats, 0.8 s long.
	Samples drumLoop()
	{
		Samples samples(38400);
		for (size_t eighth = 0; eighth < 8; ++eighth)
		{
			hit(samples, eighth * 4800, 6000.0, 0.0, 0.1, 0.015);
			if (eighth % 4 == 0)
				hit(samples, eighth * 4800, 55.0, 0.6, 0.02, 0.09);
			if (eighth % 4 == 2)
				hit(samples, eighth * 4800, 190.0, 0.3, 0.25, 0.05);
		}
		return samples;
	}

	// Three sung notes with vibrato, each after a sibilant, and a pause for the delay and the reverb, 0.9 s long.
	Samples vocalPhrase()
	{
		Samples samples(43200);
		dsp::Random random(7);
		double phase = 0.0;
		double last = 0.0;
		for (size_t i = 0; i < 28800; ++i)
		{
			const size_t note = i / 9600;
			const double time = static_cast<double>(i % 9600) / g_rate;
			const double pitch = 220.0 * std::pow(2.0, static_cast<double>(note * 2) / 12.0) *
				(1.0 + (0.01 * std::sin(2.0 * dsp::g_pi * 5.5 * time)));
			phase += 2.0 * dsp::g_pi * pitch / g_rate;
			double voice = 0.0;
			for (int harmonic = 1; harmonic <= 12; ++harmonic)
				voice += std::sin(phase * harmonic) / harmonic;
			const double noise = (2.0 * random.uniform()) - 1.0;
			const double sibilant = time < 0.05 ? 0.25 * std::sin(dsp::g_pi * time / 0.05) * (noise - last) : 0.0;
			last = noise;
			const double sung = time < 0.05 ? 0.0 : std::sin(dsp::g_pi * (time - 0.05) / 0.15);
			samples[i] = static_cast<float>(sibilant + (0.2 * sung * voice));
		}
		return samples;
	}

	class NullHost final : public gnubase::plugin::Host
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view /*id*/) override { return nullptr; }
	};

	// The values of the chain's preset with this name, loaded through the plugin wrapper; the names must have it.
	Values presetValues(const std::string& chain, const std::string& name)
	{
		NullHost host;
		const std::unique_ptr<gnubase::plugin::Plugin> plugin =
			processors::BuiltinFactory(1).create("builtin:" + chain, host);
		REQUIRE(plugin);
		REQUIRE(plugin->init());
		auto* presets = gnubase::plugin::extension<gnubase::plugin::Presets>(*plugin);
		REQUIRE(presets != nullptr);
		const std::vector<gnubase::plugin::PresetInfo> list = presets->presets();
		const auto preset =
			std::find_if(list.begin(), list.end(), [&name](const auto& each) { return each.name == name; });
		REQUIRE(preset != list.end());
		REQUIRE(presets->loadPreset(*preset));
		Values values;
		const auto* parameters = gnubase::plugin::extension<gnubase::plugin::Params>(*plugin);
		for (const processors::ParameterInfo& parameter : processors::findBuiltin(chain)->parameters)
		{
			double value = 0.0;
			REQUIRE(parameters->paramValue(parameter.id, value));
			values.emplace_back(parameter.id, value);
		}
		return values;
	}

	void checkGolden(const std::string& name, const Samples& samples)
	{
		const gnubase::test::AudioDiff diff = gnubase::test::compareWithGolden(name, {samples, 1, 48000}, 1e-5f);
		INFO(name << ": " << diff.report);
		CHECK(diff.equal);
	}

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	// The presets' names as plugin.presets lists them, once they are discovered.
	Json factoryPresets(Client& client, const Json& slot)
	{
		Json listed = run(client, "plugin.presets", {{"slot", slot}});
		while (listed.at("pending").get<bool>())
		{
			REQUIRE(gnubase::test::waitForEvent(client, "plugin.presetsChanged").has_value());
			listed = run(client, "plugin.presets", {{"slot", slot}});
		}
		return listed.at("presets");
	}

	void loadPreset(Client& client, const Json& slot, const Json& preset)
	{
		const Json loading = run(client, "plugin.loadPreset",
			{{"slot", slot}, {"name", preset.at("name")}, {"source", preset.at("source")},
				{"location", preset.at("location")}, {"key", preset.at("key")}});
		REQUIRE(gnubase::test::waitForJob(client, loading.at("job").at("id").get<uint64_t>()).at("state") == "done");
	}
}

TEST_CASE("a chain with all of its sections off, or a drum chain without mix, passes the audio unchanged", "[unit]")
{
	const Samples loop = drumLoop();
	DrumChain drums;
	CHECK(play(drums, loop, onlyWith(drumSections(), {})) == loop);
	DrumChain dry;
	CHECK(play(dry, loop, {{DrumChain::Mix, 0.0}, {DrumChain::SaturationDrive, 24.0}}) == loop);
	VoiceChain vocals;
	CHECK(play(vocals, loop, onlyWith(vocalSections(), {})) == loop);
}

TEST_CASE("the chains' compressors follow their threshold, ratio, attack, release and makeup", "[unit]")
{
	checkCompressor<DrumChain>(
		DrumChain::CompressorThreshold, onlyWith(drumSections(), {{DrumChain::CompressorOn, 1.0}}));
	checkCompressor<DrumChain>(DrumChain::ParallelThreshold,
		onlyWith(drumSections(), {{DrumChain::ParallelOn, 1.0}, {DrumChain::ParallelMix, 100.0}}));
	checkCompressor<VoiceChain>(
		VoiceChain::CompressorThreshold, onlyWith(vocalSections(), {{VoiceChain::CompressorOn, 1.0}}));
}

TEST_CASE("the chains' equalizers raise the tones at their bands", "[unit]")
{
	checkEqualizer<DrumChain>(drumSections());
	checkEqualizer<VoiceChain>(vocalSections());
}

TEST_CASE("the voice chain's low cut lowers tones below its frequency", "[unit]")
{
	const Values values =
		onlyWith(vocalSections(), {{VoiceChain::LowCutOn, 1.0}, {VoiceChain::LowCutFrequency, 400.0}});
	CHECK_THAT(toneGain<VoiceChain>(100.0, 0.5, values), WithinAbs(-24.0, 0.5)); // two octaves of 12 dB
	CHECK_THAT(toneGain<VoiceChain>(4000.0, 0.5, values), WithinAbs(0.0, 0.2));
}

TEST_CASE("the drum chain's mix blends the input with its sections, and both chains have an output gain", "[unit]")
{
	// The compressor's makeup alone, on a tone far below its threshold.
	const auto mixed = [](double mix, double output)
	{
		return toneGain<DrumChain>(1000.0, 0.01,
			onlyWith(drumSections(),
				{{DrumChain::CompressorOn, 1.0}, {DrumChain::CompressorThreshold, 0.0},
					{DrumChain::CompressorMakeup, 12.0}, {DrumChain::Mix, mix}, {DrumChain::Output, output}}));
	};
	const double half = dsp::gainToDb((1.0 + dsp::dbToGain(12.0)) / 2.0);
	CHECK_THAT(mixed(100.0, 0.0), WithinAbs(12.0, 0.01));
	CHECK_THAT(mixed(50.0, 0.0), WithinAbs(half, 0.01));
	CHECK_THAT(mixed(50.0, -9.0), WithinAbs(half - 9.0, 0.01));
	CHECK_THAT(toneGain<VoiceChain>(1000.0, 0.01, onlyWith(vocalSections(), {{VoiceChain::Output, -9.0}})),
		WithinAbs(-9.0, 0.01));
}

TEST_CASE("the drum chain's transient shaper changes attacks and sustain, whatever the level", "[unit]")
{
	// A tone that starts at once and rings out.
	const auto shaped = [](double level, double attack, double sustain)
	{
		Samples samples(24000);
		hit(samples, 4800, 1000.0, level, 0.0, 0.1);
		DrumChain chain;
		return play(chain, std::move(samples),
			onlyWith(drumSections(),
				{{DrumChain::TransientOn, 1.0}, {DrumChain::TransientAttack, attack},
					{DrumChain::TransientSustain, sustain}}));
	};
	for (const double level : {0.5, 0.05})
	{
		INFO("level " << level);
		const Samples plain = shaped(level, 0.0, 0.0);
		const auto change = [&plain](const Samples& samples, size_t begin, size_t end)
		{ return peakDb(samples, begin, end) - peakDb(plain, begin, end); };
		CHECK(change(shaped(level, 100.0, 0.0), 4800, 5040) > 6.0); // the first 5 ms
		CHECK(change(shaped(level, -100.0, 0.0), 4800, 5040) < -3.0);
		CHECK_THAT(change(shaped(level, 100.0, 0.0), 14400, 19200), WithinAbs(0.0, 1.0));
		CHECK(change(shaped(level, 0.0, 100.0), 14400, 19200) > 4.0);
		CHECK(change(shaped(level, 0.0, -100.0), 14400, 19200) < -4.0);
		CHECK_THAT(change(shaped(level, 0.0, 100.0), 4800, 5040), WithinAbs(0.0, 1.0));
	}
}

TEST_CASE("the drum chain's parallel compressor brings up quiet parts more than loud ones", "[unit]")
{
	const auto gainAt = [](double level)
	{
		const Samples input = sine(24000, 1000.0, level);
		DrumChain chain;
		const Samples output = play(chain, input,
			onlyWith(drumSections(),
				{{DrumChain::ParallelOn, 1.0}, {DrumChain::ParallelMix, 50.0}, {DrumChain::ParallelThreshold, -40.0},
					{DrumChain::ParallelMakeup, 12.0}}));
		return peakDb(output, 19200, 24000) - peakDb(input, 19200, 24000);
	};
	CHECK(gainAt(0.005) > 6.0);
	CHECK(gainAt(0.9) < -3.0);
}

TEST_CASE("the chains' saturation limits loud signals softly and lifts quiet ones by half of its drive", "[unit]")
{
	const auto output = [](double level)
	{
		DrumChain chain;
		return peakDb(
			play(chain, sine(4800, 1000.0, level),
				onlyWith(drumSections(), {{DrumChain::SaturationOn, 1.0}, {DrumChain::SaturationDrive, 12.0}})),
			2400, 4800);
	};
	CHECK_THAT(output(0.001) - dsp::gainToDb(0.001), WithinAbs(6.0, 0.05));
	CHECK(output(1.0) < -5.9);
	CHECK(output(1.0) > output(0.5));
}

TEST_CASE("the voice chain's de-esser lowers loud high tones only", "[unit]")
{
	const auto gainAt = [](double frequency, double level)
	{
		const Samples input = sine(24000, frequency, level);
		VoiceChain chain;
		const Samples output = play(chain, input,
			onlyWith(vocalSections(),
				{{VoiceChain::DeEsserOn, 1.0}, {VoiceChain::DeEsserFrequency, 5000.0},
					{VoiceChain::DeEsserThreshold, -30.0}, {VoiceChain::DeEsserRatio, 8.0}}));
		return peakDb(output, 19200, 24000) - peakDb(input, 19200, 24000);
	};
	CHECK(gainAt(10000.0, 0.5) < -8.0);
	CHECK_THAT(gainAt(10000.0, 0.01), WithinAbs(0.0, 0.05)); // below the threshold
	CHECK_THAT(gainAt(300.0, 0.5), WithinAbs(0.0, 0.05));
}

TEST_CASE("the voice chain's sends add echoes and reverb to the voice for as long as its tail says", "[unit]")
{
	Samples input = sine(144000, 500.0, 0.5);
	std::fill(input.begin() + 4800, input.end(), 0.0f);
	const Values sends = {{VoiceChain::DelayTime, 200.0}, {VoiceChain::DelayFeedback, 0.0},
		{VoiceChain::DelayLevel, -6.0}, {VoiceChain::ReverbDecay, 0.5}, {VoiceChain::ReverbPredelay, 50.0},
		{VoiceChain::ReverbLevel, 0.0}};

	VoiceChain delay;
	Values values = onlyWith(vocalSections(), {{VoiceChain::DelayOn, 1.0}});
	values.insert(values.end(), sends.begin(), sends.end());
	const Samples echoed = play(delay, input, values);
	CHECK(delay.tail() == 9600);
	CHECK(std::equal(echoed.begin(), echoed.begin() + 4800, input.begin())); // the voice itself stays as it is
	CHECK_THAT(peakDb(echoed, 9600, 14400), WithinAbs(-12.0, 0.1));
	CHECK(peakDb(echoed, 14400, 144000) < -200.0);

	VoiceChain reverb;
	values.at(vocalSections().size()) = {VoiceChain::ReverbOn, 1.0};
	const Samples reverberated = play(reverb, input, values);
	const size_t end = 4800 + static_cast<size_t>(reverb.tail());
	REQUIRE(end < reverberated.size());
	CHECK(peakDb(reverberated, 7200, 9600) > -40.0);
	CHECK(peakDb(reverberated, end, reverberated.size()) < peakDb(reverberated, 7200, 9600) - 60.0);

	VoiceChain off;
	play(off, input, onlyWith(vocalSections(), {}));
	CHECK(off.tail() == 0);
}

TEST_CASE("a chain's section fades when it is switched, and starts anew when it comes back", "[unit]")
{
	const Samples input = sine(96000, 100.0, 0.25);
	const auto step = [](const Samples& samples, size_t begin, size_t end)
	{
		double largest = 0.0;
		for (size_t i = begin; i < end; ++i)
			largest = std::max(largest, std::abs(static_cast<double>(samples[i]) - samples[i - 1]));
		return largest;
	};
	constexpr size_t at = 188 * size_t{g_block}; // near a peak of the sine, where a jump in level shows most
	const Values loud = {{DrumChain::SaturationDrive, 24.0}};
	for (const double on : {0.0, 1.0})
	{
		INFO("switched to " << on);
		Values before = onlyWith(drumSections(), loud);
		before.emplace_back(DrumChain::SaturationOn, 1.0 - on);
		DrumChain chain;
		const Samples output = play(chain, input, before, {{at, DrumChain::SaturationOn, on}});
		const double settled = std::max(step(output, at - 4800, at), step(output, 91200, 96000));
		CHECK(step(output, at - 10, at + 9600) <= 1.5 * settled);
	}

	// What the delay held when its send went off isn't heard once it is back on.
	Samples burst = sine(96000, 500.0, 0.5);
	std::fill(burst.begin() + 9600, burst.end(), 0.0f);
	const Values send = onlyWith(
		vocalSections(), {{VoiceChain::DelayOn, 1.0}, {VoiceChain::DelayTime, 1000.0}, {VoiceChain::DelayLevel, 0.0}});
	VoiceChain kept;
	CHECK(peakDb(play(kept, burst, send), 48000, 57600) > -10.0);
	VoiceChain chain;
	const Samples output = play(chain, burst, send,
		{{size_t{40} * g_block, VoiceChain::DelayOn, 0.0}, {size_t{160} * g_block, VoiceChain::DelayOn, 1.0}});
	CHECK(peakDb(output, 40960, 96000) < -200.0);
}

TEST_CASE("the drum chain's presets play a drum loop as their golden files", "[unit]")
{
	const Samples loop = drumLoop();
	const std::vector<std::pair<std::string, std::string>> presets = {{"Punchy Kit", "drum-chain-punchy-kit"},
		{"Crushed Room", "drum-chain-crushed-room"}, {"Warm Vintage", "drum-chain-warm-vintage"}};
	for (const auto& [name, golden] : presets)
	{
		DrumChain chain;
		checkGolden(golden, play(chain, loop, presetValues("drumChain", name)));
	}
}

TEST_CASE("the voice chain's presets play a vocal phrase as their golden files", "[unit]")
{
	const Samples phrase = vocalPhrase();
	const std::vector<std::pair<std::string, std::string>> presets = {{"Clear Lead", "voice-chain-clear-lead"},
		{"Warm Ballad", "voice-chain-warm-ballad"}, {"Voice-over", "voice-chain-voice-over"}};
	for (const auto& [name, golden] : presets)
	{
		VoiceChain chain;
		checkGolden(golden, play(chain, phrase, presetValues("voiceChain", name)));
	}
}

TEST_CASE("every preset of the chains sets parameters in their ranges and to a step", "[unit]")
{
	for (const std::string& id : {std::string("drumChain"), std::string("voiceChain")})
	{
		const processors::BuiltinInfo* info = processors::findBuiltin(id);
		REQUIRE(info != nullptr);
		CHECK(processors::builtinPrograms(id).size() == 4);
		for (const processors::ProgramInfo& program : processors::builtinPrograms(id))
			for (const auto& [parameter, value] : program.values)
			{
				INFO(id << ", " << program.name << ", parameter " << parameter);
				const processors::ParameterInfo* found = processors::findParameter(*info, parameter);
				REQUIRE(found != nullptr);
				CHECK(dsp::clampParameter(value, found->minimum, found->maximum, found->stepped) == value);
			}
	}
}

TEST_CASE("the chains render the same with any number of processing threads", "[integration]")
{
	const auto render = [](int threads)
	{
		Engine engine;
		Client client(engine);
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"captureSeconds", 5},
				{"input", {{"processor", "noise"}, {"parameters", {{"Level", 0.3}}}}}});
		run(client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
		std::vector<Json> slots;
		for (const char* plugin :
			{"builtin:drumChain", "builtin:voiceChain", "builtin:drumChain", "builtin:voiceChain"})
		{
			const Json channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id");
			run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
			slots.push_back(
				run(client, "plugin.insert", {{"channel", channel}, {"plugin", plugin}}).at("slot").at("id"));
			gnubase::test::waitForPlugin(client, slots.back());
		}
		for (size_t i = 0; i < slots.size(); ++i)
			loadPreset(client, slots[i], factoryPresets(client, slots[i]).at(i));
		run(client, "audio.render", {{"frames", 48000}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 48000}}).at("samples");
	};
	const Json single = render(1);
	CHECK(single == render(4));
	CHECK(single.back().get<double>() != 0.0);
}

TEST_CASE(
	"the chains' factory presets are listed and load, and settings are saved and loaded as presets", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const Json channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id");
	const Json slot =
		run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:voiceChain"}}).at("slot").at("id");
	gnubase::test::waitForPlugin(client, slot);
	const auto target = [&slot](uint32_t parameter)
	{ return Json{{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}}; };
	const auto value = [&](uint32_t parameter)
	{
		return run(client, "parameter.get", {{"channel", channel}, {"target", target(parameter)}})
			.at("parameter")
			.at("value")
			.get<double>();
	};

	const Json factory = factoryPresets(client, slot);
	REQUIRE(factory.size() == 4);
	CHECK(factory.at(2).at("name") == "Voice-over");
	CHECK(factory.at(2).at("factory") == true);
	CHECK(value(VoiceChain::ReverbOn) == 1.0);
	loadPreset(client, slot, factory.at(2));
	CHECK(value(VoiceChain::ReverbOn) == 0.0);
	CHECK(value(VoiceChain::CompressorMakeup) == 8.0);

	run(client, "parameter.set",
		{{"channel", channel}, {"target", target(VoiceChain::DeEsserFrequency)}, {"value", 7000.0}});
	run(client, "audio.render", {{"frames", 64}});
	const Json saving = run(client, "plugin.savePreset", {{"slot", slot}, {"name", "Mine"}});
	REQUIRE(gnubase::test::waitForJob(client, saving.at("job").at("id").get<uint64_t>()).at("state") == "done");
	loadPreset(client, slot, factory.at(0));
	CHECK(value(VoiceChain::DeEsserFrequency) == 6000.0);
	const Json loading = run(client, "plugin.loadPreset", {{"slot", slot}, {"name", "Mine"}, {"source", "user"}});
	REQUIRE(gnubase::test::waitForJob(client, loading.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(value(VoiceChain::DeEsserFrequency) == 7000.0);
	CHECK(value(VoiceChain::ReverbOn) == 0.0);
	CHECK(value(VoiceChain::CompressorMakeup) == 8.0);
}
