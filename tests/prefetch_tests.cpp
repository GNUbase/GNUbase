// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/graph/graph.h"
#include "platform/rt/workerpool.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using namespace gnubase::engine::graph;

namespace
{
	constexpr double g_rate = 48000.0;
	constexpr uint32_t g_maxFrames = 128;
	constexpr uint32_t g_block = 64;
	constexpr uint32_t g_blocks = 2;
	constexpr uint32_t g_prefetchBlock = 512;

	// A signal that depends only on the transport's position, so that it is the same however the blocks are cut.
	class PositionTone : public Processor
	{
	public:
		void process(const ProcessContext& context) noexcept override
		{
			for (int c = 0; c < context.channels; ++c)
				for (size_t s = 0; s < context.transport.segmentCount; ++s)
				{
					const TransportSegment& segment = context.transport.segments[s];
					for (uint32_t i = 0; i < segment.frames; ++i)
						context.audio[c][segment.offset + i] =
							(static_cast<float>((segment.position + i) % 1000) * 0.001f) + static_cast<float>(c);
				}
		}
	};

	// Counts up by one per sample, continuing where the last block stopped: it has state, which prefetching keeps.
	class Counter : public Processor
	{
	public:
		void process(const ProcessContext& context) noexcept override
		{
			for (uint32_t i = 0; i < context.frames; ++i)
			{
				for (int c = 0; c < context.channels; ++c)
					context.audio[c][i] = m_next;
				m_next += 1.0f;
			}
		}

	private:
		float m_next = 0.0f;
	};

	class Constant : public Processor
	{
	public:
		explicit Constant(float value) : m_value(value) {}

		void process(const ProcessContext& context) noexcept override
		{
			for (int c = 0; c < context.channels; ++c)
				std::fill_n(context.audio[c], context.frames, m_value);
		}

	private:
		float m_value;
	};

	// Sends a note-on every 40 samples of the transport's position.
	class NoteClock : public Processor
	{
	public:
		void process(const ProcessContext& context) noexcept override
		{
			for (size_t s = 0; s < context.transport.segmentCount; ++s)
			{
				const TransportSegment& segment = context.transport.segments[s];
				for (uint32_t i = 0; i < segment.frames; ++i)
					if ((segment.position + i) % 40 == 0)
					{
						ProcessEvent event;
						event.offset = segment.offset + i;
						event.type = ProcessEvent::Type::NoteOn;
						context.eventsOut.add(event);
					}
			}
		}
	};

	// 1024 note-ons over the first prefetch block, then a note-off at the start of the next one.
	class BurstThenOff : public Processor
	{
	public:
		void process(const ProcessContext& context) noexcept override
		{
			for (size_t s = 0; s < context.transport.segmentCount; ++s)
			{
				const TransportSegment& segment = context.transport.segments[s];
				for (uint32_t i = 0; i < segment.frames; ++i)
				{
					const uint64_t position = static_cast<uint64_t>(segment.position) + i;
					if (position < g_prefetchBlock)
					{
						for (int n = 0; n < 2; ++n)
						{
							ProcessEvent event;
							event.offset = segment.offset + i;
							event.type = ProcessEvent::Type::NoteOn;
							context.eventsOut.add(event);
						}
					}
					else if (position == g_prefetchBlock)
					{
						ProcessEvent event;
						event.offset = segment.offset + i;
						event.type = ProcessEvent::Type::NoteOff;
						context.eventsOut.add(event);
					}
				}
			}
		}
	};

	class EventRecorder : public Processor
	{
	public:
		void process(const ProcessContext& context) noexcept override
		{
			for (const ProcessEvent& event : context.eventsIn)
			{
				++received;
				if (event.type == ProcessEvent::Type::NoteOff)
					++noteOffs;
			}
		}

		size_t received = 0;
		size_t noteOffs = 0;
	};

