// SPDX-License-Identifier: GPL-3.0-or-later
// The CLAP adapter (#67, src/pluginhost/clap): the CLAP test plugins (tests/plugins) loaded through it, in the test
// process and in a plugin host process, compared with the same plugins through the test format, bit for bit; and a
// recording CLAP plugin defined here, which shows what reaches a plugin and what comes back from it.
#include "engine/graph/graph.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginslot.h"
#include "platform/log.h"
#include "platform/rt/realtime.h"
#include "plugin/clap/lowlatency.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "plugin/remote/proxy.h"
#include "pluginhost/clap/clapformat.h"
#include "pluginhost/formats.h"
#include "pluginhost/testformat.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <clap/clap.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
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

namespace
{
	constexpr double g_sampleRate = 48000.0;
	constexpr uint32_t g_maxFrames = 256;
	// The test plugins that may be processed with any parameter values in the test process: crash and hang only ever
	// run in a plugin host process (tests/plugins/README.md).
	const char* const g_safePlugins[] = {"gain", "synth", "latency", "paramstress", "stateblob"};

	// One of the shared test plugins as a CLAP file.
	std::string testPlugin(const std::string& name)
	{
		return (std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / "clap" / ("gnubase-test-" + name + ".clap")).string();
	}

	std::string clapId(const std::string& name)
	{
		return "clap:org.gnubase.test." + name;
	}

	// The host side of a plugin, recording what the plugin asks for.
	class RecordingHost final : public plugin::Host,
								public plugin::HostParams,
								public plugin::HostLatency,
								public plugin::HostTail,
								public plugin::HostState,
								public plugin::HostAudioPorts,
								public plugin::HostNotePorts,
								public plugin::HostNoteNames,
								public plugin::HostContextMenu,
								public plugin::HostMenuPopup,
								public plugin::HostVoices,
								public plugin::HostGui,
								public plugin::HostTimers,
								public plugin::HostFileDescriptors,
								public plugin::HostTrackInfo
	{
	public:
		void requestRestart() override { ++restarts; }
		void requestProcess() override { ++processRequests; }
		void requestCallback() override { ++callbacks; }
		void* extension(std::string_view id) override
		{
			if (!offerHostContextMenu && id == plugin::HostContextMenu::extensionId())
				return nullptr;
			if (offerMenuPopup && id == plugin::HostMenuPopup::extensionId())
				return static_cast<plugin::HostMenuPopup*>(this);
			return plugin::provide<plugin::HostParams, plugin::HostLatency, plugin::HostTail, plugin::HostState,
				plugin::HostAudioPorts, plugin::HostNotePorts, plugin::HostNoteNames, plugin::HostVoices,
				plugin::HostContextMenu, plugin::HostGui, plugin::HostTimers, plugin::HostFileDescriptors,
				plugin::HostTrackInfo>(this, id);
		}

		void rescanParams(uint32_t what) override { rescans |= what; }
		void requestParamFlush() override { ++flushRequests; }
		void latencyChanged() override { ++latencyChanges; }
		void tailChanged() override { ++tailChanges; }
		void markStateDirty() override { ++dirty; }
		void rescanAudioPorts() override { ++audioPortRescans; }
		void rescanNotePorts(uint32_t what) override { notePortRescans |= what; }
		void noteNamesChanged() override { ++noteNameChanges; }
		void voiceInfoChanged() override { ++voiceChanges; }
		bool guiRequestResize(uint32_t width, uint32_t height) override
		{
			guiResizeWidth = width;
			guiResizeHeight = height;
			++guiResizeRequests;
			return allowGuiRequests;
		}
		bool guiRequestShow() override
		{
			++guiShowRequests;
			return allowGuiRequests;
		}
		bool guiRequestHide() override
		{
			++guiHideRequests;
			return allowGuiRequests;
		}
		void guiClosed(bool destroyed) override
		{
			guiClosedDestroyed = destroyed;
			++guiClosedCalls;
		}
		void guiKeyUnhandled(const plugin::KeyEvent& /*key*/) override {}
		bool populateHostContextMenu(uint32_t param, std::vector<plugin::MenuItem>& items) override
		{
			items.clear();
			++contextPopulates;
			lastPopulateParam = param;
			if (!populateHostMenu)
				return false;
			using Kind = plugin::MenuItem::Kind;
			if (param != plugin::g_noParam)
			{
				items = {{Kind::Entry, 24, "Host Param", true, false}};
				return true;
			}
			items = {{Kind::Entry, 21, "Host Entry", false, false}, {Kind::Entry, 22, "Host Checked", true, true},
				{Kind::Separator, 0, "", true, false}, {Kind::BeginSubmenu, 0, "Host Submenu", true, false},
				{Kind::Entry, 23, "Host Child", true, false}, {Kind::EndSubmenu, 0, "", true, false}};
			return true;
		}
		bool performHostContextMenuAction(uint32_t param, uint32_t action) override
		{
			++contextPerforms;
			lastPerformParam = param;
			lastPerformAction = action;
			return action != 99;
		}
		bool hostContextMenuCanPopup() const override
		{
			++contextCanPopups;
			return allowContextPopup;
		}
		bool hostContextMenuPopup(uint32_t param, int32_t x, int32_t y) override
		{
			++contextPopups;
			lastPopupParam = param;
			lastPopupX = x;
			lastPopupY = y;
			return allowContextPopup;
		}
		uint32_t popUpHostMenu(
			uint32_t param, const std::vector<plugin::MenuItem>& items, int32_t x, int32_t y) override
		{
			menuPopupItems = items;
			lastPopupParam = param;
			lastPopupX = x;
			lastPopupY = y;
			return allowContextPopup ? ++menuPopups : 0;
		}
		uint32_t registerTimer(uint32_t periodMs) override
		{
			timerPeriod = periodMs;
			return registeredTimer = nextTimer++;
		}
		bool unregisterTimer(uint32_t timerId) override
		{
			unregisteredTimer = timerId;
			return true;
		}
		bool registerFileDescriptor(int fd, uint32_t flags) override
		{
			fileDescriptor = fd;
			fileDescriptorFlags = flags;
			return fd >= 0;
		}
		bool modifyFileDescriptor(int fd, uint32_t flags) override
		{
			fileDescriptor = fd;
			fileDescriptorFlags = flags;
			return fd >= 0;
		}
		bool unregisterFileDescriptor(int fd) override
		{
			unregisteredFileDescriptor = fd;
			return fd >= 0;
		}
		bool trackInfo(plugin::TrackInfo& info) const override
		{
			if (!hasTrackInfo)
				return false;
			info = track;
			return true;
		}

		std::atomic<int> restarts{0};
		std::atomic<int> processRequests{0};
		std::atomic<int> callbacks{0};
		std::atomic<uint32_t> rescans{0};
		std::atomic<int> flushRequests{0};
		std::atomic<int> latencyChanges{0};
		std::atomic<int> tailChanges{0};
		std::atomic<int> dirty{0};
		std::atomic<int> voiceChanges{0};
		std::atomic<int> noteNameChanges{0};
		std::atomic<int> audioPortRescans{0};
		std::atomic<uint32_t> notePortRescans{0};
		std::atomic<int> guiResizeRequests{0};
		std::atomic<uint32_t> guiResizeWidth{0};
		std::atomic<uint32_t> guiResizeHeight{0};
		std::atomic<int> guiShowRequests{0};
		std::atomic<int> guiHideRequests{0};
		std::atomic<int> guiClosedCalls{0};
		std::atomic<bool> guiClosedDestroyed{false};
		std::atomic<bool> allowGuiRequests{true};
		std::atomic<bool> offerHostContextMenu{true};
		bool offerMenuPopup = false;
		uint32_t menuPopups = 0;
		std::vector<plugin::MenuItem> menuPopupItems;
		std::atomic<bool> populateHostMenu{true};
		mutable std::atomic<bool> allowContextPopup{true};
		mutable std::atomic<int> contextCanPopups{0};
		std::atomic<int> contextPopulates{0};
		std::atomic<int> contextPerforms{0};
		std::atomic<int> contextPopups{0};
		std::atomic<uint32_t> lastPopulateParam{0};
		std::atomic<uint32_t> lastPerformParam{0};
		std::atomic<uint32_t> lastPerformAction{0};
		std::atomic<uint32_t> lastPopupParam{0};
		std::atomic<int32_t> lastPopupX{0};
		std::atomic<int32_t> lastPopupY{0};
		std::atomic<uint32_t> timerPeriod{0};
		std::atomic<uint32_t> registeredTimer{0};
		std::atomic<uint32_t> unregisteredTimer{0};
		std::atomic<int> fileDescriptor{-1};
		std::atomic<uint32_t> fileDescriptorFlags{0};
		std::atomic<int> unregisteredFileDescriptor{-1};
		plugin::TrackInfo track;
		bool hasTrackInfo = false;
		uint32_t nextTimer = 41;
	};

	template <typename Ext> Ext& ext(plugin::Plugin& plugin)
	{
		Ext* found = plugin::extension<Ext>(plugin);
		REQUIRE(found != nullptr);
		return *found;
	}

	double valueOf(plugin::Plugin& plugin, uint32_t param)
	{
		double value = -1.0;
		REQUIRE(ext<plugin::Params>(plugin).paramValue(param, value));
		return value;
	}

	template <typename Condition>
	bool eventually(Condition condition, std::chrono::milliseconds timeout = test::g_waitTimeout)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (!condition())
		{
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return true;
	}

	// A test plugin twice, initialized: through the CLAP adapter from its file, and through the test format.
	class Pair
	{
	public:
		explicit Pair(const std::string& name)
			: m_factory(pluginhost::makeClapFormat()->load(testPlugin(name))),
			  clap(m_factory->create(clapId(name), clapHost)),
			  test(testformat::createTestPlugin("test:" + name, testHost))
		{
			REQUIRE(clap != nullptr);
			REQUIRE(test != nullptr);
			REQUIRE(clap->init());
			REQUIRE(test->init());
		}

		RecordingHost clapHost;
		RecordingHost testHost;

	private:
		std::unique_ptr<plugin::Factory> m_factory;

	public:
		std::unique_ptr<plugin::Plugin> clap;
		std::unique_ptr<plugin::Plugin> test;
	};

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

	// Processes blocks of an active plugin with buffers for all its ports: every input channel gets the input, its
	// channel c times 1 / (c + 1).
	class Runner
	{
	public:
		explicit Runner(plugin::Plugin& plugin) : m_plugin(plugin)
		{
			setUp(true, m_inputs, m_inputSamples, m_inputPointers);
			setUp(false, m_outputs, m_outputSamples, m_outputPointers);
		}

		// Fills the inputs of a block, without processing it.
		void prepare(const std::vector<float>& input, const std::vector<plugin::Event>& events = {},
			const std::vector<plugin::TransportSegment>& transport = {})
		{
			m_frames = static_cast<uint32_t>(input.size());
			for (size_t port = 0; port < m_inputs.size(); ++port)
			{
				for (uint32_t c = 0; c < m_inputs[port].channelCount; ++c)
				{
					for (uint32_t i = 0; i < m_frames; ++i)
						m_inputPointers[port][c][i] = input[i] / static_cast<float>(c + 1);
				}
			}
			in.clear();
			for (const plugin::Event& event : events)
				REQUIRE(in.push(event));
			m_segments = transport;
			if (m_segments.empty())
				m_segments.emplace_back();
		}

		// Processes the prepared block.
		plugin::ProcessStatus process() noexcept
		{
			out.clear();
			const plugin::Process process{m_frames, m_steadyTime, plugin::ProcessMode::Realtime, m_inputs.data(),
				static_cast<uint32_t>(m_inputs.size()), m_outputs.data(), static_cast<uint32_t>(m_outputs.size()), in,
				out, m_segments.data(), static_cast<uint32_t>(m_segments.size())};
			const plugin::ProcessStatus status = m_plugin.process(process);
			m_steadyTime += m_frames;
			return status;
		}

		// A block: every output channel, one after the other.
		std::vector<float> run(const std::vector<float>& input, const std::vector<plugin::Event>& events = {})
		{
			prepare(input, events);
			REQUIRE(process() == plugin::ProcessStatus::Continue);
			std::vector<float> result;
			for (size_t port = 0; port < m_outputs.size(); ++port)
			{
				for (uint32_t c = 0; c < m_outputs[port].channelCount; ++c)
					result.insert(result.end(), m_outputPointers[port][c], m_outputPointers[port][c] + m_frames);
			}
			return result;
		}

		plugin::AudioBuffer& input(size_t port) { return m_inputs[port]; }
		const plugin::AudioBuffer& output(size_t port) const { return m_outputs[port]; }

		plugin::EventList in{1024, 4096};
		plugin::EventList out{2048, 4096};

	private:
		void setUp(bool input, std::vector<plugin::AudioBuffer>& buffers, std::vector<std::vector<float>>& samples,
			std::vector<std::vector<float*>>& pointers)
		{
			auto& ports = ext<plugin::AudioPorts>(m_plugin);
			const uint32_t count = ports.audioPortCount(input);
			buffers.resize(count);
			samples.resize(count);
			pointers.resize(count);
			for (uint32_t port = 0; port < count; ++port)
			{
				plugin::AudioPortInfo info;
				REQUIRE(ports.audioPortInfo(input, port, info));
				samples[port].assign(size_t{info.channelCount} * g_maxFrames, 0.0f);
				for (uint32_t c = 0; c < info.channelCount; ++c)
					pointers[port].push_back(samples[port].data() + (size_t{c} * g_maxFrames));
				buffers[port].channels = pointers[port].data();
				buffers[port].channelCount = info.channelCount;
			}
		}

		plugin::Plugin& m_plugin;
		std::vector<plugin::AudioBuffer> m_inputs;
		std::vector<plugin::AudioBuffer> m_outputs;
		std::vector<std::vector<float>> m_inputSamples;
		std::vector<std::vector<float>> m_outputSamples;
		std::vector<std::vector<float*>> m_inputPointers;
		std::vector<std::vector<float*>> m_outputPointers;
		std::vector<plugin::TransportSegment> m_segments;
		uint32_t m_frames = 0;
		int64_t m_steadyTime = 0;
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

	// Deterministic noise, so differences show in every sample.
	class Noise
	{
	public:
		uint32_t next()
		{
			m_state = (m_state * 1664525U) + 1013904223U;
			return m_state >> 8;
		}

		double unit() { return static_cast<double>(next() % 10001) / 10000.0; }

		std::vector<float> block(uint32_t frames)
		{
			std::vector<float> samples(frames);
			for (float& sample : samples)
				sample = static_cast<float>(unit() - 0.5);
			return samples;
		}

	private:
		uint32_t m_state = 12345;
	};

	// A value in the parameter's range, on a step if it is stepped.
	double valueIn(const plugin::ParamInfo& info, double unit)
	{
		double value = info.minimum + (unit * (info.maximum - info.minimum));
		if (info.stepCount > 0)
			value = info.minimum + static_cast<double>(static_cast<uint32_t>(unit * info.stepCount));
		return value;
	}

	void checkSameEvents(const plugin::EventList& actual, const plugin::EventList& expected)
	{
		REQUIRE(actual.size() == expected.size());
		for (size_t i = 0; i < actual.size(); ++i)
		{
			INFO("event " << i);
			const plugin::Event& a = actual[i];
			const plugin::Event& e = expected[i];
			CHECK(a.offset == e.offset);
			CHECK(a.type == e.type);
			CHECK(a.flags == e.flags);
			CHECK(a.port == e.port);
			CHECK(a.noteId == e.noteId);
			CHECK(a.channel == e.channel);
			CHECK(a.key == e.key);
			CHECK(a.param == e.param);
			CHECK(a.value == e.value);
		}
	}

	// An input bus, a plugin slot and an output bus, in a compiled graph, as the engine hosts a plugin.
	class SlotGraph
	{
	public:
		explicit SlotGraph(std::unique_ptr<plugin::Plugin> plugin)
			: m_slot(std::make_shared<engine::plugins::PluginSlot>(std::move(plugin)))
		{
			m_slot->setProcessMode(plugin::ProcessMode::Offline);
			engine::graph::GraphDesc desc;
			desc.nodes = {{engine::graph::NodeKind::InputBus, 1, engine::ChannelFormat::Stereo, nullptr},
				{engine::graph::NodeKind::PluginSlot, 2, engine::ChannelFormat::Stereo, m_slot},
				{engine::graph::NodeKind::OutputBus, 3, engine::ChannelFormat::Stereo, nullptr}};
			desc.audio = {{0, 1}, {1, 2}};
			m_graph = std::make_unique<engine::graph::CompiledGraph>(desc, g_sampleRate, g_maxFrames);
		}

		engine::plugins::PluginSlot& slot() const { return *m_slot; }

		// A block of `input` (the right channel: half its negative) with the events; both output channels one after
		// the other.
		std::vector<float> render(
			const std::vector<float>& input, const std::vector<engine::graph::ProcessEvent>& events = {})
		{
			const auto frames = static_cast<uint32_t>(input.size());
			float* const* in = m_graph->audio(0);
			for (uint32_t i = 0; i < frames; ++i)
			{
				in[0][i] = input[i];
				in[1][i] = -0.5f * input[i];
			}
			for (const engine::graph::ProcessEvent& event : events)
				m_graph->events(1).add(event);
			m_graph->process(frames);
			float* const* out = m_graph->audio(2);
			std::vector<float> output(out[0], out[0] + frames);
			output.insert(output.end(), out[1], out[1] + frames);
			return output;
		}

	private:
		std::shared_ptr<engine::plugins::PluginSlot> m_slot;
		std::unique_ptr<engine::graph::CompiledGraph> m_graph;
	};

	std::atomic<int> g_violations{0};

	void countViolation(const char* /*what*/) noexcept
	{
		++g_violations;
	}

	engine::graph::ProcessEvent parameterChange(uint32_t offset, uint32_t id, double value)
	{
		engine::graph::ProcessEvent event;
		event.offset = offset;
		event.type = engine::graph::ProcessEvent::Type::Parameter;
		event.parameter = id;
		event.parameterValue = value;
		return event;
	}

	engine::graph::ProcessEvent note(engine::graph::ProcessEvent::Type type, uint32_t offset, uint8_t key)
	{
		engine::graph::ProcessEvent event;
		event.offset = offset;
		event.type = type;
		event.key = key;
		event.velocity = 50000;
		return event;
	}

	// ---- A recording CLAP plugin: what reaches it, and output events of every kind ----

	namespace recorder
	{
		constexpr uint32_t g_cutoff = 7; // modulatable, also per note, with a cookie
		constexpr uint32_t g_mode = 9;   // stepped, an enum of four values
		int g_cookie = 0;                // the cutoff's cookie is its address
		std::string g_presetDirectory;   // declared as the preset discovery location
		uint32_t g_presetLoadKind = 99;
		std::string g_presetLoadLocation;
		std::string g_presetLoadKey;
		int g_presetLoadCalls = 0;

		// One recorded input event: its bytes, and a system exclusive message's bytes.
		union AnyEvent
		{
			clap_event_header_t header;
			clap_event_note_t note;
			clap_event_note_expression_t expression;
			clap_event_param_value_t value;
			clap_event_param_mod_t mod;
			clap_event_transport_t transport;
			clap_event_midi_t midi;
			clap_event_midi_sysex_t sysex;
			clap_event_midi2_t midi2;
		};

		struct Recorded
		{
			AnyEvent event{};
			std::vector<uint8_t> sysex;
		};

		// One item of the host's context menu as the plugin's builder got it.
		struct ClapMenuItem
		{
			uint32_t kind = 0;
			std::string label;
			bool enabled = true;
			bool checked = false;
			uint32_t action = 0;
		};

		// What the plugin saw, for the test to check. Guarded by a mutex: a block may run on another thread.
		struct Record
		{
			std::mutex mutex;
			std::vector<Recorded> events;       // of the last block or flush
			std::vector<AnyEvent> outputs;      // the next blocks' output events, in place of one of every kind
			std::vector<bool> taken;            // whether the host took each of them in the last block
			clap_event_transport_t transport{}; // the last block's
			bool hadTransport = false;
			int64_t steadyTime = 0;
			uint64_t inputConstantMask = 0;
			bool mainInInit = false;
			bool audioInInit = true;
			bool mainInProcess = true;
			bool audioInProcess = false;
			bool mainInFlush = false;
			bool audioInFlush = true;
			int mainThreadCalls = 0;
			int32_t renderMode = -1;
			int voiceInfoCalls = 0;
			bool voiceInfoMain = false;
			uint32_t loadedContext = 0;
			bool requestFromAudio =
				false;              // the next block calls the host's main-thread functions from the audio thread
			bool wantTimer = false; // init asks the host for a timer and a file descriptor watch
			int fdToWatch = 77;
			bool timerSupport = false;
			bool fdSupport = false;
			bool timerRegistered = false;
			bool fdRegistered = false;
			uint32_t timerId = 0;
			int timerCallbacks = 0;
			uint32_t lastTimer = 0;
			int fdCallbacks = 0;
			int lastFd = -1;
			uint32_t lastFdFlags = 0;
			// Context menus.
			bool contextMenuPopulateFails = false;
			std::vector<ClapMenuItem> contextMenuItems; // a parameter's entries, instead of the usual one
			bool contextMenuTargetNull = true;
			uint32_t contextMenuTargetKind = 0;
			uint32_t contextMenuTargetId = 0;
			uint32_t contextMenuPerformParam = 0;
			uint32_t contextMenuPerformAction = 0;
			bool contextMenuSupportsTitle = true;
			bool contextMenuAddsTitle = true;
			// Host context menu calls the plugin makes.
			bool hostContextMenuOffer = false;
			bool hostContextMenuCanPopup = false;
			bool hostContextMenuPopup = false;
			bool hostContextMenuPopulated = false;
			bool hostContextMenuPerform = false;
			bool hostContextMenuPerformUnknown = true;
			std::vector<ClapMenuItem> hostMenuItems;
			// Configurable audio ports and activation.
			struct ConfigRequest
			{
				bool input = false;
				uint32_t index = 0;
				uint32_t channelCount = 0;
				std::string portType;
				bool hasDetails = false;
				std::vector<uint8_t> channelMap;
				uint32_t ordering = 0;
				uint32_t normalization = 0;
			};
			std::vector<ConfigRequest> configRequests;
			bool acceptConfig = true;
			int applyCalls = 0;
			bool activatableWhileProcessing = true;
			struct ActivationCheck
			{
				bool main = false;
				bool audio = false;
			};
			std::vector<ActivationCheck> activationChecks;
			struct ActivationCall
			{
				bool input = false;
				uint32_t index = 0;
				bool active = false;
				uint32_t sampleSize = 0;
				bool main = false;
				bool audio = false;
			};
			std::vector<ActivationCall> activationCalls;
			// The side input port's layout, for surround and ambisonic reporting.
			bool sideSurround = false;
			bool sideAmbisonic = false;
			uint32_t sideChannels = 1;
			bool mainTakes64Bits = false;
			bool sideTakes64Bits = false;
			std::vector<uint8_t> sideChannelMap;
			uint32_t sideAmbisonicOrdering = CLAP_AMBISONIC_ORDERING_ACN;
			uint32_t sideAmbisonicNormalization = CLAP_AMBISONIC_NORMALIZATION_SN3D;
			// The fake editor.
			bool guiCreated = false;
			bool guiFloating = false;
			std::string guiApi;
			std::string guiTitle;
			std::string guiTransientApi;
			uint64_t guiTransientHandle = 0;
			uint32_t guiWidth = 640;
			uint32_t guiHeight = 480;
			bool guiResizeHints = true; // what get_resize_hints says
			int guiResizeHintCalls = 0;
			int guiCanResizeCalls = 0;
			int guiAdjustSizeCalls = 0;
			int guiSetSizeCalls = 0;
			int guiSetParentCalls = 0;
			bool guiResizeResult = false;  // what the plugin's request_resize got
			bool guiOpenAtDestroy = false; // the plugin was destroyed while its editor was still open
			int trackInfoChanges = 0;
			bool trackInfoOnMain = false;
			// GNUbase's low-latency extension.
			bool lowLatency = false;
			bool acceptLowLatency = true;
			int lowLatencySets = 0;
			bool lowLatencyOnMain = false;
		};

