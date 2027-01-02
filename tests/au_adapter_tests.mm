// SPDX-License-Identifier: GPL-3.0-or-later
// The Audio Unit adapter (#148, docs/features/au-adapter.md) with the test plugins as Audio Units, in process and
// through a plugin host process, the frame windows of the host process on macOS (#69), also with CLAP and VST3 editors,
// and the system's own units. Nothing is installed: the units are loaded from their bundles.
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginscanner.h"
#include "platform/minimizednotice.h"
#include "platform/rt/realtime.h"
#include "plugin/extensions.h"
#include "plugin/remote/proxy.h"
#include "pluginhost/au/auformat.h"
#include "pluginhost/au/aulayout.h"
#include "pluginhost/clap/clapformat.h"
#include "pluginhost/editorframes.h"
#include "pluginhost/vst3/vst3format.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#import <AppKit/AppKit.h>
#include <objc/runtime.h>

// An editor's view: it uses the letters X and Z, plain and with Command, and no other key. With Command it takes X as a
// key equivalent, and Z in keyDown: only, as the views of common plugin frameworks do.
@interface GnubaseTestKeyView : NSView
@property(nonatomic) int used;
@end

@implementation GnubaseTestKeyView
- (BOOL)acceptsFirstResponder
{
	return YES;
}
- (void)keyDown:(NSEvent*)event
{
	if (event.keyCode == 7 || event.keyCode == 6)
		++self.used;
	else
		[super keyDown:event];
}
- (BOOL)performKeyEquivalent:(NSEvent*)event
{
	if (event.keyCode != 7)
		return NO;
	++self.used;
	return YES;
}
@end

