// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/dsp/delay.h"
#include "engine/dsp/dither.h"
#include "engine/dsp/dynamics.h"
#include "engine/dsp/equalizer.h"
#include "engine/graph/events.h"
#include "engine/graph/graph.h"
#include "engine/graph/processor.h"
#include "engine/processors/builtin.h"
#include "engine/processors/builtinplugin.h"
#include "engine/processors/gainpan.h"
#include "engine/processors/midieffects.h"
#include "engine/processors/testsynth.h"
#include "plugin/checkedplugin.h"
#include "plugin/events.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using namespace gnubase::plugin;
using Catch::Matchers::WithinAbs;

namespace
{
	constexpr double g_sampleRate = 48000.0;
	constexpr uint32_t g_frames = 64;

	using engine::processors::BuiltinFactory;

	// Records what plugins ask of it.
	class TestHost final : public Host, public HostParams, public HostState, public HostLatency
	{
	public:
		void requestRestart() override { ++restarts; }
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override { return provide<HostParams, HostState, HostLatency>(this, id); }

		void rescanParams(uint32_t what) override { rescans.push_back(what); }
		void requestParamFlush() override {}
		void markStateDirty() override { ++dirty; }
		void latencyChanged() override { ++latencyChanges; }

		int restarts = 0;
		int dirty = 0;
		int latencyChanges = 0;
		std::vector<uint32_t> rescans;
	};

	// A block with nothing in it but the event lists, which as references have to be there from the start; callers
	// set the other fields by name, so a change to Process's fields can't shift a value into the wrong one.
	Process blockWith(const EventList& in, EventList& out)
	{
		return {0, -1, ProcessMode::Realtime, nullptr, 0, nullptr, 0, in, out, nullptr, 0};
	}

	// Processes a plugin with one or more stereo inputs and a stereo output, the way the engine's plugin slot will,
	// a side-chain input holding what fill() puts into it.
	class Runner
	{
	public:
		explicit Runner(Plugin& plugin, uint32_t inputs = 1)
			: m_plugin(plugin), m_in(size_t{2} * g_frames * inputs), m_out(size_t{2} * g_frames), m_inputs(inputs)
		{
			for (uint32_t c = 0; c < 2 * inputs; ++c)
				m_inPointers.push_back(m_in.data() + (static_cast<size_t>(c) * g_frames));
			for (uint32_t c = 0; c < 2; ++c)
				m_outPointers.push_back(m_out.data() + (static_cast<size_t>(c) * g_frames));
			m_transport.transport.flags = Transport::Playing | Transport::TempoValid;
		}

		// Fills one input, the main one unless input says otherwise.
		void fill(float value, uint32_t input = 0)
		{
			for (uint32_t c = 0; c < 2; ++c)
			{
				float* const channel = m_inPointers[(2 * input) + c];
				std::fill(channel, channel + g_frames, value);
			}
		}
		void add(const Event& event) { REQUIRE(m_events.push(event)); }

		// One block; returns the output, channel after channel.
		std::vector<float> process(ProcessStatus expected = ProcessStatus::Continue)
		{
			std::vector<AudioBuffer> inputs(m_inputs);
			for (uint32_t input = 0; input < m_inputs; ++input)
				inputs[input] = {m_inPointers.data() + (static_cast<size_t>(input) * 2), 2, 0};
			AudioBuffer output{m_outPointers.data(), 2, 0};
			Process process = blockWith(m_events, m_eventsOut);
			process.frames = g_frames;
			process.steadyTime = m_steadyTime;
			process.audioInputs = inputs.data();
			process.audioInputCount = m_inputs;
			process.audioOutputs = &output;
			process.audioOutputCount = 1;
			process.transport = &m_transport;
			process.transportCount = 1;
			CHECK(m_plugin.process(process) == expected);
			m_events.clear();
			m_steadyTime += g_frames;
			m_transport.transport.position += g_frames;
			return m_out;
		}

		const std::vector<float>& input() const { return m_in; }

	private:
		Plugin& m_plugin;
		std::vector<float> m_in;
		std::vector<float> m_out;
		std::vector<float*> m_inPointers;
		std::vector<float*> m_outPointers;
		uint32_t m_inputs;
		EventList m_events{64};
		EventList m_eventsOut{64};
		TransportSegment m_transport;
		int64_t m_steadyTime = 0;
	};

	Event paramValue(uint32_t offset, uint32_t param, double value)
	{
		Event event;
		event.offset = offset;
		event.type = EventType::ParamValue;
		event.param = param;
		event.value = value;
		return event;
	}

	std::unique_ptr<Plugin> createActive(Factory& factory, std::string_view id, Host& host)
	{
		std::unique_ptr<Plugin> plugin = factory.create(id, host);
		REQUIRE(plugin);
		REQUIRE(plugin->init());
		REQUIRE(plugin->activate(g_sampleRate, 1, g_frames));
		REQUIRE(plugin->startProcessing());
		return plugin;
	}
}