		Record g_record;
		bool g_offerGui = true;
		bool g_offerContextMenu = true;
		bool g_trackInfoCompat = false;
		// The note input port's dialects.
		constexpr uint32_t g_allInputDialects =
			CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI2;
		uint32_t g_inputDialects = g_allInputDialects;

		const clap_host_t* g_host = nullptr;

		template <typename Ext> const Ext* hostExtension(const char* id)
		{
			return static_cast<const Ext*>(g_host->get_extension(g_host, id));
		}

		bool isMain()
		{
			return hostExtension<clap_host_thread_check_t>(CLAP_EXT_THREAD_CHECK)->is_main_thread(g_host);
		}

		bool isAudio()
		{
			return hostExtension<clap_host_thread_check_t>(CLAP_EXT_THREAD_CHECK)->is_audio_thread(g_host);
		}

		void record(const clap_input_events_t* in)
		{
			g_record.events.clear();
			for (uint32_t i = 0; i < in->size(in); ++i)
			{
				const clap_event_header_t* header = in->get(in, i);
				Recorded recorded;
				std::memcpy(&recorded.event, header, std::min<size_t>(header->size, sizeof(AnyEvent)));
				if (header->type == CLAP_EVENT_MIDI_SYSEX)
				{
					const auto* sysex = reinterpret_cast<const clap_event_midi_sysex_t*>(header);
					recorded.sysex.assign(sysex->buffer, sysex->buffer + sysex->size);
				}
				g_record.events.push_back(std::move(recorded));
			}
		}

		bool push(const clap_output_events_t* out, const clap_event_header_t& event)
		{
			return out->try_push(out, &event);
		}

		// Every kind of output event, in order of time.
		void output(const clap_output_events_t* out)
		{
			const auto header = [](uint32_t size, uint32_t time, uint16_t type, uint32_t flags = 0)
			{ return clap_event_header_t{size, time, CLAP_CORE_EVENT_SPACE_ID, type, flags}; };
			const clap_event_note_t end{header(sizeof(clap_event_note_t), 1, CLAP_EVENT_NOTE_END), 5, 0, 1, 60, 0.0};
			push(out, end.header);
			const clap_event_note_expression_t expression{
				header(sizeof(clap_event_note_expression_t), 2, CLAP_EVENT_NOTE_EXPRESSION),
				CLAP_NOTE_EXPRESSION_PRESSURE, 5, 0, 1, 60, 0.25};
			push(out, expression.header);
			const clap_event_param_value_t value{
				header(sizeof(clap_event_param_value_t), 3, CLAP_EVENT_PARAM_VALUE, CLAP_EVENT_DONT_RECORD), g_mode,
				nullptr, -1, -1, -1, -1, 2.0};
			push(out, value.header);
			const clap_event_param_mod_t mod{
				header(sizeof(clap_event_param_mod_t), 3, CLAP_EVENT_PARAM_MOD), g_cutoff, nullptr, 5, 0, 1, 60, -0.5};
			push(out, mod.header);
			const clap_event_param_gesture_t begin{
				header(sizeof(clap_event_param_gesture_t), 4, CLAP_EVENT_PARAM_GESTURE_BEGIN), g_mode};
			push(out, begin.header);
			const clap_event_param_gesture_t end2{
				header(sizeof(clap_event_param_gesture_t), 5, CLAP_EVENT_PARAM_GESTURE_END), g_mode};
			push(out, end2.header);
			const clap_event_midi_t midi{
				header(sizeof(clap_event_midi_t), 6, CLAP_EVENT_MIDI, CLAP_EVENT_IS_LIVE), 0, {0x90, 64, 100}};
			push(out, midi.header);
			const clap_event_midi2_t midi2{header(sizeof(clap_event_midi2_t), 7, CLAP_EVENT_MIDI2), 0, {1, 2, 3, 4}};
			push(out, midi2.header);
			static const uint8_t bytes[] = {0xF0, 0x01, 0xF7};
			const clap_event_midi_sysex_t sysex{
				header(sizeof(clap_event_midi_sysex_t), 8, CLAP_EVENT_MIDI_SYSEX), 0, bytes, sizeof(bytes)};
			push(out, sysex.header);
			// Neither a transport event nor an event of another space means anything to the engine.
			clap_event_transport_t transport{};
			transport.header = header(sizeof(clap_event_transport_t), 9, CLAP_EVENT_TRANSPORT);
			push(out, transport.header);
			clap_event_header_t other = header(sizeof(clap_event_header_t), 9, 0);
			other.space_id = 77;
			push(out, other);
		}

		// Calls every host function that CLAP allows only on the main thread, and the thread-safe ones.
		void askHost()
		{
			g_host->request_restart(g_host);
			g_host->request_process(g_host);
			g_host->request_callback(g_host);
			hostExtension<clap_host_params_t>(CLAP_EXT_PARAMS)->rescan(g_host, CLAP_PARAM_RESCAN_VALUES);
			hostExtension<clap_host_params_t>(CLAP_EXT_PARAMS)->request_flush(g_host);
			hostExtension<clap_host_latency_t>(CLAP_EXT_LATENCY)->changed(g_host);
			hostExtension<clap_host_tail_t>(CLAP_EXT_TAIL)->changed(g_host);
			hostExtension<clap_host_state_t>(CLAP_EXT_STATE)->mark_dirty(g_host);
			hostExtension<clap_host_audio_ports_t>(CLAP_EXT_AUDIO_PORTS)->rescan(g_host, CLAP_AUDIO_PORTS_RESCAN_NAMES);
			hostExtension<clap_host_note_ports_t>(CLAP_EXT_NOTE_PORTS)->rescan(g_host, CLAP_NOTE_PORTS_RESCAN_NAMES);
			if (const auto* hostNames = hostExtension<clap_host_note_name_t>(CLAP_EXT_NOTE_NAME); hostNames != nullptr)
				hostNames->changed(g_host);
			if (const auto* hostVoices = hostExtension<clap_host_voice_info_t>(CLAP_EXT_VOICE_INFO);
				hostVoices != nullptr)
				hostVoices->changed(g_host);
			if (const auto* hostGui = hostExtension<clap_host_gui_t>(CLAP_EXT_GUI); hostGui != nullptr)
			{
				hostGui->resize_hints_changed(g_host);
				static_cast<void>(hostGui->request_resize(g_host, 300, 200));
				static_cast<void>(hostGui->request_show(g_host));
				static_cast<void>(hostGui->request_hide(g_host));
				hostGui->closed(g_host, true);
			}
		}

		// ---- Context menus: the plugin's entries for the host, and the host's menu for the plugin ----

		bool contextMenuPopulate(const clap_plugin_t* /*plugin*/, const clap_context_menu_target_t* target,
			const clap_context_menu_builder_t* builder)
		{
			const std::scoped_lock lock(g_record.mutex);
			g_record.contextMenuTargetNull = target == nullptr;
			g_record.contextMenuTargetKind = target != nullptr ? target->kind : 0;
			g_record.contextMenuTargetId = target != nullptr ? target->id : 0;
			if (builder == nullptr || builder->add_item == nullptr)
				return false;
			if (target != nullptr && target->kind == CLAP_CONTEXT_MENU_TARGET_KIND_PARAM)
			{
				for (const ClapMenuItem& item : g_record.contextMenuItems)
				{
					const clap_context_menu_entry_t entry{item.label.c_str(), item.enabled, item.action};
					const clap_context_menu_submenu_t submenu{item.label.c_str(), item.enabled};
					const void* data = nullptr;
					if (item.kind == CLAP_CONTEXT_MENU_ITEM_ENTRY)
						data = &entry;
					else if (item.kind == CLAP_CONTEXT_MENU_ITEM_BEGIN_SUBMENU)
						data = &submenu;
					if (!builder->add_item(builder, item.kind, data))
						return false;
				}
				if (!g_record.contextMenuItems.empty())
					return true;
				const clap_context_menu_check_entry_t check{"Param Checked", true, false, 14};
				return builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_CHECK_ENTRY, &check);
			}
			if (target != nullptr && target->kind != CLAP_CONTEXT_MENU_TARGET_KIND_GLOBAL)
				return false;
			g_record.contextMenuSupportsTitle =
				builder->supports != nullptr && builder->supports(builder, CLAP_CONTEXT_MENU_ITEM_TITLE);
			const clap_context_menu_entry_t entry{"Entry", true, 11};
			if (!builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_ENTRY, &entry))
				return false;
			if (g_record.contextMenuPopulateFails)
				return false;
			const clap_context_menu_check_entry_t checked{"Checked", false, true, 12};
			if (!builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_CHECK_ENTRY, &checked))
				return false;
			if (!builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_SEPARATOR, nullptr))
				return false;
			const clap_context_menu_submenu_t submenu{"Submenu", true};
			if (!builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_BEGIN_SUBMENU, &submenu))
				return false;
			const clap_context_menu_entry_t child{"Child", true, 13};
			if (!builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_ENTRY, &child))
				return false;
			if (!builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_END_SUBMENU, nullptr))
				return false;
			const clap_context_menu_item_title_t title{"Title", true};
			g_record.contextMenuAddsTitle = builder->add_item(builder, CLAP_CONTEXT_MENU_ITEM_TITLE, &title);
			return true;
		}

		bool contextMenuPerform(
			const clap_plugin_t* /*plugin*/, const clap_context_menu_target_t* target, clap_id actionId)
		{
			const std::scoped_lock lock(g_record.mutex);
			g_record.contextMenuTargetNull = target == nullptr;
			g_record.contextMenuTargetKind = target != nullptr ? target->kind : 0;
			g_record.contextMenuTargetId = target != nullptr ? target->id : 0;
			g_record.contextMenuPerformParam = target != nullptr ? target->id : plugin::g_noParam;
			g_record.contextMenuPerformAction = actionId;
			return actionId != 99;
		}

		bool hostMenuSupports(const clap_context_menu_builder_t* /*builder*/, clap_context_menu_item_kind_t kind)
		{
			return kind == CLAP_CONTEXT_MENU_ITEM_ENTRY || kind == CLAP_CONTEXT_MENU_ITEM_CHECK_ENTRY ||
				kind == CLAP_CONTEXT_MENU_ITEM_SEPARATOR || kind == CLAP_CONTEXT_MENU_ITEM_BEGIN_SUBMENU ||
				kind == CLAP_CONTEXT_MENU_ITEM_END_SUBMENU;
		}

		bool hostMenuAddItem(
			const clap_context_menu_builder_t* builder, clap_context_menu_item_kind_t kind, const void* data)
		{
			auto& items = *static_cast<std::vector<ClapMenuItem>*>(builder->ctx);
			ClapMenuItem item;
			item.kind = kind;
			if (kind == CLAP_CONTEXT_MENU_ITEM_ENTRY)
			{
				if (data == nullptr)
					return false;
				const auto& entry = *static_cast<const clap_context_menu_entry_t*>(data);
				item.label = entry.label != nullptr ? entry.label : "";
				item.enabled = entry.is_enabled;
				item.action = entry.action_id;
			}
			else if (kind == CLAP_CONTEXT_MENU_ITEM_CHECK_ENTRY)
			{
				if (data == nullptr)
					return false;
				const auto& entry = *static_cast<const clap_context_menu_check_entry_t*>(data);
				item.label = entry.label != nullptr ? entry.label : "";
				item.enabled = entry.is_enabled;
				item.checked = entry.is_checked;
				item.action = entry.action_id;
			}
			else if (kind == CLAP_CONTEXT_MENU_ITEM_BEGIN_SUBMENU)
			{
				if (data == nullptr)
					return false;
				const auto& submenu = *static_cast<const clap_context_menu_submenu_t*>(data);
				item.label = submenu.label != nullptr ? submenu.label : "";
				item.enabled = submenu.is_enabled;
			}
			else if (kind != CLAP_CONTEXT_MENU_ITEM_SEPARATOR && kind != CLAP_CONTEXT_MENU_ITEM_END_SUBMENU)
			{
				return false;
			}
			items.push_back(std::move(item));
			return true;
		}

		// Has the host show its menu for a parameter, or with CLAP_INVALID_ID for the plugin. Without the record's
		// lock: the host asks for the plugin's entries.
		bool popUpHostMenu(clap_id id)
		{
			const auto* menu = hostExtension<clap_host_context_menu_t>(CLAP_EXT_CONTEXT_MENU);
			clap_context_menu_target_t param{};
			param.kind = CLAP_CONTEXT_MENU_TARGET_KIND_PARAM;
			param.id = id;
			return menu != nullptr && menu->popup(g_host, id == CLAP_INVALID_ID ? nullptr : &param, 0, 5, 6);
		}

		void askHostContextMenu()
		{
			const std::scoped_lock lock(g_record.mutex);
			g_record.hostMenuItems.clear();
			const auto* menu = hostExtension<clap_host_context_menu_t>(CLAP_EXT_CONTEXT_MENU);
			g_record.hostContextMenuOffer = menu != nullptr;
			if (menu == nullptr)
				return;
			g_record.hostContextMenuCanPopup = menu->can_popup != nullptr && menu->can_popup(g_host);
			clap_context_menu_target_t param{};
			param.kind = CLAP_CONTEXT_MENU_TARGET_KIND_PARAM;
			param.id = g_cutoff;
			g_record.hostContextMenuPopup = menu->popup != nullptr && menu->popup(g_host, &param, 2, -5, 12);
			clap_context_menu_builder_t clapBuilder{};
			clapBuilder.ctx = &g_record.hostMenuItems;
			clapBuilder.add_item = hostMenuAddItem;
			clapBuilder.supports = hostMenuSupports;
			g_record.hostContextMenuPopulated =
				menu->populate != nullptr && menu->populate(g_host, nullptr, &clapBuilder);
			g_record.hostContextMenuPerform = menu->perform != nullptr && menu->perform(g_host, &param, 24);
			g_record.hostContextMenuPerformUnknown =
				menu->perform != nullptr ? menu->perform(g_host, nullptr, 99) : true;
		}

		clap_process_status process(const clap_plugin_t* /*plugin*/, const clap_process_t* process)
		{
			const std::scoped_lock lock(g_record.mutex);
			g_record.mainInProcess = isMain();
			g_record.audioInProcess = isAudio();
			record(process->in_events);
			g_record.hadTransport = process->transport != nullptr;
			if (process->transport != nullptr)
				g_record.transport = *process->transport;
			g_record.steadyTime = process->steady_time;
			g_record.inputConstantMask = process->audio_inputs[0].constant_mask;
			// The main input passes through.
			for (uint32_t c = 0; c < 2; ++c)
			{
				std::copy(process->audio_inputs[0].data32[c],
					process->audio_inputs[0].data32[c] + process->frames_count, process->audio_outputs[0].data32[c]);
			}
			process->audio_outputs[0].constant_mask = 1;
			if (g_record.outputs.empty())
				output(process->out_events);
			g_record.taken.clear();
			for (const AnyEvent& event : g_record.outputs)
				g_record.taken.push_back(push(process->out_events, event.header));
			if (g_record.requestFromAudio)
				askHost();
			return CLAP_PROCESS_TAIL;
		}

		void flush(const clap_plugin_t* /*plugin*/, const clap_input_events_t* in, const clap_output_events_t* out)
		{
			const std::scoped_lock lock(g_record.mutex);
			g_record.mainInFlush = isMain();
			g_record.audioInFlush = isAudio();
			record(in);
			const clap_event_param_value_t value{
				{sizeof(clap_event_param_value_t), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0}, g_mode,
				nullptr, -1, -1, -1, -1, 1.0};
			push(out, value.header);
		}

		uint32_t audioPortCount(const clap_plugin_t* /*plugin*/, bool input)
		{
			return input ? 2 : 1;
		}

		bool audioPortInfo(const clap_plugin_t* /*plugin*/, uint32_t index, bool input, clap_audio_port_info_t* info)
		{
			if (index >= audioPortCount(nullptr, input))
				return false;
			const std::scoped_lock lock(g_record.mutex);
			const bool side = input && index == 1;
			info->id = 10 + index;
			std::snprintf(info->name, sizeof(info->name), "%s", side ? "Side" : "Main");
			info->flags = side ? 0 : CLAP_AUDIO_PORT_IS_MAIN;
			if (side ? g_record.sideTakes64Bits : g_record.mainTakes64Bits)
				info->flags |= CLAP_AUDIO_PORT_SUPPORTS_64BITS;
			if (side)
			{
				info->channel_count = g_record.sideChannels;
				if (g_record.sideSurround)
					info->port_type = CLAP_PORT_SURROUND;
				else if (g_record.sideAmbisonic)
					info->port_type = CLAP_PORT_AMBISONIC;
				else
					info->port_type = g_record.sideChannels == 1 ? CLAP_PORT_MONO : CLAP_PORT_STEREO;
			}
			else
			{
				info->channel_count = 2;
				info->port_type = CLAP_PORT_STEREO;
			}
			info->in_place_pair = CLAP_INVALID_ID;
			return true;
		}

		bool canApplyConfiguration(
			const clap_plugin_t* /*plugin*/, const clap_audio_port_configuration_request_t* requests, uint32_t count)
		{
			const std::scoped_lock lock(g_record.mutex);
			return g_record.acceptConfig && (requests != nullptr || count == 0);
		}

		bool applyConfiguration(
			const clap_plugin_t* /*plugin*/, const clap_audio_port_configuration_request_t* requests, uint32_t count)
		{
			const std::scoped_lock lock(g_record.mutex);
			++g_record.applyCalls;
			if (!g_record.acceptConfig || (requests == nullptr && count > 0))
				return false;
			g_record.configRequests.clear();
			for (uint32_t i = 0; i < count; ++i)
			{
				const clap_audio_port_configuration_request_t& request = requests[i];
				Record::ConfigRequest recorded;
				recorded.input = request.is_input;
				recorded.index = request.port_index;
				recorded.channelCount = request.channel_count;
				recorded.portType = request.port_type != nullptr ? request.port_type : "";
				if (request.port_type != nullptr && std::strcmp(request.port_type, CLAP_PORT_SURROUND) == 0 &&
					request.port_details != nullptr)
				{
					const auto* map = static_cast<const uint8_t*>(request.port_details);
					recorded.hasDetails = true;
					recorded.channelMap.assign(map, map + request.channel_count);
				}
				else if (request.port_type != nullptr && std::strcmp(request.port_type, CLAP_PORT_AMBISONIC) == 0 &&
					request.port_details != nullptr)
				{
					const auto* config = static_cast<const clap_ambisonic_config_t*>(request.port_details);
					recorded.hasDetails = true;
					recorded.ordering = config->ordering;
					recorded.normalization = config->normalization;
				}
				g_record.configRequests.push_back(std::move(recorded));
			}
			return true;
		}

		bool canActivateWhileProcessing(const clap_plugin_t* /*plugin*/)
		{
			const std::scoped_lock lock(g_record.mutex);
			g_record.activationChecks.push_back({isMain(), isAudio()});
			return g_record.activatableWhileProcessing;
		}

		bool setPortActive(
			const clap_plugin_t* /*plugin*/, bool input, uint32_t index, bool active, uint32_t sampleSize)
		{
			const Record::ActivationCall call{input, index, active, sampleSize, isMain(), isAudio()};
			const std::scoped_lock lock(g_record.mutex);
			g_record.activationCalls.push_back(call);
			return true;
		}

		bool surroundMaskSupported(const clap_plugin_t* /*plugin*/, uint64_t mask)
		{
			const std::scoped_lock lock(g_record.mutex);
			return g_record.sideSurround && mask != 0;
		}

		uint32_t surroundChannelMap(
			const clap_plugin_t* /*plugin*/, bool input, uint32_t index, uint8_t* map, uint32_t capacity)
		{
			const std::scoped_lock lock(g_record.mutex);
			if (!g_record.sideSurround || !input || index != 1 || map == nullptr ||
				capacity < g_record.sideChannelMap.size())
				return 0;
			std::copy(g_record.sideChannelMap.begin(), g_record.sideChannelMap.end(), map);
			return static_cast<uint32_t>(g_record.sideChannelMap.size());
		}

		bool ambisonicConfigSupported(const clap_plugin_t* /*plugin*/, const clap_ambisonic_config_t* config)
		{
			const std::scoped_lock lock(g_record.mutex);
			return g_record.sideAmbisonic && config != nullptr;
		}

		bool ambisonicConfig(
			const clap_plugin_t* /*plugin*/, bool input, uint32_t index, clap_ambisonic_config_t* config)
		{
			const std::scoped_lock lock(g_record.mutex);
			if (!g_record.sideAmbisonic || !input || index != 1 || config == nullptr)
				return false;
			config->ordering = g_record.sideAmbisonicOrdering;
			config->normalization = g_record.sideAmbisonicNormalization;
			return true;
		}

		bool notePortInfo(const clap_plugin_t* /*plugin*/, uint32_t index, bool input, clap_note_port_info_t* info)
		{
			if (index != 0)
				return false;
			info->id = input ? 20 : 21;
			info->supported_dialects = input ? g_inputDialects : uint32_t{CLAP_NOTE_DIALECT_MIDI};
			info->preferred_dialect = input ? CLAP_NOTE_DIALECT_CLAP : CLAP_NOTE_DIALECT_MIDI;
			std::snprintf(info->name, sizeof(info->name), "%s", input ? "Notes In" : "Notes Out");
			return true;
		}

		uint32_t noteNameCount(const clap_plugin_t* /*plugin*/)
		{
			return 2;
		}

		bool noteName(const clap_plugin_t* /*plugin*/, uint32_t index, clap_note_name_t* name)
		{
			if (index > 1)
				return false;
			*name = clap_note_name_t{};
			if (index == 0)
			{
				std::snprintf(name->name, sizeof(name->name), "Kick");
				name->port = 0;
				name->channel = 1;
				name->key = 36;
			}
			else
			{
				std::snprintf(name->name, sizeof(name->name), "Snare");
				name->port = -1;
				name->channel = -1;
				name->key = 38;
			}
			return true;
		}

		uint32_t remoteControlsCount(const clap_plugin_t* /*plugin*/)
		{
			return 2;
		}

		bool remoteControlsPage(const clap_plugin_t* /*plugin*/, uint32_t index, clap_remote_controls_page_t* page)
		{
			if (index > 1)
				return false;
			*page = clap_remote_controls_page_t{};
			for (clap_id& id : page->param_ids)
				id = CLAP_INVALID_ID;
			if (index == 0)
			{
				std::snprintf(page->section_name, sizeof(page->section_name), "Main");
				std::snprintf(page->page_name, sizeof(page->page_name), "Macros");
				page->page_id = 7;
				page->is_for_preset = false;
				page->param_ids[0] = g_cutoff;
				page->param_ids[1] = g_mode;
			}
			else
			{
				std::snprintf(page->section_name, sizeof(page->section_name), "Filter");
				std::snprintf(page->page_name, sizeof(page->page_name), "Cutoff");
				page->page_id = 9;
				page->is_for_preset = true;
				page->param_ids[0] = g_cutoff;
			}
			return true;
		}

		void onTimer(const clap_plugin_t* /*plugin*/, clap_id timerId)
		{
			const std::scoped_lock lock(g_record.mutex);
			++g_record.timerCallbacks;
			g_record.lastTimer = timerId;
		}

