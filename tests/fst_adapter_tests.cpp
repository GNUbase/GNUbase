// SPDX-License-Identifier: GPL-3.0-or-later
// The FST adapter (#150, src/pluginhost/fst): the FST test plugins (tests/plugins) loaded through it, in the test
// process and in a plugin host process, and a plugin defined here, which shows what reaches a plugin and what comes
// back from it.
#include "engine/plugins/hostmanager.h"
#include "platform/rt/realtime.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "plugin/remote/proxy.h"
#include "pluginhost/formats.h"
#include "pluginhost/fst/fstformat.h"
#include "pluginhost/fst/presetfile.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// CMake passes the full paths; the fallbacks only serve tools that compile this file on its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif
#ifndef GNUBASE_TEST_PLUGINS_DIR
#define GNUBASE_TEST_PLUGINS_DIR "plugins"
#endif

using namespace gnubase;
using Catch::Approx;

namespace
{
	constexpr double g_sampleRate = 48000.0;
	constexpr uint32_t g_maxFrames = 256;
	constexpr int g_fakeId = -1234; // unique ids are signed, but not as text
	constexpr const char* g_fakePlugin = "fst:4294966062";

#ifdef _WIN32
	constexpr const char* g_extension = ".dll";
#elif defined(__APPLE__)
	constexpr const char* g_extension = ".vst";
#else
	constexpr const char* g_extension = ".so";
#endif

	std::string testPlugin(const std::string& name)
	{
		return (std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "fst" / ("gnubase-test-" + name + g_extension))
			.u8string();
	}

	class RecordingHost final : public plugin::Host,
								public plugin::HostParams,
								public plugin::HostLatency,
								public plugin::HostAudioPorts,
								public plugin::HostGui,
								public plugin::HostTimers
	{
	public:
		void requestRestart() override { ++restarts; }
		void requestProcess() override {}
		void requestCallback() override { ++callbacks; }
		void* extension(std::string_view id) override
		{
			return plugin::provide<plugin::HostParams, plugin::HostLatency, plugin::HostAudioPorts, plugin::HostGui,
				plugin::HostTimers>(this, id);
		}
		void rescanParams(uint32_t what) override { rescans |= what; }
		void requestParamFlush() override { ++flushRequests; }
		void latencyChanged() override { ++latencyChanges; }
		void rescanAudioPorts() override { ++portRescans; }
		bool guiRequestResize(uint32_t width, uint32_t height) override
		{
			guiWidth = width;
			guiHeight = height;
			return true;
		}
		bool guiRequestShow() override { return true; }
		bool guiRequestHide() override { return true; }
		void guiClosed(bool /*destroyed*/) override {}
		void guiKeyUnhandled(const plugin::KeyEvent& /*key*/) override {}
		uint32_t registerTimer(uint32_t /*periodMs*/) override { return timer = 7; }
		bool unregisterTimer(uint32_t timerId) override
		{
			if (timerId == timer)
				timer = 0;
			return true;
		}

		std::atomic<int> restarts{0};
		std::atomic<int> callbacks{0};
		std::atomic<int> flushRequests{0};
		uint32_t rescans = 0;
		int latencyChanges = 0;
		int portRescans = 0;
		uint32_t guiWidth = 0;
		uint32_t guiHeight = 0;
		uint32_t timer = 0;
	};

	template <typename Ext> Ext& ext(plugin::Plugin& plugin)
	{
		Ext* found = plugin::extension<Ext>(plugin);
		REQUIRE(found != nullptr);
		return *found;
	}

	// A plugin's state as the preset file it is, which must be one.
	pluginhost::fst::PresetFile presetOf(const std::vector<uint8_t>& data)
	{
		const auto preset = pluginhost::fst::readPresetFile(data.data(), data.size());
		REQUIRE(preset.has_value());
		return preset.value_or(pluginhost::fst::PresetFile{});
	}

	plugin::Event paramEvent(uint32_t offset, uint32_t param, double value)
	{
		plugin::Event event;
		event.offset = offset;
		event.type = plugin::EventType::ParamValue;
		event.param = param;
		event.value = value;
		return event;
	}

	plugin::Event noteEvent(plugin::EventType type, uint32_t offset, int16_t key, double velocity)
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

	// Blocks for a plugin with stereo ports: every input has the value 0.5 on the left and 0.25 on the right.
	class Runner
	{
	public:
		explicit Runner(plugin::Plugin& plugin)
			: m_plugin(plugin), m_inputs(ext<plugin::AudioPorts>(plugin).audioPortCount(true)),
			  m_outputs(ext<plugin::AudioPorts>(plugin).audioPortCount(false)), m_outSamples(m_outputs.size()),
			  m_outPointers(m_outputs.size())
		{
			for (size_t c = 0; c < m_inSamples.size(); ++c)
				m_inSamples[c].assign(g_maxFrames, c == 0 ? 0.5F : 0.25F);
			m_inPointers = {m_inSamples[0].data(), m_inSamples[1].data()};
			for (plugin::AudioBuffer& buffer : m_inputs)
				buffer = {m_inPointers.data(), 2, 0};
			for (size_t port = 0; port < m_outputs.size(); ++port)
			{
				for (size_t c = 0; c < 2; ++c)
				{
					m_outSamples[port][c].assign(g_maxFrames, 0.0F);
					m_outPointers[port][c] = m_outSamples[port][c].data();
				}
				m_outputs[port] = {m_outPointers[port].data(), 2, 0};
			}
		}

		plugin::ProcessStatus process(uint32_t frames) noexcept
		{
			out.clear();
			return m_plugin.process(plugin::Process{frames, 0, plugin::ProcessMode::Realtime, m_inputs.data(),
				static_cast<uint32_t>(m_inputs.size()), m_outputs.data(), static_cast<uint32_t>(m_outputs.size()), in,
				out, transport.data(), static_cast<uint32_t>(transport.size())});
		}

		void run(uint32_t frames, const std::vector<plugin::Event>& events = {})
		{
			in.clear();
			for (const plugin::Event& event : events)
				REQUIRE(in.push(event));
			REQUIRE(process(frames) == plugin::ProcessStatus::Continue);
		}

		float output(size_t port, size_t channel, size_t frame) const { return m_outSamples[port][channel][frame]; }

		plugin::EventList in{4096, 4096};
		plugin::EventList out{4096, 4096};
		std::vector<plugin::TransportSegment> transport = std::vector<plugin::TransportSegment>(1);

	private:
		plugin::Plugin& m_plugin;
		std::array<std::vector<float>, 2> m_inSamples;
		std::array<float*, 2> m_inPointers{};
		std::vector<plugin::AudioBuffer> m_inputs;
		std::vector<plugin::AudioBuffer> m_outputs;
		std::vector<std::array<std::vector<float>, 2>> m_outSamples;
		std::vector<std::array<float*, 2>> m_outPointers;
	};

