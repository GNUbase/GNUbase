// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/dsp/dsp.h"
#include "engine/engine.h"
#include "engine/graph/events.h"
#include "engine/graph/processor.h"
#include "engine/processors/builtin.h"
#include "engine/processors/builtinplugin.h"
#include "engine/processors/filters.h"
#include "engine/time/tempomap.h"
#include "platform/audio/device.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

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

// The filter effects (#3361): auto filter, dual filter, morph filter, step filter, wah and steep low-pass.
using namespace gnubase::engine;
using namespace gnubase::engine::graph;
using namespace gnubase::engine::processors;
using namespace gnubase::engine::processors::filters;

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

	uint32_t parameterId(const std::string& id, const std::string& name)
	{
		const BuiltinInfo* info = findBuiltin(id);
		REQUIRE(info != nullptr);
		for (const ParameterInfo& each : info->parameters)
			if (each.name == name)
				return each.id;
		throw std::runtime_error("no parameter " + name + " in " + id);
	}

	const std::array<const char*, 6>& filterIds()
	{
		static const std::array<const char*, 6> ids = {
			"autoFilter", "dualFilter", "morphFilter", "steepLowPass", "stepFilter", "wah"};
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

	double rmsAt(const char* id, const Values& values, double frequency)
	{
		const Signal output = runEffect(id, values, sine(1, 24000, frequency, 0.5));
		return rms(output[0], 12000, 24000);
	}
}

TEST_CASE("the filter effects with no effect on the signal pass it unchanged", "[unit]")
{
	const Signal input = noise(2, 8192, 0.5);
	CHECK(runEffect("autoFilter", withValues(defaultsOf("autoFilter"), {{AutoFilter::Mix, 0.0}}), input) == input);
	CHECK(runEffect("stepFilter", withValues(defaultsOf("stepFilter"), {{StepFilter::Mix, 0.0}}), input) == input);
}

