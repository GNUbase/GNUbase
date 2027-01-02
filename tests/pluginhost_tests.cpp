// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/graph/graph.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/plugins/pluginslot.h"
#include "engine/plugins/slotinstances.h"
#include "engine/processors/builtinplugin.h"
#include "ipc/connection.h"
#include "platform/process.h"
#include "platform/rt/workerpool.h"
#include "plugin/checkedplugin.h"
#include "plugin/extensions.h"
#include "plugin/remote/hostconnection.h"
#include "plugin/remote/protocol.h"
#include "plugin/remote/proxy.h"
#include "plugin/remote/stub.h"
#include "pluginhost/formats.h"
#include "pluginhost/keyusages.h"
#include "pluginhost/testformat.h"
#include "testutils/heldjob.h"
#include "testutils/stopandjoin.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#ifndef _WIN32
#include <unistd.h>
#endif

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
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

// CMake passes the tests' host's full path (tests/pluginhost); the fallback only serves tools that compile this file on
// its own.
#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using namespace gnubase;
using namespace gnubase::engine;
using namespace std::chrono_literals;

namespace
{
	constexpr double g_sampleRate = 48000.0;
	constexpr uint32_t g_maxFrames = 256;

	// Parameter ids of the test plugins (tests/plugins/README.md).
	constexpr uint32_t g_gain = 1;            // test:gain, dB
	constexpr uint32_t g_crash = 1;           // test:crash, 0 or 1
	constexpr uint32_t g_hang = 1;            // test:hang, 0 or 1
	constexpr uint32_t g_latency = 1;         // test:latency, samples
	constexpr uint32_t g_seed = 1;            // test:stateblob
	constexpr uint32_t g_stateSize = 2;       // test:stateblob, bytes
	constexpr uint32_t g_stall = 1;           // test:stall, ms
	constexpr uint32_t g_value = 2;           // test:stall
	constexpr uint32_t g_flood = 2;           // test:flood, 0 or 1; its parameter 1 is test:stall's
	constexpr uint32_t g_rescan = 4;          // test:stall
	constexpr uint32_t g_resets = 3;          // test:stall
	constexpr uint32_t g_offline = 5;         // test:stall, 0 or 1
	constexpr uint32_t g_notePorts = 6;       // test:stall, HostNotePorts::Rescan flags to ask for
	constexpr uint32_t g_notePortName = 7;    // test:stall, 1 renames the note port to "Notes B"
	constexpr uint32_t g_voiceCount = 8;      // test:stall, the voices its Voices extension reports
	constexpr uint32_t g_trackChannels = 9;   // test:stall, set by its TrackInfoListener to the track's channels
	constexpr uint32_t g_sidechain = 10;      // test:stall, 1 while its side-chain is active
	constexpr uint32_t g_lowLatency = 11;     // test:stall, 1 while its low-latency mode is on
	constexpr uint32_t g_portMask = 12;       // side-chain probe, 1 if the last block marked the stereo port constant
	constexpr uint32_t g_refusePort = 13;     // side-chain probe, 1 to refuse the next port switch
	constexpr uint32_t g_editorRequest = 1;   // test:editor: 1 resize, 2 show, 3 hide, 4 closed, 5 key
	constexpr uint32_t g_editorWidth = 2;     // test:editor, the width a resize asks for
	constexpr uint32_t g_editorHeight = 3;    // test:editor, the height a resize asks for
	constexpr uint32_t g_editorDestroyed = 4; // test:editor, whether closed says the plugin destroyed its editor
	constexpr uint32_t g_editorScancode = 5;  // test:editor, the scancode a key request sends
	constexpr uint32_t g_editorCharacter = 6; // test:editor, its character
	constexpr uint32_t g_editorModifiers = 7; // test:editor, its modifiers
	constexpr uint32_t g_editorKeyFlags = 8;  // test:editor, 1 for a key release, 2 for a repeat
	constexpr uint32_t g_editorScale = 10;    // 1: its size follows its scale

	plugins::HostManager::Options testOptions()
	{
		plugins::HostManager::Options options;
		options.executable = GNUBASE_PLUGINHOST;
		return options;
	}

	// For tests of what reaches a plugin, not of deadlines: a real-time block waits as long as an offline one, so a
	// host process that a loaded machine doesn't run for a few milliseconds is never late (#950).
	plugins::HostManager::Options patientOptions()
	{
		plugins::HostManager::Options options = testOptions();
		options.deadlines.realtimeMinimum = options.deadlines.offline;
		options.deadlines.realtimeMaximum = options.deadlines.offline;
		return options;
	}

	plugins::PluginRef gain(const std::string& vendor = "GNUbase")
	{
		return {"test:gain", "", vendor};
	}

	// What an in-process plugin gets as its host.
	class LocalHost final : public plugin::Host, public plugin::HostTrackInfo, public plugin::HostVoices
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override
		{
			return plugin::provide<plugin::HostTrackInfo, plugin::HostVoices>(this, id);
		}
		bool trackInfo(plugin::TrackInfo& info) const override
		{
			if (!hasTrackInfo)
				return false;
			info = track;
			return true;
		}
		void voiceInfoChanged() override { ++voiceChanges; }

		plugin::TrackInfo track;
		bool hasTrackInfo = false;
		int voiceChanges = 0;
	};

	// The engine's side of what a remote plugin asks for: counts the calls.
	class EngineHost final : public plugin::Host,
							 public plugin::HostLatency,
							 public plugin::HostParams,
							 public plugin::HostNotePorts,
							 public plugin::HostAudioPorts,
							 public plugin::HostVoices,
							 public plugin::HostTrackInfo
	{
	public:
		void requestRestart() override { ++restarts; }
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override
		{
			return plugin::provide<plugin::HostLatency, plugin::HostParams, plugin::HostNotePorts,
				plugin::HostAudioPorts, plugin::HostVoices, plugin::HostTrackInfo>(this, id);
		}
		void latencyChanged() override { ++latencyChanges; }
		void rescanParams(uint32_t what) override
		{
			paramRescans.fetch_or(what, std::memory_order_relaxed);
			if ((what & plugin::HostParams::Values) != 0)
				++valueRescans;
		}
		void requestParamFlush() override { ++flushRequests; }
		void rescanNotePorts(uint32_t what) override
		{
			notePortRescans.fetch_or(what);
			if (onNotePortRescan)
				onNotePortRescan();
		}
		void rescanAudioPorts() override { ++audioPortRescans; }
		void voiceInfoChanged() override { ++voiceChanges; }
		bool trackInfo(plugin::TrackInfo& info) const override
		{
			if (!hasTrackInfo)
				return false;
			info = track;
			return true;
		}

		std::atomic<int> restarts{0};
		std::atomic<int> latencyChanges{0};
		std::atomic<int> valueRescans{0};
		std::atomic<int> flushRequests{0};
		std::atomic<uint32_t> paramRescans{0};
		std::atomic<uint32_t> notePortRescans{0};
		std::function<void()> onNotePortRescan; // [job thread]
		std::atomic<int> audioPortRescans{0};
		std::atomic<int> voiceChanges{0};
		plugin::TrackInfo track;
		bool hasTrackInfo = false;
	};

	// An engine side whose track info query takes until `released`: the plugin's track info change, which makes that
	// query, holds the plugin's calls until then, a slow call that ends when the test says so.
	class HeldTrackInfoHost final : public plugin::Host, public plugin::HostTrackInfo
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override { return plugin::provide<plugin::HostTrackInfo>(this, id); }
		bool trackInfo(plugin::TrackInfo& info) const override
		{
			if (!armed.load())
				return false;
			held = true;
			while (!released)
				std::this_thread::sleep_for(1ms);
			info = plugin::TrackInfo{};
			return true;
		}

		// Releases the host when it goes out of scope.
		class Release
		{
		public:
			explicit Release(HeldTrackInfoHost& host) noexcept : m_host(host) {}
			~Release() { m_host.released = true; }
			Release(const Release&) = delete;
			Release& operator=(const Release&) = delete;
			Release(Release&&) = delete;
			Release& operator=(Release&&) = delete;

		private:
			HeldTrackInfoHost& m_host;
		};

		std::atomic<bool> armed{false};
		mutable std::atomic<bool> held{false};
		std::atomic<bool> released{false};
	};

	std::unique_ptr<plugin::Plugin> localPlugin(const std::string& id, plugin::Host& host)
	{
		std::unique_ptr<plugin::Plugin> local = testformat::createTestPlugin(id, host);
		REQUIRE(local);
		REQUIRE(local->init());
		return local;
	}

	// An input bus, a plugin slot and an output bus, in a compiled graph.
	class SlotGraph
	{
	public:
		explicit SlotGraph(
			std::unique_ptr<plugin::Plugin> plugin, plugin::ProcessMode mode = plugin::ProcessMode::Offline)
			: SlotGraph(std::make_shared<plugins::PluginSlot>(std::move(plugin)), mode)
		{
		}
		SlotGraph(std::shared_ptr<plugins::PluginSlot> slot, plugin::ProcessMode mode) : m_slot(std::move(slot))
		{
			m_slot->setProcessMode(mode);
			graph::GraphDesc desc;
			desc.nodes = {{graph::NodeKind::InputBus, 1, engine::ChannelFormat::Stereo, nullptr},
				{graph::NodeKind::PluginSlot, 2, engine::ChannelFormat::Stereo, m_slot},
				{graph::NodeKind::OutputBus, 3, engine::ChannelFormat::Stereo, nullptr}};
			desc.audio = {{0, 1}, {1, 2}};
			m_graph = std::make_unique<graph::CompiledGraph>(desc, g_sampleRate, g_maxFrames);
		}

		plugins::PluginSlot& slot() const { return *m_slot; }

		// Processes a block of `input` (both channels: input and its negative) with the parameter changes, and
		// returns the output's channels one after the other.
		std::vector<float> render(const std::vector<float>& input, const std::vector<graph::ProcessEvent>& events = {})
		{
			const auto frames = static_cast<uint32_t>(input.size());
			float* const* in = m_graph->audio(0);
			for (uint32_t i = 0; i < frames; ++i)
			{
				in[0][i] = input[i];
				in[1][i] = -input[i] * 0.5f;
			}
			for (const graph::ProcessEvent& event : events)
				m_graph->events(1).add(event);
			m_graph->process(frames);
			float* const* out = m_graph->audio(2);
			std::vector<float> output(out[0], out[0] + frames);
			output.insert(output.end(), out[1], out[1] + frames);
			return output;
		}

	private:
		std::shared_ptr<plugins::PluginSlot> m_slot;
		std::unique_ptr<graph::CompiledGraph> m_graph;
	};

	// A graph with a side-chain (#74): the main input runs through a latency plugin, whose output is the side-chain
	// plugin's main input; the side-chain source reaches the side-chain plugin's first side-chain input directly. The
	// graph must delay the side-chain source by the latency, so that both inputs line up.
	class SideChainGraph
	{
	public:
		SideChainGraph(std::unique_ptr<plugin::Plugin> latency, std::unique_ptr<plugin::Plugin> sidechain)
			: m_latency(std::make_shared<plugins::PluginSlot>(std::move(latency))),
			  m_sidechain(std::make_shared<plugins::PluginSlot>(std::move(sidechain)))
		{
			m_latency->setProcessMode(plugin::ProcessMode::Offline);
			m_sidechain->setProcessMode(plugin::ProcessMode::Offline);
			graph::GraphDesc desc;
			desc.nodes = {{graph::NodeKind::InputBus, 1, engine::ChannelFormat::Stereo, nullptr},
				{graph::NodeKind::InputBus, 2, engine::ChannelFormat::Stereo, nullptr},
				{graph::NodeKind::PluginSlot, 3, engine::ChannelFormat::Stereo, m_latency},
				{graph::NodeKind::PluginSlot, 4, engine::ChannelFormat::Stereo, m_sidechain},
				{graph::NodeKind::OutputBus, 5, engine::ChannelFormat::Stereo, nullptr}};
			// The last connection is the side-chain source into the side-chain plugin's first side-chain input.
			desc.audio = {{0, 2}, {2, 3}, {1, 3, 0}, {3, 4}};
			// Silent roots make the graph wide enough for eight workers to take part, as an engine setting of eight
			// threads would.
			for (int node = 0; node < 8; ++node)
			{
				desc.nodes.push_back({graph::NodeKind::InputBus, static_cast<ObjectId>(6 + node),
					engine::ChannelFormat::Stereo, nullptr});
				desc.audio.push_back({5 + node, 4});
			}
			m_graph = std::make_unique<graph::CompiledGraph>(desc, g_sampleRate, g_maxFrames);
		}

		uint32_t latency() const { return m_latency->latency(); }

		// Processes `main` and `sidechain` in one block and returns the output's first channel.
		std::vector<float> render(
			const std::vector<float>& main, const std::vector<float>& sidechain, rt::WorkerPool* workers = nullptr)
		{
			const auto frames = static_cast<uint32_t>(main.size());
			for (const int node : {0, 1})
			{
				const std::vector<float>& input = node == 0 ? main : sidechain;
				float* const* audio = m_graph->audio(node);
				for (uint32_t i = 0; i < frames; ++i)
				{
					audio[0][i] = input[i];
					audio[1][i] = input[i] * 0.5f;
				}
			}
			m_graph->process(frames, {}, workers);
			float* const* out = m_graph->audio(4);
			return {out[0], out[0] + frames};
		}

	private:
		std::shared_ptr<plugins::PluginSlot> m_latency;
		std::shared_ptr<plugins::PluginSlot> m_sidechain;
		std::unique_ptr<graph::CompiledGraph> m_graph;
	};

	graph::ProcessEvent parameter(uint32_t offset, uint32_t id, double value)
	{
		graph::ProcessEvent event;
		event.offset = offset;
		event.type = graph::ProcessEvent::Type::Parameter;
		event.parameter = id;
		event.parameterValue = value;
		return event;
	}

	plugin::Event paramEvent(uint32_t id, double value)
	{
		plugin::Event event;
		event.type = plugin::EventType::ParamValue;
		event.param = id;
		event.value = value;
		return event;
	}

	// Sets parameters through flushParams.
	void flush(plugin::Plugin& plugin, const std::vector<plugin::Event>& events)
	{
		plugin::EventList in(events.size() + 1);
		for (const plugin::Event& event : events)
			in.push(event);
		plugin::EventList out(16);
		plugin::extension<plugin::Params>(plugin)->flushParams(in, out);
	}

	// Deterministic noise.
	class Noise
	{
	public:
		uint32_t next() { return m_state = (m_state * 1664525U) + 1013904223U; }
		float sample() { return (static_cast<float>(next() >> 8) / 8388608.0f) - 1.0f; }
		std::vector<float> block(uint32_t frames)
		{
			std::vector<float> samples(frames);
			for (float& sample : samples)
				sample = this->sample();
			return samples;
		}

	private:
		uint32_t m_state = 12345;
	};

	bool silent(const std::vector<float>& samples)
	{
		return std::all_of(samples.begin(), samples.end(), [](float sample) { return sample == 0.0f; });
	}

	std::unique_ptr<plugin::remote::RemotePlugin> createRemote(
		plugins::HostManager& manager, const plugins::PluginRef& ref = gain())
	{
		std::unique_ptr<plugin::remote::RemotePlugin> remote = manager.create(ref);
		REQUIRE(remote->init());
		return remote;
	}

	std::vector<uint8_t> stateOf(plugin::Plugin& plugin)
	{
		std::vector<uint8_t> state;
		REQUIRE(plugin::extension<plugin::State>(plugin)->saveState(state, plugin::StateContext::Project));
		return state;
	}

	double valueOf(plugin::Plugin& plugin, uint32_t param)
	{
		double value = std::numeric_limits<double>::quiet_NaN();
		CHECK(plugin::extension<plugin::Params>(plugin)->paramValue(param, value));
		return value;
	}

	std::unique_ptr<plugin::Plugin> pluginFromState(
		const std::string& id, LocalHost& host, const std::vector<uint8_t>& state)
	{
		std::unique_ptr<plugin::Plugin> local = testformat::createTestPlugin(id, host);
		REQUIRE(local);
		REQUIRE(local->init());
		REQUIRE(plugin::extension<plugin::State>(*local)->loadState(
			state.data(), state.size(), plugin::StateContext::Project));
		return local;
	}

	// A parameter's value in the plugin's state, as its host saved it.
	double savedValue(plugin::Plugin& plugin, const std::string& id, uint32_t param)
	{
		LocalHost host;
		return valueOf(*pluginFromState(id, host, stateOf(plugin)), param);
	}

	// Waits until the condition holds, for up to `timeout`.
	template <typename Condition>
	bool eventually(Condition condition, std::chrono::milliseconds timeout = test::g_waitTimeout)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (!condition())
		{
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(5ms);
		}
		return true;
	}

	// The plugin.failed events for `instances`, by instance, once all arrived. Events for others are dropped.
	std::map<uint64_t, Json> waitForFailures(Client& client, std::set<uint64_t> instances)
	{
		std::map<uint64_t, Json> failures;
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		while (!instances.empty() && std::chrono::steady_clock::now() < deadline)
		{
			const std::optional<Message> message = client.wait(100ms);
			const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
			if (event == nullptr || event->name != "plugin.failed")
				continue;
			const uint64_t instance = event->data.at("instance").get<uint64_t>();
			if (instances.erase(instance) != 0)
				failures[instance] = event->data;
		}
		return failures;
	}

	// Renders `input` until the remote graph answers in time with the reference's output.
	// A remote plugin's first blocks carry one-time costs, such as its host's start, its activation and the first
	// touches of shared memory, which a loaded machine can make miss a tight deadline: tests of deadlines settle the
	// plugin with this before their first real check.
	bool inTime(SlotGraph& remote, SlotGraph& reference, const std::vector<float>& input)
	{
		return eventually(
			[&]
			{
				std::this_thread::sleep_for(5ms);
				return remote.render(input) == reference.render(input);
			});
	}

	// A raw block to a plugin instance's audio connection, as the proxy sends it, and the status of its answer.
	struct RawBlock
	{
		uint32_t frames = 0;
		uint32_t flags = 0;
		uint32_t transportCount = 0;          // what ProcessInfo says
		std::vector<uint32_t> segmentOffsets; // the transport segments sent
		std::vector<plugin::Event> events;
	};

	// Sends a raw block without waiting for its answer. The host answers a block before it hands the block's slot
	// back, so the slot of a block whose answer is in can still be taken for a moment: wait for a free one.
	void sendRaw(ipc::Connection& audio, uint64_t sequence, const RawBlock& raw)
	{
		ipc::AudioBlock block;
		const auto deadline = std::chrono::steady_clock::now() + 5s;
		while (!audio.beginBlock(block) && std::chrono::steady_clock::now() < deadline)
			std::this_thread::yield();
		REQUIRE(audio.beginBlock(block));
		plugin::remote::ProcessInfo info;
		info.flags = raw.flags;
		info.transportCount = static_cast<uint16_t>(raw.transportCount);
		const auto version = plugin::remote::g_messageVersion;
		REQUIRE(audio.sendEvent(
			static_cast<uint16_t>(plugin::remote::AudioMessage::ProcessInfo), version, &info, sizeof(info)));
		for (const uint32_t offset : raw.segmentOffsets)
		{
			plugin::TransportSegment segment;
			segment.offset = offset;
			REQUIRE(audio.sendEvent(
				static_cast<uint16_t>(plugin::remote::AudioMessage::Transport), version, &segment, sizeof(segment)));
		}
		for (const plugin::Event& event : raw.events)
			REQUIRE(audio.sendEvent(
				static_cast<uint16_t>(plugin::remote::AudioMessage::Event), version, &event, sizeof(event)));
		block.sequence = sequence;
		block.frames = raw.frames;
		block.channels = raw.frames > 0 ? 2 : 0;
		block.eventCount = static_cast<uint32_t>(1 + raw.segmentOffsets.size() + raw.events.size());
		audio.sendBlock(block);
	}

	// The status of the answer to a raw block, dropping the late answers before it.
	std::optional<plugin::ProcessStatus> answerRaw(ipc::Connection& audio, uint64_t sequence)
	{
		if (audio.waitForAnswer(sequence, 5s) != ipc::WaitResult::Ready)
			return std::nullopt;
		ipc::AudioBlock answer;
		REQUIRE(audio.receiveBlock(answer) == ipc::ReadStatus::Ok);
		std::optional<plugin::ProcessStatus> status;
		std::vector<std::byte> message(plugin::remote::g_maxAudioMessage);
		for (uint32_t i = 0; i < answer.eventCount; ++i)
		{
			ipc::MessageHeader header;
			REQUIRE(audio.receiveEvent(header, message.data(), message.size()) == ipc::ReadStatus::Ok);
			if (header.type == static_cast<uint16_t>(plugin::remote::AudioMessage::Result))
			{
				plugin::remote::ProcessResult result;
				std::memcpy(&result, message.data(), sizeof(result));
				status = static_cast<plugin::ProcessStatus>(result.status);
			}
		}
		audio.releaseBlock();
		return status;
	}

	std::optional<plugin::ProcessStatus> exchangeRaw(ipc::Connection& audio, uint64_t sequence, const RawBlock& raw)
	{
		sendRaw(audio, sequence, raw);
		return answerRaw(audio, sequence);
	}

	// A pair of control connections in this process, with small rings.
	struct ControlPair
	{
		ControlPair()
		{
			ipc::Config config = plugin::remote::controlConfig();
			config.controlRingSize = 4096;
			engine = ipc::Connection::create(config);
			host = ipc::Connection::open(engine.name());
		}

		ipc::Connection engine;
		ipc::Connection host;
	};

	// Reads until a complete message arrives or the timeout passes.
	ipc::ReadStatus readMessage(plugin::remote::MessageReader& reader, ipc::Connection& connection,
		plugin::remote::ControlMessage& message, std::chrono::milliseconds timeout = test::g_waitTimeout)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		for (;;)
		{
			const ipc::ReadStatus status = reader.read(message);
			if (status != ipc::ReadStatus::Empty || std::chrono::steady_clock::now() >= deadline)
				return status;
			connection.waitForControl(10ms);
		}
	}

	std::vector<uint8_t> pattern(size_t size, uint8_t seed)
	{
		std::vector<uint8_t> bytes(size);
		for (size_t i = 0; i < size; ++i)
			bytes[i] = static_cast<uint8_t>((i * 31) + seed);
		return bytes;
	}

	graph::ProcessEvent midiEvent(graph::ProcessEvent::Type type, uint8_t channel, uint8_t key, uint32_t value)
	{
		graph::ProcessEvent event;
		event.type = type;
		event.channel = channel;
		event.key = key;
		event.value = value;
		return event;
	}

	// The three bytes of a MIDI 1.0 message as a plugin::EventType::Midi event holds them.
	uint32_t midi1(uint32_t status, uint32_t data1, uint32_t data2 = 0)
	{
		return status | (data1 << 8) | (data2 << 16);
	}
}

TEST_CASE("plugin slots pass every kind of MIDI event on to the plugin", "[unit]")
{
	using Type = graph::ProcessEvent::Type;
	plugin::EventList list(16, 64);
	const auto convert = [&list](const graph::ProcessEvent& event)
	{
		list.clear();
		plugins::convertEvent(event, 64, list);
	};

	SECTION("notes")
	{
		graph::ProcessEvent note = midiEvent(Type::NoteOn, 2, 60, 0);
		note.velocity = 65535;
		note.offset = 100; // past the block's end: the last frame
		convert(note);
		REQUIRE(list.size() == 1);
		CHECK(list[0].type == plugin::EventType::NoteOn);
		CHECK(list[0].offset == 63);
		CHECK(list[0].channel == 2);
		CHECK(list[0].key == 60);
		CHECK(list[0].value == 1.0);
	}

	SECTION("channel messages")
	{
		const std::pair<graph::ProcessEvent, uint32_t> cases[] = {
			{midiEvent(Type::Controller, 1, 7, 0xFFFFFFFF), midi1(0xB1, 7, 127)},
			{midiEvent(Type::PitchBend, 0, 0, 0x80000000), midi1(0xE0, 0, 64)},
			{midiEvent(Type::PitchBend, 15, 0, 0xFFFFFFFF), midi1(0xEF, 127, 127)},
			{midiEvent(Type::ChannelPressure, 3, 0, 0xFFFFFFFF), midi1(0xD3, 127)},
			{midiEvent(Type::PolyPressure, 0, 60, 0x80000000), midi1(0xA0, 60, 64)},
		};
		for (const auto& [event, bytes] : cases)
		{
			convert(event);
			REQUIRE(list.size() == 1);
			CHECK(list[0].type == plugin::EventType::Midi);
			CHECK(list[0].data[0] == bytes);
		}
	}

	SECTION("a program change selects its bank first")
	{
		convert(midiEvent(Type::Program, 4, 5, (3U << 7) | 9U));
		REQUIRE(list.size() == 3);
		CHECK(list[0].data[0] == midi1(0xB4, 0, 3));
		CHECK(list[1].data[0] == midi1(0xB4, 32, 9));
		CHECK(list[2].data[0] == midi1(0xC4, 5));

		convert(midiEvent(Type::Program, 4, 5, 0xFFFFFFFF)); // no bank
		REQUIRE(list.size() == 1);
		CHECK(list[0].data[0] == midi1(0xC4, 5));
	}

	SECTION("system exclusive")
	{
		const uint8_t message[] = {0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7};
		graph::ProcessEvent sysex = midiEvent(Type::SysEx, 0, 0, 0);
		sysex.offset = 10;
		sysex.data = message;
		sysex.size = static_cast<uint32_t>(std::size(message));
		convert(sysex);
		REQUIRE(list.size() == 1);
		CHECK(list[0].type == plugin::EventType::Sysex);
		CHECK(list[0].offset == 10);
		REQUIRE(list[0].data[1] == std::size(message));
		CHECK(std::memcmp(list.bytes(list[0]), message, std::size(message)) == 0);
	}

	SECTION("per-note expression (#176)")
	{
		graph::ProcessEvent expression = midiEvent(Type::NoteExpression, 3, 62, 0);
		expression.offset = 20;
		expression.parameter = plugin::expressionId(plugin::NoteExpression::Tuning);
		expression.parameterValue = -2.5;
		convert(expression);
		REQUIRE(list.size() == 1);
		CHECK(list[0].type == plugin::EventType::NoteExpression);
		CHECK(list[0].offset == 20);
		CHECK(list[0].channel == 3);
		CHECK(list[0].key == 62);
		CHECK(list[0].noteId == -1);
		CHECK(list[0].expression == plugin::expressionId(plugin::NoteExpression::Tuning));
		CHECK(list[0].value == -2.5);
	}
}

TEST_CASE("a MIDI effect's note port takes every kind of event in MIDI 2.0 and gives it back as it was", "[unit]")
{
	using Type = graph::ProcessEvent::Type;
	const std::vector<uint8_t> sysex = {0xF0, 0x7D, 0x01, 0x02, 0xF7};
	std::vector<graph::ProcessEvent> events = {
		midiEvent(Type::NoteOn, 2, 60, 0),
		midiEvent(Type::NoteOff, 15, 127, 0),
		midiEvent(Type::Controller, 1, 7, 0x12345678),
		midiEvent(Type::PitchBend, 3, 0, 0x80000001),
		midiEvent(Type::ChannelPressure, 4, 0, 0xFEDCBA98),
		midiEvent(Type::PolyPressure, 5, 61, 0x00000001),
		midiEvent(Type::Program, 6, 5, (3U << 7) | 9U),
		midiEvent(Type::Program, 7, 127, 0xFFFFFFFF),
		midiEvent(Type::SysEx, 0, 0, 0),
		midiEvent(Type::Parameter, 0, 0, 0),
		midiEvent(Type::NoteExpression, 8, 62, 0),
	};
	events[0].velocity = 40000;
	events[1].velocity = 1;
	events[8].data = sysex.data();
	events[8].size = static_cast<uint32_t>(sysex.size());
	events[9].parameter = 3;
	events[9].parameterValue = 0.25;
	events[10].parameter = 2;
	events[10].parameterValue = -0.5;

	plugin::EventList list(16, 64);
	for (size_t i = 0; i < events.size(); ++i)
	{
		events[i].offset = static_cast<uint32_t>(i);
		plugins::convertEvent(events[i], 64, list, true);
	}
	REQUIRE(list.size() == events.size());
	for (size_t i = 0; i < events.size(); ++i)
	{
		INFO("event " << i);
		const graph::ProcessEvent& sent = events[i];
		CHECK((list[i].type == plugin::EventType::Midi) == false);
		graph::ProcessEvent back;
		REQUIRE(plugins::toGraphEvent(list[i], list, back));
		CHECK(back.offset == sent.offset);
		CHECK(back.type == sent.type);
		CHECK(back.channel == sent.channel);
		CHECK(back.key == sent.key);
		CHECK(back.velocity == sent.velocity);
		CHECK(back.value == sent.value);
		CHECK(back.parameter == sent.parameter);
		CHECK(back.parameterValue == sent.parameterValue);
		CHECK(back.size == sent.size);
		if (sent.type == Type::SysEx)
			CHECK(std::equal(back.data, back.data + back.size, sysex.begin()));
	}

	// MIDI 1.0 and events of other namespaces have no graph event.
	plugin::Event other;
	other.type = plugin::EventType::Midi;
	graph::ProcessEvent back;
	CHECK(!plugins::toGraphEvent(other, list, back));
	other.type = plugin::EventType::NoteOn;
	other.space = 7;
	CHECK(!plugins::toGraphEvent(other, list, back));
}

TEST_CASE("a key code on macOS is the key's place on ANSI and ISO keyboards", "[unit]")
{
	using pluginhost::usageOfMacKeyCode;
	constexpr uint32_t underEscape = 53;
	constexpr uint32_t nextToShift = 100;
	CHECK(usageOfMacKeyCode(50, false) == underEscape);
	CHECK(usageOfMacKeyCode(10, false) == nextToShift);
	CHECK(usageOfMacKeyCode(10, true) == underEscape);
	CHECK(usageOfMacKeyCode(50, true) == nextToShift);
	for (const bool iso : {false, true})
	{
		CHECK(usageOfMacKeyCode(0, iso) == 4);   // A
		CHECK(usageOfMacKeyCode(49, iso) == 44); // Space
		CHECK(usageOfMacKeyCode(55, iso) == 0);  // Command
	}
}

