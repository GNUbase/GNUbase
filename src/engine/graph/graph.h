// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/graph/events.h"
#include "engine/graph/processor.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace gnubase::engine
{
	struct RenderSnapshot;
}

namespace gnubase::rt
{
	class WorkerPool;
}

// The real-time audio processing graph. The command thread describes it from a render snapshot (describe), adds
// processors and compiles it (CompiledGraph), and hands it to the audio thread with rt::SnapshotPublisher. The audio
// thread processes one block at a time: every node after the nodes it receives from, on its own or with a worker
// pool (#212). At each node, the audio inputs whose paths are shorter than its longest one are delayed so that all of
// them line up (#71).
namespace gnubase::engine::graph
{
	enum class NodeKind : uint8_t
	{
		InputBus,      // audio from the device; written into the node's buffer before processing
		OutputBus,     // audio for the device; read from the node's buffer after processing
		Channel,       // a track's mixer channel; sums its inputs
		ChannelSource, // what plays on a channel with plugin slots, before them: its inputs, track player, instrument
		Builtin,       // one of GNUbase's own processors
		PluginSlot,    // a plugin, built in or in a plugin host process (plugins::PluginSlot)
		ListenBus,     // what the listening channels play on the monitoring bus; read after processing
		Listen,        // a channel's way to the listen bus, which glides it in and out
		Send,          // a channel's send to a group or effect channel: its share of the channel's audio
		MidiSend,      // a MIDI send's way to another instrument track: what the send's effect plays there
		SoundOutput,   // a drum sound's way to another instrument track: what the channel took out for it there
		VcaMeter,      // a VCA fader's meter: the sum of its channels' outputs, which goes nowhere
	};

	const char* toString(NodeKind kind);

	struct NodeDesc
	{
		NodeKind kind = NodeKind::Channel;
		ObjectId object = 0;                          // the bus or channel in the document, or 0
		ChannelFormat format = ChannelFormat::Stereo; // its audio channels; None for nodes that only pass events
		std::shared_ptr<Processor> processor; // or none: the node outputs the sum of its inputs and passes events on
		// What the processor outputs if it is another format, e.g. stereo from a mono channel's panner; None: the
		// same. The processor writes every channel of it, after the node's own ones.
		ChannelFormat output = ChannelFormat::None;
	};

	// From the node at index from to the node at index to. port -1: the audio as such; a side-chain input's audio
	// has its index among the side-chain inputs (0 for the first). Events use -1.
	struct Connection
	{
		int from = 0;
		int to = 0;
		int port = -1;

		bool operator==(const Connection& other) const
		{
			return from == other.from && to == other.to && port == other.port;
		}
	};

	// An audio connection whose channels are mapped instead of converted between formats: a child bus and its
	// parent. For each channel of from, the channel of to it adds to, or -1.
	struct ChannelMap
	{
		int from = 0;
		int to = 0;
		std::vector<int> channels;
	};

	// A send node without a send: from the channel at index channel of a render snapshot to the one at index
	// destination, before the fader or after it.
	struct FadingSend
	{
		int channel = 0;
		int destination = 0;
		bool preFader = false;
		int bus = -1; // a child bus destination instead of the channel
	};