TEST_CASE("the plugin API describes a built-in processor through its factory and extensions", "[unit]")
{
	BuiltinFactory factory;
	TestHost host;
	REQUIRE(factory.count() == engine::processors::builtins().size() + engine::processors::midiEffects().size());
	CHECK(factory.descriptor(0).format == "builtin");
	CHECK(factory.create("builtin:unknown", host) == nullptr);

	const std::unique_ptr<Plugin> plugin = factory.create("builtin:gainPan", host);
	REQUIRE(plugin);
	REQUIRE(plugin->init());
	CHECK(plugin->descriptor().id == "builtin:gainPan");
	CHECK(plugin->descriptor().features == std::vector<std::string>{"audio-effect"});

	SECTION("extensions are found by id, and unknown ones are not")
	{
		CHECK(extension<Params>(*plugin) != nullptr);
		CHECK(extension<State>(*plugin) != nullptr);
		CHECK(extension<Latency>(*plugin)->latency() == 0);
		CHECK(extension<Tail>(*plugin)->tail() == 0);
		CHECK(extension<Gui>(*plugin) == nullptr);
		CHECK(extension<LowLatency>(*plugin) == nullptr);
		CHECK(plugin->extension("gnubase.unknown") == nullptr);
		// Each lookup returns the address of its own base class.
		CHECK(static_cast<void*>(extension<Params>(*plugin)) != static_cast<void*>(extension<State>(*plugin)));
	}

	SECTION("audio ports")
	{
		const AudioPorts* ports = extension<AudioPorts>(*plugin);
		REQUIRE(ports != nullptr);
		REQUIRE(ports->audioPortCount(true) == 1);
		REQUIRE(ports->audioPortCount(false) == 1);
		AudioPortInfo info;
		REQUIRE(ports->audioPortInfo(false, 0, info));
		CHECK(info.channelCount == 2);
		CHECK(info.layout == ChannelLayout::Stereo);
		CHECK(info.flags == AudioPortInfo::Main);
		CHECK(!ports->audioPortInfo(false, 1, info));
	}

	SECTION("the layout follows the channel count: one is mono, more than two have no defined order")
	{
		for (const auto& [channels, layout] : {std::pair<uint32_t, ChannelLayout>{1, ChannelLayout::Mono},
				 {2, ChannelLayout::Stereo}, {6, ChannelLayout::Other}})
		{
			BuiltinFactory sized(channels);
			const std::unique_ptr<Plugin> eq = sized.create("builtin:eq", host);
			REQUIRE(eq->init());
			AudioPortInfo info;
			REQUIRE(extension<AudioPorts>(*eq)->audioPortInfo(true, 0, info));
			INFO(channels << " channels");
			CHECK(info.channelCount == channels);
			CHECK(info.layout == layout);
		}
	}

	SECTION("parameters with their ranges, values and texts")
	{
		const Params* params = extension<Params>(*plugin);
		REQUIRE(params->paramCount() == 2);
		ParamInfo info;
		REQUIRE(params->paramInfo(0, info));
		CHECK(info.id == engine::processors::GainPan::Gain);
		CHECK(info.name == "Gain");
		CHECK(info.minimum == -96.0);
		CHECK(info.maximum == 12.0);
		CHECK((info.flags & ParamInfo::Automatable) != 0);
		double value = 1.0;
		REQUIRE(params->paramValue(engine::processors::GainPan::Gain, value));
		CHECK(value == 0.0);
		std::string text;
		REQUIRE(params->paramValueToText(engine::processors::GainPan::Gain, -6.0, text));
		CHECK(text == "-6.00 dB");
		REQUIRE(params->paramTextToValue(engine::processors::GainPan::Gain, "-3.5 dB", value));
		CHECK(value == -3.5);
		CHECK(!params->paramValue(99, value));
	}

	SECTION("an instrument has no audio input")
	{
		const std::unique_ptr<Plugin> synth = factory.create("builtin:testSynth", host);
		REQUIRE(synth->init());
		CHECK(synth->descriptor().features == std::vector<std::string>{"instrument"});
		CHECK(extension<AudioPorts>(*synth)->audioPortCount(true) == 0);
	}
}

