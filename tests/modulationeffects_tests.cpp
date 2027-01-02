// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/dsp/dsp.h"
#include "engine/engine.h"
#include "engine/graph/events.h"
#include "engine/graph/processor.h"
#include "engine/processors/builtin.h"
#include "engine/processors/builtinplugin.h"
#include "engine/processors/modulation.h"
#include "engine/processors/multieffect.h"
#include "engine/time/tempomap.h"
#include "platform/audio/device.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The modulation effects (#3361): chorus, two-stage chorus, flanger, phaser, tremolo, chopper, vibrato, auto pan,
// rotary speaker, ring modulator, detuned voices, frequency shifter and metallic comb.
using namespace gnubase::engine;
using namespace gnubase::engine::graph;
using namespace gnubase::engine::processors;
using namespace gnubase::engine::processors::modulation;

namespace
{
	constexpr double g_rate = 48000.0;
	constexpr uint32_t g_block = 256;

	using Signal = std::vector<std::vector<float>>;
	using Values = std::vector<std::pair<uint32_t, double>>;

	struct Change
	{
		uint64_t frame = 0;
		uint32_t parameter = 0;
		double value = 0.0;
	};

	ProcessEvent parameter(uint32_t offset, uint32_t id, double value)
	{
		ProcessEvent event;
		event.offset = offset;
		event.type = ProcessEvent::Type::Parameter;
		event.parameter = id;
		event.parameterValue = value;
		return event;
	}

	using SegmentSource = std::function<std::vector<TransportSegment>(int64_t, uint32_t, int64_t)>;

	class Runner
	{
	public:
		explicit Runner(
			Processor& processor, double tempo = 120.0, uint32_t block = g_block, double sampleRate = g_rate)
			: m_processor(processor), m_block(block), m_sampleRate(sampleRate)
		{
			m_transport.tempo = tempo;
			processor.prepareFor(sampleRate, block);
		}

		void set(const Values& values)
		{
			m_events.clear();
			for (size_t i = 0; i < values.size(); ++i)
			{
				REQUIRE(m_events.add(parameter(0, values[i].first, values[i].second)));
				if (m_events.size() == g_maxEventsPerBlock || i + 1 == values.size())
				{
					m_out.clear();
					m_processor.process({nullptr, 0, 0, m_events, m_out, m_transport});
					m_events.clear();
				}
			}
		}

		void play(int64_t position)
		{
			m_transport.playing = true;
			m_position = position;
		}

		void setTempoMap(const gnubase::time::TempoMap& map)
		{
			m_tempoMap = &map;
			m_transport.tempoMap = &map;
		}

		void setSegments(SegmentSource source) { m_segmentSource = std::move(source); }

		void sideChain(Signal signal)
		{
			m_sideChain = std::move(signal);
			m_sideChainEnd = std::numeric_limits<int64_t>::max();
		}

		void removeSideChainAt(int64_t frame) { m_sideChainEnd = frame; }

		Signal run(Signal signal, const std::vector<Change>& changes = {})
		{
			const size_t channels = signal.size();
			const size_t length = signal[0].size();
			std::vector<float*> pointers(channels);
			std::vector<float*> sidePointers(m_sideChain.size());
			size_t next = 0;
			int64_t blockIndex = 0;
			for (size_t start = 0; start < length; start += m_block, ++blockIndex)
			{
				const auto frames = static_cast<uint32_t>(std::min<size_t>(m_block, length - start));
				for (size_t c = 0; c < channels; ++c)
					pointers[c] = signal[c].data() + start;
				for (size_t c = 0; c < m_sideChain.size(); ++c)
					sidePointers[c] = m_sideChain[c].data() + start;
				m_events.clear();
				for (; next < changes.size() && changes[next].frame < start + frames; ++next)
					REQUIRE(m_events.add(parameter(static_cast<uint32_t>(changes[next].frame - start),
						changes[next].parameter, changes[next].value)));
				m_out.clear();
				m_transport.position = m_transport.playing ? m_position : 0;
				if (m_tempoMap != nullptr && m_transport.playing)
					m_transport.tempo = m_tempoMap->bpmAt(m_tempoMap->toTicks(m_position, m_sampleRate));
				std::vector<TransportSegment> segments;
				if (m_transport.playing)
				{
					if (m_segmentSource)
						segments = m_segmentSource(m_position, frames, blockIndex);
					else
						segments.push_back({0, frames, m_position});
					m_transport.segments = segments.data();
					m_transport.segmentCount = segments.size();
				}
				else
				{
					m_transport.segments = nullptr;
					m_transport.segmentCount = 0;
				}
				const bool withSideChain = !m_sideChain.empty() && static_cast<int64_t>(start) < m_sideChainEnd;
				const AudioBus bus{sidePointers.data(), static_cast<int>(sidePointers.size())};
				m_processor.process({pointers.data(), static_cast<int>(channels), frames, m_events, m_out, m_transport,
					withSideChain ? &bus : nullptr, withSideChain ? 1 : 0});
				if (m_transport.playing && !segments.empty())
					m_position = segments.back().position + static_cast<int64_t>(segments.back().frames);
				else
					m_position += frames;
			}
			return signal;
		}

	private:
		Processor& m_processor;
		uint32_t m_block;
		double m_sampleRate;
		TransportBlock m_transport;
		int64_t m_position = 0;
		EventBuffer m_events{g_maxEventsPerBlock};
		EventBuffer m_out{g_maxEventsPerBlock};
		Signal m_sideChain;
		int64_t m_sideChainEnd = std::numeric_limits<int64_t>::max();
		const gnubase::time::TempoMap* m_tempoMap = nullptr;
		SegmentSource m_segmentSource;
	};

	Signal constant(size_t channels, size_t frames, float level)
	{
		return {channels, std::vector<float>(frames, level)};
	}

	Signal sine(size_t channels, size_t frames, double frequency, double amplitude)
	{
		Signal signal = constant(channels, frames, 0.0f);
		for (std::vector<float>& channel : signal)
			for (size_t i = 0; i < frames; ++i)
				channel[i] = static_cast<float>(
					amplitude * std::sin(2.0 * dsp::g_pi * frequency * static_cast<double>(i) / g_rate));
		return signal;
	}

	Signal noise(size_t channels, size_t frames, double level, uint32_t seed = 1)
	{
		Signal signal = constant(channels, frames, 0.0f);
		dsp::Random random(seed);
		for (std::vector<float>& channel : signal)
			for (float& sample : channel)
				sample = static_cast<float>(level * ((2.0 * random.uniform()) - 1.0));
		return signal;
	}

	double rms(const std::vector<float>& samples, size_t begin, size_t end)
	{
		end = std::min(end, samples.size());
		double sum = 0.0;
		for (size_t i = begin; i < end; ++i)
			sum += static_cast<double>(samples[i]) * samples[i];
		return std::sqrt(sum / static_cast<double>(end - begin));
	}

	double maxDifference(const Signal& a, const Signal& b, size_t from = 0)
	{
		double result = 0.0;
		for (size_t c = 0; c < a.size(); ++c)
			for (size_t i = from; i < a[c].size(); ++i)
				result = std::max(result, static_cast<double>(std::abs(a[c][i] - b[c][i])));
		return result;
	}

	double maxDifference(const std::vector<float>& a, const std::vector<float>& b, size_t from = 0)
	{
		double result = 0.0;
		for (size_t i = from; i < std::min(a.size(), b.size()); ++i)
			result = std::max(result, static_cast<double>(std::abs(a[i] - b[i])));
		return result;
	}

	double maxStep(const Signal& signal, size_t begin = 0, size_t end = std::numeric_limits<size_t>::max())
	{
		double result = 0.0;
		for (const std::vector<float>& channel : signal)
		{
			const size_t last = std::min(end, channel.size());
			for (size_t i = std::max<size_t>(begin, 1); i < last; ++i)
				result = std::max(result, static_cast<double>(std::abs(channel[i] - channel[i - 1])));
		}
		return result;
	}

	Signal runEffect(
		const char* id, const Values& values, Signal input, const Signal* sideChain = nullptr, int64_t position = -1)
	{
		const std::shared_ptr<Processor> processor = createBuiltin(id);
		Runner runner(*processor);
		runner.set(values);
		if (sideChain != nullptr)
			runner.sideChain(*sideChain);
		if (position >= 0)
			runner.play(position);
		return runner.run(std::move(input));
	}

	double magnitudeAt(const std::vector<float>& samples, double frequency, size_t begin, size_t end)
	{
		end = std::min(end, samples.size());
		double real = 0.0;
		double imaginary = 0.0;
		for (size_t i = begin; i < end; ++i)
		{
			const double angle = 2.0 * dsp::g_pi * frequency * static_cast<double>(i) / g_rate;
			real += static_cast<double>(samples[i]) * std::cos(angle);
			imaginary += static_cast<double>(samples[i]) * std::sin(angle);
		}
		const auto count = static_cast<double>(end - begin);
		return 2.0 * std::sqrt((real * real) + (imaginary * imaginary)) / count;
	}

	double crossingFrequency(const std::vector<float>& samples, size_t begin, size_t end)
	{
		end = std::min(end, samples.size());
		size_t first = 0;
		size_t last = 0;
		size_t count = 0;
		for (size_t i = std::max<size_t>(begin, 1); i < end; ++i)
			if (samples[i - 1] <= 0.0f && samples[i] > 0.0f)
			{
				if (count == 0)
					first = i;
				last = i;
				++count;
			}
		if (count < 2 || last == first)
			return 0.0;
		return g_rate * static_cast<double>(count - 1) / static_cast<double>(last - first);
	}

	std::vector<float> zeroCrossingIntervals(const std::vector<float>& samples, size_t begin, size_t end)
	{
		std::vector<float> intervals;
		size_t last = 0;
		bool seen = false;
		for (size_t i = std::max<size_t>(begin, 1); i < std::min(end, samples.size()); ++i)
			if ((samples[i - 1] <= 0.0f && samples[i] > 0.0f) || (samples[i - 1] >= 0.0f && samples[i] < 0.0f))
			{
				if (seen)
					intervals.push_back(static_cast<float>(i - last));
				last = i;
				seen = true;
			}
		return intervals;
	}

	uint32_t parameterId(const std::string& id, const std::string& name)
	{
		const BuiltinInfo* info = findBuiltin(id);
		REQUIRE(info != nullptr);
		for (const ParameterInfo& each : info->parameters)
			if (each.name == name)
				return each.id;
		throw std::runtime_error("no parameter " + name + " in " + id);
	}

	Values defaultsOf(const std::string& id)
	{
		Values values;
		for (const ParameterInfo& each : findBuiltin(id)->parameters)
			values.emplace_back(each.id, each.defaultValue);
		return values;
	}

	Values withValues(Values values, const Values& changed)
	{
		for (const auto& [id, value] : changed)
		{
			const auto found =
				std::find_if(values.begin(), values.end(), [id = id](const auto& each) { return each.first == id; });
			if (found != values.end())
				found->second = value;
			else
				values.emplace_back(id, value);
		}
		return values;
	}

	const std::array<const char*, 14>& modulationIds()
	{
		static const std::array<const char*, 14> ids = {"chorus", "twoStageChorus", "flanger", "phaser", "tremolo",
			"chopper", "vibrato", "autoPan", "rotarySpeaker", "ringModulator", "detunedVoices", "frequencyShifter",
			"metallicComb", "multiEffect"};
		return ids;
	}

	const std::array<const char*, 10>& syncedIds()
	{
		static const std::array<const char*, 10> ids = {"chorus", "twoStageChorus", "flanger", "phaser", "tremolo",
			"chopper", "vibrato", "autoPan", "metallicComb", "multiEffect"};
		return ids;
	}