TEST_CASE("a key the editor didn't handle keeps every field through the notification's two values", "[unit]")
{
	for (const uint32_t modifiers : {0u, 1u, 6u, 15u})
		for (const bool down : {false, true})
			for (const bool repeat : {false, true})
			{
				plugin::KeyEvent key;
				key.scancode = 44;
				key.character = 0x10FFFF;
				key.modifiers = modifiers;
				key.down = down;
				key.repeat = repeat;
				const plugin::KeyEvent back = plugin::remote::unpackKey(key.scancode, plugin::remote::packKey(key));
				CHECK(back.scancode == key.scancode);
				CHECK(back.character == key.character);
				CHECK(back.modifiers == key.modifiers);
				CHECK(back.down == key.down);
				CHECK(back.repeat == key.repeat);
			}
}

TEST_CASE("a test plugin processes audio through the host process sample-exactly", "[integration]")
{
	plugins::HostManager manager(testOptions());
	LocalHost host;
	SlotGraph inProcess(localPlugin("test:gain", host));
	SlotGraph hosted(createRemote(manager));

	Noise noise;
	const uint32_t sizes[] = {256, 1, 100, 255, 64, 17, 256};
	bool changed = false;
	for (int block = 0; block < 60; ++block)
	{
		const uint32_t frames = sizes[static_cast<size_t>(block) % std::size(sizes)];
		const std::vector<float> input = noise.block(frames);
		// Gain changes from -30 to +12 dB at random frames.
		std::vector<graph::ProcessEvent> events;
		events.reserve(4);
		for (uint32_t i = 0; i < noise.next() % 4; ++i)
			events.push_back(parameter(noise.next() % frames, g_gain, -30.0 + static_cast<double>(noise.next() % 43)));
		std::sort(events.begin(), events.end(), [](const auto& a, const auto& b) { return a.offset < b.offset; });
		changed = changed || !events.empty();

		const std::vector<float> expected = inProcess.render(input, events);
		const std::vector<float> actual = hosted.render(input, events);
		REQUIRE(actual == expected);
		REQUIRE(!hosted.slot().failed());
	}
	CHECK(changed);

	// The engine mirrors the parameter values the plugin got.
	CHECK(valueOf(hosted.slot().plugin(), g_gain) == valueOf(inProcess.slot().plugin(), g_gain));
}

TEST_CASE("the host process answers control calls and exits when the engine closes it", "[integration]")
{
	plugins::HostManager manager(testOptions());
	uint32_t process = 0;
	{
		const std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager);
		process = remote->host()->processId();
		CHECK(remote->descriptor().name == "GNUbase Test Gain");
		CHECK(remote->descriptor().vendor == "GNUbase");
		CHECK(remote->audioPortCount(true) == 1);
		CHECK(remote->paramCount() == 1);
		CHECK(plugin::extension<plugin::Gui>(*remote) != nullptr);
		CHECK(remote->setProcessMode(plugin::ProcessMode::Offline));

		std::string text;
		REQUIRE(remote->paramValueToText(g_gain, -6.0, text));
		CHECK(text == "-6.000 dB");
		double value = 0.0;
		REQUIRE(remote->paramTextToValue(g_gain, "-3", value));
		CHECK(value == -3.0);

		// Changes while the plugin doesn't process go through flushParams on the main thread.
		flush(*remote, {paramEvent(g_gain, -12.0)});
		CHECK(valueOf(*remote, g_gain) == -12.0);

		// State saved in the host loads into another instance.
		const std::vector<uint8_t> state = stateOf(*remote);
		const std::unique_ptr<plugin::remote::RemotePlugin> other = createRemote(manager);
		REQUIRE(other->loadState(state.data(), state.size(), plugin::StateContext::Project));
		CHECK(valueOf(*other, g_gain) == -12.0);
		CHECK(stateOf(*other) == state);
		CHECK(manager.hosts().size() == 1);

		// The process mode only changes while inactive.
		REQUIRE(other->activate(g_sampleRate, 1, g_maxFrames));
		CHECK(!other->setProcessMode(plugin::ProcessMode::Realtime));
		other->deactivate();
	}
	// The last plugin of the process is gone, so the manager closed the connection and the process exited.
	CHECK(manager.hosts().empty());
	CHECK(eventually([&] { return !platform::processExists(process); }));
}

TEST_CASE("note ports, note names, render and the process mode pass through a host process in every hosting mode",
	"[integration]")
{
	plugins::HostManager manager(testOptions());
	const std::unique_ptr<plugin::remote::RemotePlugin> synth = createRemote(manager, {"test:synth", "", "GNUbase"});
	const std::unique_ptr<plugin::remote::RemotePlugin> stall = createRemote(manager, {"test:stall", "", "GNUbase"});

	const auto check = [&]
	{
		const auto* ports = plugin::extension<plugin::NotePorts>(*synth);
		REQUIRE(ports != nullptr);
		CHECK(ports->notePortCount(true) == 1);
		CHECK(ports->notePortCount(false) == 0);
		plugin::NotePortInfo info;
		REQUIRE(ports->notePortInfo(true, 0, info));
		CHECK(info.name == "Notes");
		CHECK(info.dialects == plugin::NotePortInfo::Notes);

		auto* names = plugin::extension<plugin::NoteNames>(*synth);
		REQUIRE(names != nullptr);
		const std::vector<plugin::NoteName> list = names->noteNames();
		REQUIRE(list.size() == 2);
		CHECK(list[0].name == "Kick");
		CHECK(list[0].key == 36);
		CHECK(list[1].name == "Snare");
		CHECK(list[1].key == 38);

		const auto* render = plugin::extension<plugin::Render>(*synth);
		REQUIRE(render != nullptr);
		CHECK(!render->hasHardRealtimeRequirement());
		const auto* hard = plugin::extension<plugin::Render>(*stall);
		REQUIRE(hard != nullptr);
		CHECK(hard->hasHardRealtimeRequirement());
	};

	check(); // per vendor, the default
	for (const plugins::HostingMode mode : {plugins::HostingMode::Shared, plugins::HostingMode::PerVendor,
			 plugins::HostingMode::PerPlugin, plugins::HostingMode::PerInstance})
	{
		INFO(plugins::toString(mode));
		CHECK(manager.setMode(mode).get().empty());
		check();
	}

	// Offline blocks reach the plugin as its render mode: its state says so.
	CHECK(savedValue(*stall, "test:stall", g_offline) == 0.0);
	REQUIRE(stall->setProcessMode(plugin::ProcessMode::Offline));
	REQUIRE(stall->activate(g_sampleRate, 1, g_maxFrames));
	CHECK(savedValue(*stall, "test:stall", g_offline) == 1.0);
	stall->deactivate();
}

TEST_CASE("presets pass through a host process in every hosting mode", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	const std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, gain());
	const std::unique_ptr<plugin::remote::RemotePlugin> blob = createRemote(manager, {"test:stateblob", "", "GNUbase"});
	CHECK(plugin::extension<plugin::Presets>(*blob) == nullptr);

	const auto check = [&]
	{
		auto* presets = plugin::extension<plugin::Presets>(*remote);
		REQUIRE(presets != nullptr);
		const std::vector<plugin::PresetInfo> list = presets->presets();
		REQUIRE(list.size() == 3);
		CHECK(list[0].name == "Unity");
		CHECK(list[0].key == "unity");
		CHECK(list[0].category == "Gain");
		CHECK(list[0].location.empty());
		CHECK(list[0].flags == plugin::PresetInfo::Factory);
		CHECK(list[1].name == "Loud");
		REQUIRE(presets->loadPreset(list[1]));
		CHECK(valueOf(*remote, g_gain) == 6.0);
		CHECK(savedValue(*remote, "test:gain", g_gain) == 6.0);
		REQUIRE(presets->loadPreset(list[0]));
		CHECK(valueOf(*remote, g_gain) == 0.0);
	};

	check(); // per vendor, the default
	for (const plugins::HostingMode mode : {plugins::HostingMode::Shared, plugins::HostingMode::PerVendor,
			 plugins::HostingMode::PerPlugin, plugins::HostingMode::PerInstance})
	{
		INFO(plugins::toString(mode));
		CHECK(manager.setMode(mode).get().empty());
		check();
	}
}

TEST_CASE("low-latency mode passes through a host process in every hosting mode", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	const std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:stall", "", "GNUbase"});
	auto* low = plugin::extension<plugin::LowLatency>(*remote);
	REQUIRE(low != nullptr);
	CHECK(!low->lowLatency());
	CHECK(savedValue(*remote, "test:stall", g_lowLatency) == 0.0);
	REQUIRE(low->setLowLatency(true));
	CHECK(low->lowLatency());
	CHECK(savedValue(*remote, "test:stall", g_lowLatency) == 1.0);

	// The mode reaches the new instance when the plugin moves to another host process.
	for (const plugins::HostingMode mode : {plugins::HostingMode::Shared, plugins::HostingMode::PerVendor,
			 plugins::HostingMode::PerPlugin, plugins::HostingMode::PerInstance})
	{
		INFO(plugins::toString(mode));
		CHECK(manager.setMode(mode).get().empty());
		low = plugin::extension<plugin::LowLatency>(*remote);
		REQUIRE(low != nullptr);
		CHECK(low->lowLatency());
		CHECK(savedValue(*remote, "test:stall", g_lowLatency) == 1.0);
	}

	// It only changes while inactive, and can be turned off again.
	REQUIRE(remote->activate(g_sampleRate, 1, g_maxFrames));
	CHECK(!low->setLowLatency(false));
	remote->deactivate();
	REQUIRE(low->setLowLatency(false));
	CHECK(!low->lowLatency());
	CHECK(savedValue(*remote, "test:stall", g_lowLatency) == 0.0);

	// The same through the plugin in process.
	LocalHost host;
	const std::unique_ptr<plugin::Plugin> local = localPlugin("test:stall", host);
	auto* localLow = plugin::extension<plugin::LowLatency>(*local);
	REQUIRE(localLow != nullptr);
	CHECK(!localLow->lowLatency());
	REQUIRE(localLow->setLowLatency(true));
	CHECK(localLow->lowLatency());
	CHECK(valueOf(*local, g_lowLatency) == 1.0);
	REQUIRE(localLow->setLowLatency(false));
	CHECK(!localLow->lowLatency());
	CHECK(valueOf(*local, g_lowLatency) == 0.0);
}

TEST_CASE("the remote proxy covers every plugin extension id of the API", "[integration]")
{
	// Timers and FileDescriptors are served inside the host process, so they never cross to the engine. RandomAccess is
	// missing, as only plugins with ARA have it (randomaccess_tests.cpp).
	constexpr std::array ids = {plugin::AudioPorts::extensionId(), plugin::ConfigurableAudioPorts::extensionId(),
		plugin::AudioPortsActivation::extensionId(), plugin::NotePorts::extensionId(), plugin::NoteNames::extensionId(),
		plugin::Params::extensionId(), plugin::State::extensionId(), plugin::Presets::extensionId(),
		plugin::Latency::extensionId(), plugin::Tail::extensionId(), plugin::Render::extensionId(),
		plugin::KeySwitches::extensionId(), plugin::Voices::extensionId(), plugin::ContextMenu::extensionId(),
		plugin::RemoteControls::extensionId(), plugin::Gui::extensionId(), plugin::TrackInfoListener::extensionId(),
		plugin::LowLatency::extensionId(), plugin::NoteExpressions::extensionId(), plugin::MenuPopup::extensionId()};
	LocalHost host;
	const std::unique_ptr<plugin::Plugin> local = localPlugin("test:gain", host);
	for (const std::string_view id : ids)
	{
		CAPTURE(id);
		CHECK(local->extension(id) != nullptr);
	}
	plugins::HostManager manager(patientOptions());
	const std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, gain());
	for (const std::string_view id : ids)
	{
		CAPTURE(id);
		CHECK(remote->extension(id) != nullptr);
	}
}

TEST_CASE("texts of a plugin that aren't UTF-8 reach the engine with replacement characters", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	const std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:notutf8", "", "GNUbase"});
	CHECK(remote->descriptor().name == "GNUbase Test Fl\xEF\xBF\xBDgel");
	CHECK(remote->descriptor().vendor == "Kl\xEF\xBF\xBDnge");

	plugin::ParamInfo param;
	REQUIRE(remote->paramInfo(0, param));
	CHECK(param.name == "H\xEF\xBF\xBDhe");
	CHECK(param.unit == "\xEF\xBF\xBDs");
	CHECK(param.module == "Ger\xEF\xBF\xBDt");
	std::string text;
	REQUIRE(remote->paramValueToText(param.id, 0.5, text));
	CHECK(text == "gro\xEF\xBF\xBD");

	plugin::AudioPortInfo audioPort;
	REQUIRE(remote->audioPortInfo(false, 0, audioPort));
	CHECK(audioPort.name == "Ausg\xEF\xBF\xBDnge");
	plugin::NotePortInfo notePort;
	REQUIRE(remote->notePortInfo(true, 0, notePort));
	CHECK(notePort.name == "T\xEF\xBF\xBDne");

	const std::vector<plugin::NoteName> noteNames = remote->noteNames();
	REQUIRE(noteNames.size() == 1);
	CHECK(noteNames[0].name == "B\xEF\xBF\xBDsse");
	const std::vector<plugin::KeySwitch> keySwitches = remote->keySwitches();
	REQUIRE(keySwitches.size() == 1);
	CHECK(keySwitches[0].name == "D\xEF\xBF\xBDmpfer");
	const std::vector<plugin::NoteExpressionInfo> expressions = remote->noteExpressions(0, 0);
	REQUIRE(expressions.size() == 2);
	CHECK(expressions[1].name == "Schw\xEF\xBF\xBDrze");
	const std::vector<plugin::RemoteControlsPage> pages = remote->remoteControlsPages();
	REQUIRE(pages.size() == 1);
	CHECK(pages[0].section == "Kn\xEF\xBF\xBDpfe");
	CHECK(pages[0].name == "Kn\xEF\xBF\xBDpfe");
	std::vector<plugin::MenuItem> menu;
	REQUIRE(remote->populateContextMenu(plugin::g_noParam, menu));
	REQUIRE(menu.size() == 1);
	CHECK(menu[0].label == "L\xEF\xBF\xBDschen");

	// The preset whose key isn't UTF-8 is left out: with another key, the plugin wouldn't find it.
	const std::vector<plugin::PresetInfo> presets = remote->presets();
	REQUIRE(presets.size() == 1);
	CHECK(presets[0].name == "H\xEF\xBF\xBDrner");
	CHECK(presets[0].category == "Bl\xEF\xBF\xBDser");
	CHECK(presets[0].key == "horns");
}

TEST_CASE("an error of the plugin host with text that isn't UTF-8 reaches the engine as UTF-8", "[integration]")
{
	plugin::remote::LaunchOptions options;
	options.executable = GNUBASE_PLUGINHOST;
	options.timeout = test::g_waitTimeout;
	const std::shared_ptr<plugin::remote::HostConnection> host = plugin::remote::HostConnection::launch(options);
	plugin::remote::Writer create;
	create.string("test:nothing");
	create.string("Ger\xE4t");
	create.u8(0); // no track info
	create.u8(0); // no menus
	const plugin::remote::HostConnection::Reply reply =
		host->request(plugin::remote::Message::Create, host->newInstance(), create.data(), test::g_waitTimeout);
	CHECK(!reply.ok);
	CHECK(reply.error == "no plugin test:nothing in Ger\xEF\xBF\xBDt");
}

TEST_CASE("the remote proxy leaves out note expressions with broken ranges, defaults or ids", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	const std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, gain());
	auto* expressions = plugin::extension<plugin::NoteExpressions>(*remote);
	REQUIRE(expressions != nullptr);
	const std::vector<plugin::NoteExpressionInfo> list = expressions->noteExpressions(0, 0);
	REQUIRE(list.size() == 2);
	CHECK(list[0].name == "Pressure");
	CHECK(list[0].id == plugin::expressionId(plugin::NoteExpression::Pressure));
	CHECK(list[1].name == "Own");
	CHECK(list[1].id == plugin::g_firstPluginExpression);
	CHECK(list[1].minValue == -2.0);
	CHECK(list[1].maxValue == 2.0);
	CHECK(list[1].defaultValue == 2.0);
}

TEST_CASE(
	"a remote plugin's note port and note name rescans reach the engine, and the ports are read again", "[integration]")
{
	plugins::HostManager manager(testOptions());
	EngineHost engineHost;
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.load({"test:stall", "", "GNUbase"}, &engineHost).get();
	REQUIRE(remote);
	plugin::remote::RemotePlugin& plugin = *remote;
	plugin::NotePortInfo info;
	REQUIRE(plugin.notePortInfo(true, 0, info));
	CHECK(info.name == "Notes");

	// A names rescan reaches the engine. Note names are asked each time, so they always follow the preset.
	flush(plugin, {paramEvent(g_notePorts, plugin::HostNotePorts::Names)});
	CHECK(eventually([&] { return (engineHost.notePortRescans.load() & plugin::HostNotePorts::Names) != 0; }));

	// The plugin renames its port and asks for all of them: the proxy reads the ports again before it passes it on.
	flush(plugin, {paramEvent(g_notePortName, 1.0)});
	flush(plugin, {paramEvent(g_notePorts, plugin::HostNotePorts::All)});
	CHECK(eventually(
		[&]
		{
			if ((engineHost.notePortRescans.load() & plugin::HostNotePorts::All) == 0)
				return false;
			plugin::NotePortInfo current;
			return plugin.notePortInfo(true, 0, current) && current.name == "Notes B";
		}));
}

TEST_CASE("a remote plugin's parameter rescan reaches the engine host with fresh information", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	EngineHost engineHost;
	std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.load({"test:rescan", "", "GNUbase"}, &engineHost).get();
	REQUIRE(remote);
	plugin::remote::RemotePlugin& proxy = *remote;
	REQUIRE(proxy.paramCount() == 2);
	plugin::ParamInfo info;
	REQUIRE(proxy.paramInfo(1, info));
	CHECK(info.name == "Before");
	CHECK(info.module == "Old");
	CHECK(info.unit == "Old unit");
	SlotGraph graph(std::move(remote), plugin::ProcessMode::Realtime);
	Noise noise;
	const std::vector<float> input = noise.block(64);

	// Setting Command (id 1) to 1 renames Target (id 2) and asks for an Info rescan. The proxy reads the new info
	// before it passes the rescan on to the engine host.
	graph.render(input, {parameter(0, 1, 1.0)});
	CHECK(eventually(
		[&]
		{
			plugin::ParamInfo current;
			return (engineHost.paramRescans.load() & plugin::HostParams::Info) != 0 && proxy.paramInfo(1, current) &&
				current.name == "After" && current.module == "New" && current.unit == "New unit";
		}));

	// Setting Command to 2 changes Target's value and asks for a Values rescan, which updates the proxy's mirror.
	graph.render(input, {parameter(0, 1, 2.0)});
	CHECK(eventually(
		[&]
		{
			double value = 0.0;
			return (engineHost.paramRescans.load() & plugin::HostParams::Values) != 0 && proxy.paramValue(2, value) &&
				std::abs(value - 0.75) < 1e-9;
		}));
}

#if defined(_WIN32) || defined(__APPLE__)
TEST_CASE("work that a plugin posts to its main thread runs in the host process", "[integration]")
{
	plugins::HostManager manager(testOptions());
	EngineHost engineHost;
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.load({"test:mainloop", "", "GNUbase"}, &engineHost).get();
	REQUIRE(remote);
	// The engine asks nothing of the plugin meanwhile, and it has no editor.
	CHECK(eventually(
		[&]
		{
			double ran = 0.0;
			return engineHost.valueRescans.load() > 0 && remote->paramValue(1, ran) && ran == 1.0;
		}));
}
#endif

TEST_CASE("a remote plugin's parameter texts are kept until a parameter changes", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		createRemote(manager, {"test:touch", "", "GNUbase"}); // its texts of Value count the queries it got
	const auto textOf = [&](double value)
	{
		std::string text;
		CHECK(remote->paramValueToText(2, value, text));
		return text;
	};
	CHECK(textOf(0.25) == "Text 0");
	CHECK(textOf(0.75) == "Text 1");
	CHECK(textOf(0.25) == "Text 0");
	CHECK(!remote->paramTextUnanswered());

	// A text may depend on any parameter, so another one's change asks the plugin again; the same value doesn't.
	flush(*remote, {paramEvent(3, 1.0)});
	CHECK(textOf(0.25) == "Text 2");
	CHECK(textOf(0.25) == "Text 2");

	// And so does a state.
	REQUIRE(remote->loadState(stateOf(*remote).data(), stateOf(*remote).size(), plugin::StateContext::Project));
	CHECK(textOf(0.25) == "Text 3");
}

TEST_CASE("a plugin that doesn't process asks the engine host for a parameter flush", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	EngineHost engineHost;
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.load({"test:touch", "", "GNUbase"}, &engineHost).get();
	REQUIRE(remote);
	CHECK(engineHost.flushRequests == 0);
	flush(*remote, {paramEvent(1, 1.0)});
	CHECK(eventually([&] { return engineHost.flushRequests > 0; }));
}

TEST_CASE("remote controls pass through a host process in every hosting mode", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	const std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, gain());
	LocalHost host;
	const std::unique_ptr<plugin::Plugin> local = localPlugin("test:gain", host);
	auto* localControls = plugin::extension<plugin::RemoteControls>(*local);
	REQUIRE(localControls != nullptr);
	const std::vector<plugin::RemoteControlsPage> expected = localControls->remoteControlsPages();
	REQUIRE(expected.size() == 1);
	CHECK(expected[0].section == "Main");
	CHECK(expected[0].name == "Macros");
	CHECK(expected[0].pageId == 7);
	CHECK(!expected[0].forPreset);
	CHECK(expected[0].params[0] == g_gain);
	for (size_t i = 1; i < expected[0].params.size(); ++i)
		CHECK(expected[0].params[i] == plugin::g_noParam);

	const auto check = [&]
	{
		auto* controls = plugin::extension<plugin::RemoteControls>(*remote);
		REQUIRE(controls != nullptr);
		const std::vector<plugin::RemoteControlsPage> pages = controls->remoteControlsPages();
		REQUIRE(pages.size() == expected.size());
		for (size_t i = 0; i < pages.size(); ++i)
		{
			CHECK(pages[i].section == expected[i].section);
			CHECK(pages[i].name == expected[i].name);
			CHECK(pages[i].pageId == expected[i].pageId);
			CHECK(pages[i].forPreset == expected[i].forPreset);
			CHECK(pages[i].params == expected[i].params);
		}
	};
	check(); // per vendor, the default
	for (const plugins::HostingMode mode : {plugins::HostingMode::Shared, plugins::HostingMode::PerVendor,
			 plugins::HostingMode::PerPlugin, plugins::HostingMode::PerInstance})
	{
		INFO(plugins::toString(mode));
		CHECK(manager.setMode(mode).get().empty());
		check();
	}

	// Reading the pages comes from the proxy's cache: it still answers after the host process is gone.
	const uint32_t process = remote->host()->processId();
	REQUIRE(manager.kill(process));
	CHECK(eventually([&] { return !platform::processExists(process); }));
	auto* controls = plugin::extension<plugin::RemoteControls>(*remote);
	REQUIRE(controls != nullptr);
	CHECK(controls->remoteControlsPages().size() == expected.size());
}

TEST_CASE("the gui extension reaches a plugin in every hosting mode", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	const std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, gain());
	LocalHost host;
	const std::unique_ptr<plugin::Plugin> local = localPlugin("test:gain", host);
	auto* localGui = plugin::extension<plugin::Gui>(*local);
	REQUIRE(localGui != nullptr);

	const auto exercise = [](plugin::Gui& gui)
	{
		CHECK(gui.guiIsApiSupported(plugin::WindowApi::Win32, false));
		CHECK(!gui.guiIsApiSupported(plugin::WindowApi::Wayland, false));
		CHECK(gui.guiIsApiSupported(plugin::WindowApi::Wayland, true));
		uint32_t width = 0;
		uint32_t height = 0;
		CHECK(!gui.guiSize(width, height));
		CHECK(!gui.guiCreate(plugin::WindowApi::Wayland, false));
		CHECK(gui.guiCreate(plugin::WindowApi::Win32, false));
		CHECK(!gui.guiCreate(plugin::WindowApi::Win32, false));
		width = 0;
		height = 0;
		REQUIRE(gui.guiSize(width, height));
		CHECK(width == 640);
		CHECK(height == 480);
		CHECK(gui.guiCanResize());
		width = 101;
		height = 37;
		REQUIRE(gui.guiAdjustSize(width, height));
		CHECK(width == 112);
		CHECK(height == 48);
		CHECK(gui.guiSetSize(800, 600));
		width = 0;
		height = 0;
		REQUIRE(gui.guiSize(width, height));
		CHECK(width == 800);
		CHECK(height == 600);
		CHECK(!gui.guiSetSize(0, 600));
		CHECK(gui.guiSetScale(1.5));
		CHECK(!gui.guiSetScale(0.0));
		CHECK(gui.guiSetParent({plugin::WindowApi::Win32, 0x1234, {}}));
		CHECK(!gui.guiSetParent({plugin::WindowApi::Cocoa, 0x1234, {}}));
		CHECK(!gui.guiSetParent({plugin::WindowApi::Win32, 0, {}}));
		CHECK(!gui.guiSetTransient({plugin::WindowApi::Win32, 0x1234, {}}));
		CHECK(gui.guiShow());
		CHECK(gui.guiHide());
		gui.guiDestroy();
		CHECK(!gui.guiSize(width, height));
		CHECK(gui.guiCreate(plugin::WindowApi::Wayland, true));
		CHECK(gui.guiSetTransient({plugin::WindowApi::Wayland, 0, "xdg-7"}));
		CHECK(!gui.guiSetTransient({plugin::WindowApi::Wayland, 0, {}}));
		CHECK(!gui.guiSetParent({plugin::WindowApi::Wayland, 0, "xdg-7"}));
		CHECK(gui.guiShow());
		CHECK(gui.guiHide());
		gui.guiDestroy();
		CHECK(!gui.guiSize(width, height));
	};
	exercise(*localGui);

	for (const plugins::HostingMode mode : {plugins::HostingMode::Shared, plugins::HostingMode::PerVendor,
			 plugins::HostingMode::PerPlugin, plugins::HostingMode::PerInstance})
	{
		INFO(plugins::toString(mode));
		CHECK(manager.setMode(mode).get().empty());
		auto* gui = plugin::extension<plugin::Gui>(*remote);
		REQUIRE(gui != nullptr);
		exercise(*gui);
	}

	// With an editor open in the host process, a crash makes the calls fail instead of waiting for a dead host.
	auto* gui = plugin::extension<plugin::Gui>(*remote);
	REQUIRE(gui->guiCreate(plugin::WindowApi::Win32, false));
	REQUIRE(gui->guiShow());
	const uint32_t process = remote->host()->processId();
	REQUIRE(manager.kill(process));
	CHECK(eventually([&] { return !platform::processExists(process); }));
	uint32_t width = 0;
	uint32_t height = 0;
	CHECK(!gui->guiSize(width, height));
	CHECK(!gui->guiHide());
	gui->guiDestroy();
}