TEST_CASE("a built-in effect's side-chain input is a port its plugin switches and uses", "[unit]")
{
	BuiltinFactory factory;
	TestHost host;

	// gainPan has neither a side-chain input nor port activation.
	const std::unique_ptr<Plugin> gain = factory.create("builtin:gainPan", host);
	REQUIRE(gain);
	REQUIRE(gain->init());
	CHECK(extension<AudioPorts>(*gain)->audioPortCount(true) == 1);
	CHECK(extension<AudioPortsActivation>(*gain) == nullptr);

	// The compressor, the delay, the gate, the modulation effects with one (not the chopper) and the auto filter and
	// the wah each have a side-chain input after their main input.
	for (const char* id : {"builtin:autoFilter", "builtin:autoPan", "builtin:chorus", "builtin:compressor",
			 "builtin:delay", "builtin:flanger", "builtin:gate", "builtin:multiEffect", "builtin:phaser",
			 "builtin:tremolo", "builtin:twoStageChorus", "builtin:vibrato", "builtin:wah"})
	{
		const std::unique_ptr<Plugin> plugin = factory.create(id, host);
		REQUIRE(plugin);
		REQUIRE(plugin->init());
		const AudioPorts* ports = extension<AudioPorts>(*plugin);
		REQUIRE(ports != nullptr);
		REQUIRE(ports->audioPortCount(true) == 2);
		AudioPortInfo info;
		REQUIRE(ports->audioPortInfo(true, 0, info));
		CHECK((info.flags & AudioPortInfo::Main) != 0);
		CHECK(info.id == 0);
		REQUIRE(ports->audioPortInfo(true, 1, info));
		CHECK((info.flags & AudioPortInfo::Main) == 0);
		CHECK(info.id == 1);
		CHECK(info.name == "Side-chain In");
		CHECK(info.channelCount == 2);
		CHECK(info.layout == ChannelLayout::Stereo);
		CHECK(!ports->audioPortInfo(true, 2, info));
		const AudioPortsActivation* activation = extension<AudioPortsActivation>(*plugin);
		REQUIRE(activation != nullptr);
		CHECK(activation->audioPortsActivatableWhileProcessing());
	}

	// The other filter effects, the chopper and the five further modulation effects have no side-chain input.
	for (const char* id : {"builtin:chopper", "builtin:detunedVoices", "builtin:dualFilter", "builtin:frequencyShifter",
			 "builtin:metallicComb", "builtin:morphFilter", "builtin:ringModulator", "builtin:rotarySpeaker",
			 "builtin:steepLowPass", "builtin:stepFilter"})
	{
		const std::unique_ptr<Plugin> plugin = factory.create(id, host);
		REQUIRE(plugin);
		REQUIRE(plugin->init());
		const AudioPorts* ports = extension<AudioPorts>(*plugin);
		REQUIRE(ports != nullptr);
		CHECK(ports->audioPortCount(true) == 1);
		CHECK(extension<AudioPortsActivation>(*plugin) == nullptr);
	}

	// The side-chain port starts off, so the detector follows the main input; switched on, it follows the side-chain.
	const std::unique_ptr<Plugin> compressor = factory.create("builtin:compressor", host);
	REQUIRE(compressor);
	REQUIRE(compressor->init());
	auto* activation = extension<AudioPortsActivation>(*compressor);
	REQUIRE(activation != nullptr);
	REQUIRE(compressor->activate(g_sampleRate, 1, g_frames));
	REQUIRE(compressor->startProcessing());

	std::vector<float> main(size_t{2} * g_frames, 0.01f); // -40 dB, below the threshold
	std::vector<float> side(size_t{2} * g_frames, 0.5f);  // -6 dB, above the threshold
	std::vector<float> out(size_t{2} * g_frames, 0.0f);
	float* const mainPointers[] = {main.data(), main.data() + g_frames};
	float* const sidePointers[] = {side.data(), side.data() + g_frames};
	float* const outPointers[] = {out.data(), out.data() + g_frames};
	std::array<AudioBuffer, 2> inputs{{{mainPointers, 2, 0}, {sidePointers, 2, 0}}};
	AudioBuffer output{outPointers, 2, 0};
	TransportSegment transport;
	transport.transport.flags = Transport::Playing | Transport::TempoValid;
	EventList in(64);
	EventList eventsOut(64);
	int64_t steadyTime = 0;

	const auto runBlocks = [&](int count, bool setParameters)
	{
		for (int block = 0; block < count; ++block)
		{
			in.clear();
			if (setParameters && block == 0)
			{
				REQUIRE(in.push(paramValue(0, engine::dsp::Compressor::Threshold, -30.0)));
				REQUIRE(in.push(paramValue(0, engine::dsp::Compressor::Ratio, 20.0)));
				REQUIRE(in.push(paramValue(0, engine::dsp::Compressor::Knee, 0.0)));
				REQUIRE(in.push(paramValue(0, engine::dsp::Compressor::Attack, 1.0)));
				REQUIRE(in.push(paramValue(0, engine::dsp::Compressor::Release, 10.0)));
				REQUIRE(in.push(paramValue(0, engine::dsp::Compressor::Makeup, 0.0)));
			}
			eventsOut.clear();
			Process process = blockWith(in, eventsOut);
			process.frames = g_frames;
			process.steadyTime = steadyTime;
			process.audioInputs = inputs.data();
			process.audioInputCount = 2;
			process.audioOutputs = &output;
			process.audioOutputCount = 1;
			process.transport = &transport;
			process.transportCount = 1;
			REQUIRE(compressor->process(process) == ProcessStatus::Continue);
			steadyTime += g_frames;
			transport.transport.position += g_frames;
		}
	};

	runBlocks(200, true);
	CHECK_THAT(out[g_frames - 1], WithinAbs(0.01, 1e-4));
	REQUIRE(activation->setAudioPortActiveWhileProcessing(true, 1, true));
	runBlocks(200, false);
	const double levelDb = 20.0 * std::log10(0.5);
	const double target = engine::dsp::Compressor::curve(levelDb, -30.0, 20.0, 0.0) - levelDb;
	CHECK_THAT(20.0 * std::log10(out[g_frames - 1] / 0.01), WithinAbs(target, 0.05));
	REQUIRE(activation->setAudioPortActiveWhileProcessing(true, 1, false));
	runBlocks(200, false);
	CHECK_THAT(out[g_frames - 1], WithinAbs(0.01, 1e-4));
}

TEST_CASE("an instrument reports its key switches through the plugin wrapper", "[unit]")
{
	BuiltinFactory factory;
	TestHost host;
	const std::unique_ptr<Plugin> synth = factory.create("builtin:testSynth", host);
	REQUIRE(synth);
	REQUIRE(synth->init());
	auto* keySwitches = extension<KeySwitches>(*synth);
	REQUIRE(keySwitches != nullptr);
	const std::vector<KeySwitch> reported = keySwitches->keySwitches();
	REQUIRE(reported.size() == 2);
	CHECK(reported[0].name == "Sustain");
	CHECK(reported[0].key == 0);
	CHECK(reported[1].name == "Staccato");
	CHECK(reported[1].key == 1);

	// A plugin without key switches has no such extension.
	const std::unique_ptr<Plugin> sampler = factory.create("builtin:sampler", host);
	REQUIRE(sampler);
	REQUIRE(sampler->init());
	CHECK(extension<KeySwitches>(*sampler) == nullptr);
}

TEST_CASE("an instrument lists its note expressions through the plugin wrapper", "[unit]")
{
	BuiltinFactory factory;
	TestHost host;
	const std::unique_ptr<Plugin> synth = factory.create("builtin:testSynth", host);
	REQUIRE(synth);
	REQUIRE(synth->init());
	auto* expressions = extension<NoteExpressions>(*synth);
	REQUIRE(expressions != nullptr);
	const std::vector<NoteExpressionInfo> reported = expressions->noteExpressions(0, 0);
	REQUIRE(reported.size() == 2);
	CHECK(reported[0].id == expressionId(NoteExpression::Pressure));
	CHECK(reported[0].name == "Pressure");
	CHECK(reported[1].id == g_firstPluginExpression);
	CHECK(reported[1].name == "Own");
	CHECK(reported[1].minValue == -2.0);
	CHECK(reported[1].maxValue == 2.0);
	CHECK(reported[1].flags == NoteExpressionInfo::Bipolar);

	// A plugin without its own note expressions has no such extension.
	const std::unique_ptr<Plugin> sampler = factory.create("builtin:sampler", host);
	REQUIRE(sampler);
	REQUIRE(sampler->init());
	CHECK(extension<NoteExpressions>(*sampler) == nullptr);
}