	void start(plugin::Plugin& plugin)
	{
		REQUIRE(plugin.activate(g_sampleRate, 1, g_maxFrames));
		REQUIRE(plugin.startProcessing());
	}

	void stop(plugin::Plugin& plugin)
	{
		plugin.stopProcessing();
		plugin.deactivate();
	}

	// ---- A plugin of our own ----

	struct FakePlugin
	{
		struct Block
		{
			int frames = 0;
			float value = 0.0F; // of parameter 0 meanwhile
			t_fstTimeInfo time{};
		};

		t_fstEffect effect{};
		audioMasterCallback host = nullptr;
		std::array<float, 3> values{0.25F, 0.5F, 0.75F};
		std::string displays = "Gr\xf6\xdf"
							   "e"; // Latin-1
		bool mpe = false;
		bool shell = false;
		int nextShellPlugin = 0;
		std::vector<int> opcodes; // of the lifecycle
		std::vector<Block> blocks;
		std::vector<std::array<int, 4>> midi; // position in the block, three bytes
		std::vector<std::vector<uint8_t>> sysex;
		int processed = 0;     // frames of the block so far
		bool automate = false; // in the next block
		bool play = false;     // send notes and a system exclusive message in the next block
		size_t program = 0;
		// The stored programs; values are the selected one's, edited.
		std::array<std::array<float, 3>, 3> programs{{{0.0F, 0.5F, 0.75F}, {0.25F, 0.5F, 0.75F}, {0.5F, 0.5F, 0.75F}}};
		std::vector<float> chunk;
		t_fstRectangle rect{0, 0, 200, 300};
		void* window = nullptr;
		int idles = 0;

		t_fstPtrInt ask(int opcode, int index = 0, t_fstPtrInt value = 0, void* pointer = nullptr, float option = 0.0F)
		{
			return host(&effect, opcode, index, value, pointer, option);
		}

		// What the host answers with a pointer.
		template <typename T> const T* askFor(int opcode)
		{
			return reinterpret_cast<const T*>(ask(opcode)); // NOLINT(performance-no-int-to-ptr): the interface's way
		}
	};

	// What the entry point makes next, and the plugins that are alive.
	FakePlugin* g_fake = nullptr; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

	FakePlugin& fakeOf(t_fstEffect* effect)
	{
		return *static_cast<FakePlugin*>(effect->object);
	}

	void processFake(t_fstEffect* effect, float** in, float** out, int frames)
	{
		FakePlugin& fake = fakeOf(effect);
		const auto* time = fake.askFor<t_fstTimeInfo>(audioMasterGetTime);
		if (fake.blocks.size() < fake.blocks.capacity())
			fake.blocks.push_back({frames, fake.values[0], *time});
		fake.processed += frames;
		for (int c = 0; c < effect->numOutputs; ++c)
			for (int i = 0; i < frames; ++i)
				out[c][i] = c < effect->numInputs ? in[c][i] * fake.values[0] : 0.125F;
		if (std::exchange(fake.automate, false))
		{
			fake.ask(audioMasterBeginEdit, 1);
			fake.values[1] = 0.875F;
			fake.ask(audioMasterAutomate, 1, 0, nullptr, 0.875F);
			fake.ask(audioMasterEndEdit, 1);
		}
		if (std::exchange(fake.play, false))
		{
			std::array<char, 3> bytes{'\xf0', 0x11, '\xf7'};
			// The size has 32 bits, with padding that the plugin didn't initialize.
			constexpr auto size = static_cast<t_fstPtrInt>(0xdeadbeef00000000U | bytes.size());
			t_fstMidiEvent on{kVstMidiType, sizeof(on), 20, 0, 0, 0, 0, 0, {0x91, 64, 127, 0}, 0, 0};
			// Before the note, although it comes after it.
			t_fstMidiEvent controller{kVstMidiType, sizeof(controller), 4, 0, 0, 0, 0, 0, {0xb0, 64, 127, 0}, 0, 0};
			// Outside the block.
			t_fstSysexEvent sysex{kVstSysExType, sizeof(sysex), 1000, 0, size, 0, bytes.data(), 0};
			std::array<t_fstPtrInt, 8> list{};
			auto* events = reinterpret_cast<t_fstEvents*>(list.data());
			events->numEvents = 3;
			events->events[0] = reinterpret_cast<t_fstEvent*>(&on);
			events->events[1] = reinterpret_cast<t_fstEvent*>(&controller);
			events->events[2] = reinterpret_cast<t_fstEvent*>(&sysex);
			fake.ask(audioMasterProcessEvents, 0, 0, events);
		}
	}

	t_fstPtrInt dispatchFake(
		t_fstEffect* effect, int opcode, int index, t_fstPtrInt value, void* const pointer, float /*option*/)
	{
		FakePlugin& fake = fakeOf(effect);
		const auto write = [pointer](const std::string& text)
		{
			std::memcpy(pointer, text.c_str(), text.size() + 1);
			return t_fstPtrInt{1};
		};
		switch (opcode)
		{
		case effOpen:
		case effClose:
		case effMainsChanged:
		case effStartProcess:
		case effStopProcess:
			fake.opcodes.push_back(opcode);
			return 0;
		case effCanDo:
		{
			const std::string what = static_cast<const char*>(pointer);
			return what == "receiveVstMidiEvent" || what == "sendVstMidiEvent" || (what == "MPE" && fake.mpe) ? 1 : 0;
		}
		case effGetPlugCategory:
			return fake.shell ? kPlugCategShell : kPlugCategEffect;
		case effShellGetNextPlugin:
			return fake.nextShellPlugin < 2 ? 100 + fake.nextShellPlugin++ : 0;
		case effGetProductString:
			return write("Fake " + std::to_string(effect->uniqueID)); // no effect name
		case effGetVendorString:
			return write("Caf\xc3\xa9"); // UTF-8
		case effGetParamName:
			return write(index == 2 ? "" : "Knob " + std::to_string(index));
		case effGetParamLabel:
			return write("dB");
		case effGetParamDisplay:
			return write(fake.displays);
		case effCanBeAutomated:
			return index == 1 ? 1 : 0;
		case effGetTailSize:
			return 480;
		case effSetProgram:
			fake.programs.at(fake.program) = fake.values;
			fake.program = static_cast<size_t>(value);
			fake.values = fake.programs.at(fake.program);
			return 0;
		case effGetProgram:
			return static_cast<t_fstPtrInt>(fake.program);
		case effGetChunk: // 0 is the bank, which doesn't say which program is selected
			fake.programs.at(fake.program) = fake.values;
			fake.chunk.clear();
			for (size_t i = 0; i < fake.programs.size(); ++i)
				if (index == 0 || i == fake.program)
					fake.chunk.insert(fake.chunk.end(), fake.programs.at(i).begin(), fake.programs.at(i).end());
			*static_cast<void**>(pointer) = fake.chunk.data();
			return static_cast<t_fstPtrInt>(fake.chunk.size() * sizeof(float));
		case effSetChunk:
			if (index == 0 && static_cast<size_t>(value) == sizeof(fake.programs))
				std::memcpy(fake.programs.data(), pointer, sizeof(fake.programs));
			else if (index == 1 && static_cast<size_t>(value) == sizeof(fake.values))
				std::memcpy(fake.programs.at(fake.program).data(), pointer, sizeof(fake.values));
			fake.values = fake.programs.at(fake.program);
			return 0;
		case effGetProgramName:
			return write("Now");
		case effGetProgramNameIndexed:
			return index == 0 ? write("First") : 0;
		case effProcessEvents:
		{
			const auto* events = static_cast<const t_fstEvents*>(pointer);
			for (int i = 0; i < events->numEvents; ++i)
			{
				if (events->events[i]->type == kVstMidiType)
				{
					const auto* midi = reinterpret_cast<const t_fstMidiEvent*>(events->events[i]);
					fake.midi.push_back(
						{fake.processed + midi->deltaFrames, midi->midiData[0], midi->midiData[1], midi->midiData[2]});
				}
				else
				{
					const auto* sysex = reinterpret_cast<const t_fstSysexEvent*>(events->events[i]);
					fake.sysex.emplace_back(sysex->sysexDump, sysex->sysexDump + sysex->dumpBytes);
				}
			}
			return 1;
		}
		case effEditGetRect:
			*static_cast<t_fstRectangle**>(pointer) = &fake.rect;
			return 1;
		case effEditOpen:
			fake.window = pointer;
			fake.rect.right = 320; // known only now
			return 1;
		case effEditClose:
			fake.window = nullptr;
			return 0;
		case effEditIdle:
			++fake.idles;
			return 0;
		default:
			return 0;
		}
	}

