// SPDX-License-Identifier: GPL-3.0-or-later
// The Audio Unit adapter (#148, docs/features/au-adapter.md) with the test plugins as Audio Units, in process and
// through a plugin host process, the frame windows of the host process on macOS (#69), and the system's own units.
// Nothing is installed: the units are loaded from their bundles.
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginscanner.h"
#include "platform/rt/realtime.h"
#include "plugin/extensions.h"
#include "plugin/remote/proxy.h"
#include "pluginhost/au/auformat.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#import <AppKit/AppKit.h>

// CMake passes these; the fallbacks only serve tools that compile this file on its own.
#ifndef GNUBASE_TEST_PLUGINS_DIR
#define GNUBASE_TEST_PLUGINS_DIR "plugins"
#endif
#ifndef GNUBASE_SHIPPED_PLUGINHOST
#define GNUBASE_SHIPPED_PLUGINHOST "gnubase-pluginhost"
#endif

using namespace gnubase;
using namespace gnubase::engine;

namespace
{
	constexpr uint32_t g_frames = 256;
	constexpr double g_rate = 48000.0;
	constexpr const char* g_systemUnits = "/System/Library/Components/CoreAudio.component";

	std::string component(const std::string& name)
	{
		return std::string(GNUBASE_TEST_PLUGINS_DIR) + "/au/gnubase-test-" + name + ".component";
	}

	// What the plugins ask of their host.
	class LocalHost final : public plugin::Host,
							public plugin::HostParams,
							public plugin::HostLatency,
							public plugin::HostTail,
							public plugin::HostGui
	{
	public:
		void requestRestart() override { ++restarts; }
		void requestProcess() override {}
		void requestCallback() override { ++callbacks; }
		void* extension(std::string_view id) override
		{
			return plugin::provide<plugin::HostParams, plugin::HostLatency, plugin::HostTail, plugin::HostGui>(
				this, id);
		}
		void rescanParams(uint32_t what) override { rescans |= what; }
		void requestParamFlush() override { ++flushes; }
		void latencyChanged() override { ++latencyChanges; }
		void tailChanged() override { ++tailChanges; }
		bool guiRequestResize(uint32_t width, uint32_t height) override
		{
			resizes.emplace_back(width, height);
			return true;
		}
		bool guiRequestShow() override { return false; }
		bool guiRequestHide() override { return false; }
		void guiClosed(bool /*destroyed*/) override {}
		void guiKeyUnhandled(const plugin::KeyEvent& /*key*/) override {}

		std::atomic<int> restarts{0};
		std::atomic<int> callbacks{0};
		int flushes = 0;
		int latencyChanges = 0;
		int tailChanges = 0;
		uint32_t rescans = 0;
		std::vector<std::pair<uint32_t, uint32_t>> resizes;
	};

	template <typename Ext> Ext& ext(plugin::Plugin& plugin)
	{
		auto* const found = plugin::extension<Ext>(plugin);
		REQUIRE(found != nullptr);
		return *found;
	}

	// A plugin of a component, made in this process, with buffers for its ports.
	struct Fixture
	{
		explicit Fixture(const std::string& path, size_t index = 0) : factory(format->load(path))
		{
			REQUIRE(index < factory->count());
			plugin = factory->create(factory->descriptor(index).id, host);
			REQUIRE(plugin);
			REQUIRE(plugin->init());
		}

		void start(plugin::ProcessMode mode = plugin::ProcessMode::Realtime)
		{
			const auto& ports = ext<plugin::AudioPorts>(*plugin);
			for (const bool input : {true, false})
			{
				auto& buffers = input ? inputs : outputs;
				buffers.clear();
				for (uint32_t i = 0; i < ports.audioPortCount(input); ++i)
				{
					plugin::AudioPortInfo info;
					REQUIRE(ports.audioPortInfo(input, i, info));
					buffers.emplace_back(info.channelCount, std::vector<float>(g_frames));
				}
			}
			REQUIRE(plugin->setProcessMode(mode));
			REQUIRE(plugin->activate(g_rate, 1, g_frames));
			REQUIRE(plugin->startProcessing());
		}

