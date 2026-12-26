// SPDX-License-Identifier: GPL-3.0-or-later
// The LV2 adapter (#149, docs/features/lv2-adapter.md) with the bundle in tests/lv2adapter, in process and through a
// plugin host process, and with the LV2 plugins that the machine has installed.
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginscanner.h"
#include "lv2adapter/adaptertest.h"
#include "platform/rt/realtime.h"
#include "plugin/extensions.h"
#include "plugin/remote/proxy.h"
#include "pluginhost/lv2/lv2format.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <lv2/atom/atom.h>

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// CMake passes these; the fallbacks only serve tools that compile this file on its own.
#ifndef GNUBASE_LV2_ADAPTERTEST
#define GNUBASE_LV2_ADAPTERTEST "adaptertest.lv2"
#endif
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase;
using namespace gnubase::engine;

namespace
{
	constexpr uint32_t g_frames = 256;
	constexpr const char* g_effect = "lv2:urn:gnubase:test:effect";
	constexpr const char* g_synth = "lv2:urn:gnubase:test:synth";
	constexpr const char* g_props = "lv2:urn:gnubase:test:props";

	// What the plugins ask of their host.
	class LocalHost final : public plugin::Host,
							public plugin::HostParams,
							public plugin::HostLatency,
							public plugin::HostGui,
							public plugin::HostTimers
	{
	public:
		void requestRestart() override { ++restarts; }
		void requestProcess() override {}
		void requestCallback() override { ++callbacks; }
		void* extension(std::string_view id) override
		{
			return plugin::provide<plugin::HostParams, plugin::HostLatency, plugin::HostGui, plugin::HostTimers>(
				this, id);
		}
		void rescanParams(uint32_t what) override { rescans |= what; }
		void requestParamFlush() override { ++flushes; }
		void latencyChanged() override { ++latencyChanges; }
		bool guiRequestResize(uint32_t width, uint32_t height) override
		{
			resizes.emplace_back(width, height);
			return true;
		}
		bool guiRequestShow() override { return false; }
		bool guiRequestHide() override { return false; }
		void guiClosed(bool destroyed) override { closed += destroyed ? 1 : 0; }
		void guiKeyUnhandled(const plugin::KeyEvent& /*key*/) override {}
		uint32_t registerTimer(uint32_t /*periodMs*/) override { return timer = 7; }
		bool unregisterTimer(uint32_t timerId) override
		{
			if (timerId != timer)
				return false;
			timer = 0;
			return true;
		}

		int restarts = 0;
		int callbacks = 0;
		int flushes = 0;
		int latencyChanges = 0;
		int closed = 0;
		uint32_t rescans = 0;
		uint32_t timer = 0;
		std::vector<std::pair<uint32_t, uint32_t>> resizes;
	};

	template <typename Ext> Ext& ext(plugin::Plugin& plugin)
	{
		auto* const found = plugin::extension<Ext>(plugin);
		REQUIRE(found != nullptr);
		return *found;
	}

	std::map<std::string, plugin::ParamInfo> paramsOf(plugin::Plugin& plugin)
	{
		std::map<std::string, plugin::ParamInfo> params;
		const auto& extension = ext<plugin::Params>(plugin);
		for (uint32_t i = 0; i < extension.paramCount(); ++i)
		{
			plugin::ParamInfo info;
			REQUIRE(extension.paramInfo(i, info));
			params[info.name] = info;
		}
		return params;
	}

	double valueOf(plugin::Plugin& plugin, const std::string& name)
	{
		double value = -1.0;
		CHECK(ext<plugin::Params>(plugin).paramValue(paramsOf(plugin).at(name).id, value));
		return value;
	}

	plugin::Event paramEvent(plugin::Plugin& plugin, const std::string& name, double value, uint32_t offset = 0)
	{
		plugin::Event event;
		event.offset = offset;
		event.type = plugin::EventType::ParamValue;
		event.param = paramsOf(plugin).at(name).id;
		event.value = value;
		return event;
	}

	plugin::Event note(plugin::EventType type, uint32_t offset, int16_t key, double velocity)
	{
		plugin::Event event;
		event.offset = offset;
		event.type = type;
		event.port = 0;
		event.channel = 0;
		event.key = key;
		event.value = velocity;
		return event;
	}

	// FNV-1a, as the adapter hashes a property's URI and a file's path: saved projects depend on it.
	uint32_t fnv1a(std::string_view text)
	{
		uint32_t hash = 2166136261U;
		for (const char c : text)
			hash = (hash ^ static_cast<uint8_t>(c)) * 16777619U;
		return hash;
	}

	// A function that the test bundle's library exports. The adapter has loaded it, and keeps it.
	template <typename Function> Function exported(const char* name)
	{
		void* const library = dlopen((std::filesystem::path(GNUBASE_LV2_ADAPTERTEST) / "adaptertest.so").c_str(),
			RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD);
		REQUIRE(library != nullptr);
		const auto function = reinterpret_cast<Function>(dlsym(library, name));
		dlclose(library);
		REQUIRE(function != nullptr);
		return function;
	}

	lv2test::Hooks& hooks()
	{
		return *exported<lv2test::Hooks* (*)()>("gnubaseTestHooks")();
	}