	t_fstEffect* makeFake(audioMasterCallback host)
	{
		// A shell asks which of its plugins to make before it has an effect.
		const auto id = static_cast<int>(host(nullptr, audioMasterCurrentId, 0, 0, nullptr, 0.0F));
		const bool version = host(nullptr, audioMasterVersion, 0, 0, nullptr, 0.0F) == kVstVersion;
		FakePlugin& fake = *g_fake;
		fake.host = host;
		const bool shell = fake.effect.uniqueID == 0 && id != 0;
		fake.shell = fake.effect.uniqueID == 0 && id == 0;
		fake.effect.magic = version ? kEffectMagic : 0;
		fake.effect.dispatcher = &dispatchFake;
		fake.effect.processReplacing = &processFake;
		fake.effect.setParameter = [](t_fstEffect* effect, int index, float value)
		{
			FakePlugin& self = fakeOf(effect);
			self.values.at(static_cast<size_t>(index)) = value;
			self.ask(audioMasterAutomate, index, 0, nullptr, value); // an echo, as some plugins send it
		};
		fake.effect.getParameter = [](t_fstEffect* effect, int index)
		{ return fakeOf(effect).values.at(static_cast<size_t>(index)); };
		fake.effect.object = &fake;
		if (shell)
			fake.effect.uniqueID = id;
		return &fake.effect;
	}

	// The fake plugin through the adapter.
	struct Adapted
	{
		explicit Adapted(FakePlugin& plugin, bool init = true) : fake(plugin)
		{
			fake.effect.uniqueID = g_fakeId;
			fake.effect.version = 12;
			fake.effect.numParams = 3;
			fake.effect.numPrograms = 3;
			if (fake.effect.numOutputs == 0)
				fake.effect.numInputs = fake.effect.numOutputs = 2;
			fake.effect.flags |= effFlagsCanReplacing;
			fake.effect.initialDelay = 32;
			fake.blocks.reserve(64);
			g_fake = &fake;
			factory = pluginhost::makeFstFactory(&makeFake, "/plugins/fake.so");
			adapter = factory->create(g_fakePlugin, host);
			REQUIRE(adapter != nullptr);
			if (init)
				REQUIRE(adapter->init());
		}

		FakePlugin& fake;
		RecordingHost host;
		std::unique_ptr<plugin::Factory> factory;
		std::unique_ptr<plugin::Plugin> adapter;
	};

	std::atomic<int> g_violations{0};

	void countViolation(const char* /*what*/) noexcept
	{
		++g_violations;
	}
}

TEST_CASE("the FST adapter lists the plugin of a file, and none for a library that is no plugin", "[integration]")
{
	const std::unique_ptr<pluginhost::Format> format = pluginhost::makeFstFormat();
	CHECK(format->name() == "fst");
	CHECK(format->handles("folder/Plugin" + std::string(g_extension)));
	CHECK(!format->handles("folder/Plugin.vst3"));

	const std::unique_ptr<plugin::Factory> gain = format->load(testPlugin("gain"));
	REQUIRE(gain->count() == 1);
	const plugin::Descriptor& descriptor = gain->descriptor(0);
	CHECK(descriptor.format == "fst");
	CHECK(descriptor.id == "fst:" + descriptor.formatId);
	CHECK(descriptor.name == "GNUbase Test Gain");
	CHECK(descriptor.vendor == "GNUbase");
	CHECK(descriptor.version == "100");
	CHECK(descriptor.features == std::vector<std::string>{"audio-effect"});
	CHECK(format->load(testPlugin("synth"))->descriptor(0).features == std::vector<std::string>{"instrument"});

	// The shipped host's formats have it, and find nothing in a library without the entry point: here the CLAP test
	// plugin under another name.
	pluginhost::Formats formats = pluginhost::builtinFormats();
	const plugin::remote::ScanResult found = formats.scan(testPlugin("gain"));
	CHECK(found.format == "fst");
	REQUIRE(found.plugins.size() == 1);
	CHECK(found.plugins[0].id == descriptor.id);
	const test::TempDir dir;
	const std::filesystem::path library = dir.path() / ("gnubase-test-gain" + std::string(g_extension));
	std::filesystem::copy(std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "clap" / "gnubase-test-gain.clap", library,
		std::filesystem::copy_options::recursive);
	CHECK(formats.scan(library.u8string()).plugins.empty());
	CHECK_THROWS(formats.scan((dir.path() / ("missing" + std::string(g_extension))).u8string()));

	// A plugin file under another name; on macOS the bundle's Info.plist still names the executable.
	const std::filesystem::path renamed = dir.path() / ("renamed" + std::string(g_extension));
	std::filesystem::copy(
		std::filesystem::u8path(testPlugin("gain")), renamed, std::filesystem::copy_options::recursive);
	CHECK(format->load(renamed.u8string())->count() == 1);
#ifdef __APPLE__
	// Without Info.plist, the executable is the one named as the bundle.
	REQUIRE(std::filesystem::remove(renamed / "Contents" / "Info.plist"));
	CHECK_THROWS(format->load(renamed.u8string()));
	const std::filesystem::path plain = dir.path() / "plain" / ("gnubase-test-gain" + std::string(g_extension));
	std::filesystem::create_directories(plain.parent_path());
	std::filesystem::rename(renamed, plain);
	CHECK(format->load(plain.u8string())->count() == 1);
#endif
}