		void stop()
		{
			plugin->stopProcessing();
			plugin->deactivate();
		}

		plugin::ProcessStatus process(const std::vector<plugin::Event>& events = {},
			const std::vector<plugin::TransportSegment>& transport = {plugin::TransportSegment()})
		{
			plugin::EventList in(events.size() + 1, 0, 0);
			for (const plugin::Event& event : events)
				REQUIRE(in.push(event));
			return process(in, transport);
		}

		plugin::ProcessStatus process(
			const plugin::EventList& in, const std::vector<plugin::TransportSegment>& transport)
		{
			std::vector<std::vector<float*>> pointers;
			std::array<std::vector<plugin::AudioBuffer>, 2> buffers;
			pointers.reserve(inputs.size() + outputs.size());
			for (const bool input : {true, false})
				for (auto& port : input ? inputs : outputs)
				{
					std::vector<float*>& channels = pointers.emplace_back();
					for (std::vector<float>& channel : port)
						channels.push_back(channel.data());
					buffers[input ? 0 : 1].push_back({channels.data(), static_cast<uint32_t>(channels.size()), 0});
				}
			out.clear();
			const plugin::Process block{g_frames, -1, plugin::ProcessMode::Realtime, buffers[0].data(),
				static_cast<uint32_t>(buffers[0].size()), buffers[1].data(), static_cast<uint32_t>(buffers[1].size()),
				in, out, transport.data(), static_cast<uint32_t>(transport.size())};
			if (!realtime)
				return plugin->process(block);
			const rt::ScopedRealtimeContext context;
			return plugin->process(block);
		}

		std::unique_ptr<pluginhost::Format> format = pluginhost::makeAuFormat();
		std::unique_ptr<plugin::Factory> factory;
		LocalHost host;
		std::unique_ptr<plugin::Plugin> plugin;
		std::vector<std::vector<std::vector<float>>> inputs; // port, channel, frame
		std::vector<std::vector<std::vector<float>>> outputs;
		plugin::EventList out{1024, 65536};
		bool realtime = true; // for the RT checker
	};

	plugin::Event param(uint32_t id, double value, uint32_t offset = 0)
	{
		plugin::Event event;
		event.offset = offset;
		event.type = plugin::EventType::ParamValue;
		event.param = id;
		event.value = value;
		return event;
	}

	plugin::Event note(plugin::EventType type, uint32_t offset, int16_t key)
	{
		plugin::Event event;
		event.offset = offset;
		event.type = type;
		event.port = 0;
		event.channel = 0;
		event.key = key;
		event.value = 0.8;
		return event;
	}

	plugin::Event midi(uint32_t offset, uint32_t status, uint32_t data1, uint32_t data2 = 0)
	{
		plugin::Event event;
		event.offset = offset;
		event.type = plugin::EventType::Midi;
		event.port = 0;
		event.data[0] = status | (data1 << 8U) | (data2 << 16U);
		return event;
	}

	double valueOf(plugin::Plugin& plugin, uint32_t id)
	{
		double value = -1000.0;
		CHECK(ext<plugin::Params>(plugin).paramValue(id, value));
		return value;
	}

	float loudest(const std::vector<float>& samples)
	{
		return std::accumulate(samples.begin(), samples.end(), 0.0F,
			[](float most, float sample) { return std::max(most, std::abs(sample)); });
	}