	const std::array<const char*, 7>& sideChainIds()
	{
		static const std::array<const char*, 7> ids = {
			"chorus", "twoStageChorus", "flanger", "phaser", "tremolo", "vibrato", "autoPan"};
		return ids;
	}

	class NullHost final : public gnubase::plugin::Host
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view /*id*/) override { return nullptr; }
	};

	// The preset's values, as the plugin wrapper loads them.
	Values presetValues(const char* id, const std::string& name)
	{
		NullHost host;
		const std::unique_ptr<gnubase::plugin::Plugin> plugin =
			BuiltinFactory(1).create(std::string("builtin:") + id, host);
		REQUIRE(plugin);
		REQUIRE(plugin->init());
		auto* presets = gnubase::plugin::extension<gnubase::plugin::Presets>(*plugin);
		REQUIRE(presets != nullptr);
		const auto list = presets->presets();
		const auto preset =
			std::find_if(list.begin(), list.end(), [&name](const auto& each) { return each.name == name; });
		REQUIRE(preset != list.end());
		REQUIRE(presets->loadPreset(*preset));
		Values values;
		const auto* parameters = gnubase::plugin::extension<gnubase::plugin::Params>(*plugin);
		for (const ParameterInfo& each : findBuiltin(id)->parameters)
		{
			double value = 0.0;
			REQUIRE(parameters->paramValue(each.id, value));
			values.emplace_back(each.id, value);
		}
		return values;
	}

	void checkGolden(const std::string& name, const Signal& signal)
	{
		gnubase::test::Audio audio;
		audio.channels = static_cast<int>(signal.size());
		audio.sampleRate = 48000;
		const size_t frames = signal[0].size();
		audio.samples.resize(frames * signal.size());
		for (size_t c = 0; c < signal.size(); ++c)
			for (size_t i = 0; i < frames; ++i)
				audio.samples[(i * signal.size()) + c] = signal[c][i];
		const gnubase::test::AudioDiff diff = gnubase::test::compareWithGolden(name, audio, 1e-5f);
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

	std::vector<ProgramInfo> programsOf(const char* id)
	{
		return builtinPrograms(id);
	}

	std::string firstProgram(const char* id)
	{
		return builtinPrograms(id).front().name;
	}

	Signal presetSignal(const char* id, const Values& extra = {}, int64_t position = -1)
	{
		const Values values = withValues(presetValues(id, firstProgram(id)), extra);
		const std::shared_ptr<Processor> processor = createBuiltin(id);
		Runner runner(*processor);
		runner.set(values);
		if (position >= 0)
			runner.play(position);
		return runner.run(noise(2, 24000, 0.25));
	}
}

TEST_CASE("modulation effects with no effect on the signal pass it unchanged", "[unit]")
{
	const Signal input = noise(2, 8192, 0.5);
	for (const char* id : {"chorus", "twoStageChorus", "flanger", "phaser", "chopper"})
	{
		INFO(id);
		CHECK(runEffect(id, withValues(defaultsOf(id), {{parameterId(id, "Mix"), 0.0}}), input) == input);
	}
	CHECK(runEffect("tremolo", withValues(defaultsOf("tremolo"), {{Tremolo::Depth, 0.0}}), input) == input);
	CHECK(runEffect("autoPan", withValues(defaultsOf("autoPan"), {{AutoPan::Width, 0.0}}), input) == input);
	const Signal delayed = runEffect("vibrato", withValues(defaultsOf("vibrato"), {{Vibrato::Depth, 0.0}}), input);
	const auto delay = static_cast<size_t>(std::lround(0.01 * g_rate));
	for (size_t i = delay; i < input[0].size(); ++i)
		REQUIRE(delayed[0][i] == input[0][i - delay]);
	CHECK(delayed[0][0] == 0.0f);
}

TEST_CASE("every preset of the modulation effects sets parameters in their ranges and to a step", "[unit]")
{
	for (const char* id : modulationIds())
	{
		const BuiltinInfo* info = findBuiltin(id);
		REQUIRE(info != nullptr);
		CHECK(!programsOf(id).empty());
		for (const ProgramInfo& program : programsOf(id))
			for (const auto& [parameter, value] : program.values)
			{
				INFO(id << ", " << program.name << ", parameter " << parameter);
				const ParameterInfo* found = findParameter(*info, parameter);
				REQUIRE(found != nullptr);
				CHECK(dsp::clampParameter(value, found->minimum, found->maximum, found->stepped) == value);
			}
	}
}

TEST_CASE("every modulation effect changes the sound deterministically", "[unit]")
{
	const Signal input = noise(2, 4096, 0.5);
	for (const char* id : modulationIds())
	{
		INFO(id);
		const Values values = presetValues(id, firstProgram(id));
		const Signal output = runEffect(id, values, input);
		CHECK(output != input);
		CHECK(runEffect(id, values, input) == output);
		const std::shared_ptr<Processor> processor = createBuiltin(id);
		Runner runner(*processor);
		runner.set(values);
		CHECK(runner.run(input) == output);
		(*processor).reset();
		CHECK(runner.run(input) == output);
	}
}

TEST_CASE("chorus and two-stage chorus double the signal with detuned copies, stereo spread and filters", "[unit]")
{
	const Signal input = sine(2, 24000, 1000.0, 0.5);
	const Signal wet = runEffect("chorus",
		{{Chorus::Mix, 100.0}, {Chorus::Delay, 10.0}, {Chorus::Width, 50.0}, {Chorus::Spatial, 100.0},
			{Chorus::Rate, 1.0}},
		input);
	CHECK(wet[0] != wet[1]);
	CHECK(wet[0] != input[0]);
	const Signal mono = runEffect(
		"chorus", {{Chorus::Mix, 100.0}, {Chorus::Spatial, 0.0}, {Chorus::Rate, 1.0}}, sine(2, 8192, 1000.0, 0.5));
	CHECK(mono[0] == mono[1]);

	const auto filtered = [](const char* filter, double frequency)
	{
		return runEffect("chorus",
			{{Chorus::Mix, 100.0}, {Chorus::Delay, 5.0}, {Chorus::Width, 0.0},
				{parameterId("chorus", filter), frequency}},
			sine(1, 16384, 100.0, 0.5))[0];
	};
	CHECK(rms(filtered("Lo filter", 20.0), 8192, 16384) > 2.0 * rms(filtered("Lo filter", 4000.0), 8192, 16384));
	CHECK(rms(filtered("Hi filter", 20000.0), 8192, 16384) > 1.3 * rms(filtered("Hi filter", 100.0), 8192, 16384));

	const Values single = {{Chorus::Mix, 100.0}, {Chorus::Delay, 10.0}, {Chorus::Width, 50.0}, {Chorus::Spatial, 50.0},
		{Chorus::Rate, 0.5}};
	const Values studio = {{TwoStageChorus::Mix, 100.0}, {TwoStageChorus::Delay, 10.0}, {TwoStageChorus::Width, 50.0},
		{TwoStageChorus::Spatial, 50.0}, {TwoStageChorus::Rate, 0.5}};
	CHECK(runEffect("chorus", single, sine(2, 8192, 440.0, 0.5)) !=
		runEffect("twoStageChorus", studio, sine(2, 8192, 440.0, 0.5)));
}

TEST_CASE("flanger and phaser sweep their comb and notches, with feedback and manual mode", "[unit]")
{
	const auto renderFlanger = [](const Values& values) { return runEffect("flanger", values, noise(2, 8192, 0.4)); };
	const Values flanger = {{Flanger::Mix, 100.0}, {Flanger::Delay, 2.0}, {Flanger::Spatial, 100.0}};
	const Signal plain = renderFlanger(flanger);
	const Values flangerFeedback = withValues(flanger, {{Flanger::Feedback, 80.0}});
	CHECK(plain != renderFlanger(flangerFeedback));
	CHECK(plain[0] != plain[1]);
	const Values manual =
		withValues(flangerFeedback, {{Flanger::Mode, 1.0}, {Flanger::Manual, 30.0}, {Flanger::Rate, 6.0}});
	const Signal first = renderFlanger(manual);
	CHECK(renderFlanger(withValues(manual, {{Flanger::Rate, 12.0}})) == first);
	CHECK(renderFlanger(withValues(manual, {{Flanger::Manual, 80.0}})) != first);

	const auto renderPhaser = [](const Values& values) { return runEffect("phaser", values, noise(2, 8192, 0.4)); };
	const Values phaser = {{Phaser::Mix, 100.0}, {Phaser::Width, 80.0}, {Phaser::Spatial, 100.0}};
	const Signal p = renderPhaser(phaser);
	const Values phaserFeedback = withValues(phaser, {{Phaser::Feedback, 80.0}});
	CHECK(p != renderPhaser(phaserFeedback));
	CHECK(p[0] != p[1]);
	const Values phaserManual =
		withValues(phaserFeedback, {{Phaser::Mode, 1.0}, {Phaser::Manual, 40.0}, {Phaser::Rate, 6.0}});
	const Signal pm = renderPhaser(phaserManual);
	CHECK(renderPhaser(withValues(phaserManual, {{Phaser::Rate, 12.0}})) == pm);
}

TEST_CASE("tremolo and chopper modulate the level, with spatial and mono modes", "[unit]")
{
	const Signal input = constant(2, 48000, 1.0f);
	const Signal tremolo = runEffect("tremolo",
		{{Tremolo::Rate, 1.0}, {Tremolo::Depth, 100.0}, {Tremolo::Spatial, 0.0}, {Tremolo::Output, 0.0}}, input);
	CHECK(rms(tremolo[0], 12000 - 480, 12000) > 0.95);
	CHECK(rms(tremolo[0], 36000 - 480, 36000) < 0.05);
	CHECK(tremolo[0] == tremolo[1]);
	const Signal spatial = runEffect("tremolo",
		{{Tremolo::Rate, 2.0}, {Tremolo::Depth, 100.0}, {Tremolo::Spatial, 100.0}, {Tremolo::Output, -6.0}},
		constant(2, 24000, 1.0f));
	CHECK(spatial[0] != spatial[1]);
	CHECK(rms(spatial[0], 0, 24000) < dsp::dbToGain(-6.0));

	const auto chopper = [&input](double mono)
	{
		return runEffect("chopper",
			{{Chopper::Waveform, 2.0}, {Chopper::Depth, 100.0}, {Chopper::Speed, 1.0}, {Chopper::Mono, mono},
				{Chopper::Mix, 100.0}},
			input);
	};
	const Signal one = chopper(1.0);
	CHECK(rms(one[0], 1000, 11000) > 0.99);
	CHECK(rms(one[0], 25000, 35000) < 0.01);
	CHECK(one[0] == one[1]);
	const Signal alternating = chopper(0.0);
	CHECK(rms(alternating[0], 1000, 11000) > 0.99);
	CHECK(rms(alternating[1], 1000, 11000) < 0.01);
	CHECK(rms(alternating[0], 25000, 35000) < 0.01);
	CHECK(rms(alternating[1], 25000, 35000) > 0.99);
}

TEST_CASE("vibrato modulates the pitch by a sweeping delay", "[unit]")
{
	const Signal output = runEffect("vibrato", {{Vibrato::Depth, 100.0}, {Vibrato::Rate, 5.0}, {Vibrato::Spatial, 0.0}},
		sine(2, 48000, 500.0, 0.5));
	const std::vector<float> intervals = zeroCrossingIntervals(output[0], 24000, 48000);
	REQUIRE(intervals.size() > 10);
	const auto [low, high] = std::minmax_element(intervals.begin(), intervals.end());
	CHECK(*low != *high);
	CHECK(*high - *low >= 2.0f);
	CHECK(output[0] == output[1]);
	const Signal spatial =
		runEffect("vibrato", {{Vibrato::Depth, 80.0}, {Vibrato::Spatial, 100.0}}, sine(2, 24000, 500.0, 0.5));
	CHECK(spatial[0] != spatial[1]);
	const std::shared_ptr<Processor> processor = createBuiltin("vibrato");
	processor->prepareFor(g_rate, g_block);
	CHECK(processor->latency() > 0);
}