TEST_CASE("an instrument lists its programs through the plugin wrapper and loads one", "[unit]")
{
	// The instrument track's Programs (reference manual p. 194) choose one of these.
	BuiltinFactory factory;
	TestHost host;
	const std::unique_ptr<Plugin> synth = factory.create("builtin:testSynth", host);
	REQUIRE(synth);
	REQUIRE(synth->init());
	auto* presets = extension<Presets>(*synth);
	REQUIRE(presets != nullptr);
	const std::vector<PresetInfo> listed = presets->presets();
	REQUIRE(listed.size() == 2);
	CHECK(listed[0].name == "Pluck");
	CHECK(listed[1].name == "Pad");
	CHECK(listed[1].location.empty());
	CHECK(listed[1].key == "1");
	CHECK(listed[1].flags == PresetInfo::Factory);

	// Every parameter takes the program's value, or its default where the program has none.
	const auto* params = extension<Params>(*synth);
	double level = 0.0;
	REQUIRE(presets->loadPreset(listed[1]));
	REQUIRE(params->paramValue(engine::processors::TestSynth::Level, level));
	CHECK(level == 0.2);
	REQUIRE(presets->loadPreset(listed[0]));
	REQUIRE(params->paramValue(engine::processors::TestSynth::Level, level));
	CHECK(level == 0.25);
	double attack = 0.0;
	REQUIRE(params->paramValue(engine::processors::TestSynth::Attack, attack));
	CHECK(attack == 0.001);
	CHECK(!presets->loadPreset(PresetInfo{"Pad", "", "2", "", PresetInfo::Factory}));

	// A plugin without programs has no such extension.
	const std::unique_ptr<Plugin> sampler = factory.create("builtin:sampler", host);
	REQUIRE(sampler);
	REQUIRE(sampler->init());
	CHECK(extension<Presets>(*sampler) == nullptr);
}

TEST_CASE("no built-in processor has a built-in MIDI effect's id, so a builtin: id names one of them", "[unit]")
{
	// The factory looks among the processors first: a MIDI effect with a processor's id would get the processor.
	for (const engine::processors::BuiltinInfo& effect : engine::processors::midiEffects())
		for (const engine::processors::BuiltinInfo& processor : engine::processors::builtins())
			CHECK(effect.id != processor.id);
}

TEST_CASE("the built-in MIDI effects are builtin: plugins with note ports, parameters and state", "[unit]")
{
	using engine::processors::ChordGenerator;
	BuiltinFactory factory;
	TestHost host;
	const std::unique_ptr<Plugin> plugin = createActive(factory, "builtin:chordGenerator", host);
	CHECK(plugin->descriptor().features == std::vector<std::string>{"note-effect"});
	// Audio plugin slots don't take them: they play in the MIDI insert and send slots.
	CHECK(engine::processors::findBuiltinPlugin("builtin:chordGenerator") == nullptr);
	CHECK(extension<AudioPorts>(*plugin)->audioPortCount(true) == 0);
	CHECK(extension<AudioPorts>(*plugin)->audioPortCount(false) == 0);
	const NotePorts* notePorts = extension<NotePorts>(*plugin);
	REQUIRE(notePorts != nullptr);
	for (const bool input : {true, false})
	{
		REQUIRE(notePorts->notePortCount(input) == 1);
		NotePortInfo info;
		REQUIRE(notePorts->notePortInfo(input, 0, info));
		CHECK(info.dialects == (NotePortInfo::Notes | NotePortInfo::Midi2));
		CHECK(!notePorts->notePortInfo(input, 1, info));
	}
	REQUIRE(extension<Params>(*plugin)->paramCount() ==
		engine::processors::findMidiEffect("chordGenerator")->parameters.size());

	SECTION("notes in, chords out, the chord changing at its sample, controllers passing at full resolution")
	{
		EventList in(64, 0, 0);
		EventList out(64, 0, 0);
		const auto note = [&in](uint32_t offset, EventType type, int16_t key)
		{
			Event event;
			event.offset = offset;
			event.type = type;
			event.channel = 2;
			event.key = key;
			event.value = 40000 / 65535.0;
			REQUIRE(in.push(event));
		};
		note(0, EventType::NoteOn, 60);
		Event controller;
		controller.offset = 3;
		controller.type = EventType::Midi2;
		controller.data[0] = 0x40B20700U; // a MIDI 2.0 control change of controller 7 on channel 3
		controller.data[1] = 0x12345678U;
		REQUIRE(in.push(controller));
		REQUIRE(in.push(paramValue(10, ChordGenerator::Chord, 1.0))); // minor
		note(20, EventType::NoteOn, 70);
		const TransportSegment segment;
		Process process = blockWith(in, out);
		process.frames = g_frames;
		process.transport = &segment;
		process.transportCount = 1;
		REQUIRE(plugin->process(process) == ProcessStatus::Continue);

		std::vector<std::pair<uint32_t, int>> notes;
		for (const Event& event : out)
		{
			if (event.type == EventType::NoteOn)
			{
				notes.emplace_back(event.offset, event.key);
				CHECK(event.channel == 2);
				CHECK(std::lround(event.value * 65535.0) == 40000);
			}
			else
			{
				REQUIRE(event.type == EventType::Midi2);
				CHECK(event.offset == 3);
				CHECK(event.data[0] == controller.data[0]);
				CHECK(event.data[1] == controller.data[1]);
			}
		}
		CHECK(notes == std::vector<std::pair<uint32_t, int>>{{0, 60}, {0, 64}, {0, 67}, {20, 70}, {20, 73}, {20, 77}});
	}

	SECTION("its state restores its parameters in another instance")
	{
		EventList values(4);
		EventList ignored(4);
		values.push(paramValue(0, ChordGenerator::Chord, 3.0));
		extension<Params>(*plugin)->flushParams(values, ignored);
		std::vector<uint8_t> state;
		REQUIRE(extension<State>(*plugin)->saveState(state, StateContext::Project));
		const std::unique_ptr<Plugin> other = createActive(factory, "builtin:chordGenerator", host);
		REQUIRE(extension<State>(*other)->loadState(state.data(), state.size(), StateContext::Project));
		double value = 0.0;
		REQUIRE(extension<Params>(*other)->paramValue(ChordGenerator::Chord, value));
		CHECK(value == 3.0);
	}
}