	// Runs the main run loop until the condition holds, as the host process does.
	bool runUntil(const std::function<bool()>& condition)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (!condition())
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
		}
		return true;
	}

	// Starts a unit and hears what it posts while it initializes: the tail last.
	void startAndListen(Fixture& unit)
	{
		const int heard = unit.host.tailChanges;
		unit.start();
		CHECK(runUntil([&] { return unit.host.tailChanges > heard; }));
	}

	bool eventually(const std::function<bool()>& condition)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (!condition())
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return true;
	}

	// The sizes of a process's windows, on a monitor or not.
	std::vector<CGSize> windowsOf(uint32_t process)
	{
		std::vector<CGSize> sizes;
		NSArray* const windows = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionAll, kCGNullWindowID));
		for (NSDictionary* window in windows)
		{
			if ([window[(__bridge NSString*)kCGWindowOwnerPID] unsignedIntValue] != process ||
				![window[(__bridge NSString*)kCGWindowAlpha] doubleValue])
				continue;
			CGRect bounds{};
			CGRectMakeWithDictionaryRepresentation(
				(__bridge CFDictionaryRef)window[(__bridge NSString*)kCGWindowBounds], &bounds);
			sizes.push_back(bounds.size);
		}
		return sizes;
	}
}

TEST_CASE("the Audio Unit adapter lists the units of a component from its Info.plist", "[integration][au]")
{
	const std::unique_ptr<pluginhost::Format> format = pluginhost::makeAuFormat();
	CHECK(format->name() == "au");
	CHECK(format->handles("/x/Gain.component"));
	CHECK(!format->handles("/x/Gain.vst3"));
	const std::unique_ptr<plugin::Factory> factory = format->load(component("gain"));
	REQUIRE(factory->count() == 1);
	const plugin::Descriptor& gain = factory->descriptor(0);
	CHECK(gain.id == "au:aufx/gain/GNUt");
	CHECK(gain.format == "au");
	CHECK(gain.formatId == "aufx/gain/GNUt");
	CHECK(gain.name == "GNUbase Test Gain");
	CHECK(gain.vendor == "GNUbase");
	CHECK(gain.version == "1.2.3");
	CHECK(gain.features == std::vector<std::string>{"audio-effect"});
	LocalHost host;
	CHECK(factory->create("au:aufx/none/GNUt", host) == nullptr);
	CHECK(format->load(component("synth"))->descriptor(0).features == std::vector<std::string>{"instrument"});

	CHECK_THROWS(format->load(component("missing")));
	const test::TempDir folder;
	const std::filesystem::path other = folder.path() / "script.component"; // e.g. a script language
	std::filesystem::create_directories(other / "Contents");
	CHECK(format->load(other.string())->count() == 0);
}

TEST_CASE("an Audio Unit's parameters have the unit's names, ranges and texts", "[integration][au]")
{
	Fixture gain(component("gain"));
	const auto& params = ext<plugin::Params>(*gain.plugin);
	REQUIRE(params.paramCount() == 1);
	plugin::ParamInfo info;
	REQUIRE(params.paramInfo(0, info));
	CHECK(info.id == 1);
	CHECK(info.name == "Gain");
	CHECK(info.unit == "dB");
	CHECK(info.minimum == -60.0);
	CHECK(info.maximum == 12.0);
	CHECK(info.defaultValue == 0.0);
	CHECK(info.flags == plugin::ParamInfo::Automatable);
	std::string text;
	CHECK(params.paramValueToText(1, -6.0, text));
	CHECK(text == "-6.00 dB");
	double value = 0.0;
	CHECK(params.paramTextToValue(1, "-3.5 dB", value));
	CHECK(value == -3.5);
	CHECK(!params.paramTextToValue(1, "loud", value));
	CHECK(!params.paramValue(2, value));
}