TEST_CASE("auto pan moves the sound between the channels and Link chops the volume", "[unit]")
{
	const Signal input = constant(2, 48000, 1.0f);
	const Signal pan = runEffect("autoPan",
		{{AutoPan::Waveform, 0.0}, {AutoPan::Rate, 1.0}, {AutoPan::Width, 100.0}, {AutoPan::Link, 0.0}}, input);
	CHECK(rms(pan[1], 12000 - 480, 12000) > 0.9);
	CHECK(rms(pan[0], 12000 - 480, 12000) < 0.1);
	CHECK(rms(pan[0], 36000 - 480, 36000) > 0.9);
	CHECK(rms(pan[1], 36000 - 480, 36000) < 0.1);
	const Signal linked = runEffect("autoPan",
		{{AutoPan::Waveform, 0.0}, {AutoPan::Rate, 1.0}, {AutoPan::Width, 100.0}, {AutoPan::Link, 1.0}}, input);
	CHECK(linked[0] == linked[1]);
	CHECK(rms(linked[0], 12000 - 480, 12000) > 0.9);
	CHECK(rms(linked[0], 36000 - 480, 36000) < 0.1);

	const Values base = {{AutoPan::Rate, 20.0}, {AutoPan::Width, 100.0}};
	CHECK(runEffect("autoPan", base, constant(1, 8192, 1.0f)) == constant(1, 8192, 1.0f));
	CHECK(runEffect("autoPan", withValues(base, {{AutoPan::Phase, 180.0}}), constant(2, 8192, 1.0f)) !=
		runEffect("autoPan", base, constant(2, 8192, 1.0f)));
	const Values square = withValues(base, {{AutoPan::Waveform, 2.0}});
	CHECK(runEffect("autoPan", withValues(square, {{AutoPan::Smooth, 100.0}}), constant(2, 8192, 1.0f)) !=
		runEffect("autoPan", square, constant(2, 8192, 1.0f)));
	const Values random = withValues(base, {{AutoPan::Waveform, 4.0}});
	CHECK(
		runEffect("autoPan", random, constant(2, 8192, 1.0f)) == runEffect("autoPan", random, constant(2, 8192, 1.0f)));
}

TEST_CASE("the modulation sweeps follow the project position when synced to the tempo", "[unit]")
{
	const auto tremolo = [](bool sync, double note, double rate, int64_t position, size_t frames)
	{
		Values values = {{Tremolo::Depth, 100.0}, {Tremolo::Rate, rate}, {Tremolo::Sync, sync ? 1.0 : 0.0}};
		if (sync)
			values.emplace_back(Tremolo::Note, note);
		return runEffect("tremolo", values, constant(1, frames, 1.0f), nullptr, position)[0];
	};
	CHECK(tremolo(true, 10.0, 0.1, -1, 24000) == tremolo(false, 10.0, 2.0, -1, 24000));
	const std::vector<float> eighths = tremolo(true, 7.0, 0.1, -1, 24000);
	const std::vector<float> dotted = tremolo(true, 8.0, 0.1, -1, 24000);
	CHECK(std::abs(eighths[0] - eighths[12000]) < 1e-4f);
	CHECK(std::abs(dotted[0] - dotted[18000]) < 1e-4f);
	CHECK(eighths != dotted);
	const std::vector<float> whole = tremolo(true, 10.0, 0.1, 0, 48000);
	const std::vector<float> later = tremolo(true, 10.0, 0.1, 12000, 24000);
	bool samePosition = true;
	for (size_t i = 0; i < later.size(); ++i)
		samePosition = samePosition && whole[12000 + i] == later[i];
	CHECK(samePosition);
}

TEST_CASE("a side-chain input drives the modulation by its envelope above the threshold", "[unit]")
{
	const Signal input = constant(2, 96000, 1.0f);
	const Signal sideChain = constant(2, 96000, 0.5f);
	const auto autoPan = [&](double width, bool routed, double threshold)
	{
		return runEffect("autoPan",
			{{AutoPan::Waveform, 0.0}, {AutoPan::Rate, 1.0}, {AutoPan::Width, width}, {AutoPan::Threshold, threshold}},
			input, routed ? &sideChain : nullptr);
	};
	CHECK(maxDifference(autoPan(50.0, false, -40.0), autoPan(100.0, true, -40.0), 48000) < 1e-5);
	CHECK(maxDifference(autoPan(100.0, true, -3.0), autoPan(100.0, false, -40.0), 48000) < 1e-5);

	const Signal notes = noise(2, 96000, 0.3);
	for (const char* id : sideChainIds())
	{
		if (std::string_view(id) == "autoPan")
			continue;
		INFO(id);
		const auto render = [&](double rate, bool routed)
		{
			const Values values = withValues(presetValues(id, firstProgram(id)),
				{{parameterId(id, "Rate"), rate}, {parameterId(id, "Threshold"), -40.0}});
			return runEffect(id, values, notes, routed ? &sideChain : nullptr);
		};
		CHECK(maxDifference(render(0.7, true), render(6.0, true), 86400) < 1e-5);
		CHECK(maxDifference(render(0.7, false), render(6.0, false), 86400) > 1e-3);
	}

	const Signal tremolo =
		runEffect("tremolo", {{Tremolo::Rate, 1.0}, {Tremolo::Depth, 100.0}, {Tremolo::Threshold, -40.0}},
			constant(2, 48000, 1.0f), &sideChain);
	CHECK(std::abs(tremolo[0][47999] - 0.5f) < 0.01f);
}

TEST_CASE("tempo-synced modulation follows the tempo map and cycle jumps", "[unit]")
{
	const auto renderTremolo =
		[](const gnubase::time::TempoMap& map, int64_t position, uint32_t block, size_t frames, double note)
	{
		const std::shared_ptr<Processor> processor = createBuiltin("tremolo");
		Runner runner(*processor, 120.0, block);
		runner.set({{Tremolo::Depth, 100.0}, {Tremolo::Rate, 0.1}, {Tremolo::Sync, 1.0}, {Tremolo::Note, note},
			{Tremolo::Spatial, 0.0}, {Tremolo::Output, 0.0}, {Tremolo::Threshold, -40.0}});
		runner.setTempoMap(map);
		runner.play(position);
		return runner.run(constant(1, frames, 1.0f))[0];
	};
	const gnubase::time::TempoMap changed({{0, 120.0, false}, {4 * gnubase::time::g_ticksPerQuarter, 90.0, false}});
	const gnubase::time::TempoMap steady(90.0);
	const int64_t atChanged = changed.toSamples(8 * gnubase::time::g_ticksPerQuarter, g_rate);
	const int64_t atSteady = steady.toSamples(8 * gnubase::time::g_ticksPerQuarter, g_rate);
	const std::vector<float> afterChange = renderTremolo(changed, atChanged, g_block, 4096, 8.0);
	const std::vector<float> always = renderTremolo(steady, atSteady, g_block, 4096, 8.0);
	CHECK(maxDifference(afterChange, always) < 1e-5);

	const gnubase::time::TempoMap ramp({{0, 120.0, false}, {4 * gnubase::time::g_ticksPerQuarter, 180.0, true}});
	const std::vector<float> blocks64 = renderTremolo(ramp, 0, 64, 24000, 7.0);
	const std::vector<float> blocks1000 = renderTremolo(ramp, 0, 1000, 24000, 7.0);
	CHECK(maxDifference(blocks64, blocks1000) == 0.0);

	const gnubase::time::TempoMap constantTempo(120.0);
	const std::shared_ptr<Processor> processor = createBuiltin("tremolo");
	Runner runner(*processor, 120.0, 22000);
	runner.set({{Tremolo::Depth, 100.0}, {Tremolo::Sync, 1.0}, {Tremolo::Note, 10.0}, {Tremolo::Spatial, 0.0},
		{Tremolo::Output, 0.0}, {Tremolo::Threshold, -40.0}});
	runner.setTempoMap(constantTempo);
	runner.play(0);
	runner.setSegments([](int64_t blockStart, uint32_t frames, int64_t)
		{ return std::vector<TransportSegment>{{0, 1000, blockStart}, {1000, frames - 1000, 48000}}; });
	const std::vector<float> jumped = runner.run(constant(1, 22000, 1.0f))[0];
	const double expected = 0.5 + (0.5 * std::sin(2.0 * dsp::g_pi * ((48000.0 + 20000.0) / 24000.0)));
	CHECK(std::abs(jumped[21000] - expected) < 1e-3);
}

TEST_CASE("a synced sweep with a constant tempo map matches the one without a map", "[unit]")
{
	const gnubase::time::TempoMap map(120.0);
	const Signal input = sine(2, 24000, 400.0, 0.5);
	const auto render = [&](bool withMap)
	{
		const std::shared_ptr<Processor> processor = createBuiltin("chorus");
		Runner runner(*processor, 120.0, g_block);
		runner.set({{Chorus::Delay, 20.0}, {Chorus::Width, 100.0}, {Chorus::Spatial, 0.0}, {Chorus::Mix, 100.0},
			{Chorus::Rate, 1.0}, {Chorus::Sync, 1.0}, {Chorus::Note, 1.0}, {Chorus::Waveform, 0.0},
			{Chorus::LoFilter, 20.0}, {Chorus::HiFilter, 20000.0}, {Chorus::Threshold, -40.0}});
		if (withMap)
			runner.setTempoMap(map);
		runner.play(0);
		return runner.run(input);
	};
	CHECK(maxDifference(render(true), render(false)) < 1e-6);
}

TEST_CASE("a free-running modulation repeats at the same project position and does not jump at a rate change", "[unit]")
{
	const Values values = {{Tremolo::Depth, 100.0}, {Tremolo::Rate, 1.3}, {Tremolo::Spatial, 0.0},
		{Tremolo::Output, 0.0}, {Tremolo::Threshold, -40.0}};
	const auto render = [&](int64_t position, size_t frames, const std::vector<Change>& changes = {})
	{
		const std::shared_ptr<Processor> processor = createBuiltin("tremolo");
		Runner runner(*processor);
		runner.set(values);
		runner.play(position);
		return runner.run(constant(1, frames, 1.0f), changes)[0];
	};
	const size_t start = 100000;
	const size_t frames = 12000;
	const std::vector<float> whole = render(0, start + frames);
	const std::vector<float> later = render(static_cast<int64_t>(start), frames);
	double difference = 0.0;
	for (size_t i = 0; i < frames; ++i)
		difference = std::max(difference, static_cast<double>(std::abs(later[i] - whole[start + i])));
	CHECK(difference < 1e-5);

	const std::shared_ptr<Processor> changing = createBuiltin("tremolo");
	Runner runner(*changing);
	runner.set({{Tremolo::Depth, 100.0}, {Tremolo::Rate, 1.0}, {Tremolo::Spatial, 0.0}, {Tremolo::Output, 0.0},
		{Tremolo::Threshold, -40.0}});
	runner.play(0);
	const Signal changed = runner.run(constant(1, 12000, 1.0f), {{6000, Tremolo::Rate, 2.0}});
	CHECK(maxStep(changed) < 0.001);
}