TEST_CASE("FST test plugins process audio, notes and automation without allocating", "[integration]")
{
	const std::unique_ptr<pluginhost::Format> format = pluginhost::makeFstFormat();
	RecordingHost host;
	const auto load = [&](const std::string& name)
	{
		const std::unique_ptr<plugin::Factory> factory = format->load(testPlugin(name));
		std::unique_ptr<plugin::Plugin> plugin = factory->create(factory->descriptor(0).id, host);
		REQUIRE(plugin != nullptr);
		REQUIRE(plugin->init());
		start(*plugin);
		return plugin;
	};

	const std::unique_ptr<plugin::Plugin> gain = load("gain");
	Runner gainRunner(*gain);
	gainRunner.run(128, {paramEvent(64, 0, 54.0 / 72.0)}); // -6 dB in -60 to 12
	const float quiet = std::pow(10.0F, -6.0F / 20.0F);
	CHECK(gainRunner.output(0, 0, 63) == Approx(0.5F));
	CHECK(gainRunner.output(0, 0, 64) == Approx(0.5F * quiet));
	CHECK(gainRunner.output(0, 1, 127) == Approx(0.25F * quiet));
	std::string text;
	REQUIRE(ext<plugin::Params>(*gain).paramValueToText(0, 54.0 / 72.0, text));
	CHECK(text == "-6.000 dB");
	double value = 0.0;
	REQUIRE(ext<plugin::Params>(*gain).paramTextToValue(0, "12 dB", value));
	CHECK(value == Approx(1.0));
	REQUIRE(ext<plugin::Params>(*gain).paramValue(0, value));
	CHECK(value == Approx(54.0 / 72.0)); // asking doesn't change it
	const std::vector<plugin::PresetInfo> programs = ext<plugin::Presets>(*gain).presets();
	REQUIRE(programs.size() == 3);
	CHECK(programs[1].name == "Loud");
	REQUIRE(ext<plugin::Presets>(*gain).loadPreset(programs[1]));
	REQUIRE(ext<plugin::Params>(*gain).paramValue(0, value));
	CHECK(value == Approx(66.0 / 72.0));

	const std::unique_ptr<plugin::Plugin> synth = load("synth");
	Runner synthRunner(*synth);
	const std::unique_ptr<plugin::Plugin> stress = load("paramstress");
	Runner stressRunner(*stress);
	REQUIRE(synthRunner.in.push(noteEvent(plugin::EventType::NoteOn, 100, 69, 1.0)));
	REQUIRE(stressRunner.in.push(paramEvent(0, 0, 1.0))); // the plugin changes parameters itself
	g_violations = 0;
	const rt::ViolationHandler previous = rt::setViolationHandler(&countViolation);
	{
		const rt::ScopedRealtimeContext realtime;
		synthRunner.process(256);
		stressRunner.process(128);
		stressRunner.process(128); // what the plugin did in the last block
	}
	rt::setViolationHandler(previous);
	CHECK(g_violations == 0);
	float before = 0.0F;
	float after = 0.0F;
	for (size_t i = 0; i < 256; ++i)
		(i <= 100 ? before : after) += std::abs(synthRunner.output(0, 0, i));
	CHECK(before == 0.0F);
	CHECK(after > 1.0F);
	REQUIRE(stressRunner.out.size() == 24);
	CHECK(stressRunner.out[0].type == plugin::EventType::ParamGestureBegin);
	CHECK(stressRunner.out[1].type == plugin::EventType::ParamValue);
	CHECK(stressRunner.out[2].type == plugin::EventType::ParamGestureEnd);
	CHECK(stressRunner.out[1].param == 1);
	stop(*gain);
	stop(*synth);
	stop(*stress);
}

TEST_CASE("an FST plugin's state round-trips as a preset file, also through a plugin host process", "[integration]")
{
	const std::string path = testPlugin("stateblob");
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeFstFormat()->load(path);
	const std::string id = factory->descriptor(0).id;
	engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	engine::plugins::HostManager manager(options);
	const auto host = [&]
	{
		std::unique_ptr<plugin::remote::RemotePlugin> plugin = manager.create({id, path, "GNUbase"});
		REQUIRE(plugin->init());
		return plugin;
	};
	const std::unique_ptr<plugin::Plugin> first = host();
	plugin::EventList in(4);
	plugin::EventList out(4);
	REQUIRE(in.push(paramEvent(0, 0, 0.5))); // another seed
	REQUIRE(in.push(paramEvent(0, 1, 0.001)));
	ext<plugin::Params>(*first).flushParams(in, out);
	std::vector<uint8_t> state;
	REQUIRE(ext<plugin::State>(*first).saveState(state, plugin::StateContext::Project));
	const pluginhost::fst::PresetFile file = presetOf(state);
	CHECK("fst:" + std::to_string(static_cast<uint32_t>(file.pluginId)) == id);
	CHECK(file.hasChunk);
	CHECK(file.bank);
	CHECK(file.chunk.size() > 16000);

	RecordingHost local;
	const std::unique_ptr<plugin::Plugin> second = factory->create(id, local);
	REQUIRE(second->init());
	std::vector<uint8_t> other;
	REQUIRE(ext<plugin::State>(*second).saveState(other, plugin::StateContext::Project));
	CHECK(other != state);
	REQUIRE(ext<plugin::State>(*second).loadState(state.data(), state.size(), plugin::StateContext::Project));
	CHECK((local.rescans & plugin::HostParams::Values) != 0);
	REQUIRE(ext<plugin::State>(*second).saveState(other, plugin::StateContext::Project));
	CHECK(other == state);

	// From a file, as a preset; one of another plugin or a damaged one is refused.
	const test::TempDir dir;
	const std::filesystem::path preset = dir.path() / "blob.fxb";
	std::ofstream(preset, std::ios::binary)
		.write(reinterpret_cast<const char*>(state.data()), static_cast<std::streamsize>(state.size()));
	const std::unique_ptr<plugin::Plugin> third = host();
	plugin::PresetInfo info;
	info.location = preset.u8string();
	REQUIRE(ext<plugin::Presets>(*third).loadPreset(info));
	REQUIRE(ext<plugin::State>(*third).saveState(other, plugin::StateContext::Project));
	CHECK(other == state);
	CHECK(!ext<plugin::State>(*second).loadState(state.data(), state.size() - 1, plugin::StateContext::Project));
	++state[19]; // the plugin's id
	CHECK(!ext<plugin::State>(*second).loadState(state.data(), state.size(), plugin::StateContext::Project));
}

