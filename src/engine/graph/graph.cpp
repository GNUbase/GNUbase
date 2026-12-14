// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/graph/graph.h"

#include "engine/document/rendersnapshot.h"
#include "platform/log.h"
#include "platform/rt/denormals.h"
#include "platform/rt/mpmcqueue.h"
#include "platform/rt/realtime.h"
#include "platform/rt/workerpool.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <queue>
#include <stdexcept>
#include <string>
#include <utility>

namespace gnubase::engine::graph
{
	const char* toString(NodeKind kind)
	{
		switch (kind)
		{
		case NodeKind::InputBus:
			return "inputBus";
		case NodeKind::OutputBus:
			return "outputBus";
		case NodeKind::Channel:
			return "channel";
		case NodeKind::ChannelSource:
			return "channelSource";
		case NodeKind::Builtin:
			return "builtin";
		case NodeKind::PluginSlot:
			return "pluginSlot";
		case NodeKind::ListenBus:
			return "listenBus";
		case NodeKind::Listen:
			return "listen";
		case NodeKind::Send:
			return "send";
		case NodeKind::MidiSend:
			return "midiSend";
		case NodeKind::SoundOutput:
			return "soundOutput";
		case NodeKind::VcaMeter:
			return "vcaMeter";
		}
		return "unknown";
	}