// CMake passes these; the fallbacks only serve tools that compile this file on its own.
#ifndef GNUBASE_TEST_PLUGINS_DIR
#define GNUBASE_TEST_PLUGINS_DIR "plugins"
#endif
#ifndef GNUBASE_VST3_ADAPTERTEST
#define GNUBASE_VST3_ADAPTERTEST "gnubase-vst3-adaptertest.vst3"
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
	constexpr uint32_t g_bypass = 0x62797073; // the bypass parameter's id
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
							public plugin::HostGui,
							public plugin::HostAudioPorts,
							public plugin::HostTrackInfo
	{
	public:
		void requestRestart() override { ++restarts; }
		void requestProcess() override {}
		void requestCallback() override { ++callbacks; }
		void* extension(std::string_view id) override
		{
			return plugin::provide<plugin::HostParams, plugin::HostLatency, plugin::HostTail, plugin::HostGui,
				plugin::HostAudioPorts, plugin::HostTrackInfo>(this, id);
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
		void rescanAudioPorts() override { ++portRescans; }
		bool trackInfo(plugin::TrackInfo& info) const override
		{
			info = track;
			return true;
		}

		std::atomic<int> restarts{0};
		std::atomic<int> callbacks{0};
		int flushes = 0;
		int latencyChanges = 0;
		int tailChanges = 0;
		int portRescans = 0;
		plugin::TrackInfo track{"Track 3", 0, 2, false};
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

	// What a frame of this process reports.
	struct Listener final : plugin::remote::EditorFrameListener
	{
		void frameAdjustSize(uint32_t& /*width*/, uint32_t& /*height*/) override {}
		void frameResized(uint32_t /*width*/, uint32_t /*height*/) override { ++resizes; }
		void frameClosed() override {}
		void frameScaled(double /*scale*/) override {}
		void frameKey(const plugin::KeyEvent& key) override { keys.push_back(key); }
		void frameMoved(int32_t x, int32_t y, uint32_t width, uint32_t height) override { bounds = {x, y, width, height}; }
		void framePressed() override { ++presses; }
		// Scancode, modifiers, down and repeat of the keys since the last call.
		std::vector<std::array<uint32_t, 4>> heard()
		{
			std::vector<std::array<uint32_t, 4>> list;
			for (const plugin::KeyEvent& key : std::exchange(keys, {}))
				list.push_back({key.scancode, key.modifiers, key.down ? 1U : 0U, key.repeat ? 1U : 0U});
			return list;
		}
		std::vector<plugin::KeyEvent> keys;
		plugin::EditorArea bounds;
		int resizes = 0;
		int presses = 0;
	};
	using Keys = std::vector<std::array<uint32_t, 4>>;

	constexpr unsigned short g_space = 49;

	NSEvent* keyEvent(
		NSWindow* window, NSEventType type, unsigned short code, NSEventModifierFlags flags = 0, bool repeat = false)
	{
		return [NSEvent keyEventWithType:type
								location:NSZeroPoint
						   modifierFlags:flags
							   timestamp:0
							windowNumber:window.windowNumber
								 context:nil
							  characters:@" "
			 charactersIgnoringModifiers:@" "
							   isARepeat:repeat
								 keyCode:code];
	}

	NSView* contentOf(const plugin::remote::EditorFrame& frame)
	{
		return (__bridge NSView*)reinterpret_cast<void*>(static_cast<uintptr_t>(frame.window().handle));
	}

	struct ShownWindow
	{
		uint32_t process = 0;
		NSInteger number = 0;
		NSInteger level = 0;
		CGRect bounds{};
	};

	// The windows that show, also those on no monitor, from the front to the back.
	std::vector<ShownWindow> shownWindows()
	{
		std::vector<ShownWindow> shown;
		NSArray* const windows =
			CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID));
		for (NSDictionary* window in windows)
		{
			ShownWindow each;
			each.process = [window[(__bridge NSString*)kCGWindowOwnerPID] unsignedIntValue];
			each.number = [window[(__bridge NSString*)kCGWindowNumber] integerValue];
			each.level = [window[(__bridge NSString*)kCGWindowLayer] integerValue];
			CGRectMakeWithDictionaryRepresentation(
				(__bridge CFDictionaryRef)window[(__bridge NSString*)kCGWindowBounds], &each.bounds);
			shown.push_back(each);
		}
		return shown;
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
	REQUIRE(params.paramCount() == 2); // and the bypass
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

TEST_CASE("an Audio Unit's bypass property is a parameter, which its state has too", "[integration][au]")
{
	@autoreleasepool
	{
		Fixture gain(component("gain"));
		plugin::ParamInfo info;
		REQUIRE(ext<plugin::Params>(*gain.plugin).paramInfo(1, info));
		CHECK(info.id == g_bypass);
		CHECK(info.name == "Bypass");
		CHECK(info.flags == (plugin::ParamInfo::Bypass | plugin::ParamInfo::Stepped));
		CHECK(info.stepCount == 1);
		CHECK(valueOf(*gain.plugin, g_bypass) == 0.0);

		gain.start();
		std::fill(gain.inputs[0][0].begin(), gain.inputs[0][0].end(), 0.5F);
		gain.process({param(1, -20.0), param(g_bypass, 1.0)});
		CHECK(gain.outputs[0][0][0] < 0.1F); // the property waits for the main thread
		CHECK(gain.host.callbacks == 1);
		CHECK(valueOf(*gain.plugin, g_bypass) == 1.0);
		gain.plugin->onMainThread();
		gain.process();
		CHECK(gain.outputs[0][0][0] == 0.5F);

		auto& state = ext<plugin::State>(*gain.plugin);
		std::vector<uint8_t> bypassed;
		std::vector<uint8_t> preset;
		REQUIRE(state.saveState(bypassed, plugin::StateContext::Project));
		REQUIRE(state.saveState(preset, plugin::StateContext::Preset));
		CHECK(std::string(preset.begin(), preset.end()).find("gnubase-bypass") == std::string::npos);
		CHECK(state.loadState(preset.data(), preset.size(), plugin::StateContext::Preset));
		CHECK(valueOf(*gain.plugin, g_bypass) == 1.0);
		CHECK(state.loadState(preset.data(), preset.size(), plugin::StateContext::Project));
		CHECK(valueOf(*gain.plugin, g_bypass) == 0.0);
		gain.process();
		CHECK(gain.outputs[0][0][0] < 0.1F);

		// The unit's own change comes back, GNUbase's before it don't.
		auto& gui = ext<plugin::Gui>(*gain.plugin);
		REQUIRE(gui.guiCreate(plugin::WindowApi::Cocoa, false));
		NSView* const frame = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 320, 200)];
		REQUIRE(gui.guiSetParent(
			{plugin::WindowApi::Cocoa, static_cast<uint64_t>(reinterpret_cast<uintptr_t>((__bridge void*)frame)), {}}));
		[frame.subviews[0] otherMouseDown:[[NSEvent alloc] init]];
		CHECK(runUntil([&] { return gain.host.flushes > 0; }));
		gain.process();
		REQUIRE(gain.out.size() == 1);
		CHECK(gain.out[0].type == plugin::EventType::ParamValue);
		CHECK(gain.out[0].param == g_bypass);
		CHECK(gain.out[0].value == 1.0);
		CHECK(gain.outputs[0][0][0] == 0.5F);
		gain.stop();

		// An offline render has it from the event on, whenever the main thread gets to run.
		Fixture other(component("gain"));
		REQUIRE(ext<plugin::State>(*other.plugin)
					.loadState(bypassed.data(), bypassed.size(), plugin::StateContext::Project));
		CHECK(valueOf(*other.plugin, g_bypass) == 1.0);
		other.realtime = false;
		other.start(plugin::ProcessMode::Offline);
		std::fill(other.inputs[0][0].begin(), other.inputs[0][0].end(), 0.5F);
		other.process();
		CHECK(other.outputs[0][0][0] == 0.5F);
		other.process({param(g_bypass, 0.0)});
		CHECK(other.outputs[0][0][0] < 0.1F);
		other.stop();
	}
}