#ifndef _WIN32
		void onFileDescriptor(const clap_plugin_t* /*plugin*/, int fd, clap_posix_fd_flags_t flags)
		{
			const std::scoped_lock lock(g_record.mutex);
			++g_record.fdCallbacks;
			g_record.lastFd = fd;
			g_record.lastFdFlags = flags;
		}
#endif

		bool paramInfo(const clap_plugin_t* /*plugin*/, uint32_t index, clap_param_info_t* info)
		{
			if (index > 1)
				return false;
			*info = clap_param_info_t{};
			if (index == 0)
			{
				info->id = g_cutoff;
				info->flags =
					CLAP_PARAM_IS_AUTOMATABLE | CLAP_PARAM_IS_MODULATABLE | CLAP_PARAM_IS_MODULATABLE_PER_NOTE_ID;
				info->cookie = &g_cookie;
				std::snprintf(info->name, sizeof(info->name), "Cutoff");
				std::snprintf(info->module, sizeof(info->module), "Filter/Main");
				info->min_value = 20.0;
				info->max_value = 20000.0;
				info->default_value = 1000.0;
			}
			else
			{
				info->id = g_mode;
				info->flags = CLAP_PARAM_IS_AUTOMATABLE | CLAP_PARAM_IS_STEPPED | CLAP_PARAM_IS_ENUM;
				std::snprintf(info->name, sizeof(info->name), "Mode");
				info->max_value = 3.0;
			}
			return true;
		}

		bool valueToText(const clap_plugin_t* /*plugin*/, clap_id id, double value, char* text, uint32_t size)
		{
			if (id != g_cutoff)
				return false;
			std::snprintf(text, size, "%.0f Hz", value);
			return true;
		}

		bool textToValue(const clap_plugin_t* /*plugin*/, clap_id id, const char* text, double* value)
		{
			if (id != g_cutoff)
				return false;
			*value = std::strtod(text, nullptr);
			return true;
		}

		bool saveState(const clap_plugin_t* /*plugin*/, const clap_ostream_t* stream, uint32_t context)
		{
			const std::string state = "context " + std::to_string(context);
			return stream->write(stream, state.data(), state.size()) == static_cast<int64_t>(state.size());
		}

		bool loadState(const clap_plugin_t* /*plugin*/, const clap_istream_t* stream, uint32_t context)
		{
			char buffer[64];
			// One byte at a time, as a plugin may read.
			while (stream->read(stream, buffer, 1) == 1)
			{
			}
			g_record.loadedContext = context;
			return true;
		}

		// ---- Gui: a fake editor, so tests can drive the adapter's Gui extension and its host requests ----

		const char* const g_windowApis[] = {
			CLAP_WINDOW_API_WIN32, CLAP_WINDOW_API_COCOA, CLAP_WINDOW_API_X11, CLAP_WINDOW_API_WAYLAND};

		bool knownWindowApi(const char* api)
		{
			if (api == nullptr)
				return false;
			return std::any_of(std::begin(g_windowApis), std::end(g_windowApis),
				[api](const char* each) { return std::strcmp(api, each) == 0; });
		}

		uint64_t windowHandle(const clap_window_t* window)
		{
			if (window == nullptr || window->api == nullptr)
				return 0;
			if (std::strcmp(window->api, CLAP_WINDOW_API_X11) == 0)
				return static_cast<uint64_t>(window->x11);
			return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(window->ptr));
		}

		bool guiIsApiSupported(const clap_plugin_t* /*plugin*/, const char* api, bool floating)
		{
			if (!knownWindowApi(api))
				return false;
			return std::strcmp(api, CLAP_WINDOW_API_WAYLAND) != 0 || floating;
		}

		bool guiCreate(const clap_plugin_t* /*plugin*/, const char* api, bool floating)
		{
			const std::scoped_lock lock(g_record.mutex);
			if (g_record.guiCreated || !guiIsApiSupported(nullptr, api, floating))
				return false;
			g_record.guiCreated = true;
			g_record.guiFloating = floating;
			g_record.guiApi = api;
			g_record.guiWidth = 640;
			g_record.guiHeight = 480;
			return true;
		}

		void guiDestroy(const clap_plugin_t* /*plugin*/)
		{
			const std::scoped_lock lock(g_record.mutex);
			g_record.guiCreated = false;
			g_record.guiApi.clear();
			g_record.guiTitle.clear();
		}

		bool guiSetScale(const clap_plugin_t* /*plugin*/, double scale)
		{
			const std::scoped_lock lock(g_record.mutex);
			return g_record.guiCreated && scale > 0.0;
		}

		bool guiGetSize(const clap_plugin_t* /*plugin*/, uint32_t* width, uint32_t* height)
		{
			const std::scoped_lock lock(g_record.mutex);
			if (!g_record.guiCreated || width == nullptr || height == nullptr)
				return false;
			*width = g_record.guiWidth;
			*height = g_record.guiHeight;
			return true;
		}

		bool guiCanResize(const clap_plugin_t* /*plugin*/)
		{
			const std::scoped_lock lock(g_record.mutex);
			++g_record.guiCanResizeCalls;
			return g_record.guiCreated;
		}

		bool guiGetResizeHints(const clap_plugin_t* /*plugin*/, clap_gui_resize_hints_t* hints)
		{
			const std::scoped_lock lock(g_record.mutex);
			++g_record.guiResizeHintCalls;
			if (!g_record.guiCreated || hints == nullptr)
				return false;
			*hints = clap_gui_resize_hints_t{};
			hints->can_resize_horizontally = g_record.guiResizeHints;
			hints->can_resize_vertically = g_record.guiResizeHints;
			return true;
		}

		bool guiAdjustSize(const clap_plugin_t* /*plugin*/, uint32_t* width, uint32_t* height)
		{
			const std::scoped_lock lock(g_record.mutex);
			++g_record.guiAdjustSizeCalls;
			if (!g_record.guiCreated || width == nullptr || height == nullptr)
				return false;
			*width = ((*width + 15) / 16) * 16;
			*height = ((*height + 15) / 16) * 16;
			return true;
		}

		bool guiSetSize(const clap_plugin_t* /*plugin*/, uint32_t width, uint32_t height)
		{
			{
				const std::scoped_lock lock(g_record.mutex);
				++g_record.guiSetSizeCalls;
				if (!g_record.guiCreated || width == 0 || height == 0)
					return false;
				g_record.guiWidth = width;
				g_record.guiHeight = height;
			}
			const auto* hostGui = hostExtension<clap_host_gui_t>(CLAP_EXT_GUI);
			const bool accepted = hostGui != nullptr && hostGui->request_resize != nullptr &&
				hostGui->request_resize(g_host, width, height);
			const std::scoped_lock lock(g_record.mutex);
			g_record.guiResizeResult = accepted;
			return true;
		}

		bool guiSetParent(const clap_plugin_t* /*plugin*/, const clap_window_t* window)
		{
			const std::scoped_lock lock(g_record.mutex);
			++g_record.guiSetParentCalls;
			if (!g_record.guiCreated || g_record.guiFloating || window == nullptr || window->api == nullptr)
				return false;
			return g_record.guiApi == window->api && windowHandle(window) != 0;
		}

		bool guiSetTransient(const clap_plugin_t* /*plugin*/, const clap_window_t* window)
		{
			const std::scoped_lock lock(g_record.mutex);
			if (!g_record.guiCreated || !g_record.guiFloating || window == nullptr || window->api == nullptr)
				return false;
			if (g_record.guiApi != window->api || windowHandle(window) == 0)
				return false;
			g_record.guiTransientApi = window->api;
			g_record.guiTransientHandle = windowHandle(window);
			return true;
		}

		void guiSuggestTitle(const clap_plugin_t* /*plugin*/, const char* title)
		{
			const std::scoped_lock lock(g_record.mutex);
			if (g_record.guiCreated && title != nullptr)
				g_record.guiTitle = title;
		}

		bool guiShow(const clap_plugin_t* /*plugin*/)
		{
			{
				const std::scoped_lock lock(g_record.mutex);
				if (!g_record.guiCreated)
					return false;
			}
			if (const auto* hostGui = hostExtension<clap_host_gui_t>(CLAP_EXT_GUI);
				hostGui != nullptr && hostGui->request_show != nullptr)
				hostGui->request_show(g_host);
			return true;
		}

		bool guiHide(const clap_plugin_t* /*plugin*/)
		{
			bool floating = false;
			{
				const std::scoped_lock lock(g_record.mutex);
				if (!g_record.guiCreated)
					return false;
				floating = g_record.guiFloating;
			}
			if (const auto* hostGui = hostExtension<clap_host_gui_t>(CLAP_EXT_GUI); hostGui != nullptr)
			{
				if (hostGui->request_hide != nullptr)
					hostGui->request_hide(g_host);
				if (floating && hostGui->closed != nullptr)
					hostGui->closed(g_host, false);
			}
			return true;
		}

		const clap_plugin_audio_ports_t g_audioPorts = {audioPortCount, audioPortInfo};
		const clap_plugin_configurable_audio_ports_t g_configurableAudioPorts = {
			canApplyConfiguration, applyConfiguration};
		const clap_plugin_audio_ports_activation_t g_audioPortsActivation = {canActivateWhileProcessing, setPortActive};
		const clap_plugin_surround_t g_surround = {surroundMaskSupported, surroundChannelMap};
		const clap_plugin_ambisonic_t g_ambisonic = {ambisonicConfigSupported, ambisonicConfig};
		const clap_plugin_note_ports_t g_notePorts = {
			[](const clap_plugin_t*, bool) -> uint32_t { return 1; }, notePortInfo};
		const clap_plugin_note_name_t g_noteNames = {noteNameCount, noteName};
		const clap_plugin_context_menu_t g_contextMenu = {contextMenuPopulate, contextMenuPerform};
		const clap_plugin_remote_controls_t g_remoteControls = {remoteControlsCount, remoteControlsPage};
		const clap_plugin_timer_support_t g_timerSupport = {onTimer};
#ifndef _WIN32
		const clap_plugin_posix_fd_support_t g_fdSupport = {onFileDescriptor};
#endif
		const clap_plugin_params_t g_params = {[](const clap_plugin_t*) -> uint32_t { return 2; }, paramInfo,
			[](const clap_plugin_t*, clap_id id, double* value)
			{
				*value = id == g_cutoff ? 1000.0 : 0.0;
				return id == g_cutoff || id == g_mode;
			},
			valueToText, textToValue, flush};
		const clap_plugin_state_context_t g_stateContext = {saveState, loadState};
		const clap_plugin_latency_t g_latency = {[](const clap_plugin_t*) -> uint32_t { return 12; }};
		const clap_plugin_tail_t g_tail = {[](const clap_plugin_t*) -> uint32_t { return 480; }};
		bool voiceInfo(const clap_plugin_t* /*plugin*/, clap_voice_info_t* info)
		{
			++g_record.voiceInfoCalls;
			g_record.voiceInfoMain = isMain();
			if (info == nullptr)
				return false;
			*info = clap_voice_info_t{};
			info->voice_count = 4;
			info->voice_capacity = 8;
			info->flags = CLAP_VOICE_INFO_SUPPORTS_OVERLAPPING_NOTES;
			return true;
		}

		const clap_plugin_voice_info_t g_voiceInfo = {voiceInfo};
		const clap_plugin_render_t g_render = {[](const clap_plugin_t*) { return false; },
			[](const clap_plugin_t*, clap_plugin_render_mode mode)
			{
				g_record.renderMode = mode;
				return true;
			}};
		const clap_plugin_gui_t g_gui = {guiIsApiSupported, [](const clap_plugin_t*, const char**, bool*)
			{ return false; }, guiCreate, guiDestroy, guiSetScale, guiGetSize, guiCanResize, guiGetResizeHints,
			guiAdjustSize, guiSetSize, guiSetParent, guiSetTransient, guiSuggestTitle, guiShow, guiHide};
		void trackInfoChanged(const clap_plugin_t* /*plugin*/)
		{
			const bool main = isMain();
			const std::scoped_lock lock(g_record.mutex);
			++g_record.trackInfoChanges;
			g_record.trackInfoOnMain = main;
		}
		const clap_plugin_track_info_t g_trackInfo = {trackInfoChanged};

		bool setLowLatency(const clap_plugin_t* /*plugin*/, bool enabled)
		{
			++g_record.lowLatencySets;
			g_record.lowLatencyOnMain = isMain();
			if (g_record.acceptLowLatency)
				g_record.lowLatency = enabled;
			return g_record.acceptLowLatency;
		}

		bool lowLatency(const clap_plugin_t* /*plugin*/)
		{
			return g_record.lowLatency;
		}

		const clap_plugin_gnubase_low_latency_t g_lowLatency = {setLowLatency, lowLatency};
		// What the plugin offers as the extension: nothing, unless a test sets it.
		const clap_plugin_gnubase_low_latency_t* g_offeredLowLatency = nullptr;

		bool fromLocation(const clap_plugin_t* /*plugin*/, uint32_t kind, const char* location, const char* loadKey)
		{
			++g_presetLoadCalls;
			g_presetLoadKind = kind;
			g_presetLoadLocation = location != nullptr ? location : "";
			g_presetLoadKey = loadKey != nullptr ? loadKey : "";
			return loadKey != nullptr && std::strcmp(loadKey, "bad") != 0;
		}

		const clap_plugin_preset_load_t g_presetLoad = {fromLocation};

		const void* extension(const clap_plugin_t* /*plugin*/, const char* id)
		{
			if (std::strcmp(id, CLAP_EXT_GUI) == 0)
				return g_offerGui ? &g_gui : nullptr;
			if (std::strcmp(id, CLAP_EXT_CONTEXT_MENU) == 0 || std::strcmp(id, CLAP_EXT_CONTEXT_MENU_COMPAT) == 0)
				return g_offerContextMenu ? &g_contextMenu : nullptr;
			if (std::strcmp(id, CLAP_EXT_TRACK_INFO) == 0)
				return g_trackInfoCompat ? nullptr : &g_trackInfo;
			if (std::strcmp(id, CLAP_EXT_TRACK_INFO_COMPAT) == 0)
				return &g_trackInfo;
			if (std::strcmp(id, CLAP_EXT_GNUBASE_LOW_LATENCY) == 0)
				return g_offeredLowLatency;
			const std::pair<const char*, const void*> extensions[] = {{CLAP_EXT_AUDIO_PORTS, &g_audioPorts},
				{CLAP_EXT_CONFIGURABLE_AUDIO_PORTS, &g_configurableAudioPorts},
				{CLAP_EXT_AUDIO_PORTS_ACTIVATION, &g_audioPortsActivation}, {CLAP_EXT_SURROUND, &g_surround},
				{CLAP_EXT_SURROUND_COMPAT, &g_surround}, {CLAP_EXT_AMBISONIC, &g_ambisonic},
				{CLAP_EXT_AMBISONIC_COMPAT, &g_ambisonic}, {CLAP_EXT_NOTE_PORTS, &g_notePorts},
				{CLAP_EXT_NOTE_NAME, &g_noteNames}, {CLAP_EXT_REMOTE_CONTROLS, &g_remoteControls},
				{CLAP_EXT_TIMER_SUPPORT, &g_timerSupport},
#ifndef _WIN32
				{CLAP_EXT_POSIX_FD_SUPPORT, &g_fdSupport},
#endif
				{CLAP_EXT_PARAMS, &g_params}, {CLAP_EXT_STATE_CONTEXT, &g_stateContext},
				{CLAP_EXT_PRESET_LOAD, &g_presetLoad}, {CLAP_EXT_LATENCY, &g_latency}, {CLAP_EXT_TAIL, &g_tail},
				{CLAP_EXT_VOICE_INFO, &g_voiceInfo}, {CLAP_EXT_RENDER, &g_render}};
			for (const auto& [name, extension] : extensions)
			{
				if (std::strcmp(id, name) == 0)
					return extension;
			}
			return nullptr;
		}

		const char* const g_features[] = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, CLAP_PLUGIN_FEATURE_FILTER, nullptr};
		const clap_plugin_descriptor_t g_descriptor = {CLAP_VERSION, "org.gnubase.test.recorder", "Recorder", "GNUbase",
			"", "", "", "2.1.0", "Records what reaches it", g_features};

		void destroy(const clap_plugin_t* /*plugin*/)
		{
			g_record.guiOpenAtDestroy = g_record.guiCreated;
			g_host = nullptr;
		}

		bool init(const clap_plugin_t* /*plugin*/)
		{
			g_record.mainInInit = isMain();
			g_record.audioInInit = isAudio();
			if (g_record.wantTimer)
			{
				const auto* timers = hostExtension<clap_host_timer_support_t>(CLAP_EXT_TIMER_SUPPORT);
				g_record.timerSupport = timers != nullptr;
				if (timers != nullptr)
				{
					g_record.timerRegistered = timers->register_timer(g_host, 25, &g_record.timerId);
					if (g_record.timerRegistered)
						timers->unregister_timer(g_host, g_record.timerId);
				}
#ifndef _WIN32
				const auto* descriptors = hostExtension<clap_host_posix_fd_support_t>(CLAP_EXT_POSIX_FD_SUPPORT);
				g_record.fdSupport = descriptors != nullptr;
				if (descriptors != nullptr)
				{
					g_record.fdRegistered = descriptors->register_fd(g_host, g_record.fdToWatch, CLAP_POSIX_FD_READ);
					if (g_record.fdRegistered)
					{
						descriptors->modify_fd(g_host, g_record.fdToWatch, CLAP_POSIX_FD_READ | CLAP_POSIX_FD_WRITE);
						descriptors->unregister_fd(g_host, g_record.fdToWatch);
					}
				}
#endif
			}
			return true;
		}

		const clap_preset_discovery_provider_descriptor_t g_presetProviderDescriptor = {
			CLAP_VERSION, "org.gnubase.test.recorder.presets", "Recorder presets", "GNUbase"};

		clap_preset_discovery_provider_t g_presetProvider{};

		bool presetProviderInit(const clap_preset_discovery_provider_t* provider)
		{
			const auto* indexer = static_cast<const clap_preset_discovery_indexer_t*>(provider->provider_data);
			if (g_presetDirectory.empty())
				return true;
			const clap_preset_discovery_filetype_t filetype{"Recorder presets", "recorder preset files", "rec"};
			indexer->declare_filetype(indexer, &filetype);
			const clap_preset_discovery_location_t location{CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT, "Factory",
				CLAP_PRESET_DISCOVERY_LOCATION_FILE, g_presetDirectory.c_str()};
			indexer->declare_location(indexer, &location);
			return true;
		}

		void presetProviderDestroy(const clap_preset_discovery_provider_t* /*provider*/)
		{
		}

		bool presetProviderMetadata(const clap_preset_discovery_provider_t* /*provider*/, uint32_t locationKind,
			const char* location, const clap_preset_discovery_metadata_receiver_t* receiver)
		{
			if (locationKind != CLAP_PRESET_DISCOVERY_LOCATION_FILE || location == nullptr)
				return false;
			const std::string name = std::filesystem::path(location).stem().string();
			if (!receiver->begin_preset(receiver, name.c_str(), name.c_str()))
				return false;
			const clap_universal_plugin_id_t pluginId{
				"clap", std::strcmp(name.c_str(), "foreign") == 0 ? "org.gnubase.test.other" : g_descriptor.id};
			receiver->add_plugin_id(receiver, &pluginId);
			if (name == "fav")
				receiver->set_flags(
					receiver, CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT | CLAP_PRESET_DISCOVERY_IS_FAVORITE);
			receiver->add_feature(receiver, "Recorder");
			return true;
		}

		const void* presetProviderExtension(const clap_preset_discovery_provider_t* /*provider*/, const char* /*id*/)
		{
			return nullptr;
		}

		uint32_t presetFactoryCount(const clap_preset_discovery_factory_t* /*factory*/)
		{
			return 1;
		}

		const clap_preset_discovery_provider_descriptor_t* presetFactoryDescriptor(
			const clap_preset_discovery_factory_t* /*factory*/, uint32_t index)
		{
			return index == 0 ? &g_presetProviderDescriptor : nullptr;
		}

		const clap_preset_discovery_provider_t* presetFactoryCreate(const clap_preset_discovery_factory_t* /*factory*/,
			const clap_preset_discovery_indexer_t* indexer, const char* providerId)
		{
			if (indexer == nullptr || providerId == nullptr ||
				std::strcmp(providerId, g_presetProviderDescriptor.id) != 0)
				return nullptr;
			g_presetProvider = {&g_presetProviderDescriptor, const_cast<clap_preset_discovery_indexer_t*>(indexer),
				presetProviderInit, presetProviderDestroy, presetProviderMetadata, presetProviderExtension};
			return &g_presetProvider;
		}

		const clap_preset_discovery_factory_t g_presetFactory = {
			presetFactoryCount, presetFactoryDescriptor, presetFactoryCreate};

		const clap_plugin_t g_plugin = {&g_descriptor, nullptr, init, destroy,
			[](const clap_plugin_t*, double, uint32_t, uint32_t) { return true; }, [](const clap_plugin_t*) {},
			[](const clap_plugin_t*) { return true; }, [](const clap_plugin_t*) {}, [](const clap_plugin_t*) {},
			process, extension, [](const clap_plugin_t*) { ++g_record.mainThreadCalls; }};

		const clap_plugin_factory_t g_factory = {[](const clap_plugin_factory_t*) -> uint32_t { return 1; },
			[](const clap_plugin_factory_t*, uint32_t index) { return index == 0 ? &g_descriptor : nullptr; },
			[](const clap_plugin_factory_t*, const clap_host_t* host, const char* id) -> const clap_plugin_t*
			{
				if (std::strcmp(id, g_descriptor.id) != 0 || g_host != nullptr)
					return nullptr;
				g_host = host;
				return &g_plugin;
			}};

		const clap_plugin_entry_t g_entry = {CLAP_VERSION, [](const char*) { return true; }, [] {},
			[](const char* id) -> const void*
			{
				if (std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0)
					return &g_factory;
				if (std::strcmp(id, CLAP_PRESET_DISCOVERY_FACTORY_ID) == 0)
					return &g_presetFactory;
				return nullptr;
			}};
	}
}

// ---- The test plugins through the adapter ----

TEST_CASE("the CLAP adapter lists the plugin of each CLAP test plugin file", "[integration]")
{
	for (const std::string name : {"gain", "synth", "latency", "paramstress", "crash", "hang", "stateblob"})
	{
		INFO(name);
		const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFormat()->load(testPlugin(name));
		REQUIRE(factory->count() == 1);
		const plugin::Descriptor& descriptor = factory->descriptor(0);
		CHECK(descriptor.id == clapId(name));
		CHECK(descriptor.format == "clap");
		CHECK(descriptor.formatId == "org.gnubase.test." + name);
		CHECK(descriptor.vendor == "GNUbase");
		CHECK(descriptor.version == "0.1.0");
		const bool instrument = std::find(descriptor.features.begin(), descriptor.features.end(), "instrument") !=
			descriptor.features.end();
		CHECK(instrument == (name == "synth"));

		RecordingHost host;
		CHECK(factory->create("clap:org.gnubase.test.none", host) == nullptr);
		CHECK(factory->create("org.gnubase.test." + name, host) == nullptr); // without the format's prefix
	}
	// The shipped host's formats have it.
	pluginhost::Formats formats = pluginhost::builtinFormats();
	RecordingHost host;
	CHECK(formats.create(clapId("gain"), testPlugin("gain"), host) != nullptr);
	CHECK_THROWS(pluginhost::makeClapFormat()->load("no such plugin.clap"));
}