TEST_CASE("the plugin API processes a built-in processor with sample-accurate parameter changes", "[unit]")
{
	BuiltinFactory factory;
	TestHost host;
	const std::unique_ptr<Plugin> plugin = createActive(factory, "builtin:gainPan", host);
	Runner runner(*plugin);
	runner.fill(1.0f);

	// -6.0206 dB halves the level from frame 16 on.
	const double half = 20.0 * std::log10(0.5);
	runner.add(paramValue(16, engine::processors::GainPan::Gain, half));
	std::vector<float> out = runner.process();
	for (uint32_t c = 0; c < 2; ++c)
		for (uint32_t i = 0; i < g_frames; ++i)
			CHECK_THAT(out[(c * g_frames) + i], WithinAbs(i < 16 ? 1.0 : 0.5, 1e-6));
	CHECK(runner.input()[20] == 1.0f); // the input is left alone

	double value = 0.0;
	REQUIRE(extension<Params>(*plugin)->paramValue(engine::processors::GainPan::Gain, value));
	CHECK(value == half);

	// Panning right silences the left channel from the block's first frame.
	runner.add(paramValue(0, engine::processors::GainPan::Pan, 1.0));
	out = runner.process();
	CHECK_THAT(out[0], WithinAbs(0.0, 1e-6));
	CHECK_THAT(out[g_frames], WithinAbs(0.5, 1e-6));

	plugin->stopProcessing();
	plugin->deactivate();
}

TEST_CASE("a built-in plugin plays from where a block's stopped segment ends, as after a count-in", "[unit]")
{
	BuiltinFactory factory;
	TestHost host;
	const std::unique_ptr<Plugin> plugin = createActive(factory, "builtin:positionProbe", host);
	std::vector<float> in(size_t{2} * g_frames, 0.0f);
	std::vector<float> out(size_t{2} * g_frames, 0.0f);
	std::vector<float*> inPointers{in.data(), in.data() + g_frames};
	std::vector<float*> outPointers{out.data(), out.data() + g_frames};
	const AudioBuffer input{inPointers.data(), 2, 0};
	AudioBuffer output{outPointers.data(), 2, 0};
	const EventList eventsIn{4};
	EventList eventsOut{4};
	std::vector<TransportSegment> transport(2);
	transport[0].transport.position = 5000; // stopped until frame 20
	transport[1].offset = 20;
	transport[1].transport.flags = Transport::Playing;
	transport[1].transport.position = 5000;
	Process process = blockWith(eventsIn, eventsOut);
	process.frames = g_frames;
	process.audioInputs = &input;
	process.audioInputCount = 1;
	process.audioOutputs = &output;
	process.audioOutputCount = 1;
	process.transport = transport.data();
	process.transportCount = static_cast<uint32_t>(transport.size());
	CHECK(plugin->process(process) == ProcessStatus::Continue);
	for (uint32_t i = 0; i < g_frames; ++i)
		CHECK(out[i] == (i < 20 ? -1.0f : static_cast<float>(5000 + i - 20)));

	plugin->stopProcessing();
	plugin->deactivate();
}

TEST_CASE("built-in plugins ignore events of namespaces they don't know", "[unit]")
{
	BuiltinFactory factory;
	TestHost host;
	const std::unique_ptr<Plugin> plugin = createActive(factory, "builtin:gainPan", host);
	Runner runner(*plugin);
	runner.fill(1.0f);
	// The core namespace's ParamValue type, in another namespace: some other event that happens to share the number.
	Event foreign = paramValue(0, engine::processors::GainPan::Gain, -12.0);
	foreign.space = g_coreEventSpace + 1;
	runner.add(foreign);
	const std::vector<float> out = runner.process();
	CHECK_THAT(out[0], WithinAbs(1.0, 1e-6));
	double value = 1.0;
	REQUIRE(extension<Params>(*plugin)->paramValue(engine::processors::GainPan::Gain, value));
	CHECK(value == 0.0);

	// Nor does a flush outside processing take them.
	EventList in(4);
	EventList flushed(4);
	REQUIRE(in.push(foreign));
	extension<Params>(*plugin)->flushParams(in, flushed);
	REQUIRE(extension<Params>(*plugin)->paramValue(engine::processors::GainPan::Gain, value));
	CHECK(value == 0.0);

	// A note-on in another namespace doesn't start a note.
	const std::unique_ptr<Plugin> synth = createActive(factory, "builtin:testSynth", host);
	Runner synthRunner(*synth, 0);
	Event note;
	note.space = g_coreEventSpace + 1;
	note.type = EventType::NoteOn;
	note.key = 60;
	note.value = 1.0;
	synthRunner.add(note);
	const std::vector<float> silent = synthRunner.process();
	CHECK(std::all_of(silent.begin(), silent.end(), [](float x) { return x == 0.0f; }));
	note.space = g_coreEventSpace;
	synthRunner.add(note);
	const std::vector<float> sounding = synthRunner.process();
	CHECK(std::any_of(sounding.begin(), sounding.end(), [](float x) { return x != 0.0f; }));
}

TEST_CASE("the plugin API restores a plugin's state in another instance", "[unit]")
{
	BuiltinFactory factory;
	TestHost host;
	const std::unique_ptr<Plugin> source = factory.create("builtin:gainPan", host);
	REQUIRE(source->init());

	// While a plugin isn't processing, parameter changes go through flushParams on the main thread.
	EventList in(8);
	EventList out(8);
	REQUIRE(in.push(paramValue(0, engine::processors::GainPan::Gain, -12.0)));
	REQUIRE(in.push(paramValue(0, engine::processors::GainPan::Pan, -0.5)));
	extension<Params>(*source)->flushParams(in, out);
	CHECK(out.empty());

	std::vector<uint8_t> state;
	REQUIRE(extension<State>(*source)->saveState(state, StateContext::Project));
	REQUIRE(source->activate(g_sampleRate, 1, g_frames));
	REQUIRE(source->startProcessing());

	TestHost otherHost;
	const std::unique_ptr<Plugin> copy = createActive(factory, "builtin:gainPan", otherHost);
	CHECK(!extension<State>(*copy)->loadState(state.data(), 3, StateContext::Project));
	REQUIRE(extension<State>(*copy)->loadState(state.data(), state.size(), StateContext::Project));
	CHECK(otherHost.rescans == std::vector<uint32_t>{HostParams::Values});

	double value = 0.0;
	REQUIRE(extension<Params>(*copy)->paramValue(engine::processors::GainPan::Pan, value));
	CHECK(value == -0.5);

	// Both sound the same.
	Runner sourceRunner(*source);
	Runner copyRunner(*copy);
	sourceRunner.fill(0.25f);
	copyRunner.fill(0.25f);
	const std::vector<float> sourceOut = sourceRunner.process();
	const std::vector<float> copyOut = copyRunner.process();
	CHECK(sourceOut == copyOut);
	CHECK_THAT(sourceOut[0], WithinAbs(0.25 * std::pow(10.0, -12.0 / 20.0), 1e-6));
}