TEST_CASE("plugin.openEditor, plugin.resizeEditor and plugin.closeEditor drive an editor in every hosting mode",
	"[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& manager = engine.pluginHosts();
	manager.setExecutable(GNUBASE_PLUGINHOST);
	manager.setDeadlines(patientOptions().deadlines);
	engine.setRenderPluginFactory(
		[&engine](const std::string& plugin, uint32_t channels, plugin::Host& host) -> std::unique_ptr<plugin::Plugin>
		{
			if (plugin == "builtin:gainPan")
				return processors::BuiltinFactory(channels).create(plugin, host);
			return engine.pluginHosts().loadHere(plugins::PluginRef{"test:gain", "", "GNUbase"}, &host);
		});
	const auto run = [&client](const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	const Json track = run("track.add", {{"type", "audio"}});
	const ObjectId channel = track.at("channel").at("id").get<ObjectId>();
	const ObjectId slot =
		run("plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id").get<ObjectId>();
	// Make the slot name the test format's plugin, which the render factory creates in a host process.
	const test::TempDir dir;
	const std::string saved = (dir.path() / "editor.dawproject").u8string();
	run("project.save", {{"path", saved}, {"embedMedia", false}});
	std::map<std::string, std::string> entries = test::readZip(saved);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& item : extension.at("project").at("slots"))
		if (item.at("id") == slot)
			item["plugin"] = "test:gain";
	entries["gnubase.json"] = extension.dump();
	const std::string loaded = (dir.path() / "editor-test.dawproject").u8string();
	test::writeZip(loaded, entries);
	run("project.load", {{"path", loaded}});
	run("audio.updatePlugins");
	test::waitForPlugin(client, slot);

	const auto openAndClose = [&](bool floating)
	{
		const Json opened = run("plugin.openEditor", {{"slot", slot}, {"floating", floating}, {"scale", 1.5}});
		const uint64_t openJob = opened.at("job").at("id").get<uint64_t>();
		const std::optional<Json> openedEvent = test::waitForEvent(
			client, "plugin.editorOpened", [slot](const Json& data) { return data.at("slot") == slot; });
		REQUIRE(openedEvent.has_value());
		CHECK(openedEvent->at("slot") == slot);
		CHECK(openedEvent->at("floating") == floating);
		CHECK(openedEvent->at("width") == 640);
		CHECK(openedEvent->at("height") == 480);
		CHECK(openedEvent->at("canResize") == true);
#ifdef _WIN32
		if (floating)
			CHECK(!openedEvent->contains("frame"));
		else
			CHECK(openedEvent->contains("frame"));
#endif
		const Json openDone = test::waitForJob(client, openJob);
		INFO(openDone.dump());
		REQUIRE(openDone.at("state") == "done");
		CHECK(openDone.at("result").at("slot") == slot);
		CHECK(openDone.at("result").at("floating") == floating);
		CHECK(openDone.at("result").at("width") == 640);
		CHECK(openDone.at("result").at("height") == 480);
		CHECK(openDone.at("result").at("canResize") == true);

		const Json resized = run("plugin.resizeEditor", {{"slot", slot}, {"width", 801}, {"height", 601}});
		const uint64_t resizeJob = resized.at("job").at("id").get<uint64_t>();
		const std::optional<Json> resizedEvent = test::waitForEvent(
			client, "plugin.editorResized", [slot](const Json& data) { return data.at("slot") == slot; });
		REQUIRE(resizedEvent.has_value());
		CHECK(resizedEvent->at("slot") == slot);
		CHECK(resizedEvent->at("width") == 816);
		CHECK(resizedEvent->at("height") == 608);
		const Json resizeDone = test::waitForJob(client, resizeJob);
		INFO(resizeDone.dump());
		REQUIRE(resizeDone.at("state") == "done");
		CHECK(resizeDone.at("result").at("slot") == slot);
		CHECK(resizeDone.at("result").at("width") == 816);
		CHECK(resizeDone.at("result").at("height") == 608);

		const Json reopened = run("plugin.openEditor", {{"slot", slot}, {"floating", floating}, {"scale", 1.5}});
		const Json reopenDone = test::waitForJob(client, reopened.at("job").at("id").get<uint64_t>());
		INFO(reopenDone.dump());
		REQUIRE(reopenDone.at("state") == "done");
		CHECK(reopenDone.at("result").at("slot") == slot);
		CHECK(reopenDone.at("result").at("floating") == floating);
		CHECK(reopenDone.at("result").at("width") == 816);
		CHECK(reopenDone.at("result").at("height") == 608);
		CHECK(reopenDone.at("result").at("canResize") == true);

		// Hiding and showing through the engine changes the tracked shown state and announces it once.
		const Json hidden = run("plugin.setEditorShown", {{"slot", slot}, {"shown", false}});
		const uint64_t hideJob = hidden.at("job").at("id").get<uint64_t>();
		const std::optional<Json> hiddenEvent = test::waitForEvent(
			client, "plugin.editorHidden", [slot](const Json& data) { return data.at("slot") == slot; });
		REQUIRE(hiddenEvent.has_value());
		CHECK(hiddenEvent->at("slot") == slot);
		const Json hideDone = test::waitForJob(client, hideJob);
		INFO(hideDone.dump());
		REQUIRE(hideDone.at("state") == "done");
		CHECK(hideDone.at("result").at("slot") == slot);
		CHECK(hideDone.at("result").at("shown") == false);
		const Json hiddenAgain = run("plugin.setEditorShown", {{"slot", slot}, {"shown", false}});
		const Json hiddenAgainDone = test::waitForJob(client, hiddenAgain.at("job").at("id").get<uint64_t>());
		REQUIRE(hiddenAgainDone.at("state") == "done");
		CHECK(hiddenAgainDone.at("result").at("shown") == false);
		const std::optional<Json> hiddenRepeated = test::waitForEvent(
			client, "plugin.editorHidden", [slot](const Json& data) { return data.at("slot") == slot; },
			std::chrono::milliseconds(100));
		CHECK(!hiddenRepeated.has_value());
		const Json shown = run("plugin.setEditorShown", {{"slot", slot}, {"shown", true}});
		const uint64_t showJob = shown.at("job").at("id").get<uint64_t>();
		const std::optional<Json> shownEvent = test::waitForEvent(
			client, "plugin.editorShown", [slot](const Json& data) { return data.at("slot") == slot; });
		REQUIRE(shownEvent.has_value());
		CHECK(shownEvent->at("slot") == slot);
		const Json showDone = test::waitForJob(client, showJob);
		INFO(showDone.dump());
		REQUIRE(showDone.at("state") == "done");
		CHECK(showDone.at("result").at("shown") == true);

		const Json closed = run("plugin.closeEditor", {{"slot", slot}});
		const uint64_t closeJob = closed.at("job").at("id").get<uint64_t>();
		const std::optional<Json> closedEvent = test::waitForEvent(
			client, "plugin.editorClosed", [slot](const Json& data) { return data.at("slot") == slot; });
		REQUIRE(closedEvent.has_value());
		CHECK(closedEvent->at("slot") == slot);
		const Json closeDone = test::waitForJob(client, closeJob);
		INFO(closeDone.dump());
		REQUIRE(closeDone.at("state") == "done");
		CHECK(closeDone.at("result").at("slot") == slot);

		const Json refused = run("plugin.resizeEditor", {{"slot", slot}, {"width", 800}, {"height", 600}});
		const Json refusedDone = test::waitForJob(client, refused.at("job").at("id").get<uint64_t>());
		INFO(refusedDone.dump());
		REQUIRE(refusedDone.at("state") == "failed");
		CHECK(refusedDone.at("error") == "the slot's editor isn't open");
		const Json refusedShow = run("plugin.setEditorShown", {{"slot", slot}, {"shown", false}});
		const Json refusedShowDone = test::waitForJob(client, refusedShow.at("job").at("id").get<uint64_t>());
		REQUIRE(refusedShowDone.at("state") == "failed");
		CHECK(refusedShowDone.at("error") == "the slot's editor isn't open");
	};

	for (const plugins::HostingMode mode : {plugins::HostingMode::Shared, plugins::HostingMode::PerVendor,
			 plugins::HostingMode::PerPlugin, plugins::HostingMode::PerInstance})
	{
		INFO(plugins::toString(mode));
		CHECK(manager.setMode(mode).get().empty());
		test::waitForPlugin(client, slot);
		openAndClose(mode == plugins::HostingMode::PerInstance);
	}

	// A host crash while an editor is open closes it, leaves GNUbase running and able to close a closed editor.
	const Json opened = run("plugin.openEditor", {{"slot", slot}});
	const uint64_t openJob = opened.at("job").at("id").get<uint64_t>();
	REQUIRE(test::waitForEvent(client, "plugin.editorOpened",
		[slot](const Json& data)
		{
			return data.at("slot") == slot;
		}).has_value());
	REQUIRE(test::waitForJob(client, openJob).at("state") == "done");
	const Json hosts = run("pluginhost.get");
	REQUIRE(hosts.at("hosts").size() == 1);
	const uint32_t process = hosts.at("hosts").at(0).at("process").get<uint32_t>();
	REQUIRE(manager.kill(process));
	CHECK(eventually([&] { return !platform::processExists(process); }));
	const std::optional<Json> failed =
		test::waitForEvent(client, "plugin.failed", [](const Json& data) { return data.at("plugin") == "test:gain"; });
	REQUIRE(failed.has_value());
	const std::optional<Json> closedEvent =
		test::waitForEvent(client, "plugin.editorClosed", [slot](const Json& data) { return data.at("slot") == slot; });
	if (!closedEvent.has_value())
		throw std::runtime_error("no plugin.editorClosed event after the host crash");
	const Json& closedData = *closedEvent;
	CHECK(closedData.at("slot") == slot);
	CHECK(!run("engine.version").at("version").get<std::string>().empty());

	const Json closed = run("plugin.closeEditor", {{"slot", slot}});
	const Json closeDone = test::waitForJob(client, closed.at("job").at("id").get<uint64_t>());
	INFO(closeDone.dump());
	REQUIRE(closeDone.at("state") == "done");
	CHECK(closeDone.at("result").at("slot") == slot);
}

TEST_CASE("plugin editors follow their slot's plugin in every hosting mode", "[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& manager = engine.pluginHosts();
	manager.setExecutable(GNUBASE_PLUGINHOST);
	manager.setDeadlines(patientOptions().deadlines);
	engine.setRenderPluginFactory(
		[&engine](const std::string& plugin, uint32_t channels, plugin::Host& host) -> std::unique_ptr<plugin::Plugin>
		{
			if (plugin == "builtin:gainPan")
				return processors::BuiltinFactory(channels).create(plugin, host);
			return engine.pluginHosts().loadHere(plugins::PluginRef{"test:gain", "", "GNUbase"}, &host);
		});
	const auto run = [&client](const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	const Json track = run("track.add", {{"type", "audio"}});
	const ObjectId channel = track.at("channel").at("id").get<ObjectId>();
	const ObjectId slot =
		run("plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id").get<ObjectId>();
	const test::TempDir dir;
	const std::string saved = (dir.path() / "editor.dawproject").u8string();
	run("project.save", {{"path", saved}, {"embedMedia", false}});
	std::map<std::string, std::string> entries = test::readZip(saved);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& item : extension.at("project").at("slots"))
		if (item.at("id") == slot)
			item["plugin"] = "test:gain";
	entries["gnubase.json"] = extension.dump();
	const std::string original = (dir.path() / "editor-original.dawproject").u8string();
	test::writeZip(original, entries);
	run("project.load", {{"path", original}});
	run("audio.updatePlugins");
	test::waitForPlugin(client, slot);

	const std::string replacement = (dir.path() / "editor-replacement.dawproject").u8string();
	Json replacedExtension = Json::parse(entries.at("gnubase.json"));
	for (Json& item : replacedExtension.at("project").at("slots"))
		if (item.at("id") == slot)
			item["plugin"] = "test:gain2";
	std::map<std::string, std::string> replacedEntries = entries;
	replacedEntries["gnubase.json"] = replacedExtension.dump();
	test::writeZip(replacement, replacedEntries);

	const auto matchesSlot = [slot](const Json& data) { return data.contains("slot") && data.at("slot") == slot; };
	const auto open = [&](bool floating)
	{
		const Json opened = run("plugin.openEditor", {{"slot", slot}, {"floating", floating}, {"scale", 1.5}});
		const std::optional<Json> openedEvent = test::waitForEvent(client, "plugin.editorOpened", matchesSlot);
		if (!openedEvent.has_value())
			throw std::runtime_error("no plugin.editorOpened event");
		const Json& openedData = *openedEvent;
		CHECK(openedData.at("slot") == slot);
		CHECK(openedData.at("floating") == floating);
		CHECK(openedData.at("width") == 640);
		CHECK(openedData.at("height") == 480);
		CHECK(openedData.at("canResize") == true);
		const Json done = test::waitForJob(client, opened.at("job").at("id").get<uint64_t>());
		INFO(done.dump());
		REQUIRE(done.at("state") == "done");
		CHECK(done.at("result").at("floating") == floating);
		CHECK(done.at("result").at("width") == 640);
		CHECK(done.at("result").at("height") == 480);
		CHECK(done.at("result").at("canResize") == true);
		return done;
	};
	const auto close = [&]()
	{
		const Json closed = run("plugin.closeEditor", {{"slot", slot}});
		const std::optional<Json> closedEvent = test::waitForEvent(client, "plugin.editorClosed", matchesSlot);
		if (!closedEvent.has_value())
			throw std::runtime_error("no plugin.editorClosed event");
		CHECK(closedEvent->at("slot") == slot);
		const Json done = test::waitForJob(client, closed.at("job").at("id").get<uint64_t>());
		INFO(done.dump());
		REQUIRE(done.at("state") == "done");
		CHECK(done.at("result").at("slot") == slot);
		return done;
	};
	// Whether no event named name for slot arrives within timeout, draining the messages up to it.
	const auto noEvent = [&client](const std::string& name, ObjectId onlySlot, std::chrono::milliseconds timeout)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (std::chrono::steady_clock::now() < deadline)
		{
			const std::optional<Message> message = client.wait(std::chrono::milliseconds(10));
			const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
			if (event != nullptr && event->name == name && onlySlot != 0 && event->data.contains("slot") &&
				event->data.at("slot") == onlySlot)
				return false;
		}
		return true;
	};
	const auto waitForEditorClosed = [&]()
	{
		const std::optional<Json> closedEvent = test::waitForEvent(client, "plugin.editorClosed", matchesSlot);
		if (!closedEvent.has_value())
			throw std::runtime_error("no plugin.editorClosed event");
		CHECK(closedEvent->at("slot") == slot);
		CHECK(noEvent("plugin.editorClosed", slot, std::chrono::milliseconds(100)));
	};
	const auto expectEvent = [&](const std::string& name)
	{
		const std::optional<Json> event = test::waitForEvent(client, name, matchesSlot);
		if (!event.has_value())
			throw std::runtime_error("no " + name + " event");
		CHECK(event->at("slot") == slot);
		return *event;
	};

	for (const plugins::HostingMode mode : {plugins::HostingMode::Shared, plugins::HostingMode::PerVendor,
			 plugins::HostingMode::PerPlugin, plugins::HostingMode::PerInstance})
	{
		INFO(plugins::toString(mode));
		CHECK(manager.setMode(mode).get().empty());
		test::waitForPlugin(client, slot);

		// Opening an open editor is a no-op that answers with the current state, and calls neither create nor an
		// event; closing a closed editor is a no-op without an event.
		open(true);
		{
			const Json again = run("plugin.openEditor", {{"slot", slot}, {"floating", false}, {"scale", 1.0}});
			const Json done = test::waitForJob(client, again.at("job").at("id").get<uint64_t>());
			INFO(done.dump());
			REQUIRE(done.at("state") == "done");
			CHECK(done.at("result").at("slot") == slot);
			CHECK(done.at("result").at("floating") == true);
			CHECK(done.at("result").at("width") == 640);
			CHECK(done.at("result").at("height") == 480);
			CHECK(done.at("result").at("canResize") == true);
			CHECK(noEvent("plugin.editorOpened", slot, std::chrono::milliseconds(100)));
		}
		close();
		{
			const Json again = run("plugin.closeEditor", {{"slot", slot}});
			const Json done = test::waitForJob(client, again.at("job").at("id").get<uint64_t>());
			INFO(done.dump());
			REQUIRE(done.at("state") == "done");
			CHECK(done.at("result").at("slot") == slot);
			CHECK(noEvent("plugin.editorClosed", slot, std::chrono::milliseconds(100)));
		}

		// Commands sent without waiting take effect in the order they were sent.
		{
			// Open then close: the editor opens and closes, and ends closed.
			const Json openedFirst = run("plugin.openEditor", {{"slot", slot}, {"floating", true}, {"scale", 1.0}});
			const Json closedSecond = run("plugin.closeEditor", {{"slot", slot}});
			const Json openedEvent = expectEvent("plugin.editorOpened");
			CHECK(openedEvent.at("floating") == true);
			expectEvent("plugin.editorClosed");
			const Json openDone = test::waitForJob(client, openedFirst.at("job").at("id").get<uint64_t>());
			INFO(openDone.dump());
			REQUIRE(openDone.at("state") == "done");
			CHECK(openDone.at("result").at("slot") == slot);
			CHECK(openDone.at("result").at("floating") == true);
			CHECK(openDone.at("result").at("width") == 640);
			CHECK(openDone.at("result").at("height") == 480);
			CHECK(openDone.at("result").at("canResize") == true);
			const Json closeDone = test::waitForJob(client, closedSecond.at("job").at("id").get<uint64_t>());
			INFO(closeDone.dump());
			REQUIRE(closeDone.at("state") == "done");
			CHECK(closeDone.at("result").at("slot") == slot);
			// It ends closed: another close is a no-op without an event.
			const Json probe = run("plugin.closeEditor", {{"slot", slot}});
			const Json probeDone = test::waitForJob(client, probe.at("job").at("id").get<uint64_t>());
			INFO(probeDone.dump());
			REQUIRE(probeDone.at("state") == "done");
			CHECK(probeDone.at("result").at("slot") == slot);
			CHECK(noEvent("plugin.editorClosed", slot, std::chrono::milliseconds(100)));
		}
		{
			// Close then open: the editor closes and opens, and ends open.
			open(true);
			const Json closedFirst = run("plugin.closeEditor", {{"slot", slot}});
			const Json openedSecond = run("plugin.openEditor", {{"slot", slot}, {"floating", false}, {"scale", 1.0}});
			expectEvent("plugin.editorClosed");
			const Json openedEvent = expectEvent("plugin.editorOpened");
			CHECK(openedEvent.at("floating") == false);
			const Json closeDone = test::waitForJob(client, closedFirst.at("job").at("id").get<uint64_t>());
			INFO(closeDone.dump());
			REQUIRE(closeDone.at("state") == "done");
			CHECK(closeDone.at("result").at("slot") == slot);
			const Json openDone = test::waitForJob(client, openedSecond.at("job").at("id").get<uint64_t>());
			INFO(openDone.dump());
			REQUIRE(openDone.at("state") == "done");
			CHECK(openDone.at("result").at("slot") == slot);
			CHECK(openDone.at("result").at("floating") == false);
			CHECK(openDone.at("result").at("width") == 640);
			CHECK(openDone.at("result").at("height") == 480);
			CHECK(openDone.at("result").at("canResize") == true);
			// It ends open: opening again answers the current editor without an event.
			const Json probe = run("plugin.openEditor", {{"slot", slot}, {"floating", true}, {"scale", 1.0}});
			const Json probeDone = test::waitForJob(client, probe.at("job").at("id").get<uint64_t>());
			INFO(probeDone.dump());
			REQUIRE(probeDone.at("state") == "done");
			CHECK(probeDone.at("result").at("slot") == slot);
			CHECK(probeDone.at("result").at("floating") == false);
			CHECK(probeDone.at("result").at("width") == 640);
			CHECK(probeDone.at("result").at("height") == 480);
			CHECK(probeDone.at("result").at("canResize") == true);
			CHECK(noEvent("plugin.editorOpened", slot, std::chrono::milliseconds(100)));
			close();
		}

		// Removing the slot closes its editor once.
		open(false);
		run("plugin.remove", {{"slot", slot}});
		waitForEditorClosed();
		run("history.undo");
		test::waitForPlugin(client, slot);
		CHECK(noEvent("plugin.editorClosed", slot, std::chrono::milliseconds(100)));

		// Replacing the slot's plugin closes the old editor once and does not keep it open on the new plugin.
		open(true);
		run("project.load", {{"path", replacement}});
		waitForEditorClosed();
		CHECK(run("plugin.get", {{"slot", slot}}).at("slot").at("plugin") == "test:gain2");
		test::waitForPlugin(client, slot);
		open(false);
		close();
		run("project.load", {{"path", original}});
		test::waitForPlugin(client, slot);
		CHECK(run("plugin.get", {{"slot", slot}}).at("slot").at("plugin") == "test:gain");

		// A host crash closes the editor once; a close afterwards is a no-op and a reload sends no second close.
		open(false);
		const Json hosts = run("pluginhost.get");
		uint32_t process = 0;
		uint64_t instance = 0;
		for (const Json& host : hosts.at("hosts"))
			for (const Json& entry : host.at("instances"))
				if (entry.at("plugin") == "test:gain" && !entry.at("failed").get<bool>())
				{
					process = host.at("process").get<uint32_t>();
					instance = entry.at("instance").get<uint64_t>();
				}
		REQUIRE(process != 0);
		REQUIRE(instance != 0);
		REQUIRE(manager.kill(process));
		CHECK(eventually([&] { return !platform::processExists(process); }));
		const std::optional<Json> failed = test::waitForEvent(
			client, "plugin.failed", [](const Json& data) { return data.at("plugin") == "test:gain"; });
		REQUIRE(failed.has_value());
		waitForEditorClosed();
		const Json closedAfterCrash = run("plugin.closeEditor", {{"slot", slot}});
		const Json closedAfterCrashDone = test::waitForJob(client, closedAfterCrash.at("job").at("id").get<uint64_t>());
		INFO(closedAfterCrashDone.dump());
		REQUIRE(closedAfterCrashDone.at("state") == "done");
		CHECK(closedAfterCrashDone.at("result").at("slot") == slot);
		CHECK(noEvent("plugin.editorClosed", slot, std::chrono::milliseconds(100)));
		REQUIRE(run("pluginhost.reload", {{"instance", instance}}).at("instance") == instance);
		const std::optional<Json> recovered = test::waitForEvent(
			client, "plugin.recovered", [instance](const Json& data) { return data.at("instance") == instance; });
		REQUIRE(recovered.has_value());
		CHECK(noEvent("plugin.editorClosed", slot, std::chrono::milliseconds(100)));
		test::waitForPlugin(client, slot);
		open(true);
		close();
	}
}

TEST_CASE("a plugin's editor requests resize, show, hide and close its editor", "[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& manager = engine.pluginHosts();
	manager.setExecutable(GNUBASE_PLUGINHOST);
	manager.setDeadlines(patientOptions().deadlines);
	engine.setRenderPluginFactory(
		[&engine](const std::string& plugin, uint32_t channels, plugin::Host& host) -> std::unique_ptr<plugin::Plugin>
		{
			if (plugin == "builtin:gainPan")
				return processors::BuiltinFactory(channels).create(plugin, host);
			return engine.pluginHosts().loadHere(plugins::PluginRef{"test:editor", "", "GNUbase"}, &host);
		});
	const auto run = [&client](const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 100}, {"captureSeconds", 1}});
	const Json track = run("track.add", {{"type", "audio"}});
	const ObjectId channel = track.at("channel").at("id").get<ObjectId>();
	const ObjectId slot =
		run("plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id").get<ObjectId>();
	const test::TempDir dir;
	const std::string saved = (dir.path() / "editor-requests.dawproject").u8string();
	run("project.save", {{"path", saved}, {"embedMedia", false}});
	std::map<std::string, std::string> entries = test::readZip(saved);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& item : extension.at("project").at("slots"))
		if (item.at("id") == slot)
			item["plugin"] = "test:editor";
	entries["gnubase.json"] = extension.dump();
	const std::string loaded = (dir.path() / "editor-requests-test.dawproject").u8string();
	test::writeZip(loaded, entries);
	run("project.load", {{"path", loaded}});
	run("audio.updatePlugins");
	test::waitForPlugin(client, slot);
	const auto parameterListed = [&](const std::string& name)
	{
		const Json listed = run("parameter.list", {{"channel", channel}});
		return std::any_of(listed.at("parameters").begin(), listed.at("parameters").end(),
			[&](const Json& each) { return each.value("name", std::string()) == name; });
	};
	REQUIRE(eventually([&] { return parameterListed("Request"); }));
	const auto setParameter = [&](uint32_t parameter, double value)
	{
		run("parameter.set",
			{{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}}},
				{"value", value}});
	};
	const auto render = [&] { run("audio.render", {{"frames", 100}}); };
	// Whether no event named name for slot arrives within timeout, draining the messages up to it.
	const auto noEvent = [&client](const std::string& name, ObjectId onlySlot, std::chrono::milliseconds timeout)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (std::chrono::steady_clock::now() < deadline)
		{
			const std::optional<Message> message = client.wait(std::chrono::milliseconds(10));
			const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
			if (event != nullptr && event->name == name && event->data.contains("slot") &&
				event->data.at("slot") == onlySlot)
				return false;
		}
		return true;
	};
	const auto matchesSlot = [slot](const Json& data) { return data.contains("slot") && data.at("slot") == slot; };
	const auto waitEditorEvent = [&](const std::string& name)
	{
		const std::optional<Json> event = test::waitForEvent(client, name, matchesSlot);
		if (!event.has_value())
			throw std::runtime_error("no " + name + " event");
		return *event;
	};
	run("transport.play");
	for (const plugins::HostingMode mode : {plugins::HostingMode::Shared, plugins::HostingMode::PerVendor,
			 plugins::HostingMode::PerPlugin, plugins::HostingMode::PerInstance})
	{
		INFO(plugins::toString(mode));
		CHECK(manager.setMode(mode).get().empty());
		test::waitForPlugin(client, slot);

		const Json opened = run("plugin.openEditor", {{"slot", slot}, {"floating", true}, {"scale", 1.0}});
		const Json openedEvent = waitEditorEvent("plugin.editorOpened");
		CHECK(openedEvent.at("shown") == true);
		const Json openDone = test::waitForJob(client, opened.at("job").at("id").get<uint64_t>());
		REQUIRE(openDone.at("state") == "done");
		CHECK(openDone.at("result").at("shown") == true);

		// The plugin asks for a new size and the engine tracks it.
		setParameter(g_editorWidth, 801.0);
		setParameter(g_editorHeight, 601.0);
		render();
		setParameter(g_editorRequest, 1.0);
		render();
		const Json resized = waitEditorEvent("plugin.editorResized");
		CHECK(resized.at("width") == 801);
		CHECK(resized.at("height") == 601);
		const Json reopenedAfterResize = run("plugin.openEditor", {{"slot", slot}});
		const Json resizedDone = test::waitForJob(client, reopenedAfterResize.at("job").at("id").get<uint64_t>());
		REQUIRE(resizedDone.at("state") == "done");
		CHECK(resizedDone.at("result").at("width") == 801);
		CHECK(resizedDone.at("result").at("height") == 601);
		CHECK(resizedDone.at("result").at("shown") == true);

		// Hide and show change the tracked shown state and announce it once each.
		setParameter(g_editorRequest, 3.0);
		render();
		const Json hidden = waitEditorEvent("plugin.editorHidden");
		CHECK(hidden.at("slot") == slot);
		const Json reopenedWhileHidden = run("plugin.openEditor", {{"slot", slot}});
		const Json hiddenDone = test::waitForJob(client, reopenedWhileHidden.at("job").at("id").get<uint64_t>());
		REQUIRE(hiddenDone.at("state") == "done");
		CHECK(hiddenDone.at("result").at("shown") == false);
		setParameter(g_editorRequest, 2.0);
		render();
		const Json shown = waitEditorEvent("plugin.editorShown");
		CHECK(shown.at("slot") == slot);
		const Json reopenedWhileShown = run("plugin.openEditor", {{"slot", slot}});
		const Json shownDone = test::waitForJob(client, reopenedWhileShown.at("job").at("id").get<uint64_t>());
		REQUIRE(shownDone.at("state") == "done");
		CHECK(shownDone.at("result").at("shown") == true);

		// Keys the editor didn't handle reach the engine in order, with the slot, as plugin.editorKey events.
		setParameter(g_editorScancode, 44.0);
		setParameter(g_editorCharacter, 32.0);
		setParameter(g_editorModifiers, 6.0);
		setParameter(g_editorKeyFlags, 0.0);
		render();
		setParameter(g_editorRequest, 5.0);
		render();
		const Json keyDown = waitEditorEvent("plugin.editorKey");
		CHECK(keyDown.at("scancode") == 44);
		CHECK(keyDown.at("character") == 32);
		CHECK(keyDown.at("modifiers") == 6);
		CHECK(keyDown.at("down") == true);
		CHECK(keyDown.at("repeat") == false);
		setParameter(g_editorRequest, 0.0);
		render();
		setParameter(g_editorKeyFlags, 3.0);
		render();
		setParameter(g_editorRequest, 5.0);
		render();
		const Json keyUp = waitEditorEvent("plugin.editorKey");
		CHECK(keyUp.at("scancode") == 44);
		CHECK(keyUp.at("down") == false);
		CHECK(keyUp.at("repeat") == true);
		setParameter(g_editorRequest, 0.0);
		render();

		// The plugin closes its editor itself without destroying it; the engine hides and destroys the GUI, so opening
		// it again works.
		setParameter(g_editorDestroyed, 0.0);
		setParameter(g_editorRequest, 4.0);
		render();
		const Json closed = waitEditorEvent("plugin.editorClosed");
		CHECK(closed.at("slot") == slot);
		const Json closedAgain = run("plugin.closeEditor", {{"slot", slot}});
		const Json closeDone = test::waitForJob(client, closedAgain.at("job").at("id").get<uint64_t>());
		REQUIRE(closeDone.at("state") == "done");
		CHECK(closeDone.at("result").at("slot") == slot);
		const Json reopened = run("plugin.openEditor", {{"slot", slot}, {"floating", false}, {"scale", 1.0}});
		const Json reopenedEvent = waitEditorEvent("plugin.editorOpened");
		CHECK(reopenedEvent.at("floating") == false);
		CHECK(reopenedEvent.at("width") == 640);
		CHECK(reopenedEvent.at("height") == 480);
		const Json reopenDone = test::waitForJob(client, reopened.at("job").at("id").get<uint64_t>());
		REQUIRE(reopenDone.at("state") == "done");
		CHECK(reopenDone.at("result").at("width") == 640);
		CHECK(reopenDone.at("result").at("height") == 480);

		// The plugin reports that it destroyed its editor itself; the engine still destroys the GUI, so opening it
		// again works.
		setParameter(g_editorDestroyed, 1.0);
		setParameter(g_editorRequest, 4.0);
		render();
		const Json destroyedClosed = waitEditorEvent("plugin.editorClosed");
		CHECK(destroyedClosed.at("slot") == slot);
		const Json reopenedAfterDestroyed =
			run("plugin.openEditor", {{"slot", slot}, {"floating", true}, {"scale", 1.0}});
		const Json reopenedAfterDestroyedEvent = waitEditorEvent("plugin.editorOpened");
		CHECK(reopenedAfterDestroyedEvent.at("floating") == true);
		CHECK(reopenedAfterDestroyedEvent.at("width") == 640);
		CHECK(reopenedAfterDestroyedEvent.at("height") == 480);
		const Json reopenedAfterDestroyedDone =
			test::waitForJob(client, reopenedAfterDestroyed.at("job").at("id").get<uint64_t>());
		REQUIRE(reopenedAfterDestroyedDone.at("state") == "done");
		CHECK(reopenedAfterDestroyedDone.at("result").at("width") == 640);
		CHECK(reopenedAfterDestroyedDone.at("result").at("height") == 480);

		const Json closedByCommand = run("plugin.closeEditor", {{"slot", slot}});
		waitEditorEvent("plugin.editorClosed");
		REQUIRE(test::waitForJob(client, closedByCommand.at("job").at("id").get<uint64_t>()).at("state") == "done");
		setParameter(g_editorRequest, 0.0);
		render();

		// A key of a closed editor is ignored: no plugin.editorKey is announced for it.
		setParameter(g_editorScancode, 99.0);
		setParameter(g_editorKeyFlags, 0.0);
		render();
		setParameter(g_editorRequest, 5.0);
		render();
		CHECK(noEvent("plugin.editorKey", slot, std::chrono::milliseconds(100)));
		setParameter(g_editorRequest, 0.0);
		render();
		setParameter(g_editorScancode, 44.0);
		render();
	}

	// Without a scale of its own, plugin.openEditor gives the editor the user's UI scale.
	setParameter(g_editorScale, 1.0);
	render();
	run("settings.set", {{"key", "ui.scale"}, {"value", 1.5}});
	const Json scaled = run("plugin.openEditor", {{"slot", slot}, {"floating", true}});
	const Json scaledDone = test::waitForJob(client, scaled.at("job").at("id").get<uint64_t>());
	REQUIRE(scaledDone.at("state") == "done");
	CHECK(scaledDone.at("result").at("width") == 960);
	CHECK(scaledDone.at("result").at("height") == 720);
}