TEST_CASE("an FST plugin gets its lifecycle, names, parameters and ports through the adapter", "[integration]")
{
	FakePlugin fake;
	fake.effect.numInputs = 4;
	fake.effect.numOutputs = 3;
	{
		Adapted adapted(fake);
		plugin::Plugin& plugin = *adapted.adapter;
		CHECK(plugin.descriptor().id == g_fakePlugin);
		CHECK(plugin.descriptor().name == "Fake -1234");
		CHECK(plugin.descriptor().vendor == "Caf\xc3\xa9");
		CHECK(plugin.descriptor().version == "12");

		auto& params = ext<plugin::Params>(plugin);
		REQUIRE(params.paramCount() == 3);
		plugin::ParamInfo info;
		REQUIRE(params.paramInfo(1, info));
		CHECK(info.id == 1);
		CHECK(info.name == "Knob 1");
		CHECK(info.unit == "dB");
		CHECK(info.defaultValue == 0.5);
		CHECK(info.flags == plugin::ParamInfo::Automatable);
		REQUIRE(params.paramInfo(2, info));
		CHECK(info.name == "Parameter 3");
		CHECK(info.flags == 0);
		std::string text;
		REQUIRE(params.paramValueToText(0, 0.25, text));
		CHECK(text ==
			"Gr\xc3\xb6\xc3\x9f"
			"e");
		CHECK(!params.paramValueToText(0, 0.5, text)); // not its value now
		double value = 0.0;
		CHECK(!params.paramTextToValue(0, "1", value));

		auto& ports = ext<plugin::AudioPorts>(plugin);
		REQUIRE(ports.audioPortCount(true) == 2);
		REQUIRE(ports.audioPortCount(false) == 2);
		plugin::AudioPortInfo port;
		REQUIRE(ports.audioPortInfo(true, 1, port));
		CHECK(port.name == "Side-chain 1");
		CHECK(port.channelCount == 2);
		CHECK((port.flags & plugin::AudioPortInfo::Main) == 0);
		REQUIRE(ports.audioPortInfo(false, 1, port));
		CHECK(port.name == "Output 2");
		CHECK(port.layout == plugin::ChannelLayout::Mono);
		CHECK(ext<plugin::NotePorts>(plugin).notePortCount(true) == 1);
		CHECK(ext<plugin::NotePorts>(plugin).notePortCount(false) == 1);
		CHECK(plugin::extension<plugin::Gui>(plugin) == nullptr);

		const std::vector<plugin::PresetInfo> programs = ext<plugin::Presets>(plugin).presets();
		REQUIRE(programs.size() == 3);
		CHECK(programs[0].name == "First");
		CHECK(programs[2].name == "Program 3");
		REQUIRE(ext<plugin::Presets>(plugin).loadPreset(programs[2]));
		CHECK(fake.program == 2);
		CHECK(!ext<plugin::Presets>(plugin).loadPreset({"", "", "3", "", 0}));

		// A plugin without a chunk has its parameters' values as its state.
		std::vector<uint8_t> state;
		REQUIRE(ext<plugin::State>(plugin).saveState(state, plugin::StateContext::Project));
		const pluginhost::fst::PresetFile file = presetOf(state);
		CHECK(file.name == "Now");
		CHECK(file.values == std::vector<float>{0.5F, 0.5F, 0.75F});
		fake.values = {0.0F, 0.0F, 0.0F};
		REQUIRE(ext<plugin::State>(plugin).loadState(state.data(), state.size(), plugin::StateContext::Project));
		CHECK(fake.values == std::array<float, 3>{0.5F, 0.5F, 0.75F});

		start(plugin);
		CHECK(ext<plugin::Latency>(plugin).latency() == 32);
		CHECK(ext<plugin::Tail>(plugin).tail() == 480);
		Runner runner(plugin);
		runner.run(64);
		CHECK(runner.output(0, 0, 0) == 0.25F);
		CHECK(runner.output(1, 0, 0) == 0.25F); // input 3
		stop(plugin);
	}
	CHECK(fake.opcodes ==
		std::vector<int>{effOpen, effMainsChanged, effStartProcess, effStopProcess, effMainsChanged, effClose});
}

TEST_CASE("an FST plugin's state has the edits of all its programs, and a preset those of one", "[integration]")
{
	FakePlugin fake;
	fake.effect.flags = effFlagsProgramChunks;
	const Adapted adapted(fake);
	const std::vector<plugin::PresetInfo> programs = ext<plugin::Presets>(*adapted.adapter).presets();
	REQUIRE(programs.size() == 3);
	fake.values = {0.1F, 0.2F, 0.3F}; // of program 0
	REQUIRE(ext<plugin::Presets>(*adapted.adapter).loadPreset(programs[2]));
	fake.values = {0.7F, 0.8F, 0.9F};
	auto& state = ext<plugin::State>(*adapted.adapter);

	for (const plugin::StateContext context : {plugin::StateContext::Project, plugin::StateContext::Duplicate})
	{
		std::vector<uint8_t> saved;
		REQUIRE(state.saveState(saved, context));
		const pluginhost::fst::PresetFile file = presetOf(saved);
		CHECK(file.bank);
		CHECK(file.count == 3);
		CHECK(file.program == 2);

		FakePlugin other;
		other.effect.flags = effFlagsProgramChunks;
		const Adapted loaded(other);
		REQUIRE(ext<plugin::State>(*loaded.adapter).loadState(saved.data(), saved.size(), context));
		CHECK(other.program == 2);
		CHECK(other.values == std::array<float, 3>{0.7F, 0.8F, 0.9F});
		REQUIRE(ext<plugin::Presets>(*loaded.adapter).loadPreset(programs[0]));
		CHECK(other.values == std::array<float, 3>{0.1F, 0.2F, 0.3F});

		// A selected program that the plugin doesn't have is left alone.
		saved[31] = 3;
		REQUIRE(ext<plugin::State>(*loaded.adapter).loadState(saved.data(), saved.size(), context));
		CHECK(other.program == 0);
	}

	std::vector<uint8_t> preset;
	REQUIRE(state.saveState(preset, plugin::StateContext::Preset));
	CHECK(!presetOf(preset).bank);
	FakePlugin other;
	other.effect.flags = effFlagsProgramChunks;
	const Adapted loaded(other);
	REQUIRE(ext<plugin::State>(*loaded.adapter).loadState(preset.data(), preset.size(), plugin::StateContext::Preset));
	CHECK(other.program == 0);
	CHECK(other.programs[0] == std::array<float, 3>{0.7F, 0.8F, 0.9F});
	CHECK(other.programs[2] == std::array<float, 3>{0.5F, 0.5F, 0.75F}); // as it was
}