TEST_CASE("a built-in plugin's state values are clamped, stepped ones rounded, and NaN, infinite ones and unknown ids "
		  "skipped",
	"[unit]")
{
	using engine::dsp::Delay;
	using engine::processors::BuiltinPlugin;
	// Pairs of id and value, as saveState writes them.
	const auto stateOf = [](const std::vector<std::pair<uint32_t, double>>& values)
	{
		std::vector<uint8_t> state;
		for (const auto& [id, value] : values)
		{
			const size_t at = state.size();
			state.resize(at + sizeof(id) + sizeof(value));
			std::memcpy(state.data() + at, &id, sizeof(id));
			std::memcpy(state.data() + at + sizeof(id), &value, sizeof(value));
		}
		return state;
	};
	const std::vector<uint8_t> state = stateOf({{Delay::Time, 99999.0}, {Delay::Sync, 0.4}, {Delay::PingPong, 0.6},
		{Delay::Note, std::nan("")}, {Delay::Feedback, -std::numeric_limits<double>::infinity()}, {999, 1.0}});

	BuiltinFactory factory;
	TestHost host;
	const std::unique_ptr<Plugin> delay = createActive(factory, "builtin:delay", host);
	REQUIRE(extension<State>(*delay)->loadState(state.data(), state.size(), StateContext::Project));
	const auto valueOf = [&delay](uint32_t param)
	{
		double value = -1.0;
		CHECK(extension<Params>(*delay)->paramValue(param, value));
		return value;
	};
	const engine::processors::BuiltinInfo* info = engine::processors::findBuiltinPlugin("builtin:delay");
	REQUIRE(info != nullptr);
	const auto parameter = [info](uint32_t id) -> const engine::processors::ParameterInfo&
	{
		return *std::find_if(info->parameters.begin(), info->parameters.end(),
			[id](const engine::processors::ParameterInfo& p) { return p.id == id; });
	};
	CHECK(valueOf(Delay::Time) == 5000.0);
	CHECK(valueOf(Delay::Sync) == 0.0);
	CHECK(valueOf(Delay::PingPong) == 1.0);
	CHECK(valueOf(Delay::Note) == parameter(Delay::Note).defaultValue);
	CHECK(valueOf(Delay::Feedback) == parameter(Delay::Feedback).defaultValue);

	// Playback and parameter.get: a value set comes first, then the state's, then the default, each as loaded.
	const std::map<uint32_t, double> set{{Delay::Time, -5.0}, {Delay::Sync, 0.7}, {Delay::PingPong, std::nan("")}};
	CHECK(BuiltinPlugin::staticValue(parameter(Delay::Time), set, &state) == 1.0);
	CHECK(BuiltinPlugin::staticValue(parameter(Delay::Sync), set, &state) == 1.0);
	CHECK(BuiltinPlugin::staticValue(parameter(Delay::PingPong), set, &state) == 1.0);
	CHECK(BuiltinPlugin::staticValue(parameter(Delay::Note), set, &state) == parameter(Delay::Note).defaultValue);
	CHECK(BuiltinPlugin::staticValue(parameter(Delay::Sync), {}, nullptr) == parameter(Delay::Sync).defaultValue);
}

TEST_CASE("plugin events have one layout with room for namespaces and expression ids", "[unit]")
{
	// The layout is what the IPC copies; the header's static_asserts pin it, this documents it.
	CHECK(sizeof(Event) == 56);
	CHECK(offsetof(Event, space) == 4);
	CHECK(offsetof(Event, type) == 6);
	CHECK(offsetof(Event, flags) == 8);
	CHECK(offsetof(Event, noteId) == 12);
	CHECK(offsetof(Event, param) == 20);
	CHECK(offsetof(Event, value) == 24);
	CHECK(offsetof(Event, expression) == 32);
	CHECK(offsetof(Event, data) == 40);

	const Event event;
	CHECK(event.space == g_coreEventSpace);
	CHECK(event.expression == expressionId(NoteExpression::Volume));

	// The common expressions keep their own ids, below those a plugin defines.
	CHECK(expressionId(NoteExpression::Pressure) == 6);
	CHECK(expressionId(NoteExpression::Pressure) < g_firstPluginExpression);
}

TEST_CASE("plugin event lists count what they drop and keep room for ends", "[unit]")
{
	Event note;
	note.type = EventType::NoteOn;
	note.key = 60;
	Event noteOff = note;
	noteOff.type = EventType::NoteOff;
	Event gestureEnd = paramValue(0, 1, 0.0);
	gestureEnd.type = EventType::ParamGestureEnd;

	EventList list(8, 0, 2);
	CHECK(list.endReserve() == 2);
	for (int i = 0; i < 6; ++i)
		REQUIRE(list.push(note));
	CHECK(list.dropped() == 0);

	// The last two places are kept for events that end something: a lost note off or gesture end leaves a note
	// hanging or touch automation recording.
	CHECK(!list.push(note));
	CHECK(!list.push(paramValue(0, 1, 0.5)));
	CHECK(list.dropped() == 2);
	REQUIRE(list.push(gestureEnd));
	REQUIRE(list.push(noteOff));
	CHECK(list.size() == 8);

	// Full: even an end is dropped now, and counted.
	CHECK(!list.push(noteOff));
	CHECK(list.dropped() == 3);

	// Out of order counts too.
	list.clear();
	CHECK(list.dropped() == 0);
	REQUIRE(list.push(paramValue(5, 1, 0.5)));
	CHECK(!list.push(paramValue(4, 1, 0.5)));
	CHECK(list.dropped() == 1);

	// Events of other namespaces never take the reserve, whatever their type.
	EventList small(2, 0, 1);
	Event foreign = noteOff;
	foreign.space = 7;
	REQUIRE(small.push(note));
	CHECK(!small.push(foreign));
	REQUIRE(small.push(noteOff));

	// The default reserve is an eighth of the capacity.
	CHECK(EventList(64).endReserve() == 8);
	CHECK(EventList(3).endReserve() == 0);
}