TEST_CASE("plugin editor events arrive in the order the open and close commands were sent", "[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& manager = engine.pluginHosts();
	manager.setExecutable(GNUBASE_PLUGINHOST);
	manager.setDeadlines(patientOptions().deadlines);
	engine.setRenderPluginFactory(
		[&engine](const std::string& plugin, uint32_t channels, plugin::Host& host) -> std::unique_ptr<plugin::Plugin>
		{
			if (plugin == "builtin:gainPan")
				return processors::BuiltinFactory(channels).create(plugin, host);
			return engine.pluginHosts().loadHere(plugins::PluginRef{"test:gain", "", "GNUbase"}, &host);
		});
	const auto run = [&client](const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	};
	run("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	const Json track = run("track.add", {{"type", "audio"}});
	const ObjectId channel = track.at("channel").at("id").get<ObjectId>();
	const ObjectId slot =
		run("plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id").get<ObjectId>();
	const test::TempDir dir;
	const std::string saved = (dir.path() / "order.dawproject").u8string();
	run("project.save", {{"path", saved}, {"embedMedia", false}});
	std::map<std::string, std::string> entries = test::readZip(saved);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& item : extension.at("project").at("slots"))
		if (item.at("id") == slot)
			item["plugin"] = "test:gain";
	entries["gnubase.json"] = extension.dump();
	const std::string loaded = (dir.path() / "order-test.dawproject").u8string();
	test::writeZip(loaded, entries);
	run("project.load", {{"path", loaded}});
	run("audio.updatePlugins");
	test::waitForPlugin(client, slot);

	// Each command is a job of its own that announces its event when the plugin has done it, and nothing keeps the
	// jobs of two commands sent without waiting from announcing out of order.
	constexpr size_t pairs = 100;
	for (size_t i = 0; i < pairs; ++i)
	{
		run("plugin.openEditor", {{"slot", slot}, {"floating", true}});
		run("plugin.closeEditor", {{"slot", slot}});
	}
	std::vector<std::string> announced;
	const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	auto quietSince = std::chrono::steady_clock::now();
	while (std::chrono::steady_clock::now() < until &&
		(announced.size() < 2 * pairs ||
			std::chrono::steady_clock::now() < quietSince + std::chrono::milliseconds(200)))
	{
		const std::optional<Message> message = client.wait(std::chrono::milliseconds(20));
		const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
		if (event != nullptr && (event->name == "plugin.editorOpened" || event->name == "plugin.editorClosed") &&
			event->data.at("slot") == slot)
		{
			announced.push_back(event->name);
			quietSince = std::chrono::steady_clock::now();
		}
	}
	std::vector<std::string> expected;
	for (size_t i = 0; i < pairs; ++i)
	{
		expected.emplace_back("plugin.editorOpened");
		expected.emplace_back("plugin.editorClosed");
	}
	CHECK(announced == expected);
}

TEST_CASE("voices, context menus and track info pass through a host process in every hosting mode", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	EngineHost engineHost;
	engineHost.track = {"Drums", 0x336699, 3, false};
	engineHost.hasTrackInfo = true;
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.load({"test:stall", "", "GNUbase"}, &engineHost).get();
	REQUIRE(remote);
	REQUIRE(remote->activate(g_sampleRate, 1, g_maxFrames));

	const auto check = [&]
	{
		auto* voices = plugin::extension<plugin::Voices>(*remote);
		REQUIRE(voices != nullptr);
		plugin::VoiceInfo voiceInfo;
		REQUIRE(voices->voiceInfo(voiceInfo));
		CHECK(voiceInfo.voiceCount == 16);
		CHECK(voiceInfo.voiceCapacity == 32);

		auto* menu = plugin::extension<plugin::ContextMenu>(*remote);
		REQUIRE(menu != nullptr);
		std::vector<plugin::MenuItem> items;
		REQUIRE(menu->populateContextMenu(plugin::g_noParam, items));
		REQUIRE(items.size() == 3);
		CHECK(items[0].kind == plugin::MenuItem::Kind::Entry);
		CHECK(items[0].action == 1);
		CHECK(items[0].label == "Reset Value");
		CHECK(items[1].kind == plugin::MenuItem::Kind::Separator);
		CHECK(items[2].action == 2);
		items.clear();
		REQUIRE(menu->populateContextMenu(g_value, items));
		REQUIRE(items.size() == 1);
		CHECK(items[0].action == 3);

		// The engine tells the plugin its channel changed; the plugin reads HostTrackInfo through the stub.
		auto* listener = plugin::extension<plugin::TrackInfoListener>(*remote);
		REQUIRE(listener != nullptr);
		listener->trackInfoChanged();
		CHECK(eventually([&] { return savedValue(*remote, "test:stall", g_trackChannels) == 3.0; }));
	};
	check(); // per vendor, the default
	for (const plugins::HostingMode mode : {plugins::HostingMode::Shared, plugins::HostingMode::PerVendor,
			 plugins::HostingMode::PerPlugin, plugins::HostingMode::PerInstance})
	{
		INFO(plugins::toString(mode));
		CHECK(manager.setMode(mode).get().empty());
		check();
	}

	// A menu action changes the plugin, and an unknown one does nothing.
	auto* menu = plugin::extension<plugin::ContextMenu>(*remote);
	REQUIRE(menu != nullptr);
	REQUIRE(menu->performContextMenuAction(plugin::g_noParam, 1));
	CHECK(savedValue(*remote, "test:stall", g_value) == 0.0);
	REQUIRE(menu->performContextMenuAction(plugin::g_noParam, 2));
	CHECK(savedValue(*remote, "test:stall", g_value) == 1.0);
	CHECK(!menu->performContextMenuAction(plugin::g_noParam, 99));

	// The same through the plugin in process.
	LocalHost localHost;
	localHost.track = engineHost.track;
	localHost.hasTrackInfo = true;
	std::unique_ptr<plugin::Plugin> local = localPlugin("test:stall", localHost);
	REQUIRE(local->activate(g_sampleRate, 1, g_maxFrames));
	auto* localVoices = plugin::extension<plugin::Voices>(*local);
	REQUIRE(localVoices != nullptr);
	plugin::VoiceInfo localInfo;
	plugin::VoiceInfo hostedInfo;
	REQUIRE(plugin::extension<plugin::Voices>(*remote)->voiceInfo(hostedInfo));
	REQUIRE(localVoices->voiceInfo(localInfo));
	CHECK(localInfo.voiceCount == hostedInfo.voiceCount);
	CHECK(localInfo.voiceCapacity == hostedInfo.voiceCapacity);
	auto* localMenu = plugin::extension<plugin::ContextMenu>(*local);
	REQUIRE(localMenu != nullptr);
	std::vector<plugin::MenuItem> hostedItems;
	std::vector<plugin::MenuItem> localItems;
	REQUIRE(menu->populateContextMenu(plugin::g_noParam, hostedItems));
	REQUIRE(localMenu->populateContextMenu(plugin::g_noParam, localItems));
	REQUIRE(localItems.size() == hostedItems.size());
	for (size_t i = 0; i < localItems.size(); ++i)
	{
		CHECK(localItems[i].kind == hostedItems[i].kind);
		CHECK(localItems[i].action == hostedItems[i].action);
		CHECK(localItems[i].label == hostedItems[i].label);
	}
	REQUIRE(localMenu->performContextMenuAction(plugin::g_noParam, 2));
	CHECK(valueOf(*local, g_value) == 1.0);
	plugin::extension<plugin::TrackInfoListener>(*local)->trackInfoChanged();
	CHECK(valueOf(*local, g_trackChannels) == 3.0);
}

TEST_CASE(
	"a remote plugin's voice info change reaches the engine, and a track change reaches the plugin", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	EngineHost engineHost;
	engineHost.track = {"Lead", 0x123456, 5, false};
	engineHost.hasTrackInfo = true;
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.load({"test:stall", "", "GNUbase"}, &engineHost).get();
	REQUIRE(remote);
	// The track info came with the plugin's creation: it read it in init().
	CHECK(savedValue(*remote, "test:stall", g_trackChannels) == 5.0);
	REQUIRE(remote->activate(g_sampleRate, 1, g_maxFrames));

	plugin::VoiceInfo info;
	REQUIRE(plugin::extension<plugin::Voices>(*remote)->voiceInfo(info));
	CHECK(info.voiceCount == 16);

	// The plugin reports another voice count and asks its host to read it again.
	flush(*remote, {paramEvent(g_voiceCount, 4.0)});
	CHECK(eventually([&] { return engineHost.voiceChanges.load() > 0; }));
	REQUIRE(plugin::extension<plugin::Voices>(*remote)->voiceInfo(info));
	CHECK(info.voiceCount == 4);

	// The channel changed: the plugin reads the new track info.
	engineHost.track.channelCount = 6;
	plugin::extension<plugin::TrackInfoListener>(*remote)->trackInfoChanged();
	CHECK(eventually([&] { return savedValue(*remote, "test:stall", g_trackChannels) == 6.0; }));

	// A change the plugin hasn't heard of yet, e.g. one made while it moves, reaches its new instance after the move.
	engineHost.track.channelCount = 7;
	const uint32_t process = remote->host()->processId();
	REQUIRE(manager.setMode(plugins::HostingMode::PerInstance).get().empty());
	CHECK(remote->host()->processId() != process);
	CHECK(eventually([&] { return savedValue(*remote, "test:stall", g_trackChannels) == 7.0; }));
}

TEST_CASE("audio port requests and activation pass through a host process", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:stall", "", "GNUbase"});
	plugin::remote::RemotePlugin& plugin = *remote;

	auto* configurable = plugin::extension<plugin::ConfigurableAudioPorts>(plugin);
	REQUIRE(configurable != nullptr);
	std::vector<plugin::AudioPortRequest> requests = {
		{true, 0, 1, plugin::ChannelLayout::Mono, 0}, {false, 0, 1, plugin::ChannelLayout::Mono, 0}};
	REQUIRE(configurable->applyAudioPortRequests(requests));
	// The proxy reads the ports again at once, so an activation that follows has the new layout.
	plugin::AudioPortInfo info;
	REQUIRE(plugin.audioPortInfo(false, 0, info));
	CHECK(info.channelCount == 1);
	CHECK(info.layout == plugin::ChannelLayout::Mono);
	REQUIRE(plugin.audioPortInfo(true, 0, info));
	CHECK(info.channelCount == 1);
	REQUIRE(plugin.activate(g_sampleRate, 1, g_maxFrames));
	REQUIRE(plugin.audioPortInfo(false, 0, info));
	CHECK(info.channelCount == 1);
	plugin.deactivate();

	// A layout it can't take is refused, and nothing changes.
	const std::vector<plugin::AudioPortRequest> refused = {{false, 0, 6, plugin::ChannelLayout::Surround, 0x3f}};
	CHECK(!configurable->applyAudioPortRequests(refused));
	REQUIRE(plugin.audioPortInfo(false, 0, info));
	CHECK(info.channelCount == 1);

	// Back to stereo, so the graph's stereo input fits.
	requests = {{true, 0, 2, plugin::ChannelLayout::Stereo, 0}, {false, 0, 2, plugin::ChannelLayout::Stereo, 0}};
	REQUIRE(configurable->applyAudioPortRequests(requests));
	REQUIRE(plugin.audioPortInfo(false, 0, info));
	CHECK(info.channelCount == 2);

	auto* activation = plugin::extension<plugin::AudioPortsActivation>(plugin);
	REQUIRE(activation != nullptr);
	CHECK(activation->audioPortsActivatableWhileProcessing());
	REQUIRE(activation->setAudioPortActive(true, 0, true));
	CHECK(savedValue(plugin, "test:stall", g_sidechain) == 1.0);

	// While it processes, the switch goes with the next block.
	SlotGraph graph(std::move(remote));
	Noise noise;
	graph.render(noise.block(64));
	REQUIRE(activation->setAudioPortActiveWhileProcessing(true, 0, false));
	graph.render(noise.block(64));
	CHECK(eventually([&] { return savedValue(plugin, "test:stall", g_sidechain) == 0.0; }));
	REQUIRE(activation->setAudioPortActiveWhileProcessing(true, 0, true));
	graph.render(noise.block(64));
	CHECK(eventually([&] { return savedValue(plugin, "test:stall", g_sidechain) == 1.0; }));

	// The same through the plugin in process.
	LocalHost localHost;
	std::unique_ptr<plugin::Plugin> local = localPlugin("test:stall", localHost);
	auto* localConfigurable = plugin::extension<plugin::ConfigurableAudioPorts>(*local);
	REQUIRE(localConfigurable != nullptr);
	requests = {{true, 0, 1, plugin::ChannelLayout::Mono, 0}, {false, 0, 1, plugin::ChannelLayout::Mono, 0}};
	REQUIRE(localConfigurable->applyAudioPortRequests(requests));
	REQUIRE(plugin::extension<plugin::AudioPorts>(*local)->audioPortInfo(false, 0, info));
	CHECK(info.channelCount == 1);
	auto* localActivation = plugin::extension<plugin::AudioPortsActivation>(*local);
	REQUIRE(localActivation != nullptr);
	CHECK(localActivation->audioPortsActivatableWhileProcessing());
	REQUIRE(localActivation->setAudioPortActive(true, 0, true));
	CHECK(valueOf(*local, g_sidechain) == 1.0);
}

TEST_CASE("side-chain commands switch inactive-by-default ports and undo restores them", "[integration]")
{
	for (const bool whileProcessing : {false, true})
	{
		CAPTURE(whileProcessing);
		const std::string name = whileProcessing ? "sidechainprobelive" : "sidechainprobe";
		const std::string id = "test:" + name;
		Engine engine;
		engine.pluginHosts().setExecutable(GNUBASE_PLUGINHOST);
		engine.pluginHosts().setDeadlines(patientOptions().deadlines);
		plugin::Descriptor descriptor;
		descriptor.id = id;
		descriptor.format = "test";
		descriptor.name = name;
		descriptor.features = {"audio-effect"};
		engine.pluginManager().noteLoaded({id, "", "GNUbase"}, descriptor);
		Client client(engine);
		const auto run = [&](const char* command, Json args = Json::object())
		{
			const Result result = client.call(command, std::move(args));
			INFO(command << ": " << result.error);
			REQUIRE(result.ok());
			return result.value;
		};
		run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
		const Json sourceTrack = run("track.add", {{"type", "audio"}});
		const Json source = sourceTrack.at("channel").at("id");
		const Json track = sourceTrack.at("track").at("id");
		const Json channel = run("track.add", {{"type", "audio"}}).at("channel").at("id");
		const Json slot = run("plugin.insert", {{"channel", channel}, {"plugin", id}}).at("slot").at("id");
		const test::TempDir dir;
		const auto audioPath = dir.path() / "source.wav";
		test::Audio audio;
		audio.channels = 2;
		audio.samples.assign(size_t{2} * 4800, 0.5f);
		test::writeWav(audioPath, audio);
		const Json media = run("media.add", {{"path", audioPath.u8string()}}).at("media").at("id");
		const Json clip = run("clip.add", {{"media", media}}).at("clip").at("id");
		run("track.set", {{"track", track}, {"timeBase", "linear"}});
		run("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 4800}});
		run("channel.set", {{"channel", source}, {"output", 0}});
		run("transport.play");
		const std::string path = (dir.path() / "ports.dawproject").u8string();
		constexpr int frames = 256;
		int captured = 0;
		const auto render = [&]()
		{
			run("audio.render", {{"frames", frames}});
			const Json data = run("audio.capture", {{"channel", 0}, {"start", captured}, {"frames", frames}});
			captured += frames;
			return data.at("samples").back().get<double>();
		};
		const auto check = [&](bool enabled)
		{
			test::waitForPlugin(client, slot);
			CHECK(render() == (enabled ? 0.5 : 0.0));
			run("project.save", {{"path", path}});
			const Json project = Json::parse(test::readZip(path).at("gnubase.json")).at("project");
			const auto state = fromBase64(project.at("slots").at(0).at("state").get<std::string>());
			REQUIRE(state.has_value());
			LocalHost host;
			const auto probe = pluginFromState(id, host, *state);
			CHECK(valueOf(*probe, g_sidechain) == (enabled ? 1.0 : 0.0));
			if (whileProcessing)
				CHECK(valueOf(*probe, g_portMask) == (enabled ? 0.0 : 1.0));
		};
		// Start processing before changing the port, so the live-capable plugin must switch it on the audio path.
		test::waitForPlugin(client, slot);
		CHECK(render() == 0.0);
		if (whileProcessing)
			run("channel.set", {{"channel", source}, {"output", slot}});
		else
			run("plugin.set", {{"slot", slot}, {"sideChain", Json::array({{{"channel", source}}})}});
		CHECK(run("plugin.sideChainRouting", {{"slot", slot}}).at("enabled") == true);
		check(true);
		run("plugin.set", {{"slot", slot}, {"sideChainEnabled", false}});
		check(false);
		run("plugin.set", {{"slot", slot}, {"sideChainEnabled", true}});
		check(true);
		run("history.undo");
		check(false);
		run("history.undo");
		check(true);
	}
}

TEST_CASE("removing the last side-chain connection leaves the ports on without a restart", "[unit]")
{
	LocalHost host;
	std::unique_ptr<plugin::Plugin> local = localPlugin("test:sidechainprobe", host);
	plugins::PluginSlot slot(std::move(local));
	// Switching on from automatic changes the ports: a plugin that can't switch while processing restarts.
	CHECK(slot.setSideChainEnabled(true));
	CHECK(!slot.setSideChainEnabled(std::nullopt)); // on -> automatic: the ports stay on
	// Off and back on again change them, so they still need the restart.
	CHECK(slot.setSideChainEnabled(false));
	CHECK(slot.setSideChainEnabled(std::nullopt));
	CHECK(slot.setSideChainEnabled(true));
}

TEST_CASE("a side-chain port switch refused during processing is retried", "[unit]")
{
	LocalHost host;
	std::unique_ptr<plugin::Plugin> local = localPlugin("test:sidechainprobelive", host);
	plugin::Plugin& probe = *local;
	SlotGraph graph(std::move(local));
	const std::vector<float> input(64, 0.5f);
	graph.render(input, {parameter(0, g_refusePort, 1.0)});
	CHECK(!graph.slot().setSideChainEnabled(true));
	graph.render(input);
	CHECK(valueOf(probe, g_sidechain) == 0.0);
	graph.render(input);
	CHECK(valueOf(probe, g_sidechain) == 1.0);
}

TEST_CASE("a side-chain switch missed by a failed host is applied after reload", "[integration]")
{
	Engine engine;
	plugins::HostManager& manager = engine.pluginHosts();
	manager.setExecutable(GNUBASE_PLUGINHOST);
	const std::string id = "test:sidechainprobe";
	auto remote = createRemote(manager, {id, "", "GNUbase"});
	const uint64_t instance = manager.instanceOf(*remote);
	plugin::remote::RemotePlugin& proxy = *remote;
	plugins::PluginSlot slot(std::move(remote));
	REQUIRE(slot.setSideChainEnabled(false));
	REQUIRE(slot.activate(g_sampleRate, g_maxFrames));
	REQUIRE(savedValue(proxy, id, g_sidechain) == 0.0);
	REQUIRE(manager.kill(proxy.host()->processId()));
	REQUIRE(eventually([&] { return proxy.failure() != plugin::remote::Failure::None; }));
	slot.deactivate();
	REQUIRE(slot.setSideChainEnabled(true));
	REQUIRE(!slot.activate(g_sampleRate, g_maxFrames));
	REQUIRE(manager.reloadInstance(instance).empty());
	REQUIRE(eventually([&] { return proxy.failure() == plugin::remote::Failure::None; }));
	REQUIRE(slot.activate(g_sampleRate, g_maxFrames));
	CHECK(savedValue(proxy, id, g_sidechain) == 1.0);
}

TEST_CASE("a remote plugin keeps its port layout, switched ports and track info when it moves or is reloaded",
	"[integration]")
{
	Engine engine;
	plugins::HostManager& manager = engine.pluginHosts();
	manager.setExecutable(GNUBASE_PLUGINHOST);
	EngineHost engineHost;
	engineHost.track = {"Bass", 0x654321, 1, false};
	engineHost.hasTrackInfo = true;
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.create({"test:stall", "", "GNUbase"}, &engineHost);
	REQUIRE(remote->init());
	const uint64_t instance = manager.instanceOf(*remote);
	const std::vector<plugin::AudioPortRequest> mono = {
		{true, 0, 1, plugin::ChannelLayout::Mono, 0}, {false, 0, 1, plugin::ChannelLayout::Mono, 0}};
	REQUIRE(plugin::extension<plugin::ConfigurableAudioPorts>(*remote)->applyAudioPortRequests(mono));
	REQUIRE(plugin::extension<plugin::AudioPortsActivation>(*remote)->setAudioPortActive(true, 0, true));

	// The instance in the new process has the mono layout and the side-chain on, and activates with them.
	const auto check = [&]
	{
		for (const bool input : {true, false})
		{
			plugin::AudioPortInfo info;
			REQUIRE(remote->audioPortInfo(input, 0, info));
			CHECK(info.channelCount == 1);
			CHECK(info.layout == plugin::ChannelLayout::Mono);
		}
		CHECK(savedValue(*remote, "test:stall", g_sidechain) == 1.0);
		REQUIRE(remote->activate(g_sampleRate, 1, g_maxFrames));
		remote->deactivate();
	};
	check();
	for (const plugins::HostingMode mode : {plugins::HostingMode::Shared, plugins::HostingMode::PerVendor,
			 plugins::HostingMode::PerPlugin, plugins::HostingMode::PerInstance})
	{
		INFO(plugins::toString(mode));
		CHECK(manager.setMode(mode).get().empty());
		check();
	}

	// A reload after a crash brings the same back, and the plugin hears the track info as it is now, after the
	// state it was saved with.
	engineHost.track.channelCount = 2;
	REQUIRE(manager.kill(remote->host()->processId()));
	REQUIRE(eventually([&] { return remote->failure() != plugin::remote::Failure::None; }));
	REQUIRE(manager.reloadInstance(instance).empty());
	REQUIRE(eventually([&] { return remote->failure() == plugin::remote::Failure::None; }));
	check();
	CHECK(savedValue(*remote, "test:stall", g_trackChannels) == 2.0);
}

namespace
{
	// Which thread a test pretends to be on.
	class CheckThreads final : public plugin::ThreadCheck
	{
	public:
		bool isMainThread() const noexcept override { return !audio; }
		bool isAudioThread() const noexcept override { return audio; }

		bool audio = false;
	};

	void countCheckedViolation(const char* /*message*/, void* context) noexcept
	{
		++*static_cast<int*>(context);
	}
}

TEST_CASE("a checked plugin checks the note ports, note names and render extensions", "[unit]")
{
	LocalHost host;
	CheckThreads threads;
	int handled = 0;
	std::unique_ptr<plugin::Plugin> core = testformat::createTestPlugin("test:synth", host);
	REQUIRE(core);
	plugin::CheckedPlugin checked(std::move(core), threads, &countCheckedViolation, &handled);
	REQUIRE(checked.init());

	auto* ports = plugin::extension<plugin::NotePorts>(checked);
	REQUIRE(ports != nullptr);
	CHECK(ports->notePortCount(true) == 1);
	plugin::NotePortInfo info;
	CHECK(ports->notePortInfo(true, 0, info));
	CHECK(info.name == "Notes");
	auto* names = plugin::extension<plugin::NoteNames>(checked);
	REQUIRE(names != nullptr);
	CHECK(names->noteNames().size() == 2);
	auto* render = plugin::extension<plugin::Render>(checked);
	REQUIRE(render != nullptr);
	CHECK(!render->hasHardRealtimeRequirement());

	// On the audio thread each call is refused and reported, in place of the plugin's own.
	const uint32_t violations = checked.violations();
	threads.audio = true;
	CHECK(ports->notePortCount(true) == 0);
	CHECK(!ports->notePortInfo(true, 0, info));
	CHECK(names->noteNames().empty());
	CHECK(!render->hasHardRealtimeRequirement());
	CHECK(checked.violations() == violations + 4);
	CHECK(handled == 4);
	threads.audio = false;
}

TEST_CASE("a checked plugin checks the remote controls extension", "[unit]")
{
	LocalHost host;
	CheckThreads threads;
	int handled = 0;
	std::unique_ptr<plugin::Plugin> core = testformat::createTestPlugin("test:synth", host);
	REQUIRE(core);
	plugin::CheckedPlugin checked(std::move(core), threads, &countCheckedViolation, &handled);
	REQUIRE(checked.init());

	auto* controls = plugin::extension<plugin::RemoteControls>(checked);
	REQUIRE(controls != nullptr);
	const std::vector<plugin::RemoteControlsPage> pages = controls->remoteControlsPages();
	REQUIRE(pages.size() == 1);
	CHECK(pages[0].section == "Main");
	CHECK(pages[0].name == "Macros");
	CHECK(pages[0].pageId == 7);
	CHECK(pages[0].params[0] == 1);
	CHECK(pages[0].params[1] == 2);
	CHECK(pages[0].params[2] == plugin::g_noParam);

	// On the audio thread the call is refused and reported, in place of the plugin's own.
	const uint32_t violations = checked.violations();
	threads.audio = true;
	CHECK(controls->remoteControlsPages().empty());
	CHECK(checked.violations() == violations + 1);
	CHECK(handled == 1);
	threads.audio = false;
}

TEST_CASE("a checked plugin checks the gui extension", "[unit]")
{
	LocalHost host;
	CheckThreads threads;
	int handled = 0;
	std::unique_ptr<plugin::Plugin> core = testformat::createTestPlugin("test:synth", host);
	REQUIRE(core);
	plugin::CheckedPlugin checked(std::move(core), threads, &countCheckedViolation, &handled);
	REQUIRE(checked.init());

	auto* gui = plugin::extension<plugin::Gui>(checked);
	REQUIRE(gui != nullptr);
	CHECK(gui->guiIsApiSupported(plugin::WindowApi::Win32, false));
	CHECK(gui->guiCreate(plugin::WindowApi::Win32, false));
	CHECK(gui->guiSetScale(1.0));
	CHECK(gui->guiShow());

	// On the audio thread each call is refused and reported, in place of the plugin's own.
	const uint32_t violations = checked.violations();
	threads.audio = true;
	uint32_t width = 10;
	uint32_t height = 20;
	CHECK(!gui->guiIsApiSupported(plugin::WindowApi::Win32, false));
	CHECK(!gui->guiCreate(plugin::WindowApi::Win32, false));
	gui->guiDestroy();
	CHECK(!gui->guiSetScale(1.0));
	CHECK(!gui->guiSize(width, height));
	CHECK(!gui->guiCanResize());
	CHECK(!gui->guiAdjustSize(width, height));
	CHECK(!gui->guiSetSize(100, 100));
	CHECK(!gui->guiSetParent({plugin::WindowApi::Win32, 1, {}}));
	CHECK(!gui->guiSetTransient({plugin::WindowApi::Wayland, 0, "x"}));
	CHECK(!gui->guiShow());
	CHECK(!gui->guiHide());
	CHECK(checked.violations() == violations + 12);
	CHECK(handled == 12);
	threads.audio = false;

	// The refused calls changed nothing: the editor is still open.
	CHECK(gui->guiSize(width, height));
	CHECK(width == 640);
	CHECK(height == 480);
	CHECK(gui->guiHide());
	gui->guiDestroy();
	CHECK(!gui->guiCanResize());
}

TEST_CASE("a checked plugin checks the voices, context menu, track info and audio port extensions", "[unit]")
{
	LocalHost host;
	CheckThreads threads;
	int handled = 0;
	std::unique_ptr<plugin::Plugin> core = testformat::createTestPlugin("test:stall", host);
	REQUIRE(core);
	plugin::CheckedPlugin checked(std::move(core), threads, &countCheckedViolation, &handled);
	REQUIRE(checked.init());

	// Main thread, inactive: the port calls work.
	auto* configurable = plugin::extension<plugin::ConfigurableAudioPorts>(checked);
	REQUIRE(configurable != nullptr);
	const std::vector<plugin::AudioPortRequest> requests = {{false, 0, 1, plugin::ChannelLayout::Mono, 0}};
	CHECK(configurable->applyAudioPortRequests(requests));
	auto* activation = plugin::extension<plugin::AudioPortsActivation>(checked);
	REQUIRE(activation != nullptr);
	CHECK(activation->audioPortsActivatableWhileProcessing());
	CHECK(activation->setAudioPortActive(true, 0, true));
	auto* menu = plugin::extension<plugin::ContextMenu>(checked);
	REQUIRE(menu != nullptr);
	std::vector<plugin::MenuItem> items;
	CHECK(menu->populateContextMenu(plugin::g_noParam, items));
	CHECK(menu->performContextMenuAction(plugin::g_noParam, 1));
	auto* popup = plugin::extension<plugin::MenuPopup>(checked);
	REQUIRE(popup != nullptr);
	popup->hostMenuClosed(1, true, 2);
	CHECK(valueOf(checked, g_value) == 1.0);

	// Voices are for an active plugin only.
	auto* voices = plugin::extension<plugin::Voices>(checked);
	REQUIRE(voices != nullptr);
	auto* listener = plugin::extension<plugin::TrackInfoListener>(checked);
	REQUIRE(listener != nullptr);
	listener->trackInfoChanged();
	plugin::VoiceInfo voiceInfo;
	uint32_t violations = checked.violations();
	CHECK(!voices->voiceInfo(voiceInfo));
	CHECK(checked.violations() == violations + 1);
	REQUIRE(checked.activate(g_sampleRate, 1, g_maxFrames));
	CHECK(voices->voiceInfo(voiceInfo));

	// On the audio thread each main-thread call is refused and reported; the audio-thread one goes through.
	violations = checked.violations();
	threads.audio = true;
	CHECK(!configurable->applyAudioPortRequests(requests));
	CHECK(!activation->audioPortsActivatableWhileProcessing());
	CHECK(!activation->setAudioPortActive(true, 0, true));
	CHECK(!voices->voiceInfo(voiceInfo));
	CHECK(!menu->populateContextMenu(plugin::g_noParam, items));
	CHECK(!menu->performContextMenuAction(plugin::g_noParam, 1));
	popup->hostMenuClosed(1, true, 1);
	listener->trackInfoChanged();
	CHECK(activation->setAudioPortActiveWhileProcessing(true, 0, true));
	CHECK(checked.violations() == violations + 8);
	threads.audio = false;

	// And the audio-thread call on the main thread is refused too.
	violations = checked.violations();
	CHECK(!activation->setAudioPortActiveWhileProcessing(true, 0, true));
	CHECK(checked.violations() == violations + 1);
	CHECK(static_cast<uint32_t>(handled) == violations + 1);
	checked.deactivate();
}

TEST_CASE("a checked plugin checks the presets, key switches, low-latency and core extensions", "[unit]")
{
	LocalHost host;
	CheckThreads threads;
	int handled = 0;
	std::unique_ptr<plugin::Plugin> core = testformat::createTestPlugin("test:gain", host);
	REQUIRE(core);
	plugin::CheckedPlugin checked(std::move(core), threads, &countCheckedViolation, &handled);
	REQUIRE(checked.init());

	auto* ports = plugin::extension<plugin::AudioPorts>(checked);
	REQUIRE(ports != nullptr);
	plugin::AudioPortInfo portInfo;
	CHECK(ports->audioPortInfo(false, 0, portInfo));
	auto* params = plugin::extension<plugin::Params>(checked);
	REQUIRE(params != nullptr);
	CHECK(params->paramCount() == 1);
	auto* state = plugin::extension<plugin::State>(checked);
	REQUIRE(state != nullptr);
	std::vector<uint8_t> data;
	CHECK(state->saveState(data, plugin::StateContext::Project));
	CHECK(!data.empty());
	auto* presets = plugin::extension<plugin::Presets>(checked);
	REQUIRE(presets != nullptr);
	CHECK(presets->presets().size() == 3);
	auto* keys = plugin::extension<plugin::KeySwitches>(checked);
	REQUIRE(keys != nullptr);
	CHECK(keys->keySwitches().empty());
	auto* low = plugin::extension<plugin::LowLatency>(checked);
	REQUIRE(low != nullptr);
	CHECK(!low->lowLatency());
	CHECK(low->setLowLatency(true));
	CHECK(low->lowLatency());
	CHECK(low->setLowLatency(false));
	auto* tail = plugin::extension<plugin::Tail>(checked);
	REQUIRE(tail != nullptr);
	CHECK(tail->tail() == 0);
	auto* latency = plugin::extension<plugin::Latency>(checked);
	REQUIRE(latency != nullptr);
	uint32_t violations = checked.violations();
	CHECK(latency->latency() == 0); // only while active
	CHECK(checked.violations() == violations + 1);

	// On the audio thread the main-thread calls are refused and reported.
	violations = checked.violations();
	threads.audio = true;
	CHECK(ports->audioPortCount(true) == 0);
	CHECK(params->paramCount() == 0);
	data.clear();
	CHECK(!state->saveState(data, plugin::StateContext::Project));
	CHECK(presets->presets().empty());
	CHECK(!presets->loadPreset({}));
	CHECK(keys->keySwitches().empty());
	CHECK(!low->setLowLatency(true));
	CHECK(!low->lowLatency());
	CHECK(checked.violations() == violations + 8);
	threads.audio = false;
	CHECK(static_cast<uint32_t>(handled) == violations + 8);

	// LowLatency only changes while inactive, latency is read while active, and flushParams follows the lifecycle.
	REQUIRE(checked.activate(g_sampleRate, 1, g_maxFrames));
	CHECK(!low->setLowLatency(true));
	CHECK(latency->latency() == 0);
	const plugin::EventList in(2);
	plugin::EventList out(2);
	params->flushParams(in, out);
	threads.audio = true;
	REQUIRE(checked.startProcessing());
	params->flushParams(in, out);
	checked.stopProcessing();
	threads.audio = false;
	checked.deactivate();
	CHECK(checked.violations() == violations + 9);
}

TEST_CASE("plugins load as jobs, off the calling thread", "[integration]")
{
	plugins::HostManager manager(testOptions());
	std::future<std::unique_ptr<plugin::remote::RemotePlugin>> loading = manager.load(gain());
	const std::unique_ptr<plugin::remote::RemotePlugin> remote = loading.get();
	REQUIRE(remote);
	CHECK(remote->descriptor().id == "test:gain");
	CHECK(remote->paramCount() == 1);

	// Slow plugin calls run as jobs too, one after the other.
	std::vector<uint8_t> state;
	bool saved = false;
	manager.run([&] { saved = remote->saveState(state, plugin::StateContext::Project); }).get();
	CHECK(saved);
	CHECK(!state.empty());
	CHECK_THROWS(manager.load({"test:nothing", "", "GNUbase"}).get());
	CHECK_THROWS_AS(manager.run([] { throw std::runtime_error("failed"); }).get(), std::runtime_error);
}

TEST_CASE("the host process refuses an engine with another protocol version", "[integration]")
{
	plugin::remote::LaunchOptions options;
	options.executable = GNUBASE_PLUGINHOST;
	options.protocolVersion = plugin::remote::g_protocolVersion + 1;
	CHECK_THROWS_AS(plugin::remote::HostConnection::launch(options), plugin::remote::LaunchError);

	options.protocolVersion = plugin::remote::g_protocolVersion;
	const std::shared_ptr<plugin::remote::HostConnection> host = plugin::remote::HostConnection::launch(options);
	CHECK(host->processId() != 0);
	CHECK(!host->exited());
}

TEST_CASE("the host process checks blocks and activation against what the plugin was activated with", "[integration]")
{
	plugin::remote::LaunchOptions options;
	options.executable = GNUBASE_PLUGINHOST;
	const std::shared_ptr<plugin::remote::HostConnection> host = plugin::remote::HostConnection::launch(options);
	const uint32_t instance = host->newInstance();
	plugin::remote::Writer create;
	create.string("test:gain");
	create.string("");
	create.u8(0); // no track info
	create.u8(0); // no menus
	REQUIRE(host->request(plugin::remote::Message::Create, instance, create.data(), 5s).ok);

	ipc::Connection audio = ipc::Connection::create(plugin::remote::audioConfig(2, 2, g_maxFrames));
	const auto activate = [&](double sampleRate, uint32_t minFrames, uint32_t maxFrames)
	{
		plugin::remote::Writer writer;
		writer.f64(sampleRate);
		writer.u32(minFrames);
		writer.u32(maxFrames);
		writer.string(audio.name());
		return host->request(plugin::remote::Message::Activate, instance, writer.data(), 5s).ok;
	};
	CHECK(!activate(0.0, 1, g_maxFrames));
	CHECK(!activate(std::numeric_limits<double>::quiet_NaN(), 1, g_maxFrames));
	CHECK(!activate(-48000.0, 1, g_maxFrames));
	CHECK(!activate(g_sampleRate, 0, g_maxFrames));
	CHECK(!activate(g_sampleRate, 300, g_maxFrames));
	CHECK(!activate(g_sampleRate, 1, g_maxFrames * 2)); // larger than the audio connection, which is now closed
	audio = ipc::Connection::create(plugin::remote::audioConfig(2, 2, g_maxFrames));
	// Smaller blocks than the connection has room for, so the connection takes the blocks that are too large.
	constexpr uint32_t maxFrames = 128;
	REQUIRE(activate(g_sampleRate, 1, maxFrames));

	const auto flushRequest = [&]
	{
		plugin::EventList events(2);
		events.push(paramEvent(g_gain, -6.0));
		plugin::remote::Writer writer;
		plugin::remote::write(writer, events);
		return host->request(plugin::remote::Message::FlushParams, instance, writer.data(), 5s).ok;
	};

	// Blocks only come after a Start, which takes effect at once.
	uint64_t sequence = 0;
	CHECK(exchangeRaw(audio, ++sequence, {64, 0, 1, {0}, {}}) == plugin::ProcessStatus::Error);
	CHECK(exchangeRaw(audio, ++sequence, {0, plugin::remote::Start, 0, {}, {}}) == plugin::ProcessStatus::Continue);
	// While the instance processes, flushes go with the blocks, not over the control connection.
	CHECK(!flushRequest());
	CHECK(exchangeRaw(audio, ++sequence, {64, 0, 1, {0}, {}}) == plugin::ProcessStatus::Continue);

	// Invalid blocks fail without reaching the plugin.
	CHECK(exchangeRaw(audio, ++sequence, {maxFrames + 1, 0, 1, {0}, {}}) == plugin::ProcessStatus::Error);
	plugin::Event late = paramEvent(g_gain, -6.0);
	late.offset = 64;
	CHECK(exchangeRaw(audio, ++sequence, {64, 0, 1, {0}, {late}}) == plugin::ProcessStatus::Error);
	CHECK(exchangeRaw(audio, ++sequence, {64, 0, 2, {0}, {}}) == plugin::ProcessStatus::Error); // a segment missing
	CHECK(exchangeRaw(audio, ++sequence, {64, 0, 1, {5}, {}}) == plugin::ProcessStatus::Error); // not at frame 0
	CHECK(exchangeRaw(audio, ++sequence, {64, 0, 2, {0, 64}, {}}) == plugin::ProcessStatus::Error);
	CHECK(exchangeRaw(audio, ++sequence, {64, 0, 0, {}, {}}) == plugin::ProcessStatus::Error); // no transport
	CHECK(exchangeRaw(audio, ++sequence, {64, 0, 1, {0}, {}}) == plugin::ProcessStatus::Continue);

	// After a Stop, the control connection takes flushes again.
	CHECK(exchangeRaw(audio, ++sequence, {0, plugin::remote::Stop, 0, {}, {}}) == plugin::ProcessStatus::Continue);
	CHECK(flushRequest());
	CHECK(!host->exited());
}

TEST_CASE("the host process hands a block's slot back only once the block's answer is in", "[integration]")
{
	// The engine takes a free slot for a block its host is done with, and drops that block's late answer before it
	// sends the next. An answer still on its way then stays in the ring, which fills up, and the host drops the block
	// after next unanswered, with its Start, its Reset and its parameter changes (#891).
	plugin::remote::LaunchOptions options;
	options.executable = GNUBASE_PLUGINHOST;
	const std::shared_ptr<plugin::remote::HostConnection> host = plugin::remote::HostConnection::launch(options);
	const uint32_t instance = host->newInstance();
	plugin::remote::Writer create;
	create.string("test:stall");
	create.string("");
	create.u8(0); // no track info
	create.u8(0); // no menus
	REQUIRE(host->request(plugin::remote::Message::Create, instance, create.data(), 5s).ok);
	ipc::Connection audio = ipc::Connection::create(plugin::remote::audioConfig(2, 2, g_maxFrames));
	plugin::remote::Writer activate;
	activate.f64(g_sampleRate);
	activate.u32(1);
	activate.u32(g_maxFrames);
	activate.string(audio.name());
	REQUIRE(host->request(plugin::remote::Message::Activate, instance, activate.data(), 5s).ok);
	uint64_t sequence = 0;
	REQUIRE(exchangeRaw(audio, ++sequence, {0, plugin::remote::Start, 0, {}, {}}) == plugin::ProcessStatus::Continue);

	// Two blocks in flight, the first of them a short stall; as soon as its slot is free, its answer is there.
	int early = 0;
	for (int i = 0; i < 50; ++i)
	{
		sendRaw(audio, ++sequence, {64, 0, 1, {0}, {paramEvent(g_stall, 1.0 + (i % 2))}});
		const uint64_t stalled = sequence;
		sendRaw(audio, ++sequence, {64, 0, 1, {0}, {}});
		ipc::AudioBlock slot;
		const auto deadline = std::chrono::steady_clock::now() + 5s;
		while (!audio.beginBlock(slot) && std::chrono::steady_clock::now() < deadline)
		{
		}
		if (audio.waitForAnswer(stalled, std::chrono::nanoseconds::zero()) != ipc::WaitResult::Ready)
			++early;
		REQUIRE(answerRaw(audio, sequence) == plugin::ProcessStatus::Continue);
	}
	CHECK(early == 0);
	CHECK(!host->exited());
}

TEST_CASE("starting and stopping a remote plugin takes effect at once", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	const std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager);
	LocalHost host;
	const std::unique_ptr<plugin::Plugin> local = localPlugin("test:gain", host);
	REQUIRE(remote->activate(g_sampleRate, 1, g_maxFrames));
	REQUIRE(remote->startProcessing());

	// While it processes, a flush goes to the host with a block of its own.
	flush(*remote, {paramEvent(g_gain, -6.0)});
	flush(*local, {paramEvent(g_gain, -6.0)});
	CHECK(stateOf(*remote) == stateOf(*local));

	// Stopped: the host takes flushes on its main thread again, which it refuses while the plugin processes.
	remote->stopProcessing();
	flush(*remote, {paramEvent(g_gain, -12.0)});
	flush(*local, {paramEvent(g_gain, -12.0)});
	CHECK(stateOf(*remote) == stateOf(*local));
	CHECK(remote->failure() == plugin::remote::Failure::None);
	remote->deactivate();
}