TEST_CASE("an Audio Unit's names for the values of a parameter are its texts, in both directions", "[integration][au]")
{
	Fixture stress(component("paramstress"));
	const auto& params = ext<plugin::Params>(*stress.plugin);
	plugin::ParamInfo info;
	REQUIRE(params.paramInfo(3, info));
	REQUIRE(info.id == 114);
	CHECK(info.flags == (plugin::ParamInfo::Automatable | plugin::ParamInfo::Stepped | plugin::ParamInfo::Enum));
	CHECK(info.stepCount == 3);
	std::string text;
	CHECK(params.paramValueToText(114, 0.0, text));
	CHECK(text == "Sine");
	CHECK(params.paramValueToText(114, 2.0, text));
	CHECK(text == "Saw");
	CHECK(params.paramValueToText(114, 9.0, text));
	CHECK(text == "Square");
	double value = 0.0;
	CHECK(params.paramTextToValue(114, "Square", value));
	CHECK(value == 3.0);
	CHECK(params.paramTextToValue(114, "triangle", value));
	CHECK(value == 1.0);
	CHECK(!params.paramTextToValue(114, "Noise", value));

	// Steps without names are numbers.
	REQUIRE(params.paramInfo(2, info));
	REQUIRE(info.id == 107);
	CHECK(info.flags == (plugin::ParamInfo::Automatable | plugin::ParamInfo::Stepped));
	CHECK(info.stepCount == 200);
	CHECK(params.paramValueToText(107, -7.0, text));
	CHECK(text == "-7");
	CHECK(params.paramTextToValue(107, "-7", value));
	CHECK(value == -7.0);
}

TEST_CASE("an Audio Unit gets its input and parameter changes at their frames, without allocating", "[integration][au]")
{
	Fixture gain(component("gain"));
	gain.start();
	REQUIRE(gain.inputs.size() == 1);
	REQUIRE(gain.outputs.size() == 1);
	for (uint32_t i = 0; i < g_frames; ++i)
	{
		gain.inputs[0][0][i] = 0.5F;
		gain.inputs[0][1][i] = static_cast<float>(i) / g_frames;
	}
	CHECK(gain.process({param(1, -20.0, 100)}) == plugin::ProcessStatus::Continue);
	CHECK(gain.outputs[0][0][99] == 0.5F);
	CHECK(std::abs(gain.outputs[0][0][100] - 0.05F) < 1e-6F);
	CHECK(gain.outputs[0][1][99] == 99.0F / g_frames);
	CHECK(std::abs(gain.outputs[0][1][255] - (25.5F / g_frames)) < 1e-6F);
	CHECK(gain.inputs[0][0][100] == 0.5F); // the input is not the unit's to change
	CHECK(valueOf(*gain.plugin, 1) == -20.0);
	// Changes closer than the shortest sub-block wait for its end.
	gain.process({param(1, 0.0, 0), param(1, -20.0, 10)});
	CHECK(gain.outputs[0][0][31] == 0.5F);
	CHECK(gain.outputs[0][0][32] < 0.1F);
	gain.stop();
}

TEST_CASE("an Audio Unit instrument plays notes, and its tail is known", "[integration][au]")
{
	Fixture synth(component("synth"));
	const auto& notes = ext<plugin::NotePorts>(*synth.plugin);
	CHECK(notes.notePortCount(true) == 1);
	CHECK(notes.notePortCount(false) == 1);
	synth.start();
	CHECK(synth.inputs.empty());
	CHECK(ext<plugin::Tail>(*synth.plugin).tail() == 96000);
	synth.process({note(plugin::EventType::NoteOn, 100, 69)});
	const std::vector<float>& left = synth.outputs[0][0];
	CHECK(std::all_of(left.begin(), left.begin() + 100, [](float sample) { return sample == 0.0F; }));
	CHECK(loudest(left) > 0.01F);
	synth.process({param(2, 1.0), note(plugin::EventType::NoteOff, 0, 69)});
	synth.process();
	CHECK(loudest(left) == 0.0F);
	synth.process({note(plugin::EventType::NoteOn, 0, 69)});
	synth.plugin->reset();
	synth.process();
	CHECK(loudest(left) == 0.0F);
	synth.stop();
}