	// A 1 at the offset of every note-on, silence elsewhere.
	class ImpulseOnNote : public Processor
	{
	public:
		void process(const ProcessContext& context) noexcept override
		{
			for (int c = 0; c < context.channels; ++c)
				std::fill_n(context.audio[c], context.frames, 0.0f);
			for (const ProcessEvent& event : context.eventsIn)
				if (event.type == ProcessEvent::Type::NoteOn)
					for (int c = 0; c < context.channels; ++c)
						context.audio[c][event.offset] = 1.0f;
		}
	};

	NodeDesc node(NodeKind kind, int channels, std::shared_ptr<Processor> processor = nullptr, bool live = true)
	{
		NodeDesc desc{kind, 0, defaultFormat(channels), std::move(processor)};
		desc.live = live;
		return desc;
	}

	// A project's worth of nodes, cut a few ways: stateless and stateful prefetched sources, a prefetched chain, a
	// note path that crosses a link, and live ones, all into one output bus (node 7). With outputLinked nothing is
	// live but the audio thread's read of node 7.
	//   0 tone (prefetched) -> 1 sum (prefetched) -> 7
	//   2 counter (prefetched) -> 7
	//   3 notes (prefetched, no audio) =events=> 4 impulses (live) -> 7
	//   5 constant (live) -> 7
	//   6 live input -> 7 (an input bus: live)
	GraphDesc project(PrefetchDesc prefetch, bool outputLinked)
	{
		GraphDesc graph;
		graph.nodes = {node(NodeKind::Builtin, 2, std::make_shared<PositionTone>(), false),
			node(NodeKind::Channel, 2, nullptr, false), node(NodeKind::Builtin, 2, std::make_shared<Counter>(), false),
			node(NodeKind::Builtin, 0, std::make_shared<NoteClock>(), false),
			node(NodeKind::Builtin, 2, std::make_shared<ImpulseOnNote>()),
			node(NodeKind::Builtin, 2, std::make_shared<Constant>(0.25f)), node(NodeKind::InputBus, 2),
			node(NodeKind::OutputBus, 2)};
		if (outputLinked)
		{
			// Nothing is live: the output bus is prefetched too, and the audio thread reads it through its link.
			for (NodeDesc& desc : graph.nodes)
				desc.live = false;
			graph.nodes[7].linked = true;
		}
		graph.audio = {{0, 1}, {1, 7}, {2, 7}, {4, 7}, {5, 7}, {6, 7}};
		graph.events = {{3, 4}};
		graph.prefetch = prefetch;
		return graph;
	}

	// Only what the transport's position decides: a prefetched tone and note clock, the notes crossing to a live node.
	//   0 tone (prefetched) -> 3
	//   1 notes (prefetched, no audio) =events=> 2 impulses (live) -> 3
	GraphDesc positional(PrefetchDesc prefetch)
	{
		GraphDesc graph;
		graph.nodes = {node(NodeKind::Builtin, 2, std::make_shared<PositionTone>(), false),
			node(NodeKind::Builtin, 0, std::make_shared<NoteClock>(), false),
			node(NodeKind::Builtin, 2, std::make_shared<ImpulseOnNote>()), node(NodeKind::OutputBus, 2)};
		graph.audio = {{0, 3}, {2, 3}};
		graph.events = {{1, 2}};
		graph.prefetch = prefetch;
		return graph;
	}

	// Plays total frames in blocks of block, as the audio thread does, and keeps the links filled to the latency like
	// an offline render. Returns node's first channel after each block, the blocks one after the other.
	struct Player
	{
		Player(const GraphDesc& desc, int node, uint32_t maxFrames = g_maxFrames)
			: graph(desc, g_rate, maxFrames), output(node)
		{
		}

		TransportBlock transportAt(uint64_t position, uint32_t frames)
		{
			segment = {0, frames, static_cast<int64_t>(position), false};
			TransportBlock block;
			block.playing = true;
			block.position = static_cast<int64_t>(position);
			block.segments = &segment;
			block.segmentCount = 1;
			return block;
		}