namespace
{
	// Which thread a test pretends to be on.
	class TestThreads final : public ThreadCheck
	{
	public:
		bool isMainThread() const noexcept override { return !audio; }
		bool isAudioThread() const noexcept override { return audio; }

		bool audio = false;
	};

	void countViolation(const char* /*message*/, void* context) noexcept
	{
		++*static_cast<int*>(context);
	}
}

TEST_CASE("a checked plugin reports calls on the wrong thread or in the wrong state", "[unit]")
{
	BuiltinFactory factory;
	TestHost host;
	TestThreads threads;
	int handled = 0;
	CheckedPlugin plugin(factory.create("builtin:gainPan", host), threads, &countViolation, &handled);
	CHECK(plugin.lifecycle() == CheckedPlugin::Lifecycle::Created);
	CHECK(plugin.descriptor().id == "builtin:gainPan"); // [any], in every state

	SECTION("the whole lifecycle in order")
	{
		REQUIRE(plugin.init());
		CHECK(plugin.lifecycle() == CheckedPlugin::Lifecycle::Inactive);
		CHECK(extension<Params>(plugin) != nullptr); // the plugin's own extensions
		REQUIRE(plugin.setProcessMode(ProcessMode::Offline));
		REQUIRE(plugin.activate(g_sampleRate, 1, g_frames));
		CHECK(plugin.lifecycle() == CheckedPlugin::Lifecycle::Active);

		threads.audio = true;
		REQUIRE(plugin.startProcessing());
		CHECK(plugin.lifecycle() == CheckedPlugin::Lifecycle::Processing);
		Runner runner(plugin);
		runner.fill(0.5f);
		CHECK(runner.process()[0] == 0.5f);
		plugin.reset();
		plugin.stopProcessing();
		CHECK(plugin.lifecycle() == CheckedPlugin::Lifecycle::Active);

		threads.audio = false;
		plugin.deactivate();
		CHECK(plugin.lifecycle() == CheckedPlugin::Lifecycle::Inactive);
		CHECK(plugin.violations() == 0);
		CHECK(handled == 0);
		CHECK(plugin.lastViolation() == nullptr);
	}

	SECTION("calls in the wrong state are refused and reported")
	{
		CHECK(plugin.extension(Params::extensionId()) == nullptr); // before init
		CHECK(!plugin.activate(g_sampleRate, 1, g_frames));
		CHECK(plugin.violations() == 2);
		CHECK(handled == 2);
		REQUIRE(plugin.lastViolation() != nullptr);
		CHECK(std::string(plugin.lastViolation()).find("activate") != std::string::npos);

		REQUIRE(plugin.init());
		CHECK(!plugin.init()); // twice
		threads.audio = true;
		CHECK(!plugin.startProcessing()); // not active
		Runner runner(plugin);
		runner.process(ProcessStatus::Error); // not processing: the plugin isn't called
		threads.audio = false;
		REQUIRE(plugin.activate(g_sampleRate, 1, g_frames));
		CHECK(!plugin.setProcessMode(ProcessMode::Offline)); // only while inactive: a restart
		CHECK(plugin.violations() == 6);
		CHECK(plugin.lifecycle() == CheckedPlugin::Lifecycle::Active);
		plugin.deactivate();
	}

	SECTION("calls on the wrong thread are refused and reported")
	{
		threads.audio = true;
		CHECK(!plugin.init()); // [main]
		threads.audio = false;
		REQUIRE(plugin.init());
		REQUIRE(plugin.activate(g_sampleRate, 1, g_frames));
		CHECK(!plugin.startProcessing()); // [audio]
		threads.audio = true;
		REQUIRE(plugin.startProcessing());
		plugin.deactivate(); // [main], and still processing
		CHECK(plugin.lifecycle() == CheckedPlugin::Lifecycle::Processing);
		threads.audio = false;
		Runner runner(plugin);
		runner.process(ProcessStatus::Error); // [audio]
		CHECK(plugin.violations() == 4);
		CHECK(handled == 4);
		threads.audio = true;
		plugin.stopProcessing();
		threads.audio = false;
		plugin.deactivate();
		CHECK(plugin.violations() == 4);
	}
}

TEST_CASE("plugin event lists keep their order and carry system exclusive messages", "[unit]")
{
	EventList list(3, 8);
	REQUIRE(list.push(paramValue(5, 0, 1.0)));
	CHECK(!list.push(paramValue(3, 0, 1.0))); // earlier than the last one
	REQUIRE(list.push(paramValue(5, 1, 1.0)));

	const uint8_t sysex[] = {0xf0, 0x7e, 0x7f, 0x06, 0x01, 0xf7};
	REQUIRE(list.pushSysex(9, 0, sysex, sizeof(sysex)));
	CHECK(!list.pushSysex(10, 0, sysex, sizeof(sysex))); // no room for the bytes
	CHECK(!list.push(paramValue(10, 0, 1.0)));           // full
	REQUIRE(list.size() == 3);
	CHECK(list[2].type == EventType::Sysex);
	CHECK(list[2].data[1] == sizeof(sysex));
	CHECK(std::memcmp(list.bytes(list[2]), sysex, sizeof(sysex)) == 0);

	list.clear();
	CHECK(list.empty());
	REQUIRE(list.pushSysex(0, 0, sysex, sizeof(sysex)));
	CHECK(list.bytes(list[0])[0] == 0xf0);
}