	bool waitFor(const std::atomic<bool>& flag)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (!flag && std::chrono::steady_clock::now() < deadline)
			std::this_thread::yield();
		return flag;
	}

	std::atomic<int> g_violations{0};

	void countViolation(const char* /*what*/) noexcept
	{
		++g_violations;
	}

	// Buffers for every port of a plugin, and the events and the transport of a block.
	class Block
	{
	public:
		explicit Block(plugin::Plugin& plugin) : m_plugin(plugin)
		{
			for (const bool input : {true, false})
			{
				const auto& ports = ext<plugin::AudioPorts>(plugin);
				std::vector<Port>& own = input ? inputs : outputs;
				for (uint32_t i = 0; i < ports.audioPortCount(input); ++i)
				{
					plugin::AudioPortInfo info;
					REQUIRE(ports.audioPortInfo(input, i, info));
					Port& port = own.emplace_back();
					port.channels.assign(info.channelCount, std::vector<float>(g_frames));
				}
			}
		}

		plugin::ProcessStatus process(const std::vector<plugin::Event>& events = {},
			const std::vector<plugin::TransportSegment>& transport = {plugin::TransportSegment()},
			plugin::ProcessMode mode = plugin::ProcessMode::Offline)
		{
			plugin::EventList in(events.size() + 1, sysex.size(), 0);
			if (!sysex.empty())
				REQUIRE(in.pushSysex(0, 0, sysex.data(), static_cast<uint32_t>(sysex.size())));
			for (const plugin::Event& event : events)
				REQUIRE(in.push(event));
			std::vector<plugin::AudioBuffer> inputBuffers = buffers(inputs);
			std::vector<plugin::AudioBuffer> outputBuffers = buffers(outputs);
			out.clear();
			const plugin::Process process{g_frames, m_time, mode, inputBuffers.data(),
				static_cast<uint32_t>(inputBuffers.size()), outputBuffers.data(),
				static_cast<uint32_t>(outputBuffers.size()), in, out, transport.data(),
				static_cast<uint32_t>(transport.size())};
			m_time += g_frames;
			if (!realtime)
				return m_plugin.process(process);
			const rt::ScopedRealtimeContext context;
			return m_plugin.process(process);
		}

		struct Port
		{
			std::vector<std::vector<float>> channels;
			std::vector<float*> pointers;
		};
		std::vector<Port> inputs;
		std::vector<Port> outputs;
		plugin::EventList out{1024, 65536};
		std::vector<uint8_t> sysex; // a system exclusive message at the start of the blocks
		bool realtime = false;      // for the RT checker

	private:
		static std::vector<plugin::AudioBuffer> buffers(std::vector<Port>& ports)
		{
			std::vector<plugin::AudioBuffer> result;
			for (Port& port : ports)
			{
				port.pointers.clear();
				for (std::vector<float>& channel : port.channels)
					port.pointers.push_back(channel.data());
				result.push_back({port.pointers.data(), static_cast<uint32_t>(port.pointers.size()), 0});
			}
			return result;
		}

		plugin::Plugin& m_plugin;
		int64_t m_time = 0;
	};

	// The test bundle, whose plugins are made in this process.
	struct Fixture
	{
		std::unique_ptr<plugin::Plugin> create(const std::string& id)
		{
			std::unique_ptr<plugin::Plugin> plugin = factory->create(id, host);
			REQUIRE(plugin);
			REQUIRE(plugin->init());
			return plugin;
		}

		static void start(plugin::Plugin& plugin, double sampleRate = 48000.0,
			plugin::ProcessMode mode = plugin::ProcessMode::Offline)
		{
			REQUIRE(plugin.setProcessMode(mode));
			REQUIRE(plugin.activate(sampleRate, 1, g_frames));
			REQUIRE(plugin.startProcessing());
		}

		static void stop(plugin::Plugin& plugin)
		{
			plugin.stopProcessing();
			plugin.deactivate();
		}

		LocalHost host;
		std::unique_ptr<pluginhost::Format> format = pluginhost::makeLv2Format();
		std::unique_ptr<plugin::Factory> factory = format->load(GNUBASE_LV2_ADAPTERTEST);
	};

	plugin::TransportSegment playing(uint32_t offset, int64_t position, double tempo)
	{
		plugin::TransportSegment segment;
		segment.offset = offset;
		segment.transport.flags =
			plugin::Transport::Playing | plugin::Transport::TempoValid | plugin::Transport::MusicalValid;
		segment.transport.position = position;
		segment.transport.tempo = tempo;
		return segment;
	}

	std::vector<uint8_t> stateOf(plugin::Plugin& plugin)
	{
		std::vector<uint8_t> state;
		REQUIRE(ext<plugin::State>(plugin).saveState(state, plugin::StateContext::Project));
		return state;
	}

	void loadState(plugin::Plugin& plugin, const std::vector<uint8_t>& state)
	{
		REQUIRE(ext<plugin::State>(plugin).loadState(state.data(), state.size(), plugin::StateContext::Project));
	}
}

TEST_CASE("an LV2 bundle lists the plugins that GNUbase can run", "[integration]")
{
	Fixture fixture;
	CHECK(fixture.format->handles("/usr/lib/lv2/some.lv2"));
	CHECK(!fixture.format->handles("some.vst3"));
	std::map<std::string, plugin::Descriptor> found;
	for (size_t i = 0; i < fixture.factory->count(); ++i)
		found[fixture.factory->descriptor(i).id] = fixture.factory->descriptor(i);
	REQUIRE(found.size() == 3); // without the one that requires an unknown feature
	const plugin::Descriptor& effect = found.at(g_effect);
	CHECK(effect.format == "lv2");
	CHECK(effect.formatId == "urn:gnubase:test:effect");
	CHECK(effect.name == "Adapter Test Effect");
	CHECK(effect.vendor == "GNUbase");
	CHECK(effect.version == "2.4");
	CHECK(effect.features == std::vector<std::string>{"audio-effect", "delay"});
	CHECK(found.at(g_synth).features == std::vector<std::string>{"instrument"});
	CHECK(found.at(g_props).name == "Adapter Test Properties");
	CHECK(found.at(g_props).version == "1.0");
	CHECK(fixture.factory->create("lv2:urn:gnubase:test:demanding", fixture.host) == nullptr);

	const test::TempDir empty;
	CHECK_THROWS(fixture.format->load(empty.path().u8string()));
}

TEST_CASE("an LV2 plugin's ports become audio ports, note ports and parameters", "[integration]")
{
	Fixture fixture;
	const auto effect = fixture.create(g_effect);
	const auto& ports = ext<plugin::AudioPorts>(*effect);
	REQUIRE(ports.audioPortCount(true) == 2);
	REQUIRE(ports.audioPortCount(false) == 1);
	plugin::AudioPortInfo port;
	REQUIRE(ports.audioPortInfo(true, 0, port));
	CHECK(port.flags == plugin::AudioPortInfo::Main);
	CHECK(port.layout == plugin::ChannelLayout::Stereo);
	REQUIRE(ports.audioPortInfo(true, 1, port));
	CHECK(port.name == "Key");
	CHECK(port.flags == plugin::AudioPortInfo::Optional);
	CHECK(port.layout == plugin::ChannelLayout::Mono);
	CHECK(plugin::extension<plugin::NotePorts>(*effect) == nullptr);

	// The latency and the free-wheeling port are the host's, not the user's.
	const std::map<std::string, plugin::ParamInfo> params = paramsOf(*effect);
	REQUIRE(params.size() == 7);
	using Flags = plugin::ParamInfo::Flags;
	const plugin::ParamInfo& gain = params.at("Gain");
	CHECK(gain.id == 0x1B5426FE); // FNV-1a of "gain": saved projects depend on it
	CHECK(gain.module == "Tone");
	CHECK(gain.maximum == 4.0);
	CHECK(gain.defaultValue == 1.0);
	CHECK(gain.flags == Flags::Automatable);
	const plugin::ParamInfo& mode = params.at("Mode");
	CHECK(mode.flags == (Flags::Automatable | Flags::Stepped | Flags::Enum));
	CHECK(mode.stepCount == 2);
	const plugin::ParamInfo& cutoff = params.at("Cutoff");
	CHECK(cutoff.unit == "Hz");
	CHECK(cutoff.maximum == 24000.0);
	CHECK(cutoff.defaultValue == 12000.0);
	CHECK(cutoff.flags == Flags::Hidden);
	const plugin::ParamInfo& bypass = params.at("Bypass");
	CHECK(bypass.flags == (Flags::Bypass | Flags::Stepped | Flags::Automatable));
	CHECK(bypass.defaultValue == 0.0);
	CHECK(params.at("Level").flags == Flags::ReadOnly);

	const auto& extension = ext<plugin::Params>(*effect);
	std::string text;
	double value = 0.0;
	CHECK((extension.paramValueToText(mode.id, 2.0, text) && text == "Two"));
	CHECK((extension.paramTextToValue(mode.id, "one", value) && value == 1.0));
	CHECK((extension.paramValueToText(cutoff.id, 440.0, text) && text == "440.0 Hz"));
	CHECK((extension.paramTextToValue(cutoff.id, "99999 Hz", value) && value == 24000.0));
	CHECK((extension.paramValueToText(bypass.id, 1.0, text) && text == "On"));
	CHECK(!extension.paramTextToValue(gain.id, "loud", value));
	CHECK(!extension.paramValue(1, value));

	const auto synth = fixture.create(g_synth);
	const auto& notes = ext<plugin::NotePorts>(*synth);
	CHECK(notes.notePortCount(true) == 1);
	CHECK(notes.notePortCount(false) == 1);
	plugin::NotePortInfo info;
	REQUIRE(notes.notePortInfo(true, 0, info));
	CHECK(info.dialects == plugin::NotePortInfo::Midi);
}