TEST_CASE("an Audio Unit's MIDI output comes back at its frames, without allocating", "[integration][au]")
{
	Fixture synth(component("synth")); // it sends what it gets
	synth.start();
	const std::vector<uint8_t> exclusive{0xF0, 0x7D, 0x01, 0x02, 0xF7};
	plugin::EventList in(8, 64, 0);
	// Three messages of a frame are one packet.
	REQUIRE(in.push(midi(10, 0x90, 60, 100)));
	REQUIRE(in.push(midi(10, 0xC0, 5)));
	REQUIRE(in.push(midi(10, 0xB0, 7, 90)));
	REQUIRE(in.push(param(1, -6.0, 64))); // a second sub-block
	REQUIRE(in.push(midi(100, 0x91, 62, 80)));
	// A unit gets it without a frame, and the list stays in order.
	REQUIRE(in.pushSysex(120, 0, exclusive.data(), static_cast<uint32_t>(exclusive.size())));
	CHECK(synth.process(in, {plugin::TransportSegment()}) == plugin::ProcessStatus::Continue);
	const plugin::EventList& out = synth.out;
	REQUIRE(out.size() == 5);
	const std::array<std::pair<uint32_t, uint32_t>, 4> messages{
		{{10, 0x643C90}, {10, 0x05C0}, {10, 0x5A07B0}, {100, 0x503E91}}};
	for (size_t i = 0; i < messages.size(); ++i)
	{
		CAPTURE(i);
		CHECK(out[i].type == plugin::EventType::Midi);
		CHECK(out[i].offset == messages[i].first);
		CHECK(out[i].data[0] == messages[i].second);
	}
	REQUIRE(out[4].type == plugin::EventType::Sysex);
	CHECK(out[4].offset == 100);
	CHECK(std::vector<uint8_t>(out.bytes(out[4]), out.bytes(out[4]) + out[4].data[1]) == exclusive);
	synth.process();
	CHECK(synth.out.empty());
	synth.stop();
}

TEST_CASE("an Audio Unit's second input is a side-chain", "[integration][au]")
{
	Fixture sidechain(component("sidechain"));
	plugin::AudioPortInfo info;
	REQUIRE(ext<plugin::AudioPorts>(*sidechain.plugin).audioPortInfo(true, 1, info));
	CHECK(info.flags == plugin::AudioPortInfo::Optional);
	CHECK(info.layout == plugin::ChannelLayout::Stereo);
	sidechain.start();
	std::fill(sidechain.inputs[0][0].begin(), sidechain.inputs[0][0].end(), 0.25F);
	std::fill(sidechain.inputs[1][0].begin(), sidechain.inputs[1][0].end(), 0.5F);
	sidechain.process();
	CHECK(sidechain.outputs[0][0][7] == 0.75F);
	sidechain.inputs[1].clear(); // switched off
	sidechain.process();
	CHECK(sidechain.outputs[0][0][7] == 0.25F);
	sidechain.stop();
}

TEST_CASE("an Audio Unit restarts for another latency, not for a post of the same one", "[integration][au]")
{
	Fixture delay(component("latency"));
	delay.realtime = false; // the test plugin says so in the block, and the system's listener allocates
	startAndListen(delay);
	CHECK(delay.host.restarts == 0);
	CHECK(delay.host.latencyChanges == 0);
	CHECK(ext<plugin::Latency>(*delay.plugin).latency() == 64);
	delay.process({param(1, 480.0)});
	CHECK(runUntil([&] { return delay.host.restarts > 0; }));
	CHECK(delay.host.latencyChanges == 1);
	delay.stop();
	delay.host.restarts = 0;
	startAndListen(delay);
	CHECK(delay.host.restarts == 0);
	CHECK(ext<plugin::Latency>(*delay.plugin).latency() == 480);
	delay.stop();
}

TEST_CASE("an Audio Unit restarts for other parameters, which are read once it is inactive", "[integration][au]")
{
	Fixture synth(component("synth"));
	synth.realtime = false; // as for the latency
	const auto& params = ext<plugin::Params>(*synth.plugin);
	startAndListen(synth);
	CHECK(synth.host.restarts == 0);
	synth.process({midi(0, 0xB0, 3, 127)}); // takes the last parameter off the unit's list
	CHECK(runUntil([&] { return synth.host.restarts > 0; }));
	CHECK(params.paramCount() == 2);
	CHECK((synth.host.rescans & plugin::HostParams::All) == 0);
	synth.stop();
	CHECK(params.paramCount() == 1);
	CHECK((synth.host.rescans & plugin::HostParams::All) != 0);
	double value = 0.0;
	CHECK(params.paramValue(1, value));
	CHECK(!params.paramValue(2, value));
	synth.host.restarts = 0;
	startAndListen(synth);
	CHECK(synth.host.restarts == 0);
	synth.stop();
}