TEST_CASE("each CLAP test plugin describes itself as the same plugin through the test format", "[integration]")
{
	for (const std::string name : g_safePlugins)
	{
		INFO(name);
		Pair pair(name);
		auto& clapPorts = ext<plugin::AudioPorts>(*pair.clap);
		auto& testPorts = ext<plugin::AudioPorts>(*pair.test);
		for (const bool input : {true, false})
		{
			REQUIRE(clapPorts.audioPortCount(input) == testPorts.audioPortCount(input));
			for (uint32_t i = 0; i < clapPorts.audioPortCount(input); ++i)
			{
				plugin::AudioPortInfo a;
				plugin::AudioPortInfo b;
				REQUIRE(clapPorts.audioPortInfo(input, i, a));
				REQUIRE(testPorts.audioPortInfo(input, i, b));
				CHECK(a.name == b.name);
				CHECK(a.channelCount == b.channelCount);
				CHECK(a.layout == b.layout);
				CHECK(a.flags == b.flags);
			}
		}
		CHECK((plugin::extension<plugin::NotePorts>(*pair.clap) != nullptr) == (name == "synth"));

		auto* clapControls = plugin::extension<plugin::RemoteControls>(*pair.clap);
		auto* testControls = plugin::extension<plugin::RemoteControls>(*pair.test);
		REQUIRE(clapControls != nullptr);
		REQUIRE(testControls != nullptr);
		const std::vector<plugin::RemoteControlsPage> clapPages = clapControls->remoteControlsPages();
		const std::vector<plugin::RemoteControlsPage> testPages = testControls->remoteControlsPages();
		REQUIRE(clapPages.size() == testPages.size());
		for (size_t i = 0; i < clapPages.size(); ++i)
		{
			CHECK(clapPages[i].section == testPages[i].section);
			CHECK(clapPages[i].name == testPages[i].name);
			CHECK(clapPages[i].pageId == testPages[i].pageId);
			CHECK(clapPages[i].forPreset == testPages[i].forPreset);
			CHECK(clapPages[i].params == testPages[i].params);
		}

		auto& clapParams = ext<plugin::Params>(*pair.clap);
		auto& testParams = ext<plugin::Params>(*pair.test);
		REQUIRE(clapParams.paramCount() == testParams.paramCount());
		for (uint32_t i = 0; i < clapParams.paramCount(); ++i)
		{
			plugin::ParamInfo a;
			plugin::ParamInfo b;
			REQUIRE(clapParams.paramInfo(i, a));
			REQUIRE(testParams.paramInfo(i, b));
			INFO(b.name);
			CHECK(a.id == b.id);
			CHECK(a.flags == b.flags);
			CHECK(a.name == b.name);
			CHECK(a.module == b.module);
			CHECK(a.minimum == b.minimum);
			CHECK(a.maximum == b.maximum);
			CHECK(a.defaultValue == b.defaultValue);
			CHECK(a.stepCount == b.stepCount);
			CHECK(valueOf(*pair.clap, a.id) == valueOf(*pair.test, b.id));
			std::string clapText;
			std::string testText;
			REQUIRE(clapParams.paramValueToText(a.id, a.defaultValue, clapText));
			REQUIRE(testParams.paramValueToText(b.id, b.defaultValue, testText));
			CHECK(clapText == testText);
		}
	}
}

TEST_CASE("each CLAP test plugin processes as the same plugin through the test format, bit for bit", "[integration]")
{
	for (const std::string name : g_safePlugins)
	{
		INFO(name);
		Pair pair(name);
		auto& params = ext<plugin::Params>(*pair.test);
		start(*pair.clap);
		start(*pair.test);
		Runner clapRunner(*pair.clap);
		Runner testRunner(*pair.test);
		Noise noise;
		const uint32_t sizes[] = {256, 1, 100, 255, 64, 17, 200};
		for (uint32_t block = 0; block < 40; ++block)
		{
			INFO("block " << block);
			const uint32_t frames = sizes[block % std::size(sizes)];
			const std::vector<float> input = noise.block(frames);
			// Parameter changes at random frames, and notes into the synth.
			std::vector<plugin::Event> events;
			for (uint32_t i = 0; i < noise.next() % 4; ++i)
			{
				plugin::ParamInfo info;
				REQUIRE(params.paramInfo(noise.next() % std::min(params.paramCount(), 4U), info));
				if (name == "stateblob" && info.id == 2)
					continue; // its size makes no sound, only a large state
				events.push_back(paramEvent(noise.next() % frames, info.id, valueIn(info, noise.unit())));
			}
			if (name == "synth" && block % 3 == 0)
			{
				const auto type = block % 2 == 0 ? plugin::EventType::NoteOn : plugin::EventType::NoteOff;
				events.push_back(noteEvent(type, noise.next() % frames, static_cast<int16_t>(60 + (block % 5)), 0.8));
			}
			std::sort(events.begin(), events.end(), [](const auto& a, const auto& b) { return a.offset < b.offset; });
			if (name == "paramstress" && block == 2)
				events.insert(events.begin(), paramEvent(0, 1, 1.0)); // Emit automation: its own changes and gestures

			const std::vector<float> expected = testRunner.run(input, events);
			const std::vector<float> actual = clapRunner.run(input, events);
			REQUIRE(actual == expected);
			checkSameEvents(clapRunner.out, testRunner.out);
		}
		for (uint32_t i = 0; i < params.paramCount(); ++i)
		{
			plugin::ParamInfo info;
			REQUIRE(params.paramInfo(i, info));
			REQUIRE(valueOf(*pair.clap, info.id) == valueOf(*pair.test, info.id));
		}
		stop(*pair.clap);
		stop(*pair.test);
	}
}

TEST_CASE("each CLAP test plugin sounds the same in the shipped host's CLAP format as through the test format",
	"[integration]")
{
	engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	engine::plugins::HostManager manager(options);
	for (const std::string name : g_safePlugins)
	{
		INFO(name);
		std::unique_ptr<plugin::remote::RemotePlugin> remote =
			manager.create({clapId(name), testPlugin(name), "GNUbase"});
		REQUIRE(remote->init());
		CHECK(remote->descriptor().format == "clap");
		// Note ports and the render extension are the same in the host process as in process, in every hosting mode.
		Pair direct(name);
		const auto checkExtensions = [&]
		{
			const auto* remoteNotePorts = plugin::extension<plugin::NotePorts>(*remote);
			const auto* directNotePorts = plugin::extension<plugin::NotePorts>(*direct.clap);
			CHECK((remoteNotePorts != nullptr) == (directNotePorts != nullptr));
			if (remoteNotePorts != nullptr && directNotePorts != nullptr)
			{
				for (const bool input : {true, false})
				{
					CHECK(remoteNotePorts->notePortCount(input) == directNotePorts->notePortCount(input));
					for (uint32_t i = 0; i < remoteNotePorts->notePortCount(input); ++i)
					{
						plugin::NotePortInfo hosted;
						plugin::NotePortInfo local;
						REQUIRE(remoteNotePorts->notePortInfo(input, i, hosted));
						REQUIRE(directNotePorts->notePortInfo(input, i, local));
						CHECK(hosted.id == local.id);
						CHECK(hosted.name == local.name);
						CHECK(hosted.dialects == local.dialects);
						CHECK(hosted.preferred == local.preferred);
					}
				}
			}
			const auto* render = plugin::extension<plugin::Render>(*remote);
			REQUIRE(render != nullptr);
			CHECK(!render->hasHardRealtimeRequirement());
			auto* configurable = plugin::extension<plugin::ConfigurableAudioPorts>(*remote);
			auto* activation = plugin::extension<plugin::AudioPortsActivation>(*remote);
			REQUIRE(configurable != nullptr);
			REQUIRE(activation != nullptr);
			if (name == "gain")
			{
				REQUIRE(configurable->applyAudioPortRequests(
					{{true, 0, 1, plugin::ChannelLayout::Mono, 0}, {false, 0, 1, plugin::ChannelLayout::Mono, 0}}));
				plugin::AudioPortInfo info;
				REQUIRE(remote->audioPortInfo(false, 0, info));
				CHECK(info.channelCount == 1);
				CHECK(info.layout == plugin::ChannelLayout::Mono);
				CHECK(!activation->audioPortsActivatableWhileProcessing());
				REQUIRE(activation->setAudioPortActive(true, 0, true));
				REQUIRE(configurable->applyAudioPortRequests(
					{{true, 0, 2, plugin::ChannelLayout::Stereo, 0}, {false, 0, 2, plugin::ChannelLayout::Stereo, 0}}));
			}

			auto* hostedControls = plugin::extension<plugin::RemoteControls>(*remote);
			auto* directControls = plugin::extension<plugin::RemoteControls>(*direct.clap);
			REQUIRE(hostedControls != nullptr);
			REQUIRE(directControls != nullptr);
			const std::vector<plugin::RemoteControlsPage> hostedPages = hostedControls->remoteControlsPages();
			const std::vector<plugin::RemoteControlsPage> directPages = directControls->remoteControlsPages();
			REQUIRE(hostedPages.size() == directPages.size());
			for (size_t i = 0; i < hostedPages.size(); ++i)
			{
				CHECK(hostedPages[i].section == directPages[i].section);
				CHECK(hostedPages[i].name == directPages[i].name);
				CHECK(hostedPages[i].pageId == directPages[i].pageId);
				CHECK(hostedPages[i].forPreset == directPages[i].forPreset);
				CHECK(hostedPages[i].params == directPages[i].params);
			}

			auto* hostedMenu = plugin::extension<plugin::ContextMenu>(*remote);
			auto* directMenu = plugin::extension<plugin::ContextMenu>(*direct.clap);
			REQUIRE(hostedMenu != nullptr);
			REQUIRE(directMenu != nullptr);
			for (const uint32_t param : {plugin::g_noParam, uint32_t{1}})
			{
				std::vector<plugin::MenuItem> hostedItems;
				std::vector<plugin::MenuItem> directItems;
				CHECK(hostedMenu->populateContextMenu(param, hostedItems) ==
					directMenu->populateContextMenu(param, directItems));
				REQUIRE(hostedItems.size() == directItems.size());
				for (size_t i = 0; i < hostedItems.size(); ++i)
				{
					CHECK(hostedItems[i].kind == directItems[i].kind);
					CHECK(hostedItems[i].action == directItems[i].action);
					CHECK(hostedItems[i].label == directItems[i].label);
					CHECK(hostedItems[i].enabled == directItems[i].enabled);
					CHECK(hostedItems[i].checked == directItems[i].checked);
				}
			}
		};
		checkExtensions(); // per vendor, the default
		for (const engine::plugins::HostingMode mode :
			{engine::plugins::HostingMode::Shared, engine::plugins::HostingMode::PerVendor,
				engine::plugins::HostingMode::PerPlugin, engine::plugins::HostingMode::PerInstance})
		{
			INFO(engine::plugins::toString(mode));
			CHECK(manager.setMode(mode).get().empty());
			checkExtensions();
		}
		RecordingHost host;
		std::unique_ptr<plugin::Plugin> local = testformat::createTestPlugin("test:" + name, host);
		REQUIRE(local->init());
		plugin::ParamInfo first;
		REQUIRE(ext<plugin::Params>(*local).paramInfo(0, first));
		SlotGraph hosted(std::move(remote));
		SlotGraph inProcess(std::move(local));

		Noise noise;
		bool sounded = false;
		for (uint32_t block = 0; block < 12; ++block)
		{
			INFO("block " << block);
			const uint32_t frames = 64 + (block * 15);
			const std::vector<float> input = noise.block(frames);
			std::vector<engine::graph::ProcessEvent> events;
			// Gain and volume: a latency change would ask the engine for a restart, which this graph doesn't do.
			if (name == "gain" || name == "synth")
				events.push_back(parameterChange(noise.next() % frames, first.id, valueIn(first, noise.unit())));
			if (name == "synth")
			{
				const auto type = block % 4 == 3 ? engine::graph::ProcessEvent::Type::NoteOff
												 : engine::graph::ProcessEvent::Type::NoteOn;
				events.push_back(note(type, events.back().offset, static_cast<uint8_t>(60 + (block % 3))));
			}
			const std::vector<float> expected = inProcess.render(input, events);
			REQUIRE(hosted.render(input, events) == expected);
			sounded = sounded || std::any_of(expected.begin(), expected.end(), [](float x) { return x != 0.0f; });
		}
		CHECK(sounded);
		CHECK(!hosted.slot().failed());
		CHECK(valueOf(hosted.slot().plugin(), first.id) == valueOf(inProcess.slot().plugin(), first.id));
	}
}

namespace
{
	// Makes the recorder offer only the draft track-info extension for a test.
	struct TrackInfoCompat
	{
		TrackInfoCompat() { recorder::g_trackInfoCompat = true; }
		~TrackInfoCompat() { recorder::g_trackInfoCompat = false; }
		TrackInfoCompat(const TrackInfoCompat&) = delete;
		TrackInfoCompat& operator=(const TrackInfoCompat&) = delete;
	};
}

TEST_CASE("a CLAP plugin's track info passes the adapter both ways", "[integration]")
{
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	host.track = plugin::TrackInfo{"Lead", 0x123456, 6, false};
	host.hasTrackInfo = true;
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		recorder::g_record.trackInfoChanges = 0;
		recorder::g_record.trackInfoOnMain = false;
	}
	std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());
	auto* listener = plugin::extension<plugin::TrackInfoListener>(*plugin);
	REQUIRE(listener != nullptr);

	const auto* trackInfo = recorder::hostExtension<clap_host_track_info_t>(CLAP_EXT_TRACK_INFO);
	REQUIRE(trackInfo != nullptr);
	CHECK(recorder::hostExtension<clap_host_track_info_t>(CLAP_EXT_TRACK_INFO_COMPAT) == trackInfo);
	clap_track_info_t info{};
	REQUIRE(trackInfo->get(recorder::g_host, &info));
	CHECK(info.flags ==
		(CLAP_TRACK_INFO_HAS_TRACK_NAME | CLAP_TRACK_INFO_HAS_TRACK_COLOR | CLAP_TRACK_INFO_HAS_AUDIO_CHANNEL));
	CHECK(std::strcmp(info.name, "Lead") == 0);
	CHECK(info.color.alpha == 255);
	CHECK(info.color.red == 0x12);
	CHECK(info.color.green == 0x34);
	CHECK(info.color.blue == 0x56);
	CHECK(info.audio_channel_count == 6);
	CHECK(info.audio_port_type == nullptr);

	host.track.bus = true;
	info = clap_track_info_t{};
	REQUIRE(trackInfo->get(recorder::g_host, &info));
	CHECK(info.flags ==
		(CLAP_TRACK_INFO_HAS_TRACK_NAME | CLAP_TRACK_INFO_HAS_TRACK_COLOR | CLAP_TRACK_INFO_HAS_AUDIO_CHANNEL |
			CLAP_TRACK_INFO_IS_FOR_BUS));

	host.hasTrackInfo = false;
	CHECK(!trackInfo->get(recorder::g_host, &info));
	host.hasTrackInfo = true;
	CHECK(!trackInfo->get(recorder::g_host, nullptr));

	listener->trackInfoChanged();
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.trackInfoChanges == 1);
		CHECK(recorder::g_record.trackInfoOnMain);
	}

	// The draft extension id alone also maps to the wrapper's TrackInfoListener.
	plugin = nullptr;
	{
		const TrackInfoCompat compat;
		plugin = factory->create("clap:org.gnubase.test.recorder", host);
		REQUIRE(plugin != nullptr);
		REQUIRE(plugin->init());
		CHECK(plugin::extension<plugin::TrackInfoListener>(*plugin) != nullptr);
	}
	plugin = nullptr;

	// A plugin without clap.track-info has no TrackInfoListener through the adapter.
	Pair gain("gain");
	CHECK(plugin::extension<plugin::TrackInfoListener>(*gain.clap) == nullptr);
}

TEST_CASE("a CLAP plugin's editor passes the adapter and its requests reach the host", "[integration]")
{
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		recorder::g_record.guiCreated = false;
		recorder::g_record.guiResizeHints = true;
		recorder::g_record.guiResizeHintCalls = 0;
		recorder::g_record.guiCanResizeCalls = 0;
		recorder::g_record.guiAdjustSizeCalls = 0;
		recorder::g_record.guiSetSizeCalls = 0;
		recorder::g_record.guiSetParentCalls = 0;
		recorder::g_record.guiTitle.clear();
		recorder::g_record.guiTransientApi.clear();
		recorder::g_record.guiTransientHandle = 0;
		recorder::g_record.guiOpenAtDestroy = false;
	}
	auto* gui = plugin::extension<plugin::Gui>(*plugin);
	REQUIRE(gui != nullptr);

	// Embedded editors need a frame window of the host process, which it doesn't have on Wayland so far (#69).
	CHECK(gui->guiIsApiSupported(plugin::WindowApi::Win32, true));
	CHECK(gui->guiIsApiSupported(plugin::WindowApi::Wayland, true));
	CHECK(!gui->guiIsApiSupported(plugin::WindowApi::Wayland, false));
	CHECK(gui->guiIsApiSupported(plugin::WindowApi::Win32, false));
	CHECK(gui->guiIsApiSupported(plugin::WindowApi::Cocoa, false));
	CHECK(gui->guiIsApiSupported(plugin::WindowApi::X11, false));
	uint32_t width = 0;
	uint32_t height = 0;
	CHECK(!gui->guiSize(width, height));
	CHECK(!gui->guiCanResize());
	CHECK(!gui->guiCreate(plugin::WindowApi::Wayland, false));
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(!recorder::g_record.guiCreated);
	}
	REQUIRE(gui->guiCreate(plugin::WindowApi::Win32, true));
	CHECK(!gui->guiCreate(plugin::WindowApi::Win32, true));
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.guiCreated);
		CHECK(recorder::g_record.guiFloating);
		CHECK(recorder::g_record.guiApi == CLAP_WINDOW_API_WIN32);
		CHECK(recorder::g_record.guiTitle == "Recorder"); // suggested from the descriptor's name
	}
	REQUIRE(gui->guiSize(width, height));
	CHECK(width == 640);
	CHECK(height == 480);
	// CLAP allows can_resize, get_resize_hints, adjust_size and set_size only on embedded windows, so the adapter
	// does not call them on its floating editors and reports that they cannot be resized by the host.
	CHECK(!gui->guiCanResize());
	width = 101;
	height = 37;
	CHECK(!gui->guiAdjustSize(width, height));
	CHECK(width == 101);
	CHECK(height == 37);
	CHECK(!gui->guiSetSize(800, 600));
	width = 0;
	height = 0;
	REQUIRE(gui->guiSize(width, height));
	CHECK(width == 640);
	CHECK(height == 480);
	CHECK(host.guiResizeRequests == 0);
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.guiResizeHintCalls == 0);
		CHECK(recorder::g_record.guiCanResizeCalls == 0);
		CHECK(recorder::g_record.guiAdjustSizeCalls == 0);
		CHECK(recorder::g_record.guiSetSizeCalls == 0);
	}
	CHECK(gui->guiSetScale(1.5));
	CHECK(!gui->guiSetScale(0.0));
	CHECK(!gui->guiSetParent({plugin::WindowApi::Win32, 0x1234, {}}));
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.guiSetParentCalls == 0);
	}
	CHECK(!gui->guiSetTransient({plugin::WindowApi::Wayland, 0, "xdg-7"}));
	CHECK(gui->guiSetTransient({plugin::WindowApi::Win32, 0x1234, {}}));
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.guiTransientApi == CLAP_WINDOW_API_WIN32);
		CHECK(recorder::g_record.guiTransientHandle == 0x1234);
	}
	CHECK(gui->guiShow());
	CHECK(host.guiShowRequests == 1);
	CHECK(gui->guiHide());
	CHECK(host.guiHideRequests == 1);
	CHECK(host.guiClosedCalls == 1);
	CHECK(!host.guiClosedDestroyed);
	gui->guiDestroy();
	CHECK(!gui->guiSize(width, height));
	CHECK(!gui->guiShow());
	CHECK(!gui->guiCanResize());

	// An embedded editor gets a parent and takes the host's sizes, but no owner window and no title.
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		recorder::g_record.guiTitle.clear();
	}
	REQUIRE(gui->guiCreate(plugin::WindowApi::Win32, false));
	CHECK(!gui->guiSetTransient({plugin::WindowApi::Win32, 0x1234, {}}));
	CHECK(!gui->guiSetParent({plugin::WindowApi::Win32, 0, {}}));
	CHECK(gui->guiSetParent({plugin::WindowApi::Win32, 0x1234, {}}));
	CHECK(gui->guiCanResize());
	width = 101;
	height = 37;
	CHECK(gui->guiAdjustSize(width, height));
	CHECK(width == 112);
	CHECK(height == 48);
	CHECK(gui->guiSetSize(width, height));
	CHECK(!gui->guiSetSize(0, height));
	REQUIRE(gui->guiSize(width, height));
	CHECK(width == 112);
	CHECK(height == 48);
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(!recorder::g_record.guiFloating);
		CHECK(recorder::g_record.guiSetParentCalls == 1);
		CHECK(recorder::g_record.guiTitle.empty());
	}
	CHECK(gui->guiShow());
	gui->guiDestroy();
	CHECK(!gui->guiSetSize(112, 48));

	// An editor still open when the plugin is destroyed is destroyed first.
	REQUIRE(gui->guiCreate(plugin::WindowApi::Win32, true));
	plugin = nullptr;
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(!recorder::g_record.guiOpenAtDestroy);
		CHECK(!recorder::g_record.guiCreated);
	}

	// A plugin without clap.gui has no Gui extension through the adapter.
	plugin = nullptr;
	struct NoGui
	{
		NoGui() { recorder::g_offerGui = false; }
		~NoGui() { recorder::g_offerGui = true; }
		NoGui(const NoGui&) = delete;
		NoGui& operator=(const NoGui&) = delete;
	};
	const NoGui noGui;
	plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin != nullptr);
	REQUIRE(plugin->init());
	CHECK(plugin::extension<plugin::Gui>(*plugin) == nullptr);
}