TEST_CASE(
	"an LV2 plugin's patch: properties are parameters, set with patch:Set and read with patch:Get", "[integration]")
{
	Fixture fixture;
	const auto props = fixture.create(g_props);
	const std::map<std::string, plugin::ParamInfo> params = paramsOf(*props);
	REQUIRE(params.size() == 9);
	using Flags = plugin::ParamInfo::Flags;
	const plugin::ParamInfo& rate = params.at("Rate");
	CHECK(rate.id == 0x46C4A00DU); // FNV-1a of the property's URI: saved projects depend on it
	CHECK(rate.minimum == 20.0);
	CHECK(rate.maximum == 20000.0);
	CHECK(rate.defaultValue == 440.0);
	CHECK(rate.unit == "Hz");
	CHECK(rate.flags == Flags::Automatable);
	const plugin::ParamInfo& count = params.at("Count");
	CHECK(count.id == 0xE77DCE5EU);
	CHECK(count.flags == (Flags::Automatable | Flags::Stepped));
	CHECK(count.stepCount == 1000);
	CHECK(count.defaultValue == 3.0);
	const plugin::ParamInfo& toggle = params.at("Toggle");
	CHECK(toggle.flags == (Flags::Automatable | Flags::Stepped));
	CHECK(toggle.stepCount == 1);
	CHECK(toggle.defaultValue == 1.0);
	const plugin::ParamInfo& file = params.at("File");
	CHECK(file.id == 0xF2D4F259U);
	CHECK(file.flags == (Flags::Automatable | Flags::File));
	CHECK(file.minimum == 0.0);
	CHECK(file.maximum == 4294967295.0);
	CHECK(params.at("Set Frame").flags == (Flags::ReadOnly | Flags::Stepped));
	CHECK(params.at("Runs").flags == (Flags::ReadOnly | Flags::Stepped));
	// A number the plugin gives no range for has its type's range, not 0 to 1.
	const plugin::ParamInfo& plain = params.at("Plain");
	CHECK(plain.flags == Flags::Automatable);
	CHECK(plain.minimum == -std::numeric_limits<float>::max());
	CHECK(plain.maximum == std::numeric_limits<float>::max());
	const plugin::ParamInfo& plainInt = params.at("Plain Int");
	CHECK(plainInt.flags == (Flags::Automatable | Flags::Stepped));
	CHECK(plainInt.minimum == -2147483648.0);
	CHECK(plainInt.maximum == 2147483647.0);
	CHECK(plainInt.stepCount == 4294967295U); // the whole int range fits
	const plugin::ParamInfo& plainLong = params.at("Plain Long");
	CHECK(plainLong.flags == (Flags::Automatable | Flags::Stepped));
	CHECK(plainLong.minimum == -9223372036854775808.0);
	CHECK(plainLong.maximum == 9223372036854775807.0);
	CHECK(plainLong.stepCount == 4294967295U); // clamped: the long range doesn't fit

	// Texts: a number with its unit, On/Off for a boolean, and for a file the path, with the hash of it as the value.
	auto& extension = ext<plugin::Params>(*props);
	std::string text;
	double value = 0.0;
	CHECK((extension.paramValueToText(rate.id, 440.0, text) && text == "440.0 Hz"));
	CHECK((extension.paramTextToValue(rate.id, "880 Hz", value) && value == 880.0));
	CHECK((extension.paramValueToText(toggle.id, 1.0, text) && text == "On"));
	CHECK((extension.paramTextToValue(toggle.id, "off", value) && value == 0.0));
	const std::string defaultPath = "/usr/share/sounds/gnubase-test.wav";
	const auto defaultHash = static_cast<double>(0xC2ED1BFEU); // FNV-1a of the path
	CHECK((extension.paramTextToValue(file.id, defaultPath, value) && value == defaultHash));
	CHECK((extension.paramValueToText(file.id, defaultHash, text) && text == defaultPath));

	// Activating asks the values with patch:Get; the answers come back as output events that aren't recorded, with the
	// default state's values rather than lv2:default's.
	Fixture::start(*props);
	Block block(*props);
	CHECK(block.process() == plugin::ProcessStatus::Continue);
	std::map<uint32_t, plugin::Event> reported;
	for (const plugin::Event& event : block.out)
		reported[event.param] = event;
	CHECK(reported.at(rate.id).value == 880.0);
	CHECK(reported.at(rate.id).flags == plugin::Event::DontRecord);
	CHECK(reported.at(count.id).value == 7.0);
	CHECK(reported.at(toggle.id).value == 0.0);
	CHECK(reported.at(file.id).value == defaultHash);
	CHECK(reported.at(params.at("Runs").id).value == 1.0);
	CHECK(valueOf(*props, "Rate") == 880.0);
	CHECK(valueOf(*props, "File") == defaultHash);
	CHECK((extension.paramValueToText(file.id, valueOf(*props, "File"), text) && text == defaultPath));

	// A change goes to the plugin as a patch:Set at its frame, without splitting the block: one run() for it. An
	// integer's value is rounded, not cut off: 2.9 reaches the plugin as 3, which it confirms.
	CHECK(block.process({paramEvent(*props, "Rate", 1000.0, 100), paramEvent(*props, "Count", 2.9, 120),
			  paramEvent(*props, "Toggle", 1.0, 150)}) == plugin::ProcessStatus::Continue);
	reported.clear();
	for (const plugin::Event& event : block.out)
		reported[event.param] = event;
	CHECK(reported.at(params.at("Set Frame").id).value == 150.0); // the frame of the last patch:Set
	CHECK(reported.at(params.at("Runs").id).value == 2.0);        // one run() for the block
	CHECK(reported.at(count.id).value == 3.0);                    // the plugin's confirmation of the rounded value
	CHECK(valueOf(*props, "Rate") == 1000.0);
	CHECK(valueOf(*props, "Count") == 3.0);
	CHECK(valueOf(*props, "Toggle") == 1.0);

	// A file is set through the path's text: the value is the hash of the path, and the plugin gets the path.
	const std::string chosen = "/home/user/samples/piano.wav";
	REQUIRE(extension.paramTextToValue(file.id, chosen, value));
	const double chosenHash = value;
	CHECK(block.process({paramEvent(*props, "File", chosenHash, 50)}) == plugin::ProcessStatus::Continue);
	reported.clear();
	for (const plugin::Event& event : block.out)
		reported[event.param] = event;
	CHECK(reported.at(params.at("Set Frame").id).value == 50.0);
	CHECK(valueOf(*props, "File") == chosenHash);
	CHECK((extension.paramValueToText(file.id, chosenHash, text) && text == chosen));

	// The state holds the properties, a file as its path.
	const std::vector<uint8_t> state = stateOf(*props);
	const std::string stateText(state.begin(), state.end());
	CHECK(stateText.find("urn:gnubase:test:rate") != std::string::npos);
	CHECK(stateText.find(chosen) != std::string::npos);

	// A fresh instance that loads the state gets the values back with patch:Get when it is activated.
	const auto other = fixture.create(g_props);
	loadState(*other, state);
	Fixture::start(*other);
	Block otherBlock(*other);
	CHECK(otherBlock.process() == plugin::ProcessStatus::Continue);
	CHECK(valueOf(*other, "Rate") == 1000.0);
	CHECK(valueOf(*other, "Toggle") == 1.0);
	CHECK(valueOf(*other, "File") == chosenHash);
	CHECK((ext<plugin::Params>(*other).paramValueToText(file.id, valueOf(*other, "File"), text) && text == chosen));
	Fixture::stop(*other);

	// While the plugin doesn't process, a flush sets a property, and the next block sends it: the plugin's state
	// then holds the flushed value.
	const auto idle = fixture.create(g_props);
	plugin::EventList in(2);
	plugin::EventList none(2);
	REQUIRE(in.push(paramEvent(*idle, "Rate", 1234.5)));
	ext<plugin::Params>(*idle).flushParams(in, none);
	CHECK(valueOf(*idle, "Rate") == 1234.5);
	Fixture::start(*idle);
	Block idleBlock(*idle);
	idleBlock.process();
	CHECK(valueOf(*idle, "Rate") == 1234.5);
	const std::vector<uint8_t> idleState = stateOf(*idle);
	const std::string idleText(idleState.begin(), idleState.end());
	CHECK(idleText.find("1234.5") != std::string::npos); // the plugin got the flushed value
	Fixture::stop(*idle);
	Fixture::stop(*props);

	// Property changes on the audio thread don't allocate.
	const auto rtProps = fixture.create(g_props);
	Fixture::start(*rtProps);
	Block rtBlock(*rtProps);
	rtBlock.realtime = true;
	REQUIRE(ext<plugin::Params>(*rtProps).paramTextToValue(file.id, chosen, value));
	const rt::ViolationHandler previous = rt::setViolationHandler(&countViolation);
	g_violations = 0;
	CHECK(rtBlock.process({paramEvent(*rtProps, "Rate", 500.0, 10), paramEvent(*rtProps, "File", chosenHash, 20)}) ==
		plugin::ProcessStatus::Continue);
	rt::setViolationHandler(previous);
	CHECK(g_violations.load() == 0);
	Fixture::stop(*rtProps);
}