TEST_CASE("an Audio Unit's state is an aupreset property list, and its factory presets load", "[integration][au]")
{
	Fixture synth(component("synth"));
	auto& state = ext<plugin::State>(*synth.plugin);
	auto& presets = ext<plugin::Presets>(*synth.plugin);
	const std::vector<plugin::PresetInfo> list = presets.presets();
	REQUIRE(list.size() == 2);
	CHECK(list[1].name == "Soft");
	CHECK(presets.loadPreset(list[1]));
	CHECK(valueOf(*synth.plugin, 1) == -24.0);
	CHECK((synth.host.rescans & plugin::HostParams::Values) != 0);
	CHECK(!presets.loadPreset({"None", "", "17", "", 0}));

	std::vector<uint8_t> soft;
	REQUIRE(state.saveState(soft, plugin::StateContext::Project));
	CHECK(std::string(soft.begin(), soft.end()).find("<!DOCTYPE plist") != std::string::npos);
	CHECK(presets.loadPreset(list[0]));
	CHECK(state.loadState(soft.data(), soft.size(), plugin::StateContext::Project));
	CHECK(valueOf(*synth.plugin, 1) == -24.0);

	Fixture gain(component("gain"));
	auto& gainState = ext<plugin::State>(*gain.plugin);
	CHECK(!gainState.loadState(soft.data(), soft.size(), plugin::StateContext::Project)); // another unit's
	CHECK(!gainState.loadState(soft.data(), soft.size() / 2, plugin::StateContext::Project));
	CHECK(!gainState.loadState(nullptr, 0, plugin::StateContext::Project));
}

TEST_CASE("an Audio Unit's Cocoa view edits parameters, hears of automation and is resized", "[integration][au]")
{
	@autoreleasepool
	{
		Fixture gain(component("gain"));
		auto& gui = ext<plugin::Gui>(*gain.plugin);
		CHECK(gui.guiIsApiSupported(plugin::WindowApi::Cocoa, false));
		CHECK(!gui.guiIsApiSupported(plugin::WindowApi::Cocoa, true));
		CHECK(!gui.guiIsApiSupported(plugin::WindowApi::Win32, false));
		REQUIRE(gui.guiCreate(plugin::WindowApi::Cocoa, false));
		uint32_t width = 0;
		uint32_t height = 0;
		REQUIRE(gui.guiSize(width, height));
		CHECK(width == 320);
		CHECK(height == 200);
		CHECK(gui.guiCanResize());
		NSView* const frame = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 320, 200)];
		REQUIRE(gui.guiSetParent(
			{plugin::WindowApi::Cocoa, static_cast<uint64_t>(reinterpret_cast<uintptr_t>((__bridge void*)frame)), {}}));
		REQUIRE(frame.subviews.count == 1);
		NSView* const view = frame.subviews[0];
		CHECK(gui.guiShow());

		// The user: a drag with its start and end.
		gain.start();
		[view mouseDown:[[NSEvent alloc] init]];
		CHECK(runUntil([&] { return gain.host.flushes >= 3; }));
		gain.process();
		REQUIRE(gain.out.size() == 3);
		CHECK(gain.out[0].type == plugin::EventType::ParamGestureBegin);
		CHECK(gain.out[1].type == plugin::EventType::ParamValue);
		CHECK(gain.out[1].param == 1);
		CHECK(gain.out[1].value == 12.0);
		CHECK(gain.out[2].type == plugin::EventType::ParamGestureEnd);
		CHECK(valueOf(*gain.plugin, 1) == 12.0);

		// GNUbase: the view hears of it, the adapter doesn't take it for the user's.
		gain.process({param(1, -3.0)});
		CHECK(gain.host.callbacks == 1);
		gain.plugin->onMainThread();
		CHECK(runUntil([&] { return view.toolTip != nil; }));
		CHECK(gain.host.flushes == 3);

		CHECK(gui.guiSetSize(500, 300));
		CHECK(view.frame.size.width == 500);
		CHECK(gain.host.resizes.empty());
		[view rightMouseDown:[[NSEvent alloc] init]];
		CHECK(gain.host.resizes == std::vector<std::pair<uint32_t, uint32_t>>{{1000, 300}});

		gui.guiDestroy();
		CHECK(frame.subviews.count == 0);
		CHECK(!gui.guiSize(width, height));
		CHECK(gui.guiCreate(plugin::WindowApi::Cocoa, false));
		gain.stop();
	}
}