TEST_CASE("the flanger and phaser tails follow their feedback and longest delay", "[unit]")
{
	const auto tailOf = [](const char* id, const Values& values)
	{
		const std::shared_ptr<Processor> processor = createBuiltin(id);
		Runner runner(*processor);
		runner.set(values);
		return processor->tail();
	};
	const Values flanger = {
		{Flanger::Delay, 20.0}, {Flanger::Feedback, 0.0}, {Flanger::LoRange, 20.0}, {Flanger::HiRange, 20000.0}};
	const uint32_t flangerDry = tailOf("flanger", flanger);
	const uint32_t flangerHigh = tailOf("flanger", withValues(flanger, {{Flanger::Feedback, 80.0}}));
	CHECK(flangerDry > 0);
	CHECK(flangerHigh > 10 * flangerDry);
	CHECK(flangerHigh > static_cast<uint32_t>(2.0 * g_rate));

	const uint32_t phaserDry = tailOf("phaser", {{Phaser::Feedback, 0.0}, {Phaser::Width, 50.0}});
	const uint32_t phaserHigh = tailOf("phaser", {{Phaser::Feedback, 80.0}, {Phaser::Width, 50.0}});
	CHECK(phaserDry > 0);
	CHECK(phaserHigh > 10 * phaserDry);
}

TEST_CASE("vibrato delays channels after the second by its latency", "[unit]")
{
	const Signal input = sine(6, 4096, 330.0, 0.5);
	const Signal output = runEffect("vibrato", {{Vibrato::Depth, 0.0}, {Vibrato::Spatial, 0.0}}, input);
	const auto delay = static_cast<size_t>(std::lround(0.01 * g_rate));
	bool same = true;
	for (size_t c = 2; c < 6; ++c)
		for (size_t i = delay; i < input[0].size(); ++i)
			same = same && output[c][i] == input[c][i - delay];
	CHECK(same);
	double firstStep = 0.0;
	for (size_t i = 1; i < delay; ++i)
		firstStep = std::max(firstStep, static_cast<double>(std::abs(output[5][i])));
	CHECK(firstStep == 0.0);
}

TEST_CASE("random one shot returns to its first value at the end of each period", "[unit]")
{
	const int waveform = static_cast<int>(gnubase::engine::processors::modulation::detail::Waveform::RandomOneShot);
	const double first = gnubase::engine::processors::modulation::detail::lfoValue(waveform, 1.0, 0.0, 1);
	const double before = gnubase::engine::processors::modulation::detail::lfoValue(waveform, 0.999, 0.0, 1);
	CHECK(std::abs(before - first) < 0.02);
}

TEST_CASE("modulation switches do not click", "[unit]")
{
	const Signal input = sine(2, 24000, 220.0, 0.5);
	const uint64_t at = 12000;
	const auto checkChange = [&](const char* id, const Values& values, const Change& change, const char* what)
	{
		INFO(id << " " << what);
		const std::shared_ptr<Processor> processor = createBuiltin(id);
		Runner runner(*processor);
		runner.set(values);
		runner.play(0);
		const Signal output = runner.run(input, {change});
		CHECK(maxStep(output) < 0.06);
	};
	checkChange("chorus",
		{{Chorus::Mix, 100.0}, {Chorus::Delay, 10.0}, {Chorus::Width, 50.0}, {Chorus::Rate, 1.0},
			{Chorus::Spatial, 50.0}},
		{at, Chorus::Sync, 1.0}, "sync");
	checkChange("chorus", {{Chorus::Mix, 100.0}, {Chorus::Sync, 1.0}, {Chorus::Note, 10.0}, {Chorus::Rate, 1.0}},
		{at, Chorus::Note, 5.0}, "note");
	checkChange("chorus", {{Chorus::Mix, 100.0}, {Chorus::Rate, 1.0}, {Chorus::Waveform, 0.0}},
		{at, Chorus::Waveform, 1.0}, "waveform");
	checkChange("flanger",
		{{Flanger::Mix, 100.0}, {Flanger::Feedback, 0.0}, {Flanger::Mode, 0.0}, {Flanger::Rate, 1.0},
			{Flanger::Delay, 2.0}, {Flanger::Manual, 0.0}},
		{at, Flanger::Mode, 1.0}, "mode");
	checkChange("flanger", {{Flanger::Mix, 100.0}, {Flanger::Mode, 0.0}, {Flanger::Rate, 1.0}, {Flanger::Delay, 2.0}},
		{at, Flanger::Sync, 1.0}, "sync");
	checkChange("flanger",
		{{Flanger::Mix, 100.0}, {Flanger::Mode, 0.0}, {Flanger::Sync, 1.0}, {Flanger::Note, 10.0},
			{Flanger::Delay, 2.0}},
		{at, Flanger::Note, 5.0}, "note");
	checkChange("flanger",
		{{Flanger::Mix, 100.0}, {Flanger::Mode, 0.0}, {Flanger::Rate, 1.0}, {Flanger::Delay, 2.0},
			{Flanger::Waveform, 0.0}},
		{at, Flanger::Waveform, 1.0}, "waveform");
	checkChange("phaser",
		{{Phaser::Mix, 100.0}, {Phaser::Feedback, 0.0}, {Phaser::Mode, 0.0}, {Phaser::Rate, 1.0}, {Phaser::Width, 50.0},
			{Phaser::Manual, 0.0}},
		{at, Phaser::Mode, 1.0}, "mode");
	checkChange(
		"phaser", {{Phaser::Mix, 100.0}, {Phaser::Mode, 0.0}, {Phaser::Rate, 1.0}}, {at, Phaser::Sync, 1.0}, "sync");
	checkChange("phaser", {{Phaser::Mix, 100.0}, {Phaser::Mode, 0.0}, {Phaser::Sync, 1.0}, {Phaser::Note, 10.0}},
		{at, Phaser::Note, 5.0}, "note");
	checkChange("tremolo", {{Tremolo::Depth, 100.0}, {Tremolo::Rate, 1.0}}, {at, Tremolo::Sync, 1.0}, "sync");
	checkChange("tremolo", {{Tremolo::Depth, 100.0}, {Tremolo::Sync, 1.0}, {Tremolo::Note, 10.0}},
		{at, Tremolo::Note, 5.0}, "note");
	checkChange("chopper",
		{{Chopper::Mix, 100.0}, {Chopper::Depth, 100.0}, {Chopper::Speed, 2.0}, {Chopper::Waveform, 0.0}},
		{at, Chopper::Waveform, 2.0}, "waveform");
	checkChange("chopper",
		{{Chopper::Mix, 100.0}, {Chopper::Depth, 100.0}, {Chopper::Speed, 2.0}, {Chopper::Mono, 0.0}},
		{at, Chopper::Mono, 1.0}, "mono");
	checkChange("chopper",
		{{Chopper::Mix, 100.0}, {Chopper::Depth, 100.0}, {Chopper::Speed, 2.0}, {Chopper::Sync, 0.0}},
		{at, Chopper::Sync, 1.0}, "sync");
	checkChange("chopper",
		{{Chopper::Mix, 100.0}, {Chopper::Depth, 100.0}, {Chopper::Speed, 2.0}, {Chopper::Sync, 1.0},
			{Chopper::Note, 10.0}},
		{at, Chopper::Note, 5.0}, "note");
	checkChange("vibrato", {{Vibrato::Depth, 50.0}, {Vibrato::Rate, 1.0}}, {at, Vibrato::Sync, 1.0}, "sync");
	checkChange("vibrato", {{Vibrato::Depth, 50.0}, {Vibrato::Sync, 1.0}, {Vibrato::Note, 10.0}},
		{at, Vibrato::Note, 5.0}, "note");
	checkChange("autoPan",
		{{AutoPan::Width, 100.0}, {AutoPan::Rate, 1.0}, {AutoPan::Waveform, 0.0}, {AutoPan::Smooth, 0.0}},
		{at, AutoPan::Waveform, 2.0}, "waveform");
	checkChange("autoPan", {{AutoPan::Width, 100.0}, {AutoPan::Rate, 1.0}, {AutoPan::Phase, 0.0}},
		{at, AutoPan::Phase, 180.0}, "phase");
	checkChange("autoPan", {{AutoPan::Width, 100.0}, {AutoPan::Rate, 1.0}, {AutoPan::Factor, 1.0}},
		{at, AutoPan::Factor, 4.0}, "factor");
	checkChange("autoPan", {{AutoPan::Width, 100.0}, {AutoPan::Rate, 1.0}, {AutoPan::Link, 0.0}},
		{at, AutoPan::Link, 1.0}, "link");
	checkChange("autoPan", {{AutoPan::Width, 100.0}, {AutoPan::Rate, 1.0}, {AutoPan::Sync, 0.0}},
		{at, AutoPan::Sync, 1.0}, "sync");
	checkChange("autoPan", {{AutoPan::Width, 100.0}, {AutoPan::Rate, 1.0}, {AutoPan::Sync, 1.0}, {AutoPan::Note, 10.0}},
		{at, AutoPan::Note, 5.0}, "note");
}

TEST_CASE("a cycle jump in the middle of a block does not click", "[unit]")
{
	const Signal input = sine(2, 24000, 220.0, 0.5);
	const auto renderJump = [&](const char* id, const Values& values)
	{
		const std::shared_ptr<Processor> processor = createBuiltin(id);
		Runner runner(*processor, 120.0, 1000);
		runner.set(values);
		runner.play(0);
		runner.setSegments(
			[](int64_t blockStart, uint32_t frames, int64_t blockIndex)
			{
				if (blockIndex == 12)
					return std::vector<TransportSegment>{{0, 500, blockStart}, {500, frames - 500, 0}};
				return std::vector<TransportSegment>{{0, frames, blockStart}};
			});
		return runner.run(input);
	};
	for (const char* id : syncedIds())
	{
		INFO(id);
		const Values values =
			withValues(defaultsOf(id), {{parameterId(id, "Sync"), 1.0}, {parameterId(id, "Note"), 7.0}});
		CHECK(maxStep(renderJump(id, values)) < 0.06);
	}
}

TEST_CASE("a side-chain going away does not click", "[unit]")
{
	const Signal input = sine(2, 24000, 220.0, 0.5);
	const auto renderEnd = [&](const char* id)
	{
		const std::shared_ptr<Processor> processor = createBuiltin(id);
		Runner runner(*processor);
		const Values values =
			withValues(defaultsOf(id), {{parameterId(id, "Rate"), 1.0}, {parameterId(id, "Threshold"), -40.0}});
		runner.set(values);
		runner.play(0);
		runner.sideChain(constant(2, input[0].size(), 0.8f));
		runner.removeSideChainAt(12288);
		return runner.run(input);
	};
	for (const char* id : sideChainIds())
	{
		INFO(id);
		CHECK(maxStep(renderEnd(id)) < 0.06);
	}
}

TEST_CASE("the square wave's edges are smooth", "[unit]")
{
	const Signal input = sine(2, 24000, 330.0, 0.5);
	const Signal chopper = runEffect("chopper",
		{{Chopper::Waveform, 2.0}, {Chopper::Depth, 100.0}, {Chopper::Speed, 2.0}, {Chopper::Mono, 1.0},
			{Chopper::Mix, 100.0}},
		input);
	CHECK(maxStep(chopper) < 0.05);
	const Signal pan = runEffect("autoPan",
		{{AutoPan::Waveform, 2.0}, {AutoPan::Rate, 2.0}, {AutoPan::Width, 100.0}, {AutoPan::Smooth, 0.0}}, input);
	CHECK(maxStep(pan) < 0.05);
}