TEST_CASE("an Audio Unit's preset files are presets, with their subfolders as categories", "[integration][au]")
{
	// The user's home folder, for this process.
	struct Home
	{
		Home() { setenv("HOME", folder.path().c_str(), 1); }
		~Home() { setenv("HOME", before.c_str(), 1); }
		Home(const Home&) = delete;
		Home& operator=(const Home&) = delete;
		Home(Home&&) = delete;
		Home& operator=(Home&&) = delete;
		test::TempDir folder;
		std::string before = std::getenv("HOME") != nullptr ? std::getenv("HOME") : "";
	};
	const Home home;
	const std::filesystem::path folder = home.folder.path() / "Library/Audio/Presets/GNUbase/GNUbase Test Synth";
	std::filesystem::create_directories(folder / "Pads");
	const auto save = [](plugin::Plugin& plugin, const std::filesystem::path& file)
	{
		std::vector<uint8_t> state;
		REQUIRE(ext<plugin::State>(plugin).saveState(state, plugin::StateContext::Preset));
		std::ofstream(file, std::ios::binary)
			.write(reinterpret_cast<const char*>(state.data()), static_cast<std::streamsize>(state.size()));
	};
	Fixture synth(component("synth"));
	auto& presets = ext<plugin::Presets>(*synth.plugin);
	REQUIRE(presets.loadPreset(presets.presets().at(1))); // Soft
	save(*synth.plugin, folder / "Mine.aupreset");
	REQUIRE(presets.loadPreset(presets.presets().at(0)));
	save(*synth.plugin, folder / "Pads" / "Warm.aupreset");
	Fixture gain(component("gain"));
	save(*gain.plugin, folder / "Pads" / "Wrong.aupreset");
	std::ofstream(folder / "Notes.txt") << "no preset";

	const std::vector<plugin::PresetInfo> list = presets.presets();
	REQUIRE(list.size() == 5);
	CHECK(list[2].name == "Mine");
	CHECK(list[2].location == (folder / "Mine.aupreset").string());
	CHECK(list[2].category.empty());
	CHECK(list[2].flags == plugin::PresetInfo::User);
	CHECK(list[3].name == "Warm");
	CHECK(list[3].category == "Pads");
	const double unsoftened = valueOf(*synth.plugin, 1);
	synth.host.rescans = 0;
	CHECK(presets.loadPreset(list[2]));
	CHECK(valueOf(*synth.plugin, 1) == -24.0);
	CHECK((synth.host.rescans & plugin::HostParams::Values) != 0);
	CHECK(!presets.loadPreset(list[4])); // another unit's
	CHECK(valueOf(*synth.plugin, 1) == -24.0);
	CHECK(presets.loadPreset(list[3]));
	CHECK(valueOf(*synth.plugin, 1) == unsoftened);
	std::filesystem::remove(folder / "Mine.aupreset");
	CHECK(!presets.loadPreset(list[2]));
}

TEST_CASE("an Audio Unit's layout tag gives its channels the port's order", "[unit][au]")
{
	using namespace pluginhost::au;
	using Order = std::vector<uint32_t>;
	CHECK(channelOrder(labelsOf(kAudioChannelLayoutTag_MPEG_5_1_C), 0x3F) == Order{0, 2, 1, 4, 5, 3});
	CHECK(channelOrder(labelsOf(kAudioChannelLayoutTag_MPEG_5_1_A), 0x60F) == Order{0, 1, 2, 3, 4, 5}); // side speakers
	// The unit's surround speakers are the side ones where it has rear ones too.
	CHECK(channelOrder(labelsOf(kAudioChannelLayoutTag_MPEG_7_1_C), 0x63F) == Order{0, 1, 2, 3, 6, 7, 4, 5});
	CHECK(channelOrder(labelsOf(kAudioChannelLayoutTag_MPEG_5_0_A), 0x3F).empty());
	CHECK(channelOrder(labelsOf(kAudioChannelLayoutTag_MPEG_5_1_A), 0x37).empty());
	CHECK(labelsOf(kAudioChannelLayoutTag_UseChannelDescriptions).empty());
}

TEST_CASE("an Audio Unit's main ports become mono and surround, all of them or none", "[integration][au]")
{
	Fixture gain(component("gain"));
	auto& ports = ext<plugin::ConfigurableAudioPorts>(*gain.plugin);
	const auto main = [&gain](bool input)
	{
		plugin::AudioPortInfo info;
		REQUIRE(ext<plugin::AudioPorts>(*gain.plugin).audioPortInfo(input, 0, info));
		return info;
	};
	const auto request = [&ports](uint32_t channels, plugin::ChannelLayout layout, uint64_t speakers = 0)
	{ return ports.applyAudioPortRequests({{true, 0, channels, layout, speakers}, {false, 0, channels, layout, speakers}}); };
	// Every channel has its own level, and the unit silences its LFE in 5.1, which it has last.
	const auto plays = [&gain]
	{
		gain.start();
		for (size_t channel = 0; channel < gain.inputs[0].size(); ++channel)
			std::fill(gain.inputs[0][channel].begin(), gain.inputs[0][channel].end(),
				static_cast<float>(channel + 1) / 16.0F);
		gain.process();
		std::vector<float> levels;
		for (const std::vector<float>& channel : gain.outputs[0])
			levels.push_back(channel[0] * 16.0F);
		gain.stop();
		return levels;
	};

	REQUIRE(request(1, plugin::ChannelLayout::Mono));
	CHECK(gain.host.portRescans == 1);
	CHECK(main(true).channelCount == 1);
	CHECK(main(false).layout == plugin::ChannelLayout::Mono);
	CHECK(plays() == std::vector<float>{1});

	REQUIRE(request(6, plugin::ChannelLayout::Surround, 0x3F));
	CHECK(main(false).channelCount == 6);
	CHECK(main(false).layout == plugin::ChannelLayout::Surround);
	CHECK(main(false).speakers == 0x3F);
	CHECK(plays() == std::vector<float>{1, 2, 3, 0, 5, 6});

	REQUIRE(request(8, plugin::ChannelLayout::Surround, 0x63F)); // described channel by channel
	CHECK(plays() == std::vector<float>{1, 2, 3, 4, 5, 6, 7, 8});

	// What the unit doesn't have changes nothing.
	const int rescans = gain.host.portRescans;
	CHECK(!request(6, plugin::ChannelLayout::Surround, 0x13F & ~0x1U)); // no such layout
	CHECK(!request(4, plugin::ChannelLayout::Surround, 0x33));
	CHECK(!request(6, plugin::ChannelLayout::Surround, 0x33)); // four speakers for six channels
	CHECK(!request(2, plugin::ChannelLayout::Mono));
	CHECK(!request(4, plugin::ChannelLayout::Ambisonic));
	CHECK(!ports.applyAudioPortRequests({{true, 0, 1, plugin::ChannelLayout::Mono, 0}})); // mono to 7.1
	CHECK(!ports.applyAudioPortRequests({{true, 1, 1, plugin::ChannelLayout::Mono, 0}}));
	CHECK(gain.host.portRescans == rescans);
	CHECK(main(true).speakers == 0x63F);
	CHECK(plays() == std::vector<float>{1, 2, 3, 4, 5, 6, 7, 8});

	REQUIRE(request(2, plugin::ChannelLayout::Stereo));
	gain.start();
	CHECK(!request(1, plugin::ChannelLayout::Mono)); // while it is active
	gain.stop();
	CHECK(plays() == std::vector<float>{1, 2});
}