TEST_CASE("an Audio Unit asks the adapter for the transport", "[integration][au]")
{
	@autoreleasepool
	{
		Fixture gain(component("gain"));
		auto& gui = ext<plugin::Gui>(*gain.plugin);
		REQUIRE(gui.guiCreate(plugin::WindowApi::Cocoa, false));
		NSView* const frame = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 320, 200)];
		REQUIRE(gui.guiSetParent(
			{plugin::WindowApi::Cocoa, static_cast<uint64_t>(reinterpret_cast<uintptr_t>((__bridge void*)frame)), {}}));
		const auto heard = [&] { return std::string(frame.subviews[0].accessibilityHelp.UTF8String); };
		gain.start();
		plugin::TransportSegment playing;
		playing.transport.flags =
			plugin::Transport::Playing | plugin::Transport::TempoValid | plugin::Transport::MusicalValid;
		playing.transport.tempo = 60.0;
		playing.transport.position = 72000;
		playing.transport.positionQuarters = 1.5;
		gain.process({}, {playing});
		CHECK(heard() == "beat 1.5 tempo 60 position 72000 next 24000 playing 1 changed 1");
		// A sub-block's transport is the one at its start, and a new segment starts one.
		gain.process({param(1, 0.0, 48)}, {playing});
		CHECK(heard() == "beat 1.501 tempo 60 position 72048 next 23952 playing 1 changed 0");
		plugin::TransportSegment jump = playing;
		jump.offset = 128;
		jump.transport.position = 0;
		jump.transport.positionQuarters = 0.0;
		gain.process({}, {playing, jump});
		CHECK(heard() == "beat 0 tempo 60 position 0 next 0 playing 1 changed 0");
		gain.stop();
	}
}