TEST_CASE("an LV2 plugin's atom sequence is in the order of its frames, and its files stay known", "[integration]")
{
	Fixture fixture;
	const auto props = fixture.create(g_props);
	const std::map<std::string, plugin::ParamInfo> params = paramsOf(*props);
	const plugin::ParamInfo& file = params.at("File");
	auto& extension = ext<plugin::Params>(*props);

	// Right after the activation, one block with a transport change (a loop jump), a note and a property change
	// behind them: the patch:Gets and the waiting patch:Sets come first at frame 0, and each event after the ones
	// with earlier frames, in the one sequence the control port carries.
	Fixture::start(*props);
	Block block(*props);
	const std::vector<plugin::TransportSegment> jump{playing(0, 0, 120.0), playing(40, 96, 120.0)};
	CHECK(block.process({note(plugin::EventType::NoteOn, 100, 60, 1.0), paramEvent(*props, "Rate", 500.0, 150)},
			  jump) == plugin::ProcessStatus::Continue);
	const auto& log = hooks().atomLog;
	const size_t logged = hooks().atomLogSize;
	REQUIRE(logged == 13); // 9 patch:Gets, 2 positions, a note, a patch:Set
	for (size_t i = 1; i < logged; ++i)
		CHECK(log[i].frame >= log[i - 1].frame); // the order of the frames
	for (size_t i = 0; i < 9; ++i)
		CHECK((log[i].kind == 3 && log[i].frame == 0)); // the patch:Gets first, at frame 0
	CHECK((log[9].kind == 4 && log[9].frame == 0));     // the transport's start
	CHECK((log[10].kind == 4 && log[10].frame == 40));  // the loop jump
	CHECK((log[11].kind == 1 && log[11].frame == 100)); // the note
	CHECK((log[12].kind == 2 && log[12].frame == 150)); // the patch:Set, after the transport's changes
	CHECK(valueOf(*props, "Rate") == 500.0);

	// A change that waits for a block doesn't overwrite a state that is loaded while no block runs: the slot's
	// change goes with a flush, a preset comes, and the first block asks with patch:Get and sends no patch:Set.
	Fixture::stop(*props);
	const auto other = fixture.create(g_props);
	Fixture::start(*other);
	Block otherBlock(*other);
	otherBlock.process({paramEvent(*other, "Rate", 1000.0, 10)});
	const std::vector<uint8_t> state = stateOf(*other);
	Fixture::stop(*other);
	const auto idle = fixture.create(g_props);
	plugin::EventList in(2);
	plugin::EventList none(2);
	REQUIRE(in.push(paramEvent(*idle, "Rate", 1234.5)));
	ext<plugin::Params>(*idle).flushParams(in, none);
	CHECK(valueOf(*idle, "Rate") == 1234.5);
	loadState(*idle, state);
	Fixture::start(*idle);
	Block idleBlock(*idle);
	idleBlock.process();
	CHECK(valueOf(*idle, "Rate") == 1000.0); // the state's value won, asked with patch:Get
	const auto& idleLog = hooks().atomLog;
	for (size_t i = 0; i < hooks().atomLogSize; ++i)
		CHECK(idleLog[i].kind != 2); // no patch:Set waited over the restored state
	Fixture::stop(*idle);

	// A change that waits for a block is in the state saved before any block runs, a file as its path: the slot
	// is off, the file is set, and the project is saved without playing. The plugin loads its file in its worker,
	// so the waiting patch:Set's work has to run at once for the one run(0) before the state is saved.
	const auto offline = fixture.create(g_props);
	const std::string chosen = "/home/user/samples/offline.wav";
	double chosenHash = 0.0;
	REQUIRE(ext<plugin::Params>(*offline).paramTextToValue(file.id, chosen, chosenHash));
	plugin::EventList in2(2);
	plugin::EventList none2(2);
	REQUIRE(in2.push(paramEvent(*offline, "File", chosenHash)));
	ext<plugin::Params>(*offline).flushParams(in2, none2);
	const int workBefore = hooks().workRuns.load();
	const std::vector<uint8_t> saved = stateOf(*offline); // no block ran: capture() gives the waiting value with run(0)
	const std::string savedText(saved.begin(), saved.end());
	CHECK(savedText.find(chosen) != std::string::npos);
	CHECK(hooks().workRuns.load() > workBefore); // the file went through the worker, before the save
	const auto fresh = fixture.create(g_props);
	loadState(*fresh, saved);
	Fixture::start(*fresh);
	Block freshBlock(*fresh);
	freshBlock.process();
	CHECK(valueOf(*fresh, "File") == chosenHash); // the path came back with the patch:Get's answer
	std::string freshText;
	CHECK((ext<plugin::Params>(*fresh).paramValueToText(file.id, chosenHash, freshText) && freshText == chosen));
	Fixture::stop(*fresh);

	// Every path stays known while the plugin lives, however many files are set: the tenth one's hash still has
	// its text, and a value that is no file's hash is ignored, sent to the plugin as nothing.
	std::vector<std::pair<double, std::string>> files;
	for (int i = 0; i < 10; ++i)
	{
		const std::string path = "/home/user/samples/file" + std::to_string(i) + ".wav";
		double hash = 0.0;
		REQUIRE(extension.paramTextToValue(file.id, path, hash));
		files.emplace_back(hash, path);
	}
	for (const auto& [hash, path] : files)
	{
		std::string text;
		CHECK(extension.paramValueToText(file.id, hash, text));
		CHECK(text == path);
	}
	Block pathBlock(*props);
	Fixture::start(*props);
	CHECK(pathBlock.process({paramEvent(*props, "File", 12345.0, 60)}) == plugin::ProcessStatus::Continue);
	for (size_t i = 0; i < hooks().atomLogSize; ++i)
		CHECK(hooks().atomLog[i].kind != 2); // no path for that value: nothing was sent

	// Paths the plugin itself reports stay known too, however many: it reports six of them, one per block — more
	// than the four intake slots — and each is taken into the list on the main thread between the blocks.
	constexpr int reported = 6;
	CHECK(pathBlock.process({paramEvent(*props, "Plain Int", static_cast<double>(reported), 0)}) ==
		plugin::ProcessStatus::Continue);
	for (int i = 0; i < reported; ++i)
	{
		CHECK(pathBlock.process() == plugin::ProcessStatus::Continue);
		std::string sink;
		CHECK(extension.paramValueToText(file.id, 0.0, sink)); // the main thread takes the reported path in
	}
	for (int i = 0; i < reported; ++i)
	{
		const std::string path = "/home/user/samples/report" + std::to_string(i) + ".wav";
		const auto hash = static_cast<double>(fnv1a(path));
		std::string text;
		CHECK(extension.paramValueToText(file.id, hash, text));
		CHECK(text == path);
	}
	Fixture::stop(*props);
}