TEST_CASE("the modulation effects' Lo and Hi filters glide under automation", "[unit]")
{
	const Signal input = sine(2, 24000, 100.0, 0.5);
	const auto renderChange = [&](const char* id, const Values& values, const Change& change)
	{
		const std::shared_ptr<Processor> processor = createBuiltin(id);
		Runner runner(*processor);
		runner.set(values);
		return runner.run(input, {change});
	};
	CHECK(maxStep(renderChange("chorus",
			  {{Chorus::Mix, 100.0}, {Chorus::Delay, 10.0}, {Chorus::Width, 0.0}, {Chorus::Rate, 0.5},
				  {Chorus::LoFilter, 20.0}, {Chorus::HiFilter, 20000.0}},
			  {12000, Chorus::LoFilter, 4000.0})) < 0.04);
	CHECK(maxStep(renderChange("chorus",
			  {{Chorus::Mix, 100.0}, {Chorus::Delay, 10.0}, {Chorus::Width, 0.0}, {Chorus::Rate, 0.5},
				  {Chorus::LoFilter, 20.0}, {Chorus::HiFilter, 20000.0}},
			  {12000, Chorus::HiFilter, 150.0})) < 0.04);
}

TEST_CASE("feedback changes the flanger's and phaser's character, not their level", "[unit]")
{
	const Signal input = noise(2, 96000, 0.25);
	const auto level = [&](const char* id, const Values& values)
	{
		const Signal output = runEffect(id, values, input);
		return rms(output[0], 24000, 96000);
	};
	const Values flanger = {{Flanger::Mix, 100.0}, {Flanger::Delay, 2.0}, {Flanger::Spatial, 0.0}, {Flanger::Rate, 0.5},
		{Flanger::Feedback, 0.0}};
	const double flangerDry = level("flanger", flanger);
	const double flangerWet = level("flanger", withValues(flanger, {{Flanger::Feedback, 80.0}}));
	CHECK(flangerWet > 0.7 * flangerDry);
	CHECK(flangerWet < 1.4 * flangerDry);
	const Values phaser = {{Phaser::Mix, 100.0}, {Phaser::Width, 80.0}, {Phaser::Spatial, 0.0}, {Phaser::Rate, 0.5},
		{Phaser::Feedback, 0.0}};
	const double phaserDry = level("phaser", phaser);
	const double phaserWet = level("phaser", withValues(phaser, {{Phaser::Feedback, 80.0}}));
	CHECK(phaserWet > 0.7 * phaserDry);
	CHECK(phaserWet < 1.4 * phaserDry);
}

TEST_CASE("the two-stage chorus has no dry signal at full mix", "[unit]")
{
	Signal impulse = constant(2, 4096, 0.0f);
	impulse[0][0] = 1.0f;
	impulse[1][0] = 1.0f;
	const Signal output = runEffect("twoStageChorus",
		{{TwoStageChorus::Mix, 100.0}, {TwoStageChorus::Delay, 10.0}, {TwoStageChorus::Width, 0.0},
			{TwoStageChorus::Spatial, 0.0}, {TwoStageChorus::Rate, 0.01}},
		impulse);
	double early = 0.0;
	for (size_t i = 0; i < 200; ++i)
		early = std::max(early, static_cast<double>(std::abs(output[0][i])));
	CHECK(early < 1e-6);
	double later = 0.0;
	for (size_t i = 200; i < output[0].size(); ++i)
		later = std::max(later, static_cast<double>(std::abs(output[0][i])));
	CHECK(later > 1e-3);
}

TEST_CASE("the rotary speaker turns its horn and bass rotors", "[unit]")
{
	const Signal input = sine(2, 24000, 220.0, 0.5);
	const Values base = {{RotarySpeaker::Speed, 0.0}, {RotarySpeaker::HornAmp, 100.0}, {RotarySpeaker::BassAmp, 100.0},
		{RotarySpeaker::HornFreq, 0.0}, {RotarySpeaker::MicAngle, 0.0}, {RotarySpeaker::MicPhase, 0.0},
		{RotarySpeaker::MicDistance, 0.0}, {RotarySpeaker::HornSlow, 3.0}, {RotarySpeaker::BassSlow, 3.0},
		{RotarySpeaker::Crossover, 800.0}, {RotarySpeaker::Overdrive, 0.0}, {RotarySpeaker::Mix, 100.0}};
	const auto blockRatio = [](const Signal& signal)
	{
		double low = 1e9;
		double high = 0.0;
		for (size_t start = 4000; start + 4000 <= 24000; start += 4000)
		{
			const double level = rms(signal[0], start, start + 4000);
			low = std::min(low, level);
			high = std::max(high, level);
		}
		return high / std::max(low, 1e-9);
	};
	CHECK(blockRatio(runEffect("rotarySpeaker", base, input)) < 1.1);
	const Signal slow = runEffect("rotarySpeaker", withValues(base, {{RotarySpeaker::Speed, 1.0}}), input);
	CHECK(blockRatio(slow) > 1.5);
	const Signal monoMic = runEffect("rotarySpeaker", withValues(base, {{RotarySpeaker::Speed, 1.0}}), input);
	CHECK(maxDifference(monoMic[0], monoMic[1]) < 1e-6);
	const Signal wide = runEffect("rotarySpeaker",
		withValues(
			base, {{RotarySpeaker::Speed, 1.0}, {RotarySpeaker::MicAngle, 180.0}, {RotarySpeaker::MicPhase, 100.0}}),
		input);
	CHECK(maxDifference(wide[0], wide[1], 2000) > 0.05);
	const Values levelBase = withValues(base,
		{{RotarySpeaker::BassAmp, 0.0}, {RotarySpeaker::HornAmp, 0.0}, {RotarySpeaker::Crossover, 800.0},
			{RotarySpeaker::BassLevel, 0.0}});
	const Signal lowTone = sine(1, 24000, 100.0, 0.5);
	const double lowFull = rms(runEffect("rotarySpeaker", levelBase, lowTone)[0], 8000, 24000);
	const double lowCut =
		rms(runEffect("rotarySpeaker", withValues(levelBase, {{RotarySpeaker::BassLevel, -24.0}}), lowTone)[0], 8000,
			24000);
	CHECK(lowCut < 0.2 * lowFull);
	const Signal highTone = sine(1, 24000, 4000.0, 0.5);
	const double highFull = rms(runEffect("rotarySpeaker", levelBase, highTone)[0], 8000, 24000);
	const double highCut =
		rms(runEffect("rotarySpeaker", withValues(levelBase, {{RotarySpeaker::BassLevel, -24.0}}), highTone)[0], 8000,
			24000);
	CHECK(highCut > 0.8 * highFull);
	const Signal overdriven =
		runEffect("rotarySpeaker", withValues(base, {{RotarySpeaker::Overdrive, 100.0}}), sine(1, 24000, 440.0, 0.8));
	const Signal clean = runEffect("rotarySpeaker", base, sine(1, 24000, 440.0, 0.8));
	CHECK(maxDifference(overdriven[0], clean[0], 2000) > 0.05);
}

TEST_CASE("the rotary speaker changes speed and mix without clicks", "[unit]")
{
	const Signal input = sine(2, 24000, 220.0, 0.2);
	const std::shared_ptr<Processor> processor = createBuiltin("rotarySpeaker");
	Runner runner(*processor);
	runner.set(defaultsOf("rotarySpeaker"));
	runner.play(0);
	const Signal output = runner.run(input,
		{{6000, RotarySpeaker::Speed, 2.0}, {12000, RotarySpeaker::Overdrive, 100.0},
			{18000, RotarySpeaker::Mix, 50.0}});
	CHECK(maxStep(output) < 0.06);
}

TEST_CASE("the ring modulator multiplies by its oscillator and follows the envelope and LFO", "[unit]")
{
	const Signal dc = constant(2, 24000, 0.5f);
	const Values base = {{RingModulator::Waveform, 1.0}, {RingModulator::Frequency, 50.0},
		{RingModulator::EnvAmount, 0.0}, {RingModulator::LfoAmount, 0.0}, {RingModulator::Mix, 100.0},
		{RingModulator::Output, 0.0}, {RingModulator::RollOff, 0.0}};
	const Signal plain = runEffect("ringModulator", base, dc);
	CHECK(std::abs(crossingFrequency(plain[0], 8000, 24000) - 220.0) < 4.0);
	const Signal up = runEffect("ringModulator", withValues(base, {{RingModulator::EnvAmount, 100.0}}), dc);
	CHECK(crossingFrequency(up[0], 8000, 24000) > 400.0);
	const Signal down = runEffect("ringModulator", withValues(base, {{RingModulator::EnvAmount, -100.0}}), dc);
	CHECK(crossingFrequency(down[0], 8000, 24000) < 130.0);
	Signal stereoDc = constant(2, 24000, 0.5f);
	std::fill(stereoDc[0].begin(), stereoDc[0].end(), 0.9f);
	std::fill(stereoDc[1].begin(), stereoDc[1].end(), 0.1f);
	const Values lockBase = withValues(base, {{RingModulator::EnvAmount, 100.0}, {RingModulator::Lock, 1.0}});
	const Signal locked = runEffect("ringModulator", lockBase, stereoDc);
	CHECK(std::abs(crossingFrequency(locked[0], 8000, 24000) - crossingFrequency(locked[1], 8000, 24000)) < 2.0);
	const Signal unlocked = runEffect("ringModulator", withValues(lockBase, {{RingModulator::Lock, 0.0}}), stereoDc);
	CHECK(std::abs(crossingFrequency(unlocked[0], 8000, 24000) - crossingFrequency(unlocked[1], 8000, 24000)) > 20.0);
	const Values lfoBase = withValues(
		base, {{RingModulator::LfoAmount, 100.0}, {RingModulator::LfoSpeed, 2.0}, {RingModulator::Invert, 0.0}});
	const Signal same = runEffect("ringModulator", lfoBase, dc);
	CHECK(maxDifference(same[0], same[1], 2000) < 1e-6);
	const Signal inverted = runEffect("ringModulator", withValues(lfoBase, {{RingModulator::Invert, 1.0}}), dc);
	CHECK(maxDifference(inverted[0], inverted[1], 2000) > 0.05);
	const Signal ring = runEffect("ringModulator", base, sine(1, 24000, 440.0, 0.5));
	const double at220 = magnitudeAt(ring[0], 220.0, 4000, 24000);
	const double at440 = magnitudeAt(ring[0], 440.0, 4000, 24000);
	const double at660 = magnitudeAt(ring[0], 660.0, 4000, 24000);
	CHECK(at220 > 0.05);
	CHECK(at660 > 0.05);
	CHECK(at440 < 0.2 * std::max(at220, at660));
	const Signal square = runEffect("ringModulator", withValues(base, {{RingModulator::Waveform, 0.0}}), dc);
	const Signal rolled = runEffect(
		"ringModulator", withValues(base, {{RingModulator::Waveform, 0.0}, {RingModulator::RollOff, 100.0}}), dc);
	CHECK(rms(rolled[0], 8000, 24000) < rms(square[0], 8000, 24000));
}

TEST_CASE("the ring modulator's switches do not click", "[unit]")
{
	const Signal input = sine(2, 24000, 220.0, 0.3);
	const std::shared_ptr<Processor> processor = createBuiltin("ringModulator");
	Runner runner(*processor);
	runner.set(defaultsOf("ringModulator"));
	runner.play(0);
	const Signal output = runner.run(input,
		{{6000, RingModulator::Waveform, 3.0}, {12000, RingModulator::Range, 0.0},
			{18000, RingModulator::Invert, 1.0}});
	CHECK(maxStep(output) < 0.08);
}