	GraphDesc describe(
		const RenderSnapshot& snapshot, const std::vector<ObjectId>& fading, const std::vector<FadingSend>& fadingSends)
	{
		GraphDesc graph;
		for (const RenderBus& bus : snapshot.busses)
			graph.nodes.push_back({bus.direction == BusDirection::Input ? NodeKind::InputBus : NodeKind::OutputBus,
				bus.id, bus.format, nullptr});
		const int firstChannel = static_cast<int>(snapshot.busses.size());
		for (const RenderChannel& channel : snapshot.channels)
			graph.nodes.push_back(
				{NodeKind::Channel, channel.id, channel.format, nullptr, pannerOutput(channel.panner)});
		graph.centerGain = panGains(snapshot.panLaw, 0.0).first;
		for (size_t i = 0; i < snapshot.busses.size(); ++i)
		{
			const RenderBus& bus = snapshot.busses[i];
			if (bus.parent < 0)
				continue;
			const int child = static_cast<int>(i);
			if (bus.direction == BusDirection::Output)
			{
				graph.audio.push_back({child, bus.parent});
				graph.channelMaps.push_back({child, bus.parent, bus.parentChannels});
				continue;
			}
			std::vector<int> channels(
				static_cast<size_t>(channelCount(snapshot.busses[static_cast<size_t>(bus.parent)].format)), -1);
			for (size_t c = 0; c < bus.parentChannels.size(); ++c)
				channels[static_cast<size_t>(bus.parentChannels[c])] = static_cast<int>(c);
			graph.audio.push_back({bus.parent, child});
			graph.channelMaps.push_back({bus.parent, child, std::move(channels)});
		}

		// A channel with plugin slots: its source node, then a node per slot, then the channel's node with the fader.
		// What plays into the channel reaches its source node. A slot whose stereo output is split (#638) feeds the
		// two mono channels it is routed to instead of its own channel's chain: its node runs in at least stereo, so
		// both sides of the plugin's output reach them, and the nodes after it in its own channel get no audio from it.
		std::vector<int> entry(snapshot.channels.size());
		struct SplitOutput
		{
			int node = 0; // the slot's node
			int left = 0; // the destination channels, as indices into snapshot.channels
			int right = 0;
		};
		std::vector<SplitOutput> splits;
		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			entry[i] = firstChannel + static_cast<int>(i);
			if (channel.slots.empty())
				continue;
			int previous = static_cast<int>(graph.nodes.size());
			graph.nodes.push_back({NodeKind::ChannelSource, channel.id, channel.format, nullptr});
			entry[i] = previous;
			bool splitBefore = false; // the slot before this one split its output: this one gets no audio from it
			for (const RenderSlot& slot : channel.slots)
			{
				const int node = static_cast<int>(graph.nodes.size());
				graph.nodes.push_back({NodeKind::PluginSlot, slot.id, slotNodeFormat(channel.format, slot), nullptr});
				if (!splitBefore)
					graph.audio.push_back({previous, node});
				splitBefore = splitOutput(slot);
				previous = node;
				if (splitBefore)
					splits.push_back({node, slot.splitLeft, slot.splitRight});
			}
			if (!splitBefore)
				graph.audio.push_back({previous, firstChannel + static_cast<int>(i)});
		}
		// A split slot's output: each side to its mono destination's first node, mapped channel to channel, so that
		// the destination's own inserts, fader and routing take that side. Both sides may go to the same channel.
		for (const SplitOutput& split : splits)
		{
			const int channels = channelCount(graph.nodes[static_cast<size_t>(split.node)].format);
			std::vector<int> left(static_cast<size_t>(channels), -1);
			std::vector<int> right(static_cast<size_t>(channels), -1);
			if (channels > 0)
				left[0] = 0;
			if (channels > 1)
				right[1] = 0;
			const int from = split.node;
			const int toLeft = entry[static_cast<size_t>(split.left)];
			const int toRight = entry[static_cast<size_t>(split.right)];
			if (split.left == split.right)
			{
				for (int c = 0; c < channels && c < 2; ++c)
					left[static_cast<size_t>(c)] = 0;
				graph.audio.push_back({from, toLeft});
				graph.channelMaps.push_back({from, toLeft, std::move(left)});
				continue;
			}
			graph.audio.push_back({from, toLeft});
			graph.channelMaps.push_back({from, toLeft, std::move(left)});
			graph.audio.push_back({from, toRight});
			graph.channelMaps.push_back({from, toRight, std::move(right)});
		}
		// Group/effect children enter before the parent's inserts, strip and fader. A mixdown of the child alone
		// can omit its downstream parent, in which case there is no connection to make.
		for (size_t i = 0; i < snapshot.busses.size(); ++i)
			if (const RenderBus& bus = snapshot.busses[i]; bus.parentChannel != 0)
			{
				const auto parent = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
					[&bus](const RenderChannel& channel) { return channel.id == bus.parentChannel; });
				if (parent == snapshot.channels.end())
					continue;
				const int child = static_cast<int>(i);
				const int target = entry[static_cast<size_t>(parent - snapshot.channels.begin())];
				graph.audio.push_back({child, target});
				graph.channelMaps.push_back({child, target, bus.parentChannels});
			}

		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			const int node = firstChannel + static_cast<int>(i);
			if (channel.input >= 0)
				graph.audio.push_back({channel.input, entry[i]});
			// An audio track records what the channel or the output bus it plays from plays, after that one's fader
			// (reference manual pp. 472-473): its node reaches the track's first node, and is processed before it.
			switch (channel.inputMix.kind)
			{
			case RenderTarget::Kind::None:
				break;
			case RenderTarget::Kind::Bus:
				graph.audio.push_back({channel.inputMix.index, entry[i]});
				break;
			case RenderTarget::Kind::Channel:
				graph.audio.push_back({firstChannel + channel.inputMix.index, entry[i]});
				break;
			}
			switch (channel.output.kind)
			{
			case RenderTarget::Kind::None:
				break;
			case RenderTarget::Kind::Bus:
				graph.audio.push_back({node, channel.output.index});
				break;
			case RenderTarget::Kind::Channel:
				(channel.type == TrackType::Midi ? graph.events : graph.audio)
					.push_back({node, entry[static_cast<size_t>(channel.output.index)]});
				break;
			}
		}

		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			const int from = firstChannel + static_cast<int>(i);
			const ChannelFormat output = pannerOutput(channel.panner);
			const auto addSend = [&](int destination, bool preFader, int bus, uint32_t identity)
			{
				const int node = static_cast<int>(graph.nodes.size());
				graph.nodes.push_back(
					{NodeKind::Send, channel.id, preFader || output == ChannelFormat::None ? channel.format : output,
						nullptr, ChannelFormat::None, identity});
				(preFader ? graph.events : graph.audio).push_back({from, node});
				graph.audio.push_back({node, bus >= 0 ? bus : entry[static_cast<size_t>(destination)]});
			};
			for (const RenderSend& send : channel.sends)
				addSend(send.destination, send.preFader, send.bus, static_cast<uint32_t>(send.number));
			for (const FadingSend& send : fadingSends)
				if (send.channel == static_cast<int>(i))
					addSend(send.destination, send.preFader, send.bus,
						static_cast<uint32_t>(g_maxSends) + (send.number * 2) + send.slot);
		}

		for (size_t i = 0; i < snapshot.channels.size(); ++i)
			for (const int output : snapshot.channels[i].midiSendOutputs)
			{
				if (output == -1)
					continue;
				const int node = static_cast<int>(graph.nodes.size());
				graph.nodes.push_back({NodeKind::MidiSend, snapshot.channels[i].id, ChannelFormat::None, nullptr});
				graph.events.push_back({entry[i], node});
				if (output >= 0)
					graph.events.push_back({node, entry[static_cast<size_t>(output)]});
			}

		// A drum sound's way to another instrument track (RenderChannel::soundOutputs): one node per channel and
		// instrument its sounds play on, after the channel's first node and to the instrument's. An output that names
		// no instrument track of the project gets no node: its events stay taken out and play nothing.
		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			std::vector<ObjectId> targets;
			for (const std::string& output : channel.soundOutputs)
			{
				const ObjectId target = instrumentSoundOutput(output);
				if (target == 0 || std::find(targets.begin(), targets.end(), target) != targets.end())
					continue;
				const auto found = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
					[target](const RenderChannel& candidate)
					{ return candidate.id == target && candidate.type == TrackType::Instrument; });
				if (found == snapshot.channels.end())
					continue;
				targets.push_back(target);
				const int node = static_cast<int>(graph.nodes.size());
				graph.nodes.push_back({NodeKind::SoundOutput, channel.id, ChannelFormat::None, nullptr});
				graph.events.push_back({entry[i], node});
				graph.events.push_back({node, entry[static_cast<size_t>(found - snapshot.channels.begin())]});
			}
		}

		const auto mainMix = std::find_if(
			snapshot.busses.begin(), snapshot.busses.end(), [](const RenderBus& bus) { return bus.mainMix; });
		for (const RenderVca& vca : snapshot.vcas)
		{
			if (vca.channels.empty())
				continue;
			const int node = static_cast<int>(graph.nodes.size());
			graph.nodes.push_back({NodeKind::VcaMeter, vca.id,
				mainMix != snapshot.busses.end() ? mainMix->format : ChannelFormat::Stereo, nullptr});
			for (const int channel : vca.channels)
				graph.audio.push_back({firstChannel + channel, node});
		}
		const auto listens = [&fading](const RenderChannel& channel)
		{
			return channel.format != ChannelFormat::None &&
				(channel.listen || std::find(fading.begin(), fading.end(), channel.id) != fading.end());
		};
		if (mainMix != snapshot.busses.end() &&
			std::any_of(snapshot.channels.begin(), snapshot.channels.end(), listens))
		{
			std::vector<int> nodes;
			for (size_t i = 0; i < snapshot.channels.size(); ++i)
			{
				const RenderChannel& channel = snapshot.channels[i];
				if (!listens(channel))
					continue;
				const ChannelFormat output = pannerOutput(channel.panner);
				nodes.push_back(static_cast<int>(graph.nodes.size()));
				graph.nodes.push_back(
					{NodeKind::Listen, channel.id, output == ChannelFormat::None ? channel.format : output, nullptr});
				graph.audio.push_back({firstChannel + static_cast<int>(i), nodes.back()});
			}
			const int listen = static_cast<int>(graph.nodes.size());
			graph.nodes.push_back({NodeKind::ListenBus, 0, mainMix->format, nullptr});
			for (const int node : nodes)
				graph.audio.push_back({node, listen});
		}
		return graph;
	}

	std::vector<int> processingOrder(const GraphDesc& graph)
	{
		const int size = static_cast<int>(graph.nodes.size());
		std::vector<std::vector<int>> receivers(graph.nodes.size());
		std::vector<int> pending(graph.nodes.size(), 0); // connections from nodes not yet in the order
		for (const std::vector<Connection>* connections : {&graph.audio, &graph.events})
			for (const Connection& connection : *connections)
			{
				for (const int node : {connection.from, connection.to})
					if (node < 0 || node >= size)
						throw std::invalid_argument("a connection refers to no node " + std::to_string(node));
				receivers[static_cast<size_t>(connection.from)].push_back(connection.to);
				++pending[static_cast<size_t>(connection.to)];
			}

		// Kahn's algorithm, always taking the lowest ready index.
		std::priority_queue<int, std::vector<int>, std::greater<>> ready;
		for (int node = 0; node < size; ++node)
			if (pending[static_cast<size_t>(node)] == 0)
				ready.push(node);
		std::vector<int> order;
		order.reserve(graph.nodes.size());
		while (!ready.empty())
		{
			const int node = ready.top();
			ready.pop();
			order.push_back(node);
			for (const int receiver : receivers[static_cast<size_t>(node)])
				if (--pending[static_cast<size_t>(receiver)] == 0)
					ready.push(receiver);
		}
		if (order.size() != graph.nodes.size())
			throw std::invalid_argument("the processing graph has a cycle");
		return order;
	}

	namespace
	{
		// A worker that finds no ready node for this long leaves the cycle, so it doesn't spin at real-time priority
		// while the last nodes of a narrow part of the graph run. The audio thread stays until every node is done.
		constexpr auto g_idleSpin = std::chrono::microseconds(50);
	}

	// One parallel cycle: which nodes are ready, how many senders each still waits for, and what nodes cost.
	class CompiledGraph::Scheduler final : public rt::ParallelJob
	{
	public:
		explicit Scheduler(const CompiledGraph& graph)
			: m_graph(graph), m_waiting(std::make_unique<std::atomic<int>[]>(graph.m_nodes.size())),
			  m_ready(graph.m_nodes.size()), m_cost(graph.m_nodes.size(), 0), m_rank(graph.m_nodes.size(), 0)
		{
			for (size_t i = 0; i < graph.m_nodes.size(); ++i)
				if (graph.m_nodes[i].senders == 0)
					m_roots.push_back(static_cast<int>(i));
		}

		void run(uint32_t frames, const TransportBlock& transport, rt::WorkerPool& workers, size_t helpers) noexcept
		{
			const std::vector<Node>& nodes = m_graph.m_nodes;
			m_frames = frames;
			m_transport = &transport;
			m_done.store(0, std::memory_order_relaxed);
			for (std::atomic<uint64_t>& busy : m_busy)
				busy.store(0, std::memory_order_relaxed);
			for (size_t i = 0; i < nodes.size(); ++i)
				m_waiting[i].store(nodes[i].senders, std::memory_order_relaxed);

			// The longest path of measured work from a node to the end goes first.
			for (auto index = m_graph.m_order.rbegin(); index != m_graph.m_order.rend(); ++index)
			{
				const auto i = static_cast<size_t>(*index);
				uint64_t after = 0;
				for (const int receiver : nodes[i].receivers)
					after = std::max(after, m_rank[static_cast<size_t>(receiver)]);
				m_rank[i] = m_cost[i] + after;
			}
			std::sort(m_roots.begin(), m_roots.end(),
				[this](int a, int b)
				{
					const uint64_t rankA = m_rank[static_cast<size_t>(a)];
					const uint64_t rankB = m_rank[static_cast<size_t>(b)];
					return rankA != rankB ? rankA > rankB : a < b;
				});
			for (const int root : m_roots)
				m_ready.tryPush(root); // never full: it holds every node
			workers.run(*this, helpers);
		}

		// The serial path's time, all on thread 0.
		void processedAlone(uint64_t nanoseconds) noexcept
		{
			for (std::atomic<uint64_t>& busy : m_busy)
				busy.store(0, std::memory_order_relaxed);
			m_busy[0].store(nanoseconds, std::memory_order_relaxed);
		}

		uint64_t busy(size_t thread) const
		{
			return thread < m_busy.size() ? m_busy[thread].load(std::memory_order_relaxed) : 0;
		}

		void work(size_t thread) noexcept override
		{
			// The time on nodes adds up here and reaches m_busy once, when the thread leaves: the counters share
			// cache lines, which every node's update would pass between the threads.
			uint64_t busy = 0;
			workOn(thread, busy);
			if (thread < m_busy.size())
				m_busy[thread].fetch_add(busy, std::memory_order_relaxed);
		}

	private:
		void workOn(size_t thread, uint64_t& busy) noexcept
		{
			const std::vector<Node>& nodes = m_graph.m_nodes;
			auto idleSince = std::chrono::steady_clock::time_point::max();
			while (m_done.load(std::memory_order_acquire) < nodes.size())
			{
				int index = 0;
				if (!m_ready.tryPop(index))
				{
					if (thread != 0)
					{
						const auto now = std::chrono::steady_clock::now();
						if (idleSince == std::chrono::steady_clock::time_point::max())
							idleSince = now;
						else if (now - idleSince > g_idleSpin)
							return;
					}
					rt::cpuPause();
					continue;
				}
				idleSince = std::chrono::steady_clock::time_point::max();
				const auto i = static_cast<size_t>(index);
				const auto start = std::chrono::steady_clock::now();
				m_graph.processNode(i, m_frames, *m_transport);
				const auto nanoseconds = static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start)
						.count());
				m_cost[i] = m_cost[i] - (m_cost[i] / 8) + (nanoseconds / 8); // a moving average over a few blocks
				busy += nanoseconds;

				// The last sender to finish makes a receiver ready; its acquire sees every sender's output.
				for (const int receiver : nodes[i].receivers)
					if (m_waiting[static_cast<size_t>(receiver)].fetch_sub(1, std::memory_order_acq_rel) == 1)
						m_ready.tryPush(receiver);
				m_done.fetch_add(1, std::memory_order_acq_rel);
			}
		}

		const CompiledGraph& m_graph;
		std::unique_ptr<std::atomic<int>[]> m_waiting; // per node, the senders not done yet
		rt::MpmcQueue<int> m_ready;
		std::atomic<size_t> m_done{0};
		uint32_t m_frames = 0;
		const TransportBlock* m_transport = nullptr;
		// Written by the thread that processes the node and read at the start of the next cycle, after run returned.
		std::vector<uint64_t> m_cost; // nanoseconds per node
		std::vector<uint64_t> m_rank; // a node's cost plus the most its receivers have ahead of them
		std::vector<int> m_roots;     // the nodes that receive from none
		std::array<std::atomic<uint64_t>, g_maxThreads> m_busy{}; // per thread, nanoseconds in this block
	};

	CompiledGraph::CompiledGraph(
		const GraphDesc& graph, double sampleRate, uint32_t maxFrames, const CompiledGraph* previous)
		: m_sampleRate(sampleRate), m_maxFrames(maxFrames), m_order(processingOrder(graph))
	{
		rt::assertNotRealtime("compiling a processing graph");

		size_t channels = 0;
		m_nodes.reserve(graph.nodes.size());
		for (const NodeDesc& desc : graph.nodes)
		{
			Node node;
			node.kind = desc.kind;
			node.object = desc.object;
			node.identity = desc.identity;
			node.channels = channelCount(desc.format);
			node.outputChannels = desc.output == ChannelFormat::None ? node.channels : channelCount(desc.output);
			node.processor = desc.processor.get();
			node.firstChannel = channels;
			channels += static_cast<size_t>(std::max(node.channels, node.outputChannels));
			if (desc.processor)
			{
				desc.processor->prepareFor(sampleRate, maxFrames);
				m_processors.push_back(desc.processor);
			}
			m_nodes.push_back(std::move(node));
		}
		for (const Connection& connection : graph.audio)
			m_nodes[static_cast<size_t>(connection.to)].audioInputs.push_back(connection.from);
		for (const Connection& connection : graph.events)
			m_nodes[static_cast<size_t>(connection.to)].eventInputs.push_back(connection.from);
		for (Node& node : m_nodes)
		{
			std::sort(node.audioInputs.begin(), node.audioInputs.end());
			std::sort(node.eventInputs.begin(), node.eventInputs.end());
		}
		std::map<std::pair<int, int>, const std::vector<int>*> mapped;
		for (const ChannelMap& map : graph.channelMaps)
			mapped[{map.from, map.to}] = &map.channels;
		for (size_t i = 0; i < m_nodes.size(); ++i)
			for (const int input : m_nodes[i].audioInputs)
			{
				if (const auto map = mapped.find({input, static_cast<int>(i)}); map != mapped.end())
				{
					std::vector<Tap>& taps = m_nodes[i].taps.emplace_back();
					const std::vector<int>& targets = *map->second;
					for (size_t c = 0; c < targets.size(); ++c)
					{
						if (targets[c] < 0)
							continue;
						if (static_cast<int>(c) >= m_nodes[static_cast<size_t>(input)].outputChannels ||
							targets[c] >= m_nodes[i].channels)
							throw std::invalid_argument("a connection maps a channel that isn't there");
						taps.push_back({static_cast<int>(c), targets[c], 1.0f});
					}
					continue;
				}
				const NodeDesc& sender = graph.nodes[static_cast<size_t>(input)];
				const ChannelFormat from = sender.output == ChannelFormat::None ? sender.format : sender.output;
				const std::vector<float> gains = conversionGains(from, graph.nodes[i].format, graph.centerGain);
				const int sources = channelCount(from);
				std::vector<Tap>& taps = m_nodes[i].taps.emplace_back();
				for (size_t g = 0; g < gains.size(); ++g)
					if (gains[g] != 0.0f)
						taps.push_back({static_cast<int>(g) % sources, static_cast<int>(g) / sources, gains[g]});
			}
		for (size_t i = 0; i < m_nodes.size(); ++i)
		{
			Node& node = m_nodes[i];
			std::vector<int> senders = node.audioInputs;
			senders.insert(senders.end(), node.eventInputs.begin(), node.eventInputs.end());
			std::sort(senders.begin(), senders.end());
			senders.erase(std::unique(senders.begin(), senders.end()), senders.end());
			node.senders = static_cast<int>(senders.size());
			for (const int sender : senders)
				m_nodes[static_cast<size_t>(sender)].receivers.push_back(static_cast<int>(i));
		}
		assignIdentities();

		for (const int index : m_order)
		{
			Node& node = m_nodes[static_cast<size_t>(index)];
			uint32_t latency = 0;
			// Events carry no audio, but a pre-fader send node gets its audio from its channel's tap and follows that
			// channel by an event connection, so both kinds of input count.
			for (const std::vector<int>* inputs : {&node.audioInputs, &node.eventInputs})
				for (const int input : *inputs)
					latency = std::max(latency, m_nodes[static_cast<size_t>(input)].pathLatency);
			node.pathLatency = latency + (node.processor != nullptr ? node.processor->latency() : 0);
		}

		// Delay every audio input that arrives earlier than the node's longest one, so all of them line up. The
		// rings are allocated here, once, so the audio thread never allocates. What a previous graph holds for the
		// same node and input is only matched here: which line it is, and whether it is the one that played, is read
		// at the swap on the audio thread (#2510). An input that needs no delay anymore still gets a state if a
		// previous graph had a line for it, to fade that line out into the input.
		size_t delayCount = 0;
		for (size_t index = 0; index < m_nodes.size(); ++index)
		{
			Node& node = m_nodes[index];
			uint32_t longest = 0;
			for (const int input : node.audioInputs)
				longest = std::max(longest, m_nodes[static_cast<size_t>(input)].pathLatency);
			node.delays.resize(node.audioInputs.size());
			delayCount += node.delays.size();
			for (size_t input = 0; input < node.audioInputs.size(); ++input)
			{
				const int fromIndex = node.audioInputs[input];
				const Node& from = m_nodes[static_cast<size_t>(fromIndex)];
				InputDelay& delay = node.delays[input];
				std::shared_ptr<const DelayState> source;
				if (previous != nullptr)
					source = previous->findDelay({m_identities[index], m_identities[static_cast<size_t>(fromIndex)]});
				if (from.pathLatency >= longest)
				{
					// The input arrives with the longest path: no line. One it had is faded out at the swap.
					if (source != nullptr)
					{
						auto state = std::make_shared<DelayState>();
						state->previous = std::move(source);
						state->pending.store(true, std::memory_order_relaxed);
						delay.state = std::move(state);
						m_carryPending = true;
					}
					continue;
				}
				delay.frames = longest - from.pathLatency;
				const int delayChannels = std::max(0, from.outputChannels);
				auto state = std::make_shared<DelayState>();
				state->ring = std::make_shared<DelayRing>();
				state->ring->frames = delay.frames;
				state->ring->channels = delayChannels;
				state->ring->samples.assign(size_t{delay.frames} * static_cast<size_t>(delayChannels), 0.0f);
				if (source != nullptr)
				{
					// The line it held, or held before it changed length, is taken over at the swap.
					state->previous = std::move(source);
					state->pending.store(true, std::memory_order_relaxed);
					m_carryPending = true;
				}
				delay.state = std::move(state);
			}
		}
		m_resolvedPrevious.assign(delayCount, {});

		// The most nodes at one depth: they are independent, so that many threads can work at once.
		std::vector<size_t> depth(m_nodes.size(), 0);
		std::vector<size_t> atDepth(m_nodes.size() + 1, 0);
		for (const int index : m_order)
		{
			const auto i = static_cast<size_t>(index);
			for (const int receiver : m_nodes[i].receivers)
				depth[static_cast<size_t>(receiver)] = std::max(depth[static_cast<size_t>(receiver)], depth[i] + 1);
			m_width = std::max(m_width, ++atDepth[depth[i]]);
		}

		m_samples.assign(channels * maxFrames, 0.0f);
		m_channels.resize(channels);
		for (size_t c = 0; c < channels; ++c)
			m_channels[c] = m_samples.data() + (c * maxFrames);
		m_eventsIn.assign(m_nodes.size(), EventBuffer(g_maxEventsPerBlock));
		m_eventsOut.assign(m_nodes.size(), EventBuffer(g_maxEventsPerBlock));
		m_scheduler = std::make_unique<Scheduler>(*this);
	}

	CompiledGraph::~CompiledGraph() = default;

	void CompiledGraph::assignIdentities()
	{
		m_identities.resize(m_nodes.size());
		std::map<std::pair<NodeKind, ObjectId>, uint32_t> ordinals;
		for (size_t i = 0; i < m_nodes.size(); ++i)
		{
			const Node& node = m_nodes[i];
			uint32_t ordinal = node.identity;
			if (ordinal == g_autoIdentity)
				ordinal = ordinals.try_emplace({node.kind, node.object}, 0).first->second++;
			m_identities[i] = {node.kind, node.object, ordinal};
		}
	}

	std::shared_ptr<const CompiledGraph::DelayState> CompiledGraph::findDelay(const DelayKey& key) const
	{
		for (size_t i = 0; i < m_nodes.size(); ++i)
		{
			if (!(m_identities[i] == key.target))
				continue;
			const Node& node = m_nodes[i];
			for (size_t input = 0; input < node.audioInputs.size(); ++input)
				if (node.delays[input].state != nullptr &&
					m_identities[static_cast<size_t>(node.audioInputs[input])] == key.input)
					return node.delays[input].state;
		}
		return nullptr;
	}

	void CompiledGraph::carryDelayLines() const noexcept
	{
		if (!m_carryPending)
			return;
		m_carryPending = false;
		size_t index = 0;
		for (const Node& node : m_nodes)
			for (const InputDelay& delay : node.delays)
			{
				const size_t slot = index++;
				DelayState* state = delay.state.get();
				if (state == nullptr || !state->pending.load(std::memory_order_relaxed))
					continue;
				state->pending.store(false, std::memory_order_release);
				primeDelay(*state);
				// The graph's own storage owns the resolved reference from here on, so the audio thread never frees
				// it and a chain of graphs that never played doesn't stay alive with the newest one.
				m_resolvedPrevious[slot] = std::move(state->previous);
			}
	}

	void CompiledGraph::primeDelay(DelayState& state) const noexcept
	{
		const DelayState* previous = state.previous.get();
		if (previous == nullptr)
			return;
		// A graph compiled between two others may never have played, so its state is still pending and has no line
		// of its own: the line is the one of the graph before it that did play. Follow that chain to it.
		while (previous->pending.load(std::memory_order_acquire) && previous->origin == nullptr &&
			previous->previous != nullptr)
			previous = previous->previous.get();
		const bool played = !previous->pending.load(std::memory_order_acquire);
		const std::shared_ptr<const DelayRing> line =
			played && previous->ring != nullptr ? previous->ring : previous->origin;
		if (line == nullptr)
			return;
		const DelayRing& in = *line;

		if (state.ring == nullptr)
		{
			// The compensation dropped to zero: fade the old line out into the undelayed input, over at most a block.
			std::shared_ptr<const DelayRing> old = line;
			uint32_t read = previous->ring == nullptr ? previous->carryRead : in.position;
			if (played && previous->ring != nullptr && previous->shift > 0 && previous->origin != nullptr)
			{
				// The graph that played was growing the line and still held the old signal: fade that out.
				old = previous->origin;
				read = old->position;
			}
			if (old == nullptr || old->channels <= 0 || old->frames == 0)
				return;
			state.origin = std::move(old);
			state.shift = 0;
			state.hold = 0;
			if (previous->ring == nullptr)
			{
				// The graph that played was fading a line out too: continue where that fade was.
				state.carryRead = previous->carryRead;
				state.fadeLeft = previous->fadeLeft;
				state.fadeTotal = previous->fadeTotal;
			}
			else
			{
				state.carryRead = read;
				state.fadeTotal = std::min(m_maxFrames, state.origin->frames);
				state.fadeLeft = state.fadeTotal;
			}
			return;
		}

		DelayRing& out = *state.ring;
		if (out.channels <= 0 || out.channels != in.channels || in.frames == 0)
			return;
		const auto channels = static_cast<size_t>(out.channels);
		const uint32_t readPosition = previous->ring == nullptr ? previous->carryRead : in.position;
		if (out.frames == in.frames)
		{
			// The compensation stayed the same: the line carries on where it was, including a crossfade or hold the
			// graph that played was still in.
			std::copy(in.samples.begin(), in.samples.end(), out.samples.begin());
			out.position = in.position;
			if (played && previous->ring != nullptr && (previous->hold > 0 || previous->fadeLeft > 0) &&
				previous->origin != nullptr)
			{
				state.origin = previous->origin;
				state.carryRead = previous->carryRead;
				state.shift = previous->shift;
				state.hold = previous->hold;
				state.fadeLeft = previous->fadeLeft;
				state.fadeTotal = previous->fadeTotal;
			}
			return;
		}
		if (in.frames > out.frames)
		{
			// The delay shrank: every sample the new line needs is there, so keep the newest ones, and crossfade the
			// old line out into them over at most a block.
			const uint32_t excess = in.frames - out.frames;
			for (size_t c = 0; c < channels; ++c)
				for (uint32_t frame = 0; frame < out.frames; ++frame)
					out.samples[(c * out.frames) + frame] =
						in.samples[(c * in.frames) + ((readPosition + excess + frame) % in.frames)];
			out.position = 0;
			state.origin = line;
			state.carryRead = readPosition;
			state.shift = 0;
			state.hold = 0;
			state.fadeTotal = std::min(m_maxFrames, in.frames);
			state.fadeLeft = state.fadeTotal;
			return;
		}
		// The delay grew: the newest samples go where the longer delay will read them, and the older ones it would
		// need are not there. The old delay plays on for the whole growth, then it crossfades into the new one.
		const uint32_t growth = out.frames - in.frames;
		for (size_t c = 0; c < channels; ++c)
			for (uint32_t frame = 0; frame < in.frames; ++frame)
				out.samples[(c * out.frames) + growth + frame] =
					in.samples[(c * in.frames) + ((readPosition + frame) % in.frames)];
		out.position = 0;
		state.origin = line;
		state.carryRead = 0;
		state.shift = growth;
		state.hold = growth;
		state.fadeTotal = std::min(m_maxFrames, out.frames);
		state.fadeLeft = state.fadeTotal;
	}

	int CompiledGraph::find(ObjectId object) const
	{
		if (object == 0)
			return -1;
		const auto node = std::find_if(m_nodes.begin(), m_nodes.end(),
			[object](const Node& n)
			{
				return n.object == object &&
					(n.kind == NodeKind::InputBus || n.kind == NodeKind::OutputBus || n.kind == NodeKind::Channel);
			});
		return node != m_nodes.end() ? static_cast<int>(node - m_nodes.begin()) : -1;
	}

	float* const* CompiledGraph::audio(int node) const
	{
		return m_channels.data() + m_nodes[static_cast<size_t>(node)].firstChannel;
	}

	EventBuffer& CompiledGraph::events(int node) const
	{
		return m_eventsIn[static_cast<size_t>(node)];
	}

	void CompiledGraph::process(
		uint32_t frames, const TransportBlock& transport, rt::WorkerPool* workers) const noexcept
	{
		GNUBASE_ASSERT(frames <= m_maxFrames);
		frames = std::min(frames, m_maxFrames);
		// A graph that replaces another primes its taken-over delay lines before any node reads them.
		carryDelayLines();
		// The same mode on every thread, whichever processes a node: subnormal numbers become zero.
		const rt::ScopedDenormalsDisabled denormals;
		const size_t usable = m_width > 1 ? m_width - 1 : 0; // workers besides this thread
		const size_t helpers = workers != nullptr ? std::min(workers->workers(), usable) : 0;
		if (helpers > 0)
		{
			m_scheduler->run(frames, transport, *workers, helpers);
			return;
		}
		const auto start = std::chrono::steady_clock::now();
		for (const int index : m_order)
			processNode(static_cast<size_t>(index), frames, transport);
		m_scheduler->processedAlone(static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()));
	}

	uint64_t CompiledGraph::busyNanoseconds(size_t thread) const
	{
		return m_scheduler->busy(thread);
	}

	void CompiledGraph::processNode(size_t i, uint32_t frames, const TransportBlock& transport) const noexcept
	{
		const Node& node = m_nodes[i];
		float* const* audio = m_channels.data() + node.firstChannel;
		if (node.kind != NodeKind::InputBus || !node.audioInputs.empty()) // input child busses sum their parent's
			for (int c = 0; c < std::max(node.channels, node.outputChannels); ++c)
				std::memset(audio[c], 0, frames * sizeof(float));
		for (size_t input = 0; input < node.audioInputs.size(); ++input)
			mix(m_nodes[static_cast<size_t>(node.audioInputs[input])], node.taps[input], node.delays[input], node,
				frames);

		EventBuffer& eventsIn = m_eventsIn[i];
		for (const int input : node.eventInputs)
			eventsIn.merge(m_eventsOut[static_cast<size_t>(input)]);

		EventBuffer& eventsOut = m_eventsOut[i];
		eventsOut.clear();
		if (node.processor != nullptr)
			node.processor->process({audio, node.channels, frames, eventsIn, eventsOut, transport});
		else
			for (const ProcessEvent& event : eventsIn)
				eventsOut.add(event);
		eventsIn.clear();
	}

	void CompiledGraph::mix(const Node& from, const std::vector<Tap>& taps, const InputDelay& delay, const Node& to,
		uint32_t frames) const noexcept
	{
		float* const* source = m_channels.data() + from.firstChannel;
		float* const* target = m_channels.data() + to.firstChannel;
		if (delay.frames == 0 && delay.state != nullptr && delay.state->origin != nullptr &&
			delay.state->origin->frames > 0 && delay.state->fadeLeft > 0 && delay.state->fadeTotal > 0)
		{
			// The compensation dropped to zero: the old line fades out into the input as it is, over at most a
			// block, so the path doesn't jump forward with a click.
			DelayState& state = *delay.state;
			const DelayRing& old = *state.origin;
			const size_t length = old.frames;
			uint32_t read = state.carryRead;
			for (uint32_t i = 0; i < frames; ++i)
			{
				for (const Tap& tap : taps)
				{
					float sample = source[tap.from][i];
					if (state.fadeLeft > 0)
					{
						const float ramp = static_cast<float>(state.fadeTotal - state.fadeLeft + 1) /
							static_cast<float>(state.fadeTotal);
						const float delayed = old.samples[(static_cast<size_t>(tap.from) * length) + read];
						sample = delayed + ((sample - delayed) * ramp);
					}
					if (tap.gain != 1.0f)
						sample *= tap.gain;
					target[tap.to][i] += sample;
				}
				if (state.fadeLeft > 0)
				{
					read = read + 1 == length ? 0 : read + 1;
					--state.fadeLeft;
				}
			}
			state.carryRead = read;
			return;
		}
		if (delay.frames != 0 && delay.state != nullptr && delay.state->ring != nullptr)
		{
			// Read the delay first, channel by channel for each frame, then write this block's samples into the
			// ring: a delay shorter than the block overwrites slots the same block reads. While a taken-over line
			// changes length, the old delay is read alongside and crossfaded out.
			DelayState& state = *delay.state;
			DelayRing& ring = *state.ring;
			const size_t length = ring.frames;
			uint32_t position = ring.position;
			uint32_t carryRead = state.carryRead;
			for (uint32_t i = 0; i < frames; ++i)
			{
				const bool carrying = state.hold > 0 || state.fadeLeft > 0;
				const DelayRing* shrinking = carrying && state.shift == 0 ? state.origin.get() : nullptr;
				for (const Tap& tap : taps)
				{
					float sample = ring.samples[(static_cast<size_t>(tap.from) * length) + position];
					if (carrying)
					{
						const float old = shrinking != nullptr
							? shrinking->samples[(static_cast<size_t>(tap.from) * shrinking->frames) + carryRead]
							: ring.samples[(static_cast<size_t>(tap.from) * length) +
								  ((static_cast<size_t>(position) + state.shift) % length)];
						if (state.hold > 0)
						{
							sample = old;
						}
						else
						{
							const float ramp = static_cast<float>(state.fadeTotal - state.fadeLeft + 1) /
								static_cast<float>(state.fadeTotal);
							sample = old + ((sample - old) * ramp);
						}
						if (tap.gain != 1.0f)
							sample *= tap.gain;
					}
					else if (tap.gain != 1.0f)
					{
						sample *= tap.gain;
					}
					target[tap.to][i] += sample;
				}
				for (int c = 0; c < from.outputChannels; ++c)
					ring.samples[(static_cast<size_t>(c) * length) + position] = source[c][i];
				position = position + 1 == length ? 0 : position + 1;
				if (carrying)
				{
					if (state.hold > 0)
						--state.hold;
					else if (state.fadeLeft > 0)
						--state.fadeLeft;
					if (shrinking != nullptr)
					{
						++carryRead;
						if (carryRead == shrinking->frames)
							carryRead = 0;
					}
				}
			}
			ring.position = position;
			state.carryRead = carryRead;
			return;
		}
		for (const Tap& tap : taps)
		{
			const float* in = source[tap.from];
			float* out = target[tap.to];
			if (tap.gain == 1.0f)
				for (uint32_t i = 0; i < frames; ++i)
					out[i] += in[i];
			else
				for (uint32_t i = 0; i < frames; ++i)
					out[i] += in[i] * tap.gain;
		}
	}
}