TEST_CASE("an LV2 effect gets its parameters at their frames and its side-chain", "[integration]")
{
	Fixture fixture;
	const auto effect = fixture.create(g_effect);
	Fixture::start(*effect);
	Block block(*effect);
	for (std::vector<float>& channel : block.inputs[0].channels)
		std::fill(channel.begin(), channel.end(), 0.25f);
	std::fill(block.inputs[1].channels[0].begin(), block.inputs[1].channels[0].end(), 0.125f);

	// A change starts a new run() at its frame, but not sooner than 32 frames after the last one, and one in the last
	// frames too.
	CHECK(block.process({paramEvent(*effect, "Gain", 2.0, 100), paramEvent(*effect, "Gain", 3.0, 110),
			  paramEvent(*effect, "Gain", 0.0, 250)}) == plugin::ProcessStatus::ContinueIfNotQuiet);
	const std::vector<float>& out = block.outputs[0].channels[1];
	CHECK(out[99] == 0.375f);
	CHECK(out[100] == 0.625f);
	CHECK(out[131] == 0.625f);
	CHECK(out[132] == 0.875f);
	CHECK(out[249] == 0.875f);
	CHECK(out[250] == 0.125f);
	CHECK(valueOf(*effect, "Gain") == 0.0);

	// The output controls come back as parameter values that aren't recorded.
	std::map<uint32_t, plugin::Event> reported;
	for (const plugin::Event& event : block.out)
		reported[event.param] = event;
	const uint32_t level = paramsOf(*effect).at("Level").id;
	REQUIRE(reported.count(level) == 1);
	CHECK(reported.at(level).value == 0.125);
	CHECK(reported.at(level).flags == plugin::Event::DontRecord);
	CHECK(valueOf(*effect, "Offline") == 1.0);

	// lv2:enabled is the opposite of a bypass.
	block.process({paramEvent(*effect, "Bypass", 1.0)});
	CHECK(out[0] == 0.25f);
	CHECK(valueOf(*effect, "Bypass") == 1.0);

	// Without its side-chain, the plugin gets silence there.
	block.inputs.pop_back();
	block.process({paramEvent(*effect, "Bypass", 0.0), paramEvent(*effect, "Gain", 1.0)}, {plugin::TransportSegment()},
		plugin::ProcessMode::Realtime);
	CHECK(out[0] == 0.25f);
	CHECK(valueOf(*effect, "Offline") == 0.0);
	Fixture::stop(*effect);

	// While it doesn't process, a flush sets the parameters.
	plugin::EventList in(2);
	plugin::EventList none(2);
	REQUIRE(in.push(paramEvent(*effect, "Gain", 99.0)));
	ext<plugin::Params>(*effect).flushParams(in, none);
	CHECK(valueOf(*effect, "Gain") == 4.0);
}

TEST_CASE(
	"an LV2 instrument gets notes at their frames, the transport when it changes, and sends MIDI", "[integration]")
{
	Fixture fixture;
	const auto synth = fixture.create(g_synth);
	Fixture::start(*synth);
	Block block(*synth);
	using plugin::EventType;
	CHECK(block.process({note(EventType::NoteOn, 10, 60, 1.0), note(EventType::NoteOff, 200, 60, 0.0)},
			  {playing(0, 0, 120.0)}) == plugin::ProcessStatus::Continue);
	const std::vector<float>& out = block.outputs[0].channels[0];
	CHECK(out[9] == 0.0f);
	CHECK(out[10] == 1.0f);
	CHECK(out[199] == 1.0f);
	CHECK(out[200] == 0.0f);
	std::vector<plugin::Event> midi;
	for (const plugin::Event& event : block.out)
		if (event.type == EventType::Midi)
			midi.push_back(event);
	REQUIRE(midi.size() == 2);
	CHECK(midi[0].offset == 10);
	CHECK(midi[0].data[0] == 0x7F4890U); // note on, an octave higher
	CHECK(midi[1].offset == 200);
	CHECK((midi[1].data[0] & 0xFFFFU) == 0x4880U);

	CHECK(valueOf(*synth, "Tempo") == 120.0);
	CHECK(valueOf(*synth, "Positions") == 1.0);
	block.process({}, {playing(0, g_frames, 120.0)}); // as expected
	CHECK(valueOf(*synth, "Positions") == 1.0);
	// A jump and another tempo in the middle of the block.
	block.process({}, {playing(0, int64_t{2} * g_frames, 120.0), playing(64, 1000, 90.0)});
	CHECK(valueOf(*synth, "Positions") == 2.0);
	CHECK(valueOf(*synth, "Tempo") == 90.0);

	// A reset ends the notes.
	block.process({note(EventType::NoteOn, 0, 60, 1.0)}, {playing(0, 1000 + 192, 90.0)});
	CHECK(out[g_frames - 1] == 1.0f);
	plugin::Plugin& instrument = *synth; // not the pointer's reset()
	instrument.reset();
	block.process();
	CHECK(out[g_frames - 1] == 0.0f);

	// System exclusive messages go in and come out whole.
	block.sysex = {0xF0, 0x7D, 1, 2, 3, 4, 5, 0xF7};
	block.process();
	std::vector<uint8_t> received;
	for (const plugin::Event& event : block.out)
		if (event.type == EventType::Sysex)
			received.assign(block.out.bytes(event), block.out.bytes(event) + event.data[1]);
	CHECK(received == block.sysex);
	block.sysex.clear();

	// One note-off may end every voice.
	std::vector<plugin::Event> chord;
	chord.reserve(128);
	for (int16_t key = 0; key < 128; ++key)
		chord.push_back(note(EventType::NoteOn, 0, key, 1.0));
	block.process(chord);
	plugin::Event all = note(EventType::NoteOff, 0, -1, 0.0);
	all.channel = -1;
	block.process({all});
	CHECK(std::count_if(block.out.begin(), block.out.end(), [](const plugin::Event& event)
			  { return event.type == EventType::Midi && (event.data[0] & 0xF0U) == 0x80U; }) == 128);
	Fixture::stop(*synth);
}