TEST_CASE("switching the hosting mode keeps every plugin's state and sound", "[integration]")
{
	plugins::HostManager manager(testOptions());
	REQUIRE(manager.mode() == plugins::g_defaultHostingMode);
	REQUIRE(manager.mode() == plugins::HostingMode::PerVendor);

	// Three plugins with settings of their own, from two vendors.
	std::vector<std::unique_ptr<SlotGraph>> graphs;
	graphs.push_back(std::make_unique<SlotGraph>(createRemote(manager, gain("GNUbase"))));
	graphs.push_back(std::make_unique<SlotGraph>(createRemote(manager, gain("GNUbase"))));
	graphs.push_back(std::make_unique<SlotGraph>(createRemote(manager, gain("Other"))));
	Noise noise;
	const std::vector<float> input = noise.block(g_maxFrames);
	const double gains[] = {-6.0, 3.0, -12.0};
	std::vector<std::vector<float>> expected;
	std::vector<std::vector<uint8_t>> states;
	for (size_t i = 0; i < graphs.size(); ++i)
	{
		graphs[i]->render(input, {parameter(0, g_gain, gains[i])});
		expected.push_back(graphs[i]->render(input));
		states.push_back(stateOf(graphs[i]->slot().plugin()));
	}
	CHECK(manager.hosts().size() == 2);

	const auto check = [&](size_t processes)
	{
		const std::vector<plugins::HostManager::HostStatus> hosts = manager.hosts();
		CHECK(hosts.size() == processes);
		for (size_t i = 0; i < graphs.size(); ++i)
		{
			CHECK(graphs[i]->render(input) == expected[i]);
			CHECK(stateOf(graphs[i]->slot().plugin()) == states[i]);
			CHECK(valueOf(graphs[i]->slot().plugin(), g_gain) == gains[i]);
		}
	};

	CHECK(manager.setMode(plugins::HostingMode::PerInstance).get().empty());
	check(3);
	CHECK(manager.setMode(plugins::HostingMode::Shared).get().empty());
	check(1);
	// A plugin with an override of its own.
	CHECK(manager.setOverride("test:gain", plugins::HostingMode::PerInstance).get().empty());
	check(3);
	CHECK(manager.setOverride("test:gain", std::nullopt).get().empty());
	check(1);
	CHECK(manager.setMode(plugins::HostingMode::PerPlugin).get().empty());
	check(1);
	CHECK(manager.setMode(plugins::HostingMode::PerVendor).get().empty());
	check(2);
}

TEST_CASE("a plugin with a state larger than the control ring keeps it when it moves", "[integration]")
{
	plugins::HostManager manager(testOptions());
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:stateblob", "", "GNUbase"});
	// 4 MiB of state: more than the control connection's ring holds, so it goes in parts.
	flush(*remote, {paramEvent(g_seed, 777.0), paramEvent(g_stateSize, 4.0 * 1024 * 1024)});
	SlotGraph graph(std::move(remote));
	Noise noise;
	graph.render(noise.block(64));
	const std::vector<uint8_t> state = stateOf(graph.slot().plugin());
	CHECK(state.size() > plugin::remote::controlConfig().controlRingSize * size_t{2});
	const uint32_t before = manager.hosts().at(0).process;

	CHECK(manager.setMode(plugins::HostingMode::PerInstance).get().empty());
	CHECK(manager.hosts().at(0).process != before);
	CHECK(stateOf(graph.slot().plugin()) == state);
	CHECK(valueOf(graph.slot().plugin(), g_seed) == 777.0);
	graph.render(noise.block(64));
	CHECK(!graph.slot().failed());
}

TEST_CASE("a plugin moves to another host process while it processes, without a gap", "[integration]")
{
	plugins::HostManager manager(testOptions());
	SlotGraph graph(createRemote(manager));
	Noise noise;
	const std::vector<float> input = noise.block(64);
	graph.render(input, {parameter(0, g_gain, -6.0)});
	const std::vector<float> expected = graph.render(input);

	// The audio thread renders on while the job thread moves the plugin back and forth.
	std::atomic<bool> stop{false};
	std::atomic<int> blocks{0};
	std::atomic<int> wrong{0};
	std::thread audio(
		[&]
		{
			while (!stop)
			{
				if (graph.render(input) != expected)
					++wrong;
				++blocks;
			}
		});
	std::vector<uint32_t> processes;
	for (int i = 0; i < 6; ++i)
	{
		CHECK(manager.setMode(i % 2 == 0 ? plugins::HostingMode::PerInstance : plugins::HostingMode::Shared)
				.get()
				.empty());
		processes.push_back(manager.hosts().at(0).process);
	}
	const int before = blocks;
	CHECK(eventually([&] { return blocks > before + 10; }));
	stop = true;
	audio.join();
	CHECK(wrong == 0);
	CHECK(processes[0] != processes[1]); // it did move
}

TEST_CASE("parameter changes while a plugin moves reach its new instance", "[integration]")
{
	plugins::HostManager manager(testOptions());
	SlotGraph graph(createRemote(manager));
	Noise noise;
	const std::vector<float> input = noise.block(64);
	graph.render(input);

	// A new gain with every block while the plugin moves: most go to the old instance after its state was saved.
	std::future<std::vector<std::string>> moved = manager.setMode(plugins::HostingMode::PerInstance);
	double last = 0.0;
	int changes = 0;
	while (moved.wait_for(0s) != std::future_status::ready)
	{
		last = -40.0 + static_cast<double>(changes++ % 50);
		graph.render(input, {parameter(0, g_gain, last)});
	}
	CHECK(moved.get().empty());
	CHECK(changes > 0);

	// No more changes: the new instance has the last one.
	LocalHost host;
	SlotGraph reference(localPlugin("test:gain", host));
	reference.render(input, {parameter(0, g_gain, last)});
	CHECK(graph.render(input) == reference.render(input));
	CHECK(valueOf(graph.slot().plugin(), g_gain) == last);
	CHECK(!graph.slot().failed());
}

TEST_CASE("the engine's parameter values stay the latest over many moves", "[integration][slow]")
{
	// The new instance's first block can run before the move takes over the new instance's info: its values must not
	// replace the newer ones the engine sent meanwhile. The window is short, so it takes many moves to hit it.
	plugins::HostManager manager(testOptions());
	SlotGraph graph(createRemote(manager));
	Noise noise;
	const std::vector<float> input = noise.block(16);
	graph.render(input);

	double last = 0.0;
	int changes = 0;
	for (int move = 0; move < 100; ++move)
	{
		std::future<std::vector<std::string>> moved =
			manager.setMode(move % 2 == 0 ? plugins::HostingMode::PerInstance : plugins::HostingMode::Shared);
		while (moved.wait_for(0s) != std::future_status::ready)
		{
			last = -40.0 + static_cast<double>(changes++ % 50);
			graph.render(input, {parameter(0, g_gain, last)});
		}
		REQUIRE(moved.get().empty());
		INFO("move " << move);
		REQUIRE(valueOf(graph.slot().plugin(), g_gain) == last);
	}
	CHECK(changes > 0);

	// The plugin has the last value too.
	LocalHost host;
	SlotGraph reference(localPlugin("test:gain", host));
	reference.render(input, {parameter(0, g_gain, last)});
	CHECK(graph.render(input) == reference.render(input));
	CHECK(!graph.slot().failed());
}

TEST_CASE("a remote plugin's requests and changes reach the engine", "[integration]")
{
	plugins::HostManager manager(testOptions());
	EngineHost engineHost;
	std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.load({"test:latency", "", "GNUbase"}, &engineHost).get();
	plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph graph(std::move(remote));
	Noise noise;

	// Activated, the plugin reports its latency.
	CHECK(eventually([&] { return engineHost.latencyChanges == 1; }));
	CHECK(plugin.latency() == 64);

	// A new latency while it processes: it asks for a restart, and reports the latency when activated again.
	graph.render(noise.block(64), {parameter(0, g_latency, 128.0)});
	CHECK(eventually([&] { return engineHost.restarts == 1; }));
	graph.slot().prepareFor(g_sampleRate, g_maxFrames / 2); // the restart: activated again
	CHECK(eventually([&] { return engineHost.latencyChanges == 2; }));
	CHECK(plugin.latency() == 128);
	CHECK(graph.slot().latency() == 128);

	// A loaded state changes the values: the engine reads them again.
	const std::vector<uint8_t> state = stateOf(plugin);
	bool loaded = false;
	manager.run([&] { loaded = plugin.loadState(state.data(), state.size(), plugin::StateContext::Project); }).get();
	CHECK(loaded);
	CHECK(eventually([&] { return engineHost.valueRescans == 1; }));
	CHECK(!graph.slot().failed());
}

TEST_CASE("an active plugin keeps its latency when it moves to another host process", "[integration]")
{
	// test:latency reports its latency only while active: the info its new instance has before activation says 0.
	plugins::HostManager manager(testOptions());
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:latency", "", "GNUbase"});
	const plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph graph(std::move(remote));
	Noise noise;
	graph.render(noise.block(64));
	REQUIRE(plugin.latency() == 64);
	const uint32_t before = manager.hosts().at(0).process;

	CHECK(manager.setMode(plugins::HostingMode::PerInstance).get().empty());
	CHECK(manager.hosts().at(0).process != before); // it did move
	CHECK(plugin.latency() == 64);
	CHECK(graph.slot().latency() == 64);
	graph.render(noise.block(64));
	CHECK(!graph.slot().failed());
}

TEST_CASE("killing the host process mid-render yields silence and an error event", "[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& manager = engine.pluginHosts();
	manager.setExecutable(GNUBASE_PLUGINHOST);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = manager.create(gain());
	REQUIRE(remote->init());
	const uint64_t instance = manager.instanceOf(*remote);
	const uint32_t process = remote->host()->processId();
	SlotGraph graph(std::move(remote));
	Noise noise;
	const std::vector<float> input = noise.block(128);

	// The audio thread renders while the host process is killed. The blocks that start once it knows of the report
	// are counted apart: the plugin failed before the report, so they must be silent, while the block in flight
	// when the report came may still bring the audio its host answered before it died.
	std::atomic<bool> stop{false};
	std::atomic<bool> knowsReport{false};
	std::atomic<int> silentBlocks{0};
	std::atomic<int> blocks{0};
	std::atomic<int> loudBlocksSince{0};
	std::atomic<int> blocksSince{0};
	std::thread audio(
		[&]
		{
			while (!stop)
			{
				const bool since = knowsReport;
				const bool quiet = silent(graph.render(input));
				if (since)
				{
					loudBlocksSince += quiet ? 0 : 1;
					++blocksSince;
				}
				else
				{
					silentBlocks += quiet ? 1 : 0;
					++blocks;
				}
				std::this_thread::sleep_for(1ms);
			}
		});
	const gnubase::test::StopAndJoin stopAudio(stop, audio);
	CHECK(eventually([&] { return blocks > 20; }));
	CHECK(silentBlocks == 0);
	REQUIRE(manager.kill(process));

	// The plugin is bypassed, and the engine reports it.
	bool reported = false;
	const auto deadline = std::chrono::steady_clock::now() + 5s;
	while (!reported && std::chrono::steady_clock::now() < deadline)
	{
		const std::optional<Message> message = client.wait(100ms);
		const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
		if (event != nullptr && event->name == "plugin.failed")
		{
			CHECK(event->data.at("instance").get<uint64_t>() == instance);
			CHECK(event->data.at("plugin") == "test:gain");
			CHECK(event->data.at("reason") == "crashed");
			reported = true;
		}
	}
	CHECK(reported);
	knowsReport = true;
	CHECK(eventually([&] { return blocksSince > 20; }));
	stopAudio.join();
	CHECK(graph.slot().failed());
	CHECK(loudBlocksSince == 0); // only silence since

	// GNUbase keeps running.
	const Result version = client.call("engine.version");
	CHECK(version.ok());
	const Result hosts = client.call("pluginhost.get");
	REQUIRE(hosts.ok());
	REQUIRE(hosts.value.at("hosts").size() == 1);
	CHECK(hosts.value.at("hosts")[0].at("state") == "exited");
	CHECK(hosts.value.at("hosts")[0].at("instances")[0].at("failed") == true);
}

TEST_CASE("a reloaded crash or hang plugin comes back with its last saved state", "[integration]")
{
	for (const std::string id : {"test:crash", "test:hang"})
	{
		INFO(id);
		Engine engine;
		Client client(engine);
		plugins::HostManager& manager = engine.pluginHosts();
		manager.setExecutable(GNUBASE_PLUGINHOST);
		std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {id, "", "GNUbase"});
		plugin::remote::RemotePlugin* proxy = remote.get();
		const uint64_t instance = manager.instanceOf(*remote);
		// The state the engine keeps: the trigger is off, as it is when the plugin is saved.
		const std::vector<uint8_t> saved = stateOf(*proxy);
		const uint32_t trigger = id == "test:crash" ? g_crash : g_hang;
		SlotGraph graph(std::move(remote), plugin::ProcessMode::Realtime);
		Noise noise;
		const std::vector<float> input = noise.block(64);

		// The trigger makes the plugin crash or hang in its host process; the engine keeps running and the plugin
		// fails.
		CHECK(silent(graph.render(input, {parameter(0, trigger, 1.0)})));
		REQUIRE(eventually(
			[&]
			{
				graph.render(input);
				return proxy->failure() != plugin::remote::Failure::None;
			}));
		const std::map<uint64_t, Json> failures = waitForFailures(client, {instance});
		REQUIRE(failures.size() == 1);
		CHECK(failures.at(instance).at("plugin") == id);
		CHECK(client.call("engine.version").ok());

		// Reloading it in a new host process restores the saved state, so the trigger is off again and the plugin
		// processes.
		const Result reload = client.call("pluginhost.reload", {{"instance", instance}});
		REQUIRE(reload.ok());
		REQUIRE(eventually([&] { return proxy->failure() == plugin::remote::Failure::None; }));
		CHECK(stateOf(*proxy) == saved);
		CHECK(valueOf(*proxy, trigger) == 0.0);
		// The new host process starts the plugin with its first block, which a loaded machine can make miss its
		// real-time deadline: a late block is silence (see inTime). The plugin processes once a block comes in time.
		CHECK(eventually([&] { return !silent(graph.render(input)); }));
		CHECK(proxy->failure() == plugin::remote::Failure::None);
	}
}

TEST_CASE("a state saved for a preset is not what a plugin is reloaded with", "[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& manager = engine.pluginHosts();
	manager.setExecutable(GNUBASE_PLUGINHOST);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager);
	const uint64_t instance = manager.instanceOf(*remote);
	const auto crashAndReload = [&]
	{
		REQUIRE(manager.kill(remote->host()->processId()));
		REQUIRE(waitForFailures(client, {instance}).size() == 1);
		REQUIRE(client.call("pluginhost.reload", {{"instance", instance}}).ok());
		REQUIRE(eventually([&] { return remote->failure() == plugin::remote::Failure::None; }));
	};
	const auto savePreset = [&]
	{
		std::vector<uint8_t> preset;
		REQUIRE(plugin::extension<plugin::State>(*remote)->saveState(preset, plugin::StateContext::Preset));
	};

	// With only a preset saved, the plugin gets the values the engine last knew.
	flush(*remote, {paramEvent(g_gain, -3.0)});
	savePreset();
	flush(*remote, {paramEvent(g_gain, -9.0)});
	crashAndReload();
	CHECK(valueOf(*remote, g_gain) == -9.0);

	// A preset may leave data out that the project's state has.
	flush(*remote, {paramEvent(g_gain, -6.0)});
	static_cast<void>(stateOf(*remote));
	flush(*remote, {paramEvent(g_gain, -12.0)});
	savePreset();
	crashAndReload();
	CHECK(valueOf(*remote, g_gain) == -6.0);
	CHECK(savedValue(*remote, "test:gain", g_gain) == -6.0);
}