TEST_CASE("an FST plugin's block is split at parameter and transport changes", "[integration]")
{
	FakePlugin fake;
	Adapted adapted(fake);
	plugin::Plugin& plugin = *adapted.adapter;
	start(plugin);
	Runner runner(plugin);
	using plugin::Transport;
	runner.transport.resize(2);
	runner.transport[0].transport.flags =
		Transport::Playing | Transport::TempoValid | Transport::MusicalValid | Transport::Cycle;
	runner.transport[0].transport.position = 1000;
	runner.transport[0].transport.positionQuarters = 8.0;
	runner.transport[0].transport.tempo = 120.0;
	runner.transport[0].transport.cycleEnd = 16.0;
	runner.transport[1] = runner.transport[0];
	runner.transport[1].offset = 150; // the cycle's jump
	runner.transport[1].transport.position = 0;
	runner.transport[1].transport.positionQuarters = 0.0;
	runner.run(256,
		{paramEvent(10, 0, 0.1), paramEvent(40, 0, 0.2), paramEvent(100, 0, 0.3), paramEvent(148, 0, 0.4),
			paramEvent(250, 0, 0.5)});

	// Changes take effect on a grid of 32 frames from where the transport changed, and no piece is shorter.
	std::vector<std::pair<int, float>> pieces;
	int64_t frames = 0;
	for (const FakePlugin::Block& block : fake.blocks)
	{
		pieces.emplace_back(block.frames, block.value);
		frames += block.frames;
	}
	CHECK(frames == 256);
	CHECK(pieces == std::vector<std::pair<int, float>>{{32, 0.1F}, {64, 0.2F}, {54, 0.4F}, {64, 0.4F}, {42, 0.5F}});
	CHECK(fake.blocks[1].time.samplePos == 1032.0);
	CHECK(fake.blocks[1].time.ppqPos == Approx(8.0 + (32.0 / 24000.0)));
	CHECK(fake.blocks[3].time.samplePos == 0.0);
	const auto has = [&fake](size_t block, int flag) { return (fake.blocks[block].time.flags & flag) != 0; };
	CHECK(has(0, kVstTransportChanged)); // it started
	CHECK(has(0, kVstTransportPlaying));
	CHECK(has(0, kVstTransportCycleActive));
	CHECK(!has(0, kVstTransportRecording));
	CHECK(!has(1, kVstTransportChanged));
	CHECK(has(3, kVstTransportChanged)); // it jumped
	CHECK(runner.out.empty());           // the plugin's echoes of the host's changes are no changes
	stop(plugin);
}

TEST_CASE("notes, MIDI and sysex reach an FST plugin and come back", "[integration]")
{
	FakePlugin fake;
	Adapted adapted(fake);
	plugin::Plugin& plugin = *adapted.adapter;
	start(plugin);
	Runner runner(plugin);
	plugin::Event bend;
	bend.type = plugin::EventType::Midi;
	bend.offset = 70;
	bend.port = 0;
	bend.data[0] = 0xe2U | (0x01U << 8U) | (0x40U << 16U);
	REQUIRE(runner.in.push(noteEvent(plugin::EventType::NoteOn, 5, 60, 1.0)));
	REQUIRE(runner.in.push(paramEvent(64, 0, 0.5)));
	REQUIRE(runner.in.push(bend));
	const std::array<uint8_t, 4> sysex{0xf0, 0x7d, 0x01, 0xf7};
	REQUIRE(runner.in.pushSysex(80, 0, sysex.data(), static_cast<uint32_t>(sysex.size())));
	REQUIRE(runner.in.push(noteEvent(plugin::EventType::NoteOff, 100, 60, 0.0)));
	fake.play = true;
	REQUIRE(runner.process(128) == plugin::ProcessStatus::Continue);
	CHECK(fake.midi == std::vector<std::array<int, 4>>{{5, 0x90, 60, 127}, {70, 0xe2, 1, 0x40}, {100, 0x80, 60, 0}});
	CHECK(fake.sysex == std::vector<std::vector<uint8_t>>{{sysex.begin(), sysex.end()}});

	// From the first sub-block of 64 frames, in order.
	REQUIRE(runner.out.size() == 3);
	CHECK(runner.out[0].type == plugin::EventType::Midi);
	CHECK(runner.out[0].offset == 4);
	CHECK(runner.out[1].type == plugin::EventType::NoteOn);
	CHECK(runner.out[1].offset == 20);
	CHECK(runner.out[1].channel == 1);
	CHECK(runner.out[1].key == 64);
	CHECK(runner.out[1].value == 1.0);
	CHECK(runner.out[2].type == plugin::EventType::Sysex);
	CHECK(runner.out[2].offset == 63);
	CHECK(runner.out[2].data[1] == 3);

	// A reset ends what sounds, before the next block's notes. More events than fit at once arrive all the same.
	fake.midi.clear();
	fake.processed = 0;
	plugin.reset();
	std::vector<plugin::Event> many(3000, bend);
	for (plugin::Event& event : many)
		event.offset = 0;
	runner.run(64, many);
	REQUIRE(fake.midi.size() == 32 + many.size());
	CHECK(fake.midi[0] == std::array<int, 4>{0, 0xb0, 123, 0});
	CHECK(fake.midi[31] == std::array<int, 4>{0, 0xbf, 120, 0});
	stop(plugin);

	// A plugin that says it takes MPE gets a channel for each note.
	FakePlugin expressive;
	expressive.mpe = true;
	Adapted mpe(expressive);
	plugin::NotePortInfo port;
	REQUIRE(ext<plugin::NotePorts>(*mpe.adapter).notePortInfo(true, 0, port));
	CHECK(port.preferred == plugin::NotePortInfo::MidiMpe);
	start(*mpe.adapter);
	Runner mpeRunner(*mpe.adapter);
	mpeRunner.run(
		64, {noteEvent(plugin::EventType::NoteOn, 0, 60, 1.0), noteEvent(plugin::EventType::NoteOn, 0, 64, 1.0)});
	std::vector<int> channels;
	for (const std::array<int, 4>& message : expressive.midi)
		if ((message[1] & 0xf0) == 0x90)
			channels.push_back(message[1] & 0x0f);
	CHECK(channels == std::vector<int>{1, 2});
	stop(*mpe.adapter);
}