TEST_CASE(
	"an LV2 plugin processes notes, parameter changes, transport changes and work without allocating", "[integration]")
{
	Fixture fixture;
	const auto synth = fixture.create(g_synth);
	Fixture::start(*synth, 48000.0, plugin::ProcessMode::Realtime);
	Block block(*synth);
	block.realtime = true;
	auto& params = ext<plugin::Params>(*synth);
	plugin::EventList flushIn(4);
	plugin::EventList flushOut(4);
	const rt::ViolationHandler previous = rt::setViolationHandler(&countViolation);
	g_violations = 0;
	for (int i = 1; i <= 4; ++i)
	{
		// Each sample number is a request to the worker.
		CHECK(block.process({note(plugin::EventType::NoteOn, 0, 60, 1.0), paramEvent(*synth, "Sample", 2.0 * i, 40),
								note(plugin::EventType::NoteOff, 200, 60, 0.0)},
				  {playing(0, i * int64_t{1000}, 120.0), playing(64, 0, 90.0 + i)},
				  plugin::ProcessMode::Realtime) == plugin::ProcessStatus::Continue);
		flushIn.clear();
		REQUIRE(flushIn.push(paramEvent(*synth, "Sample", (2.0 * i) + 1.0)));
		const rt::ScopedRealtimeContext context;
		params.flushParams(flushIn, flushOut);
	}
	rt::setViolationHandler(previous);
	CHECK(g_violations.load() == 0);
	CHECK(valueOf(*synth, "Sample") == 9.0);
	CHECK(valueOf(*synth, "Tempo") == 94.0);
	Fixture::stop(*synth);
}

TEST_CASE("an LV2 plugin's work runs at once offline and on its thread in real time", "[integration]")
{
	Fixture fixture;
	const auto synth = fixture.create(g_synth);
	Fixture::start(*synth);
	Block block(*synth);
	block.process({paramEvent(*synth, "Sample", 5.0)});
	block.process(); // the plugin shows in run() what it got after the last one
	CHECK(valueOf(*synth, "Loaded") == 10.0);
	Fixture::stop(*synth);

	Fixture::start(*synth, 48000.0, plugin::ProcessMode::Realtime);
	block.process({paramEvent(*synth, "Sample", 6.0)}, {plugin::TransportSegment()}, plugin::ProcessMode::Realtime);
	const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
	while (valueOf(*synth, "Loaded") != 12.0 && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::yield();
		block.process({}, {plugin::TransportSegment()}, plugin::ProcessMode::Realtime);
	}
	CHECK(valueOf(*synth, "Loaded") == 12.0);
	Fixture::stop(*synth);
}

TEST_CASE("an LV2 plugin is not activated or deactivated while its worker works", "[integration]")
{
	Fixture fixture;
	auto synth = fixture.create(g_synth);
	const auto start = [&synth] { Fixture::start(*synth, 48000.0, plugin::ProcessMode::Realtime); };
	const auto startWork = [&synth](double sample)
	{
		Block(*synth).process(
			{paramEvent(*synth, "Sample", sample)}, {plugin::TransportSegment()}, plugin::ProcessMode::Realtime);
		REQUIRE(waitFor(hooks().working));
	};
	plugin::EventList in(2);
	plugin::EventList out(2);
	REQUIRE(in.push(paramEvent(*synth, "Sample", 5.0)));
	ext<plugin::Params>(*synth).flushParams(in, out);
	hooks().pause = 20;

	start(); // asks for the sample in the block that measures the latency
	CHECK(!hooks().overlapped.exchange(false));
	startWork(6.0);
	Fixture::stop(*synth);
	CHECK(!hooks().overlapped.exchange(false));
	start();
	startWork(7.0);
	synth = nullptr;
	CHECK(!hooks().overlapped.exchange(false));
	hooks().pause = 0;
}

TEST_CASE(
	"an LV2 plugin gets the parameter changes and ends the notes of blocks that came while its state was restored",
	"[integration]")
{
	Fixture fixture;
	const auto synth = fixture.create(g_synth);
	auto& presets = ext<plugin::Presets>(*synth);
	const plugin::PresetInfo preset = presets.presets().at(0); // sets no parameter
	Fixture::start(*synth);
	Block block(*synth);
	const std::vector<float>& out = block.outputs[0].channels[0];
	const auto duringRestore = [&](const auto& call)
	{
		hooks().holdRestore = true;
		std::atomic<bool> loaded{false};
		std::thread loading([&] { loaded = presets.loadPreset(preset); });
		const bool restoring = waitFor(hooks().restoring);
		if (restoring)
			call();
		hooks().holdRestore = false;
		loading.join();
		CHECK(restoring);
		CHECK(loaded.load());
	};

	block.process({note(plugin::EventType::NoteOn, 0, 60, 1.0)});
	CHECK(out[g_frames - 1] == 1.0f);
	duringRestore([&] { block.process(); });
	CHECK(out[g_frames - 1] == 0.0f);
	block.process();
	CHECK(out[g_frames - 1] == 1.0f); // nothing for the note was lost
	duringRestore(
		[&]
		{
			block.process({note(plugin::EventType::NoteOff, 5, 60, 0.0), paramEvent(*synth, "Sample", 8.0, 7),
				paramEvent(*synth, "Sample", 9.0, 100)});
		});
	block.process();
	CHECK(out[0] == 0.0f);
	CHECK(out[g_frames - 1] == 0.0f);
	CHECK(valueOf(*synth, "Sample") == 9.0);

	const auto flush = [&](double sample)
	{
		plugin::EventList in(2);
		plugin::EventList none(2);
		REQUIRE(in.push(paramEvent(*synth, "Sample", sample)));
		ext<plugin::Params>(*synth).flushParams(in, none);
	};
	duringRestore([&] { flush(11.0); });
	block.process();
	CHECK(valueOf(*synth, "Sample") == 11.0);

	// Without another block, the change is there once the plugin is inactive.
	duringRestore([&] { flush(12.0); });
	Fixture::stop(*synth);
	CHECK(valueOf(*synth, "Sample") == 12.0);
}