TEST_CASE("a plugin that failed while a job fetched its changes is reloaded once the job is done", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	EngineHost engineHost;
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.load({"test:stall", "", "GNUbase"}, &engineHost).get();
	REQUIRE(remote);
	const uint64_t instance = manager.instanceOf(*remote);

	// The job that passes the plugin's rescan on to the engine lasts until the test releases it. If the test ends
	// early, the promise goes before the plugin, which releases the job too.
	std::promise<void> release;
	manager
		.run([&engineHost, released = release.get_future().share()]
			{ engineHost.onNotePortRescan = [released] { released.wait(); }; })
		.get();
	flush(*remote, {paramEvent(g_notePorts, plugin::HostNotePorts::Names)});
	REQUIRE(eventually([&] { return engineHost.notePortRescans.load() != 0; }));

	REQUIRE(manager.kill(remote->host()->processId()));
	REQUIRE(eventually([&] { return remote->failure() != plugin::remote::Failure::None; }));
	CHECK(manager.reloadInstance(instance).empty());
	CHECK(manager.reloadInstance(instance).empty()); // the first one brings it back, so this one does nothing
	release.set_value();
	manager.run([] {}).get();
	const std::vector<plugins::PluginRecovery> recoveries = manager.takeRecoveries();
	REQUIRE(recoveries.size() == 1);
	CHECK(recoveries[0].recovered);
	CHECK(remote->failure() == plugin::remote::Failure::None);
}

TEST_CASE("a plugin that fails twice is put on the blocklist", "[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& manager = engine.pluginHosts();
	manager.setExecutable(GNUBASE_PLUGINHOST);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager);
	const uint64_t instance = manager.instanceOf(*remote);

	const auto waitForFailure = [&client](uint32_t repeat, bool blocklisted)
	{
		const auto deadline = std::chrono::steady_clock::now() + 5s;
		while (std::chrono::steady_clock::now() < deadline)
		{
			const std::optional<Message> message = client.wait(100ms);
			const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
			if (event != nullptr && event->name == "plugin.failed" && event->data.at("plugin") == "test:gain" &&
				event->data.at("repeat") == repeat && event->data.at("blocklisted") == blocklisted)
				return true;
		}
		return false;
	};

	// The first crash is reported, and the plugin can be reloaded.
	const uint32_t process = remote->host()->processId();
	REQUIRE(manager.kill(process));
	REQUIRE(waitForFailure(1, false));
	REQUIRE(client.call("pluginhost.reload", {{"instance", instance}}).ok());
	REQUIRE(eventually([&] { return remote->failure() == plugin::remote::Failure::None; }));

	// The second crash puts it on the blocklist.
	const uint32_t reloaded = remote->host()->processId();
	REQUIRE(reloaded != process);
	REQUIRE(manager.kill(reloaded));
	REQUIRE(waitForFailure(2, true));
	const Result state = client.call("plugins.get");
	REQUIRE(state.ok());
	bool listed = false;
	for (const Json& entry : state.value.at("blocklist"))
	{
		if (entry.at("id") != "test:gain")
			continue;
		listed = true;
		CHECK(entry.at("reason") == "crashed");
	}
	CHECK(listed);
	CHECK(client.call("engine.version").ok());
}

TEST_CASE("a reactivated plugin is blocklisted again only after two more failures", "[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& manager = engine.pluginHosts();
	manager.setExecutable(GNUBASE_PLUGINHOST);
	// Not a file: reactivating has nothing to scan, and only the entries say what belongs together.
	const std::string path = "no-such-folder/gain.clap";
	const std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:gain", path, "GNUbase"});
	const uint64_t instance = manager.instanceOf(*remote);

	// Crashes the plugin and returns its plugin.failed event.
	const auto crash = [&]
	{
		REQUIRE(manager.kill(remote->host()->processId()));
		const std::map<uint64_t, Json> failures = waitForFailures(client, {instance});
		REQUIRE(failures.count(instance) == 1);
		return failures.at(instance);
	};
	const auto reload = [&]
	{
		REQUIRE(client.call("pluginhost.reload", {{"instance", instance}}).ok());
		REQUIRE(eventually([&] { return remote->failure() == plugin::remote::Failure::None; }));
	};
	const auto reactivate = [&](const std::string& id)
	{
		const Result result = client.call("plugins.reactivate", {{"plugins", Json::array({id})}});
		INFO(result.error);
		REQUIRE(result.ok());
	};
	const auto listed = [&client]
	{
		std::vector<std::string> ids;
		const Result state = client.call("plugins.get");
		REQUIRE(state.ok());
		for (const Json& entry : state.value.at("blocklist"))
			ids.push_back(entry.at("id").get<std::string>());
		return ids;
	};
	const auto checkFailure = [](const Json& failure, uint32_t repeat, bool blocklisted)
	{
		CHECK(failure.at("repeat") == repeat);
		CHECK(failure.at("blocklisted") == blocklisted);
	};
	const auto listFile = [&]
	{
		Json list = client.call("plugins.get").value.at("blocklist");
		list.push_back({{"id", path}, {"path", path}, {"reason", "crashed"}});
		REQUIRE(client.call("settings.set", {{"key", "plugins.blocklist"}, {"value", list}}).ok());
	};

	checkFailure(crash(), 1, false);
	reload();

	SECTION("the plugin's own entry")
	{
		checkFailure(crash(), 2, true);
		REQUIRE(listed() == std::vector<std::string>{"test:gain"});
		reactivate("test:gain");
		REQUIRE(listed().empty());
		reload();
		checkFailure(crash(), 1, false);
		CHECK(listed().empty());
		reload();
		checkFailure(crash(), 2, true);
		CHECK(listed() == std::vector<std::string>{"test:gain"});
	}
	SECTION("the scan's entry for the plugin's file")
	{
		listFile();
		reactivate(path);
		checkFailure(crash(), 1, false);
		CHECK(listed().empty());
		reload();
		checkFailure(crash(), 2, true);
		CHECK(listed() == std::vector<std::string>{"test:gain"});
	}
	SECTION("the file's entry leaves the count of a plugin that stays listed")
	{
		checkFailure(crash(), 2, true);
		listFile();
		reactivate(path);
		CHECK(listed() == std::vector<std::string>{"test:gain"});
		reload();
		checkFailure(crash(), 3, true);
	}
}

TEST_CASE("resetting a plugin's failure count covers failures nobody took yet", "[integration]")
{
	std::atomic<int> reports{0}; // outlives the manager, whose monitor thread counts it up
	plugins::HostManager manager(testOptions());
	manager.onReport([&reports] { ++reports; });
	const std::unique_ptr<plugin::remote::RemotePlugin> first = createRemote(manager);
	REQUIRE(manager.kill(first->host()->processId()));
	REQUIRE(eventually([&] { return reports == 1; }));
	const std::unique_ptr<plugin::remote::RemotePlugin> second = createRemote(manager);
	REQUIRE(manager.kill(second->host()->processId()));
	REQUIRE(eventually([&] { return reports == 2; }));

	bool others = false;
	SECTION("the plugin's")
	{
		manager.resetFailures([](const std::string& plugin, const std::string&) { return plugin == "test:gain"; });
	}
	SECTION("another plugin's")
	{
		others = true;
		manager.resetFailures([](const std::string& plugin, const std::string&) { return plugin == "test:synth"; });
	}
	const std::vector<plugins::PluginFailure> failures = manager.takeFailures();
	REQUIRE(failures.size() == 2);
	CHECK(failures[1].repeat == 2);
	CHECK(failures[1].blocklisted == others); // it failed before the reset, so it mustn't go back on the list

	const std::unique_ptr<plugin::remote::RemotePlugin> third = createRemote(manager);
	REQUIRE(manager.kill(third->host()->processId()));
	REQUIRE(eventually([&] { return reports == 3; }));
	const std::vector<plugins::PluginFailure> next = manager.takeFailures();
	REQUIRE(next.size() == 1);
	CHECK(next[0].repeat == (others ? 3U : 1U));
	CHECK(next[0].blocklisted == others);
}

TEST_CASE("a crash of a host that runs several plugins is counted against none of them", "[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& manager = engine.pluginHosts();
	manager.setExecutable(GNUBASE_PLUGINHOST);
	std::unique_ptr<plugin::remote::RemotePlugin> crashingRemote = createRemote(manager, {"test:gain", "", "GNUbase"});
	std::unique_ptr<plugin::remote::RemotePlugin> otherRemote = createRemote(manager, {"test:synth", "", "GNUbase"});
	REQUIRE(manager.hosts().size() == 1); // the same vendor: the same process
	const uint64_t crashingInstance = manager.instanceOf(*crashingRemote);
	const uint64_t otherInstance = manager.instanceOf(*otherRemote);
	plugin::remote::RemotePlugin* crashingProxy = crashingRemote.get();
	plugin::remote::RemotePlugin* otherProxy = otherRemote.get();
	SlotGraph crashing(std::move(crashingRemote), plugin::ProcessMode::Realtime);
	SlotGraph other(std::move(otherRemote), plugin::ProcessMode::Offline);
	Noise noise;
	const std::vector<float> input = noise.block(128);

	// A process that runs two plugins can't say which one crashed it: both fail, and neither is counted.
	const auto crash = [&]
	{
		REQUIRE(manager.kill(crashingProxy->host()->processId()));
		REQUIRE(eventually(
			[&]
			{
				crashing.render(input);
				other.render(input);
				return crashingProxy->failure() != plugin::remote::Failure::None &&
					otherProxy->failure() != plugin::remote::Failure::None;
			}));
	};
	crash();
	std::map<uint64_t, Json> failures = waitForFailures(client, {crashingInstance, otherInstance});
	REQUIRE(failures.size() == 2);
	CHECK(failures.at(crashingInstance).at("plugin") == "test:gain");
	CHECK(failures.at(crashingInstance).at("reason") == "crashed");
	CHECK(failures.at(crashingInstance).at("repeat") == 0);
	CHECK(failures.at(crashingInstance).at("blocklisted") == false);
	CHECK(failures.at(otherInstance).at("plugin") == "test:synth");
	CHECK(failures.at(otherInstance).at("reason") == "crashed");
	CHECK(failures.at(otherInstance).at("repeat") == 0);
	CHECK(failures.at(otherInstance).at("blocklisted") == false);

	// The same twice: neither plugin is put on the blocklist.
	REQUIRE(client.call("pluginhost.reload", {{"instance", crashingInstance}}).ok());
	REQUIRE(client.call("pluginhost.reload", {{"instance", otherInstance}}).ok());
	REQUIRE(eventually(
		[&]
		{
			return crashingProxy->failure() == plugin::remote::Failure::None &&
				otherProxy->failure() == plugin::remote::Failure::None;
		},
		30s));
	REQUIRE(crashingProxy->host() == otherProxy->host());
	crash();
	failures = waitForFailures(client, {crashingInstance, otherInstance});
	REQUIRE(failures.size() == 2);
	CHECK(failures.at(crashingInstance).at("repeat") == 0);
	CHECK(failures.at(crashingInstance).at("blocklisted") == false);
	CHECK(failures.at(otherInstance).at("repeat") == 0);
	CHECK(failures.at(otherInstance).at("blocklisted") == false);
	const Result state = client.call("plugins.get");
	REQUIRE(state.ok());
	CHECK(state.value.at("blocklist").empty());
}

TEST_CASE("a hang counts against the plugin that caused it, not the others of its host", "[integration]")
{
	Engine engine;
	Client client(engine);
	plugins::HostManager& manager = engine.pluginHosts();
	manager.setExecutable(GNUBASE_PLUGINHOST);
	std::unique_ptr<plugin::remote::RemotePlugin> hangingRemote = createRemote(manager, {"test:hang", "", "GNUbase"});
	std::unique_ptr<plugin::remote::RemotePlugin> otherRemote = createRemote(manager, {"test:gain", "", "GNUbase"});
	REQUIRE(manager.hosts().size() == 1); // the same vendor: the same process
	const uint64_t hangingInstance = manager.instanceOf(*hangingRemote);
	const uint64_t otherInstance = manager.instanceOf(*otherRemote);
	plugin::remote::RemotePlugin* hangingProxy = hangingRemote.get();
	plugin::remote::RemotePlugin* otherProxy = otherRemote.get();
	// The reload restores the state saved before the trigger, so the plugin doesn't hang at once.
	stateOf(*hangingProxy);
	stateOf(*otherProxy);
	SlotGraph hanging(std::move(hangingRemote), plugin::ProcessMode::Realtime);
	SlotGraph other(std::move(otherRemote), plugin::ProcessMode::Offline);
	Noise noise;
	const std::vector<float> input = noise.block(128);

	// The other plugin fails with the host, but only the instance whose own block missed the deadline is counted.
	const auto hang = [&]
	{
		CHECK(silent(hanging.render(input, {parameter(0, g_hang, 1.0)})));
		REQUIRE(eventually(
			[&]
			{
				hanging.render(input);
				return hangingProxy->failure() != plugin::remote::Failure::None;
			},
			30s));
		CHECK(silent(other.render(input)));
		REQUIRE(otherProxy->failure() != plugin::remote::Failure::None);
	};
	hang();
	std::map<uint64_t, Json> failures = waitForFailures(client, {hangingInstance, otherInstance});
	REQUIRE(failures.size() == 2);
	CHECK(failures.at(hangingInstance).at("plugin") == "test:hang");
	CHECK(failures.at(hangingInstance).at("reason") == "hung");
	CHECK(failures.at(hangingInstance).at("repeat") == 1);
	CHECK(failures.at(hangingInstance).at("blocklisted") == false);
	CHECK(failures.at(otherInstance).at("plugin") == "test:gain");
	CHECK(failures.at(otherInstance).at("reason") == "hung");
	CHECK(failures.at(otherInstance).at("repeat") == 0);
	CHECK(failures.at(otherInstance).at("blocklisted") == false);

	// Reloaded into one new process and hung again, only the culprit is blocklisted.
	REQUIRE(client.call("pluginhost.reload", {{"instance", hangingInstance}}).ok());
	REQUIRE(client.call("pluginhost.reload", {{"instance", otherInstance}}).ok());
	REQUIRE(eventually(
		[&]
		{
			return hangingProxy->failure() == plugin::remote::Failure::None &&
				otherProxy->failure() == plugin::remote::Failure::None;
		},
		30s));
	REQUIRE(hangingProxy->host() == otherProxy->host());
	hang();
	failures = waitForFailures(client, {hangingInstance, otherInstance});
	REQUIRE(failures.size() == 2);
	CHECK(failures.at(hangingInstance).at("repeat") == 2);
	CHECK(failures.at(hangingInstance).at("blocklisted") == true);
	CHECK(failures.at(otherInstance).at("repeat") == 0);
	CHECK(failures.at(otherInstance).at("blocklisted") == false);
	const Result state = client.call("plugins.get");
	REQUIRE(state.ok());
	std::set<std::string> blocklisted;
	for (const Json& entry : state.value.at("blocklist"))
		blocklisted.insert(entry.at("id").get<std::string>());
	CHECK(blocklisted.count("test:hang") == 1);
	CHECK(blocklisted.count("test:gain") == 0);
}

TEST_CASE("a block's deadline follows the block period", "[unit]")
{
	const plugin::remote::Deadlines deadlines;
	CHECK(deadlines.forBlock(128, 48000.0, false) == std::chrono::nanoseconds(5333333));
	CHECK(deadlines.forBlock(16, 48000.0, false) == 2ms);      // at least the minimum
	CHECK(deadlines.forBlock(48000, 48000.0, false) == 100ms); // at most the maximum
	CHECK(deadlines.forBlock(128, 48000.0, true) == 10s);      // offline
	CHECK(deadlines.forBlock(128, 0.0, false) == deadlines.realtimeMaximum);

	// An extension editor's plugin gets a quarter of the period, however short that is, and never hangs (#185).
	const plugin::remote::Deadlines lenient = deadlines.lenient();
	CHECK(lenient.forBlock(960, 48000.0, false) == 5ms);
	CHECK(lenient.forBlock(48, 48000.0, false) == 250us);
	CHECK(lenient.forBlock(128, 48000.0, true) == 10s);
	CHECK(lenient.hang > std::chrono::hours(24));
}

TEST_CASE("a late block is silence for that plugin and that block only", "[integration]")
{
	plugins::HostManager::Options options = testOptions();
	options.deadlines.realtimeMinimum = 200ms;
	options.deadlines.realtimeMaximum = 200ms;
	options.deadlines.hang = 10s; // so a slow machine can't make the test plugin hang
	plugins::HostManager manager(options);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:stall", "", "GNUbase"});
	const plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph stalling(std::move(remote), plugin::ProcessMode::Realtime);
	SlotGraph other(createRemote(manager), plugin::ProcessMode::Realtime);
	REQUIRE(manager.hosts().size() == 1); // the same vendor: the same process
	LocalHost host;
	SlotGraph reference(localPlugin("test:stall", host), plugin::ProcessMode::Realtime);
	SlotGraph otherReference(localPlugin("test:gain", host), plugin::ProcessMode::Realtime);
	Noise noise;
	std::vector<std::vector<float>> inputs;
	inputs.reserve(20);
	for (int i = 0; i < 20; ++i)
		inputs.push_back(noise.block(128));
	REQUIRE(inTime(stalling, reference, inputs[0]));
	REQUIRE(inTime(other, otherReference, inputs[0]));

	// The block in which the plugin takes 300 ms misses its 200 ms deadline: it is silent.
	CHECK(silent(stalling.render(inputs[1], {parameter(0, 1, 300.0)})));
	CHECK(stalling.slot().failed());
	CHECK(plugin.failure() == plugin::remote::Failure::None);
	// Meanwhile the other plugin of its host process answers in time.
	CHECK(other.render(inputs[1]) == otherReference.render(inputs[1]));
	CHECK(!other.slot().failed());

	// Then the plugin goes on: each block gets its own answer, never the late one, and its host isn't hung.
	int late = 0;
	for (size_t i = 2; i < inputs.size(); ++i)
	{
		const std::vector<float> output = stalling.render(inputs[i]);
		if (silent(output))
		{
			++late; // still catching up
			continue;
		}
		CHECK(output == reference.render(inputs[i]));
		CHECK(!stalling.slot().failed());
	}
	CHECK(late <= 1);
	CHECK(plugin.failure() == plugin::remote::Failure::None);
	CHECK(other.render(inputs[0]) == otherReference.render(inputs[0]));
	CHECK(manager.hosts().at(0).state == "running");
	CHECK(manager.takeFailures().empty());
}

TEST_CASE("a host that floods the engine with late answers fails its plugin before the deadline", "[integration]")
{
	// The deadlines the flood runs into are the offline block's and the flush's, which are long: a plugin that failed
	// for breaking the protocol, not for its deadline, gave the audio thread back before them.
	plugins::HostManager::Options options = testOptions();
	options.deadlines.realtimeMinimum = 20ms;
	options.deadlines.realtimeMaximum = 20ms;
	options.deadlines.hang = 60s; // so no late block makes the plugin hang
	plugins::HostManager manager(options);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:flood", "", "GNUbase"});
	plugin::remote::RemotePlugin& plugin = *remote;
	Noise noise;
	const std::vector<float> input = noise.block(128);

	SECTION("while no block was late")
	{
		SlotGraph graph(std::move(remote));
		CHECK(!silent(graph.render(input)));
		CHECK(silent(graph.render(input, {parameter(0, g_flood, 1.0)})));
		CHECK(plugin.failure() == plugin::remote::Failure::Protocol);
	}
	SECTION("after a late block, whose answer the engine still reads")
	{
		SlotGraph graph(std::move(remote), plugin::ProcessMode::Realtime);
		CHECK(silent(graph.render(input, {parameter(0, g_stall, 100.0)})));
		REQUIRE(plugin.failure() == plugin::remote::Failure::None);
		flush(plugin, {paramEvent(g_flood, 1.0)});
		CHECK(plugin.failure() == plugin::remote::Failure::Protocol);
	}
}

TEST_CASE("a block its host can't take yet passes its parameter changes on, and resets the plugin", "[integration]")
{
	plugins::HostManager::Options options = testOptions();
	options.deadlines.realtimeMinimum = 20ms;
	options.deadlines.realtimeMaximum = 20ms;
	options.deadlines.hang = 10s;
	plugins::HostManager manager(options);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:stall", "", "GNUbase"});
	plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph stalling(std::move(remote), plugin::ProcessMode::Realtime);
	LocalHost host;
	SlotGraph reference(localPlugin("test:stall", host), plugin::ProcessMode::Realtime);
	Noise noise;
	const std::vector<float> input = noise.block(128);
	REQUIRE(inTime(stalling, reference, input));
	const double resets = savedValue(plugin, "test:stall", g_resets);

	// The plugin takes 300 ms: that block and the next are late, and the one after doesn't fit.
	CHECK(silent(stalling.render(input, {parameter(0, g_stall, 300.0)})));
	CHECK(silent(stalling.render(input)));
	CHECK(silent(stalling.render(input, {parameter(0, g_value, 0.75)})));
	CHECK(inTime(stalling, reference, input));

	// The change reached the plugin, which was reset since.
	CHECK(plugin.failure() == plugin::remote::Failure::None);
	CHECK(savedValue(plugin, "test:stall", g_value) == 0.75);
	CHECK(savedValue(plugin, "test:stall", g_resets) > resets);
}

TEST_CASE("an editor stays open while its plugin's blocks are late, and with lenient deadlines for long (#185)",
	"[integration]")
{
	plugins::HostManager::Options options = testOptions();
	options.deadlines.realtimeMinimum = 5ms;
	options.deadlines.realtimeMaximum = 5ms;
	options.deadlines.hang = 20ms;
	plugins::HostManager manager(options);
	plugins::SlotInstances slots(
		manager, [] {}, [](uint64_t /*generation*/) { return true; }, {},
		[&manager](const std::string& plugin, plugin::Host& host) -> std::unique_ptr<plugin::Plugin>
		{ return manager.loadHere({plugin, "", "GNUbase"}, &host, plugins::BlockDeadlines::Lenient); });
	engine::RenderSlot slot;
	slot.id = 1;
	slot.plugin = "test:stall";
	const std::vector<plugins::SlotInstances::Wanted> wanted{{&slot, 2}};
	REQUIRE(eventually(
		[&]
		{
			slots.update(wanted, g_sampleRate, g_maxFrames);
			return slots.processor(1) != nullptr;
		}));
	REQUIRE(slots.openEditor(1, true, 1.0).result.get().ok);
	SlotGraph graph(slots.processor(1), plugin::ProcessMode::Realtime);
	const std::vector<float> input(128, 0.0f);
	const auto answers = [&]
	{
		std::this_thread::sleep_for(5ms);
		graph.render(input);
		return !graph.slot().failed();
	};
	REQUIRE(eventually(answers));

	// It answers no block for much longer than what counts as a hang.
	graph.render(input, {parameter(0, g_stall, 1000.0)});
	const auto until = std::chrono::steady_clock::now() + 100ms;
	while (std::chrono::steady_clock::now() < until)
		static_cast<void>(answers());
	CHECK(!graph.slot().lost());
	CHECK(!slots.lost(1));
	CHECK(slots.takeEditorEvents().empty());
	CHECK(slots.openEditors().count(1) == 1);
	CHECK(eventually(answers));
}

TEST_CASE(
	"a plugin with lenient deadlines that stalls holds no block up for its period (#185)", "[integration][realtime]")
{
	plugins::HostManager manager(testOptions());
	LocalHost host;
	std::unique_ptr<plugin::remote::RemotePlugin> remote;
	const plugins::PluginRef stall{"test:stall", "", "GNUbase"};
	manager.run([&] { remote = manager.loadHere(stall, &host, plugins::BlockDeadlines::Lenient); }).get();
	const plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph graph(std::move(remote), plugin::ProcessMode::Realtime);
	const std::vector<float> input(g_maxFrames, 0.0f);
	const std::chrono::duration<double> period(g_maxFrames / g_sampleRate);
	const auto answers = [&]
	{
		std::this_thread::sleep_for(period);
		graph.render(input);
		return !graph.slot().failed();
	};
	REQUIRE(eventually(answers));

	// The plugin stalls for many blocks, as the device asks for one after the other.
	std::chrono::duration<double> longest{0.0};
	int late = 0;
	for (int i = 0; i < 20; ++i)
	{
		const auto start = std::chrono::steady_clock::now();
		graph.render(input,
			i == 0 ? std::vector<graph::ProcessEvent>{parameter(0, g_stall, 500.0)}
				   : std::vector<graph::ProcessEvent>());
		longest = std::max<std::chrono::duration<double>>(longest, std::chrono::steady_clock::now() - start);
		late += graph.slot().failed() ? 1 : 0;
		std::this_thread::sleep_for(period);
	}
	CHECK(late == 20);
	CHECK(longest < period);
	CHECK(plugin.failure() == plugin::remote::Failure::None);
	CHECK(eventually(answers));
}

TEST_CASE("a plugin's slow note ends though its host was still busy with it at the note-off (#3168)", "[integration]")
{
	plugins::HostManager::Options options = testOptions();
	options.deadlines.realtimeMinimum = 20ms;
	options.deadlines.realtimeMaximum = 20ms;
	options.deadlines.hang = 10s;
	plugins::HostManager manager(options);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:slownote", "", "GNUbase"});
	const plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph synth(std::move(remote), plugin::ProcessMode::Realtime);
	const std::vector<float> input(128, 0.0f);
	std::vector<float> output; // of the last block
	// Any block can miss its deadline on a busy machine, and is silent then: these wait for one that came in time.
	const auto answers = [&]
	{
		return eventually(
			[&]
			{
				std::this_thread::sleep_for(5ms);
				output = synth.render(input);
				return !synth.slot().failed();
			});
	};
	const auto becomes = [&](bool sounding)
	{
		return (!synth.slot().failed() && silent(output) != sounding) ||
			eventually([&] { return answers() && silent(output) != sounding; });
	};
	const auto note = [](graph::ProcessEvent::Type type, uint16_t velocity)
	{
		graph::ProcessEvent event;
		event.type = type;
		event.key = 60;
		event.velocity = velocity;
		return event;
	};
	const graph::ProcessEvent slow = note(graph::ProcessEvent::Type::NoteOn, 0xFFFF);
	const graph::ProcessEvent quick = note(graph::ProcessEvent::Type::NoteOn, 0x8000);
	const graph::ProcessEvent off = note(graph::ProcessEvent::Type::NoteOff, 0x8000);
	REQUIRE(answers());

	// The host works on the note while two more blocks come: it can take one, and the note-off is in the other. When
	// this thread was held up for so long that the host took that one too, the note is played again.
	REQUIRE(eventually(
		[&]
		{
			synth.render(input, {slow});
			synth.render(input);
			synth.render(input, {off});
			if (!plugin.tookBlock())
				return true;
			REQUIRE(answers());
			return false;
		}));
	// The first block that comes in time is silent, as the note ended at its start.
	REQUIRE(answers());
	CHECK(silent(output));
	CHECK(plugin.failure() == plugin::remote::Failure::None);

	// The next note plays and ends as usual.
	output = synth.render(input, {quick});
	CHECK(becomes(true));
	output = synth.render(input, {off});
	CHECK(becomes(false));
}

TEST_CASE("a values rescan keeps the parameter changes of a block its host can't take yet", "[integration]")
{
	plugins::HostManager::Options options = testOptions();
	options.deadlines.realtimeMinimum = 20ms;
	options.deadlines.realtimeMaximum = 20ms;
	options.deadlines.hang = 10s;
	plugins::HostManager manager(options);
	EngineHost engineHost;
	std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.load({"test:stall", "", "GNUbase"}, &engineHost).get();
	REQUIRE(remote);
	plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph stalling(std::move(remote), plugin::ProcessMode::Realtime);
	LocalHost host;
	SlotGraph reference(localPlugin("test:stall", host), plugin::ProcessMode::Realtime);
	Noise noise;
	const std::vector<float> input = noise.block(128);
	// The change reaches the plugin whether its block is in time or not.
	stalling.render(input, {parameter(0, g_rescan, 1.0)});
	REQUIRE(inTime(stalling, reference, input));

	// The plugin takes 300 ms, then asks for a values rescan: that block and the next are late, and the one after,
	// with the new value, doesn't fit. The rescan comes while that value waits for the next block, and the plugin
	// still reports the old one.
	CHECK(silent(stalling.render(input, {parameter(0, g_stall, 300.0)})));
	CHECK(silent(stalling.render(input)));
	CHECK(silent(stalling.render(input, {parameter(0, g_value, 0.75)})));
	CHECK(eventually([&] { return engineHost.valueRescans == 1; }));
	CHECK(valueOf(plugin, g_value) == 0.75);

	// The next block takes it to the plugin.
	CHECK(inTime(stalling, reference, input));
	CHECK(plugin.failure() == plugin::remote::Failure::None);
	CHECK(valueOf(plugin, g_value) == 0.75);
	CHECK(savedValue(plugin, "test:stall", g_value) == 0.75);
}

TEST_CASE("the first block after a start its host can't take yet keeps its parameter changes, and resets the plugin",
	"[integration]")
{
	plugins::HostManager::Options options = testOptions();
	options.deadlines.realtimeMinimum = 20ms;
	options.deadlines.realtimeMaximum = 20ms;
	options.deadlines.hang = 10s;
	plugins::HostManager manager(options);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:stall", "", "GNUbase"});
	plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph stalling(std::move(remote), plugin::ProcessMode::Realtime);
	LocalHost host;
	SlotGraph reference(localPlugin("test:stall", host), plugin::ProcessMode::Realtime);
	Noise noise;
	const std::vector<float> input = noise.block(128);
	REQUIRE(inTime(stalling, reference, input));
	const double resets = savedValue(plugin, "test:stall", g_resets);

	// The plugin takes 300 ms, and processing stops and starts again meanwhile: the Start doesn't fit, and neither
	// does the first block after it, with a new value.
	CHECK(silent(stalling.render(input, {parameter(0, g_stall, 300.0)})));
	plugin.stopProcessing();
	CHECK(plugin.startProcessing());
	CHECK(silent(stalling.render(input, {parameter(0, g_value, 0.75)})));
	CHECK(inTime(stalling, reference, input));

	// The change reached the plugin, which was reset since.
	CHECK(plugin.failure() == plugin::remote::Failure::None);
	CHECK(savedValue(plugin, "test:stall", g_value) == 0.75);
	CHECK(savedValue(plugin, "test:stall", g_resets) > resets);

	// A start its host takes at once: the first block's change goes with it, and nothing is reset.
	const double settled = savedValue(plugin, "test:stall", g_resets);
	plugin.stopProcessing();
	CHECK(plugin.startProcessing());
	CHECK(stalling.render(input, {parameter(0, g_value, 0.25)}) == reference.render(input));
	CHECK(savedValue(plugin, "test:stall", g_value) == 0.25);
	CHECK(savedValue(plugin, "test:stall", g_resets) == settled);
}