TEST_CASE("what an FST plugin asks of its host reaches the host", "[integration]")
{
	FakePlugin fake;
	Adapted adapted(fake);
	plugin::Plugin& plugin = *adapted.adapter;
	RecordingHost& host = adapted.host;
	std::array<char, 64> text{};
	CHECK(fake.ask(audioMasterGetProductString, 0, 0, text.data()) == 1);
	CHECK(std::string(text.data()) == "GNUbase");
	std::string question = "sizeWindow";
	CHECK(fake.ask(audioMasterCanDo, 0, 0, question.data()) == 1);
	question = "openFileSelector";
	CHECK(fake.ask(audioMasterCanDo, 0, 0, question.data()) == 0);
	CHECK(std::string(fake.askFor<char>(audioMasterGetDirectory)) == "/plugins");
	CHECK(fake.ask(999) == 0);
	CHECK(fake.askFor<t_fstTimeInfo>(audioMasterGetTime)->flags == 0);

	start(plugin);
	CHECK(fake.ask(audioMasterGetSampleRate) == 48000);
	CHECK(fake.ask(audioMasterGetBlockSize) == static_cast<t_fstPtrInt>(g_maxFrames));
	Runner runner(plugin);
	fake.automate = true;
	runner.run(32);
	CHECK(host.flushRequests > 0);
	runner.run(32);
	REQUIRE(runner.out.size() == 3);
	CHECK(runner.out[0].type == plugin::EventType::ParamGestureBegin);
	CHECK(runner.out[1].type == plugin::EventType::ParamValue);
	CHECK(runner.out[1].param == 1);
	CHECK(runner.out[1].value == 0.875);
	CHECK(runner.out[2].type == plugin::EventType::ParamGestureEnd);

	// From another thread, a new latency and more outputs wait for the main thread and restart the plugin.
	std::thread(
		[&fake]
		{
			fake.effect.initialDelay = 64;
			fake.effect.numOutputs = 4;
			fake.ask(pluginhost::fst::g_hostIoChanged);
			fake.ask(audioMasterUpdateDisplay);
		})
		.join();
	CHECK(host.callbacks == 2);
	CHECK(host.restarts == 0);
	CHECK(runner.process(32) == plugin::ProcessStatus::Error); // no room for the new outputs yet
	plugin.onMainThread();
	CHECK(host.restarts == 1);
	CHECK(host.latencyChanges == 1);
	CHECK(host.rescans == (plugin::HostParams::Values | plugin::HostParams::Text | plugin::HostParams::Info));
	CHECK(ext<plugin::AudioPorts>(plugin).audioPortCount(false) == 1);
	stop(plugin);
	CHECK(host.portRescans == 1);
	CHECK(ext<plugin::AudioPorts>(plugin).audioPortCount(false) == 2);
	start(plugin);
	CHECK(ext<plugin::Latency>(plugin).latency() == 64);
	fake.ask(pluginhost::fst::g_hostIoChanged); // nothing new
	plugin.onMainThread();
	CHECK(host.restarts == 1);
	stop(plugin);

	// While it doesn't process, its changes come with a flush.
	fake.ask(audioMasterAutomate, 2, 0, nullptr, 0.125F);
	fake.ask(audioMasterAutomate, 99, 0, nullptr, 0.5F); // no such parameter
	const plugin::EventList in(4);
	plugin::EventList out(4);
	ext<plugin::Params>(plugin).flushParams(in, out);
	REQUIRE(out.size() == 1);
	CHECK(out[0].param == 2);
	CHECK(plugin.setProcessMode(plugin::ProcessMode::Offline));
	CHECK(fake.ask(audioMasterGetCurrentProcessLevel) == kVstProcessLevelOffline);
}

TEST_CASE("an FST plugin's editor opens in the host's window and gets its idle calls", "[integration]")
{
#ifdef _WIN32
	constexpr plugin::WindowApi api = plugin::WindowApi::Win32;
#elif defined(__APPLE__)
	constexpr plugin::WindowApi api = plugin::WindowApi::Cocoa;
#else
	constexpr plugin::WindowApi api = plugin::WindowApi::X11;
#endif
	FakePlugin fake;
	fake.effect.flags = effFlagsHasEditor;
	const Adapted adapted(fake);
	const RecordingHost& host = adapted.host;
	auto& gui = ext<plugin::Gui>(*adapted.adapter);
	CHECK(gui.guiIsApiSupported(api, false));
	CHECK(!gui.guiIsApiSupported(api, true));
	CHECK(!gui.guiIsApiSupported(plugin::WindowApi::Wayland, false));
	CHECK(fake.ask(audioMasterSizeWindow, 10, 10) == 0); // no editor
	REQUIRE(gui.guiCreate(api, false));
	uint32_t width = 0;
	uint32_t height = 0;
	REQUIRE(gui.guiSize(width, height));
	CHECK(width == 300);
	CHECK(height == 200);
	CHECK(!gui.guiCanResize());
	CHECK(!gui.guiShow()); // it has no window yet

	int window = 0;
	REQUIRE(gui.guiSetParent({api, reinterpret_cast<uintptr_t>(&window), {}}));
	CHECK(fake.window == &window);
	CHECK(host.guiWidth == 320); // it knew its size only once it was open
	CHECK(gui.guiShow());
	REQUIRE(host.timer != 0);
	ext<plugin::Timers>(*adapted.adapter).timerFired(host.timer);
	CHECK(fake.idles == 1);
	CHECK(fake.ask(audioMasterSizeWindow, 640, 480) == 1);
	CHECK(host.guiWidth == 640);
	CHECK(host.guiHeight == 480);

	gui.guiDestroy();
	CHECK(fake.window == nullptr);
	CHECK(host.timer == 0);
}

TEST_CASE("an FST shell lists its plugins and makes the one asked for", "[integration]")
{
	FakePlugin fake; // the unique id 0 makes it a shell
	fake.effect.numInputs = fake.effect.numOutputs = 2;
	fake.effect.flags = effFlagsCanReplacing;
	g_fake = &fake;
	RecordingHost host;
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeFstFactory(
		[](audioMasterCallback callback)
		{
			const auto id = callback(nullptr, audioMasterCurrentId, 0, 0, nullptr, 0.0F);
			// A shell's plugins are effects of their own.
			static std::array<FakePlugin, 2> members; // NOLINT(bugprone-throwing-static-initialization)
			static FakePlugin* const shell = g_fake;
			g_fake = id == 0 ? shell : &members.at(static_cast<size_t>(id - 100));
			g_fake->effect.uniqueID = 0;
			g_fake->effect.numInputs = g_fake->effect.numOutputs = 2;
			g_fake->effect.flags = effFlagsCanReplacing;
			return makeFake(callback);
		},
		"/plugins/shell.so");
	REQUIRE(factory->count() == 2);
	CHECK(factory->descriptor(0).id == "fst:100");
	CHECK(factory->descriptor(1).id == "fst:101");
	CHECK(factory->descriptor(1).name == "Fake 101");
	const std::unique_ptr<plugin::Plugin> member = factory->create("fst:101", host);
	REQUIRE(member != nullptr);
	REQUIRE(member->init());
	CHECK(member->descriptor().id == "fst:101");
}

