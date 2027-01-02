// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/graph/events.h"
#include "engine/graph/prefetch.h"
#include "engine/graph/processor.h"

#include <array>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <utility>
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
// them line up (#71). Nodes that no live input reaches can be prefetched: processed ahead of the device in larger
// blocks and played back from links (#192, docs/anticipative-processing.md).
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
		CueSend,       // a channel's cue send to a cue mix: its share of the channel's audio
		MidiSend,      // a MIDI send's way to another instrument track: what the send's effect plays there
		SoundOutput,   // a drum sound's way to another instrument track: what the channel took out for it there
		LayerInput,  // a layered instrument's source before its layer, which reads the source's input itself: no events
		VcaMeter,    // a VCA fader's meter: the sum of its channels' outputs, which goes nowhere
		DirectRoute, // the switch of one of a channel's automated direct routing destinations (identity: the slot)
		BusSource,   // what plays into an output bus with plugin slots, before them: the bus's pre section
		BusFader,    // the equalizer, dynamics and fader of an output bus with post-fader slots, before those
		ClickBus,    // the metronome's click, lined up with the device's output busses; the control room reads it
		ClipPlayer,  // an audio track's playlist, on an input of its own when a feed or side-chain makes it wait
	};

	const char* toString(NodeKind kind);

	// NodeDesc::identity: the node's ordinal among those of its kind and object is its place in the graph, which keeps
	// it steady for a node that stays. A node whose place can change under a rebuild names one itself, as a send does.
	inline constexpr uint32_t g_autoIdentity = UINT32_MAX;

	// The longest path latency a graph has, in samples: about six hours at 48 kHz. The latencies along a path are
	// added in 64 bits and stop here, so no number of processors wraps a path latency around to a short one, and a
	// path latency plus a block or a device latency, or a difference of two, fits a 32-bit number, signed or not.
	inline constexpr uint32_t g_maxPathLatency = uint32_t{1} << 30;

	struct NodeDesc
	{
		NodeKind kind = NodeKind::Channel;
		ObjectId object = 0;                          // the bus or channel in the document, or 0
		ChannelFormat format = ChannelFormat::Stereo; // its audio channels; None for nodes that only pass events
		std::shared_ptr<Processor> processor; // or none: the node outputs the sum of its inputs and passes events on
		// What the processor outputs if it is another format, e.g. stereo from a mono channel's panner; None: the
		// same. The processor writes every channel of it, after the node's own ones.
		ChannelFormat output = ChannelFormat::None;
		uint32_t identity = g_autoIdentity; // its ordinal among its kind and object, or its place in the graph
		// An output bus that plays on the device: no parent bus, no parent channel (#71). With plugin slots, each of
		// its nodes, from its source node to its own (#2911). Also the click bus: lined up with them, so what reads
		// it after process hears the click as late as the device's outputs.
		bool toDevice = false;
		// A top-level input bus's entry node, into whose buffer the device's input is written before it processes.
		bool deviceInput = false;
		// Anticipative processing (#192): whether the node must run in the device's block, because live input reaches
		// it (a monitored channel, an input bus), because it takes events from outside the graph (events(node)), or
		// because something other than the graph reads its buffers or events after process, as the audio thread's
		// meters and recorders do. A node for which this is false is prefetched when the graph has a prefetch setup and
		// no live node sends to it; whatever receives from a live node is live too.
		bool live = true;
		// A prefetched node that the audio thread reads after process (an output bus that plays on the device) gets
		// a link to the live side, like a node that live nodes receive from.
		bool linked = false;
		// The channel whose own chain the node is in: its source node and its slots, but not a slot that splits its
		// output, which plays into other channels. A rebuilt graph finds the delay line of what the node sends by the
		// channel, so the line stays when another node of the chain becomes the one that sends it (#3063). 0: none.
		ObjectId chainOf = 0;
	};

	// How far ahead the prefetched nodes run (#192): they process blocks of block frames, and the device plays
	// blocks * block frames behind them, the prefetch latency. Zero blocks: nothing is prefetched.
	struct PrefetchDesc
	{
		uint32_t block = 0;
		uint32_t blocks = 0;

		uint32_t latency() const { return block * blocks; }
	};

	// The prefetch levels, from the shortest lead to the longest (#192, #1866): 2, 4, 8 and 16 blocks of 512 frames at
	// 48 kHz. Extra is for heavy projects, twice High.
	enum class PrefetchLevel : uint8_t
	{
		Low,
		Normal,
		High,
		Extra,
	};

	const char* toString(PrefetchLevel level);

	// Why a node runs in the device's block rather than ahead of it (graph.get, #3209). None: it runs ahead. Every
	// case that keeps a node live today has one, so graph.get shows what is left to prefetch. PluginSwitchOff and
	// Jump are the cases the per-plugin switch and jump handling will add (docs/anticipative-processing.md).
	enum class LiveReason : uint8_t
	{
		None,
		PrefetchOff,
		InputMeter,
		InputBus,
		Monitor,
		RecordEnable,
		MidiThru,
		MidiPort,
		ChordPads,
		HeadTracking,
		Input,
		Modulator,
		AutomatedSend,
		AutomatedDirectRoute,
		AutomationWrite,
		PostFaderInsert,
		SplitInsert,
		RenderTap,
		ExternalEffect,
		ExternalInstrument,
		EditorOpen,
		SideChainInput,
		MidiRouted,
		InstrumentOutput,
		Layer,
		Listen,
		MidiOutputPort,
		Downstream,
		NoWork,
		NotSupportedYet,
		PluginSwitchOff,
		Jump,
	};

	const char* toString(LiveReason reason);
	// The names of all reasons but None, in enum order.
	std::vector<const char*> liveReasonNames();

	// The setup for a level: blocks of 512 frames at 48 kHz, scaled with the sample rate.
	PrefetchDesc prefetchFor(PrefetchLevel level, double sampleRate);

	// From the node at index from to the node at index to. port -1: the audio as such; a side-chain input's audio
	// has its index among the side-chain inputs (0 for the first). Events use -1.
	struct Connection
	{
		int from = 0;
		int to = 0;
		int port = -1;
		// Live input that an input bus brings a track it feeds: the bus's latency delays the input itself, but not
		// the track's own material, which plays in time.
		bool liveInput = false;
		// MIDI into an instrument: play the sender's events in step with the destination's delayed transport.
		bool compensateEvents = false;

		bool operator==(const Connection& other) const
		{
			return from == other.from && to == other.to && port == other.port && liveInput == other.liveInput &&
				compensateEvents == other.compensateEvents;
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
		int bus = -1;                 // a child bus destination instead of the channel
		uint32_t number = 0;          // the send's number on its channel, 0 to 15
		uint32_t slot = 0;            // which of the send's two gain slots glides out
		ObjectId sideChain = 0;       // RenderSend::sideChain
		Panner panner = Panner::None; // RenderSend::panner
		uint32_t sideChainInput = 0;  // RenderSend::sideChainInput
	};

	struct GraphDesc
	{
		std::vector<NodeDesc> nodes;
		std::vector<Connection> audio;           // audio from one node is added to another's input
		std::vector<Connection> events;          // events one node outputs reach another
		std::vector<ChannelMap> channelMaps;     // audio connections that map channels
		double centerGain = 0.70794578438413791; // where mono reaches L and R without C: -3 dB, or the pan law's
		PrefetchDesc prefetch;                   // none: every node is live
		// Insert chains that threads of their own process ahead of the device in real time, and the stream they
		// follow (#1866). Apart from prefetch, whose nodes run ahead in blocks of their own on the calling thread.
		std::vector<PrefetchChainDesc> chains;
		std::shared_ptr<PrefetchStream> stream;
	}; // The graph of a render snapshot: a node per bus in bus order, then a node per channel in track order. Channels
	// receive audio from their input bus and send it to their output bus or group channel; an audio track that records
	// a channel or an output bus takes that one's node, after its fader, as another input; MIDI channels send events
	// to their instrument channel instead. Output child busses add their channels to their parent's, input child
	// busses take theirs from their parent's. A channel with plugin slots also has a source node, which takes what
	// plays into the channel, a node per pre-fader slot after it, then the channel's node, then a node per post-fader
	// slot from top to bottom (#282, #113); these come after the channels. A post-fader slot runs in the channel's
	// output format. A top-level output bus with plugin slots (#2911) gets a source node and slot nodes in the same
	// order; its own node stays the last one, whose audio the device, recordings and exports take: with post-fader
	// slots the fader has a node of its own before them (BusFader). A slot whose stereo output is split (#638) has its
	// node in at least stereo and feeds the first nodes of the two mono channels it is routed to, by channel-mapped
	// connections, instead of the nodes after it in its own channel; a post-fader slot that splits its output at the
	// end leaves its channel's output silent. Then a node per send with a destination, by channel and send number, and
	// a node per cue send: a post-fader send receives its channel's output in that format; a pre-fader send, in the
	// channel's format, only follows its channel, whose strip hands it the audio before the fader (ChannelStrip). Each
	// sends to its destination's first node (a cue mix is an output bus node at its end). An output or a send to a
	// plugin's side-chain input (#74) goes to the node that runs the plugin instead, by a connection with that input's
	// port. Then a node per MIDI send that plays to another instrument track, by channel and slot, which follows the
	// node its channel's sequencer runs in and sends events to that instrument's first node. Then a meter node per VCA
	// fader with channels, in the main mix's format (stereo without one), which receives their outputs. While channels
	// listen, a listen node per listening channel receives its output after the fader, and a listen bus in the main
	// mix's format comes last and receives the listen nodes. With listenPreFader (the control room's listenMode pfl),
	// a listen node instead follows its channel's node by an event connection, in the channel's format, and reads the
	// channel's pre-fader tap. fading: channels that stopped listening and still glide
	// out, which keep their listen node. fadingSends: sends that went or moved to another destination and still glide
	// out (AudioEngine), each with a node after its channel's other send nodes. sources: channels that keep a source
	// node of their own without plugin slots, as audio that ran ahead before the last slot went still plays (#1866).
	GraphDesc describe(const RenderSnapshot& snapshot, const std::vector<ObjectId>& fading = {},
		const std::vector<FadingSend>& fadingSends = {}, bool listenPreFader = false,
		const std::set<ObjectId>& sources = {});

	// The order in which nodes are processed: every node after the nodes it receives audio or events from, and
	// otherwise by index, so the order depends only on the graph and not on the order of its connections. Throws
	// std::invalid_argument if a connection refers to a missing node or the connections form a cycle.
	std::vector<int> processingOrder(const GraphDesc& graph);

	// A direct MIDI connection's notes, by channel * 128 + pitch. Only the receiving node's processing thread
	// changes them. At a stop, the instrument ends previous notes and keeps live ones delivered in this block.
	struct RoutedMidiNotes
	{
		using Notes = std::bitset<size_t{16} * 128>;
		Notes held;
		Notes started;
	};

	// A graph ready for the audio thread. The command thread compiles it, which allocates every buffer and the input
	// delays and prepares the processors; processing one block then neither allocates, locks nor blocks. The structure
	// is immutable; audio, delay and event buffers are the audio thread's scratch memory, so they can be used through a
	// const graph, as rt::SnapshotPublisher hands it out.
	//
	// A graph that replaces another may take that one as previous: an input delay whose compensation stayed the same
	// (matched by node and input, an input from a channel's chain by the channel: NodeDesc::chainOf) then carries the
	// old line over instead of starting from silence, so a rebuild does not make the compensated paths drop out
	// (#2510). What is taken over is chosen at the swap on the audio thread, from the graph that actually played, which
	// may not be the newest one if rebuilds came close together. A line whose compensation changed is shifted,
	// crossfaded into the new length over at most a block, or, when it drops to zero, crossfaded out into the undelayed
	// input. Once that fade is over the line is gone: compensation that comes back later starts a new, empty one
	// (#3063).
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
		// size (Processor::prepareFor). previous, when given, is the graph this one replaces: its input delay lines
		// are carried over, as far as the compensation stayed the same.
		CompiledGraph(
			const GraphDesc& graph, double sampleRate, uint32_t maxFrames, const CompiledGraph* previous = nullptr);
		~CompiledGraph();
		CompiledGraph(const CompiledGraph&) = delete;
		CompiledGraph& operator=(const CompiledGraph&) = delete;
		CompiledGraph(CompiledGraph&&) = delete;
		CompiledGraph& operator=(CompiledGraph&&) = delete;

		double sampleRate() const { return m_sampleRate; }
		uint32_t maxFrames() const { return m_maxFrames; }
		size_t size() const { return m_nodes.size(); }
		const std::vector<int>& order() const { return m_order; }

		// Command thread: keeps a direct route's delivered notes alive for an instrument's release. Only the audio
		// thread reads the notes, after the last block of that route.
		std::shared_ptr<const RoutedMidiNotes> routedMidiNotes(ObjectId from, ObjectId to) const;

		// The most nodes that can be processed at the same time, measured as the most nodes at one depth: process
		// uses at most this many threads.
		size_t width() const { return m_width; }

		// The index of the node for a bus or channel, or -1. A channel's node is the one with its fader.
		int find(ObjectId object) const;

		// How many audio channels the node sends on: the first of its audio buffers.
		int outputChannels(int node) const { return m_nodes[static_cast<size_t>(node)].outputChannels; }

		// Samples of delay on the longest path from the graph's sources to the node's output. Every output bus that
		// plays on the device (NodeDesc::toDevice) has the longest of them, so the device's outputs line up with each
		// other; a child bus feeds its parent and keeps its own path latency. g_maxPathLatency at most.
		uint32_t pathLatency(int node) const { return m_nodes[static_cast<size_t>(node)].pathLatency; }

		// How late the node's inputs are, which its processor delays further: the longest path into it.
		uint32_t inputLatency(int node) const { return m_nodes[static_cast<size_t>(node)].inputLatency; }

		// Audio thread. The node's audio channels, each maxFrames long. Write an input bus's audio before process;
		// read any node's output after it.
		float* const* audio(int node) const;

		// Audio thread. Events for the node in the next block, at offsets below the block's frames. Process uses them
		// up.
		EventBuffer& events(int node) const;
		// Audio thread, after process: the events the node sent in the block.
		const EventBuffer& eventsOut(int node) const { return m_eventsOut[static_cast<size_t>(node)]; }

		// Anticipative processing (#192). With a prefetch setup, the nodes that are not live (NodeDesc::live) run ahead
		// of the device: prefetch processes one block of them, at the transport it is given for the stream frames
		// ahead, and queues what the live nodes and the audio thread read in links; process takes the frames of its
		// block from them. The caller keeps the lead at prefetchLatency() and the transport it gives right for the
		// frames it is for, or flushes the links when playback jumps (flushPrefetch). All of it is real-time safe.
		// The prefetch block is the setup's, also when it is longer than maxFrames; the lead is at least maxFrames, so
		// that process finds a whole device block queued: blocks are added to a setup whose latency is shorter.
		// Today the prefetch side shares the nodes' buffers with the live side, so both run on one thread: an offline
		// render alternates them, and a thread of its own for prefetch needs buffers of its own first.
		bool prefetched(int node) const { return !m_nodes[static_cast<size_t>(node)].live; }
		bool prefetching() const { return m_prefetchBlock > 0 && !m_links.empty(); }
		uint32_t prefetchBlock() const { return m_prefetchBlock; }
		// Frames the prefetched nodes run ahead of the device: 0 without prefetched nodes.
		uint32_t prefetchLatency() const { return prefetching() ? m_prefetchBlock * m_prefetchBlocks : 0; }
		// Frames processed ahead of what process has played; below zero after a prefetch dropout, until prefetch
		// catches up.
		int64_t prefetchLead() const noexcept;
		// Processes the next block of the prefetched nodes (prefetchBlock() frames) for the stream frames that follow
		// the last one. Returns false, doing nothing, when the links have no room for it.
		bool prefetch(const TransportBlock& transport) const noexcept;
		// Drops what the links hold and starts them at the frames process plays next, as a locate does: the caller
		// fills them again. Neither side may run meanwhile.
		void flushPrefetch() const noexcept;
		// Blocks that process found the links short of its frames for: it played silence for the prefetched nodes.
		uint64_t prefetchDropouts() const noexcept { return m_prefetchDropouts.load(std::memory_order_relaxed); }
		// Events that prefetch dropped because a link had no room for them, or because a system exclusive message is
		// longer than g_maxLinkedSysex.
		uint64_t prefetchLostEvents() const noexcept { return m_prefetchLostEvents.load(std::memory_order_relaxed); }

		// The chains of GraphDesc::chains.
		size_t prefetchChains() const { return m_chains.size(); }
		// Audio thread, before process: a MIDI reset or a stop with Reset on Stop applies to each chain when it
		// restarts in the device's block and is claimed, not when a prefetch thread takes the flags on a block that
		// is thrown away (#3209).
		void requestMidiReset() const noexcept
		{
			for (Chain& chain : m_chains)
				chain.resetOnRestart = true;
		}
		// The stream frame up to which any of them has run ahead for the stream's epoch, or 0. Real-time safe.
		uint64_t prefetchHead() const noexcept;
		// A prefetch thread, through PrefetchStream::work: processes the next block, of maxFrames frames, of the chain
		// that is furthest behind of those that may run ahead and have room. False if there is none. Real-time safe.
		bool prefetchChain() const noexcept;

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

		// A graph's delay line storage: the rings, one after the other, and each ring's position, pointing at the
		// oldest sample, which is what the input plays next. A graph that replaces another may keep the storage of
		// the graph that played alive through its delay states, so their contents survive a rebuild.
		struct DelayStorage
		{
			std::vector<float> samples;
			std::vector<uint32_t> positions;
		};

		// A node's identity across graphs: its kind and object, and which one of that kind and object it is, so a
		// graph built anew can find the delay lines of the one it replaces. That ordinal is a node's place in the
		// graph, which keeps it steady for a node that stays, or the identity describe gives it, as a send's number,
		// which doesn't change with the channel's other sends.
		struct NodeIdentity
		{
			NodeKind kind = NodeKind::Channel;
			ObjectId object = 0;
			uint32_t ordinal = 0;

			bool operator==(const NodeIdentity& other) const
			{
				return kind == other.kind && object == other.object && ordinal == other.ordinal;
			}
			bool operator<(const NodeIdentity& other) const
			{
				if (kind != other.kind)
					return kind < other.kind;
				if (object != other.object)
					return object < other.object;
				return ordinal < other.ordinal;
			}
		};

		// A delay line belongs to one (target node, input): a main audio input, or a side-chain input bus.
		struct DelayKey
		{
			NodeIdentity target;
			NodeIdentity input;
			int sideChain = -1; // -1: a main audio input; otherwise the side-chain bus's index

			bool operator<(const DelayKey& other) const
			{
				if (!(target == other.target))
					return target < other.target;
				if (!(input == other.input))
					return input < other.input;
				return sideChain < other.sideChain;
			}
		};

		// The delay that lines one audio input up with the node's other inputs: its path latency, below the longest
		// one, is made up here. The ring is written by the audio thread as the node processes, and may be taken over
		// from the graph this one replaces (#2510). What to take over is chosen at the swap on the audio thread: the
		// queue of graphs a rebuild may have skipped is read then, not at compile, since the audio thread was still
		// changing it.
		struct DelayState
		{
			std::shared_ptr<DelayStorage> storage; // this line's samples and position
			size_t firstSample = 0;                // into storage->samples, the first channel's ring
			size_t positionSlot = 0;               // into storage->positions
			uint32_t frames = 0;                   // 0: no line of its own; it fades an old one out into the input
			int channels = 0;                      // the sender's, also without a line of its own
			// The old line, while it is crossfaded out. Fading out into the undelayed input, it still takes the input.
			std::shared_ptr<DelayStorage> origin;
			size_t originFirstSample = 0;
			uint32_t originFrames = 0;
			int originChannels = 0;
			// The matched delay of the graph this one replaces, until the swap resolves the graph that actually
			// played. It also links a graph that never played to the one before it, which then holds the line.
			std::shared_ptr<const DelayState> previous;
			std::atomic<bool> pending{false}; // not primed at the swap yet: the audio thread does that
			// The audio thread's take-over: the origin's read position while shrinking or fading out, the new
			// delay's offset of the old signal while growing (fading out: the samples of the origin's ring that its
			// line doesn't use), and how much of the old delay is still played or crossfaded.
			uint32_t carryRead = 0;
			uint32_t shift = 0;
			uint32_t hold = 0;
			uint32_t fadeLeft = 0;
			uint32_t fadeTotal = 0;
		};

		struct InputDelay
		{
			std::shared_ptr<DelayState> state; // none when the input arrives with the longest path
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

		class EventDelay;
		struct DelayedEvents
		{
			uint32_t frames = 0;
			EventDelay* state = nullptr; // owned by m_eventDelayStates
		};

		struct Node
		{
			NodeKind kind = NodeKind::Channel;
			ObjectId object = 0;
			uint32_t identity = g_autoIdentity; // its ordinal among its kind and object, or its place in the graph
			ObjectId chainOf = 0;               // NodeDesc::chainOf
			int channels = 0;
			int outputChannels = 0;                 // what it sends to its receivers; its buffers are the wider of both
			Processor* processor = nullptr;         // owned by m_processors
			std::vector<int> audioInputs;           // node indices, ascending
			std::vector<uint8_t> audioInputsLive;   // per audio input: live input, whose latency doesn't count
			std::vector<std::vector<Tap>> taps;     // per audio input, how its channels reach this node's
			std::vector<InputDelay> delays;         // per audio input, to line it up with the others
			std::vector<SideChainBus> sideChains;   // the side-chain input buses, by side-chain input
			size_t firstSideChain = 0;              // into m_sideChainBuses
			std::vector<int> eventInputs;           // node indices, ascending
			std::vector<DelayedEvents> eventDelays; // indexed by event input, empty when none needs a queue
			std::vector<RoutedMidiNotes*> routedMidiNotes; // owned by the direct event connections
			std::vector<int> receivers; // the nodes that receive its audio or events, ascending, once each
			int senders = 0;            // the nodes it receives from, once each
			size_t firstChannel = 0;    // into m_channels
			uint32_t inputLatency = 0;  // pathLatency without the processor's own
			uint32_t pathLatency = 0;
			bool toDevice = false;    // a node of an output bus that plays on the device
			bool deviceInput = false; // device input is written into this node's buffer before it processes
			bool live = true;         // processed in the device's block; otherwise prefetched
			int chain = -1;           // into m_chains
			int chainPrevious = -1;   // the node of its chain before it, which must be done first
			// A chain node that other nodes read: the ring its frames go to, and the buffer its receivers read them
			// from.
			PrefetchRing* ring = nullptr;
			// Where its receivers read its audio: firstChannel, but channels of their own for a node with a ring, as a
			// prefetch thread may be writing its buffers.
			size_t firstSent = 0;
		};

		struct ChainOutput
		{
			int node = 0;
			PrefetchRing* ring = nullptr;
		};

		// A chain of nodes that run ahead together, and the audio thread's side of it in the block that plays: which
		// thread processes the nodes changes, but each comes after the one before and all of one chain run in order.
		struct Chain
		{
			PrefetchChainDesc desc;
			std::vector<ChainOutput> outputs;
			std::vector<int> upstream; // chains whose output nodes this chain reads
			uint32_t ringCapacity = 0; // the smallest output ring's capacity
			uint64_t next = 0;         // the stream frame of this block's start
			uint64_t head = 0;         // the ring head at the start of this block
			uint32_t ahead = 0;        // frames of the block the chain processed ahead
			uint32_t fade = 0;         // frames a restart crossfades from what ran ahead
			uint32_t frames = 0;       // to process in this block: those that didn't run ahead
			TransportBlock transport{};
			std::array<TransportSegment, g_partSegments> segments{};
			bool claimed = false;
			bool restarts = false; // at this block, whatever ran ahead
			bool silent = false;
			bool resetOnRestart = false; // requestMidiReset: reset the MIDI state when restarting
			// For reading another chain's rings into a node (prefetch thread only), and how many channels it needs.
			mutable std::vector<float> scratch;
			int scratchChannels = 0;
		};

		// A prefetched node's way to the live side (#192): its audio, a ring of capacity frames per channel, and its
		// events, stamped with their stream frames. The prefetch side writes frames from the head on and the live side
		// reads from the tail on; the counters in the graph say how far.
		struct LinkEvent
		{
			uint64_t frame = 0;
			ProcessEvent event;    // a system exclusive message's data is in the link's sysex ring
			uint64_t sysexEnd = 0; // sysex->written() after the event
		};
		struct PrefetchLink
		{
			int node = 0;
			int channels = 0; // 0: no audio
			uint32_t capacity = 0;
			std::vector<float> samples; // channels rings, one after the other
			std::vector<LinkEvent> events;
			std::atomic<uint64_t> eventsHead{0};
			std::atomic<uint64_t> eventsTail{0};
			// The messages' bytes, with events only. The live side keeps those of the block it plays, up to
			// sysexPlayed, until its next block: the events there point at them.
			std::unique_ptr<SysexRing> sysex;
			uint64_t sysexPlayed = 0; // the live side's
		};

		void processNode(size_t index, uint32_t frames, const TransportBlock& transport) const noexcept;
		// Processes the node itself; without its audio inputs, it starts from silence. ahead: a prefetch thread
		// processing a block that starts at frame frame, reading inputs from other chains' rings, with its meters'
		// measurements kept in meters to publish when the block plays (#3209).
		void runNode(size_t index, uint32_t frames, const TransportBlock& transport, bool ahead = false,
			uint64_t frame = 0, MeterPublication* meters = nullptr) const noexcept;
		void compileChains(const GraphDesc& graph, size_t& channels);
		// What the block needs of the chain beyond what ran ahead, before its first node; and what it plays, after the
		// last one.
		void beginChain(Chain& chain, uint32_t frames, const TransportBlock& transport) const noexcept;
		void endChain(Chain& chain, uint32_t frames) const noexcept;
		// Adds the events a processed part of a block made to the chain's event ring.
		static void pushEvents(const Chain& chain, uint64_t head) noexcept;
		// Audio thread: fills the prefetched nodes' buffers and events from their links for the next frames frames.
		void pullLinks(uint32_t frames) const noexcept;
		static void mixInto(const float* const* source, int sourceChannels, const std::vector<Tap>& taps,
			const InputDelay& delay, float* const* target, uint32_t frames, uint32_t sourceOffset) noexcept;
		// Finds the delay line of a previous graph for the same node and input, if it has one. Command thread.
		std::shared_ptr<const DelayState> findDelay(const DelayKey& key) const;
		void assignIdentities();
		void compileEventDelays(const GraphDesc& graph, const CompiledGraph* previous);
		// Audio thread, at the first process after the swap: takes over the line of the graph that actually played,
		// and moves the resolved reference there so the audio thread never frees it.
		void carryDelayLines() const noexcept;
		void primeDelay(DelayState& state) const noexcept;

		double m_sampleRate;
		uint32_t m_maxFrames;
		std::vector<Node> m_nodes;
		std::vector<NodeIdentity> m_identities; // per node, for matching delays across graphs
		std::vector<NodeIdentity> m_senders;    // the same for what a node sends: a channel's chain counts as one
		std::map<std::pair<NodeIdentity, NodeIdentity>, std::shared_ptr<EventDelay>> m_eventDelayStates;
		std::vector<int> m_order;
		uint32_t m_outputLatency = 0; // the longest path latency into any device output bus: all of them are this late
		size_t m_width = 0;
		size_t m_liveCount = 0;
		std::vector<int> m_liveOrder;       // the live nodes, in processing order
		std::vector<int> m_prefetchedNodes; // the prefetched nodes
		uint32_t m_prefetchBlock = 0;
		uint32_t m_prefetchBlocks = 0;
		std::vector<std::unique_ptr<PrefetchLink>> m_links;
		mutable std::atomic<uint64_t> m_prefetchHead{0}; // stream frames the prefetch side has queued
		mutable std::atomic<uint64_t> m_prefetchTail{0}; // and the live side has played
		mutable std::atomic<uint64_t> m_prefetchDropouts{0};
		mutable std::atomic<uint64_t> m_prefetchLostEvents{0};
		std::vector<std::shared_ptr<Processor>> m_processors; // kept alive while the graph exists
		mutable std::vector<Chain> m_chains;
		std::shared_ptr<PrefetchStream> m_stream; // with chains

		// The audio thread's scratch memory: sized here, never resized.
		mutable std::vector<float> m_samples;
		mutable std::vector<float*> m_channels;               // into m_samples, maxFrames apart
		mutable std::vector<AudioBus> m_sideChainBuses;       // the side-chain buses' channels, into m_channels
		mutable std::shared_ptr<DelayStorage> m_delayStorage; // this graph's rings and their positions
		mutable std::vector<EventBuffer> m_eventsIn;
		mutable std::vector<EventBuffer> m_eventsOut;
		std::unique_ptr<Scheduler> m_scheduler; // the parallel cycle's state
		mutable bool m_carryPending = false;    // some delay still has to take over its line at the swap
		// Audio thread: the previous delay states resolved at the swap, held here so the command thread frees them
		// when it frees the graph, never the audio thread.
		mutable std::vector<std::shared_ptr<const DelayState>> m_resolvedPrevious;
	};

	// The most events a node receives or sends in one block; the rest are dropped, a node's input dropping note-offs
	// last.
	inline constexpr size_t g_maxEventsPerBlock = 1024;

	// The longest system exclusive message that crosses a prefetch link, and the bytes of them a link has room for per
	// prefetch block: as many as a plugin takes in a block.
	inline constexpr size_t g_maxLinkedSysex = 65536;
}