		void fill()
		{
			while (graph.prefetching() && graph.prefetchLead() < static_cast<int64_t>(graph.prefetchLatency()))
			{
				const TransportBlock transport = transportAt(head, graph.prefetchBlock());
				if (!graph.prefetch(transport))
					break;
				head += graph.prefetchBlock();
			}
		}

		void play(uint32_t block, uint32_t total, bool filled = true)
		{
			if (filled)
				fill();
			for (uint32_t done = 0; done < total; done += block)
			{
				const TransportBlock transport = transportAt(played, block);
				graph.process(block, transport);
				const float* samples = graph.audio(output)[0];
				out.insert(out.end(), samples, samples + block);
				const float* right = graph.audio(output)[1];
				outRight.insert(outRight.end(), right, right + block);
				played += block;
				if (filled)
					fill();
			}
		}

		CompiledGraph graph;
		int output;
		TransportSegment segment;
		uint64_t head = 0;
		uint64_t played = 0;
		std::vector<float> out;
		std::vector<float> outRight;
	};
}

TEST_CASE("prefetch levels grow, the extra one is twice the high one, and blocks scale with the sample rate", "[unit]")
{
	CHECK(prefetchFor(PrefetchLevel::Low, 48000.0).latency() == 2 * 512);
	CHECK(prefetchFor(PrefetchLevel::Normal, 48000.0).latency() == 4 * 512);
	CHECK(prefetchFor(PrefetchLevel::High, 48000.0).latency() == 8 * 512);
	CHECK(prefetchFor(PrefetchLevel::Extra, 48000.0).latency() == 16 * 512);
	CHECK(prefetchFor(PrefetchLevel::Extra, 96000.0).block == 1024);
	CHECK(prefetchFor(PrefetchLevel::Extra, 44100.0).block == 470);
	CHECK(std::string(toString(PrefetchLevel::Extra)) == "extra");
}

TEST_CASE("a node is live when it asks to be or when a live node sends to it; the others are prefetched", "[unit]")
{
	const CompiledGraph graph(project({g_block, g_blocks}, false), g_rate, g_maxFrames);
	for (const int prefetched : {0, 1, 2, 3})
		CHECK(graph.prefetched(prefetched));
	for (const int live : {4, 5, 6, 7})
		CHECK(!graph.prefetched(live));
	CHECK(graph.prefetchLatency() == g_block * g_blocks);
	// Only the live nodes are scheduled: the workers needn't wake for the prefetched ones. Nodes 4, 5 and 6 are all
	// ready at the start of the cycle, whatever prefetched nodes they receive from.
	CHECK(graph.width() == 3);
	CHECK(CompiledGraph(project({g_block, g_blocks}, true), g_rate, g_maxFrames).width() == 0);

	// A prefetched node that a live input reaches is live as well.
	GraphDesc desc = project({g_block, g_blocks}, false);
	desc.nodes[1].live = false;
	desc.audio.push_back({6, 1});
	const CompiledGraph reached(desc, g_rate, g_maxFrames);
	CHECK(!reached.prefetched(1));
	CHECK(reached.prefetched(0));
	CHECK(reached.prefetched(2));

	// Without a prefetch setup everything is live, as before.
	const CompiledGraph off(project({}, false), g_rate, g_maxFrames);
	CHECK(!off.prefetching());
	CHECK(off.prefetchLatency() == 0);
	for (int i = 0; i < 8; ++i)
		CHECK(!off.prefetched(i));
}