TEST_CASE("an LV2 plugin's state has its controls and its own data, also at another sample rate", "[integration]")
{
	Fixture fixture;
	const auto synth = fixture.create(g_synth);
	Fixture::start(*synth);
	Block block(*synth);
	block.process({paramEvent(*synth, "Sample", 21.0)});
	const std::vector<uint8_t> state = stateOf(*synth);
	const std::string text(state.begin(), state.end());
	CHECK(text.find("urn:gnubase:test:loaded") != std::string::npos);
	Fixture::stop(*synth);

	const auto other = fixture.create(g_synth);
	loadState(*other, state);
	CHECK(valueOf(*other, "Sample") == 21.0);
	CHECK(stateOf(*other) == state); // with the sample's data, which comes from the worker
	// Another sample rate makes a new instance, which gets the state.
	Fixture::start(*other, 96000.0);
	Block otherBlock(*other);
	CHECK(stateOf(*other) == state);
	otherBlock.process();
	CHECK(valueOf(*other, "Sample Rate") == 96000.0);
	CHECK(valueOf(*other, "Sample") == 21.0);
	CHECK(valueOf(*other, "Loaded") == 42.0);
	// Loading while it processes is safe too.
	loadState(*other, state);
	otherBlock.process();
	otherBlock.process();
	CHECK(valueOf(*other, "Loaded") == 42.0);
	CHECK(stateOf(*other) == state);
	Fixture::stop(*other);

	const auto effect = fixture.create(g_effect);
	auto& extension = ext<plugin::State>(*effect);
	CHECK(!extension.loadState(state.data(), state.size(), plugin::StateContext::Project)); // the synth's
	const std::string broken = "no Turtle";
	CHECK(!extension.loadState(
		reinterpret_cast<const uint8_t*>(broken.data()), broken.size(), plugin::StateContext::Project));
	CHECK(!extension.loadState(nullptr, 0, plugin::StateContext::Project));
}

TEST_CASE("an LV2 plugin's presets are listed and loaded", "[integration]")
{
	Fixture fixture;
	const auto effect = fixture.create(g_effect);
	auto& presets = ext<plugin::Presets>(*effect);
	const std::vector<plugin::PresetInfo> found = presets.presets();
	REQUIRE(found.size() == 1);
	CHECK(found[0].name == "Loud");
	CHECK(found[0].category == "Test Bank");
	CHECK(found[0].key == "urn:gnubase:test:loud");
	REQUIRE(presets.loadPreset(found[0]));
	CHECK(valueOf(*effect, "Gain") == 3.0);
	CHECK(valueOf(*effect, "Mode") == 2.0);
	CHECK(fixture.host.rescans == plugin::HostParams::Values);

	const auto synth = fixture.create(g_synth);
	auto& synthPresets = ext<plugin::Presets>(*synth);
	REQUIRE(synthPresets.presets().size() == 1);
	// Its default state comes first, with state:loadDefaultState.
	Fixture::start(*synth);
	Block(*synth).process();
	CHECK(valueOf(*synth, "Loaded") == 2.0);
	Fixture::stop(*synth);
	CHECK(!synthPresets.loadPreset(found[0])); // the effect's
	REQUIRE(synthPresets.loadPreset(synthPresets.presets()[0]));
	Fixture::start(*synth, 96000.0); // a new instance, which gets the preset too
	Block(*synth).process();
	CHECK(valueOf(*synth, "Loaded") == 6.0); // 7 / 2 * 2
	Fixture::stop(*synth);
}

TEST_CASE("an LV2 plugin's latency is known when it is active, and a new one restarts it", "[integration]")
{
	Fixture fixture;
	const auto effect = fixture.create(g_effect);
	Fixture::start(*effect);
	CHECK(ext<plugin::Latency>(*effect).latency() == 16);
	Block block(*effect);
	block.process();
	CHECK(fixture.host.callbacks == 0);
	block.process({paramEvent(*effect, "Delay", 100.0)});
	CHECK(fixture.host.callbacks == 1);
	effect->onMainThread();
	CHECK(fixture.host.latencyChanges == 1);
	CHECK(fixture.host.restarts == 1);
	Fixture::stop(*effect);
	Fixture::start(*effect);
	CHECK(ext<plugin::Latency>(*effect).latency() == 100);
	CHECK(ext<plugin::Tail>(*effect).tail() == plugin::g_infiniteTail);
	Fixture::stop(*effect);
}

TEST_CASE("an LV2 editor lives in its parent window and exchanges values with its plugin", "[integration]")
{
	Fixture fixture;
	const auto synth = fixture.create(g_synth);
	CHECK(plugin::extension<plugin::Gui>(*synth) == nullptr);

	const auto effect = fixture.create(g_effect);
	auto& gui = ext<plugin::Gui>(*effect);
	CHECK(gui.guiIsApiSupported(plugin::WindowApi::X11, false));
	CHECK(!gui.guiIsApiSupported(plugin::WindowApi::X11, true));
	CHECK(!gui.guiIsApiSupported(plugin::WindowApi::Wayland, false));
	REQUIRE(gui.guiCreate(plugin::WindowApi::X11, false));
	CHECK(gui.guiSetScale(1.5));
	CHECK(!gui.guiShow());
	REQUIRE(gui.guiSetParent({plugin::WindowApi::X11, 4711, {}}));
	CHECK(gui.guiShow());

	const auto current = exported<lv2test::Editor* (*)()>("gnubaseTestEditor");
	lv2test::Editor* const editor = current();
	REQUIRE(editor != nullptr);
	CHECK(editor->parent == 4711);
	CHECK(editor->gainPort == 5);
	CHECK(editor->unknownPort == LV2UI_INVALID_PORT_INDEX);
	CHECK(fixture.host.resizes == std::vector<std::pair<uint32_t, uint32_t>>{{320, 200}});
	uint32_t width = 0;
	uint32_t height = 0;
	CHECK((gui.guiSize(width, height) && width == 320 && height == 200));
	CHECK(gui.guiCanResize());
	CHECK((gui.guiSetSize(400, 300) && editor->width == 400 && editor->height == 300));

	// The timer tells it the values and lets it draw.
	REQUIRE(fixture.host.timer != 0);
	auto& timers = ext<plugin::Timers>(*effect);
	timers.timerFired(fixture.host.timer);
	CHECK(editor->idles == 1);
	CHECK(editor->values[5] == 1.0f);
	CHECK(editor->values[8] == 1.0f); // lv2:enabled as the plugin has it

	// What the user does reaches the plugin and the host as a gesture.
	Fixture::start(*effect);
	Block block(*effect);
	std::fill(block.inputs[0].channels[0].begin(), block.inputs[0].channels[0].end(), 1.0f);
	const float gain = 2.0f;
	editor->touch->touch(editor->touch->handle, 5, true);
	editor->write(editor->controller, 5, sizeof(gain), 0, &gain);
	editor->touch->touch(editor->touch->handle, 5, false);
	editor->write(editor->controller, 99, sizeof(gain), 0, &gain); // no such port
	CHECK(fixture.host.flushes == 3);
	block.process();
	CHECK(block.outputs[0].channels[0][0] == 2.0f);
	REQUIRE(block.out.size() >= 3);
	CHECK(block.out[0].type == plugin::EventType::ParamGestureBegin);
	CHECK((block.out[1].type == plugin::EventType::ParamValue && block.out[1].value == 2.0));
	CHECK(block.out[2].type == plugin::EventType::ParamGestureEnd);
	timers.timerFired(fixture.host.timer);
	CHECK(editor->values[5] == 2.0f);
	CHECK(editor->values[12] == 2.0f); // the level

	// Atoms go to the plugin, which sends them back.
	const auto urid = [editor](const char* uri) { return editor->map->map(editor->map->handle, uri); };
	const uint32_t transfer = urid(LV2_ATOM__eventTransfer);
	const LV2_Atom_Int message{{sizeof(int32_t), urid(LV2_ATOM__Int)}, 42};
	editor->write(editor->controller, 14, sizeof(LV2_Atom), transfer, &message); // cut off
	block.process();
	timers.timerFired(fixture.host.timer);
	CHECK(editor->atom.empty());
	editor->write(editor->controller, 14, sizeof(message), transfer, &message);
	block.process();
	timers.timerFired(fixture.host.timer);
	CHECK(editor->atomPort == 15);
	CHECK(editor->atomFormat == transfer);
	REQUIRE(editor->atom.size() == sizeof(message));
	CHECK(std::memcmp(editor->atom.data(), &message, sizeof(message)) == 0);

	// The user closes the editor.
	editor->closing = true;
	timers.timerFired(fixture.host.timer);
	CHECK(current() == nullptr);
	CHECK(fixture.host.closed == 1);
	CHECK(fixture.host.timer == 0);

	// Another sample rate makes another instance, which the open editor doesn't know.
	REQUIRE(gui.guiCreate(plugin::WindowApi::X11, false));
	REQUIRE(gui.guiSetParent({plugin::WindowApi::X11, 4711, {}}));
	Fixture::stop(*effect);
	Fixture::start(*effect, 44100.0);
	CHECK(current() == nullptr);
	CHECK(fixture.host.closed == 2);
	Fixture::stop(*effect);
}