TEST_CASE("the detuned voices add delayed, detuned copies across the stereo spectrum", "[unit]")
{
	const Signal tone = sine(2, 48000, 440.0, 0.5);
	const Values single = {{DetunedVoices::Voices, 1.0}, {DetunedVoices::Detune1, 100.0},
		{DetunedVoices::Detune, 100.0}, {DetunedVoices::Delay, 0.0}, {DetunedVoices::Delay1, 0.0},
		{DetunedVoices::Mix, 100.0}, {DetunedVoices::Spatial, 0.0}, {DetunedVoices::StaticDetune, 1.0},
		{DetunedVoices::Natural, 0.0}};
	const Signal up = runEffect("detunedVoices", single, tone);
	const double upFrequency = crossingFrequency(up[0], 8000, 48000);
	CHECK(upFrequency > 455.0);
	CHECK(upFrequency < 475.0);
	const Signal down = runEffect("detunedVoices", withValues(single, {{DetunedVoices::Detune1, -100.0}}), tone);
	const double downFrequency = crossingFrequency(down[0], 8000, 48000);
	CHECK(downFrequency < 428.0);
	CHECK(downFrequency > 405.0);
	const Signal plain = runEffect("detunedVoices", withValues(single, {{DetunedVoices::Detune, 0.0}}), tone);
	CHECK(std::abs(crossingFrequency(plain[0], 8000, 48000) - 440.0) < 2.0);
	const Values delayed = withValues(
		single, {{DetunedVoices::Detune, 0.0}, {DetunedVoices::Delay, 50.0}, {DetunedVoices::Delay1, 100.0}});
	const Signal late = runEffect("detunedVoices", delayed, sine(1, 16000, 440.0, 0.5));
	CHECK(rms(late[0], 20, 500) < 1e-4);
	CHECK(rms(late[0], 4000, 10000) > 0.1);
	const Signal stereoIn = sine(2, 24000, 330.0, 0.2);
	const Signal spread = runEffect("detunedVoices",
		withValues(
			single, {{DetunedVoices::Voices, 4.0}, {DetunedVoices::Detune, 30.0}, {DetunedVoices::Spatial, 100.0}}),
		stereoIn);
	CHECK(maxDifference(spread[0], spread[1], 4000) > 0.01);
	const Signal centered = runEffect("detunedVoices",
		withValues(
			single, {{DetunedVoices::Voices, 4.0}, {DetunedVoices::Detune, 30.0}, {DetunedVoices::Spatial, 0.0}}),
		stereoIn);
	CHECK(maxDifference(centered[0], centered[1], 4000) < 1e-5);
	const Signal noiseIn = noise(2, 24000, 0.2);
	const Signal staticRender = runEffect("detunedVoices",
		withValues(single,
			{{DetunedVoices::Detune1, 50.0}, {DetunedVoices::StaticDetune, 1.0}, {DetunedVoices::HumanizeDetune, 0.0}}),
		noiseIn);
	const Signal humanized = runEffect("detunedVoices",
		withValues(single,
			{{DetunedVoices::Detune1, 50.0}, {DetunedVoices::StaticDetune, 0.0},
				{DetunedVoices::HumanizeDetune, 100.0}}),
		noiseIn);
	CHECK(maxDifference(humanized[0], staticRender[0], 4000) > 1e-3);
	const Signal natural = runEffect("detunedVoices", withValues(single, {{DetunedVoices::Natural, 1.0}}), noiseIn);
	const Signal linear = runEffect("detunedVoices", withValues(single, {{DetunedVoices::Natural, 0.0}}), noiseIn);
	CHECK(maxDifference(natural[0], linear[0], 4000) > 1e-4);
}

TEST_CASE("the detuned voices change number, detune and mix without clicks", "[unit]")
{
	const Signal input = sine(2, 24000, 220.0, 0.2);
	const std::shared_ptr<Processor> processor = createBuiltin("detunedVoices");
	Runner runner(*processor);
	runner.set(defaultsOf("detunedVoices"));
	runner.play(0);
	const Signal output = runner.run(input,
		{{6000, DetunedVoices::Voices, 4.0}, {12000, DetunedVoices::Detune, 90.0}, {18000, DetunedVoices::Mix, 80.0}});
	CHECK(maxStep(output) < 0.08);
}

TEST_CASE("the frequency shifter shifts frequencies and delays the dry signal", "[unit]")
{
	const Signal input = sine(1, 24000, 440.0, 0.5);
	const Values values = {
		{FrequencyShifter::Shift, 0.0}, {FrequencyShifter::Feedback, 0.0}, {FrequencyShifter::Mix, 100.0}};
	const Signal plain = runEffect("frequencyShifter", values, input);
	bool aligned = true;
	for (size_t i = FrequencyShifter::g_center; i < input[0].size(); ++i)
		aligned = aligned && std::abs(plain[0][i] - input[0][i - FrequencyShifter::g_center]) < 1e-5f;
	CHECK(aligned);
	{
		const std::shared_ptr<Processor> processor = createBuiltin("frequencyShifter");
		CHECK(processor->latency() == static_cast<uint32_t>(FrequencyShifter::g_center));
	}
	const Signal up = runEffect("frequencyShifter", withValues(values, {{FrequencyShifter::Shift, 200.0}}), input);
	CHECK(std::abs(crossingFrequency(up[0], 4000, 24000) - 640.0) < 8.0);
	const Signal down = runEffect("frequencyShifter", withValues(values, {{FrequencyShifter::Shift, -200.0}}), input);
	CHECK(std::abs(crossingFrequency(down[0], 4000, 24000) - 240.0) < 6.0);
	const Signal feedback = runEffect("frequencyShifter",
		withValues(values, {{FrequencyShifter::Shift, 100.0}, {FrequencyShifter::Feedback, 60.0}}), input);
	const Signal noFeedback =
		runEffect("frequencyShifter", withValues(values, {{FrequencyShifter::Shift, 100.0}}), input);
	CHECK(maxDifference(feedback[0], noFeedback[0], 4000) > 1e-3);
	const Signal low = runEffect(
		"frequencyShifter", withValues(values, {{FrequencyShifter::Shift, 50.0}}), sine(1, 24000, 110.0, 0.3));
	CHECK(maxStep(low) < 0.06);
	const std::shared_ptr<Processor> processor = createBuiltin("frequencyShifter");
	Runner runner(*processor);
	runner.set(values);
	runner.play(0);
	const Signal swept = runner.run(sine(1, 24000, 110.0, 0.3),
		{{6000, FrequencyShifter::Shift, 100.0}, {12000, FrequencyShifter::Feedback, 70.0},
			{18000, FrequencyShifter::Mix, 50.0}});
	CHECK(maxStep(swept) < 0.06);
}

TEST_CASE("the metallic comb filter resonates at its tone and sweeps it", "[unit]")
{
	const Values values = {{MetallicComb::Tone, 440.0}, {MetallicComb::Feedback, 70.0}, {MetallicComb::Sharpness, 80.0},
		{MetallicComb::Modulation, 0.0}, {MetallicComb::Mix, 100.0}, {MetallicComb::Output, 0.0},
		{MetallicComb::Mono, 0.0}};
	const Signal atTone = runEffect("metallicComb", values, sine(1, 24000, 440.0, 0.5));
	const Signal away = runEffect("metallicComb", values, sine(1, 24000, 880.0, 0.5));
	CHECK(rms(atTone[0], 8000, 24000) > 2.0 * rms(away[0], 8000, 24000));
	const auto tailOf = [](const Values& settings)
	{
		const std::shared_ptr<Processor> processor = createBuiltin("metallicComb");
		Runner runner(*processor);
		runner.set(settings);
		return processor->tail();
	};
	CHECK(tailOf(withValues(values, {{MetallicComb::Feedback, 80.0}})) >
		tailOf(withValues(values, {{MetallicComb::Feedback, 0.0}})));
	const Signal swept = runEffect("metallicComb",
		withValues(values, {{MetallicComb::Modulation, 1.0}, {MetallicComb::Speed, 2.0}}), sine(1, 24000, 440.0, 0.5));
	CHECK(maxDifference(swept[0], atTone[0], 4000) > 0.05);
	const Signal stereo = noise(2, 24000, 0.2);
	const Signal mono = runEffect("metallicComb", withValues(values, {{MetallicComb::Mono, 1.0}}), stereo);
	CHECK(maxDifference(mono[0], mono[1], 6000) < 1e-4);
	// At twice the tone the delayed signal is in phase with the input, so the wider band pass feeds more of it back.
	const Signal narrow =
		runEffect("metallicComb", withValues(values, {{MetallicComb::Sharpness, 100.0}}), sine(1, 24000, 880.0, 0.5));
	const Signal wide =
		runEffect("metallicComb", withValues(values, {{MetallicComb::Sharpness, 0.0}}), sine(1, 24000, 880.0, 0.5));
	CHECK(rms(narrow[0], 8000, 24000) < rms(wide[0], 8000, 24000));
}

TEST_CASE("the metallic comb filter's switches do not click", "[unit]")
{
	const Signal input = sine(2, 24000, 220.0, 0.3);
	const std::shared_ptr<Processor> processor = createBuiltin("metallicComb");
	Runner runner(*processor);
	runner.set(defaultsOf("metallicComb"));
	runner.play(0);
	const Signal output = runner.run(input,
		{{6000, MetallicComb::Modulation, 0.0}, {12000, MetallicComb::Sync, 1.0}, {15000, MetallicComb::Note, 7.0},
			{18000, MetallicComb::Mono, 1.0}});
	CHECK(maxStep(output) < 0.08);
}

TEST_CASE("the detuned voices glide to no detune and switch humanize off without clicks", "[unit]")
{
	const Signal input = sine(2, 48000, 220.0, 0.5);
	const auto render = [&](const Values& values, const std::vector<Change>& changes)
	{
		const std::shared_ptr<Processor> processor = createBuiltin("detunedVoices");
		Runner runner(*processor);
		runner.set(values);
		runner.play(0);
		return runner.run(input, changes);
	};
	const Values base = withValues(defaultsOf("detunedVoices"),
		{{DetunedVoices::Voices, 1.0}, {DetunedVoices::Detune1, 100.0}, {DetunedVoices::Detune, 30.0},
			{DetunedVoices::Mix, 100.0}, {DetunedVoices::Spatial, 0.0}, {DetunedVoices::Delay, 0.0},
			{DetunedVoices::Delay1, 0.0}});
	CHECK(maxStep(render(base, {{24000, DetunedVoices::Detune, 0.0}})) < 0.04);
	const Values humanized = withValues(defaultsOf("detunedVoices"),
		{{DetunedVoices::Voices, 4.0}, {DetunedVoices::Detune, 50.0}, {DetunedVoices::Mix, 100.0},
			{DetunedVoices::Spatial, 100.0}, {DetunedVoices::HumanizeDetune, 100.0}, {DetunedVoices::StaticDetune, 0.0},
			{DetunedVoices::HumanizeDelay, 100.0}, {DetunedVoices::StaticDelay, 0.0}, {DetunedVoices::Delay, 100.0},
			{DetunedVoices::Delay1, 100.0}});
	CHECK(maxStep(render(humanized, {{24000, DetunedVoices::StaticDetune, 1.0}})) < 0.04);
	CHECK(maxStep(render(humanized, {{24000, DetunedVoices::StaticDelay, 1.0}})) < 0.04);
	CHECK(maxStep(render(humanized,
			  {{24000, DetunedVoices::StaticDetune, 1.0}, {36000, DetunedVoices::StaticDelay, 1.0}})) < 0.04);
}