TEST_CASE("a CLAP test plugin's editor passes through a host process in every hosting mode", "[integration]")
{
	engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	engine::plugins::HostManager manager(options);
	RecordingHost host;
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.create({clapId("gain"), testPlugin("gain"), "GNUbase"}, &host);
	REQUIRE(remote->init());
	auto* gui = plugin::extension<plugin::Gui>(*remote);
	REQUIRE(gui != nullptr);
	for (const engine::plugins::HostingMode mode :
		{engine::plugins::HostingMode::Shared, engine::plugins::HostingMode::PerVendor,
			engine::plugins::HostingMode::PerPlugin, engine::plugins::HostingMode::PerInstance})
	{
		INFO(engine::plugins::toString(mode));
		CHECK(manager.setMode(mode).get().empty());
		host.guiResizeRequests = 0;
		host.guiResizeWidth = 0;
		host.guiResizeHeight = 0;
		host.guiShowRequests = 0;
		host.guiHideRequests = 0;
		host.guiClosedCalls = 0;
		host.guiClosedDestroyed = false;
		host.allowGuiRequests = true;

		CHECK(gui->guiIsApiSupported(plugin::WindowApi::Win32, true));
		CHECK(gui->guiIsApiSupported(plugin::WindowApi::Wayland, true));
		CHECK(!gui->guiIsApiSupported(plugin::WindowApi::Wayland, false));
		CHECK(gui->guiIsApiSupported(plugin::WindowApi::Win32, false));
		CHECK(gui->guiIsApiSupported(plugin::WindowApi::X11, false));
		uint32_t width = 0;
		uint32_t height = 0;
		CHECK(!gui->guiSize(width, height));
		CHECK(!gui->guiCreate(plugin::WindowApi::Wayland, false));
		REQUIRE(gui->guiCreate(plugin::WindowApi::Win32, true));
		CHECK(!gui->guiCreate(plugin::WindowApi::Win32, true));
		REQUIRE(gui->guiSize(width, height));
		CHECK(width == 640);
		CHECK(height == 480);
		CHECK(!gui->guiCanResize());
		width = 101;
		height = 37;
		CHECK(!gui->guiAdjustSize(width, height));
		CHECK(width == 101);
		CHECK(height == 37);
		CHECK(!gui->guiSetSize(800, 600));
		width = 0;
		height = 0;
		REQUIRE(gui->guiSize(width, height));
		CHECK(width == 640);
		CHECK(height == 480);
		CHECK(gui->guiSetScale(1.5));
		CHECK(!gui->guiSetScale(0.0));
		CHECK(!gui->guiSetParent({plugin::WindowApi::Win32, 0x1234, {}}));
		CHECK(!gui->guiSetTransient({plugin::WindowApi::Wayland, 0, "xdg-7"}));
		CHECK(gui->guiSetTransient({plugin::WindowApi::Win32, 0x1234, {}}));
		CHECK(gui->guiShow());
		CHECK(gui->guiHide());
		CHECK(eventually(
			[&]
			{
				return host.guiResizeRequests.load() == 1 && host.guiShowRequests.load() == 1 &&
					host.guiHideRequests.load() == 1 && host.guiClosedCalls.load() == 1;
			}));
		CHECK(host.guiResizeWidth == 640);
		CHECK(host.guiResizeHeight == 480);
		CHECK(!host.guiClosedDestroyed);
		gui->guiDestroy();
		CHECK(!gui->guiSize(width, height));
	}
}

TEST_CASE("CLAP test plugins process notes, parameters, their own changes and transport changes without allocating",
	"[integration]")
{
	for (const std::string name : {"synth", "paramstress"})
	{
		INFO(name);
		Pair pair(name);
		plugin::Plugin& plugin = *pair.clap;
		start(plugin);
		Runner runner(plugin);
		plugin::EventList flushIn(4);
		plugin::EventList flushOut(64);
		std::vector<plugin::TransportSegment> transport(2);
		transport[0].transport.flags = plugin::Transport::Playing | plugin::Transport::TempoValid;
		transport[1] = transport[0];
		transport[1].offset = 70;
		transport[1].transport.tempo = 90.0;
		const std::vector<plugin::Event> events = name == "synth"
			? std::vector<plugin::Event>{noteEvent(plugin::EventType::NoteOn, 0, 60, 0.8), paramEvent(10, 1, -6.0),
				  noteEvent(plugin::EventType::NoteOff, 90, 60, 0.0)}
			: std::vector<plugin::Event>{paramEvent(0, 1, 1.0)}; // Emit automation: the plugin's own changes

		const std::atomic<int>& violations = g_violations;
		const rt::ViolationHandler previous = rt::setViolationHandler(&countViolation);
		g_violations = 0;
		for (int block = 0; block < 4; ++block)
		{
			runner.prepare(std::vector<float>(128, 0.25f), events, transport);
			REQUIRE(flushIn.push(paramEvent(0, 1, name == "synth" ? -3.0 : 0.0)));
			plugin::ProcessStatus status = plugin::ProcessStatus::Error;
			{
				const rt::ScopedRealtimeContext realtime;
				status = runner.process();
				flushOut.clear();
				ext<plugin::Params>(plugin).flushParams(flushIn, flushOut);
			}
			flushIn.clear();
			REQUIRE(status == plugin::ProcessStatus::Continue);
		}
		rt::setViolationHandler(previous);
		CHECK(violations == 0);
		CHECK(runner.out.empty() == (name == "synth"));
		stop(plugin);
	}
}

TEST_CASE("the CLAP state blob test plugin's state is its own stream, and round-trips", "[integration]")
{
	Pair pair("stateblob");
	constexpr uint32_t seedParam = 1;
	constexpr uint32_t sizeParam = 2;
	for (plugin::Plugin* plugin : {pair.clap.get(), pair.test.get()})
	{
		plugin::EventList in(4);
		plugin::EventList out(16);
		REQUIRE(in.push(paramEvent(0, seedParam, 7.0)));
		REQUIRE(in.push(paramEvent(0, sizeParam, 100000.0)));
		ext<plugin::Params>(*plugin).flushParams(in, out);
	}
	CHECK(valueOf(*pair.clap, sizeParam) == 100000.0);

	std::vector<uint8_t> state;
	REQUIRE(ext<plugin::State>(*pair.clap).saveState(state, plugin::StateContext::Project));
	std::vector<uint8_t> expected;
	REQUIRE(ext<plugin::State>(*pair.test).saveState(expected, plugin::StateContext::Project));
	CHECK(state.size() > 100000);
	CHECK(state == expected);

	Pair other("stateblob");
	REQUIRE(ext<plugin::State>(*other.clap).loadState(state.data(), state.size(), plugin::StateContext::Preset));
	CHECK(valueOf(*other.clap, seedParam) == 7.0);
	CHECK((other.clapHost.rescans & plugin::HostParams::Values) != 0);
	std::vector<uint8_t> again;
	REQUIRE(ext<plugin::State>(*other.clap).saveState(again, plugin::StateContext::Duplicate));
	CHECK(again == state);

	// A damaged blob is refused by the plugin, and so by the adapter.
	state[state.size() / 2] ^= 0x55;
	CHECK(!ext<plugin::State>(*other.clap).loadState(state.data(), state.size(), plugin::StateContext::Project));
}

TEST_CASE("the CLAP latency test plugin reports its latency and asks for a restart to change it", "[integration]")
{
	Pair pair("latency");
	constexpr uint32_t latencyParam = 1;
	for (const bool clap : {true, false})
	{
		INFO((clap ? "clap" : "test"));
		plugin::Plugin& plugin = clap ? *pair.clap : *pair.test;
		RecordingHost& host = clap ? pair.clapHost : pair.testHost;
		start(plugin);
		CHECK(ext<plugin::Latency>(plugin).latency() == 64);
		CHECK(host.latencyChanges == 1); // a CLAP plugin reports its latency while it activates

		Runner runner(plugin);
		const std::vector<float> input(128, 0.5f);
		const std::vector<float> output = runner.run(input, {paramEvent(0, latencyParam, 100.0)});
		CHECK(output[63] == 0.0f);
		CHECK(output[64] == 0.5f);
		CHECK(host.restarts == 1); // from the audio thread, which CLAP allows
		stop(plugin);
		REQUIRE(plugin.activate(g_sampleRate, 1, g_maxFrames));
		CHECK(ext<plugin::Latency>(plugin).latency() == 100);
		CHECK(host.latencyChanges == 2);
		plugin.deactivate();
	}
}

TEST_CASE("the CLAP latency test plugin's low-latency mode cuts its latency to a quarter", "[integration]")
{
	Pair pair("latency");
	for (const bool clap : {true, false})
	{
		INFO((clap ? "clap" : "test"));
		plugin::Plugin& plugin = clap ? *pair.clap : *pair.test;
		auto& low = ext<plugin::LowLatency>(plugin);
		const std::vector<float> input(128, 0.5f);
		CHECK(!low.lowLatency());
		for (const bool enabled : {true, false})
		{
			REQUIRE(low.setLowLatency(enabled));
			CHECK(low.lowLatency() == enabled);
			const uint32_t latency = enabled ? 16 : 64;
			start(plugin);
			CHECK(ext<plugin::Latency>(plugin).latency() == latency);
			Runner runner(plugin);
			const std::vector<float> output = runner.run(input, {});
			CHECK(output[latency - 1] == 0.0f);
			CHECK(output[latency] == 0.5f);
			stop(plugin);
		}
	}
	// A plugin without a low-latency mode doesn't get one from the adapter.
	const Pair gain("gain");
	CHECK(plugin::extension<plugin::LowLatency>(*gain.clap) == nullptr);
}

TEST_CASE("a CLAP plugin's low-latency extension passes the adapter", "[integration]")
{
	struct ResetLowLatency
	{
		ResetLowLatency() = default;
		~ResetLowLatency() { recorder::g_offeredLowLatency = nullptr; }
		ResetLowLatency(const ResetLowLatency&) = delete;
		ResetLowLatency& operator=(const ResetLowLatency&) = delete;
	} const reset;
	recorder::g_record.lowLatency = false;
	recorder::g_record.acceptLowLatency = true;
	recorder::g_record.lowLatencySets = 0;
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	const auto create = [&](const clap_plugin_gnubase_low_latency_t* offered)
	{
		recorder::g_offeredLowLatency = offered;
		std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
		REQUIRE(plugin != nullptr);
		REQUIRE(plugin->init());
		return plugin;
	};

	// Without the extension, or with one that lacks a function, the plugin has no low-latency mode.
	const clap_plugin_gnubase_low_latency_t noSet = {nullptr, recorder::lowLatency};
	const clap_plugin_gnubase_low_latency_t noGet = {recorder::setLowLatency, nullptr};
	CHECK(plugin::extension<plugin::LowLatency>(*create(nullptr)) == nullptr);
	CHECK(plugin::extension<plugin::LowLatency>(*create(&noSet)) == nullptr);
	CHECK(plugin::extension<plugin::LowLatency>(*create(&noGet)) == nullptr);

	const std::unique_ptr<plugin::Plugin> plugin = create(&recorder::g_lowLatency);
	auto& low = ext<plugin::LowLatency>(*plugin);
	CHECK(!low.lowLatency());
	REQUIRE(low.setLowLatency(true));
	CHECK(low.lowLatency());
	CHECK(recorder::g_record.lowLatencyOnMain);
	CHECK(recorder::g_record.lowLatencySets == 1);

	// Only while inactive: an active plugin isn't asked.
	REQUIRE(plugin->activate(g_sampleRate, 1, g_maxFrames));
	CHECK(!low.setLowLatency(false));
	CHECK(recorder::g_record.lowLatencySets == 1);
	CHECK(low.lowLatency());
	plugin->deactivate();

	// The plugin may refuse.
	recorder::g_record.acceptLowLatency = false;
	CHECK(!low.setLowLatency(false));
	CHECK(recorder::g_record.lowLatencySets == 2);
	CHECK(low.lowLatency());
	recorder::g_record.acceptLowLatency = true;
	REQUIRE(low.setLowLatency(false));
	CHECK(!low.lowLatency());
}

TEST_CASE("the CLAP synth test plugin reports its tail at the sample rate it is activated with", "[integration]")
{
	Pair synth("synth");
	CHECK(ext<plugin::Tail>(*synth.clap).tail() == 0); // unknown while inactive
	REQUIRE(synth.clap->activate(g_sampleRate, 1, g_maxFrames));
	CHECK(ext<plugin::Tail>(*synth.clap).tail() == 96000); // its longest release, 2 s
	CHECK(synth.clapHost.tailChanges == 1);
	synth.clap->deactivate();
	REQUIRE(synth.clap->activate(44100.0, 1, g_maxFrames));
	CHECK(ext<plugin::Tail>(*synth.clap).tail() == 88200);
	synth.clap->deactivate();

	Pair gain("gain");
	REQUIRE(gain.clap->activate(g_sampleRate, 1, g_maxFrames));
	CHECK(ext<plugin::Tail>(*gain.clap).tail() == 0);
	CHECK(gain.clapHost.tailChanges == 0);
	gain.clap->deactivate();
}

// ---- What reaches a CLAP plugin and what comes back ----

TEST_CASE("a CLAP plugin's ports, parameters, state, latency, tail and render mode pass the adapter", "[integration]")
{
	recorder::g_record.renderMode = -1;
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	REQUIRE(factory->count() == 1);
	const plugin::Descriptor& descriptor = factory->descriptor(0);
	CHECK(descriptor.id == "clap:org.gnubase.test.recorder");
	CHECK(descriptor.name == "Recorder");
	CHECK(descriptor.version == "2.1.0");
	CHECK(descriptor.features == std::vector<std::string>{"audio-effect", "filter"});
	RecordingHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create(descriptor.id, host);
	REQUIRE(plugin != nullptr);
	CHECK(factory->create(descriptor.id, host) == nullptr); // the recorder has one instance at a time
	REQUIRE(plugin->init());
	CHECK(recorder::g_record.mainInInit);
	CHECK(!recorder::g_record.audioInInit);

	auto& ports = ext<plugin::AudioPorts>(*plugin);
	REQUIRE(ports.audioPortCount(true) == 2);
	plugin::AudioPortInfo port;
	REQUIRE(ports.audioPortInfo(true, 1, port));
	CHECK(port.id == 11);
	CHECK(port.name == "Side");
	CHECK(port.channelCount == 1);
	CHECK(port.layout == plugin::ChannelLayout::Mono);
	CHECK(port.flags == plugin::AudioPortInfo::Optional);
	REQUIRE(ports.audioPortInfo(false, 0, port));
	CHECK(port.layout == plugin::ChannelLayout::Stereo);
	CHECK(port.flags == plugin::AudioPortInfo::Main);

	auto& notePorts = ext<plugin::NotePorts>(*plugin);
	plugin::NotePortInfo notes;
	REQUIRE(notePorts.notePortInfo(true, 0, notes));
	CHECK(notes.id == 20);
	CHECK(notes.name == "Notes In");
	CHECK(notes.dialects == (plugin::NotePortInfo::Notes | plugin::NotePortInfo::Midi | plugin::NotePortInfo::Midi2));
	CHECK(notes.preferred == plugin::NotePortInfo::Notes);
	REQUIRE(notePorts.notePortInfo(false, 0, notes));
	CHECK(notes.preferred == plugin::NotePortInfo::Midi);

	auto& params = ext<plugin::Params>(*plugin);
	REQUIRE(params.paramCount() == 2);
	plugin::ParamInfo info;
	REQUIRE(params.paramInfo(0, info));
	CHECK(info.id == recorder::g_cutoff);
	CHECK(info.flags ==
		(plugin::ParamInfo::Automatable | plugin::ParamInfo::Modulatable | plugin::ParamInfo::ModulatablePerNote));
	CHECK(info.name == "Cutoff");
	CHECK(info.module == "Filter/Main");
	CHECK(info.minimum == 20.0);
	CHECK(info.maximum == 20000.0);
	CHECK(info.defaultValue == 1000.0);
	CHECK(info.stepCount == 0);
	REQUIRE(params.paramInfo(1, info));
	CHECK(info.flags == (plugin::ParamInfo::Automatable | plugin::ParamInfo::Stepped | plugin::ParamInfo::Enum));
	CHECK(info.stepCount == 3);
	std::string text;
	REQUIRE(params.paramValueToText(recorder::g_cutoff, 440.0, text));
	CHECK(text == "440 Hz");
	double value = 0.0;
	REQUIRE(params.paramTextToValue(recorder::g_cutoff, "2500 Hz", value));
	CHECK(value == 2500.0);
	CHECK(!params.paramValueToText(recorder::g_mode, 1.0, text));

	std::vector<uint8_t> state;
	REQUIRE(ext<plugin::State>(*plugin).saveState(state, plugin::StateContext::Preset));
	CHECK(std::string(state.begin(), state.end()) == "context 1");
	REQUIRE(ext<plugin::State>(*plugin).saveState(state, plugin::StateContext::Project));
	CHECK(std::string(state.begin(), state.end()) == "context 3");
	REQUIRE(ext<plugin::State>(*plugin).loadState(state.data(), state.size(), plugin::StateContext::Duplicate));
	CHECK(recorder::g_record.loadedContext == 2);

	REQUIRE(plugin->setProcessMode(plugin::ProcessMode::Offline));
	CHECK(recorder::g_record.renderMode == CLAP_RENDER_OFFLINE);
	REQUIRE(plugin->setProcessMode(plugin::ProcessMode::Prefetch));
	CHECK(recorder::g_record.renderMode == CLAP_RENDER_REALTIME);
	CHECK(!ext<plugin::Render>(*plugin).hasHardRealtimeRequirement());

	REQUIRE(plugin->activate(g_sampleRate, 1, g_maxFrames));
	CHECK(!plugin->setProcessMode(plugin::ProcessMode::Offline)); // only while inactive
	CHECK(ext<plugin::Latency>(*plugin).latency() == 12);
	CHECK(ext<plugin::Tail>(*plugin).tail() == 480);
	CHECK(host.tailChanges == 1);
	plugin->deactivate();
}

namespace
{
	void resetRecorderPorts()
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		recorder::g_record.configRequests.clear();
		recorder::g_record.acceptConfig = true;
		recorder::g_record.applyCalls = 0;
		recorder::g_record.activatableWhileProcessing = true;
		recorder::g_record.activationChecks.clear();
		recorder::g_record.activationCalls.clear();
		recorder::g_record.sideSurround = false;
		recorder::g_record.sideAmbisonic = false;
		recorder::g_record.sideChannels = 1;
		recorder::g_record.mainTakes64Bits = false;
		recorder::g_record.sideTakes64Bits = false;
		recorder::g_record.sideChannelMap.clear();
		recorder::g_record.sideAmbisonicOrdering = CLAP_AMBISONIC_ORDERING_ACN;
		recorder::g_record.sideAmbisonicNormalization = CLAP_AMBISONIC_NORMALIZATION_SN3D;
	}

	struct ResetRecorderPorts
	{
		ResetRecorderPorts() { resetRecorderPorts(); }
		~ResetRecorderPorts() { resetRecorderPorts(); }
		ResetRecorderPorts(const ResetRecorderPorts&) = delete;
		ResetRecorderPorts& operator=(const ResetRecorderPorts&) = delete;
	};

	constexpr uint64_t g_surround51 = 0x3f;
}

TEST_CASE("a CLAP plugin supports 64-bit float processing when all its audio ports take it", "[integration]")
{
	const ResetRecorderPorts reset;
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	for (const auto& [main, side] : {std::pair{false, false}, std::pair{true, false}, std::pair{true, true}})
	{
		CAPTURE(main, side);
		recorder::g_record.mainTakes64Bits = main;
		recorder::g_record.sideTakes64Bits = side;
		const std::unique_ptr<plugin::Plugin> plugin = factory->create(factory->descriptor(0).id, host);
		REQUIRE(plugin != nullptr);
		CHECK(!plugin->descriptor().doublePrecision); // only an instance that was initialized knows
		REQUIRE(plugin->init());
		CHECK(plugin->descriptor().doublePrecision == (main && side));
	}
}

TEST_CASE("a CLAP plugin's audio ports take layouts and switch ports through the adapter", "[integration]")
{
	const ResetRecorderPorts reset;
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());
	auto& configurable = ext<plugin::ConfigurableAudioPorts>(*plugin);
	auto& activation = ext<plugin::AudioPortsActivation>(*plugin);

	CHECK(activation.audioPortsActivatableWhileProcessing());
	recorder::g_record.activatableWhileProcessing = false;
	CHECK(!activation.audioPortsActivatableWhileProcessing());
	recorder::g_record.activatableWhileProcessing = true;
	CHECK(activation.audioPortsActivatableWhileProcessing());

	std::vector<plugin::AudioPortRequest> requests = {
		{true, 0, 1, plugin::ChannelLayout::Mono, 0}, {false, 0, 1, plugin::ChannelLayout::Mono, 0}};
	REQUIRE(configurable.applyAudioPortRequests(requests));
	CHECK(host.audioPortRescans == 1);
	REQUIRE(recorder::g_record.configRequests.size() == 2);
	CHECK(recorder::g_record.configRequests[0].input);
	CHECK(recorder::g_record.configRequests[0].channelCount == 1);
	CHECK(recorder::g_record.configRequests[0].portType == CLAP_PORT_MONO);
	CHECK(!recorder::g_record.configRequests[0].hasDetails);
	CHECK(!recorder::g_record.configRequests[1].input);
	CHECK(recorder::g_record.configRequests[1].index == 0);
	CHECK(recorder::g_record.configRequests[1].portType == CLAP_PORT_MONO);

	requests = {{false, 0, 6, plugin::ChannelLayout::Surround, g_surround51}};
	REQUIRE(configurable.applyAudioPortRequests(requests));
	CHECK(host.audioPortRescans == 2);
	REQUIRE(recorder::g_record.configRequests.size() == 1);
	CHECK(recorder::g_record.configRequests[0].portType == CLAP_PORT_SURROUND);
	CHECK(recorder::g_record.configRequests[0].channelCount == 6);
	CHECK(recorder::g_record.configRequests[0].channelMap ==
		std::vector<uint8_t>{CLAP_SURROUND_FL, CLAP_SURROUND_FR, CLAP_SURROUND_FC, CLAP_SURROUND_LFE, CLAP_SURROUND_BL,
			CLAP_SURROUND_BR});

	requests = {{true, 1, 4, plugin::ChannelLayout::Ambisonic, 0}};
	REQUIRE(configurable.applyAudioPortRequests(requests));
	CHECK(host.audioPortRescans == 3);
	REQUIRE(recorder::g_record.configRequests.size() == 1);
	CHECK(recorder::g_record.configRequests[0].portType == CLAP_PORT_AMBISONIC);
	CHECK(recorder::g_record.configRequests[0].channelCount == 4);
	CHECK(recorder::g_record.configRequests[0].hasDetails);
	CHECK(recorder::g_record.configRequests[0].ordering == CLAP_AMBISONIC_ORDERING_ACN);
	CHECK(recorder::g_record.configRequests[0].normalization == CLAP_AMBISONIC_NORMALIZATION_SN3D);

	// A request the adapter can't express is refused before it reaches the plugin.
	const int applyCalls = recorder::g_record.applyCalls;
	CHECK(!configurable.applyAudioPortRequests({{true, 0, 2, plugin::ChannelLayout::Mono, 0}}));
	CHECK(!configurable.applyAudioPortRequests({{false, 0, 6, plugin::ChannelLayout::Surround, 0x7}}));
	CHECK(!configurable.applyAudioPortRequests({{false, 0, 1, plugin::ChannelLayout::Other, 0}}));
	CHECK(!configurable.applyAudioPortRequests({{false, 0, 2, plugin::ChannelLayout::Surround, 0x1}}));
	CHECK(recorder::g_record.applyCalls == applyCalls);
	CHECK(host.audioPortRescans == 3);

	// The plugin may refuse a layout, and then no rescan is announced.
	recorder::g_record.acceptConfig = false;
	CHECK(!configurable.applyAudioPortRequests({{true, 0, 1, plugin::ChannelLayout::Mono, 0}}));
	CHECK(host.audioPortRescans == 3);
	recorder::g_record.acceptConfig = true;

	// Switching a port is for an inactive plugin; switching while processing has its own entry point.
	REQUIRE(activation.setAudioPortActive(true, 0, true));
	REQUIRE(recorder::g_record.activationCalls.size() == 1);
	CHECK(recorder::g_record.activationCalls[0].input);
	CHECK(recorder::g_record.activationCalls[0].index == 0);
	CHECK(recorder::g_record.activationCalls[0].active);
	CHECK(recorder::g_record.activationCalls[0].sampleSize == 32);
	CHECK(recorder::g_record.activationCalls[0].main);

	// The answer to can_activate_while_processing is asked on the main thread in activate(), and the audio-thread
	// switch uses the stored answer without calling the plugin again.
	recorder::g_record.activatableWhileProcessing = false;
	REQUIRE(plugin->activate(g_sampleRate, 1, g_maxFrames));
	CHECK(!configurable.applyAudioPortRequests({{true, 0, 1, plugin::ChannelLayout::Mono, 0}}));
	CHECK(!activation.setAudioPortActive(true, 0, false));
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		REQUIRE(!recorder::g_record.activationChecks.empty());
		CHECK(recorder::g_record.activationChecks.back().main);
		CHECK(!recorder::g_record.activationChecks.back().audio);
	}
	CHECK(!activation.setAudioPortActiveWhileProcessing(true, 1, false));
	CHECK(recorder::g_record.activationCalls.size() == 1);
	plugin->deactivate();

	recorder::g_record.activatableWhileProcessing = true;
	REQUIRE(plugin->activate(g_sampleRate, 1, g_maxFrames));
	size_t activationChecks = 0;
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		activationChecks = recorder::g_record.activationChecks.size();
		CHECK(recorder::g_record.activationChecks.back().main);
		CHECK(!recorder::g_record.activationChecks.back().audio);
	}
	bool switched = false;
	std::thread audio([&] { switched = activation.setAudioPortActiveWhileProcessing(true, 1, false); });
	audio.join();
	REQUIRE(switched);
	REQUIRE(recorder::g_record.activationCalls.size() == 2);
	CHECK(recorder::g_record.activationCalls[1].input);
	CHECK(recorder::g_record.activationCalls[1].index == 1);
	CHECK(!recorder::g_record.activationCalls[1].active);
	CHECK(recorder::g_record.activationCalls[1].sampleSize == 32);
	CHECK(recorder::g_record.activationCalls[1].audio);
	CHECK(!recorder::g_record.activationCalls[1].main);
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.activationChecks.size() == activationChecks);
		for (const auto& check : recorder::g_record.activationChecks)
		{
			CHECK(check.main);
			CHECK(!check.audio);
		}
	}

	plugin->deactivate();

	// Surround and ambisonic ports are reported with their layout, speaker mask and channel order; the wrapper's
	// ambisonic layout is ACN order and SN3D normalization.
	recorder::g_record.sideSurround = true;
	recorder::g_record.sideChannels = 6;
	recorder::g_record.sideChannelMap = {
		CLAP_SURROUND_FL, CLAP_SURROUND_FR, CLAP_SURROUND_FC, CLAP_SURROUND_LFE, CLAP_SURROUND_BL, CLAP_SURROUND_BR};
	plugin::AudioPortInfo info;
	REQUIRE(ext<plugin::AudioPorts>(*plugin).audioPortInfo(true, 1, info));
	CHECK(info.channelCount == 6);
	CHECK(info.layout == plugin::ChannelLayout::Surround);
	CHECK(info.speakers == g_surround51);
	CHECK(info.flags == plugin::AudioPortInfo::Optional);
	recorder::g_record.sideSurround = false;
	recorder::g_record.sideAmbisonic = true;
	recorder::g_record.sideChannels = 4;
	REQUIRE(ext<plugin::AudioPorts>(*plugin).audioPortInfo(true, 1, info));
	CHECK(info.layout == plugin::ChannelLayout::Ambisonic);
	recorder::g_record.sideAmbisonicOrdering = CLAP_AMBISONIC_ORDERING_FUMA;
	REQUIRE(ext<plugin::AudioPorts>(*plugin).audioPortInfo(true, 1, info));
	CHECK(info.layout == plugin::ChannelLayout::Other);
}