TEST_CASE("the mixing effects are built-in plugins with their latency, tail and named values", "[unit]")
{
	BuiltinFactory factory;
	TestHost host;

	SECTION("the limiter reports its look-ahead as latency, the delay and the reverb their tails")
	{
		const std::unique_ptr<Plugin> limiter = createActive(factory, "builtin:limiter", host);
		CHECK(extension<Latency>(*limiter)->latency() == 48); // 1 ms
		CHECK(extension<Tail>(*limiter)->tail() == 48);

		const std::unique_ptr<Plugin> reverb = createActive(factory, "builtin:reverb", host);
		// Predelay 20 ms plus 1.5 times the decay of 2 s.
		CHECK_THAT(static_cast<double>(extension<Tail>(*reverb)->tail()), WithinAbs(3.02 * g_sampleRate, 1.0));

		const std::unique_ptr<Plugin> delay = createActive(factory, "builtin:delay", host);
		Runner runner(*delay, 2); // its side-chain input
		runner.add(paramValue(0, engine::dsp::Delay::Feedback, 100.0));
		runner.process();
		CHECK(extension<Tail>(*delay)->tail() == g_infiniteTail);
	}

	SECTION("stepped parameters, and the names of their values")
	{
		using engine::dsp::Equalizer;
		const std::unique_ptr<Plugin> eq = factory.create("builtin:eq", host);
		REQUIRE(eq->init());
		const Params* params = extension<Params>(*eq);
		REQUIRE(params->paramCount() == Equalizer::g_parameterCount);
		ParamInfo info;
		REQUIRE(params->paramInfo(Equalizer::parameter(0, Equalizer::Type), info));
		CHECK(info.name == "Band 1 type");
		CHECK((info.flags & ParamInfo::Stepped) != 0);
		CHECK((info.flags & ParamInfo::Enum) != 0);
		CHECK(info.maximum == 4.0);
		CHECK(info.stepCount == 4); // the values 0 to 4
		std::string text;
		REQUIRE(params->paramValueToText(info.id, 3.0, text));
		CHECK(text == "Low cut");
		double value = 0.0;
		REQUIRE(params->paramTextToValue(info.id, "High cut", value));
		CHECK(value == 4.0);
		REQUIRE(params->paramValueToText(Equalizer::parameter(0, Equalizer::Frequency), 1000.0, text));
		CHECK(text == "1000.00 Hz");
		REQUIRE(params->paramInfo(Equalizer::parameter(0, Equalizer::Frequency), info));
		CHECK((info.flags & ParamInfo::Stepped) == 0);
		CHECK(info.stepCount == 0);

		const std::unique_ptr<Plugin> dither = factory.create("builtin:dither", host);
		REQUIRE(dither->init());
		REQUIRE(extension<Params>(*dither)->paramInfo(0, info));
		CHECK(info.id == engine::dsp::Dither::Bits);
		CHECK((info.flags & ParamInfo::Stepped) != 0);
		CHECK((info.flags & ParamInfo::Enum) == 0);
		CHECK(info.stepCount == 16); // 8 to 24 bits
		REQUIRE(extension<Params>(*dither)->paramValueToText(info.id, 16.0, text));
		CHECK(text == "16");
	}

	SECTION("an effect sounds the same through the plugin API as a processor, and forgets its past on reset")
	{
		using engine::dsp::Delay;
		const std::unique_ptr<Plugin> plugin = createActive(factory, "builtin:delay", host);
		Runner runner(*plugin, 2); // its side-chain input, which stays silent here
		const std::shared_ptr<engine::graph::Processor> processor = engine::processors::createBuiltin("delay");
		processor->prepareFor(g_sampleRate, g_frames);
		std::vector<float> samples(size_t{2} * g_frames);
		float* const channels[] = {samples.data(), samples.data() + g_frames};
		engine::graph::EventBuffer events(8);
		engine::graph::EventBuffer eventsOut(8);
		const auto change = [&](uint32_t offset, uint32_t id, double value)
		{
			runner.add(paramValue(offset, id, value));
			engine::graph::ProcessEvent event;
			event.offset = offset;
			event.type = engine::graph::ProcessEvent::Type::Parameter;
			event.parameter = id;
			event.parameterValue = value;
			events.add(event);
		};

		std::vector<std::vector<float>> first;
		for (int block = 0; block < 4; ++block)
		{
			if (block == 0)
			{
				change(0, Delay::Time, 1.0); // 48 frames
				change(10, Delay::Feedback, 50.0);
				change(30, Delay::Mix, 60.0);
			}
			const float level = block == 0 ? 0.25f : 0.0f;
			runner.fill(level);
			std::fill(samples.begin(), samples.end(), level);
			const std::vector<float> out = runner.process();
			processor->process({channels, 2, g_frames, events, eventsOut, engine::graph::TransportBlock{}});
			events.clear();
			CHECK(out == samples);
			first.push_back(out);
		}
		const std::vector<float> silence(size_t{2} * g_frames, 0.0f);
		CHECK(first[3] != silence); // echoes of the first block

		(*plugin).reset();
		runner.fill(0.0f);
		CHECK(runner.process() == silence);
	}
}

TEST_CASE("every built-in plugin's stepped parameters have a step for each whole number, and only they", "[unit]")
{
	BuiltinFactory factory;
	TestHost host;
	for (size_t i = 0; i < factory.count(); ++i)
	{
		const std::string& id = factory.descriptor(i).id;
		const std::unique_ptr<Plugin> plugin = factory.create(id, host);
		REQUIRE(plugin);
		REQUIRE(plugin->init());
		const Params* params = extension<Params>(*plugin);
		REQUIRE(params != nullptr);
		for (uint32_t index = 0; index < params->paramCount(); ++index)
		{
			ParamInfo info;
			REQUIRE(params->paramInfo(index, info));
			INFO(id << ", " << info.name);
			const bool stepped = (info.flags & ParamInfo::Stepped) != 0;
			// The host computes a stepped parameter's values as minimum + k * (maximum - minimum) / stepCount.
			CHECK(stepped == (info.stepCount > 0));
			if ((info.flags & ParamInfo::Enum) != 0)
				CHECK(stepped);
			if (stepped)
				CHECK(info.minimum + info.stepCount == info.maximum);
		}
	}
}