TEST_CASE("LV2 plugins are scanned and run in plugin host processes", "[integration]")
{
	Engine engine;
	Client client(engine);
	engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
	REQUIRE(client.call("plugins.scan", {{"paths", Json::array({GNUBASE_LV2_ADAPTERTEST})}}).ok());
	const std::optional<Json> scanned = test::waitForEvent(client, "plugins.scanned");
	REQUIRE(scanned.has_value());
	const Json file = scanned.value_or(Json()).at("plugins").at(0);
	CHECK(file.at("format") == "lv2");
	CHECK(file.at("plugins").size() == 3);
	const Result info = client.call("plugins.info", {{"plugin", g_synth}});
	REQUIRE(info.ok());
	CHECK(info.value.at("kind") == "instrument");

	const auto remote = engine.pluginHosts().load({g_synth, GNUBASE_LV2_ADAPTERTEST, "GNUbase"}).get();
	Fixture::start(*remote);
	Block block(*remote);
	block.process({note(plugin::EventType::NoteOn, 10, 60, 1.0), paramEvent(*remote, "Sample", 4.0, 20)});
	CHECK(block.outputs[0].channels[0][9] == 0.0f);
	CHECK(block.outputs[0].channels[0][10] == 1.0f);
	block.process();
	CHECK(valueOf(*remote, "Loaded") == 8.0);
	const std::vector<uint8_t> state = stateOf(*remote);
	loadState(*remote, state);
	CHECK(stateOf(*remote) == state);
	Fixture::stop(*remote);

	// The properties plugin through a host process: a file set through its path's text reaches the plugin as a
	// patch:Set at its frame, and what the plugin sends comes back.
	const auto remoteProps = engine.pluginHosts().load({g_props, GNUBASE_LV2_ADAPTERTEST, "GNUbase"}).get();
	Fixture::start(*remoteProps);
	Block propsBlock(*remoteProps);
	propsBlock.process();
	CHECK(valueOf(*remoteProps, "Rate") == 880.0); // asked with patch:Get, answered through the host process
	const std::map<std::string, plugin::ParamInfo> remoteParams = paramsOf(*remoteProps);
	auto& remoteExtension = ext<plugin::Params>(*remoteProps);
	double fileValue = 0.0;
	const std::string remotePath = "/home/user/samples/remote.wav";
	REQUIRE(remoteExtension.paramTextToValue(remoteParams.at("File").id, remotePath, fileValue));
	propsBlock.process({paramEvent(*remoteProps, "File", fileValue, 30)});
	std::map<uint32_t, plugin::Event> remoteReported;
	for (const plugin::Event& event : propsBlock.out)
		remoteReported[event.param] = event;
	CHECK(remoteReported.at(remoteParams.at("Set Frame").id).value == 30.0);
	CHECK(valueOf(*remoteProps, "File") == fileValue);
	std::string remoteText;
	CHECK((remoteExtension.paramValueToText(remoteParams.at("File").id, fileValue, remoteText) &&
		remoteText == remotePath));
	Fixture::stop(*remoteProps);
}

// The acceptance of #149: installed LV2 plugins, such as x42's and Calf's, load, process, keep their state and load
// their presets. GNUBASE_TEST_LV2_FOLDER names the folder with their bundles; CI installs some.
TEST_CASE("the installed LV2 plugins load, process, keep their state and load their presets", "[integration][slow]")
{
	const char* const folder = std::getenv("GNUBASE_TEST_LV2_FOLDER");
	if (folder == nullptr || *folder == 0)
		SKIP("GNUBASE_TEST_LV2_FOLDER is not set");
	size_t tested = 0;
	for (const std::filesystem::directory_entry& bundle : std::filesystem::directory_iterator(folder))
	{
		const std::string path = bundle.path().u8string();
		CAPTURE(path);
		const plugins::PluginScanner::Result scanned =
			plugins::PluginScanner(GNUBASE_PLUGINHOST).scan(path, test::g_waitTimeout);
		INFO(scanned.error);
		CHECK(scanned.ok());
		const plugin::remote::ScanResult found = scanned.found.value_or(plugin::remote::ScanResult());
		plugins::HostManager::Options options;
		options.executable = GNUBASE_PLUGINHOST;
		plugins::HostManager manager(options); // a process for each bundle
		for (const plugin::Descriptor& descriptor : found.plugins)
		{
			CAPTURE(descriptor.id);
			const auto remote = manager.load({descriptor.id, path, "installed"}).get();
			Fixture::start(*remote, 44100.0);
			Block block(*remote);
			for (Block::Port& port : block.inputs)
				for (std::vector<float>& channel : port.channels)
					for (size_t i = 0; i < channel.size(); ++i)
						channel[i] = 0.25f * std::sin(static_cast<float>(i) * 0.05f);
			const bool notes = plugin::extension<plugin::NotePorts>(*remote) != nullptr;
			for (int i = 0; i < 8; ++i)
			{
				std::vector<plugin::Event> events;
				if (notes && i == 1)
					events = {
						note(plugin::EventType::NoteOn, 5, 60, 0.8), note(plugin::EventType::NoteOff, 250, 60, 0.0)};
				CHECK(
					block.process(events, {playing(0, i * int64_t{g_frames}, 120.0)}) != plugin::ProcessStatus::Error);
				for (const Block::Port& port : block.outputs)
					for (const std::vector<float>& channel : port.channels)
						CHECK(std::all_of(channel.begin(), channel.end(), [](float x) { return std::isfinite(x); }));
			}
			const std::vector<uint8_t> state = stateOf(*remote);
			loadState(*remote, state);
			if (auto* const presets = plugin::extension<plugin::Presets>(*remote); presets != nullptr)
				if (const std::vector<plugin::PresetInfo> list = presets->presets(); !list.empty())
					CHECK(presets->loadPreset(list.front()));
			CHECK(block.process() != plugin::ProcessStatus::Error);
			Fixture::stop(*remote);
			CHECK(remote->failure() == plugin::remote::Failure::None);
			++tested;
		}
	}
	WARN(tested << " installed LV2 plugins tested");
	CHECK(tested > 0);
}