TEST_CASE("a CLAP surround port is reported only when its channel map is in WAVE order", "[integration]")
{
	const ResetRecorderPorts reset;
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());
	recorder::g_record.sideSurround = true;
	recorder::g_record.sideChannels = 6;
	// FL, FC, FR, LFE, BL, BR: not ascending, so the wrapper's speaker mask can't express the channel order.
	recorder::g_record.sideChannelMap = {
		CLAP_SURROUND_FL, CLAP_SURROUND_FC, CLAP_SURROUND_FR, CLAP_SURROUND_LFE, CLAP_SURROUND_BL, CLAP_SURROUND_BR};
	plugin::AudioPortInfo info;
	REQUIRE(ext<plugin::AudioPorts>(*plugin).audioPortInfo(true, 1, info));
	CHECK(info.channelCount == 6);
	CHECK(info.layout == plugin::ChannelLayout::Other);
	CHECK(info.speakers == 0);
	recorder::g_record.sideChannelMap = {
		CLAP_SURROUND_FL, CLAP_SURROUND_FR, CLAP_SURROUND_FC, CLAP_SURROUND_LFE, CLAP_SURROUND_BL, CLAP_SURROUND_BR};
	REQUIRE(ext<plugin::AudioPorts>(*plugin).audioPortInfo(true, 1, info));
	CHECK(info.layout == plugin::ChannelLayout::Surround);
	CHECK(info.speakers == g_surround51);
}

TEST_CASE("the CLAP test plugins' side-chain ports and layouts match the test format", "[integration]")
{
	for (const std::string name : {"sidechain", "sidechaininstrument"})
	{
		INFO(name);
		Pair pair(name);
		auto& clapPorts = ext<plugin::AudioPorts>(*pair.clap);
		auto& testPorts = ext<plugin::AudioPorts>(*pair.test);
		for (const bool input : {true, false})
		{
			REQUIRE(clapPorts.audioPortCount(input) == testPorts.audioPortCount(input));
			for (uint32_t i = 0; i < clapPorts.audioPortCount(input); ++i)
			{
				INFO("input " << input << " port " << i);
				plugin::AudioPortInfo a;
				plugin::AudioPortInfo b;
				REQUIRE(clapPorts.audioPortInfo(input, i, a));
				REQUIRE(testPorts.audioPortInfo(input, i, b));
				CHECK(a.name == b.name);
				CHECK(a.channelCount == b.channelCount);
				CHECK(a.layout == b.layout);
				CHECK(a.flags == b.flags);
			}
		}
		start(*pair.clap);
		start(*pair.test);
		Runner clapRunner(*pair.clap);
		Runner testRunner(*pair.test);
		Noise noise;
		for (uint32_t block = 0; block < 6; ++block)
		{
			const std::vector<float> input = noise.block(48 + (block * 7));
			REQUIRE(clapRunner.run(input) == testRunner.run(input));
		}
		stop(*pair.clap);
		stop(*pair.test);
	}

	Pair gain("gain");
	auto& clapConfigurable = ext<plugin::ConfigurableAudioPorts>(*gain.clap);
	auto& testConfigurable = ext<plugin::ConfigurableAudioPorts>(*gain.test);
	auto& clapPorts = ext<plugin::AudioPorts>(*gain.clap);
	auto& testPorts = ext<plugin::AudioPorts>(*gain.test);
	const std::vector<plugin::AudioPortRequest> mono = {
		{true, 0, 1, plugin::ChannelLayout::Mono, 0}, {false, 0, 1, plugin::ChannelLayout::Mono, 0}};
	REQUIRE(clapConfigurable.applyAudioPortRequests(mono));
	REQUIRE(testConfigurable.applyAudioPortRequests(mono));
	for (const bool input : {true, false})
	{
		plugin::AudioPortInfo a;
		plugin::AudioPortInfo b;
		REQUIRE(clapPorts.audioPortInfo(input, 0, a));
		REQUIRE(testPorts.audioPortInfo(input, 0, b));
		CHECK(a.channelCount == 1);
		CHECK(a.layout == plugin::ChannelLayout::Mono);
		CHECK(b.channelCount == 1);
		CHECK(b.layout == plugin::ChannelLayout::Mono);
	}
	const std::vector<plugin::AudioPortRequest> surround = {
		{false, 0, 6, plugin::ChannelLayout::Surround, g_surround51}};
	CHECK(!clapConfigurable.applyAudioPortRequests(surround));
	CHECK(!testConfigurable.applyAudioPortRequests(surround));
	plugin::AudioPortInfo afterSurround;
	REQUIRE(clapPorts.audioPortInfo(false, 0, afterSurround));
	CHECK(afterSurround.channelCount == 1);
	auto& clapActivation = ext<plugin::AudioPortsActivation>(*gain.clap);
	auto& testActivation = ext<plugin::AudioPortsActivation>(*gain.test);
	CHECK(!clapActivation.audioPortsActivatableWhileProcessing());
	CHECK(
		clapActivation.audioPortsActivatableWhileProcessing() == testActivation.audioPortsActivatableWhileProcessing());
	CHECK(clapActivation.setAudioPortActive(true, 0, false));
	CHECK(testActivation.setAudioPortActive(true, 0, false));
}

TEST_CASE("a CLAP plugin's voice info passes the adapter", "[integration]")
{
	recorder::g_record.voiceInfoCalls = 0;
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());
	auto* voices = plugin::extension<plugin::Voices>(*plugin);
	REQUIRE(voices != nullptr);
	plugin::VoiceInfo info;
	CHECK(!voices->voiceInfo(info)); // CLAP allows it only while the plugin is active
	CHECK(recorder::g_record.voiceInfoCalls == 0);
	REQUIRE(plugin->activate(g_sampleRate, 1, g_maxFrames));
	REQUIRE(voices->voiceInfo(info));
	CHECK(recorder::g_record.voiceInfoMain);
	CHECK(info.voiceCount == 4);
	CHECK(info.voiceCapacity == 8);
	CHECK(info.flags == plugin::VoiceInfo::OverlappingNotes);
	plugin->deactivate();
	CHECK(!voices->voiceInfo(info));
}

TEST_CASE("a CLAP plugin's voice info passes through a host process in every hosting mode", "[integration]")
{
	Pair pair("synth");
	auto* clapVoices = plugin::extension<plugin::Voices>(*pair.clap);
	auto* testVoices = plugin::extension<plugin::Voices>(*pair.test);
	REQUIRE(clapVoices != nullptr);
	REQUIRE(testVoices != nullptr);
	plugin::VoiceInfo clapInfo;
	CHECK(!clapVoices->voiceInfo(clapInfo)); // only while active
	REQUIRE(pair.clap->activate(g_sampleRate, 1, g_maxFrames));
	REQUIRE(pair.test->activate(g_sampleRate, 1, g_maxFrames));
	plugin::VoiceInfo testInfo;
	REQUIRE(clapVoices->voiceInfo(clapInfo));
	REQUIRE(testVoices->voiceInfo(testInfo));
	CHECK(clapInfo.voiceCount == 16);
	CHECK(clapInfo.voiceCapacity == 32);
	CHECK(clapInfo.flags == 0);
	CHECK(clapInfo.voiceCount == testInfo.voiceCount);
	CHECK(clapInfo.voiceCapacity == testInfo.voiceCapacity);
	CHECK(clapInfo.flags == testInfo.flags);
	pair.clap->deactivate();
	pair.test->deactivate();

	engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	engine::plugins::HostManager manager(options);
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.create({clapId("synth"), testPlugin("synth"), "GNUbase"});
	REQUIRE(remote->init());
	REQUIRE(remote->activate(g_sampleRate, 1, g_maxFrames));
	const auto check = [&]
	{
		auto* hosted = plugin::extension<plugin::Voices>(*remote);
		REQUIRE(hosted != nullptr);
		plugin::VoiceInfo info;
		REQUIRE(hosted->voiceInfo(info));
		CHECK(info.voiceCount == clapInfo.voiceCount);
		CHECK(info.voiceCapacity == clapInfo.voiceCapacity);
		CHECK(info.flags == clapInfo.flags);
	};
	check(); // per vendor, the default
	for (const engine::plugins::HostingMode mode :
		{engine::plugins::HostingMode::Shared, engine::plugins::HostingMode::PerVendor,
			engine::plugins::HostingMode::PerPlugin, engine::plugins::HostingMode::PerInstance})
	{
		INFO(engine::plugins::toString(mode));
		CHECK(manager.setMode(mode).get().empty());
		check();
	}
	remote->deactivate();
}

TEST_CASE("a CLAP plugin's note names and remote controls pass the adapter", "[integration]")
{
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());

	const std::vector<plugin::NoteName> names = ext<plugin::NoteNames>(*plugin).noteNames();
	REQUIRE(names.size() == 2);
	CHECK(names[0].name == "Kick");
	CHECK(names[0].port == 0);
	CHECK(names[0].channel == 1);
	CHECK(names[0].key == 36);
	CHECK(names[1].name == "Snare");
	CHECK(names[1].port == -1);
	CHECK(names[1].channel == -1);
	CHECK(names[1].key == 38);

	const std::vector<plugin::RemoteControlsPage> pages = ext<plugin::RemoteControls>(*plugin).remoteControlsPages();
	REQUIRE(pages.size() == 2);
	CHECK(pages[0].section == "Main");
	CHECK(pages[0].name == "Macros");
	CHECK(pages[0].pageId == 7);
	CHECK(!pages[0].forPreset);
	CHECK(pages[0].params[0] == recorder::g_cutoff);
	CHECK(pages[0].params[1] == recorder::g_mode);
	for (size_t i = 2; i < pages[0].params.size(); ++i)
		CHECK(pages[0].params[i] == plugin::g_noParam);
	CHECK(pages[1].section == "Filter");
	CHECK(pages[1].name == "Cutoff");
	CHECK(pages[1].pageId == 9);
	CHECK(pages[1].forPreset);
	CHECK(pages[1].params[0] == recorder::g_cutoff);
}

TEST_CASE("the CLAP test plugins' note names and remote controls pass the adapter", "[integration]")
{
	Pair synth("synth");
	const std::vector<plugin::NoteName> names = ext<plugin::NoteNames>(*synth.clap).noteNames();
	REQUIRE(names.size() == 2);
	CHECK(names[0].name == "Kick");
	CHECK(names[0].key == 36);
	CHECK(names[0].port == -1);
	CHECK(names[1].name == "Snare");
	CHECK(names[1].key == 38);
	const std::vector<plugin::RemoteControlsPage> pages =
		ext<plugin::RemoteControls>(*synth.clap).remoteControlsPages();
	REQUIRE(pages.size() == 1);
	CHECK(pages[0].section == "Main");
	CHECK(pages[0].name == "Macros");
	CHECK(pages[0].pageId == 7);
	CHECK(pages[0].params[0] == 1);
	CHECK(pages[0].params[1] == 2);
	CHECK(pages[0].params[2] == plugin::g_noParam);

	Pair gain("gain");
	CHECK(plugin::extension<plugin::NoteNames>(*gain.clap) == nullptr);
	CHECK(plugin::extension<plugin::RemoteControls>(*gain.clap) != nullptr);
	CHECK(ext<plugin::RemoteControls>(*gain.clap).remoteControlsPages()[0].params[0] == 1);
}

TEST_CASE("the CLAP test plugins' context menus pass the adapter", "[integration]")
{
	Pair gain("gain");
	auto* clapMenu = plugin::extension<plugin::ContextMenu>(*gain.clap);
	auto* testMenu = plugin::extension<plugin::ContextMenu>(*gain.test);
	REQUIRE(clapMenu != nullptr);
	REQUIRE(testMenu != nullptr);
	std::vector<plugin::MenuItem> clapItems;
	std::vector<plugin::MenuItem> testItems;
	REQUIRE(clapMenu->populateContextMenu(plugin::g_noParam, clapItems));
	REQUIRE(testMenu->populateContextMenu(plugin::g_noParam, testItems));
	REQUIRE(clapItems.size() == testItems.size());
	REQUIRE(clapItems.size() == 3);
	for (size_t i = 0; i < clapItems.size(); ++i)
	{
		CHECK(clapItems[i].kind == testItems[i].kind);
		CHECK(clapItems[i].action == testItems[i].action);
		CHECK(clapItems[i].label == testItems[i].label);
		CHECK(clapItems[i].enabled == testItems[i].enabled);
		CHECK(clapItems[i].checked == testItems[i].checked);
	}
	clapItems.clear();
	testItems.clear();
	CHECK(clapMenu->populateContextMenu(1, clapItems) == testMenu->populateContextMenu(1, testItems));
	CHECK(clapItems.empty());
	CHECK(!clapMenu->performContextMenuAction(plugin::g_noParam, 1));
	CHECK(!testMenu->performContextMenuAction(plugin::g_noParam, 1));
}

TEST_CASE("a CLAP plugin's context menu maps its entries and actions", "[integration]")
{
	recorder::g_record.contextMenuPopulateFails = false;
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin != nullptr);
	REQUIRE(plugin->init());
	auto* menu = plugin::extension<plugin::ContextMenu>(*plugin);
	REQUIRE(menu != nullptr);

	std::vector<plugin::MenuItem> items;
	REQUIRE(menu->populateContextMenu(plugin::g_noParam, items));
	const plugin::MenuItem expected[] = {{plugin::MenuItem::Kind::Entry, 11, "Entry", true, false},
		{plugin::MenuItem::Kind::Entry, 12, "Checked", false, true},
		{plugin::MenuItem::Kind::Separator, 0, "", true, false},
		{plugin::MenuItem::Kind::BeginSubmenu, 0, "Submenu", true, false},
		{plugin::MenuItem::Kind::Entry, 13, "Child", true, false},
		{plugin::MenuItem::Kind::EndSubmenu, 0, "", true, false}};
	REQUIRE(items.size() == std::size(expected));
	for (size_t i = 0; i < items.size(); ++i)
	{
		CHECK(items[i].kind == expected[i].kind);
		CHECK(items[i].action == expected[i].action);
		CHECK(items[i].label == expected[i].label);
		CHECK(items[i].enabled == expected[i].enabled);
		CHECK(items[i].checked == expected[i].checked);
	}
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.contextMenuTargetNull);
		CHECK(!recorder::g_record.contextMenuSupportsTitle);
		CHECK(!recorder::g_record.contextMenuAddsTitle);
	}

	items.clear();
	REQUIRE(menu->populateContextMenu(7, items));
	REQUIRE(items.size() == 1);
	CHECK(items[0].kind == plugin::MenuItem::Kind::Entry);
	CHECK(items[0].action == 14);
	CHECK(items[0].label == "Param Checked");
	CHECK(items[0].enabled);
	CHECK(!items[0].checked);
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(!recorder::g_record.contextMenuTargetNull);
		CHECK(recorder::g_record.contextMenuTargetKind == CLAP_CONTEXT_MENU_TARGET_KIND_PARAM);
		CHECK(recorder::g_record.contextMenuTargetId == 7);
	}

	recorder::g_record.contextMenuPopulateFails = true;
	CHECK(!menu->populateContextMenu(plugin::g_noParam, items));
	CHECK(items.empty());
	recorder::g_record.contextMenuPopulateFails = false;

	CHECK(menu->performContextMenuAction(plugin::g_noParam, 11));
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.contextMenuTargetNull);
		CHECK(recorder::g_record.contextMenuPerformParam == plugin::g_noParam);
		CHECK(recorder::g_record.contextMenuPerformAction == 11);
	}
	CHECK(menu->performContextMenuAction(7, 14));
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(!recorder::g_record.contextMenuTargetNull);
		CHECK(recorder::g_record.contextMenuTargetKind == CLAP_CONTEXT_MENU_TARGET_KIND_PARAM);
		CHECK(recorder::g_record.contextMenuTargetId == 7);
		CHECK(recorder::g_record.contextMenuPerformParam == 7);
		CHECK(recorder::g_record.contextMenuPerformAction == 14);
	}
	CHECK(!menu->performContextMenuAction(plugin::g_noParam, 99));

	// A plugin without the extension has no ContextMenu through the adapter.
	plugin = nullptr;
	struct NoContextMenu
	{
		NoContextMenu() { recorder::g_offerContextMenu = false; }
		~NoContextMenu() { recorder::g_offerContextMenu = true; }
		NoContextMenu(const NoContextMenu&) = delete;
		NoContextMenu& operator=(const NoContextMenu&) = delete;
	};
	const NoContextMenu noContextMenu;
	plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin != nullptr);
	REQUIRE(plugin->init());
	CHECK(plugin::extension<plugin::ContextMenu>(*plugin) == nullptr);
}

TEST_CASE("a CLAP plugin's own menu entries go into the host's popup, and the chosen one runs", "[integration]")
{
	recorder::g_record.contextMenuPopulateFails = false;
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	host.offerMenuPopup = true;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin != nullptr);
	REQUIRE(plugin->init());
	auto* menu = plugin::extension<plugin::MenuPopup>(*plugin);
	REQUIRE(menu != nullptr);
	const auto performed = []
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		const uint32_t action = recorder::g_record.contextMenuPerformAction;
		recorder::g_record.contextMenuPerformAction = 0;
		return action;
	};
	performed();

	REQUIRE(recorder::popUpHostMenu(7));
	CHECK(host.lastPopupParam == 7);
	CHECK(host.lastPopupX == 5);
	CHECK(host.lastPopupY == 6);
	REQUIRE(host.menuPopupItems.size() == 1);
	CHECK(host.menuPopupItems[0].label == "Param Checked");
	CHECK(host.menuPopupItems[0].action == 14);
	menu->hostMenuClosed(host.menuPopups + 1, true, 14); // another popup's id
	CHECK(performed() == 0);
	menu->hostMenuClosed(host.menuPopups, true, 14);
	CHECK(performed() == 14);
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.contextMenuPerformParam == 7);
	}
	menu->hostMenuClosed(host.menuPopups, true, 14); // closed already
	CHECK(performed() == 0);
	REQUIRE(recorder::popUpHostMenu(7));
	menu->hostMenuClosed(host.menuPopups, false, 0);
	CHECK(performed() == 0);
	host.allowContextPopup = false;
	CHECK(!recorder::popUpHostMenu(7));
	host.allowContextPopup = true;

	// A plugin without entries of its own gets the host's menu alone.
	CHECK(host.contextPopups == 0);
	recorder::g_record.contextMenuPopulateFails = true;
	CHECK(recorder::popUpHostMenu(CLAP_INVALID_ID));
	recorder::g_record.contextMenuPopulateFails = false;
	CHECK(host.contextPopups == 1);
	CHECK(host.lastPopupParam == plugin::g_noParam);

	// The host's menu alone replaces a popup with entries, but not when the host refuses it.
	for (const bool shown : {false, true})
	{
		REQUIRE(recorder::popUpHostMenu(7));
		recorder::g_record.contextMenuPopulateFails = true;
		host.allowContextPopup = shown;
		CHECK(recorder::popUpHostMenu(CLAP_INVALID_ID) == shown);
		host.allowContextPopup = true;
		recorder::g_record.contextMenuPopulateFails = false;
		menu->hostMenuClosed(host.menuPopups, true, 14);
		CHECK(performed() == (shown ? 0U : 14U));
	}

	// Closing the editor drops the popup: a later choice is ignored.
	auto* gui = plugin::extension<plugin::Gui>(*plugin);
	REQUIRE(gui != nullptr);
	REQUIRE(gui->guiCreate(plugin::WindowApi::X11, true));
	REQUIRE(recorder::popUpHostMenu(7));
	gui->guiDestroy();
	menu->hostMenuClosed(host.menuPopups, true, 14);
	CHECK(performed() == 0);
}