TEST_CASE("an FST plugin that can't replace its output is refused", "[integration]")
{
	FakePlugin fake;
	fake.effect.uniqueID = g_fakeId;
	g_fake = &fake;
	RecordingHost host;
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeFstFactory(&makeFake, "/plugins/fake.so");
	CHECK(factory->create(g_fakePlugin, host) == nullptr);
	CHECK(fake.opcodes == std::vector<int>{effClose});
	CHECK_THROWS(factory->count());
	fake.effect.flags = effFlagsCanReplacing;
	CHECK(factory->create("fst:77", host) == nullptr); // the file has another plugin
	CHECK(factory->create("fst:x", host) == nullptr);
	CHECK(factory->create("fst:-1234", host) == nullptr);
	CHECK(factory->create(g_fakePlugin, host) != nullptr);
	CHECK(pluginhost::makeFstFactory([](audioMasterCallback) -> t_fstEffect* { return nullptr; }, "")
			  ->create("fst:1", host) == nullptr);
}

TEST_CASE("FST preset files are read and written, and damaged ones refused", "[unit]")
{
	using pluginhost::fst::PresetFile;
	using pluginhost::fst::readPresetFile;
	PresetFile preset;
	preset.pluginId = 0x01020304;
	preset.pluginVersion = 5;
	preset.name = "A name that is much too long for it";
	preset.values = {1.0F, 0.5F};
	const std::vector<uint8_t> values = writePresetFile(preset);
	REQUIRE(values.size() == 64);
	const std::vector<uint8_t> head{
		'C', 'c', 'n', 'K', 0, 0, 0, 56, 'F', 'x', 'C', 'k', 0, 0, 0, 1, 1, 2, 3, 4, 0, 0, 0, 5, 0, 0, 0, 2, 'A', ' '};
	CHECK(std::equal(head.begin(), head.end(), values.begin()));
	CHECK(
		std::vector<uint8_t>(values.end() - 8, values.end()) == std::vector<uint8_t>{0x3f, 0x80, 0, 0, 0x3f, 0, 0, 0});
	PresetFile read = presetOf(values);
	CHECK(read.values == preset.values);
	CHECK(read.name == preset.name.substr(0, 27));

	preset.hasChunk = true;
	preset.count = 2;
	preset.chunk = {9, 8, 7};
	std::vector<uint8_t> chunk = writePresetFile(preset);
	read = presetOf(chunk);
	CHECK(read.chunk == preset.chunk);
	CHECK(!read.bank);
	for (const std::vector<uint8_t>& whole : {values, chunk})
		for (size_t size = 0; size < whole.size(); ++size)
			CHECK(!readPresetFile(whole.data(), size).has_value());
	chunk[56] = 0xff; // a chunk of almost 4 GB
	CHECK(!readPresetFile(chunk.data(), chunk.size()).has_value());

	// A bank: 128 bytes instead of the name, of which the first four are the selected program since version 2.
	preset.bank = true;
	preset.program = 1;
	std::vector<uint8_t> bank = writePresetFile(preset);
	REQUIRE(bank.size() == 163);
	const std::vector<uint8_t> bankHead{'C', 'c', 'n', 'K', 0, 0, 0, 155, 'F', 'B', 'C', 'h', 0, 0, 0, 2, 1, 2, 3, 4, 0,
		0, 0, 5, 0, 0, 0, 2, 0, 0, 0, 1, 0};
	CHECK(std::equal(bankHead.begin(), bankHead.end(), bank.begin()));
	read = presetOf(bank);
	CHECK(read.bank);
	CHECK(read.program == 1);
	CHECK(read.chunk == preset.chunk);
	bank[15] = 1;
	CHECK(presetOf(bank).program == -1);
	for (size_t size = 0; size < bank.size(); ++size)
		CHECK(!readPresetFile(bank.data(), size).has_value());
}

#ifdef __linux__
#include "plugin/remote/stub.h"
#include "pluginhost/editorframes.h"
#include "testutils/environment.h"
#include "testutils/xvfb.h"

#include <X11/Xlib.h> // its macros have names of the code above
#include <unistd.h>

TEST_CASE("an FST editor opens embedded in an X11 frame window", "[integration]")
{
	using plugin::remote::Message;
	const test::Xvfb server;
	const test::Environment environment("DISPLAY", server.name());
	const std::unique_ptr<Display, int (*)(Display*)> display(XOpenDisplay(server.name().c_str()), &XCloseDisplay);
	REQUIRE(display != nullptr);
	// This test is the plugin host process: its frames, and the stub that gives a plugin one.
	const pluginhost::EditorFrames frames(false, static_cast<uint32_t>(getpid()), [] {});
	FakePlugin fake;
	fake.effect.flags = effFlagsHasEditor;
	const Adapted adapted(fake, false);
	plugin::remote::PluginStub stub(frames.factory());
	std::unique_ptr<plugin::Plugin> effect = adapted.factory->create(g_fakePlugin, stub);
	REQUIRE(effect != nullptr);
	REQUIRE(effect->init());
	stub.setPlugin(std::move(effect));
	const auto ask = [&stub](Message message, const plugin::remote::Writer& request)
	{
		plugin::remote::Reader reader(request.data());
		plugin::remote::Writer reply;
		std::string error;
		const bool done = stub.handle(message, reader, reply, error);
		INFO(error);
		return done && (reply.data().empty() || reply.data().front() == 1);
	};
	plugin::remote::Writer x11;
	x11.u8(static_cast<uint8_t>(plugin::WindowApi::X11));
	x11.u8(0);
	REQUIRE(ask(Message::GuiCreate, x11));
	REQUIRE(ask(Message::GuiShow, {}));
	const auto frame = static_cast<Window>(reinterpret_cast<uintptr_t>(fake.window));
	const auto shows = [&](int width, int height)
	{
		pluginhost::EditorFrames::pump([] {});
		XWindowAttributes now = {};
		return XGetWindowAttributes(display.get(), frame, &now) != 0 && now.map_state == IsViewable &&
			now.width == width && now.height == height;
	};
	// The size it has once it is open, and the one it asks for. It can't be resized by the user.
	CHECK(shows(320, 200));
	CHECK(fake.ask(audioMasterSizeWindow, 640, 480) == 1);
	// The frame has sent the new size on its own connection, and the server may still answer this one first.
	const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
	while (!shows(640, 480) && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	CHECK(shows(640, 480));
	REQUIRE(ask(Message::GuiDestroy, {}));
	CHECK(fake.window == nullptr);
	XSync(display.get(), False);
	XSetErrorHandler([](Display*, XErrorEvent*) { return 0; }); // the frame has gone
	CHECK(!shows(640, 480));
}
#endif