TEST_CASE("every preset of the filter effects sets parameters in their ranges and to a step", "[unit]")
{
	for (const char* id : filterIds())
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

TEST_CASE("every filter effect changes the sound deterministically", "[unit]")
{
	const Signal input = noise(2, 4096, 0.5);
	for (const char* id : filterIds())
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

TEST_CASE("the auto filter filters by type, resonance and manual frequency", "[unit]")
{
	const Values manual = {{AutoFilter::FilterType, 0.0}, {AutoFilter::Mode, 1.0}, {AutoFilter::Frequency, 500.0},
		{AutoFilter::Resonance, 0.0}, {AutoFilter::Mix, 100.0}, {AutoFilter::Output, 0.0}, {AutoFilter::Attack, 5.0},
		{AutoFilter::Release, 200.0}, {AutoFilter::Gate, 0.0}, {AutoFilter::Range, 7.0}};
	CHECK(rmsAt("autoFilter", manual, 100.0) > 3.0 * rmsAt("autoFilter", manual, 4000.0));
	CHECK(rmsAt("autoFilter", manual, 100.0) > 0.15);
	const Values high = withValues(manual, {{AutoFilter::FilterType, 2.0}});
	CHECK(rmsAt("autoFilter", high, 4000.0) > 3.0 * rmsAt("autoFilter", high, 100.0));
	const Values band = withValues(
		manual, {{AutoFilter::FilterType, 1.0}, {AutoFilter::Frequency, 1000.0}, {AutoFilter::Resonance, 50.0}});
	CHECK(rmsAt("autoFilter", band, 1000.0) > 2.0 * rmsAt("autoFilter", band, 100.0));
	CHECK(rmsAt("autoFilter", band, 1000.0) > 2.0 * rmsAt("autoFilter", band, 8000.0));

	const Values resonantBase = withValues(manual, {{AutoFilter::Frequency, 1000.0}, {AutoFilter::Resonance, 0.0}});
	const Values resonantHigh = withValues(resonantBase, {{AutoFilter::Resonance, 90.0}});
	CHECK(rmsAt("autoFilter", resonantHigh, 1000.0) > 2.0 * rmsAt("autoFilter", resonantBase, 1000.0));

	const double plain = rmsAt("autoFilter", manual, 200.0);
	const double quieter = rmsAt("autoFilter", withValues(manual, {{AutoFilter::Output, -6.0}}), 200.0);
	CHECK(quieter > 0.45 * plain);
	CHECK(quieter < 0.55 * plain);
	const Values mixed = withValues(manual, {{AutoFilter::Mix, 50.0}});
	CHECK(runEffect("autoFilter", mixed, noise(2, 4096, 0.5)) != runEffect("autoFilter", manual, noise(2, 4096, 0.5)));
}

TEST_CASE("the auto filter's envelope opens the filter and its side-chain drives it", "[unit]")
{
	const Signal main = sine(1, 48000, 4000.0, 0.05);
	const Signal quiet = constant(1, 48000, 0.0f);
	const Signal loud = constant(1, 48000, 0.9f);
	const Values values = {{AutoFilter::FilterType, 0.0}, {AutoFilter::Mode, 0.0}, {AutoFilter::Range, 7.0},
		{AutoFilter::Resonance, 0.0}, {AutoFilter::Mix, 100.0}, {AutoFilter::Output, 0.0}, {AutoFilter::Attack, 1.0},
		{AutoFilter::Release, 50.0}, {AutoFilter::Gate, 0.0}};
	const Signal dark = runEffect("autoFilter", values, main, &quiet);
	const Signal bright = runEffect("autoFilter", values, main, &loud);
	CHECK(rms(bright[0], 24000, 48000) > 5.0 * rms(dark[0], 24000, 48000));

	const Values manual = withValues(values, {{AutoFilter::Mode, 1.0}, {AutoFilter::Frequency, 4000.0}});
	CHECK(maxDifference(runEffect("autoFilter", manual, main, &quiet), runEffect("autoFilter", manual, main, &loud)) ==
		0.0);

	const Signal slow = runEffect("autoFilter", withValues(values, {{AutoFilter::Attack, 200.0}}), main, &loud);
	CHECK(rms(bright[0], 500, 2400) > 1.5 * rms(slow[0], 500, 2400));

	const auto release = [&](double milliseconds)
	{
		const std::shared_ptr<Processor> processor = createBuiltin("autoFilter");
		Runner runner(*processor);
		runner.set(withValues(values, {{AutoFilter::Release, milliseconds}}));
		runner.play(0);
		runner.sideChain(constant(1, 48000, 0.9f));
		runner.removeSideChainAt(24000);
		return runner.run(main);
	};
	const Signal fastRelease = release(10.0);
	const Signal slowRelease = release(500.0);
	CHECK(rms(slowRelease[0], 25000, 35000) > 2.0 * rms(fastRelease[0], 25000, 35000));
}

TEST_CASE("the auto filter's gate mutes the output below its threshold", "[unit]")
{
	const Values values = {{AutoFilter::FilterType, 0.0}, {AutoFilter::Mode, 1.0}, {AutoFilter::Frequency, 500.0},
		{AutoFilter::Resonance, 0.0}, {AutoFilter::Mix, 100.0}, {AutoFilter::Output, 0.0}, {AutoFilter::Attack, 5.0},
		{AutoFilter::Release, 10.0}, {AutoFilter::Gate, 1.0}, {AutoFilter::Range, 7.0}};
	const Signal quiet = sine(1, 24000, 500.0, 0.0005);
	const Signal loud = sine(1, 24000, 500.0, 0.5);
	CHECK(rms(runEffect("autoFilter", values, quiet)[0], 12000, 24000) < 1e-5);
	CHECK(rms(runEffect("autoFilter", withValues(values, {{AutoFilter::Gate, 0.0}}), quiet)[0], 12000, 24000) > 1e-4);
	CHECK(rms(runEffect("autoFilter", values, loud)[0], 12000, 24000) > 0.05);
}

TEST_CASE("the auto filter's frequency changes without clicks", "[unit]")
{
	const Signal input = sine(1, 24000, 220.0, 0.5);
	const std::shared_ptr<Processor> processor = createBuiltin("autoFilter");
	Runner runner(*processor);
	runner.set({{AutoFilter::FilterType, 0.0}, {AutoFilter::Mode, 1.0}, {AutoFilter::Frequency, 200.0},
		{AutoFilter::Resonance, 20.0}, {AutoFilter::Mix, 100.0}, {AutoFilter::Output, 0.0}, {AutoFilter::Attack, 5.0},
		{AutoFilter::Release, 200.0}, {AutoFilter::Gate, 0.0}, {AutoFilter::Range, 7.0}});
	const Signal output = runner.run(input, {{12000, AutoFilter::Frequency, 4000.0}});
	CHECK(maxStep(output) < 0.06);
}

TEST_CASE("the dual filter is a low pass below zero and a high pass above", "[unit]")
{
	const auto render = [](double position, double resonance, double frequency)
	{ return rmsAt("dualFilter", {{DualFilter::Position, position}, {DualFilter::Resonance, resonance}}, frequency); };
	CHECK(render(-70.0, 20.0, 100.0) > 3.0 * render(-70.0, 20.0, 6000.0));
	CHECK(render(70.0, 20.0, 6000.0) > 3.0 * render(70.0, 20.0, 100.0));
	CHECK(render(-50.0, 90.0, 632.0) > 2.0 * render(-50.0, 0.0, 632.0));
}

TEST_CASE("the dual filter's position glides without clicks", "[unit]")
{
	const Signal input = sine(1, 24000, 220.0, 0.5);
	const std::shared_ptr<Processor> processor = createBuiltin("dualFilter");
	Runner runner(*processor);
	runner.set({{DualFilter::Position, -60.0}, {DualFilter::Resonance, 20.0}});
	const Signal output = runner.run(input, {{12000, DualFilter::Position, 60.0}});
	CHECK(maxStep(output) < 0.06);
}

TEST_CASE("the morph filter blends filter A into filter B", "[unit]")
{
	// Filter A low pass 24 dB/oct, Filter B high pass 24 dB/oct.
	const auto at = [](double a, double b, double morph, double resonance, double cutoff, double test)
	{
		const Values values = {{MorphFilter::FilterA, a}, {MorphFilter::FilterB, b},
			{MorphFilter::Resonance, resonance}, {MorphFilter::Frequency, cutoff}, {MorphFilter::Morph, morph}};
		const Signal output = runEffect("morphFilter", values, sine(1, 24000, test, 0.5));
		return rms(output[0], 12000, 24000);
	};
	CHECK(at(3.0, 3.0, 0.0, 20.0, 1000.0, 100.0) > 3.0 * at(3.0, 3.0, 0.0, 20.0, 1000.0, 6000.0));
	CHECK(at(3.0, 3.0, 100.0, 20.0, 1000.0, 6000.0) > 3.0 * at(3.0, 3.0, 100.0, 20.0, 1000.0, 100.0));
	const double low = at(3.0, 3.0, 0.0, 20.0, 1000.0, 300.0);
	const double middle = at(3.0, 3.0, 50.0, 20.0, 1000.0, 300.0);
	const double high = at(3.0, 3.0, 100.0, 20.0, 1000.0, 300.0);
	CHECK(low != middle);
	CHECK(middle != high);
	// Filter A band pass 12 dB/oct, Filter B band reject 12 dB/oct.
	CHECK(at(4.0, 4.0, 0.0, 20.0, 1000.0, 1000.0) > 2.0 * at(4.0, 4.0, 0.0, 20.0, 1000.0, 100.0));
	CHECK(at(4.0, 4.0, 100.0, 20.0, 1000.0, 100.0) > 2.0 * at(4.0, 4.0, 100.0, 20.0, 1000.0, 1000.0));
	// A steeper low pass cuts more.
	CHECK(at(0.0, 3.0, 0.0, 20.0, 1000.0, 4000.0) > 2.0 * at(3.0, 3.0, 0.0, 20.0, 1000.0, 4000.0));
	// The resonance factor raises the peak.
	CHECK(at(3.0, 3.0, 0.0, 90.0, 1000.0, 1000.0) > 2.0 * at(3.0, 3.0, 0.0, 0.0, 1000.0, 1000.0));
}

TEST_CASE("the morph filter's frequency and morph change without clicks", "[unit]")
{
	const Signal input = sine(1, 24000, 220.0, 0.5);
	const std::shared_ptr<Processor> processor = createBuiltin("morphFilter");
	Runner runner(*processor);
	runner.set({{MorphFilter::FilterA, 3.0}, {MorphFilter::FilterB, 3.0}, {MorphFilter::Resonance, 20.0},
		{MorphFilter::Frequency, 400.0}, {MorphFilter::Morph, 0.0}});
	const Signal output =
		runner.run(input, {{12000, MorphFilter::Frequency, 4000.0}, {16000, MorphFilter::Morph, 100.0}});
	CHECK(maxStep(output) < 0.06);
}

TEST_CASE("the wah sweeps its band pass with the pedal, width and gain", "[unit]")
{
	const Values low = {{Wah::Pedal, 0.0}, {Wah::FreqLow, 300.0}, {Wah::FreqHigh, 3000.0}, {Wah::WidthLow, 50.0},
		{Wah::WidthHigh, 50.0}, {Wah::GainLow, 0.0}, {Wah::GainHigh, 0.0}, {Wah::Slope, 1.0}};
	CHECK(rmsAt("wah", low, 300.0) > 2.0 * rmsAt("wah", low, 3000.0));
	const Values high = withValues(low, {{Wah::Pedal, 100.0}});
	CHECK(rmsAt("wah", high, 3000.0) > 2.0 * rmsAt("wah", high, 300.0));
	CHECK(rmsAt("wah", withValues(low, {{Wah::GainLow, -12.0}}), 300.0) < 0.35 * rmsAt("wah", low, 300.0));
	const Values narrow = withValues(low, {{Wah::WidthLow, 90.0}});
	const Values wide = withValues(low, {{Wah::WidthLow, 10.0}});
	CHECK(rmsAt("wah", narrow, 4000.0) < rmsAt("wah", wide, 4000.0));
	const Values six = withValues(high, {{Wah::Slope, 0.0}});
	CHECK(rmsAt("wah", six, 300.0) > 1.5 * rmsAt("wah", high, 300.0));
}

TEST_CASE("the wah's side-chain moves the pedal", "[unit]")
{
	const Signal input = sine(1, 48000, 300.0, 0.5);
	const Values values = {{Wah::Pedal, 0.0}, {Wah::FreqLow, 300.0}, {Wah::FreqHigh, 3000.0}, {Wah::WidthLow, 50.0},
		{Wah::WidthHigh, 50.0}, {Wah::GainLow, 0.0}, {Wah::GainHigh, 0.0}, {Wah::Slope, 1.0}};
	const Signal quiet = constant(1, 48000, 0.0f);
	const Signal loud = constant(1, 48000, 0.9f);
	const Signal plain = runEffect("wah", values, input);
	CHECK(maxDifference(plain, runEffect("wah", values, input, &quiet)) < 1e-5);
	const Signal driven = runEffect("wah", values, input, &loud);
	CHECK(rms(driven[0], 24000, 48000) < 0.5 * rms(plain[0], 24000, 48000));
	const std::shared_ptr<Processor> processor = createBuiltin("wah");
	Runner runner(*processor);
	runner.set(values);
	runner.play(0);
	runner.sideChain(constant(1, 48000, 0.9f));
	runner.removeSideChainAt(12288);
	CHECK(maxStep(runner.run(input)) < 0.06);
}

TEST_CASE("the wah's pedal changes without clicks", "[unit]")
{
	const Signal input = sine(1, 24000, 220.0, 0.5);
	const std::shared_ptr<Processor> processor = createBuiltin("wah");
	Runner runner(*processor);
	runner.set({{Wah::Pedal, 0.0}, {Wah::FreqLow, 300.0}, {Wah::FreqHigh, 3000.0}, {Wah::WidthLow, 50.0},
		{Wah::WidthHigh, 50.0}, {Wah::GainLow, 0.0}, {Wah::GainHigh, 0.0}, {Wah::Slope, 1.0}});
	CHECK(maxStep(runner.run(input, {{12000, Wah::Pedal, 100.0}})) < 0.06);
}

TEST_CASE("the step filter filters by type and base cutoff", "[unit]")
{
	const auto render = [](double type, double frequency)
	{
		const Values values = {{StepFilter::FilterType, type}, {StepFilter::FilterMode, 0.0}, {StepFilter::Mix, 100.0},
			{StepFilter::BaseCutoff, 500.0}, {StepFilter::CutoffRandom, 0.0}, {StepFilter::BaseResonance, 0.0},
			{StepFilter::ResonanceRandom, 0.0}, {StepFilter::Rate, 4.0}, {StepFilter::Sync, 1.0},
			{StepFilter::HardClip, 0.0}, {StepFilter::Glide, 0.0}, {StepFilter::Output, 0.0},
			{StepFilter::Pattern, 0.0}};
		const Signal output = runEffect("stepFilter", values, sine(1, 24000, frequency, 0.5), nullptr, 0);
		return rms(output[0], 12000, 24000);
	};
	CHECK(render(0.0, 100.0) > 3.0 * render(0.0, 4000.0));
	CHECK(render(2.0, 4000.0) > 3.0 * render(2.0, 100.0));
	CHECK(render(1.0, 500.0) > 2.0 * render(1.0, 100.0));
}

TEST_CASE("the step filter steps through its pattern and its eight slots", "[unit]")
{
	Values values = defaultsOf("stepFilter");
	values = withValues(values,
		{{StepFilter::FilterType, 0.0}, {StepFilter::FilterMode, 0.0}, {StepFilter::Mix, 100.0},
			{StepFilter::BaseCutoff, 500.0}, {StepFilter::CutoffRandom, 0.0}, {StepFilter::BaseResonance, 0.0},
			{StepFilter::ResonanceRandom, 0.0}, {StepFilter::Rate, 4.0}, {StepFilter::Sync, 1.0},
			{StepFilter::HardClip, 0.0}, {StepFilter::Glide, 0.0}, {StepFilter::Output, 0.0},
			{StepFilter::Pattern, 0.0}});
	for (int step = 0; step < 16; ++step)
	{
		values = withValues(values, {{StepFilter::cutoffStep(0, step), step % 2 == 0 ? 100.0 : 0.0}});
		for (int pattern = 1; pattern < 8; ++pattern)
			values = withValues(values, {{StepFilter::cutoffStep(pattern, step), 50.0}});
	}
	const Signal input = sine(1, 48000, 4000.0, 0.5);
	const Signal stepped = runEffect("stepFilter", values, input, nullptr, 0);
	double high = 0.0;
	double low = 0.0;
	// Each step is a sixteenth at 120 bpm: 6000 frames.
	for (int step = 0; step < 8; ++step)
	{
		const size_t begin = static_cast<size_t>(step * 6000) + 1500;
		const size_t end = static_cast<size_t>(step * 6000) + 5500;
		if (step % 2 == 0)
			high += rms(stepped[0], begin, end);
		else
			low += rms(stepped[0], begin, end);
	}
	CHECK(high > 10.0 * low);
	const Signal flat = runEffect("stepFilter", withValues(values, {{StepFilter::Pattern, 1.0}}), input, nullptr, 0);
	CHECK(rms(stepped[0], 0, 48000) > 1.5 * rms(flat[0], 0, 48000));
	const Signal seventh = runEffect("stepFilter",
		withValues(values, {{StepFilter::Pattern, 7.0}, {StepFilter::cutoffStep(7, 0), 100.0}}), input, nullptr, 0);
	CHECK(seventh != flat);

	const BuiltinInfo* info = findBuiltin("stepFilter");
	REQUIRE(info != nullptr);
	double flatDefault = -1.0;
	for (const ParameterInfo& each : info->parameters)
	{
		const bool stepParameter = (each.id >= StepFilter::g_cutoffStepBase && each.id < StepFilter::g_parameterCount);
		if (!stepParameter)
			continue;
		if (flatDefault < 0.0)
			flatDefault = each.defaultValue;
		INFO(each.name);
		CHECK(each.defaultValue == flatDefault);
	}
	CHECK(flatDefault == 50.0);
}

TEST_CASE("the step filter follows the tempo when synced and its free rate when not", "[unit]")
{
	Values values = defaultsOf("stepFilter");
	values = withValues(values,
		{{StepFilter::FilterType, 0.0}, {StepFilter::FilterMode, 0.0}, {StepFilter::Mix, 100.0},
			{StepFilter::BaseCutoff, 500.0}, {StepFilter::CutoffRandom, 0.0}, {StepFilter::BaseResonance, 0.0},
			{StepFilter::ResonanceRandom, 0.0}, {StepFilter::Rate, 4.0}, {StepFilter::Sync, 1.0},
			{StepFilter::HardClip, 0.0}, {StepFilter::Glide, 0.0}, {StepFilter::Output, 0.0},
			{StepFilter::Pattern, 0.0}});
	for (int step = 0; step < 16; ++step)
		values = withValues(values, {{StepFilter::cutoffStep(0, step), step % 2 == 0 ? 100.0 : 0.0}});
	const Signal input = sine(1, 24000, 4000.0, 0.5);
	const Signal fromStart = runEffect("stepFilter", values, input, nullptr, 0);
	const Signal fromSecond = runEffect("stepFilter", values, input, nullptr, 6000);
	CHECK(rms(fromStart[0], 1500, 5500) > 5.0 * rms(fromSecond[0], 1500, 5500));

	// Sync off: a free rate in Hz and the step comes from the project position.
	const Values freeRunning = withValues(values, {{StepFilter::Sync, 0.0}, {StepFilter::RateHz, 10.0}});
	const Signal moving = runEffect("stepFilter", freeRunning, sine(1, 48000, 4000.0, 0.5), nullptr, 0);
	double high = 0.0;
	double low = 0.0;
	// At 10 Hz each step lasts 4800 frames.
	for (int step = 0; step < 8; ++step)
	{
		const size_t begin = static_cast<size_t>(step * 4800) + 1400;
		const size_t end = static_cast<size_t>(step * 4800) + 4400;
		if (step % 2 == 0)
			high += rms(moving[0], begin, end);
		else
			low += rms(moving[0], begin, end);
	}
	CHECK(high > 5.0 * low);

	// The same project position gives the same step, wherever playback started.
	const Values slow = withValues(values,
		{{StepFilter::Sync, 0.0}, {StepFilter::RateHz, 1.0}, {StepFilter::cutoffStep(0, 0), 100.0},
			{StepFilter::cutoffStep(0, 1), 0.0}});
	const size_t start = 30000;
	const size_t frames = 1000;
	const Signal tone = sine(1, frames, 4000.0, 0.5);
	const auto renderAt = [&slow](int64_t position, const std::vector<float>& samples)
	{
		const std::shared_ptr<Processor> processor = createBuiltin("stepFilter");
		Runner runner(*processor);
		runner.set(slow);
		runner.play(position);
		return runner.run({samples});
	};
	Signal padded = constant(1, start + frames, 0.0f);
	std::copy(tone[0].begin(), tone[0].end(), padded[0].begin() + static_cast<ptrdiff_t>(start));
	const Signal fromZero = renderAt(0, padded[0]);
	const Signal fromPosition = renderAt(static_cast<int64_t>(start), tone[0]);
	double difference = 0.0;
	for (size_t i = 0; i < frames; ++i)
		difference = std::max(difference, static_cast<double>(std::abs(fromPosition[0][i] - fromZero[0][start + i])));
	CHECK(difference < 1e-5);

	const gnubase::time::TempoMap map(120.0);
	const auto render = [&](bool withMap)
	{
		const std::shared_ptr<Processor> processor = createBuiltin("stepFilter");
		Runner runner(*processor, 120.0, g_block);
		runner.set(values);
		if (withMap)
			runner.setTempoMap(map);
		runner.play(0);
		return runner.run(input);
	};
	CHECK(maxDifference(render(true), render(false)) < 1e-5);
}

TEST_CASE("the step filter's random deviation, glide, hard clip and output shape the sound", "[unit]")
{
	Values base = defaultsOf("stepFilter");
	base = withValues(base,
		{{StepFilter::FilterType, 0.0}, {StepFilter::FilterMode, 0.0}, {StepFilter::Mix, 100.0},
			{StepFilter::BaseCutoff, 500.0}, {StepFilter::CutoffRandom, 0.0}, {StepFilter::BaseResonance, 0.0},
			{StepFilter::ResonanceRandom, 0.0}, {StepFilter::Rate, 4.0}, {StepFilter::Sync, 1.0},
			{StepFilter::HardClip, 0.0}, {StepFilter::Glide, 0.0}, {StepFilter::Output, 0.0},
			{StepFilter::Pattern, 0.0}});
	for (int step = 0; step < 16; ++step)
		base = withValues(base, {{StepFilter::cutoffStep(0, step), step % 2 == 0 ? 100.0 : 0.0}});

	const Signal noiseInput = noise(1, 24000, 0.3);
	const Signal steady = runEffect("stepFilter", base, noiseInput, nullptr, 0);
	const Values random = withValues(base, {{StepFilter::CutoffRandom, 100.0}, {StepFilter::ResonanceRandom, 100.0}});
	const Signal varied = runEffect("stepFilter", random, noiseInput, nullptr, 0);
	CHECK(varied != steady);
	CHECK(runEffect("stepFilter", random, noiseInput, nullptr, 0) == varied);

	const Signal tone = sine(1, 24000, 1000.0, 0.5);
	const Signal abrupt = runEffect("stepFilter", base, tone, nullptr, 0);
	const Signal glided = runEffect("stepFilter", withValues(base, {{StepFilter::Glide, 100.0}}), tone, nullptr, 0);
	CHECK(glided != abrupt);
	// After a high step falls to a low one, glide keeps the cutoff open longer than the abrupt change.
	CHECK(rms(glided[0], 6500, 9000) > 2.0 * rms(abrupt[0], 6500, 9000));

	const Signal plain = runEffect("stepFilter", withValues(base, {{StepFilter::Pattern, 1.0}}), tone, nullptr, 0);
	const Signal classic = runEffect("stepFilter",
		withValues(base, {{StepFilter::Pattern, 1.0}, {StepFilter::FilterMode, 0.0}, {StepFilter::HardClip, 100.0}}),
		tone, nullptr, 0);
	CHECK(plain == classic);
	const Signal modernOff = runEffect("stepFilter",
		withValues(base, {{StepFilter::Pattern, 1.0}, {StepFilter::FilterMode, 1.0}, {StepFilter::HardClip, 0.0}}),
		tone, nullptr, 0);
	const Signal modernOn = runEffect("stepFilter",
		withValues(base, {{StepFilter::Pattern, 1.0}, {StepFilter::FilterMode, 1.0}, {StepFilter::HardClip, 100.0}}),
		tone, nullptr, 0);
	CHECK(modernOn != modernOff);
	const double full =
		rms(runEffect("stepFilter", withValues(base, {{StepFilter::Pattern, 1.0}}), tone, nullptr, 0)[0], 12000, 24000);
	const double quieter =
		rms(runEffect("stepFilter", withValues(base, {{StepFilter::Pattern, 1.0}, {StepFilter::Output, -6.0}}), tone,
				nullptr, 0)[0],
			12000, 24000);
	CHECK(quieter > 0.45 * full);
	CHECK(quieter < 0.55 * full);
}

TEST_CASE("the filter effects' parameter changes do not click", "[unit]")
{
	const Signal input = sine(1, 24000, 220.0, 0.5);
	const auto checkChange = [&](const char* id, const Values& values, const Change& change)
	{
		INFO(id);
		const std::shared_ptr<Processor> processor = createBuiltin(id);
		Runner runner(*processor);
		runner.set(values);
		runner.play(0);
		CHECK(maxStep(runner.run(input, {change})) < 0.06);
	};
	checkChange("morphFilter",
		{{MorphFilter::FilterA, 3.0}, {MorphFilter::FilterB, 3.0}, {MorphFilter::Resonance, 20.0},
			{MorphFilter::Frequency, 500.0}, {MorphFilter::Morph, 0.0}},
		{12000, MorphFilter::Frequency, 2000.0});
	Values stepping = withValues(defaultsOf("stepFilter"),
		{{StepFilter::BaseCutoff, 500.0}, {StepFilter::BaseResonance, 20.0}, {StepFilter::Glide, 100.0},
			{StepFilter::Sync, 1.0}, {StepFilter::Rate, 4.0}, {StepFilter::FilterType, 0.0}});
	for (int step = 0; step < 16; ++step)
		stepping = withValues(stepping, {{StepFilter::cutoffStep(3, step), 90.0}});
	checkChange("stepFilter", stepping, {12000, StepFilter::Pattern, 3.0});
}

TEST_CASE("the dual filter at position zero leaves the input unchanged at any resonance", "[unit]")
{
	const Signal input = noise(2, 4096, 0.5);
	for (const double resonance : {0.0, 50.0, 100.0})
	{
		INFO(resonance);
		const Signal output =
			runEffect("dualFilter", {{DualFilter::Position, 0.0}, {DualFilter::Resonance, resonance}}, input);
		CHECK(maxDifference(output, input) == 0.0);
	}
}

TEST_CASE("the wah's slopes fall by their steepness and its peak stays at unity", "[unit]")
{
	const auto render = [](double slope, double width, double frequency, double peak)
	{
		const Values values = {{Wah::Pedal, 0.0}, {Wah::FreqLow, peak}, {Wah::FreqHigh, peak}, {Wah::WidthLow, width},
			{Wah::WidthHigh, width}, {Wah::GainLow, 0.0}, {Wah::GainHigh, 0.0}, {Wah::Slope, slope}};
		return runEffect("wah", values, sine(1, 24000, frequency, 0.5));
	};
	const auto level = [&render](double slope, double width, double frequency, double peak)
	{
		const Signal output = render(slope, width, frequency, peak);
		return rms(output[0], 12000, 24000);
	};
	const double inputLevel = 0.5 / std::sqrt(2.0);
	for (const double slope : {0.0, 1.0})
		for (const double width : {0.0, 25.0, 50.0, 75.0, 100.0})
		{
			INFO("slope " << slope << ", width " << width);
			CHECK(std::abs(level(slope, width, 500.0, 500.0) - inputLevel) < 0.02 * inputLevel);
		}
	const auto fall = [&level](double slope, double peak, double low, double high)
	{ return std::abs(dsp::gainToDb(level(slope, 50.0, low, peak) / level(slope, 50.0, high, peak))); };
	for (const double slope : {0.0, 1.0})
	{
		const double expected = slope == 0.0 ? 6.0 : 12.0;
		INFO("slope " << slope);
		CHECK(std::abs(fall(slope, 250.0, 2000.0, 4000.0) - expected) < 1.0);
		CHECK(std::abs(fall(slope, 8000.0, 500.0, 1000.0) - expected) < 1.0);
	}
}

TEST_CASE("the auto filter and the wah link their channels", "[unit]")
{
	const Values autoValues = {{AutoFilter::FilterType, 0.0}, {AutoFilter::Mode, 0.0}, {AutoFilter::Range, 7.0},
		{AutoFilter::Resonance, 0.0}, {AutoFilter::Mix, 100.0}, {AutoFilter::Output, 0.0}, {AutoFilter::Attack, 1.0},
		{AutoFilter::Release, 50.0}, {AutoFilter::Gate, 0.0}};
	Signal input = sine(2, 48000, 4000.0, 0.5);
	for (float& sample : input[1])
		sample *= 0.1f;
	const Signal output = runEffect("autoFilter", autoValues, input);
	const double left = rms(output[0], 24000, 48000);
	const double right = rms(output[1], 24000, 48000);
	CHECK(right > 0.05 * left);
	CHECK(right < 0.2 * left);

	const Values wahValues = {{Wah::Pedal, 0.0}, {Wah::FreqLow, 300.0}, {Wah::FreqHigh, 3000.0}, {Wah::WidthLow, 50.0},
		{Wah::WidthHigh, 50.0}, {Wah::GainLow, 0.0}, {Wah::GainHigh, 0.0}, {Wah::Slope, 1.0}};
	Signal sideChain = constant(2, 48000, 0.0f);
	std::fill(sideChain[0].begin(), sideChain[0].end(), 0.9f);
	const Signal wahOutput = runEffect("wah", wahValues, sine(2, 48000, 300.0, 0.5), &sideChain);
	CHECK(wahOutput[0] == wahOutput[1]);
}

TEST_CASE("the auto filter and the wah map their envelopes in decibels", "[unit]")
{
	const Values autoValues = {{AutoFilter::FilterType, 0.0}, {AutoFilter::Mode, 0.0}, {AutoFilter::Range, 7.0},
		{AutoFilter::Resonance, 0.0}, {AutoFilter::Mix, 100.0}, {AutoFilter::Output, 0.0}, {AutoFilter::Attack, 1.0},
		{AutoFilter::Release, 50.0}, {AutoFilter::Gate, 0.0}};
	const Signal main = sine(1, 48000, 4000.0, 0.05);
	const Signal quietSide = constant(1, 48000, static_cast<float>(dsp::dbToGain(-36.0)));
	const Signal middleSide = constant(1, 48000, static_cast<float>(dsp::dbToGain(-12.0)));
	const Signal loudSide = constant(1, 48000, 0.9f);
	const Signal dark = runEffect("autoFilter", autoValues, main, &quietSide);
	const Signal middle = runEffect("autoFilter", autoValues, main, &middleSide);
	const Signal bright = runEffect("autoFilter", autoValues, main, &loudSide);
	CHECK(rms(middle[0], 24000, 48000) > 10.0 * rms(dark[0], 24000, 48000));
	CHECK(rms(middle[0], 24000, 48000) < rms(bright[0], 24000, 48000));

	const Values wahValues = {{Wah::Pedal, 0.0}, {Wah::FreqLow, 300.0}, {Wah::FreqHigh, 3000.0}, {Wah::WidthLow, 50.0},
		{Wah::WidthHigh, 50.0}, {Wah::GainLow, 0.0}, {Wah::GainHigh, 0.0}, {Wah::Slope, 0.0}};
	const Signal tone = sine(1, 48000, 300.0, 0.5);
	const Signal plain = runEffect("wah", wahValues, tone);
	const Signal driven = runEffect("wah", wahValues, tone, &middleSide);
	CHECK(rms(driven[0], 24000, 48000) < 0.1 * rms(plain[0], 24000, 48000));
}

TEST_CASE("the auto filter's gate keeps running while it is off", "[unit]")
{
	const Values values = {{AutoFilter::FilterType, 0.0}, {AutoFilter::Mode, 1.0}, {AutoFilter::Frequency, 8000.0},
		{AutoFilter::Resonance, 0.0}, {AutoFilter::Mix, 100.0}, {AutoFilter::Output, 0.0}, {AutoFilter::Attack, 5.0},
		{AutoFilter::Release, 10.0}, {AutoFilter::Gate, 1.0}, {AutoFilter::Range, 7.0}};
	Signal input = sine(1, 20000, 2000.0, 0.5);
	for (size_t i = 0; i < 4000; ++i)
		input[0][i] *= 0.001f;
	const std::shared_ptr<Processor> processor = createBuiltin("autoFilter");
	Runner runner(*processor);
	runner.set(values);
	runner.play(0);
	const Signal output = runner.run(input, {{4000, AutoFilter::Gate, 0.0}, {14000, AutoFilter::Gate, 1.0}});
	// Gate off let the gate open while loud audio played, so turning it back on doesn't drop out: a gate that stopped
	// at zero could not open within two samples.
	CHECK(rms(output[0], 14000, 14002) > 0.2);
}

TEST_CASE("the auto filter's gate closes smoothly after its side-chain stops", "[unit]")
{
	const Values values = {{AutoFilter::FilterType, 0.0}, {AutoFilter::Mode, 1.0}, {AutoFilter::Frequency, 8000.0},
		{AutoFilter::Resonance, 0.0}, {AutoFilter::Mix, 100.0}, {AutoFilter::Output, 0.0}, {AutoFilter::Attack, 5.0},
		{AutoFilter::Release, 10.0}, {AutoFilter::Gate, 1.0}, {AutoFilter::Range, 7.0}};
	Signal sideChain = constant(2, 48000, 0.0f);
	for (int c = 0; c < 2; ++c)
		for (size_t i = 0; i < 24000; ++i)
			sideChain[static_cast<size_t>(c)][i] = 0.9f;
	const Signal main = sine(2, 48000, 220.0, 0.5);
	const Signal fast = runEffect("autoFilter", withValues(values, {{AutoFilter::Release, 10.0}}), main, &sideChain);
	const Signal slow = runEffect("autoFilter", withValues(values, {{AutoFilter::Release, 500.0}}), main, &sideChain);
	CHECK(maxStep(fast) < 0.06);
	CHECK(rms(fast[0], 36000, 48000) < 1e-4);
	CHECK(rms(slow[0], 36000, 48000) > 0.1);
}

TEST_CASE("the filter effects' switches do not click", "[unit]")
{
	const Signal input = sine(1, 24000, 220.0, 0.5);
	const auto checkSwitch = [](const char* id, const Values& values, const Change& change, const Signal& signal)
	{
		INFO(id << " parameter " << change.parameter);
		const std::shared_ptr<Processor> processor = createBuiltin(id);
		Runner runner(*processor);
		runner.set(values);
		runner.play(0);
		CHECK(maxStep(runner.run(signal, {change})) < 0.06);
	};
	const Values autoBase = {{AutoFilter::FilterType, 0.0}, {AutoFilter::Mode, 1.0}, {AutoFilter::Frequency, 500.0},
		{AutoFilter::Resonance, 20.0}, {AutoFilter::Mix, 100.0}, {AutoFilter::Output, 0.0}, {AutoFilter::Attack, 5.0},
		{AutoFilter::Release, 200.0}, {AutoFilter::Gate, 0.0}, {AutoFilter::Range, 7.0}};
	checkSwitch("autoFilter", autoBase, {12000, AutoFilter::FilterType, 2.0}, input);
	checkSwitch(
		"autoFilter", withValues(autoBase, {{AutoFilter::Frequency, 60.0}}), {12000, AutoFilter::Mode, 0.0}, input);

	const Values morphA = {{MorphFilter::FilterA, 4.0}, {MorphFilter::FilterB, 3.0}, {MorphFilter::Resonance, 20.0},
		{MorphFilter::Frequency, 500.0}, {MorphFilter::Morph, 0.0}};
	checkSwitch("morphFilter", morphA, {12000, MorphFilter::FilterA, 3.0}, input);
	const Values morphB = {{MorphFilter::FilterA, 3.0}, {MorphFilter::FilterB, 4.0}, {MorphFilter::Resonance, 20.0},
		{MorphFilter::Frequency, 500.0}, {MorphFilter::Morph, 100.0}};
	checkSwitch("morphFilter", morphB, {12000, MorphFilter::FilterB, 3.0}, input);

	const Values wahBase = {{Wah::Pedal, 0.0}, {Wah::FreqLow, 1000.0}, {Wah::FreqHigh, 1000.0}, {Wah::WidthLow, 50.0},
		{Wah::WidthHigh, 50.0}, {Wah::GainLow, 0.0}, {Wah::GainHigh, 0.0}, {Wah::Slope, 0.0}};
	checkSwitch("wah", wahBase, {12000, Wah::Slope, 1.0}, sine(1, 24000, 500.0, 0.5));

	Values stepBase = withValues(defaultsOf("stepFilter"),
		{{StepFilter::FilterType, 0.0}, {StepFilter::FilterMode, 0.0}, {StepFilter::Mix, 100.0},
			{StepFilter::BaseCutoff, 500.0}, {StepFilter::CutoffRandom, 0.0}, {StepFilter::BaseResonance, 20.0},
			{StepFilter::ResonanceRandom, 0.0}, {StepFilter::Rate, 4.0}, {StepFilter::Sync, 1.0},
			{StepFilter::RateHz, 1.0}, {StepFilter::HardClip, 0.0}, {StepFilter::Glide, 0.0}, {StepFilter::Output, 0.0},
			{StepFilter::Pattern, 0.0}});
	for (int step = 0; step < 16; ++step)
		stepBase = withValues(stepBase, {{StepFilter::cutoffStep(0, step), 50.0}});
	checkSwitch("stepFilter", stepBase, {12000, StepFilter::FilterType, 2.0}, input);
	const Signal clipTone = sine(1, 24000, 111.0, 0.2);
	checkSwitch("stepFilter", withValues(stepBase, {{StepFilter::FilterMode, 0.0}, {StepFilter::HardClip, 60.0}}),
		{12000, StepFilter::FilterMode, 1.0}, clipTone);
	checkSwitch("stepFilter", withValues(stepBase, {{StepFilter::FilterMode, 1.0}, {StepFilter::HardClip, 0.0}}),
		{12000, StepFilter::HardClip, 100.0}, sine(1, 24000, 111.0, 0.1));
}

TEST_CASE("the steep low-pass cuts steeply and resamples the signal", "[unit]")
{
	const Values values = {{SteepLowPass::Frequency, 1000.0}, {SteepLowPass::Resample, 0.0}};
	const double low = rmsAt("steepLowPass", values, 500.0);
	const double high = rmsAt("steepLowPass", values, 2000.0);
	const double higher = rmsAt("steepLowPass", values, 4000.0);
	CHECK(low > 0.2);
	CHECK(high < 1e-4);
	CHECK(higher < 0.01 * high);
	const Values resampleBase = {{SteepLowPass::Frequency, 500.0}, {SteepLowPass::Resample, 0.0}};
	const Signal tone = sine(1, 24000, 2200.0, 0.5);
	const double plain = rms(runEffect("steepLowPass", resampleBase, tone)[0], 12000, 24000);
	const double folded = rms(
		runEffect("steepLowPass", withValues(resampleBase, {{SteepLowPass::Resample, 1.0}}), tone)[0], 12000, 24000);
	CHECK(plain < 1e-4);
	CHECK(folded > 10.0 * plain);
	CHECK(folded > 1e-3);
}

TEST_CASE("the steep low-pass glides its cutoff and resample without clicks", "[unit]")
{
	const Signal input = sine(1, 24000, 220.0, 0.5);
	{
		const std::shared_ptr<Processor> processor = createBuiltin("steepLowPass");
		Runner runner(*processor);
		runner.set({{SteepLowPass::Frequency, 12000.0}, {SteepLowPass::Resample, 0.0}});
		runner.play(0);
		const Signal output = runner.run(input, {{12000, SteepLowPass::Frequency, 300.0}});
		CHECK(maxStep(output) < 0.05);
	}
	{
		const std::shared_ptr<Processor> processor = createBuiltin("steepLowPass");
		Runner runner(*processor);
		runner.set({{SteepLowPass::Frequency, 8000.0}, {SteepLowPass::Resample, 0.0}});
		runner.play(0);
		const Signal output = runner.run(input, {{12000, SteepLowPass::Resample, 1.0}});
		CHECK(maxStep(output) < 0.06);
	}
}

TEST_CASE("an automation lane moves a filter effect's cutoff", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice",
		{{"blockSize", 64}, {"captureSeconds", 1},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 4000.0}, {"Level", 0.5}}}}}});
	const Json addedTrack = run(client, "track.add", {{"type", "audio"}});
	const ObjectId track = addedTrack.at("track").at("id").get<ObjectId>();
	const ObjectId channel = addedTrack.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
	const ObjectId slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:autoFilter"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	gnubase::test::waitForPlugin(client, slot);
	const auto target = [slot](uint32_t parameter)
	{ return Json{{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}}; };
	run(client, "parameter.set", {{"channel", channel}, {"target", target(AutoFilter::FilterType)}, {"value", 0.0}});
	run(client, "parameter.set", {{"channel", channel}, {"target", target(AutoFilter::Mode)}, {"value", 1.0}});
	run(client, "parameter.set", {{"channel", channel}, {"target", target(AutoFilter::Frequency)}, {"value", 100.0}});
	run(client, "parameter.set", {{"channel", channel}, {"target", target(AutoFilter::Resonance)}, {"value", 0.0}});
	run(client, "parameter.set", {{"channel", channel}, {"target", target(AutoFilter::Mix)}, {"value", 100.0}});
	run(client, "parameter.set", {{"channel", channel}, {"target", target(AutoFilter::Gate)}, {"value", 0.0}});
	const ObjectId lane =
		run(client, "automationLane.add", {{"track", track}, {"target", target(AutoFilter::Frequency)}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 100.0}},
					{{"position", gnubase::test::ticks(36000)}, {"value", 8000.0}}}}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 48000}});
	const std::vector<float> output = run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 48000}})
										  .at("samples")
										  .get<std::vector<float>>();
	CHECK(rms(output, 42000, 46000) > 5.0 * rms(output, 2000, 6000));
}