TEST_CASE(
	"prefetched output is bit-identical to the same graph without prefetching, whatever the device block", "[unit]")
{
	Player reference(project({}, false), 7);
	reference.play(32, 1024);
	REQUIRE(reference.out.size() == 1024);
	// The sources do sound: the comparison isn't between silences.
	CHECK(*std::max_element(reference.out.begin(), reference.out.end()) > 1000.0f);

	const bool linked = GENERATE(false, true);
	const uint32_t block = GENERATE(8u, 32u, 64u, 128u);
	CAPTURE(linked, block);
	Player prefetched(project({g_block, g_blocks}, linked), 7);
	prefetched.play(block, 1024);
	CHECK(prefetched.out == reference.out);
	CHECK(prefetched.outRight == reference.outRight);
	CHECK(prefetched.graph.prefetchDropouts() == 0);
	CHECK(prefetched.graph.prefetchLead() >= static_cast<int64_t>(g_block * g_blocks) - static_cast<int64_t>(block));
}

TEST_CASE("events cross a link at their sample positions", "[unit]")
{
	Player reference(project({}, false), 4);
	reference.play(50, 1000);
	Player prefetched(project({g_block, g_blocks}, false), 4);
	prefetched.play(50, 1000);
	// A note-on every 40 samples, as a 1 in the impulse node's output.
	CHECK(std::count(reference.out.begin(), reference.out.end(), 1.0f) == 25);
	CHECK(prefetched.out == reference.out);
}

TEST_CASE("a live node's parallel cycle waits for none of the prefetched nodes", "[unit]")
{
	Player reference(project({}, false), 7);
	reference.play(64, 512);

	gnubase::rt::WorkerPool pool(2);
	const GraphDesc desc = project({g_block, g_blocks}, false);
	Player prefetched(desc, 7);
	prefetched.fill();
	std::vector<float> out;
	for (uint64_t played = 0; played < 512; played += 64)
	{
		const TransportBlock transport = prefetched.transportAt(played, 64);
		prefetched.graph.process(64, transport, &pool);
		out.insert(out.end(), prefetched.graph.audio(7)[0], prefetched.graph.audio(7)[0] + 64);
		prefetched.fill();
	}
	CHECK(out == reference.out);
}

TEST_CASE("links that run short play silence and count a dropout, and play on once they are filled again", "[unit]")
{
	Player reference(project({}, false), 7);
	reference.play(32, 512);

	Player prefetched(project({g_block, g_blocks}, false), 7);
	prefetched.play(32, 32, false); // the first block finds nothing queued
	CHECK(prefetched.graph.prefetchDropouts() == 1);
	CHECK(prefetched.graph.prefetchLead() == -32);
	// The prefetched nodes are silent; the live ones sound.
	CHECK(prefetched.out[10] == 0.25f);

	prefetched.fill();
	CHECK(prefetched.graph.prefetchLead() >= static_cast<int64_t>(g_block * g_blocks));
	prefetched.play(32, 480);
	CHECK(prefetched.graph.prefetchDropouts() == 1);
	// A note-on that the dropout made late plays at the start of the next block, not never; the rest is as before.
	CHECK(prefetched.out[32] > reference.out[32] + 0.5f);
	CHECK(std::equal(prefetched.out.begin() + 33, prefetched.out.end(), reference.out.begin() + 33));
}

TEST_CASE("a full event buffer keeps note-offs that cross a link, dropping note-ons instead", "[unit]")
{
	constexpr uint32_t deviceBlock = 2048;
	const auto recorder = std::make_shared<EventRecorder>();
	GraphDesc desc;
	desc.nodes = {
		node(NodeKind::Builtin, 0, std::make_shared<BurstThenOff>(), false), node(NodeKind::Builtin, 2, recorder)};
	desc.events = {{0, 1}};
	desc.prefetch = {g_prefetchBlock, 4};
	const CompiledGraph graph(desc, g_rate, deviceBlock);
	REQUIRE(graph.prefetching());
	REQUIRE(graph.prefetchLatency() == deviceBlock);

	// Four prefetch blocks fill the device block: 1024 note-ons and then the note-off, past the live buffer's cap.
	for (uint64_t head = 0; head < deviceBlock; head += g_prefetchBlock)
	{
		const TransportSegment segment = {0, g_prefetchBlock, static_cast<int64_t>(head), false};
		TransportBlock transport;
		transport.playing = true;
		transport.position = static_cast<int64_t>(head);
		transport.segments = &segment;
		transport.segmentCount = 1;
		REQUIRE(graph.prefetch(transport));
	}
	const TransportSegment segment = {0, deviceBlock, 0, false};
	TransportBlock transport;
	transport.playing = true;
	transport.position = 0;
	transport.segments = &segment;
	transport.segmentCount = 1;
	graph.process(deviceBlock, transport);
	CHECK(recorder->received == 1024);
	CHECK(recorder->noteOffs == 1);
}