TEST_CASE("the metallic comb stays bounded at full feedback with full-scale input", "[unit]")
{
	for (const double rate : {48000.0, 96000.0})
		for (const auto& [tone, sharpness] :
			{std::pair{20.0, 0.0}, std::pair{440.0, 50.0}, std::pair{2000.0, 100.0}, std::pair{5000.0, 0.0}})
			for (const double modulation : {0.0, 1.0})
			{
				const auto frames = static_cast<size_t>(3.0 * rate);
				const Signal input = noise(2, frames, 1.0, 3);
				const std::shared_ptr<Processor> processor = createBuiltin("metallicComb");
				Runner runner(*processor, 120.0, g_block, rate);
				runner.set({{MetallicComb::Feedback, 100.0}, {MetallicComb::Sharpness, sharpness},
					{MetallicComb::Tone, tone}, {MetallicComb::Modulation, modulation}, {MetallicComb::Mix, 100.0},
					{MetallicComb::Output, 0.0}});
				const Signal output = runner.run(input);
				INFO("rate " << rate << ", tone " << tone << ", sharpness " << sharpness << ", modulation "
							 << modulation);
				for (const std::vector<float>& channel : output)
				{
					CHECK(std::all_of(channel.begin(), channel.end(), [](float x) { return std::isfinite(x); }));
					double peak = 0.0;
					for (const float sample : channel)
						peak = std::max(peak, static_cast<double>(std::abs(sample)));
					CHECK(peak < 16.0);
				}
			}
}

TEST_CASE("the modulation effects stay finite and bounded at the ends of feedback and filter parameters", "[unit]")
{
	struct EndParameters
	{
		const char* id;
		std::vector<const char*> names;
	};
	const std::vector<EndParameters> cases = {
		{"chorus", {"Lo filter", "Hi filter"}},
		{"twoStageChorus", {"Lo filter", "Hi filter"}},
		{"flanger", {"Feedback", "Lo filter", "Hi filter"}},
		{"phaser", {"Feedback", "Lo filter", "Hi filter"}},
		{"rotarySpeaker", {"Crossover", "Overdrive"}},
		{"ringModulator", {"Roll-off", "Frequency", "Range", "Env. amount", "LFO amount"}},
		{"frequencyShifter", {"Feedback", "Shift"}},
		{"metallicComb", {"Feedback", "Sharpness", "Tone", "Modulation"}},
	};
	for (const EndParameters& effect : cases)
	{
		const BuiltinInfo* info = findBuiltin(effect.id);
		REQUIRE(info != nullptr);
		const Values defaults = defaultsOf(effect.id);
		std::vector<std::pair<uint32_t, std::pair<double, double>>> ends;
		for (const char* name : effect.names)
		{
			const uint32_t id = parameterId(effect.id, name);
			const ParameterInfo* parameter = findParameter(*info, id);
			REQUIRE(parameter != nullptr);
			ends.push_back({id, {parameter->minimum, parameter->maximum}});
		}
		const size_t combinations = size_t{1} << ends.size();
		for (size_t mask = 0; mask < combinations; ++mask)
		{
			Values values = defaults;
			for (size_t k = 0; k < ends.size(); ++k)
				values = withValues(
					values, {{ends[k].first, ((mask >> k) & 1) != 0 ? ends[k].second.second : ends[k].second.first}});
			// A quarter of a second per combination, alternating the two rates, keeps the test short in Debug builds
			// while still covering both; the worst corner of the old comb ran away in 0.02 s.
			const double rate = (mask & 1U) != 0 ? 96000.0 : 44100.0;
			{
				const auto frames = static_cast<size_t>(0.25 * rate);
				const Signal input = noise(2, frames, 0.5, 5);
				const std::shared_ptr<Processor> processor = createBuiltin(effect.id);
				Runner runner(*processor, 120.0, g_block, rate);
				runner.set(values);
				const Signal output = runner.run(input);
				INFO(effect.id << ", combination " << mask << ", rate " << rate);
				for (const std::vector<float>& channel : output)
				{
					CHECK(std::all_of(channel.begin(), channel.end(), [](float x) { return std::isfinite(x); }));
					double peak = 0.0;
					for (const float sample : channel)
						peak = std::max(peak, static_cast<double>(std::abs(sample)));
					CHECK(peak < 16.0);
				}
			}
		}
	}
}

TEST_CASE("the modulation effects' Output turns down the whole signal", "[unit]")
{
	const Signal input = noise(2, 24000, 0.3);
	for (const char* id : {"rotarySpeaker", "ringModulator", "detunedVoices", "metallicComb", "multiEffect"})
	{
		Values values = defaultsOf(id);
		values = withValues(values, {{parameterId(id, "Mix"), 50.0}, {parameterId(id, "Output"), 0.0}});
		const Signal full = runEffect(id, values, input);
		const Signal quiet = runEffect(id, withValues(values, {{parameterId(id, "Output"), -24.0}}), input);
		const double gain = dsp::dbToGain(-24.0);
		double difference = 0.0;
		double peak = 0.0;
		for (size_t c = 0; c < full.size(); ++c)
			for (size_t i = 0; i < full[c].size(); ++i)
			{
				peak = std::max(peak, static_cast<double>(std::abs(full[c][i])));
				difference = std::max(difference, std::abs(quiet[c][i] - (full[c][i] * gain)));
			}
		INFO(id);
		CHECK(peak > 0.01);
		CHECK(difference < 1e-5);
	}
}

TEST_CASE("the multi-effect passes the signal unchanged with no module and at Mix zero", "[unit]")
{
	const Signal input = noise(2, 8192, 0.5);
	CHECK(runEffect("multiEffect", defaultsOf("multiEffect"), input) == input);
	Values values = defaultsOf("multiEffect");
	values = withValues(values,
		{{parameterId("multiEffect", "Module 1 type"), static_cast<double>(multi::MultiEffect::Volume)},
			{parameterId("multiEffect", "Mix"), 0.0}});
	for (int point = 0; point < multi::MultiEffect::g_curvePoints; ++point)
		values = withValues(
			values, {{parameterId("multiEffect", "Module 1 curve point " + std::to_string(point + 1)), 0.0}});
	CHECK(runEffect("multiEffect", values, input) == input);
}

TEST_CASE("the multi-effect's drawn curve sets the volume, pan, filter and delay modules", "[unit]")
{
	const auto module = [](int slot, multi::MultiEffect::ModuleParameter parameter)
	{ return multi::MultiEffect::parameterId(slot, parameter); };
	const auto curve = [&](int slot, double value)
	{
		Values points;
		for (int point = 0; point < multi::MultiEffect::g_curvePoints; ++point)
			points.emplace_back(
				module(slot, static_cast<multi::MultiEffect::ModuleParameter>(multi::MultiEffect::Point1 + point)),
				value);
		return points;
	};
	Values volume = defaultsOf("multiEffect");
	volume = withValues(volume, {{module(0, multi::MultiEffect::ModuleType), 1.0}});
	volume = withValues(volume, curve(0, 100.0));
	const Signal input = noise(2, 24000, 0.5);
	CHECK(runEffect("multiEffect", volume, input) == input);
	const Values silent = withValues(volume, curve(0, 0.0));
	const Signal quiet = runEffect("multiEffect", silent, input);
	CHECK(rms(quiet[0], 0, 24000) < 0.002);
	CHECK(rms(quiet[1], 0, 24000) < 0.002);

	// A curve dipping at its start is loud first and quiet later in the cycle.
	Values sweep = withValues(volume, curve(0, 0.0));
	sweep = withValues(sweep, {{module(0, multi::MultiEffect::Point1), 100.0}});
	sweep = withValues(sweep, {{parameterId("multiEffect", "Sync"), 1.0}, {parameterId("multiEffect", "Note"), 10.0}});
	const Signal shaped = runEffect("multiEffect", sweep, input, nullptr, 0);
	CHECK(rms(shaped[0], 0, 2000) > 4.0 * rms(shaped[0], 8000, 10000));

	// Pan: the curve runs from hard left to hard right.
	const Signal noiseIn = noise(2, 4800, 0.5);
	Values pan = defaultsOf("multiEffect");
	pan = withValues(pan, {{module(0, multi::MultiEffect::ModuleType), static_cast<double>(multi::MultiEffect::Pan)}});
	pan = withValues(pan, curve(0, 0.0));
	const Signal left = runEffect("multiEffect", pan, noiseIn);
	CHECK(rms(left[0], 0, 4800) > 0.05);
	CHECK(rms(left[1], 0, 4800) == 0.0);
	const Signal right = runEffect("multiEffect", withValues(pan, curve(0, 100.0)), noiseIn);
	CHECK(rms(right[0], 0, 4800) == 0.0);
	CHECK(rms(right[1], 0, 4800) > 0.05);

	// Filter: a low pass whose cutoff follows the curve.
	Values filter = defaultsOf("multiEffect");
	filter = withValues(
		filter, {{module(0, multi::MultiEffect::ModuleType), static_cast<double>(multi::MultiEffect::Filter)}});
	const Signal high = runEffect("multiEffect", withValues(filter, curve(0, 100.0)), sine(1, 24000, 4000.0, 0.5));
	const Signal low = runEffect("multiEffect", withValues(filter, curve(0, 0.0)), sine(1, 24000, 4000.0, 0.5));
	CHECK(rms(high[0], 12000, 24000) > 0.3);
	CHECK(rms(low[0], 12000, 24000) < 0.01);

	// Delay: the curve sets the time, 10 ms at its lowest.
	Signal impulse{std::vector<float>(2048, 0.0f), std::vector<float>(2048, 0.0f)};
	impulse[0][0] = 1.0f;
	impulse[1][0] = 1.0f;
	Values delay = defaultsOf("multiEffect");
	delay = withValues(
		delay, {{module(0, multi::MultiEffect::ModuleType), static_cast<double>(multi::MultiEffect::Delay)}});
	delay = withValues(delay, curve(0, 0.0));
	const Signal echoed = runEffect("multiEffect", delay, impulse);
	double peak = 0.0;
	size_t peakAt = 0;
	for (size_t i = 0; i < echoed[0].size(); ++i)
		if (std::abs(echoed[0][i]) > peak)
		{
			peak = std::abs(echoed[0][i]);
			peakAt = i;
		}
	CHECK(peak > 0.5);
	CHECK(peakAt == 480);
}

TEST_CASE("the multi-effect's compressor, reverb and flanger modules follow their curves", "[unit]")
{
	const auto module = [](int slot, multi::MultiEffect::ModuleParameter parameter)
	{ return multi::MultiEffect::parameterId(slot, parameter); };
	const auto setCurve = [&](Values values, int slot, double value)
	{
		for (int point = 0; point < multi::MultiEffect::g_curvePoints; ++point)
			values = withValues(values,
				{{module(slot, static_cast<multi::MultiEffect::ModuleParameter>(multi::MultiEffect::Point1 + point)),
					value}});
		return values;
	};
	Values compressor = defaultsOf("multiEffect");
	compressor = withValues(compressor,
		{{module(0, multi::MultiEffect::ModuleType), static_cast<double>(multi::MultiEffect::Compressor)},
			{module(0, multi::MultiEffect::CompressorThreshold), -20.0},
			{module(0, multi::MultiEffect::CompressorRatio), 4.0},
			{module(0, multi::MultiEffect::CompressorAttack), 0.1}});
	compressor = setCurve(compressor, 0, 100.0);
	const Signal tone = sine(2, 24000, 1000.0, 0.5);
	const Signal compressed = runEffect("multiEffect", compressor, tone);
	const Signal uncompressed = runEffect("multiEffect", setCurve(compressor, 0, 0.0), tone);
	const double open = rms(uncompressed[0], 12000, 24000);
	CHECK(rms(compressed[0], 12000, 24000) < 0.25 * open);

	Values reverb = defaultsOf("multiEffect");
	reverb = withValues(reverb,
		{{module(0, multi::MultiEffect::ModuleType), static_cast<double>(multi::MultiEffect::Reverb)},
			{module(0, multi::MultiEffect::ReverbDecay), 1.0}});
	reverb = setCurve(reverb, 0, 100.0);
	Signal burst = noise(2, 24000, 0.5);
	for (std::vector<float>& channel : burst)
		std::fill(channel.begin() + 2000, channel.end(), 0.0f);
	const Signal wet = runEffect("multiEffect", reverb, burst);
	CHECK(rms(wet[0], 4000, 16000) > 0.001);
	const Signal dryReverb = runEffect("multiEffect", setCurve(reverb, 0, 0.0), burst);
	CHECK(rms(dryReverb[0], 4000, 16000) == 0.0);

	Values flanger = defaultsOf("multiEffect");
	flanger = withValues(flanger,
		{{module(0, multi::MultiEffect::ModuleType), static_cast<double>(multi::MultiEffect::Flanger)},
			{module(0, multi::MultiEffect::FlangerFeedback), 80.0}});
	const Signal swept = runEffect("multiEffect", flanger, tone);
	CHECK(maxDifference(swept, tone, 5000) > 0.01);
	CHECK(std::all_of(swept[0].begin(), swept[0].end(), [](float x) { return std::isfinite(x); }));
}