TEST_CASE("a CLAP plugin's menu entries are balanced, limited and valid UTF-8 in the host's popup", "[integration]")
{
	recorder::g_record.contextMenuPopulateFails = false;
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	host.offerMenuPopup = true;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin != nullptr);
	REQUIRE(plugin->init());
	using Kind = plugin::MenuItem::Kind;
	constexpr uint32_t entry = CLAP_CONTEXT_MENU_ITEM_ENTRY;
	constexpr uint32_t begin = CLAP_CONTEXT_MENU_ITEM_BEGIN_SUBMENU;
	constexpr uint32_t end = CLAP_CONTEXT_MENU_ITEM_END_SUBMENU;
	// The items the host is asked to show for these of the plugin.
	const auto popUp = [&host](std::vector<recorder::ClapMenuItem> items)
	{
		{
			const std::scoped_lock lock(recorder::g_record.mutex);
			recorder::g_record.contextMenuItems = std::move(items);
		}
		const bool shown = recorder::popUpHostMenu(7);
		{
			const std::scoped_lock lock(recorder::g_record.mutex);
			recorder::g_record.contextMenuItems.clear();
		}
		REQUIRE(shown);
		return host.menuPopupItems;
	};

	SECTION("an end without a start is left out, and an open group is closed")
	{
		const auto items = popUp({{end, ""}, {begin, "Outer"}, {begin, "Inner"}, {entry, "Entry", true, false, 5}});
		REQUIRE(items.size() == 5);
		CHECK(items[0].kind == Kind::BeginSubmenu);
		CHECK(items[0].label == "Outer");
		CHECK(items[1].kind == Kind::BeginSubmenu);
		CHECK(items[2].kind == Kind::Entry);
		CHECK(items[2].action == 5);
		CHECK(items[3].kind == Kind::EndSubmenu);
		CHECK(items[4].kind == Kind::EndSubmenu);
	}

	SECTION("nothing but an end leaves the host's menu alone")
	{
		popUp({{end, ""}});
		CHECK(host.menuPopups == 0);
		CHECK(host.contextPopups == 1);
	}

	SECTION("the entries beyond the limit are left out, with room for the open groups' ends")
	{
		std::vector<recorder::ClapMenuItem> many(1022, {entry, "Entry", true, false, 1});
		many.insert(many.begin(), {begin, "Group"});
		many.push_back({begin, "No room for its end"});
		many.push_back({entry, "Inside it"});
		many.push_back({end, ""});
		const auto items = popUp(many);
		REQUIRE(items.size() == 1024);
		CHECK(items[0].kind == Kind::BeginSubmenu);
		CHECK(items[1022].kind == Kind::Entry);
		CHECK(items[1023].kind == Kind::EndSubmenu);
	}

	SECTION("labels are cut at a character, and invalid bytes replaced")
	{
		const auto items = popUp({{entry, std::string(1023, 'a') + "\xc3\xa4"}, {entry, std::string(5000, 'b')},
			{begin, "\xc3\xa4 \xe2\x82\xac \xf0\x9f\x98\x80"}, {entry, "a\xc3"}, {entry, "\xa4 \xff"},
			{entry, "\xc0\xaf \xed\xa0\x80 \xf4\x90\x80\x80"}});
		REQUIRE(items.size() == 7);
		CHECK(items[0].label == std::string(1023, 'a'));
		CHECK(items[1].label == std::string(1024, 'b'));
		CHECK(items[2].label == "\xc3\xa4 \xe2\x82\xac \xf0\x9f\x98\x80");
		CHECK(items[3].label == "a?");
		CHECK(items[4].label == "? ?");
		CHECK(items[5].label == "?? ??? ????"); // overlong, a surrogate, and beyond Unicode
	}
}

TEST_CASE("a CLAP plugin's host context menu callbacks reach the host's HostContextMenu", "[integration]")
{
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin != nullptr);
	REQUIRE(plugin->init());
	CHECK(plugin::extension<plugin::MenuPopup>(*plugin) == nullptr); // this host offers no popup for its entries
	recorder::askHostContextMenu();
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		REQUIRE(recorder::g_record.hostContextMenuOffer);
		CHECK(recorder::g_record.hostContextMenuCanPopup);
		CHECK(recorder::g_record.hostContextMenuPopup);
		CHECK(recorder::g_record.hostContextMenuPopulated);
		CHECK(recorder::g_record.hostContextMenuPerform);
		CHECK(!recorder::g_record.hostContextMenuPerformUnknown);
		const std::vector<recorder::ClapMenuItem>& items = recorder::g_record.hostMenuItems;
		const uint32_t kinds[] = {CLAP_CONTEXT_MENU_ITEM_ENTRY, CLAP_CONTEXT_MENU_ITEM_CHECK_ENTRY,
			CLAP_CONTEXT_MENU_ITEM_SEPARATOR, CLAP_CONTEXT_MENU_ITEM_BEGIN_SUBMENU, CLAP_CONTEXT_MENU_ITEM_ENTRY,
			CLAP_CONTEXT_MENU_ITEM_END_SUBMENU};
		const char* const labels[] = {"Host Entry", "Host Checked", "", "Host Submenu", "Host Child", ""};
		const bool enabled[] = {false, true, true, true, true, true};
		const bool checked[] = {false, true, false, false, false, false};
		const uint32_t actions[] = {21, 22, 0, 0, 23, 0};
		REQUIRE(items.size() == std::size(kinds));
		for (size_t i = 0; i < items.size(); ++i)
		{
			CHECK(items[i].kind == kinds[i]);
			CHECK(items[i].label == labels[i]);
			CHECK(items[i].enabled == enabled[i]);
			CHECK(items[i].checked == checked[i]);
			CHECK(items[i].action == actions[i]);
		}
	}
	CHECK(host.contextPopulates == 1);
	CHECK(host.lastPopulateParam == plugin::g_noParam);
	CHECK(host.contextCanPopups == 1);
	CHECK(host.contextPopups == 1);
	CHECK(host.lastPopupParam == 7);
	CHECK(host.lastPopupX == -5);
	CHECK(host.lastPopupY == 12);
	CHECK(host.contextPerforms == 2);
	CHECK(host.lastPerformParam == plugin::g_noParam);
	CHECK(host.lastPerformAction == 99);

	// A host that refuses leaves the plugin's menu empty.
	host.populateHostMenu = false;
	recorder::askHostContextMenu();
	CHECK(!recorder::g_record.hostContextMenuPopulated);
	CHECK(recorder::g_record.hostMenuItems.empty());
	host.populateHostMenu = true;

	// Off the main thread the callbacks refuse without reaching the host.
	host.contextPopulates = 0;
	host.contextPerforms = 0;
	host.contextCanPopups = 0;
	host.contextPopups = 0;
	std::thread other([&] { recorder::askHostContextMenu(); });
	other.join();
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.hostContextMenuOffer);
		CHECK(!recorder::g_record.hostContextMenuCanPopup);
		CHECK(!recorder::g_record.hostContextMenuPopup);
		CHECK(!recorder::g_record.hostContextMenuPopulated);
		CHECK(!recorder::g_record.hostContextMenuPerform);
		CHECK(!recorder::g_record.hostContextMenuPerformUnknown);
		CHECK(recorder::g_record.hostMenuItems.empty());
	}
	CHECK(host.contextPopulates == 0);
	CHECK(host.contextPerforms == 0);
	CHECK(host.contextCanPopups == 0);
	CHECK(host.contextPopups == 0);

	// A host without HostContextMenu is not offered the extension.
	plugin = nullptr;
	host.offerHostContextMenu = false;
	plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin != nullptr);
	REQUIRE(plugin->init());
	recorder::askHostContextMenu();
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(!recorder::g_record.hostContextMenuOffer);
	}
}

namespace
{
	// Sets the recorder's wantTimer flag for a test and clears it however the test ends.
	struct WantTimer
	{
		WantTimer() { recorder::g_record.wantTimer = true; }
		~WantTimer() { recorder::g_record.wantTimer = false; }
		WantTimer(const WantTimer&) = delete;
		WantTimer& operator=(const WantTimer&) = delete;
	};
}

TEST_CASE("a CLAP plugin's preset discovery lists factory presets and loads one", "[integration]")
{
	Pair gain("gain");
	auto& presets = ext<plugin::Presets>(*gain.clap);
	const std::vector<plugin::PresetInfo> list = presets.presets();
	REQUIRE(list.size() == 3);
	CHECK(list[0].name == "Unity");
	CHECK(list[0].key == "unity");
	CHECK(list[0].category == "Gain");
	CHECK(list[0].location.empty());
	CHECK(list[0].flags == plugin::PresetInfo::Factory);
	CHECK(list[1].name == "Loud");
	CHECK(list[2].name == "Quiet");

	REQUIRE(presets.loadPreset(list[1]));
	double gainValue = 0.0;
	REQUIRE(ext<plugin::Params>(*gain.clap).paramValue(1, gainValue));
	CHECK(gainValue == 6.0);
	CHECK((gain.clapHost.rescans & plugin::HostParams::Values) != 0);

	plugin::PresetInfo unknown = list[1];
	unknown.key = "missing";
	CHECK(!presets.loadPreset(unknown));
}

TEST_CASE("a CLAP plugin's preset discovery finds preset files and loads them by location", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path presets = dir.path() / "presets";
	std::filesystem::create_directories(presets);
	for (const char* name : {"one", "two", "foreign", "fav"})
	{
		std::ofstream file(presets / (std::string(name) + ".rec"));
		file << name;
	}
	recorder::g_presetDirectory = presets.u8string();
	recorder::g_presetLoadCalls = 0;
	struct ResetDirectory
	{
		~ResetDirectory() { recorder::g_presetDirectory.clear(); }
	};
	const ResetDirectory resetDirectory;

	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());
	auto& discovery = ext<plugin::Presets>(*plugin);
	const std::vector<plugin::PresetInfo> list = discovery.presets();
	REQUIRE(list.size() == 3);
	CHECK(list[0].name == "fav");
	CHECK((list[0].flags & (plugin::PresetInfo::Factory | plugin::PresetInfo::Favorite)) ==
		(plugin::PresetInfo::Factory | plugin::PresetInfo::Favorite));
	CHECK(list[1].name == "one");
	CHECK(list[1].key == "one");
	CHECK(list[1].category == "Recorder");
	CHECK(list[1].flags == plugin::PresetInfo::Factory);
	CHECK(std::filesystem::path(list[1].location) == presets / "one.rec");
	CHECK(list[2].name == "two");

	REQUIRE(discovery.loadPreset(list[1]));
	CHECK(recorder::g_presetLoadCalls == 1);
	CHECK(recorder::g_presetLoadKind == CLAP_PRESET_DISCOVERY_LOCATION_FILE);
	CHECK(recorder::g_presetLoadLocation == list[1].location);
	CHECK(recorder::g_presetLoadKey == "one");
	CHECK((host.rescans & plugin::HostParams::Values) != 0);

	plugin::PresetInfo inside;
	inside.name = "Inside";
	inside.key = "inside";
	REQUIRE(discovery.loadPreset(inside));
	CHECK(recorder::g_presetLoadCalls == 2);
	CHECK(recorder::g_presetLoadKind == CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN);
	CHECK(recorder::g_presetLoadLocation.empty());
	CHECK(recorder::g_presetLoadKey == "inside");

	plugin::PresetInfo broken;
	broken.name = "Broken";
	broken.key = "bad";
	CHECK(!discovery.loadPreset(broken));
}

TEST_CASE("a CLAP plugin asks its host for timers and file descriptor watches", "[integration]")
{
	const WantTimer wantTimer;
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		recorder::g_record.timerSupport = false;
		recorder::g_record.fdSupport = false;
		recorder::g_record.timerRegistered = false;
		recorder::g_record.fdRegistered = false;
		recorder::g_record.timerId = 0;
		recorder::g_record.timerCallbacks = 0;
		recorder::g_record.fdCallbacks = 0;
	}
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());

	CHECK(recorder::g_record.timerSupport);
	REQUIRE(recorder::g_record.timerRegistered);
	CHECK(recorder::g_record.timerId != 0);
	CHECK(host.timerPeriod == 25);
	CHECK(host.registeredTimer == recorder::g_record.timerId);
	CHECK(host.unregisteredTimer == recorder::g_record.timerId);

	ext<plugin::Timers>(*plugin).timerFired(recorder::g_record.timerId);
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.timerCallbacks == 1);
		CHECK(recorder::g_record.lastTimer == recorder::g_record.timerId);
	}

#ifndef _WIN32
	CHECK(recorder::g_record.fdSupport);
	REQUIRE(recorder::g_record.fdRegistered);
	CHECK(host.fileDescriptor == recorder::g_record.fdToWatch);
	CHECK(host.fileDescriptorFlags == (plugin::FileDescriptorRead | plugin::FileDescriptorWrite));
	CHECK(host.unregisteredFileDescriptor == recorder::g_record.fdToWatch);
	ext<plugin::FileDescriptors>(*plugin).fileDescriptorReady(
		recorder::g_record.fdToWatch, plugin::FileDescriptorRead | plugin::FileDescriptorWrite);
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.fdCallbacks == 1);
		CHECK(recorder::g_record.lastFd == recorder::g_record.fdToWatch);
		CHECK(recorder::g_record.lastFdFlags == (CLAP_POSIX_FD_READ | CLAP_POSIX_FD_WRITE));
	}
#else
	CHECK(!recorder::g_record.fdSupport);
	CHECK(plugin::extension<plugin::FileDescriptors>(*plugin) == nullptr);
#endif
}

TEST_CASE("the CLAP adapter refuses timer and file descriptor calls off the main thread", "[integration]")
{
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());
	const auto* timers = recorder::hostExtension<clap_host_timer_support_t>(CLAP_EXT_TIMER_SUPPORT);
	REQUIRE(timers != nullptr);
#ifndef _WIN32
	const auto* descriptors = recorder::hostExtension<clap_host_posix_fd_support_t>(CLAP_EXT_POSIX_FD_SUPPORT);
	REQUIRE(descriptors != nullptr);
#endif
	// CLAP allows these calls on the main thread only: off it, the adapter must refuse them without touching its host.
	bool timerRegistered = true;
	bool timerUnregistered = true;
#ifndef _WIN32
	bool fdRegistered = true;
	bool fdModified = true;
	bool fdUnregistered = true;
#endif
	std::thread other(
		[&]
		{
			clap_id id = 0;
			timerRegistered = timers->register_timer(recorder::g_host, 25, &id);
			timerUnregistered = timers->unregister_timer(recorder::g_host, 41);
#ifndef _WIN32
			fdRegistered = descriptors->register_fd(recorder::g_host, 3, CLAP_POSIX_FD_READ);
			fdModified = descriptors->modify_fd(recorder::g_host, 3, CLAP_POSIX_FD_WRITE);
			fdUnregistered = descriptors->unregister_fd(recorder::g_host, 3);
#endif
		});
	other.join();
	CHECK(!timerRegistered);
	CHECK(!timerUnregistered);
	CHECK(host.registeredTimer == 0);
	CHECK(host.unregisteredTimer == 0);
#ifndef _WIN32
	CHECK(!fdRegistered);
	CHECK(!fdModified);
	CHECK(!fdUnregistered);
	CHECK(host.fileDescriptor == -1);
	CHECK(host.unregisteredFileDescriptor == -1);
#endif
}

TEST_CASE("notes, expressions, parameters, modulation, MIDI, sysex and transport reach a CLAP plugin and come back",
	"[integration]")
{
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());
	start(*plugin);
	Runner runner(*plugin);

	std::vector<plugin::Event> events;
	plugin::Event on = noteEvent(plugin::EventType::NoteOn, 0, 60, 0.75);
	on.noteId = 5;
	on.channel = 1;
	on.flags = plugin::Event::Live;
	events.push_back(on);
	plugin::Event tuning = on;
	tuning.offset = 4;
	tuning.flags = 0;
	tuning.type = plugin::EventType::NoteExpression;
	tuning.expression = plugin::expressionId(plugin::NoteExpression::Tuning);
	tuning.value = 1.5;
	events.push_back(tuning);
	plugin::Event bend = tuning;
	bend.expression = plugin::expressionId(plugin::NoteExpression::MidiPitchBend); // no CLAP expression: dropped
	events.push_back(bend);
	events.push_back(paramEvent(8, recorder::g_cutoff, 1200.0));
	plugin::Event mod = paramEvent(8, recorder::g_cutoff, 0.25);
	mod.type = plugin::EventType::ParamMod;
	mod.noteId = 5;
	mod.key = 60;
	events.push_back(mod);
	plugin::Event midi;
	midi.offset = 10;
	midi.type = plugin::EventType::Midi;
	midi.port = 0;
	midi.data[0] = 0xB1 | (74U << 8) | (100U << 16);
	events.push_back(midi);
	plugin::Event midi2 = midi;
	midi2.offset = 12;
	midi2.type = plugin::EventType::Midi2;
	midi2.data[0] = 0x40914000;
	midi2.data[1] = 0x12345678;
	events.push_back(midi2);
	plugin::Event off = on;
	off.offset = 16;
	off.flags = 0;
	off.type = plugin::EventType::NoteOff;
	off.value = 0.5;
	plugin::Event choke = off;
	choke.offset = 18;
	choke.type = plugin::EventType::NoteChoke;

	std::vector<plugin::TransportSegment> transport(2);
	transport[0].transport.flags = plugin::Transport::Playing | plugin::Transport::TempoValid |
		plugin::Transport::MusicalValid | plugin::Transport::Cycle;
	transport[0].transport.position = 96000;
	transport[0].transport.positionQuarters = 4.0;
	transport[0].transport.tempo = 120.0;
	transport[0].transport.barStart = 4.0;
	transport[0].transport.bar = 1;
	transport[0].transport.timeSignatureNumerator = 3;
	transport[0].transport.cycleStart = 2.0;
	transport[0].transport.cycleEnd = 6.0;
	transport[1] = transport[0];
	transport[1].offset = 9;
	transport[1].transport.tempo = 90.0;
	transport[1].transport.flags &= ~uint32_t{plugin::Transport::Cycle}; // the cycle ends here

	runner.prepare(std::vector<float>(32, 0.25f), events, transport);
	const std::vector<uint8_t> sysex = {0xF0, 0x7D, 0x01, 0xF7};
	REQUIRE(runner.in.pushSysex(14, 0, sysex.data(), static_cast<uint32_t>(sysex.size())));
	REQUIRE(runner.in.push(off));
	REQUIRE(runner.in.push(choke));
	runner.input(0).constantMask = 2;

	// On a thread of its own, so the plugin can tell the audio thread from the main thread.
	plugin::ProcessStatus status = plugin::ProcessStatus::Error;
	std::thread audio([&] { status = runner.process(); });
	audio.join();
	CHECK(status == plugin::ProcessStatus::Tail);

	const std::scoped_lock lock(recorder::g_record.mutex);
	const recorder::Record& record = recorder::g_record;
	CHECK(record.audioInProcess);
	CHECK(!record.mainInProcess);
	CHECK(record.steadyTime == 0);
	CHECK(record.inputConstantMask == 2);
	CHECK(runner.output(0).constantMask == 1);

	SECTION("the block's transport is its first segment")
	{
		REQUIRE(record.hadTransport);
		const clap_event_transport_t& clap = record.transport;
		// The loop in seconds would need the tempo map, so no seconds timeline while the cycle is on.
		CHECK(clap.flags ==
			(CLAP_TRANSPORT_HAS_TEMPO | CLAP_TRANSPORT_HAS_BEATS_TIMELINE | CLAP_TRANSPORT_HAS_TIME_SIGNATURE |
				CLAP_TRANSPORT_IS_PLAYING | CLAP_TRANSPORT_IS_LOOP_ACTIVE));
		CHECK(clap.song_pos_beats == 4 * CLAP_BEATTIME_FACTOR);
		CHECK(clap.song_pos_seconds == 0);
		CHECK(clap.tempo == 120.0);
		CHECK(clap.loop_start_beats == 2 * CLAP_BEATTIME_FACTOR);
		CHECK(clap.loop_end_beats == 6 * CLAP_BEATTIME_FACTOR);
		CHECK(clap.bar_start == 4 * CLAP_BEATTIME_FACTOR);
		CHECK(clap.bar_number == 1);
		CHECK(clap.tsig_num == 3);
		CHECK(clap.tsig_denom == 4);
	}

	SECTION("the input events, in order, with a transport event where the next segment starts")
	{
		const std::vector<recorder::Recorded>& in = record.events;
		REQUIRE(in.size() == 10);
		const uint16_t types[] = {CLAP_EVENT_NOTE_ON, CLAP_EVENT_NOTE_EXPRESSION, CLAP_EVENT_PARAM_VALUE,
			CLAP_EVENT_PARAM_MOD, CLAP_EVENT_TRANSPORT, CLAP_EVENT_MIDI, CLAP_EVENT_MIDI2, CLAP_EVENT_MIDI_SYSEX,
			CLAP_EVENT_NOTE_OFF, CLAP_EVENT_NOTE_CHOKE};
		const uint32_t times[] = {0, 4, 8, 8, 9, 10, 12, 14, 16, 18};
		for (size_t i = 0; i < in.size(); ++i)
		{
			INFO("event " << i);
			CHECK(in[i].event.header.type == types[i]);
			CHECK(in[i].event.header.time == times[i]);
			CHECK(in[i].event.header.space_id == CLAP_CORE_EVENT_SPACE_ID);
		}
		const clap_event_note_t& note = in[0].event.note;
		CHECK(note.header.size == sizeof(clap_event_note_t));
		CHECK(note.header.flags == CLAP_EVENT_IS_LIVE);
		CHECK(note.note_id == 5);
		CHECK(note.port_index == 0);
		CHECK(note.channel == 1);
		CHECK(note.key == 60);
		CHECK(note.velocity == 0.75);
		const clap_event_note_expression_t& expression = in[1].event.expression;
		CHECK(expression.expression_id == CLAP_NOTE_EXPRESSION_TUNING);
		CHECK(expression.note_id == 5);
		CHECK(expression.value == 1.5);
		const clap_event_param_value_t& value = in[2].event.value;
		CHECK(value.param_id == recorder::g_cutoff);
		CHECK(value.cookie == &recorder::g_cookie);
		CHECK(value.note_id == -1);
		CHECK(value.key == -1);
		CHECK(value.value == 1200.0);
		const clap_event_param_mod_t& modulation = in[3].event.mod;
		CHECK(modulation.param_id == recorder::g_cutoff);
		CHECK(modulation.cookie == &recorder::g_cookie);
		CHECK(modulation.note_id == 5);
		CHECK(modulation.key == 60);
		CHECK(modulation.amount == 0.25);
		CHECK(in[4].event.transport.tempo == 90.0);
		CHECK(in[4].event.transport.song_pos_beats == 4 * CLAP_BEATTIME_FACTOR);
		CHECK(in[4].event.transport.flags ==
			(CLAP_TRANSPORT_HAS_TEMPO | CLAP_TRANSPORT_HAS_BEATS_TIMELINE | CLAP_TRANSPORT_HAS_SECONDS_TIMELINE |
				CLAP_TRANSPORT_HAS_TIME_SIGNATURE | CLAP_TRANSPORT_IS_PLAYING));
		CHECK(in[4].event.transport.song_pos_seconds == 2 * CLAP_SECTIME_FACTOR);
		const clap_event_midi_t& cc = in[5].event.midi;
		CHECK(cc.port_index == 0);
		CHECK(cc.data[0] == 0xB1);
		CHECK(cc.data[1] == 74);
		CHECK(cc.data[2] == 100);
		CHECK(in[6].event.midi2.data[0] == 0x40914000);
		CHECK(in[6].event.midi2.data[1] == 0x12345678);
		CHECK(in[7].event.sysex.size == sysex.size());
		CHECK(in[7].sysex == sysex);
		CHECK(in[8].event.note.velocity == 0.5);
		CHECK(in[9].event.note.note_id == 5);
	}

	SECTION("the plugin's output events of every kind")
	{
		const plugin::EventList& out = runner.out;
		REQUIRE(out.size() == 9);
		CHECK(out[0].type == plugin::EventType::NoteEnd);
		CHECK(out[0].offset == 1);
		CHECK(out[0].noteId == 5);
		CHECK(out[0].channel == 1);
		CHECK(out[0].key == 60);
		CHECK(out[1].type == plugin::EventType::NoteExpression);
		CHECK(out[1].expression == plugin::expressionId(plugin::NoteExpression::Pressure));
		CHECK(out[1].value == 0.25);
		CHECK(out[2].type == plugin::EventType::ParamValue);
		CHECK(out[2].param == recorder::g_mode);
		CHECK(out[2].value == 2.0);
		CHECK(out[2].flags == plugin::Event::DontRecord);
		CHECK(out[2].noteId == -1);
		CHECK(out[3].type == plugin::EventType::ParamMod);
		CHECK(out[3].param == recorder::g_cutoff);
		CHECK(out[3].value == -0.5);
		CHECK(out[3].noteId == 5);
		CHECK(out[4].type == plugin::EventType::ParamGestureBegin);
		CHECK(out[4].param == recorder::g_mode);
		CHECK(out[5].type == plugin::EventType::ParamGestureEnd);
		CHECK(out[6].type == plugin::EventType::Midi);
		CHECK(out[6].flags == plugin::Event::Live);
		CHECK(out[6].data[0] == (0x90U | (64U << 8) | (100U << 16)));
		CHECK(out[7].type == plugin::EventType::Midi2);
		CHECK(out[7].data[3] == 4);
		CHECK(out[8].type == plugin::EventType::Sysex);
		CHECK(out[8].offset == 8);
		CHECK(std::vector<uint8_t>(out.bytes(out[8]), out.bytes(out[8]) + out[8].data[1]) ==
			std::vector<uint8_t>{0xF0, 0x01, 0xF7});
	}
	stop(*plugin);
}