TEST_CASE("an Audio Unit gets the name of its track", "[integration][au]")
{
	@autoreleasepool
	{
		Fixture gain(component("gain"));
		auto& gui = ext<plugin::Gui>(*gain.plugin);
		REQUIRE(gui.guiCreate(plugin::WindowApi::Cocoa, false));
		NSView* const frame = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 320, 200)];
		REQUIRE(gui.guiSetParent(
			{plugin::WindowApi::Cocoa, static_cast<uint64_t>(reinterpret_cast<uintptr_t>((__bridge void*)frame)), {}}));
		const auto name = [&] { return std::string(frame.subviews[0].accessibilityLabel.UTF8String); };
		CHECK(name() == "Track 3");
		gain.host.track.name = "Streicher \xC3\xBC";
		ext<plugin::TrackInfoListener>(*gain.plugin).trackInfoChanged();
		CHECK(name() == "Streicher \xC3\xBC");
	}
}

TEST_CASE("an Audio Unit that takes MPE gets each note on a channel of its own", "[integration][au]")
{
	Fixture synth(component("synth"), 1); // it sends what it gets
	plugin::NotePortInfo info;
	REQUIRE(ext<plugin::NotePorts>(*synth.plugin).notePortInfo(true, 0, info));
	CHECK(info.dialects == (plugin::NotePortInfo::Midi | plugin::NotePortInfo::MidiMpe));
	CHECK(info.preferred == plugin::NotePortInfo::MidiMpe);
	REQUIRE(ext<plugin::NotePorts>(*synth.plugin).notePortInfo(false, 0, info));
	CHECK(info.dialects == plugin::NotePortInfo::Midi);
	synth.start();
	plugin::Event bend = note(plugin::EventType::NoteExpression, 20, 60);
	bend.expression = plugin::expressionId(plugin::NoteExpression::Tuning);
	bend.value = 1.0;
	synth.process(
		{note(plugin::EventType::NoteOn, 0, 60), note(plugin::EventType::NoteOn, 0, 64), bend});
	std::vector<uint32_t> noteChannels;
	std::vector<uint32_t> bent;
	for (const plugin::Event& event : synth.out)
	{
		const uint32_t status = event.data[0] & 0xF0U;
		if (status == 0x90)
			noteChannels.push_back(event.data[0] & 0x0FU);
		else if (status == 0xE0 && event.offset == 20)
			bent.push_back(event.data[0] & 0x0FU);
	}
	REQUIRE(noteChannels.size() == 2);
	CHECK(noteChannels[0] != 0); // the zone's manager channel
	CHECK(noteChannels[1] != 0);
	CHECK(noteChannels[0] != noteChannels[1]);
	CHECK(bent == std::vector<uint32_t>{noteChannels[0]});
	REQUIRE(!synth.out.empty());
	CHECK((synth.out[0].data[0] & 0xFFU) == 0xB0); // the zone's setup comes first
	synth.stop();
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

TEST_CASE("the keys an editor doesn't use reach the engine on macOS", "[integration][au]")
{
	@autoreleasepool
	{
		pluginhost::EditorFrames frames(false, static_cast<uint32_t>(getpid()), [] {});
		Listener listener;
		const std::unique_ptr<plugin::remote::EditorFrame> frame =
			frames.factory()(plugin::WindowApi::Cocoa, "Keys", listener);
		REQUIRE(frame);
		NSView* const content = contentOf(*frame);
		NSWindow* const window = content.window;
		GnubaseTestKeyView* const view = [[GnubaseTestKeyView alloc] initWithFrame:content.bounds];
		[content addSubview:view];
		REQUIRE([window makeFirstResponder:view]);
		const auto key = [window](NSEventType type, unsigned short code, NSEventModifierFlags flags = 0, bool repeat = false)
		{ return keyEvent(window, type, code, flags, repeat); };
		[window sendEvent:key(NSEventTypeKeyDown, g_space)];
		[window sendEvent:key(NSEventTypeKeyDown, g_space, 0, true)];
		REQUIRE(listener.keys.size() == 2);
		CHECK(listener.keys[0].character == ' ');
		CHECK(listener.heard() == Keys{{44, 0, 1, 0}, {44, 0, 1, 1}});
		[window sendEvent:key(NSEventTypeKeyUp, g_space)];
		[window sendEvent:key(NSEventTypeKeyUp, g_space)]; // whose press went elsewhere
		CHECK(listener.heard() == Keys{{44, 0, 0, 0}});

		// The view's own key, and one with modifiers, which has no character of AppKit's own.
		[window sendEvent:key(NSEventTypeKeyDown, 7)];
		CHECK(view.used == 1);
		CHECK(listener.heard().empty());
		[window sendEvent:key(NSEventTypeKeyDown, 122, NSEventModifierFlagShift | NSEventModifierFlagOption)]; // F1
		REQUIRE(listener.keys.size() == 1);
		CHECK(listener.keys[0].character == 0);
		CHECK(listener.heard() == Keys{{58, plugin::KeyEvent::Shift | plugin::KeyEvent::Alt, 1, 0}});

		// Another window gets the keys: the release of the one that is down.
		[NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidResignKeyNotification object:window];
		CHECK(listener.heard() == Keys{{58, 0, 0, 0}});

		// With Command: a key equivalent first, and as every other key if nobody took that, as the application does it.
		const auto press = [&](unsigned short code)
		{
			NSEvent* const event = key(NSEventTypeKeyDown, code, NSEventModifierFlagCommand);
			const bool taken = [window performKeyEquivalent:event];
			if (!taken)
				[window sendEvent:event];
			return taken;
		};
		CHECK(press(7));
		CHECK(view.used == 2);
		CHECK(!press(6));
		CHECK(view.used == 3);
		CHECK(listener.heard().empty());
		CHECK(!press(1)); // Cmd+S
		CHECK(listener.heard() == Keys{{22, plugin::KeyEvent::Command, 1, 0}});

		// A release while Command is down, of a key pressed with it and of one that was held before.
		const auto releaseWithCommand = [&](unsigned short code)
		{
			[NSApp postEvent:key(NSEventTypeKeyUp, code, NSEventModifierFlagCommand) atStart:NO];
			// AppKit may hand out a posted event only in a later pass.
			return eventually(
				[&]
				{
					frames.pump([] {});
					return !listener.keys.empty();
				});
		};
		REQUIRE(releaseWithCommand(1));
		CHECK(listener.heard() == Keys{{22, plugin::KeyEvent::Command, 0, 0}});
		[window sendEvent:key(NSEventTypeKeyDown, g_space)];
		CHECK(listener.heard() == Keys{{44, 0, 1, 0}});
		REQUIRE(releaseWithCommand(g_space));
		CHECK(listener.heard() == Keys{{44, plugin::KeyEvent::Command, 0, 0}});
	}
}

TEST_CASE("the keys a CLAP or VST3 editor doesn't use reach the engine on macOS", "[integration]")
{
	@autoreleasepool
	{
		const bool clap = GENERATE(true, false);
		CAPTURE(clap);
		const std::unique_ptr<pluginhost::Format> format =
			clap ? pluginhost::makeClapFormat() : pluginhost::makeVst3Format();
		const std::unique_ptr<plugin::Factory> factory = format->load(
			clap ? (std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "clap" / "gnubase-test-gain.clap").string()
				 : GNUBASE_VST3_ADAPTERTEST);
		LocalHost host;
		const std::unique_ptr<plugin::Plugin> plugin = factory->create(factory->descriptor(0).id, host);
		REQUIRE(plugin);
		REQUIRE(plugin->init());

		pluginhost::EditorFrames frames(false, static_cast<uint32_t>(getpid()), [] {});
		Listener listener;
		const std::unique_ptr<plugin::remote::EditorFrame> frame =
			frames.factory()(plugin::WindowApi::Cocoa, "Keys", listener);
		REQUIRE(frame);
		auto& gui = ext<plugin::Gui>(*plugin);
		REQUIRE(gui.guiCreate(plugin::WindowApi::Cocoa, false));
		REQUIRE(gui.guiSetParent(frame->window()));
		// The plugin's own view has the keys.
		NSView* const view = contentOf(*frame).subviews.lastObject;
		REQUIRE(view != nil);
		NSWindow* const window = view.window;
		REQUIRE([window makeFirstResponder:view]);
		[window sendEvent:keyEvent(window, NSEventTypeKeyDown, g_space)];
		[window sendEvent:keyEvent(window, NSEventTypeKeyUp, g_space)];
		CHECK(listener.heard() == Keys{{44, 0, 1, 0}, {44, 0, 0, 0}});
		gui.guiDestroy();
		CHECK(contentOf(*frame).subviews.count == 0);
	}
}

TEST_CASE("an editor's frame tells where it is and of clicks into it on macOS", "[integration]")
{
	@autoreleasepool
	{
		pluginhost::EditorFrames frames(false, static_cast<uint32_t>(getpid()), [] {});
		Listener listener;
		const std::unique_ptr<plugin::remote::EditorFrame> frame =
			frames.factory()(plugin::WindowApi::Cocoa, "Frame", listener);
		REQUIRE(frame);
		NSWindow* const window = contentOf(*frame).window;
		frame->setSize(300, 200);
		CHECK(listener.bounds == plugin::EditorArea{}); // it doesn't show yet
		frame->show();
		plugin::EditorArea bounds;
		REQUIRE(frame->bounds(bounds));
		const CGFloat top = NSMaxY(NSScreen.screens.firstObject.frame);
		const auto title = static_cast<uint32_t>(NSHeight(window.frame)) - 200;
		CHECK(title > 0);
		CHECK(bounds == plugin::EditorArea{-32000, static_cast<int32_t>(top - NSMaxY(window.frame)), 300, 200 + title});

		// The user moves it, and the editor becomes larger: its upper left corner stays.
		[window setFrameOrigin:NSMakePoint(-20000, top - 500)];
		const plugin::EditorArea moved{-20000, static_cast<int32_t>(500 - 200 - title), 300, 200 + title};
		CHECK(listener.bounds == moved);
		frame->setSize(400, 250);
		CHECK(listener.bounds == plugin::EditorArea{moved.x, moved.y, 400, 250 + title});

		const auto press = [window](NSEventType type)
		{
			[window sendEvent:[NSEvent mouseEventWithType:type
												 location:NSMakePoint(20, 20)
											modifierFlags:0
												timestamp:0
											 windowNumber:window.windowNumber
												  context:nil
											  eventNumber:0
											   clickCount:1
												 pressure:1]];
		};
		press(NSEventTypeLeftMouseDown);
		press(NSEventTypeLeftMouseUp);
		CHECK(listener.presses == 1);
		press(NSEventTypeRightMouseDown);
		CHECK(listener.presses == 2);
		// Also in a docked one, for GNUbase's window under it.
		const plugin::EditorArea area{100, 200, 640, 120};
		uint32_t width = 0;
		uint32_t height = 0;
		REQUIRE(frame->dock(&area, width, height));
		press(NSEventTypeLeftMouseDown);
		CHECK(listener.presses == 3);

		// GNUbase's window in full screen has a space of its own, on which the frame shows only like this.
		CHECK((window.collectionBehavior & NSWindowCollectionBehaviorFullScreenAuxiliary) != 0);
		CHECK((window.collectionBehavior & NSWindowCollectionBehaviorCanJoinAllSpaces) != 0);
	}
}

TEST_CASE("a floating editor's windows on macOS pass on their keys and hide while Kuhbeat is minimized", "[integration]")
{
	@autoreleasepool
	{
		const auto process = static_cast<uint32_t>(getpid()); // this test is GNUbase and the host process
		platform::MinimizedNotice notice(process);
		pluginhost::EditorFrames frames(false, process, [] {});
		Listener listener;
		const auto make = []
		{
			NSWindow* const window = [[NSWindow alloc] initWithContentRect:NSMakeRect(-20000, 100, 200, 100)
																 styleMask:NSWindowStyleMaskBorderless
																   backing:NSBackingStoreBuffered
																	 defer:NO];
			window.releasedWhenClosed = NO;
			return window;
		};
		[NSApplication sharedApplication];
		NSWindow* const others = make(); // another plugin's
		[others orderFrontRegardless];
		std::unique_ptr<plugin::remote::FloatingEditor> editor =
			frames.floatingFactory()(plugin::WindowApi::Cocoa, listener);
		REQUIRE(editor);
		NSWindow* const window = make(); // as the plugin does when it creates its editor
		GnubaseTestKeyView* const view = [[GnubaseTestKeyView alloc] initWithFrame:window.contentView.bounds];
		[window.contentView addSubview:view];
		REQUIRE([window makeFirstResponder:view]);
		window.collectionBehavior =
			NSWindowCollectionBehaviorMoveToActiveSpace | NSWindowCollectionBehaviorFullScreenPrimary;
		editor->created();
		// AppKit allows only one of each kind.
		CHECK(window.collectionBehavior ==
			(NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary));
		editor->beforeShow();
		[window orderFrontRegardless];
		editor->shown();
		CHECK(window.level == NSFloatingWindowLevel); // in front of GNUbase's windows
		CHECK(others.level == NSNormalWindowLevel);

		[window sendEvent:keyEvent(window, NSEventTypeKeyDown, g_space)];
		[window sendEvent:keyEvent(window, NSEventTypeKeyDown, 7)]; // the view uses it
		CHECK(listener.heard() == Keys{{44, 0, 1, 0}});
		[NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidResignKeyNotification object:window];
		CHECK(listener.heard() == Keys{{44, 0, 0, 0}});

		const auto shows = [&frames](NSWindow* each, bool visible)
		{
			return eventually(
				[&]
				{
					frames.pump([] {});
					return each.visible == visible;
				});
		};
		notice.set(true);
		CHECK(shows(window, false));
		CHECK(others.visible);
		notice.set(false);
		CHECK(shows(window, true));
		// The engine hides it meanwhile: it stays hidden.
		notice.set(true);
		CHECK(shows(window, false));
		editor->hidden();
		notice.set(false);
		frames.pump([] {});
		editor->beforeShow();
		CHECK(!window.visible);
		// It shows while GNUbase is minimized: not before that is restored.
		notice.set(true);
		frames.pump([] {});
		[window orderFrontRegardless];
		editor->shown();
		CHECK(shows(window, false));
		notice.set(false);
		CHECK(shows(window, true));
		// The plugin may keep its window, whose keys go nowhere then.
		CHECK(window.nextResponder != nil);
		editor.reset();
		CHECK(window.nextResponder == nil);
		[window sendEvent:keyEvent(window, NSEventTypeKeyUp, g_space)];
		CHECK(listener.keys.empty());
		[window close];
		[others close];
	}
}

TEST_CASE("an editor hides while GNUbase is minimized on macOS", "[integration]")
{
	@autoreleasepool
	{
		const auto process = static_cast<uint32_t>(getpid()); // this test is GNUbase and the host process
		platform::MinimizedNotice notice(process);
		Listener listener;
		const auto shows = [](pluginhost::EditorFrames& frames, const plugin::remote::EditorFrame& frame, bool visible)
		{
			return eventually(
				[&]
				{
					frames.pump([] {});
					return contentOf(frame).window.visible == visible;
				});
		};
		{
			pluginhost::EditorFrames frames(false, process, [] {});
			const auto make = [&] { return frames.factory()(plugin::WindowApi::Cocoa, "Frame", listener); };
			const std::unique_ptr<plugin::remote::EditorFrame> shown = make();
			const std::unique_ptr<plugin::remote::EditorFrame> hidden = make();
			const std::unique_ptr<plugin::remote::EditorFrame> late = make();
			const std::unique_ptr<plugin::remote::EditorFrame> docked = make();
			const plugin::EditorArea area{100, 200, 640, 120};
			uint32_t width = 0;
			uint32_t height = 0;
			REQUIRE(docked->dock(&area, width, height));
			shown->show();
			hidden->show();
			docked->show();
			CHECK(contentOf(*docked).window.visible);
			CHECK(contentOf(*shown).window.visible);
			notice.set(true);
			CHECK(shows(frames, *shown, false));
			CHECK(shows(frames, *hidden, false));
			CHECK(shows(frames, *docked, false));
			REQUIRE(docked->dock(&area, width, height)); // its area moves meanwhile
			CHECK(!contentOf(*docked).window.visible);
			// What is shown and hidden meanwhile comes back that way.
			late->show();
			CHECK(!contentOf(*late).window.visible);
			hidden->hide();
			notice.set(false);
			CHECK(shows(frames, *shown, true));
			CHECK(shows(frames, *late, true));
			CHECK(shows(frames, *docked, true));
			CHECK(!contentOf(*hidden).window.visible);
			notice.set(true);
			CHECK(shows(frames, *shown, false));
		}
		// A host process that starts while GNUbase is minimized.
		pluginhost::EditorFrames frames(false, process, [] {});
		const std::unique_ptr<plugin::remote::EditorFrame> frame =
			frames.factory()(plugin::WindowApi::Cocoa, "Frame", listener);
		frame->show();
		CHECK(!contentOf(*frame).window.visible);
		notice.set(false);
		CHECK(shows(frames, *frame, true));
	}
}

TEST_CASE("an editor shows once a window of Kuhbeat's is on the space that shows on macOS", "[integration]")
{
	@autoreleasepool
	{
		// No application is the active one, which counts as GNUbase.
		const Method front = class_getInstanceMethod([NSWorkspace class], @selector(frontmostApplication));
		const IMP none = imp_implementationWithBlock(^NSRunningApplication*(id) { return nil; });
		const IMP original = method_setImplementation(front, none);
		const std::shared_ptr<void> restore(nullptr,
			[&](void*)
			{
				method_setImplementation(front, original);
				imp_removeBlock(none);
			});
		const auto process = static_cast<uint32_t>(getpid()); // this test is GNUbase and the host process
		platform::MinimizedNotice notice(process);
		pluginhost::EditorFrames frames(true, process, [] {});
		Listener listener;
		// Left of every monitor, and not over GNUbase's window.
		const plugin::EditorArea area{-20000, 100, 300, 200};
		const auto open = [&]
		{
			std::unique_ptr<plugin::remote::EditorFrame> frame =
				frames.factory()(plugin::WindowApi::Cocoa, "Frame", listener);
			uint32_t width = 0;
			uint32_t height = 0;
			REQUIRE(frame->dock(&area, width, height));
			frame->show();
			return frame;
		};
		const auto shows = [&frames](const plugin::remote::EditorFrame& frame, bool visible)
		{
			return eventually(
				[&]
				{
					frames.pump([] {});
					return contentOf(frame).window.visible == visible;
				});
		};
		const std::unique_ptr<plugin::remote::EditorFrame> early = open();
		CHECK(!contentOf(*early).window.visible);

		// GNUbase, which stays the active application, opens a window there.
		NSWindow* const window = [[NSWindow alloc] initWithContentRect:NSMakeRect(-19000, 100, 200, 100)
															 styleMask:NSWindowStyleMaskBorderless
															   backing:NSBackingStoreBuffered
																 defer:NO];
		window.releasedWhenClosed = NO;
		const auto listed = [window]
		{
			const std::vector<ShownWindow> windows = shownWindows();
			return std::any_of(windows.begin(), windows.end(),
				[number = window.windowNumber](const ShownWindow& each) { return each.number == number; });
		};
		[window orderFrontRegardless];
		REQUIRE(runUntil(listed));
		const std::unique_ptr<plugin::remote::EditorFrame> late = open();
		CHECK(contentOf(*late).window.visible);
		CHECK(!contentOf(*early).window.visible);
		notice.set(false); // as its window system does for a window that shows or goes
		CHECK(shows(*early, true));

		[window orderOut:nil];
		REQUIRE(runUntil([&] { return !listed(); }));
		notice.set(false);
		CHECK(shows(*early, false));
		CHECK(shows(*late, false));
	}
}

TEST_CASE("an editor's frame on macOS covers an area without a title bar, and is a window again", "[integration][au]")
{
	@autoreleasepool
	{
		pluginhost::EditorFrames frames(false, static_cast<uint32_t>(getpid()), [] {});
		Listener listener;
		const std::unique_ptr<plugin::remote::EditorFrame> frame =
			frames.factory()(plugin::WindowApi::Cocoa, "Docked", listener);
		REQUIRE(frame);
		frame->setSize(300, 200);
		NSView* const content = contentOf(*frame);
		NSWindow* const window = content.window;
		GnubaseTestKeyView* const view = [[GnubaseTestKeyView alloc] initWithFrame:NSMakeRect(0, 0, 300, 200)];
		[content addSubview:view];
		REQUIRE([window makeFirstResponder:view]);
		frame->show();
		const NSInteger level = window.level;

		const plugin::EditorArea area{100, 200, 640, 120};
		uint32_t width = 0;
		uint32_t height = 0;
		REQUIRE(frame->dock(&area, width, height));
		CHECK(width == 640);
		CHECK(height == 120);
		CHECK((window.styleMask & (NSWindowStyleMaskTitled | NSWindowStyleMaskResizable)) == 0);
		CHECK(NSEqualSizes(window.frame.size, NSMakeSize(640, 120)));
		CHECK(window.screen == nil); // tests' frames stay where no monitor shows them
		CHECK(window.visible);
		CHECK(window.level < level); // behind the editors in windows of their own
		// The view keeps its parent, the keys and its place at the top: what doesn't fit is cut off at the bottom.
		CHECK(window.contentView == content);
		CHECK(window.canBecomeKeyWindow);
		CHECK(window.firstResponder == view);
		CHECK(NSMaxY([view convertRect:view.bounds toView:nil]) == 120.0);

		frame->hide();
		REQUIRE(frame->dock(&area, width, height));
		CHECK(!window.visible); // only show() shows it
		frame->show();

		REQUIRE(frame->dock(nullptr, width, height));
		frame->setSize(300, 200);
		CHECK((window.styleMask & NSWindowStyleMaskTitled) != 0);
		CHECK(NSEqualSizes(content.frame.size, NSMakeSize(300, 200)));
		CHECK([window.title isEqualToString:@"Docked"]);
		CHECK(window.firstResponder == view);
		CHECK(window.level == level);
		CHECK(listener.resizes == 0); // nothing of it was the user's doing
	}
}

TEST_CASE("a docked editor is right above the window of the engine's process it covers on macOS", "[integration][au]")
{
	const plugins::PluginScanner::Result scanned =
		plugins::PluginScanner(GNUBASE_SHIPPED_PLUGINHOST).scan(component("gain"), test::g_waitTimeout);
	INFO(scanned.error);
	REQUIRE(scanned.ok());
	@autoreleasepool
	{
		// This process's windows stand in for GNUbase's: they show, but left of every monitor.
		[NSApplication sharedApplication];
		[NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
		const CGFloat top = NSMaxY(NSScreen.screens.firstObject.frame);
		const auto open = [top](CGRect bounds)
		{
			const NSRect content =
				NSMakeRect(NSMinX(bounds), top - NSMaxY(bounds), NSWidth(bounds), NSHeight(bounds));
			NSWindow* const window = [[NSWindow alloc] initWithContentRect:content
																 styleMask:NSWindowStyleMaskBorderless
																   backing:NSBackingStoreBuffered
																	 defer:NO];
			window.releasedWhenClosed = NO;
			[window orderFrontRegardless];
			return window;
		};
		NSWindow* const under = open(CGRectMake(-20000, 100, 800, 600));
		NSWindow* const beside = open(CGRectMake(-19000, 100, 800, 600)); // in front of it, but not at the area
		const auto is = [](NSWindow* window)
		{ return [number = window.windowNumber](const ShownWindow& each) { return each.number == number; }; };
		const auto shows = [](const auto& matches)
		{
			const std::vector<ShownWindow> windows = shownWindows();
			return std::any_of(windows.begin(), windows.end(), matches);
		};
		// AppKit tells the system about this process's windows in the run loop.
		REQUIRE(runUntil([&] { return shows(is(under)) && shows(is(beside)); }));

		plugins::HostManager::Options options;
		options.executable = GNUBASE_SHIPPED_PLUGINHOST;
		plugins::HostManager manager(options);
		manager.setVisibleEditors(true);
		const std::unique_ptr<plugin::remote::RemotePlugin> remote =
			manager.create({scanned.found.value().plugins[0].id, component("gain"), "GNUbase"});
		REQUIRE(remote->init());
		const uint32_t process = remote->host()->processId();
		auto& gui = ext<plugin::Gui>(*remote);
		auto& dock = ext<plugin::GuiDock>(*remote);
		REQUIRE(gui.guiCreate(plugin::WindowApi::Cocoa, false));
		plugin::EditorArea area{-19900, 400, 640, 320};
		REQUIRE(dock.guiDock(&area)); // before it shows, as the engine does it
		REQUIRE(gui.guiShow());

		const auto covers = [process, &area](const ShownWindow& window)
		{
			return window.process == process &&
				CGRectEqualToRect(window.bounds, CGRectMake(area.x, area.y, area.width, area.height));
		};
		bool front = false; // no other application is the active one, as on a machine without a user
		const auto inOrder = [&]
		{
			const std::vector<ShownWindow> windows = shownWindows();
			const auto editor = std::find_if(windows.begin(), windows.end(), covers);
			if (editor >= std::find_if(windows.begin(), windows.end(), is(under)))
				return false;
			front = editor->level > NSNormalWindowLevel;
			return front || editor > std::find_if(windows.begin(), windows.end(), is(beside));
		};
		CHECK(eventually(inOrder));
		uint32_t width = 0;
		uint32_t height = 0;
		REQUIRE(gui.guiSize(width, height)); // it can be resized
		CHECK(width == 640);
		CHECK(height == 320);

		area = {-19950, 350, 600, 300};
		REQUIRE(dock.guiDock(&area));
		CHECK(eventually(inOrder));

		// Without the window under it, as when the user hides GNUbase, it doesn't show alone.
		[under orderOut:nil];
		REQUIRE(runUntil([&] { return !shows(is(under)); }));
		REQUIRE(dock.guiDock(&area));
		CHECK(eventually([&] { return shows(covers) == front; }));
		gui.guiDestroy();
		[beside orderOut:nil];
	}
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