TEST_CASE(
	"a parameter flush on the audio thread before the first block after a start reaches the plugin", "[integration]")
{
	// The host is still busy with a long block when processing stops and starts again, so the Start doesn't fit and
	// goes with the next block. The block takes far longer than its deadline, so this holds on a loaded machine too.
	plugins::HostManager::Options options = testOptions();
	options.deadlines.realtimeMinimum = 100ms;
	options.deadlines.realtimeMaximum = 100ms;
	options.deadlines.hang = 10s;
	plugins::HostManager manager(options);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:stall", "", "GNUbase"});
	plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph stalling(std::move(remote), plugin::ProcessMode::Realtime);
	LocalHost host;
	SlotGraph reference(localPlugin("test:stall", host), plugin::ProcessMode::Realtime);
	Noise noise;
	const std::vector<float> input = noise.block(128);
	REQUIRE(inTime(stalling, reference, input));

	// A flush before the first block keeps its change for that block.
	CHECK(silent(stalling.render(input, {parameter(0, g_stall, 1000.0)})));
	plugin.stopProcessing();
	CHECK(plugin.startProcessing());
	flush(plugin, {paramEvent(g_value, 0.75)});
	CHECK(inTime(stalling, reference, input));
	CHECK(plugin.failure() == plugin::remote::Failure::None);
	CHECK(savedValue(plugin, "test:stall", g_value) == 0.75);
}

TEST_CASE("a parameter flush after a late stop reaches the plugin once its host handled the stop", "[integration]")
{
	plugins::HostManager::Options options = testOptions();
	options.deadlines.realtimeMinimum = 20ms;
	options.deadlines.realtimeMaximum = 20ms;
	options.deadlines.hang = 10s;
	plugins::HostManager manager(options);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:stall", "", "GNUbase"});
	plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph stalling(std::move(remote), plugin::ProcessMode::Realtime);
	LocalHost host;
	SlotGraph reference(localPlugin("test:stall", host), plugin::ProcessMode::Realtime);
	Noise noise;
	const std::vector<float> input = noise.block(128);
	REQUIRE(inTime(stalling, reference, input));

	// The plugin takes 300 ms, so the Stop is late and the host still processes when the flush comes.
	CHECK(silent(stalling.render(input, {parameter(0, g_stall, 300.0)})));
	plugin.stopProcessing();
	flush(plugin, {paramEvent(g_value, 0.75)});
	CHECK(valueOf(plugin, g_value) == 0.75);
	CHECK(eventually([&] { return savedValue(plugin, "test:stall", g_value) == 0.75; }));
	CHECK(plugin.failure() == plugin::remote::Failure::None);
}

TEST_CASE(
	"a parameter flush waits for the blocks its host still has to answer before a state is saved", "[integration]")
{
	plugins::HostManager::Options options = testOptions();
	options.deadlines.realtimeMinimum = 20ms;
	options.deadlines.realtimeMaximum = 20ms;
	options.deadlines.hang = 10s;
	plugins::HostManager manager(options);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:stall", "", "GNUbase"});
	plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph stalling(std::move(remote), plugin::ProcessMode::Realtime);
	Noise noise;
	const std::vector<float> input = noise.block(128);

	// Two real-time blocks are sent while the host sleeps for 200 ms on the first: both miss their deadline and are
	// still unanswered when the flush comes.
	CHECK(silent(stalling.render(input, {parameter(0, g_stall, 200.0)})));
	CHECK(silent(stalling.render(input)));
	flush(plugin, {paramEvent(g_value, 0.5)});
	CHECK(savedValue(plugin, "test:stall", g_value) == 0.5);
	CHECK(plugin.failure() == plugin::remote::Failure::None);
}

TEST_CASE("a parameter flush starts a plugin whose Start didn't get through and waits for the state to have it",
	"[integration]")
{
	plugins::HostManager::Options options = testOptions();
	options.deadlines.realtimeMinimum = 20ms;
	options.deadlines.realtimeMaximum = 20ms;
	options.deadlines.hang = 10s;
	plugins::HostManager manager(options);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:stall", "", "GNUbase"});
	plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph stalling(std::move(remote), plugin::ProcessMode::Realtime);
	LocalHost host;
	SlotGraph reference(localPlugin("test:stall", host), plugin::ProcessMode::Realtime);
	Noise noise;
	const std::vector<float> input = noise.block(128);
	REQUIRE(inTime(stalling, reference, input));

	// A block stalls the host for 300 ms, so the Stop and the new Start are late or don't fit: the Start doesn't get
	// through, and the flush has to send it along for the plugin to take Value.
	CHECK(silent(stalling.render(input, {parameter(0, g_stall, 300.0)})));
	plugin.stopProcessing();
	REQUIRE(plugin.startProcessing());
	flush(plugin, {paramEvent(g_value, 0.5)});
	CHECK(savedValue(plugin, "test:stall", g_value) == 0.5);
	CHECK(plugin.failure() == plugin::remote::Failure::None);
}

TEST_CASE("late blocks before a pause or a new start don't count towards the hang timeout", "[integration]")
{
	plugins::HostManager::Options options = testOptions();
	options.deadlines.realtimeMinimum = 100ms;
	options.deadlines.realtimeMaximum = 100ms;
	options.deadlines.hang = 400ms;
	plugins::HostManager manager(options);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:stall", "", "GNUbase"});
	plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph stalling(std::move(remote), plugin::ProcessMode::Realtime);
	SlotGraph other(createRemote(manager), plugin::ProcessMode::Realtime);
	LocalHost host;
	SlotGraph reference(localPlugin("test:stall", host), plugin::ProcessMode::Realtime);
	SlotGraph otherReference(localPlugin("test:gain", host), plugin::ProcessMode::Realtime);
	Noise noise;
	const std::vector<float> input = noise.block(128);
	REQUIRE(inTime(stalling, reference, input));
	REQUIRE(inTime(other, otherReference, input));

	// A late block, then processing stops and starts again while the host is still busy with it: Stop and Start
	// are late too, or don't fit.
	CHECK(silent(stalling.render(input, {parameter(0, g_stall, 300.0)})));
	plugin.stopProcessing();
	CHECK(plugin.startProcessing());
	CHECK(plugin.failure() == plugin::remote::Failure::None);

	// Long after, another single late block is only silence.
	std::this_thread::sleep_for(600ms);
	CHECK(silent(stalling.render(input, {parameter(0, g_stall, 300.0)})));
	CHECK(plugin.failure() == plugin::remote::Failure::None);
	CHECK(inTime(stalling, reference, input));
	CHECK(plugin.failure() == plugin::remote::Failure::None);

	// The same without stopping: a late block, a pause longer than the hang timeout, another late block.
	CHECK(silent(stalling.render(input, {parameter(0, g_stall, 300.0)})));
	std::this_thread::sleep_for(600ms);
	CHECK(silent(stalling.render(input, {parameter(0, g_stall, 300.0)})));
	CHECK(plugin.failure() == plugin::remote::Failure::None);
	CHECK(inTime(stalling, reference, input));
	CHECK(plugin.failure() == plugin::remote::Failure::None);
	CHECK(!silent(other.render(input)));
	CHECK(manager.hosts().at(0).state == "running");
}

TEST_CASE("a plugin that answers no block for the hang timeout fails, and so do the other plugins of its host",
	"[integration]")
{
	// The other plugin processes offline, so a loaded machine never makes its blocks late: its blocks wait 10 s for
	// the host, and a silent one shows that it never went out.
	constexpr auto hang = 300ms;
	plugins::HostManager::Options options = testOptions();
	options.deadlines.realtimeMinimum = 20ms;
	options.deadlines.realtimeMaximum = 20ms;
	options.deadlines.hang = hang;
	plugins::HostManager manager(options);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:hang", "", "GNUbase"});
	const plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph hanging(std::move(remote), plugin::ProcessMode::Realtime);
	SlotGraph other(createRemote(manager, {"test:hang", "", "GNUbase"}), plugin::ProcessMode::Offline);
	REQUIRE(manager.hosts().size() == 1); // the same vendor: the same process
	Noise noise;
	const std::vector<float> input = noise.block(128);
	CHECK(!silent(other.render(input)));

	// Its blocks are silent, but until the hang timeout it hasn't failed, and the other plugin goes on. A machine that
	// doesn't run this thread for the hang timeout during the first block makes it fail at once.
	const auto start = std::chrono::steady_clock::now();
	CHECK(silent(hanging.render(input, {parameter(0, g_hang, 1.0)})));
	const auto firstEnd = std::chrono::steady_clock::now();
	if (plugin.failure() == plugin::remote::Failure::None)
	{
		// It only fails at a block of its own, so its host isn't hung meanwhile.
		CHECK(!silent(other.render(input)));
		CHECK(!other.slot().failed());
	}
	else
	{
		CHECK(firstEnd - start >= hang);
	}

	// It fails at the first block that ends the hang timeout after its first late block went out, unless the blocks
	// pause for that long, which starts a new run of late blocks. Each block goes out between the start and the end of
	// its render.
	auto previousStart = start;
	bool unbroken = true; // no pause of the hang timeout between two blocks
	while (plugin.failure() == plugin::remote::Failure::None && std::chrono::steady_clock::now() - start < 30s)
	{
		const auto blockStart = std::chrono::steady_clock::now();
		CHECK(silent(hanging.render(input)));
		unbroken = unbroken && std::chrono::steady_clock::now() - previousStart < hang;
		previousStart = blockStart;
		if (plugin.failure() == plugin::remote::Failure::None)
			CHECK_FALSE((unbroken && blockStart - firstEnd >= hang));
		std::this_thread::sleep_for(1ms);
	}
	CHECK(plugin.failure() == plugin::remote::Failure::Deadline);
	CHECK(std::chrono::steady_clock::now() - start >= hang);

	// Then its host is hung: later blocks don't wait for it, nor for the other plugins of its process. The other
	// plugin's block is silent although its instance in the host answers: it never went out.
	CHECK(silent(hanging.render(input)));
	CHECK(silent(other.render(input)));
	CHECK(other.slot().failed());

	std::vector<plugins::PluginFailure> failures;
	CHECK(eventually(
		[&]
		{
			std::vector<plugins::PluginFailure> taken = manager.takeFailures();
			failures.insert(failures.end(), taken.begin(), taken.end());
			return failures.size() == 2;
		}));
	REQUIRE(failures.size() == 2);
	CHECK(failures[0].plugin == "test:hang");
	CHECK(failures[0].reason == "hung");
	CHECK(failures[1].reason == "hung");
	CHECK(manager.hosts().at(0).state == "hung");
}

TEST_CASE("an offline block that misses its deadline makes the plugin hang at once", "[integration]")
{
	plugins::HostManager::Options options = testOptions();
	options.deadlines.offline = 300ms; // longer than the hang timeout
	options.deadlines.hang = 250ms;
	plugins::HostManager manager(options);
	std::unique_ptr<plugin::remote::RemotePlugin> remote = createRemote(manager, {"test:hang", "", "GNUbase"});
	const plugin::remote::RemotePlugin& plugin = *remote;
	SlotGraph hanging(std::move(remote), plugin::ProcessMode::Offline);
	Noise noise;
	const std::vector<float> input = noise.block(128);
	CHECK(silent(hanging.render(input, {parameter(0, g_hang, 1.0)})));
	CHECK(plugin.failure() == plugin::remote::Failure::Deadline);
	CHECK(manager.hosts().at(0).state == "hung");
}

TEST_CASE("a host whose main thread answers nothing for longer than the silence limit gets no new plugins until it "
		  "answers",
	"[integration]")
{
	// Only the silence limit is short: the creates and moves keep the default job deadline, so a loaded machine that
	// doesn't run the host for seconds during one of them doesn't fail it (#2175).
	plugins::HostManager::Options options = testOptions();
	options.deadlines.query = 100ms;
	options.silenceLimit = 500ms;
	plugins::HostManager manager(options);
	const std::unique_ptr<plugin::remote::RemotePlugin> stalling = createRemote(manager, {"test:stall", "", "GNUbase"});
	const std::unique_ptr<plugin::remote::RemotePlugin> before = createRemote(manager);
	REQUIRE(manager.hosts().size() == 1); // the same vendor: the same process

	// The host's main thread takes 1.5 s for a flush: the query isn't answered, and for longer than the silence limit,
	// the host answers nothing. A new plugin of the group goes to a process of its own, with a log of its own. On a
	// loaded machine this thread may run again only after the host answers, so it tries until it is in time.
	std::unique_ptr<plugin::remote::RemotePlugin> spare;
	REQUIRE(eventually(
		[&]
		{
			flush(*stalling, {paramEvent(g_stall, 1500.0)});
			std::this_thread::sleep_for(600ms);
			spare = createRemote(manager);
			return spare->host() != before->host();
		},
		30000ms));
	const std::vector<plugins::HostManager::HostStatus> hosts = manager.hosts();
	REQUIRE(hosts.size() == 2);
	CHECK(hosts[0].group == hosts[1].group);
	CHECK(hosts[0].log != hosts[1].log);

	// Once it answers, the group's plugins go to it again, and a mode change brings the group together.
	REQUIRE(eventually([&] { return before->host()->silence() == std::chrono::steady_clock::duration::zero(); }));
	const std::unique_ptr<plugin::remote::RemotePlugin> after = createRemote(manager);
	CHECK(after->host() == before->host());
	CHECK(manager.setMode(manager.mode()).get().empty());
	CHECK(spare->host() == before->host());
	CHECK(manager.hosts().size() == 1);
}

TEST_CASE("a host whose main thread is busy with a slow call still gets new plugins", "[integration]")
{
	// The job deadline stays the default: a create returns once the host answers, so a long deadline costs nothing,
	// while a loaded machine may not run the host for seconds (a 2 s deadline failed on CI that way).
	plugins::HostManager::Options options = testOptions();
	options.deadlines.query = 100ms;
	plugins::HostManager manager(options);
	const std::unique_ptr<plugin::remote::RemotePlugin> stalling = createRemote(manager, {"test:stall", "", "GNUbase"});
	const std::unique_ptr<plugin::remote::RemotePlugin> before = createRemote(manager);

	// A query that waits behind a 400 ms call misses its deadline, but the host isn't stuck: a new plugin waits for it.
	flush(*stalling, {paramEvent(g_stall, 400.0)});
	const std::unique_ptr<plugin::remote::RemotePlugin> after = createRemote(manager);
	CHECK(after->host() == before->host());
	CHECK(manager.hosts().size() == 1);
}

TEST_CASE(
	"a process mode change during a slow call of the same plugin applies when the plugin activates", "[integration]")
{
	// The slow call is a track info change that waits for the engine's answer, which takes until the test lets it
	// go: the change comes while the track info change holds the plugin's calls, whatever the machine's load.
	plugins::HostManager::Options options = testOptions();
	options.deadlines.query = 200ms;
	plugins::HostManager manager(options);
	HeldTrackInfoHost engineHost;
	const std::unique_ptr<plugin::remote::RemotePlugin> remote =
		manager.load({"test:stall", "", "GNUbase"}, &engineHost).get();
	REQUIRE(remote);
	const HeldTrackInfoHost::Release release(engineHost); // before the plugin goes, if the test ends early
	plugin::remote::RemotePlugin& plugin = *remote;
	REQUIRE(savedValue(plugin, "test:stall", g_offline) == 0.0);
	engineHost.armed.store(true);
	std::thread slow([&] { plugin.trackInfoChanged(); });
	const gnubase::test::StopAndJoin releaseAndJoin(engineHost.released, slow);
	REQUIRE(eventually([&] { return engineHost.held.load(); }, 30000ms));

	// The change doesn't wait for the slow call, and isn't lost: the plugin gets it before it activates. It returns
	// while the slow call still holds the plugin, since only the test ends that; the guard ends it if the change
	// waits.
	std::atomic<bool> changed{false};
	std::atomic<bool> returned{false};
	std::thread change(
		[&]
		{
			changed = plugin.setProcessMode(plugin::ProcessMode::Offline);
			returned = true;
		});
	const gnubase::test::StopAndJoin joinChange(change);
	CHECK(eventually([&] { return returned.load(); }, 30000ms));
	joinChange.join();
	releaseAndJoin.join();
	CHECK(changed);
	CHECK(savedValue(plugin, "test:stall", g_offline) == 0.0);
	REQUIRE(plugin.activate(g_sampleRate, 1, g_maxFrames));
	CHECK(savedValue(plugin, "test:stall", g_offline) == 1.0);
	plugin.deactivate();
}

TEST_CASE("a host process exits when the engine dies, even while a plugin blocks its main thread", "[integration]")
{
	const std::filesystem::path file = std::filesystem::temp_directory_path() /
		("gnubase-hung-host-" + std::to_string(platform::currentProcessId()) + ".txt");
	std::filesystem::remove(file);
	platform::ChildProcess engine =
		platform::ChildProcess::start(GNUBASE_PLUGINHOST, {"--play-engine", file.u8string()});
	// Read until the id is there: on Windows, opening the file can fail for a moment after it appears (a scanner
	// may hold it), which read nothing here once.
	uint32_t host = 0;
	REQUIRE(eventually(
		[&]
		{
			std::ifstream(file) >> host;
			return host != 0;
		},
		20000ms));
	std::error_code ignored;
	std::filesystem::remove(file, ignored);
	CHECK(platform::processExists(host));

	engine.kill();
	CHECK(eventually([&] { return !platform::processExists(host); }));
}

#ifdef _WIN32
TEST_CASE("a plugin host reports an argument that is no valid text", "[integration]")
{
	// Half of a surrogate pair, which a Windows file name may have but UTF-8 can't. The outer quotes are cmd's.
	const std::wstring command = L"\"\"" + std::filesystem::u8path(GNUBASE_PLUGINHOST).make_preferred().wstring() +
		L"\" --connect none --scan \xD800.clap 2>&1\"";
	std::FILE* output = _wpopen(command.c_str(), L"r");
	REQUIRE(output != nullptr);
	std::string text;
	std::array<char, 256> buffer{};
	while (std::fgets(buffer.data(), static_cast<int>(buffer.size()), output) != nullptr)
		text += buffer.data();
	const int code = _pclose(output);
	INFO(text);
	CHECK(code == 1);
	// Not the message of the tests' host, which catches what runPluginHost lets through.
	CHECK(text.rfind("GNUbase plugin host: ", 0) == 0);
}
#endif

TEST_CASE("the hosting mode and overrides are user settings restored at startup", "[integration]")
{
	const test::TempDir dir;
	{
		Engine engine(audio::makeBackends(), dir.path());
		Client client(engine);
		const auto call = [&client](const std::string& command, Json parameters = Json::object())
		{
			const Result result = client.call(command, std::move(parameters));
			INFO(command << " failed: " << result.error);
			REQUIRE(result.ok());
			return result.value;
		};
		CHECK(call("pluginhost.get").at("mode") == "perVendor");
		CHECK(call("settings.get", {{"key", "plugins.hostingMode"}}).at("value") == "perVendor");
		CHECK(call("settings.get", {{"key", "plugins.hostingOverrides"}}).at("value") == Json::object());

		CHECK(call("pluginhost.setMode", {{"mode", "perInstance"}}).at("mode") == "perInstance");
		CHECK(call("settings.get", {{"key", "plugins.hostingMode"}}).at("value") == "perInstance");
		CHECK(call("pluginhost.setOverride", {{"plugin", "clap:com.example.synth"}, {"mode", "shared"}})
				  .at("overrides")
				  .at("clap:com.example.synth") == "shared");
		CHECK(call("settings.get", {{"key", "plugins.hostingOverrides"}}).at("value") ==
			Json({{"clap:com.example.synth", "shared"}}));

		// The setting itself changes the hosting mode too, as settings.set does for every setting.
		call("settings.set", {{"key", "plugins.hostingMode"}, {"value", "perPlugin"}});
		CHECK(call("pluginhost.get").at("mode") == "perPlugin");
		CHECK(engine.pluginHosts().mode() == plugins::HostingMode::PerPlugin);
	}
	Engine restarted(audio::makeBackends(), dir.path());
	Client client(restarted);
	const Result state = client.call("pluginhost.get");
	REQUIRE(state.ok());
	CHECK(state.value.at("mode") == "perPlugin");
	CHECK(state.value.at("overrides") == Json({{"clap:com.example.synth", "shared"}}));
	CHECK(restarted.pluginHosts().mode() == plugins::HostingMode::PerPlugin);
	CHECK(restarted.pluginHosts().overrides().at("clap:com.example.synth") == plugins::HostingMode::Shared);
}

TEST_CASE("the hosting mode is set through engine commands, and the moves are reported", "[integration]")
{
	Engine engine;
	Client client(engine);
	Result result = client.call("pluginhost.get");
	REQUIRE(result.ok());
	CHECK(result.value.at("mode") == "perVendor");
	CHECK(result.value.at("defaultMode") == "perVendor");
	CHECK(result.value.at("hosts").empty());

	result = client.call("pluginhost.setMode", {{"mode", "perInstance"}});
	REQUIRE(result.ok());
	CHECK(result.value.at("mode") == "perInstance");
	CHECK(engine.pluginHosts().mode() == plugins::HostingMode::PerInstance);
	CHECK(!client.call("pluginhost.setMode", {{"mode", "inProcess"}}).ok()); // there is no in-process mode

	// The moves run in the background; when they are done, the engine says so.
	bool changed = false;
	const auto deadline = std::chrono::steady_clock::now() + 5s;
	while (!changed && std::chrono::steady_clock::now() < deadline)
	{
		const std::optional<Message> message = client.wait(100ms);
		const auto* event = message ? std::get_if<Event>(&*message) : nullptr;
		if (event != nullptr && event->name == "pluginhost.changed")
		{
			CHECK(event->data.at("mode") == "perInstance");
			CHECK(!event->data.contains("errors"));
			changed = true;
		}
	}
	CHECK(changed);

	result = client.call("pluginhost.setOverride", {{"plugin", "clap:com.example.synth"}, {"mode", "shared"}});
	REQUIRE(result.ok());
	CHECK(result.value.at("overrides").at("clap:com.example.synth") == "shared");
	result = client.call("pluginhost.setOverride", {{"plugin", "clap:com.example.synth"}, {"mode", nullptr}});
	REQUIRE(result.ok());
	CHECK(result.value.at("overrides").empty());

	result = client.call("pluginhost.check");
	REQUIRE(result.ok());
	CHECK(result.value.at("failures").empty());
}

TEST_CASE("control messages larger than the ring arrive in parts", "[unit]")
{
	ControlPair pair;
	plugin::remote::MessageWriter writer(pair.engine);
	plugin::remote::MessageReader reader(pair.host);
	const std::vector<uint8_t> body = pattern(20000, 7); // five times the ring
	plugin::remote::SendResult sent = plugin::remote::SendResult::Closed;
	std::thread sender([&] { sent = writer.send(plugin::remote::Message::LoadState, {3, 4}, body, 5s); });
	plugin::remote::ControlMessage message;
	const ipc::ReadStatus status = readMessage(reader, pair.host, message);
	sender.join();
	CHECK(sent == plugin::remote::SendResult::Sent);
	REQUIRE(status == ipc::ReadStatus::Ok);
	CHECK(message.type == plugin::remote::Message::LoadState);
	CHECK(message.header.request == 3);
	CHECK(message.header.instance == 4);
	CHECK(message.body == body);
	CHECK(!message.tooLarge);
	CHECK(reader.droppedParts() == 0);
}

TEST_CASE("a control message whose sender gave up halfway never puts the stream out of step", "[unit]")
{
	ControlPair pair;
	plugin::remote::MessageWriter writer(pair.engine);
	plugin::remote::MessageReader reader(pair.host);

	// Nobody reads: the sender gives up after the parts that fit.
	CHECK(writer.send(plugin::remote::Message::LoadState, {1, 1}, pattern(20000, 1), 50ms) ==
		plugin::remote::SendResult::Timeout);
	plugin::remote::ControlMessage message;
	CHECK(reader.read(message) == ipc::ReadStatus::Empty); // the partial message never completes

	// The next message arrives whole, and the parts of the partial one are dropped.
	const std::vector<uint8_t> body = pattern(9000, 2);
	plugin::remote::SendResult sent = plugin::remote::SendResult::Closed;
	std::thread sender([&] { sent = writer.send(plugin::remote::Message::SaveState, {2, 1}, body, 5s); });
	const ipc::ReadStatus status = readMessage(reader, pair.host, message);
	sender.join();
	CHECK(sent == plugin::remote::SendResult::Sent);
	REQUIRE(status == ipc::ReadStatus::Ok);
	CHECK(message.type == plugin::remote::Message::SaveState);
	CHECK(message.header.request == 2);
	CHECK(message.body == body);
	CHECK(reader.droppedParts() > 0);

	// A part without its header breaks the protocol.
	const uint32_t garbage = 0;
	REQUIRE(pair.engine.sendControl(static_cast<uint16_t>(plugin::remote::Message::Reply), 1, &garbage, 2));
	CHECK(readMessage(reader, pair.host, message) == ipc::ReadStatus::Corrupt);
}

TEST_CASE("control messages over the size limit are refused before they are sent", "[unit]")
{
	ControlPair pair;
	plugin::remote::MessageWriter small(pair.engine, 1000);
	plugin::remote::MessageReader reader(pair.host);
	CHECK(small.send(plugin::remote::Message::LoadState, {1, 1}, pattern(2000, 3), 1s) ==
		plugin::remote::SendResult::TooLarge);
	plugin::remote::ControlMessage message;
	CHECK(reader.read(message) == ipc::ReadStatus::Empty); // nothing went out

	// A receiver with a smaller limit gets the header only, so it can answer with an error.
	plugin::remote::MessageWriter writer(pair.engine);
	plugin::remote::MessageReader limited(pair.host, 1000);
	plugin::remote::SendResult sent = plugin::remote::SendResult::Closed;
	std::thread sender([&] { sent = writer.send(plugin::remote::Message::LoadState, {5, 6}, pattern(3000, 4), 5s); });
	const ipc::ReadStatus status = readMessage(limited, pair.host, message);
	sender.join();
	CHECK(sent == plugin::remote::SendResult::Sent);
	REQUIRE(status == ipc::ReadStatus::Ok);
	CHECK(message.tooLarge);
	CHECK(message.header.request == 5);
	CHECK(message.header.instance == 6);
	CHECK(message.body.empty());

	// The next message is fine.
	std::thread next([&] { sent = writer.send(plugin::remote::Message::Describe, {7, 6}, {}, 5s); });
	CHECK(readMessage(limited, pair.host, message) == ipc::ReadStatus::Ok);
	next.join();
	CHECK(!message.tooLarge);
	CHECK(message.header.request == 7);
}

TEST_CASE("the plugin protocol's reader never reads past its data", "[unit]")
{
	plugin::remote::Writer writer;
	writer.string("test:gain");
	writer.u32(7);
	std::vector<uint8_t> data = writer.data();
	{
		plugin::remote::Reader reader(data);
		CHECK(reader.string() == "test:gain");
		CHECK(reader.u32() == 7);
		CHECK(reader.ok());
		CHECK(reader.u8() == 0);
		CHECK(!reader.ok());
	}
	// A size larger than the data.
	data[0] = 0xff;
	plugin::remote::Reader reader(data);
	CHECK(reader.string().empty());
	CHECK(!reader.ok());
	plugin::remote::PluginInfo info;
	plugin::remote::Reader truncated(data.data(), 3);
	CHECK(!plugin::remote::read(truncated, info));
}

TEST_CASE("a plugin's texts are read as UTF-8 up to a limit, what identifies a preset as it is", "[unit]")
{
	using plugin::remote::g_maxText;
	const std::string tooLong(g_maxText + 1, 'x');
	const std::string longest(g_maxText, 'x');

	plugin::remote::ScanResult scan;
	scan.format = "test";
	scan.plugins.resize(1);
	plugin::Descriptor& written = scan.plugins[0];
	written.id = "test:\xE4";
	written.formatId = "\xE4";
	written.name = tooLong;
	written.vendor = tooLong;
	written.version = tooLong;
	written.features = {"instrument", tooLong};
	plugin::remote::Writer writer;
	plugin::remote::writeScanResult(writer, scan);
	plugin::remote::Reader reader(writer.data());
	plugin::remote::ScanResult result;
	REQUIRE(plugin::remote::readScanResult(reader, result));
	CHECK(reader.remaining() == 0);
	REQUIRE(result.plugins.size() == 1);
	const plugin::Descriptor& descriptor = result.plugins[0];
	CHECK(descriptor.id == "test:\xEF\xBF\xBD");
	CHECK(descriptor.formatId == "\xEF\xBF\xBD");
	CHECK(descriptor.name == longest);
	CHECK(descriptor.vendor == longest);
	CHECK(descriptor.version == longest);
	CHECK(descriptor.features == std::vector<std::string>{"instrument", longest});

	plugin::PresetInfo preset;
	preset.name = tooLong;
	preset.location = tooLong;
	preset.key = "\xE4";
	preset.category = tooLong;
	plugin::remote::Writer presetWriter;
	write(presetWriter, preset);
	plugin::remote::Reader presetReader(presetWriter.data());
	plugin::PresetInfo read;
	REQUIRE(plugin::remote::read(presetReader, read));
	CHECK(read.name == longest);
	CHECK(read.category == longest);
	CHECK(read.location == tooLong);
	CHECK(read.key == "\xE4");
}