TEST_CASE("a CLAP plugin gets every common expression in CLAP's range, for the notes it is for", "[integration]")
{
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());
	start(*plugin);
	Runner runner(*plugin);
	const auto expression = [](uint32_t offset, plugin::NoteExpression kind, double value)
	{
		plugin::Event event = noteEvent(plugin::EventType::NoteExpression, offset, 60, value);
		event.expression = plugin::expressionId(kind);
		return event;
	};
	struct Sent
	{
		plugin::NoteExpression kind;
		clap_note_expression id;
		double value;
		double received;
	};
	using Kind = plugin::NoteExpression;
	const std::vector<Sent> sent{{Kind::Volume, CLAP_NOTE_EXPRESSION_VOLUME, 2.0, 2.0},
		{Kind::Volume, CLAP_NOTE_EXPRESSION_VOLUME, 5.0, 4.0}, {Kind::Pan, CLAP_NOTE_EXPRESSION_PAN, 0.25, 0.25},
		{Kind::Pan, CLAP_NOTE_EXPRESSION_PAN, -1.0, 0.0}, {Kind::Tuning, CLAP_NOTE_EXPRESSION_TUNING, -7.5, -7.5},
		{Kind::Tuning, CLAP_NOTE_EXPRESSION_TUNING, 130.0, 120.0},
		{Kind::Vibrato, CLAP_NOTE_EXPRESSION_VIBRATO, 0.5, 0.5},
		{Kind::Expression, CLAP_NOTE_EXPRESSION_EXPRESSION, 0.6, 0.6},
		{Kind::Brightness, CLAP_NOTE_EXPRESSION_BRIGHTNESS, 0.7, 0.7},
		{Kind::Pressure, CLAP_NOTE_EXPRESSION_PRESSURE, 1.5, 1.0}};

	SECTION("values and order")
	{
		// All on the note's own frame: they stay behind the note-on, and ahead of the note-off on theirs.
		std::vector<plugin::Event> events{noteEvent(plugin::EventType::NoteOn, 3, 60, 1.0)};
		for (const Sent& each : sent)
			events.push_back(expression(3, each.kind, each.value));
		events.push_back(expression(3, Kind::Tuning, std::numeric_limits<double>::quiet_NaN())); // dropped
		plugin::Event own = expression(3, Kind::Volume, 0.5);
		own.expression = plugin::g_firstPluginExpression; // CLAP has no plugin's own expressions
		events.push_back(own);
		events.push_back(noteEvent(plugin::EventType::NoteOff, 9, 60, 0.0));
		events.push_back(expression(9, Kind::Pressure, 0.5)); // the note's release
		runner.prepare(std::vector<float>(32, 0.0f), events);
		runner.process();
		const std::scoped_lock lock(recorder::g_record.mutex);
		const std::vector<recorder::Recorded>& in = recorder::g_record.events;
		REQUIRE(in.size() == sent.size() + 3);
		CHECK(in[0].event.header.type == CLAP_EVENT_NOTE_ON);
		for (size_t i = 0; i < sent.size(); ++i)
		{
			INFO("expression " << i);
			const clap_event_note_expression_t& received = in[i + 1].event.expression;
			CHECK(received.header.type == CLAP_EVENT_NOTE_EXPRESSION);
			CHECK(received.header.size == sizeof(clap_event_note_expression_t));
			CHECK(received.header.time == 3);
			CHECK(received.expression_id == sent[i].id);
			CHECK(received.value == sent[i].received);
		}
		CHECK(in[in.size() - 2].event.header.type == CLAP_EVENT_NOTE_OFF);
		CHECK(in.back().event.header.type == CLAP_EVENT_NOTE_EXPRESSION);
		CHECK(in.back().event.header.time == 9);
	}
	SECTION("the note match, wildcards as wildcards")
	{
		std::vector<plugin::Event> events{expression(1, Kind::Pan, 0.5)}; // by port, channel and key
		plugin::Event byId = expression(2, Kind::Pan, 0.5);
		byId.noteId = 9;
		byId.port = byId.channel = byId.key = -1;
		events.push_back(byId);
		plugin::Event everyNote = byId;
		everyNote.offset = 3;
		everyNote.noteId = -1;
		events.push_back(everyNote);
		runner.prepare(std::vector<float>(32, 0.0f), events);
		runner.process();
		const std::scoped_lock lock(recorder::g_record.mutex);
		const std::vector<recorder::Recorded>& in = recorder::g_record.events;
		REQUIRE(in.size() == 3);
		const auto match = [](const recorder::Recorded& received)
		{
			const clap_event_note_expression_t& event = received.event.expression;
			return std::array<int, 4>{event.note_id, event.port_index, event.channel, event.key};
		};
		CHECK(match(in[0]) == std::array<int, 4>{-1, 0, 0, 60});
		CHECK(match(in[1]) == std::array<int, 4>{9, -1, -1, -1});
		CHECK(match(in[2]) == std::array<int, 4>{-1, -1, -1, -1});
	}
	stop(*plugin);
}

TEST_CASE("a CLAP plugin's own expressions and MIDI 2.0 per-note packets come back as expressions", "[integration]")
{
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());
	start(*plugin);
	const auto expression = [](clap_note_expression id, double value)
	{
		recorder::AnyEvent event{};
		event.expression = {{sizeof(clap_event_note_expression_t), 2, CLAP_CORE_EVENT_SPACE_ID,
								CLAP_EVENT_NOTE_EXPRESSION, CLAP_EVENT_IS_LIVE},
			id, 5, 0, 1, 60, value};
		return event;
	};
	const auto packet = [](uint32_t word0, uint32_t word1)
	{
		recorder::AnyEvent event{};
		event.midi2 = {
			{sizeof(clap_event_midi2_t), 4, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI2, 0}, 0, {word0, word1, 0, 0}};
		return event;
	};
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		recorder::g_record.outputs = {expression(CLAP_NOTE_EXPRESSION_TUNING, 2.5),
			expression(CLAP_NOTE_EXPRESSION_VOLUME, 9.0),
			expression(CLAP_NOTE_EXPRESSION_PAN, std::numeric_limits<double>::quiet_NaN()), expression(7, 0.5),
			packet(0x40623C00, 0xC0000000), packet(0x40023C07, 0xFFFFFFFF), packet(0x40123C07, 1),
			packet(0x40A23C00, 1)};
	}
	Runner runner(*plugin);
	runner.prepare(std::vector<float>(32, 0.0f));
	runner.process();
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.taken == std::vector<bool>{true, true, false, false, true, true, true, true});
		recorder::g_record.outputs.clear();
	}
	const plugin::EventList& out = runner.out;
	REQUIRE(out.size() == 6);
	const auto check = [&out](size_t index, plugin::NoteExpression kind, double value)
	{
		INFO("event " << index);
		CHECK(out[index].type == plugin::EventType::NoteExpression);
		CHECK(out[index].expression == plugin::expressionId(kind));
		CHECK(out[index].value == value);
	};
	check(0, plugin::NoteExpression::Tuning, 2.5);
	CHECK(out[0].offset == 2);
	CHECK(out[0].flags == plugin::Event::Live);
	CHECK(out[0].noteId == 5);
	CHECK(out[0].channel == 1);
	CHECK(out[0].key == 60);
	check(1, plugin::NoteExpression::Volume, 4.0);
	check(2, plugin::NoteExpression::Tuning, 24.0);
	CHECK(out[2].offset == 4);
	CHECK(out[2].noteId == -1);
	CHECK(out[2].channel == 2);
	CHECK(out[2].key == 60);
	check(3, plugin::NoteExpression::Volume, 1.0);
	// An assignable per-note controller has no expression, and poly pressure is a message the engine knows.
	CHECK(out[4].type == plugin::EventType::Midi2);
	CHECK(out[5].type == plugin::EventType::Midi2);
	stop(*plugin);
}

TEST_CASE("a note's MIDI 2.0 attribute reaches a CLAP plugin as a MIDI 2.0 note-on", "[integration]")
{
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());
	start(*plugin);
	Runner runner(*plugin);
	plugin::Event on = noteEvent(plugin::EventType::NoteOn, 12, 60, 1.0);
	on.channel = 2;
	on.data[0] = plugin::packNoteAttribute(0x11, 0xA000);
	runner.prepare(std::vector<float>(32, 0.0f), {on});
	CHECK(runner.process() == plugin::ProcessStatus::Tail);
	const std::scoped_lock lock(recorder::g_record.mutex);
	const std::vector<recorder::Recorded>& in = recorder::g_record.events;
	REQUIRE(in.size() == 1);
	CHECK(in[0].event.header.type == CLAP_EVENT_MIDI2);
	CHECK(in[0].event.header.time == 12);
	CHECK(in[0].event.midi2.data[0] == (0x40000000U | (0x92U << 16) | (60U << 8) | 0x11U));
	CHECK(in[0].event.midi2.data[1] == ((65535U << 16) | 0xA000U));
	stop(*plugin);
}

namespace
{
	// The recorder with other note input dialects, started, for one test.
	class DialectRecorder
	{
	public:
		explicit DialectRecorder(uint32_t dialects)
		{
			recorder::g_inputDialects = dialects;
			plugin = factory->create("clap:org.gnubase.test.recorder", host);
			REQUIRE(plugin->init());
			start(*plugin);
		}
		~DialectRecorder()
		{
			stop(*plugin);
			recorder::g_inputDialects = recorder::g_allInputDialects;
		}
		DialectRecorder(const DialectRecorder&) = delete;
		DialectRecorder& operator=(const DialectRecorder&) = delete;
		DialectRecorder(DialectRecorder&&) = delete;
		DialectRecorder& operator=(DialectRecorder&&) = delete;

		const std::unique_ptr<plugin::Factory> factory =
			pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
		RecordingHost host;
		std::unique_ptr<plugin::Plugin> plugin;
	};
}

TEST_CASE("a CLAP plugin that takes no notes gets them in a MIDI dialect it takes", "[integration]")
{
	plugin::Event on = noteEvent(plugin::EventType::NoteOn, 3, 60, 1.0);
	on.noteId = 5;
	on.channel = 1;
	plugin::Event pressure = on;
	pressure.offset = 4;
	pressure.type = plugin::EventType::NoteExpression;
	pressure.expression = plugin::expressionId(plugin::NoteExpression::Pressure);
	const plugin::Event cutoff = paramEvent(5, recorder::g_cutoff, 500.0);
	plugin::Event off = noteEvent(plugin::EventType::NoteOff, 6, -1, 0.0);
	off.noteId = 5;
	off.channel = -1;
	const auto midiBytes = [](const recorder::Recorded& recorded)
	{
		CHECK(recorded.event.header.type == CLAP_EVENT_MIDI);
		CHECK(recorded.event.header.size == sizeof(clap_event_midi_t));
		CHECK(recorded.event.midi.port_index == 0);
		const uint8_t* data = recorded.event.midi.data;
		return std::vector<int>{data[0], data[1], data[2]};
	};

	SECTION("MIDI 1.0, with parameters and system exclusive messages in their places")
	{
		DialectRecorder recorder(CLAP_NOTE_DIALECT_MIDI);
		Runner runner(*recorder.plugin);
		runner.prepare(std::vector<float>(32, 0.0f), {on, pressure, cutoff, off});
		const std::vector<uint8_t> sysex = {0xF0, 0x7D, 0xF7};
		REQUIRE(runner.in.pushSysex(7, 0, sysex.data(), static_cast<uint32_t>(sysex.size())));
		runner.process();
		const std::scoped_lock lock(recorder::g_record.mutex);
		const std::vector<recorder::Recorded>& in = recorder::g_record.events;
		REQUIRE(in.size() == 5);
		CHECK(midiBytes(in[0]) == std::vector<int>{0x91, 60, 127});
		CHECK(in[0].event.header.time == 3);
		CHECK(midiBytes(in[1]) == std::vector<int>{0xA1, 60, 127});
		CHECK(in[2].event.header.type == CLAP_EVENT_PARAM_VALUE);
		CHECK(midiBytes(in[3]) == std::vector<int>{0x81, 60, 0});
		CHECK(in[3].event.header.time == 6);
		CHECK(in[4].sysex == sysex);
	}
	SECTION("MPE, set up again after a reset")
	{
		DialectRecorder recorder(CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE);
		Runner runner(*recorder.plugin);
		for (int i = 0; i < 2; ++i)
		{
			runner.prepare(std::vector<float>(32, 0.0f), {on, pressure});
			runner.process();
			const std::scoped_lock lock(recorder::g_record.mutex);
			const std::vector<recorder::Recorded>& in = recorder::g_record.events;
			REQUIRE(in.size() == 8);
			CHECK(midiBytes(in[2]) == std::vector<int>{0xB0, 6, 15});
			CHECK(midiBytes(in[6]) == std::vector<int>{0x91, 60, 127});
			CHECK(midiBytes(in[7]) == std::vector<int>{0xD1, 127, 0});
			(*recorder.plugin).reset();
		}
	}
	SECTION("MIDI 2.0")
	{
		DialectRecorder recorder(CLAP_NOTE_DIALECT_MIDI2);
		Runner runner(*recorder.plugin);
		runner.prepare(std::vector<float>(32, 0.0f), {on, off});
		runner.process();
		const std::scoped_lock lock(recorder::g_record.mutex);
		const std::vector<recorder::Recorded>& in = recorder::g_record.events;
		REQUIRE(in.size() == 4);
		CHECK(in[0].event.header.type == CLAP_EVENT_MIDI2);
		CHECK(in[0].event.midi2.data[0] == 0x40210007); // the bend range
		CHECK(in[1].event.midi2.data[0] == 0x40F13C03); // the key's reset
		CHECK(in[2].event.midi2.data[0] == 0x40913C00);
		CHECK(in[2].event.midi2.data[1] == 0xFFFF0000);
		CHECK(in[3].event.midi2.data[0] == 0x40813C00);
	}
}

TEST_CASE("a CLAP plugin that takes MPE gets every note's end in a block full of events", "[integration]")
{
	DialectRecorder recorder(CLAP_NOTE_DIALECT_MIDI_MPE);
	Runner runner(*recorder.plugin);
	runner.in = plugin::EventList(plugin::remote::g_maxEvents, 0, 0);
	std::vector<plugin::Event> events;
	for (size_t i = 0; i + 1 < plugin::remote::g_maxEvents; ++i)
		events.push_back(noteEvent(plugin::EventType::NoteOn, 0, static_cast<int16_t>(i % 128), 1.0));
	events.push_back(noteEvent(plugin::EventType::NoteOff, 1, -1, 0.0));
	events.back().channel = -1;
	runner.prepare(std::vector<float>(32, 0.0f), events);
	runner.process();
	const std::scoped_lock lock(recorder::g_record.mutex);
	std::vector<bool> sounding(size_t{16} * 128);
	size_t starts = 0;
	for (const recorder::Recorded& recorded : recorder::g_record.events)
	{
		const uint8_t* data = recorded.event.midi.data;
		const size_t note = (size_t{data[0] & 0x0FU} * 128) + data[1];
		if ((data[0] & 0xF0) == 0x90)
		{
			sounding[note] = true;
			++starts;
		}
		else if ((data[0] & 0xF0) == 0x80)
		{
			sounding[note] = false;
		}
	}
	CHECK(starts > 1000);
	CHECK(std::count(sounding.begin(), sounding.end(), true) == 0);
}

TEST_CASE("a CLAP plugin's log messages go to the host process's log", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "plugin.log";
	{
		const logging::Session session(file);
		const std::unique_ptr<plugin::Factory> factory =
			pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
		RecordingHost host;
		const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
		REQUIRE(plugin->init());
		const auto* log = recorder::hostExtension<clap_host_log_t>(CLAP_EXT_LOG);
		REQUIRE(log != nullptr);
		log->log(recorder::g_host, CLAP_LOG_INFO, "loaded {} samples"); // braces are the plugin's text
		log->log(recorder::g_host, CLAP_LOG_HOST_MISBEHAVING, "wrong thread");
		log->log(recorder::g_host, CLAP_LOG_ERROR, nullptr);
		const rt::ScopedRealtimeContext realtime;
		log->log(recorder::g_host, CLAP_LOG_WARNING, "from the audio thread");
	}
	const std::string text = test::readText(file);
	CHECK_THAT(text, Catch::Matchers::ContainsSubstring("info    Recorder: loaded {} samples"));
	CHECK_THAT(text, Catch::Matchers::ContainsSubstring("error   Recorder: the host misbehaves: wrong thread"));
	CHECK_THAT(text, Catch::Matchers::ContainsSubstring("warning Recorder: from the audio thread"));
}

TEST_CASE("a CLAP plugin's parameter flush takes values and modulation on the thread CLAP gives it", "[integration]")
{
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());
	plugin::EventList in(8);
	plugin::EventList out(8);
	REQUIRE(in.push(paramEvent(0, recorder::g_cutoff, 500.0)));
	REQUIRE(in.push(noteEvent(plugin::EventType::NoteOn, 0, 60, 1.0))); // not for a flush
	plugin::Event mod = paramEvent(0, recorder::g_cutoff, 0.5);
	mod.type = plugin::EventType::ParamMod;
	REQUIRE(in.push(mod));
	ext<plugin::Params>(*plugin).flushParams(in, out);
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.mainInFlush);
		CHECK(!recorder::g_record.audioInFlush);
		REQUIRE(recorder::g_record.events.size() == 2);
		CHECK(recorder::g_record.events[0].event.value.value == 500.0);
		CHECK(recorder::g_record.events[0].event.value.cookie == &recorder::g_cookie);
		CHECK(recorder::g_record.events[1].event.header.type == CLAP_EVENT_PARAM_MOD);
	}
	REQUIRE(out.size() == 1);
	CHECK(out[0].param == recorder::g_mode);
	CHECK(out[0].value == 1.0);

	// CLAP: while the plugin is active, a flush is an audio-thread call, also when the host makes it on its main thread
	// because the plugin doesn't process.
	REQUIRE(plugin->activate(g_sampleRate, 1, g_maxFrames));
	out.clear();
	ext<plugin::Params>(*plugin).flushParams(in, out);
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(recorder::g_record.audioInFlush);
	}
	REQUIRE(plugin->startProcessing());

	// While the plugin processes, flushes come on the audio thread.
	out.clear();
	std::thread audio([&] { ext<plugin::Params>(*plugin).flushParams(in, out); });
	audio.join();
	{
		const std::scoped_lock lock(recorder::g_record.mutex);
		CHECK(!recorder::g_record.mainInFlush);
		CHECK(recorder::g_record.audioInFlush);
	}
	stop(*plugin);
}

TEST_CASE("what a CLAP plugin asks of its host on the audio thread reaches the host, on the main thread where CLAP "
		  "requires it",
	"[integration]")
{
	const std::unique_ptr<plugin::Factory> factory = pluginhost::makeClapFactory(recorder::g_entry, "recorder.clap");
	RecordingHost host;
	const std::unique_ptr<plugin::Plugin> plugin = factory->create("clap:org.gnubase.test.recorder", host);
	REQUIRE(plugin->init());
	start(*plugin);
	const int tailChanges = host.tailChanges; // from the activation
	Runner runner(*plugin);
	runner.prepare(std::vector<float>(16, 0.0f));
	recorder::g_record.requestFromAudio = true;
	recorder::g_record.mainThreadCalls = 0;
	std::thread audio([&] { runner.process(); });
	audio.join();
	recorder::g_record.requestFromAudio = false;

	// What CLAP allows on any thread is passed on at once.
	CHECK(host.restarts == 1);
	CHECK(host.processRequests == 1);
	CHECK(host.flushRequests == 1);
	CHECK(host.callbacks >= 1);
	// The rest waits for the main thread.
	CHECK(host.rescans == 0);
	CHECK(host.latencyChanges == 0);
	CHECK(host.tailChanges == tailChanges);
	CHECK(host.dirty == 0);
	CHECK(host.voiceChanges == 0);
	CHECK(host.noteNameChanges == 0);
	CHECK(host.audioPortRescans == 0);
	CHECK(host.notePortRescans == 0);
	CHECK(host.guiResizeRequests == 0);
	CHECK(host.guiShowRequests == 0);
	CHECK(host.guiHideRequests == 0);
	CHECK(host.guiClosedCalls == 0);
	plugin->onMainThread();
	CHECK(host.rescans == plugin::HostParams::Values);
	CHECK(host.latencyChanges == 1);
	CHECK(host.tailChanges == tailChanges + 1);
	CHECK(host.dirty == 1);
	CHECK(host.voiceChanges == 1);
	CHECK(host.noteNameChanges == 1);
	CHECK(host.audioPortRescans == 1);
	CHECK(host.notePortRescans == plugin::HostNotePorts::Names);
	CHECK(host.guiResizeRequests == 1);
	CHECK(host.guiResizeWidth == 300);
	CHECK(host.guiResizeHeight == 200);
	CHECK(host.guiShowRequests == 1);
	CHECK(host.guiHideRequests == 1);
	CHECK(host.guiClosedCalls == 1);
	CHECK(host.guiClosedDestroyed);
	CHECK(recorder::g_record.mainThreadCalls == 1); // the plugin asked for its callback
	plugin->onMainThread();
	CHECK(recorder::g_record.mainThreadCalls == 1); // and only then
	CHECK(host.latencyChanges == 1);
	CHECK(host.voiceChanges == 1);
	CHECK(host.guiResizeRequests == 1); // a later pass has no resize of its own
	CHECK(host.guiClosedCalls == 1);

	// On the main thread, nothing waits.
	recorder::askHost();
	CHECK(host.latencyChanges == 2);
	CHECK(host.dirty == 2);
	CHECK(host.voiceChanges == 2);
	CHECK(host.noteNameChanges == 2);
	CHECK(host.audioPortRescans == 2);
	CHECK(host.guiResizeRequests == 2);
	CHECK(host.guiShowRequests == 2);
	CHECK(host.guiHideRequests == 2);
	CHECK(host.guiClosedCalls == 2);
	stop(*plugin);
}