TEST_CASE("the filter effects stay finite and bounded at the ends of their filter parameters", "[unit]")
{
	struct EndParameters
	{
		const char* id;
		std::vector<const char*> names;
	};
	const std::vector<EndParameters> cases = {
		{"autoFilter", {"Filter type", "Resonance", "Frequency", "Modulation", "Range"}},
		{"dualFilter", {"Position", "Resonance"}},
		{"morphFilter", {"Filter A", "Filter B", "Resonance factor", "Frequency", "Morph factor"}},
		{"steepLowPass", {"Frequency", "Resample"}},
		{"stepFilter",
			{"Filter type", "Filter mode", "Base cutoff", "Base resonance", "Cutoff random", "Resonance random"}},
		{"wah", {"Freq low", "Freq high", "Width low (resonance)", "Width high (resonance)", "Pedal", "Filter slope"}},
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

TEST_CASE("the filter effects sound as their golden files", "[unit][golden]")
{
	for (const char* id : filterIds())
		checkGolden(std::string("filter-") + id, presetSignal(id));
}

TEST_CASE("the step filter synced to the tempo sounds as its golden file", "[unit][golden]")
{
	checkGolden("filter-stepFilter-sync",
		presetSignal("stepFilter", {{StepFilter::Sync, 1.0}, {StepFilter::Rate, 7.0}}, 12345));
}

TEST_CASE("the auto filter and the wah with a side-chain signal sound as their golden files", "[unit][golden]")
{
	const Signal sideChain = sine(2, 24000, 2.0, 0.5);
	for (const char* id : {"autoFilter", "wah"})
	{
		const Values values = presetValues(id, firstProgram(id));
		checkGolden(
			std::string("filter-") + id + "-sidechain", runEffect(id, values, noise(2, 24000, 0.25), &sideChain));
	}
}

TEST_CASE("the filter effects render the same with any number of processing threads", "[integration]")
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
		for (const char* id : filterIds())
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

TEST_CASE("the filter effects are inserted, loaded from presets and saved with the project", "[integration]")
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
	for (const char* id : filterIds())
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

	const std::string file = (dir.path() / "filters.dawproject").u8string();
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