namespace
{
	// A plugin file whose plugins have ids that the engine can't have as they are. It makes no plugin, but says which
	// one it was asked for.
	class OddIds final : public pluginhost::Format
	{
	public:
		explicit OddIds(std::vector<std::string>& created) : m_created(created) {}
		std::string_view name() const override { return "odd"; }
		bool handles(std::string_view /*path*/) const override { return true; }
		std::unique_ptr<plugin::Factory> load(const std::string& /*path*/) override
		{
			return std::make_unique<Factory>(m_created);
		}

		static std::string longId() { return "odd:" + std::string(plugin::remote::g_maxText, 'x'); }

	private:
		class Factory final : public plugin::Factory
		{
		public:
			explicit Factory(std::vector<std::string>& created) : m_created(created)
			{
				for (const std::string& id : {std::string("odd:plain"), std::string("odd:Ger\xE4t"), longId()})
				{
					m_descriptors.emplace_back();
					m_descriptors.back().id = id;
				}
			}
			size_t count() const override { return m_descriptors.size(); }
			const plugin::Descriptor& descriptor(size_t index) const override { return m_descriptors.at(index); }
			std::unique_ptr<plugin::Plugin> create(std::string_view id, plugin::Host& /*host*/) override
			{
				m_created.emplace_back(id);
				return nullptr;
			}

		private:
			std::vector<std::string>& m_created;
			std::vector<plugin::Descriptor> m_descriptors;
		};

		std::vector<std::string>& m_created;
	};
}

TEST_CASE("the host process finds a plugin by the id that the engine has of it", "[unit]")
{
	std::vector<std::string> created;
	pluginhost::Formats formats;
	formats.add(std::make_unique<OddIds>(created));
	LocalHost host;
	for (const std::string& id : {std::string("odd:plain"), std::string("odd:Ger\xEF\xBF\xBDt"),
			 OddIds::longId().substr(0, plugin::remote::g_maxText), std::string("odd:none\xEF\xBF\xBD")})
		CHECK_THROWS(formats.create(id, "file", host));
	CHECK(created == std::vector<std::string>{"odd:plain", "odd:Ger\xE4t", OddIds::longId(), "odd:none\xEF\xBF\xBD"});
}

TEST_CASE("the entries a plugin adds to the host's menu are checked: count, labels and submenus", "[unit]")
{
	using plugin::MenuItem;
	const MenuItem entry{MenuItem::Kind::Entry, 1, "Entry", true, false};
	const MenuItem begin{MenuItem::Kind::BeginSubmenu, 0, "More", true, false};
	const MenuItem end{MenuItem::Kind::EndSubmenu, 0, "", true, false};
	CHECK(plugin::remote::validMenu({}));
	CHECK(plugin::remote::validMenu({entry, begin, begin, entry, end, end, entry}));
	CHECK(!plugin::remote::validMenu({begin, entry}));
	CHECK(!plugin::remote::validMenu({end, begin}));
	CHECK(!plugin::remote::validMenu({begin, end, end}));

	CHECK(plugin::remote::validMenu(std::vector<MenuItem>(plugin::remote::g_maxMenuItems, entry)));
	CHECK(!plugin::remote::validMenu(std::vector<MenuItem>(plugin::remote::g_maxMenuItems + 1, entry)));
	MenuItem labelled = entry;
	labelled.label.assign(plugin::remote::g_maxMenuLabel, 'x');
	CHECK(plugin::remote::validMenu({labelled}));
	plugin::remote::Writer largest; // a question with the largest menu: no larger one is taken from a host process
	for (uint32_t field = 0; field < 4; ++field) // the time left, the parameter and the position
		largest.u32(field);
	write(largest, std::vector<MenuItem>(plugin::remote::g_maxMenuItems, labelled));
	CHECK(largest.data().size() == plugin::remote::g_maxQuestion);
	labelled.label += 'x';
	CHECK(!plugin::remote::validMenu({labelled}));

	for (const char* valid : {"\xc3\xbc", "\xe2\x82\xac 1", "\xf0\x9f\x8e\xb9"})
	{
		labelled.label = valid;
		CHECK(plugin::remote::validMenu({labelled}));
	}
	// Not valid UTF-8: a byte on its own, cut short, overlong, a surrogate and beyond Unicode.
	for (const char* invalid : {"a\xfc", "\x80", "\xe2\x82", "\xc0\xaf", "\xed\xa0\x80", "\xf4\x90\x80\x80"})
	{
		labelled.label = invalid;
		CHECK(!plugin::remote::validMenu({labelled}));
	}
}

TEST_CASE("the plugin protocol reads at most one audio port request per port", "[unit]")
{
	const auto roundTrip = [](uint32_t count)
	{
		const std::vector<plugin::AudioPortRequest> requests(count, {true, 0, 1, plugin::ChannelLayout::Mono, 0});
		plugin::remote::Writer writer;
		plugin::remote::write(writer, requests);
		const std::vector<uint8_t> data = writer.data();
		plugin::remote::Reader reader(data);
		std::vector<plugin::AudioPortRequest> got;
		const bool ok = plugin::remote::read(reader, got);
		CHECK(got.size() == (ok ? count : 0));
		return ok;
	};
	CHECK(roundTrip(2 * plugin::remote::g_maxPorts));
	CHECK(!roundTrip((2 * plugin::remote::g_maxPorts) + 1));
}

TEST_CASE("plugin infos with empty names round-trip, however many parameters they have", "[unit]")
{
	// Unnamed, one-letter and numbered parameters and ports are common; empty names make each record its shortest.
	plugin::remote::PluginInfo info;
	info.descriptor.id = "test:gain";
	info.extensions = {"params"};
	for (const uint32_t id : {0U, 1U})
	{
		plugin::AudioPortInfo port;
		port.id = id;
		port.channelCount = 2;
		info.inputs.push_back(port);
		info.outputs.push_back(port);
	}
	for (uint32_t i = 0; i < 100; ++i)
	{
		plugin::ParamInfo param;
		param.id = i + 1;
		param.maximum = 1.0;
		param.name = i % 2 == 0 ? "" : "A";
		param.unit = i % 2 == 0 ? "" : "dB";
		info.params.push_back(param);
		info.values.push_back(static_cast<double>(i) / 100.0);
	}
	info.latency = 64;
	info.tail = 7;
	plugin::remote::Writer writer;
	plugin::remote::write(writer, info);

	plugin::remote::Reader reader(writer.data());
	plugin::remote::PluginInfo read;
	REQUIRE(plugin::remote::read(reader, read));
	CHECK(reader.remaining() == 0);
	CHECK(read.inputs.size() == 2);
	CHECK(read.outputs.size() == 2);
	REQUIRE(read.params.size() == 100);
	CHECK(read.params[0].name.empty());
	CHECK(read.params[0].module.empty());
	CHECK(read.params[0].unit.empty());
	CHECK(read.params[1].unit == "dB");
	CHECK(read.params[99].id == 100);
	CHECK(read.params[99].name == "A");
	CHECK(read.params[99].unit == "dB");
	CHECK(read.values == info.values);
	CHECK(read.latency == 64);
	CHECK(read.tail == 7);

	// One byte short is still refused.
	plugin::remote::Reader truncated(writer.data().data(), writer.data().size() - 1);
	plugin::remote::PluginInfo partial;
	CHECK(!plugin::remote::read(truncated, partial));
}

TEST_CASE("plugin infos with a latency above the limit are refused, whatever their tail", "[unit]")
{
	// What a host process may send: an info as written, with any number in it.
	const auto reads = [](uint32_t latency, uint32_t tail)
	{
		plugin::remote::PluginInfo info;
		info.descriptor.id = "test:gain";
		info.latency = latency;
		info.tail = tail;
		plugin::remote::Writer writer;
		plugin::remote::write(writer, info);
		plugin::remote::Reader reader(writer.data());
		plugin::remote::PluginInfo read;
		const bool ok = plugin::remote::read(reader, read);
		CHECK((!ok || (read.latency == latency && read.tail == tail)));
		return ok;
	};
	constexpr uint32_t most = std::numeric_limits<uint32_t>::max();
	CHECK(reads(0, 0));
	CHECK(reads(plugin::g_maxPluginLatency, 0));
	CHECK(!reads(plugin::g_maxPluginLatency + 1, 0));
	// Within a block of 2^32: a ring of the latency and a block would have a 32-bit length of nearly nothing.
	CHECK(!reads(most - 255, 0));
	CHECK(!reads(most, 0));
	// The tail is a time and never a size: every number is one, the endless tail being the largest.
	CHECK(reads(64, plugin::g_infiniteTail));
	CHECK(reads(64, plugin::g_infiniteTail - 1));
	CHECK(!reads(most, plugin::g_infiniteTail));
}

TEST_CASE("plugin infos whose ports have more channels than an audio connection are refused", "[unit]")
{
	const auto ports = [](const std::vector<uint32_t>& channels)
	{
		std::vector<plugin::AudioPortInfo> list;
		list.reserve(channels.size());
		for (const uint32_t count : channels)
		{
			plugin::AudioPortInfo port;
			port.id = static_cast<uint32_t>(list.size());
			port.channelCount = count;
			list.push_back(port);
		}
		return list;
	};
	const auto reads = [&ports](const std::vector<uint32_t>& inputs, const std::vector<uint32_t>& outputs)
	{
		plugin::remote::PluginInfo info;
		info.descriptor.id = "test:gain";
		info.inputs = ports(inputs);
		info.outputs = ports(outputs);
		plugin::remote::Writer writer;
		plugin::remote::write(writer, info);
		plugin::remote::Reader reader(writer.data());
		plugin::remote::PluginInfo read;
		return plugin::remote::read(reader, read);
	};
	constexpr uint32_t most = plugin::remote::g_maxPluginChannels;
	CHECK(reads({}, {}));
	CHECK(reads({most}, {most}));
	CHECK(reads({most / 2, most / 2}, {2}));
	CHECK(!reads({most + 1}, {2}));
	CHECK(!reads({2}, {most + 1}));
	CHECK(!reads({most - 1, 2}, {2}));
	CHECK(!reads({2}, {most, 1}));
	// Counts whose sum is small in 32 bits: 2, 5 and 0.
	CHECK(!reads({0xffffffff, 3}, {2}));
	CHECK(!reads({2}, {0xffffffff, 2, 4}));
	CHECK(!reads({0x80000000, 0x80000000}, {2}));
	CHECK(plugin::remote::channelsOf(ports({0xffffffff, 3})) == 0x100000002ULL);
	CHECK(plugin::remote::channelsOf(ports(std::vector<uint32_t>(plugin::remote::g_maxPorts, 0xffffffff))) ==
		plugin::remote::g_maxPorts * 0xffffffffULL);
}

TEST_CASE("plugin hosts find the engine's process and their program", "[unit]")
{
	CHECK(platform::processExists(platform::currentProcessId()));
	CHECK(platform::currentExecutablePath().filename().string().find("gnubase-tests") == 0);
	platform::ChildProcess child = platform::ChildProcess::start(GNUBASE_PLUGINHOST, {});
	const uint32_t id = child.id();
	CHECK(child.wait(5000ms) == 2); // no connection given
	CHECK(!platform::processExists(id));
}

namespace
{
	// A plugin that asks its host for a timer and, on POSIX, a pipe's read end, and counts what the host serves.
	class TimedPlugin final : public plugin::Plugin, public plugin::Timers, public plugin::FileDescriptors
	{
	public:
		// What the plugin unregistered in its destructor, for the test: the host's lists must still be alive then.
		struct Unregistered
		{
			int timers = 0;
			int files = 0;
		};

		TimedPlugin(plugin::Host& host, Unregistered& unregistered) : m_host(host), m_unregistered(unregistered) {}
		// Many plugins unregister what they registered in their destructor, and that reaches the host's lists.
		~TimedPlugin() override
		{
			if (m_timerId != 0)
			{
				if (auto* timers = plugin::extension<plugin::HostTimers>(m_host))
					m_unregistered.timers += timers->unregisterTimer(m_timerId) ? 1 : 0;
			}
#ifndef _WIN32
			if (m_pipe[0] >= 0)
			{
				if (auto* descriptors = plugin::extension<plugin::HostFileDescriptors>(m_host))
					m_unregistered.files += descriptors->unregisterFileDescriptor(m_pipe[0]) ? 1 : 0;
				::close(m_pipe[0]);
			}
			if (m_pipe[1] >= 0)
				::close(m_pipe[1]);
#endif
		}
		TimedPlugin(const TimedPlugin&) = delete;
		TimedPlugin& operator=(const TimedPlugin&) = delete;

		const plugin::Descriptor& descriptor() const override { return m_descriptor; }

		bool init() override
		{
			auto* timers = plugin::extension<plugin::HostTimers>(m_host);
			if (timers == nullptr)
				return false;
			m_timerId = timers->registerTimer(1);
			if (m_timerId == 0)
				return false;
#ifndef _WIN32
			auto* descriptors = plugin::extension<plugin::HostFileDescriptors>(m_host);
			if (descriptors == nullptr || ::pipe(m_pipe) != 0)
				return false;
			if (!descriptors->registerFileDescriptor(m_pipe[0], plugin::FileDescriptorRead))
				return false;
#endif
			return true;
		}

		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		plugin::ProcessStatus process(const plugin::Process& /*process*/) noexcept override
		{
			return plugin::ProcessStatus::Continue;
		}

		void* extension(std::string_view id) override
		{
			return plugin::provide<plugin::Timers, plugin::FileDescriptors>(this, id);
		}

		// Timers, FileDescriptors
		void timerFired(uint32_t timerId) noexcept override
		{
			lastTimer = timerId;
			++timerCallbacks;
		}

		void fileDescriptorReady(int fd, uint32_t flags) noexcept override
		{
			lastFd = fd;
			lastFlags = flags;
			++fdCallbacks;
		}

		uint32_t timerId() const { return m_timerId; }
#ifndef _WIN32
		int readFd() const { return m_pipe[0]; }
		int writeFd() const { return m_pipe[1]; }
#endif

		int timerCallbacks = 0;
		uint32_t lastTimer = 0;
		int fdCallbacks = 0;
		int lastFd = -1;
		uint32_t lastFlags = 0;

	private:
		plugin::Host& m_host;
		Unregistered& m_unregistered;
		plugin::Descriptor m_descriptor{"test:timed", "test", "org.gnubase.test.timed", "Timed", "GNUbase", "1", {}};
		uint32_t m_timerId = 0;
#ifndef _WIN32
		int m_pipe[2] = {-1, -1};
#endif
	};
}

TEST_CASE("the host process serves the timers and file descriptor watches a plugin registers", "[unit]")
{
	TimedPlugin::Unregistered unregistered;
	{
		plugin::remote::PluginStub stub;
		auto owned = std::make_unique<TimedPlugin>(stub, unregistered);
		TimedPlugin& plugin = *owned;
		REQUIRE(plugin.init()); // it registers with the stub before the stub gets it, as in the host process
		stub.setPlugin(std::move(owned));
		REQUIRE(stub.plugin() == &plugin);

		const auto deadline = std::chrono::steady_clock::now() + 2s;
		while (plugin.timerCallbacks == 0 && std::chrono::steady_clock::now() < deadline)
		{
			stub.idle();
			std::this_thread::sleep_for(1ms);
		}
		CHECK(plugin.timerCallbacks > 0);
		CHECK(plugin.lastTimer == plugin.timerId());

#ifndef _WIN32
		const char byte = 'x';
		REQUIRE(::write(plugin.writeFd(), &byte, 1) == 1);
		const auto fdDeadline = std::chrono::steady_clock::now() + 2s;
		while (plugin.fdCallbacks == 0 && std::chrono::steady_clock::now() < fdDeadline)
		{
			stub.idle();
			std::this_thread::sleep_for(1ms);
		}
		CHECK(plugin.fdCallbacks > 0);
		CHECK(plugin.lastFd == plugin.readFd());
		CHECK((plugin.lastFlags & plugin::FileDescriptorRead) != 0);
#endif
	}
	// The stub destroys the plugin first, so its destructor still reaches live lists when it unregisters.
	CHECK(unregistered.timers == 1);
#ifndef _WIN32
	CHECK(unregistered.files == 1);
#endif
}

namespace
{
	// A plugin with an editor that keeps what it hears of its popups.
	class MenuPlugin final : public plugin::Plugin, public plugin::MenuPopup, public plugin::Gui
	{
	public:
		const plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override { return true; }
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		plugin::ProcessStatus process(const plugin::Process& /*process*/) noexcept override
		{
			return plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view id) override
		{
			return plugin::provide<plugin::MenuPopup, plugin::Gui>(this, id);
		}

		void hostMenuClosed(uint32_t popup, bool chosen, uint32_t action) noexcept override
		{
			++closed;
			lastPopup = popup;
			lastChosen = chosen;
			lastAction = action;
		}

		bool guiIsApiSupported(plugin::WindowApi /*api*/, bool /*floating*/) const override { return true; }
		bool guiCreate(plugin::WindowApi /*api*/, bool /*floating*/) override { return true; }
		void guiDestroy() override {}
		bool guiSetScale(double /*scale*/) override { return true; }
		bool guiSize(uint32_t& /*width*/, uint32_t& /*height*/) const override { return false; }
		bool guiCanResize() const override { return false; }
		bool guiAdjustSize(uint32_t& /*width*/, uint32_t& /*height*/) const override { return false; }
		bool guiSetSize(uint32_t /*width*/, uint32_t /*height*/) override { return false; }
		bool guiSetParent(const plugin::WindowHandle& /*parent*/) override { return true; }
		bool guiSetTransient(const plugin::WindowHandle& /*owner*/) override { return true; }
		bool guiShow() override { return true; }
		bool guiHide() override { return true; }

		int closed = 0;
		uint32_t lastPopup = 0;
		bool lastChosen = false;
		uint32_t lastAction = 0;

	private:
		plugin::Descriptor m_descriptor{"test:menu", "test", "org.gnubase.test.menu", "Menu", "GNUbase", "1", {}};
	};
}

TEST_CASE("the stub tells a plugin only of its open popup and of the entries it offered", "[unit]")
{
	using plugin::MenuItem;
	using plugin::remote::Message;
	plugin::remote::PluginStub stub;
	uint32_t shown = 0;
	int questions = 0;
	const auto answer = [&](Message question, const std::vector<uint8_t>& /*body*/, std::vector<uint8_t>& reply)
	{
		++questions;
		plugin::remote::Writer writer;
		if (question == Message::HostMenuPopupWith)
			writer.u32(++shown);
		else
			writer.u8(1);
		reply = writer.data();
		return true;
	};
	stub.setHostMenus(plugin::remote::OffersContextMenu, answer);
	CHECK(plugin::extension<plugin::HostContextMenu>(stub) != nullptr);
	CHECK(plugin::extension<plugin::HostMenuPopup>(stub) == nullptr); // the engine has none
	stub.setHostMenus(plugin::remote::OffersContextMenu | plugin::remote::OffersMenuPopup, answer);
	REQUIRE(plugin::extension<plugin::HostMenuPopup>(stub) != nullptr);

	auto owned = std::make_unique<MenuPlugin>();
	const MenuPlugin& plugin = *owned;
	stub.setPlugin(std::move(owned));
	const auto handle = [&](Message type, const plugin::remote::Writer& body)
	{
		plugin::remote::Reader request(body.data());
		plugin::remote::Writer reply;
		std::string error;
		return stub.handle(type, request, reply, error);
	};
	const auto close = [&](uint32_t popup, uint32_t action)
	{
		plugin::remote::Writer body;
		body.u32(popup);
		body.u8(1);
		body.u32(action);
		REQUIRE(handle(Message::HostMenuClosed, body));
	};
	const std::vector<MenuItem> items{
		{MenuItem::Kind::Entry, 5, "On", true, false}, {MenuItem::Kind::Entry, 6, "Off", false, false}};
	const auto open = [&] { return stub.popUpHostMenu(plugin::g_noParam, items, 1, 2); };

	REQUIRE(open() == 1);
	close(2, 5); // another popup
	CHECK(plugin.closed == 0);
	close(1, 5);
	CHECK(plugin.closed == 1);
	CHECK(plugin.lastPopup == 1);
	CHECK(plugin.lastChosen);
	CHECK(plugin.lastAction == 5);
	close(1, 5); // closed already
	CHECK(plugin.closed == 1);
	REQUIRE(open() == 2);
	close(2, 6); // a disabled entry: closed without a choice
	CHECK(plugin.closed == 2);
	CHECK(!plugin.lastChosen);

	// A popup without entries of the plugin replaces the open one, and closing the editor drops it.
	REQUIRE(open() == 3);
	REQUIRE(stub.hostContextMenuPopup(plugin::g_noParam, 1, 2));
	close(3, 5);
	CHECK(plugin.closed == 2);
	REQUIRE(open() == 4);
	REQUIRE(handle(Message::GuiDestroy, {}));
	close(4, 5);
	CHECK(plugin.closed == 2);

	CHECK(!handle(Message::HostMenuClosed, {})); // cut short

	// Neither broken entries nor a call off the main thread reach the engine.
	questions = 0;
	CHECK(stub.popUpHostMenu(plugin::g_noParam, {{MenuItem::Kind::EndSubmenu, 0, "", true, false}}, 1, 2) == 0);
	bool offThread = true;
	std::thread([&] { offThread = stub.hostContextMenuCanPopup(); }).join();
	CHECK(!offThread);
	CHECK(questions == 0);
}

namespace
{
	// The engine's side of the menu for test:menu: notes the entries it runs.
	class MenuEngine final : public plugin::Host, public plugin::HostContextMenu
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override { return plugin::provide<plugin::HostContextMenu>(this, id); }
		bool populateHostContextMenu(uint32_t /*param*/, std::vector<plugin::MenuItem>& /*items*/) override
		{
			return false;
		}
		bool performHostContextMenuAction(uint32_t /*param*/, uint32_t action) override
		{
			performed.push_back(action);
			return true;
		}
		bool hostContextMenuCanPopup() const override { return false; }
		bool hostContextMenuPopup(uint32_t /*param*/, int32_t /*x*/, int32_t /*y*/) override { return false; }

		std::vector<uint32_t> performed;
	};

	// test:menu in a host process of its own, whose questions only the test answers, with refresh().
	struct MenuFixture
	{
		MenuFixture()
		{
			REQUIRE(remote.init());
			remote.onNotification(
				[this]
				{
					++notified;
					while (hold)
						std::this_thread::sleep_for(1ms);
				});
		}
		~MenuFixture() { hold = false; }
		MenuFixture(const MenuFixture&) = delete;
		MenuFixture& operator=(const MenuFixture&) = delete;
		MenuFixture(MenuFixture&&) = delete;
		MenuFixture& operator=(MenuFixture&&) = delete;

		static std::shared_ptr<plugin::remote::HostConnection> launch()
		{
			plugin::remote::LaunchOptions options;
			options.executable = GNUBASE_PLUGINHOST;
			return plugin::remote::HostConnection::launch(options);
		}
		static plugin::remote::Deadlines deadlines()
		{
			plugin::remote::Deadlines patient;
			patient.query = 30s; // so a loaded machine doesn't make the test's own calls late
			return patient;
		}
		void ask(double value)
		{
			plugin::EventList in(1);
			plugin::EventList out(4);
			plugin::Event event;
			event.type = plugin::EventType::ParamValue;
			event.param = 1;
			event.value = value;
			in.push(event);
			remote.flushParams(in, out);
		}

		MenuEngine engine;
		std::atomic<int> notified{0};
		std::atomic<bool> hold{false}; // the plugin control thread stays in the next notification
		plugin::remote::RemotePlugin remote{"test:menu", "", launch(), deadlines(), &engine};
	};
}

TEST_CASE("a menu question outside a request is over once the rest of the plugin's time is", "[integration]")
{
	MenuFixture f;
	// The first answer comes so late that the second question has at most 300 ms left. On a loaded machine it can come
	// too late altogether: then there is no second question, and the plugin asks again.
	REQUIRE(eventually(
		[&]
		{
			f.engine.performed.clear();
			f.notified = 0;
			f.ask(1.0);
			if (!eventually([&] { return f.notified == 1; }))
				return false;
			std::this_thread::sleep_for(700ms);
			f.remote.refresh();
			const auto end = std::chrono::steady_clock::now() + plugin::remote::g_answerTimeout;
			while (f.notified < 2 && std::chrono::steady_clock::now() < end)
				std::this_thread::sleep_for(1ms);
			return f.notified == 2;
		}));
	REQUIRE(f.engine.performed == std::vector<uint32_t>{1});

	// The plugin has given up on it, but sends nothing that says so. A whole second hasn't passed yet.
	std::this_thread::sleep_for(400ms);
	f.remote.refresh();
	CHECK(f.engine.performed == std::vector<uint32_t>{1});
}

TEST_CASE("a menu question that the engine reads only after the plugin gave up is over", "[integration]")
{
	MenuFixture f;
	// The plugin control thread is busy while the plugin asks and gives up, so the question is new when it reads it.
	f.hold = true;
	f.ask(2.0);
	REQUIRE(eventually([&] { return f.notified == 1; }));
	std::thread request([&] { f.ask(3.0); });
	std::this_thread::sleep_for(plugin::remote::g_answerTimeout + 500ms);
	f.hold = false;
	request.join(); // the reply, which follows the question, says that the plugin has gone on
	CHECK(f.notified == 2);
	f.remote.refresh();
	CHECK(f.engine.performed.empty());
}

TEST_CASE("a plugin's side-chain input is delay-compensated in process and through a host process", "[integration]")
{
	plugins::HostManager manager(patientOptions());
	constexpr uint32_t block = 64;
	constexpr uint32_t blocks = 4;
	constexpr uint32_t expectedLatency = 64; // the latency test plugin's default

	const auto render = [&manager](bool remote, rt::WorkerPool* workers)
	{
		LocalHost local;
		const auto make = [&](const char* id)
		{ return remote ? createRemote(manager, {id, "", "GNUbase"}) : localPlugin(id, local); };
		SideChainGraph graph(make("test:latency"), make("test:sidechain"));
		REQUIRE(graph.latency() == expectedLatency);

		std::vector<float> output;
		std::vector<float> main(block);
		std::vector<float> sidechain(block);
		for (uint32_t b = 0; b < blocks; ++b)
		{
			for (uint32_t i = 0; i < block; ++i)
			{
				const auto at = static_cast<float>((b * block) + i + 1);
				main[i] = at * 0.001f;
				sidechain[i] = -at * 0.002f;
			}
			const std::vector<float> rendered = graph.render(main, sidechain, workers);
			output.insert(output.end(), rendered.begin(), rendered.end());
		}
		REQUIRE(output.size() == block * blocks);
		// Both inputs reach the plugin together, delayed by the latency plugin: the source is compensated by the
		// graph, not late by the main path's latency.
		for (uint32_t at = 0; at < output.size(); ++at)
		{
			float expected = 0.0f;
			if (at >= expectedLatency)
			{
				const auto source = static_cast<float>(at - expectedLatency + 1);
				expected = (source * 0.001f) + (-source * 0.002f);
			}
			CHECK(output[at] == expected);
		}
		return output;
	};

	const std::vector<float> localOne = render(false, nullptr);
	rt::WorkerPool localPool(8);
	const std::vector<float> localEight = render(false, &localPool);
	CHECK(localOne == localEight);
	const std::vector<float> remoteOne = render(true, nullptr);
	CHECK(remoteOne == localOne);
	rt::WorkerPool remotePool(8);
	const std::vector<float> remoteEight = render(true, &remotePool);
	CHECK(remoteEight == remoteOne);
}

TEST_CASE("the plugin host benchmark runs every hosting mode at every block size", "[integration]")
{
#ifdef GNUBASE_BENCH
	const test::TempDir dir;
	const std::filesystem::path json = dir.path() / "bench.json";
	const std::filesystem::path error = dir.path() / "bench-stderr.txt";
	platform::ChildProcess bench = platform::ChildProcess::start(
		GNUBASE_BENCH, {"--quick", "--case", "pluginHosts", "--json", json.u8string()}, error);
	const std::optional<int> code = bench.wait(std::chrono::seconds(120));
	if (!code || *code != 0)
	{
		std::ifstream stream(error);
		INFO(std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()));
	}
	REQUIRE(code.value_or(-1) == 0);
	Json results;
	std::ifstream(json) >> results;
	const Json& runs = results.at("cases").at("pluginHosts");
	REQUIRE(runs.is_array());
	CHECK(runs.size() == 12);
	const std::map<std::string, size_t> processes{
		{"shared", 1}, {"perVendor", 4}, {"perPlugin", 1}, {"perInstance", 8}};
	std::set<std::pair<std::string, int>> seen;
	for (const Json& run : runs)
	{
		const std::string mode = run.at("mode").get<std::string>();
		const int blockSize = run.at("blockSize").get<int>();
		CHECK(processes.count(mode) == 1);
		CHECK((blockSize == 32 || blockSize == 64 || blockSize == 128));
		CHECK(run.at("instances").get<int>() == 8);
		CHECK(run.at("hostProcesses").get<size_t>() == processes.at(mode));
		CHECK(run.at("microsecondsPerInstanceBlock").get<double>() > 0.0);
		CHECK(run.at("realTimeFactor").get<double>() > 0.0);
		// The budget is reported, never enforced: only how the numbers relate is checked, not how large they are.
		const auto median = run.at("medianMicrosecondsPerInstanceBlock").get<double>();
		const auto inProcess = run.at("inProcessMicrosecondsPerInstanceBlock").get<double>();
		const auto overhead = run.at("ipcOverheadMicrosecondsPerInstanceBlock").get<double>();
		const auto budget = run.at("budgetMicrosecondsPerInstanceBlock").get<double>();
		CHECK(inProcess > 0.0);
		CHECK(run.at("p99MicrosecondsPerInstanceBlock").get<double>() >= median);
		CHECK(std::abs(overhead - (median - inProcess)) < 1e-6);
		CHECK(budget > 0.0);
		CHECK(run.at("withinBudget").get<bool>() == (overhead <= budget));
		seen.emplace(mode, blockSize);
	}
	CHECK(seen.size() == 12);
#else
	SUCCEED();
#endif
}