	struct GraphDesc
	{
		std::vector<NodeDesc> nodes;
		std::vector<Connection> audio;           // audio from one node is added to another's input
		std::vector<Connection> events;          // events one node outputs reach another
		std::vector<ChannelMap> channelMaps;     // audio connections that map channels
		double centerGain = 0.70794578438413791; // where mono reaches L and R without C: -3 dB, or the pan law's
	}; // The graph of a render snapshot: a node per bus in bus order, then a node per channel in track order. Channels
	// receive audio from their input bus and send it to their output bus or group channel; an audio track that records
	// a channel or an output bus takes that one's node, after its fader, as another input; MIDI channels send events
	// to their instrument channel instead. Output child busses add their channels to their parent's, input child
	// busses take theirs from their parent's. A channel with plugin slots also has a source node, which takes what
	// plays into the channel, and a node per slot after it, from top to bottom (#282); these come after the channels.
	// A slot whose stereo output is split (#638) has its node in at least stereo and feeds the first nodes of the two
	// mono channels it is routed to, by channel-mapped connections, instead of the nodes after it in its own channel.
	// Then a node per send with a destination, by channel and send number: a post-fader send receives its channel's
	// output in that format; a pre-fader send, in the channel's format, only follows its channel, whose strip hands it
	// the audio before the fader (ChannelStrip). Each sends to its destination's first node. Then a node per MIDI
	// send that plays to another instrument track, by channel and slot, which follows the node its channel's sequencer
	// runs in and sends events to that instrument's first node. Then a meter node per VCA fader with channels, in the
	// main mix's format (stereo without one), which receives their outputs. While channels listen, a listen node per
	// listening channel receives its output after the fader, and a listen bus in the main mix's format comes last and
	// receives the listen nodes. fading: channels that stopped listening and still glide out, which keep their listen
	// node. fadingSends: sends that went or moved to another destination and still glide out (AudioEngine), each with a
	// node after its channel's other send nodes.
	GraphDesc describe(const RenderSnapshot& snapshot, const std::vector<ObjectId>& fading = {},
		const std::vector<FadingSend>& fadingSends = {});

	// The order in which nodes are processed: every node after the nodes it receives audio or events from, and
	// otherwise by index, so the order depends only on the graph and not on the order of its connections. Throws
	// std::invalid_argument if a connection refers to a missing node or the connections form a cycle.
	std::vector<int> processingOrder(const GraphDesc& graph);

	// A graph ready for the audio thread. The command thread compiles it, which allocates every buffer and the input
	// delays and prepares the processors; processing one block then neither allocates, locks nor blocks. The structure
	// is immutable; audio, delay and event buffers are the audio thread's scratch memory, so they can be used through a
	// const graph, as rt::SnapshotPublisher hands it out.
	//
	// A node's input is the sum of its audio inputs, added in the order of their node indices once all of them are
	// done, so the output is bit-identical for the same graph and input, however many threads process it. Each input
	// is converted to the node's format with conversionGains: speakers that both formats have connect one to one, the
	// others are mixed down or up; mono reaches L and R at the graph's centerGain where there is no C. An input whose
	// path latency is shorter than the node's longest one first passes a delay line of that difference, so all of them
	// arrive at the same time (#71).
	class CompiledGraph
	{
	public:
		// Throws std::invalid_argument like processingOrder. Prepares every processor for the sample rate and block
		// size (Processor::prepareFor).
		CompiledGraph(const GraphDesc& graph, double sampleRate, uint32_t maxFrames);
		~CompiledGraph();
		CompiledGraph(const CompiledGraph&) = delete;
		CompiledGraph& operator=(const CompiledGraph&) = delete;
		CompiledGraph(CompiledGraph&&) = delete;
		CompiledGraph& operator=(CompiledGraph&&) = delete;

		double sampleRate() const { return m_sampleRate; }
		uint32_t maxFrames() const { return m_maxFrames; }
		size_t size() const { return m_nodes.size(); }
		const std::vector<int>& order() const { return m_order; }

		// The most nodes that can be processed at the same time, measured as the most nodes at one depth: process
		// uses at most this many threads.
		size_t width() const { return m_width; }

		// The index of the node for a bus or channel, or -1. A channel's node is the one with its fader.
		int find(ObjectId object) const;

		// How many audio channels the node sends on: the first of its audio buffers.
		int outputChannels(int node) const { return m_nodes[static_cast<size_t>(node)].outputChannels; }

		// Samples of delay on the longest path from the graph's sources to the node's output.
		uint32_t pathLatency(int node) const { return m_nodes[static_cast<size_t>(node)].pathLatency; }

		// Audio thread. The node's audio channels, each maxFrames long. Write an input bus's audio before process;
		// read any node's output after it.
		float* const* audio(int node) const;

		// Audio thread. Events for the node in the next block, at offsets below the block's frames. Process uses them
		// up.
		EventBuffer& events(int node) const;
		// Audio thread, after process: the events the node sent in the block.
		const EventBuffer& eventsOut(int node) const { return m_eventsOut[static_cast<size_t>(node)]; }