TEST_CASE("an Audio Unit runs in a plugin host process, with its editor in a frame", "[integration][au]")
{
	const plugins::PluginScanner::Result scanned =
		plugins::PluginScanner(GNUBASE_SHIPPED_PLUGINHOST).scan(component("gain"), test::g_waitTimeout);
	INFO(scanned.error);
	REQUIRE(scanned.ok());
	REQUIRE(scanned.found.value().plugins.size() == 1);
	CHECK(scanned.found.value().format == "au");

	plugins::HostManager::Options options;
	options.executable = GNUBASE_SHIPPED_PLUGINHOST;
	plugins::HostManager manager(options);
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.create({scanned.found.value().plugins[0].id, component("gain"), "GNUbase"});
	REQUIRE(remote->init());
	const uint32_t process = remote->host()->processId();
	CHECK(windowsOf(process).empty());

	auto& gui = ext<plugin::Gui>(*remote);
	REQUIRE(gui.guiIsApiSupported(plugin::WindowApi::Cocoa, false));
	REQUIRE(gui.guiCreate(plugin::WindowApi::Cocoa, false));
	REQUIRE(gui.guiShow());
	const auto hasWindow = [process](CGFloat width, CGFloat height)
	{
		const std::vector<CGSize> windows = windowsOf(process);
		// With a title bar on top.
		return std::any_of(windows.begin(), windows.end(), [&](const CGSize& size)
			{ return size.width == width && size.height > height && size.height < height + 60; });
	};
	CHECK(eventually([&] { return hasWindow(320, 200); }));
	CHECK(gui.guiSetSize(640, 400));
	CHECK(eventually([&] { return hasWindow(640, 400); }));

	// Its picture, on no monitor: rows from the top, in sRGB.
	const auto& screenshot = ext<plugin::GuiCapture>(*remote);
	plugin::EditorImage image;
	std::string error;
	REQUIRE(screenshot.guiCapture(image, error));
	REQUIRE(image.width == 640);
	REQUIRE(image.height == 400);
	const auto pixel = [&image](size_t x, size_t y)
	{
		const uint8_t* const at = &image.pixels[((y * image.width) + x) * 4];
		return std::array<uint8_t, 4>{at[0], at[1], at[2], at[3]};
	};
	CHECK(pixel(10, 10) == std::array<uint8_t, 4>{255, 128, 0, 255});
	CHECK(pixel(630, 10) == std::array<uint8_t, 4>{255, 128, 0, 255});
	CHECK(pixel(630, 390) == std::array<uint8_t, 4>{0, 64, 255, 255});
	REQUIRE(gui.guiHide());
	CHECK(!screenshot.guiCapture(image, error));
	CHECK(error == "the plugin's editor is hidden or can't be captured");

	gui.guiDestroy();
	CHECK(eventually([&] { return !hasWindow(640, 400); }));
	CHECK(remote->failure() == plugin::remote::Failure::None);
}

TEST_CASE("the system's own Audio Units are found by a scan, process and keep their state", "[integration][slow][au]")
{
	const plugins::PluginScanner::Result scanned =
		plugins::PluginScanner(GNUBASE_SHIPPED_PLUGINHOST).scan(g_systemUnits, test::g_waitTimeout);
	INFO(scanned.error);
	REQUIRE(scanned.ok());
	const auto& found = scanned.found.value().plugins;
	const auto lists = [&found](const std::string& id)
	{ return std::any_of(found.begin(), found.end(), [&id](const auto& each) { return each.id == id; }); };
	CHECK(lists("au:aufx/dely/appl"));
	CHECK(lists("au:aumu/dls /appl"));
	CHECK(!lists("au:auou/def /appl"));

	for (size_t index = 0; index < found.size(); ++index)
	{
		CAPTURE(found[index].id, found[index].name);
		Fixture unit(g_systemUnits, index);
		unit.realtime = false;
		unit.start(plugin::ProcessMode::Offline);
		for (auto& port : unit.inputs)
			for (std::vector<float>& channel : port)
				for (uint32_t i = 0; i < g_frames; ++i)
					channel[i] = std::sin(static_cast<float>(i) * 0.1F);
		const bool instrument = found[index].features.front() == "instrument";
		float most = 0.0F;
		for (int block = 0; block < 40; ++block)
		{
			std::vector<plugin::Event> events;
			if (instrument && block == 0)
				events.push_back(note(plugin::EventType::NoteOn, 0, 60));
			CHECK(unit.process(events) == plugin::ProcessStatus::Continue);
			for (const std::vector<float>& channel : unit.outputs.front())
				most = std::max(most, loudest(channel));
		}
		CHECK(std::isfinite(most));
		if (found[index].id == "au:aumu/dls /appl" || found[index].id == "au:aufx/lpas/appl")
			CHECK(most > 0.001F);
		unit.stop();
		std::vector<uint8_t> state;
		auto& own = ext<plugin::State>(*unit.plugin);
		REQUIRE(own.saveState(state, plugin::StateContext::Project));
		CHECK(own.loadState(state.data(), state.size(), plugin::StateContext::Project));
		for (const plugin::PresetInfo& preset : ext<plugin::Presets>(*unit.plugin).presets())
			CHECK(ext<plugin::Presets>(*unit.plugin).loadPreset(preset));
	}
}