TEST_CASE("the multi-effect follows the project position when synced to the tempo", "[unit]")
{
	Values values = defaultsOf("multiEffect");
	const auto module = [](int slot, multi::MultiEffect::ModuleParameter parameter)
	{ return multi::MultiEffect::parameterId(slot, parameter); };
	values = withValues(values,
		{{module(0, multi::MultiEffect::ModuleType), static_cast<double>(multi::MultiEffect::Volume)},
			{module(0, multi::MultiEffect::Point1), 100.0}, {parameterId("multiEffect", "Sync"), 1.0},
			{parameterId("multiEffect", "Note"), 10.0}});
	const Signal input = noise(2, 24000, 0.25);
	const Signal atZero = runEffect("multiEffect", values, input, nullptr, 0);
	const Signal atCycle = runEffect("multiEffect", values, input, nullptr, 24000);
	const Signal atHalf = runEffect("multiEffect", values, input, nullptr, 12000);
	CHECK(atZero == atCycle);
	CHECK(maxDifference(atZero, atHalf) > 0.01);
}

TEST_CASE("the multi-effect's side-chain adds to the curve and triggers one cycle", "[unit]")
{
	const auto module = [](int slot, multi::MultiEffect::ModuleParameter parameter)
	{ return multi::MultiEffect::parameterId(slot, parameter); };
	Values continuous = defaultsOf("multiEffect");
	continuous = withValues(continuous,
		{{module(0, multi::MultiEffect::ModuleType), static_cast<double>(multi::MultiEffect::Volume)},
			{parameterId("multiEffect", "Trigger"), 1.0}, {parameterId("multiEffect", "Side-chain mode"), 0.0},
			{parameterId("multiEffect", "Attack"), 1.0}});
	for (int point = 0; point < multi::MultiEffect::g_curvePoints; ++point)
		continuous = withValues(continuous,
			{{module(0, static_cast<multi::MultiEffect::ModuleParameter>(multi::MultiEffect::Point1 + point)), 0.0}});
	const Signal input = noise(2, 24000, 0.25);
	const Signal side = constant(2, 24000, 0.8f);
	const Signal keyed = runEffect("multiEffect", continuous, input, &side);
	const Signal unkeyed = runEffect("multiEffect", continuous, input);
	CHECK(rms(keyed[0], 12000, 24000) > 10.0 * rms(unkeyed[0], 12000, 24000));

	Values oneCycle = defaultsOf("multiEffect");
	oneCycle = withValues(oneCycle,
		{{module(0, multi::MultiEffect::ModuleType), static_cast<double>(multi::MultiEffect::Volume)},
			{module(0, multi::MultiEffect::Point1), 100.0}, {parameterId("multiEffect", "Trigger"), 1.0},
			{parameterId("multiEffect", "Side-chain mode"), 1.0}, {parameterId("multiEffect", "Threshold"), -30.0},
			{parameterId("multiEffect", "Sync"), 1.0}, {parameterId("multiEffect", "Note"), 10.0}});
	const Signal longInput = noise(2, 36000, 0.25);
	Signal burst = constant(2, 36000, 0.0f);
	for (std::vector<float>& channel : burst)
		std::fill(channel.begin(), channel.begin() + 2000, 0.8f);
	const Signal triggered = runEffect("multiEffect", oneCycle, longInput, &burst);
	const Signal silentChain = constant(2, 36000, 0.0f);
	const Signal idle = runEffect("multiEffect", oneCycle, longInput, &silentChain);
	CHECK(rms(triggered[0], 28000, 36000) < 0.1 * rms(idle[0], 28000, 36000));
	CHECK(rms(idle[0], 28000, 36000) > 0.05);
}

TEST_CASE("the multi-effect triggers one cycle in the middle of a block without clicks", "[unit]")
{
	const auto module = [](int slot, multi::MultiEffect::ModuleParameter parameter)
	{ return multi::MultiEffect::parameterId(slot, parameter); };
	Values values = defaultsOf("multiEffect");
	values = withValues(values,
		{{module(0, multi::MultiEffect::ModuleType), static_cast<double>(multi::MultiEffect::Volume)},
			{module(0, multi::MultiEffect::Smooth), 20.0}, {module(0, multi::MultiEffect::Point1), 100.0},
			{parameterId("multiEffect", "Trigger"), 1.0}, {parameterId("multiEffect", "Side-chain mode"), 1.0},
			{parameterId("multiEffect", "Threshold"), -30.0}});
	const Signal input = sine(2, 24000, 200.0, 0.5);
	Signal burst = constant(2, 24000, 0.0f);
	for (std::vector<float>& channel : burst)
		std::fill(channel.begin() + 5000, channel.begin() + 6000, 0.8f);
	const Signal output = runEffect("multiEffect", values, input, &burst);
	CHECK(maxStep(output, 4000) < 0.06);
}

TEST_CASE("the multi-effect stays finite and bounded at the ends of its module parameters", "[unit]")
{
	const auto module = [](int slot, multi::MultiEffect::ModuleParameter parameter)
	{ return multi::MultiEffect::parameterId(slot, parameter); };
	const std::array<multi::MultiEffect::ModuleTypeId, 8> types = {multi::MultiEffect::Volume, multi::MultiEffect::Pan,
		multi::MultiEffect::Filter, multi::MultiEffect::Chorus, multi::MultiEffect::Flanger,
		multi::MultiEffect::Compressor, multi::MultiEffect::Reverb, multi::MultiEffect::Delay};
	for (const multi::MultiEffect::ModuleTypeId type : types)
		for (const double level : {0.0, 100.0})
		{
			const double rate = level == 0.0 ? 44100.0 : 96000.0;
			Values values = defaultsOf("multiEffect");
			values = withValues(values,
				{{module(0, multi::MultiEffect::ModuleType), static_cast<double>(type)},
					{module(0, multi::MultiEffect::ModuleMix), 100.0}, {module(0, multi::MultiEffect::Target), 1.0},
					{module(0, multi::MultiEffect::FlangerFeedback), 90.0},
					{module(0, multi::MultiEffect::CompressorRatio), 20.0},
					{module(0, multi::MultiEffect::CompressorMakeup), 24.0},
					{module(0, multi::MultiEffect::ReverbDecay), 10.0},
					{module(0, multi::MultiEffect::ReverbSize), 100.0}});
			for (int point = 0; point < multi::MultiEffect::g_curvePoints; ++point)
				values = withValues(values,
					{{module(0, static_cast<multi::MultiEffect::ModuleParameter>(multi::MultiEffect::Point1 + point)),
						level}});
			const auto frames = static_cast<size_t>(0.25 * rate);
			const Signal input = noise(2, frames, 0.5, 7);
			const std::shared_ptr<Processor> processor = createBuiltin("multiEffect");
			Runner runner(*processor, 120.0, g_block, rate);
			runner.set(values);
			const Signal output = runner.run(input);
			INFO("type " << static_cast<int>(type) << ", level " << level);
			for (const std::vector<float>& channel : output)
			{
				CHECK(std::all_of(channel.begin(), channel.end(), [](float x) { return std::isfinite(x); }));
				double peak = 0.0;
				for (const float sample : channel)
					peak = std::max(peak, static_cast<double>(std::abs(sample)));
				CHECK(peak < 16.0);
			}
		}
}

TEST_CASE("the multi-effect with a side-chain trigger sounds as its golden file", "[unit][golden]")
{
	const Signal sideChain = sine(2, 24000, 2.0, 0.5);
	const Values values = presetValues("multiEffect", "Side-chain duck");
	checkGolden(
		"modulation-multiEffect-sidechain", runEffect("multiEffect", values, noise(2, 24000, 0.25), &sideChain));
}

TEST_CASE("the modulation effects sound as their golden files", "[unit][golden]")
{
	for (const char* id : modulationIds())
		checkGolden(std::string("modulation-") + id, presetSignal(id));
}

TEST_CASE("the modulation effects synced to the tempo sound as their golden files", "[unit][golden]")
{
	for (const char* id : syncedIds())
		checkGolden(std::string("modulation-") + id + "-sync",
			presetSignal(id, {{parameterId(id, "Sync"), 1.0}, {parameterId(id, "Note"), 7.0}}, 12345));
}

TEST_CASE("the modulation effects with a side-chain signal sound as their golden files", "[unit][golden]")
{
	const Signal sideChain = sine(2, 24000, 2.0, 0.5);
	for (const char* id : sideChainIds())
	{
		const Values values = presetValues(id, firstProgram(id));
		checkGolden(
			std::string("modulation-") + id + "-sidechain", runEffect(id, values, noise(2, 24000, 0.25), &sideChain));
	}
}

TEST_CASE("the modulation effects render the same with any number of processing threads", "[integration]")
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
		for (const char* id : modulationIds())
		{
			const std::string plugin = std::string("builtin:") + id;
			const Json channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id");
			run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
			slots.push_back(
				run(client, "plugin.insert", {{"channel", channel}, {"plugin", plugin}}).at("slot").at("id"));
			gnubase::test::waitForPlugin(client, slots.back());
		}
		for (const Json& slot : slots)
			loadPreset(client, slot, factoryPresets(client, slot).at(0));
		run(client, "audio.render", {{"frames", 48000}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 48000}}).at("samples");
	};
	const Json single = render(1);
	CHECK(single == render(4));
	CHECK(single.back().get<double>() != 0.0);
}

TEST_CASE("the modulation effects are inserted, loaded from presets and saved with the project", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});

	struct Inserted
	{
		Json channel;
		Json slot;
		uint32_t parameter = 0;
		double value = 0.0;
	};
	std::vector<Inserted> inserted;
	for (const char* id : modulationIds())
	{
		INFO(id);
		const Json channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id");
		const Json slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", std::string("builtin:") + id}})
							  .at("slot")
							  .at("id");
		gnubase::test::waitForPlugin(client, slot);
		const Json presets = factoryPresets(client, slot);
		REQUIRE(presets.size() == programsOf(id).size());
		loadPreset(client, slot, presets.at(0));
		const ParameterInfo& parameter = findBuiltin(id)->parameters.front();
		const auto target = Json{{"type", "plugin"}, {"slot", slot}, {"parameter", parameter.id}};
		run(client, "parameter.set", {{"channel", channel}, {"target", target}, {"value", parameter.maximum}});
		const double read = run(client, "parameter.get", {{"channel", channel}, {"target", target}})
								.at("parameter")
								.at("value")
								.get<double>();
		CHECK(read == parameter.maximum);
		inserted.push_back({channel, slot, parameter.id, parameter.maximum});
	}

	const std::string file = (dir.path() / "modulation.dawproject").u8string();
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	for (const Inserted& each : inserted)
	{
		gnubase::test::waitForPlugin(client, each.slot);
		const auto target = Json{{"type", "plugin"}, {"slot", each.slot}, {"parameter", each.parameter}};
		CHECK(run(client, "parameter.get", {{"channel", each.channel}, {"target", target}})
				  .at("parameter")
				  .at("value")
				  .get<double>() == each.value);
	}
}