TEST_CASE("prefetch stops when the links are full, and flushing starts them at what plays next", "[unit]")
{
	Player player(project({g_block, g_blocks}, false), 7);
	player.fill();
	// The links hold the lead and one block more: the ring is full a block after the lead.
	CHECK(player.graph.prefetch(player.transportAt(player.head, g_block)));
	CHECK(player.graph.prefetchLead() == static_cast<int64_t>(g_block * (g_blocks + 1)));
	CHECK(!(player.graph.prefetch(player.transportAt(player.head + g_block, g_block))));

	player.graph.flushPrefetch();
	CHECK(player.graph.prefetchLead() == 0);

	// Playback jumps to a position whose first frames have no note-on (the next is at 1040): the links fill again from
	// there, and the note-ons queued for the old position (80, 120, 160) are gone, or they would sound at offset 0.
	Player jumped(positional({g_block, g_blocks}), 3);
	jumped.play(32, 64);
	REQUIRE(jumped.graph.prefetchLead() > 0);
	jumped.graph.flushPrefetch();
	jumped.head = jumped.played = 1010;
	jumped.out.clear();
	jumped.outRight.clear();
	jumped.play(32, 256);

	Player reference(positional({}), 3);
	reference.head = reference.played = 1010;
	reference.play(32, 256);
	REQUIRE(reference.out.size() == 256);
	CHECK(jumped.out == reference.out);
	CHECK(jumped.outRight == reference.outRight);
	CHECK(jumped.graph.prefetchDropouts() == 0);
}

TEST_CASE("prefetch blocks longer than the device's run whole, and the lead covers a device block", "[unit]")
{
	Player reference(project({}, false), 7);
	reference.play(32, 1024);

	// A prefetch block of 64 frames in a graph that the device runs in blocks of 32 at most.
	for (const uint32_t block : {8u, 32u})
	{
		CAPTURE(block);
		Player prefetched(project({g_block, g_blocks}, false), 7, 32);
		CHECK(prefetched.graph.prefetchBlock() == g_block);
		CHECK(prefetched.graph.prefetchLatency() == PrefetchDesc{g_block, g_blocks}.latency());
		prefetched.play(block, 1024);
		CHECK(prefetched.out == reference.out);
		CHECK(prefetched.outRight == reference.outRight);
		CHECK(prefetched.graph.prefetchDropouts() == 0);
	}

	// A setup whose latency is below the device's block gets blocks until it covers it.
	const PrefetchDesc setup = GENERATE(PrefetchDesc{64, 1}, PrefetchDesc{50, 1}, PrefetchDesc{10, 2});
	CAPTURE(setup.block, setup.blocks);
	REQUIRE(setup.latency() < g_maxFrames);
	Player covered(project(setup, false), 7);
	CHECK(covered.graph.prefetchBlock() == setup.block);
	CHECK(covered.graph.prefetchLatency() >= g_maxFrames);
	CHECK(covered.graph.prefetchLatency() < g_maxFrames + setup.block);
	covered.play(g_maxFrames, 1024);
	CHECK(covered.out == reference.out);
	CHECK(covered.outRight == reference.outRight);
	CHECK(covered.graph.prefetchDropouts() == 0);
}