		// Audio thread. Processes a block of up to maxFrames frames, which plays where transport says, with subnormal
		// numbers flushed to zero on every thread. With workers, the nodes are tasks on the pool, which lends at most
		// width() - 1 workers: a node starts once the nodes it receives from are done, and of the nodes that are ready
		// at the start, those with the most work ahead of them go first, measured in earlier blocks. Without workers,
		// with none, or for a graph of width 1, this thread processes the nodes in order.
		void process(uint32_t frames, const TransportBlock& transport = TransportBlock{},
			rt::WorkerPool* workers = nullptr) const noexcept;

		// Audio thread, after process: how long a thread processed nodes in the last block, in nanoseconds. Thread 0
		// is the one that called process, 1 to 64 the workers.
		uint64_t busyNanoseconds(size_t thread) const;
		static constexpr size_t g_maxThreads = 65;

	private:
		class Scheduler;

		// A source channel's share of a destination channel.
		struct Tap
		{
			int from = 0;
			int to = 0;
			float gain = 1.0f;
		};

		// The delay that lines one audio input up with the node's other inputs: its path latency, below the longest
		// one, is made up here. A ring of frames samples per channel of the input, written by the audio thread as the
		// node processes.
		struct InputDelay
		{
			uint32_t frames = 0;    // 0: the input arrives with the longest path, so it needs no delay
			size_t firstSample = 0; // into m_delaySamples, the first channel's ring
			mutable uint32_t position = 0;
		};

		// One node's audio into a side-chain input bus, with its conversion taps and delay.
		struct SideChainSource
		{
			int from = 0;
			std::vector<Tap> taps;
			InputDelay delay;
		};

		// A side-chain input bus: the sum of its sources, in the order of their node indices, which the node's
		// processor reads as one of its side-chain inputs. A node's buses are in the order of the side-chain inputs.
		struct SideChainBus
		{
			int channels = 0;                    // the bus's own format, the node's
			size_t firstChannel = 0;             // into m_channels
			std::vector<SideChainSource> inputs; // ascending by from
		};

		struct Node
		{
			NodeKind kind = NodeKind::Channel;
			ObjectId object = 0;
			int channels = 0;
			int outputChannels = 0;               // what it sends to its receivers; its buffers are the wider of both
			Processor* processor = nullptr;       // owned by m_processors
			std::vector<int> audioInputs;         // node indices, ascending
			std::vector<std::vector<Tap>> taps;   // per audio input, how its channels reach this node's
			std::vector<InputDelay> delays;       // per audio input, to line it up with the others
			std::vector<SideChainBus> sideChains; // the side-chain input buses, by side-chain input
			size_t firstSideChain = 0;            // into m_sideChainBuses
			std::vector<int> eventInputs;         // node indices, ascending
			std::vector<int> receivers;           // the nodes that receive its audio or events, ascending, once each
			int senders = 0;                      // the nodes it receives from, once each
			size_t firstChannel = 0;              // into m_channels
			uint32_t pathLatency = 0;
		};

		void processNode(size_t index, uint32_t frames, const TransportBlock& transport) const noexcept;
		void mix(const Node& from, const std::vector<Tap>& taps, const InputDelay& delay, const Node& to,
			uint32_t frames) const noexcept;
		void mixInto(const Node& from, const std::vector<Tap>& taps, const InputDelay& delay, float* const* target,
			uint32_t frames) const noexcept;

		double m_sampleRate;
		uint32_t m_maxFrames;
		std::vector<Node> m_nodes;
		std::vector<int> m_order;
		size_t m_width = 0;
		std::vector<std::shared_ptr<Processor>> m_processors; // kept alive while the graph exists

		// The audio thread's scratch memory: sized here, never resized.
		mutable std::vector<float> m_samples;
		mutable std::vector<float*> m_channels;         // into m_samples, maxFrames apart
		mutable std::vector<float> m_delaySamples;      // the input delays' rings
		mutable std::vector<AudioBus> m_sideChainBuses; // the side-chain buses' channels, into m_channels
		mutable std::vector<EventBuffer> m_eventsIn;
		mutable std::vector<EventBuffer> m_eventsOut;
		std::unique_ptr<Scheduler> m_scheduler; // the parallel cycle's state
	};

	// The most events a node receives or sends in one block; the rest are dropped, a node's input dropping note-offs
	// last.
	inline constexpr size_t g_maxEventsPerBlock = 1024;
}
