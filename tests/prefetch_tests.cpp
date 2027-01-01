// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/graph/graph.h"
#include "platform/rt/realtime.h"
#include "platform/rt/spscqueue.h"
#include "platform/rt/workerpool.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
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

	// Byte i of the system exclusive message that starts at a position: 0xF0, bytes that depend on the position, 0xF7.
	uint8_t sysexByte(int64_t position, uint32_t size, uint32_t i)
	{
		if (i == 0)
			return 0xF0;
		return i + 1 == size ? 0xF7 : static_cast<uint8_t>((position + (int64_t{i} * 7)) % 128);
	}

	bool isSysexOf(const ProcessEvent& event, int64_t position, uint32_t size)
	{
		if (event.type != ProcessEvent::Type::SysEx || event.data == nullptr || event.size != size)
			return false;
		for (uint32_t i = 0; i < size; ++i)
			if (event.data[i] != sysexByte(position, size, i))
				return false;
		return true;
	}

	// Sends a system exclusive message of 2 to 98 bytes every 24 samples of the transport's position. The bytes are in
	// a buffer that the next block overwrites, as ProcessEvent::data allows.
	class SysexClock : public Processor
	{
	public:
		static constexpr int64_t g_every = 24;

		static uint32_t sizeAt(int64_t position) { return 2 + static_cast<uint32_t>((position / g_every) * 5 % 97); }

		void process(const ProcessContext& context) noexcept override
		{
			m_bytes.fill(0);
			size_t used = 0;
			for (size_t s = 0; s < context.transport.segmentCount; ++s)
			{
				const TransportSegment& segment = context.transport.segments[s];
				for (uint32_t i = 0; i < segment.frames; ++i)
				{
					const int64_t position = segment.position + i;
					const uint32_t size = sizeAt(position);
					if (position % g_every != 0 || used + size > m_bytes.size())
						continue;
					ProcessEvent event;
					event.offset = segment.offset + i;
					event.type = ProcessEvent::Type::SysEx;
					event.data = m_bytes.data() + used;
					event.size = size;
					for (uint32_t b = 0; b < size; ++b)
						m_bytes[used++] = sysexByte(position, size, b);
					context.eventsOut.add(event);
				}
			}
		}

	private:
		std::array<uint8_t, 4096> m_bytes{};
	};

	// At the offset of every system exclusive message a number made of all its bytes, silence elsewhere.
	class SysexHash : public Processor
	{
	public:
		void process(const ProcessContext& context) noexcept override
		{
			for (int c = 0; c < context.channels; ++c)
				std::fill_n(context.audio[c], context.frames, 0.0f);
			for (const ProcessEvent& event : context.eventsIn)
			{
				if (event.type != ProcessEvent::Type::SysEx)
					continue;
				uint32_t hash = event.size;
				for (uint32_t i = 0; i < event.size; ++i)
					hash = ((hash * 31) + event.data[i]) % 65521;
				for (int c = 0; c < context.channels; ++c)
					context.audio[c][event.offset] += static_cast<float>(hash + 1);
			}
		}
	};

	// Messages of the given sizes, then a note-on, at the start of every block whose position is a multiple of every.
	class SysexBurst : public Processor
	{
	public:
		SysexBurst(const std::vector<uint32_t>& sizes, int64_t every) : m_every(every)
		{
			m_messages.reserve(sizes.size());
			for (const uint32_t size : sizes)
			{
				std::vector<uint8_t>& bytes = m_messages.emplace_back(size);
				for (uint32_t i = 0; i < size; ++i)
					bytes[i] = sysexByte(size, size, i);
			}
		}

		void process(const ProcessContext& context) noexcept override
		{
			if (context.transport.position % m_every != 0)
				return;
			for (const std::vector<uint8_t>& message : m_messages)
			{
				ProcessEvent event;
				event.type = ProcessEvent::Type::SysEx;
				event.data = message.data();
				event.size = static_cast<uint32_t>(message.size());
				context.eventsOut.add(event);
			}
			if (withoutData)
			{
				ProcessEvent event;
				event.type = ProcessEvent::Type::SysEx;
				event.size = 5;
				context.eventsOut.add(event);
			}
			ProcessEvent note;
			note.type = ProcessEvent::Type::NoteOn;
			context.eventsOut.add(note);
		}

		bool withoutData = false; // also sends a message of 5 bytes that has no data, before the note

	private:
		int64_t m_every;
		std::vector<std::vector<uint8_t>> m_messages;
	};

	// Counts what SysexBurst sent, and keeps the messages of its last block with their pointers.
	class SysexKeeper : public Processor
	{
	public:
		void process(const ProcessContext& context) noexcept override
		{
			kept = 0;
			for (const ProcessEvent& event : context.eventsIn)
			{
				if (event.type == ProcessEvent::Type::NoteOn)
					++notes;
				if (event.type != ProcessEvent::Type::SysEx)
					continue;
				++messages;
				if (!isSysexOf(event, event.size, event.size))
					++damaged;
				if (kept < events.size())
					events[kept++] = event;
			}
		}

		std::array<ProcessEvent, 16> events;
		size_t kept = 0;
		size_t messages = 0;
		size_t damaged = 0;
		size_t notes = 0;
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

	// System exclusive messages that cross from two prefetched nodes to live ones.
	//   0 messages (prefetched, no audio) =events=> 1 channel (prefetched), 2 hash (live) -> 4
	//   1 channel (prefetched, no audio) =events=> 3 hash (live) -> 4
	GraphDesc sysex(PrefetchDesc prefetch)
	{
		GraphDesc graph;
		graph.nodes = {node(NodeKind::Builtin, 0, std::make_shared<SysexClock>(), false),
			node(NodeKind::Channel, 0, nullptr, false), node(NodeKind::Builtin, 2, std::make_shared<SysexHash>()),
			node(NodeKind::Builtin, 2, std::make_shared<SysexHash>()), node(NodeKind::OutputBus, 2)};
		graph.audio = {{2, 4}, {3, 4}};
		graph.events = {{0, 1}, {0, 2}, {1, 3}};
		graph.prefetch = prefetch;
		return graph;
	}

	// source (prefetched) =events=> keeper (live)
	GraphDesc oneLink(std::shared_ptr<Processor> source, std::shared_ptr<Processor> keeper)
	{
		GraphDesc graph;
		graph.nodes = {
			node(NodeKind::Builtin, 0, std::move(source), false), node(NodeKind::Builtin, 2, std::move(keeper))};
		graph.events = {{0, 1}};
		graph.prefetch = {g_block, g_blocks};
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

		// Queues the next prefetch block, as the prefetch thread will. False, queuing nothing, if the links are full.
		bool prefetchOne()
		{
			const TransportBlock transport = transportAt(head, graph.prefetchBlock());
			const gnubase::rt::ScopedRealtimeContext realtime;
			if (!graph.prefetch(transport))
				return false;
			head += graph.prefetchBlock();
			return true;
		}

		void flush() const
		{
			const gnubase::rt::ScopedRealtimeContext realtime;
			graph.flushPrefetch();
		}

		void fill()
		{
			while (graph.prefetching() && graph.prefetchLead() < static_cast<int64_t>(graph.prefetchLatency()))
				if (!prefetchOne())
					break;
		}

		void play(uint32_t block, uint32_t total, bool filled = true)
		{
			if (filled)
				fill();
			for (uint32_t done = 0; done < total; done += block)
			{
				const TransportBlock transport = transportAt(played, block);
				{
					const gnubase::rt::ScopedRealtimeContext realtime;
					graph.process(block, transport, pool);
				}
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
		gnubase::rt::WorkerPool* pool = nullptr; // the workers that help, if any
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
		{
			const gnubase::rt::ScopedRealtimeContext realtime;
			prefetched.graph.process(64, transport, &pool);
		}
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
		bool queued = false;
		{
			const gnubase::rt::ScopedRealtimeContext realtime;
			queued = graph.prefetch(transport);
		}
		REQUIRE(queued);
	}
	const TransportSegment segment = {0, deviceBlock, 0, false};
	TransportBlock transport;
	transport.playing = true;
	transport.position = 0;
	transport.segments = &segment;
	transport.segmentCount = 1;
	{
		const gnubase::rt::ScopedRealtimeContext realtime;
		graph.process(deviceBlock, transport);
	}
	CHECK(recorder->received == 1024);
	CHECK(recorder->noteOffs == 1);
}

TEST_CASE("prefetch stops when the links are full, and flushing starts them at what plays next", "[unit]")
{
	Player player(project({g_block, g_blocks}, false), 7);
	player.fill();
	// The links hold the lead and one block more: the ring is full a block after the lead.
	CHECK(player.prefetchOne());
	CHECK(player.graph.prefetchLead() == static_cast<int64_t>(g_block * (g_blocks + 1)));
	CHECK(!player.prefetchOne());

	player.flush();
	CHECK(player.graph.prefetchLead() == 0);

	// Playback jumps to a position whose first frames have no note-on (the next is at 1040): the links fill again from
	// there, and the note-ons queued for the old position (80, 120, 160) are gone, or they would sound at offset 0.
	Player jumped(positional({g_block, g_blocks}), 3);
	jumped.play(32, 64);
	REQUIRE(jumped.graph.prefetchLead() > 0);
	jumped.flush();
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

TEST_CASE("system exclusive messages cross a link at their sample positions with their bytes", "[unit]")
{
	constexpr uint32_t total = 128 * 17 * 3; // whole blocks of every size below
	Player reference(sysex({}), 4);
	reference.play(32, total);
	CHECK(std::count_if(reference.out.begin(), reference.out.end(), [](float sample) { return sample != 0.0f; }) ==
		total / SysexClock::g_every);

	const uint32_t block = GENERATE(1u, 17u, 32u, 64u, 128u);
	const size_t workers = GENERATE(size_t{0}, size_t{1}, size_t{3});
	CAPTURE(block, workers);
	gnubase::rt::WorkerPool pool(workers);
	Player prefetched(sysex({g_block, g_blocks}), 4);
	REQUIRE(prefetched.graph.prefetched(1));
	REQUIRE(!prefetched.graph.prefetched(2));
	prefetched.pool = workers > 0 ? &pool : nullptr;
	prefetched.play(block, total);
	CHECK(prefetched.out == reference.out);
	CHECK(prefetched.outRight == reference.outRight);
	CHECK(prefetched.graph.prefetchDropouts() == 0);
}

TEST_CASE("a graph compiled anew, or a flushed one, plays only its own system exclusive messages", "[unit]")
{
	Player reference(sysex({}), 4);
	reference.head = reference.played = 1010;
	reference.play(32, 512);

	// Playback jumps to 1010 with messages for the old position in the links.
	Player jumped(sysex({g_block, g_blocks}), 4);
	jumped.play(32, 96);
	REQUIRE(jumped.graph.prefetchLead() > SysexClock::g_every);
	jumped.flush();
	jumped.head = jumped.played = 1010;
	jumped.out.clear();
	jumped.play(32, 512);
	CHECK(jumped.out == reference.out);

	// The next graph of the same nodes has links of its own, empty at first, and needs nothing of the old graph's.
	const GraphDesc desc = sysex({g_block, g_blocks});
	auto old = std::make_unique<Player>(desc, 4);
	old->play(32, 96);
	Player compiled(desc, 4);
	CHECK(compiled.graph.prefetchLead() == 0);
	old.reset();
	compiled.head = compiled.played = 1010;
	compiled.play(32, 512);
	CHECK(compiled.out == reference.out);
}

TEST_CASE("a message's bytes stay as they are for the whole block that plays it, while the link fills", "[unit]")
{
	// All the bytes a link has room for per block, which all arrive, and then more than that: the link must lose
	// messages rather than overwrite bytes that play.
	const bool fits = GENERATE(true, false);
	CAPTURE(fits);
	const auto keeper = std::make_shared<SysexKeeper>();
	const std::vector<uint32_t> sizes =
		fits ? std::vector<uint32_t>{40000, 25000, 536} : std::vector<uint32_t>{60000, 50000, 41000};
	Player player(oneLink(std::make_shared<SysexBurst>(sizes, g_block), keeper), 1);
	player.fill();
	for (int block = 0; block < 40; ++block)
	{
		CAPTURE(block);
		player.play(g_maxFrames, g_maxFrames, false);
		// The link takes blocks until it is full, without a byte that the last block's events point at.
		while (player.prefetchOne())
		{
		}
		for (size_t i = 0; i < keeper->kept; ++i)
			CHECK(isSysexOf(keeper->events[i], keeper->events[i].size, keeper->events[i].size));
	}
	CHECK(keeper->damaged == 0);
	const size_t sent = sizes.size() * 2 * 40;
	CHECK((keeper->messages == sent) == fits);
	CHECK(keeper->messages > sent / 4);
	CHECK((player.graph.prefetchLostEvents() == 0) == fits);
	CHECK(player.graph.prefetchDropouts() == 0);
}

TEST_CASE("a message longer than a link takes is lost and counted, and what follows it arrives", "[unit]")
{
	const auto keeper = std::make_shared<SysexKeeper>();
	const auto longest = static_cast<uint32_t>(g_maxLinkedSysex);
	const std::vector<uint32_t> sizes = {longest + 1, longest};
	const auto burst = std::make_shared<SysexBurst>(sizes, 1 << 20);
	burst->withoutData = true; // and a message without data, which crosses as an empty one
	Player player(oneLink(burst, keeper), 1);
	player.play(g_maxFrames, 1024);
	CHECK(player.graph.prefetchLostEvents() == 1);
	CHECK(keeper->messages == 2);
	CHECK(keeper->damaged == 0);
	CHECK(keeper->events[0].size == longest);
	CHECK(keeper->events[1].size == 0);
	CHECK(keeper->notes == 1);
}

TEST_CASE("a link without room for a message's bytes counts it, and takes messages again once it has played", "[unit]")
{
	const auto keeper = std::make_shared<SysexKeeper>();
	// The link has room for the longest message in each of the three blocks it holds and the two a device block plays:
	// six of them at once are one too many.
	const std::vector<uint32_t> sizes(6, static_cast<uint32_t>(g_maxLinkedSysex));
	Player player(oneLink(std::make_shared<SysexBurst>(sizes, 1024), keeper), 1);
	player.play(g_maxFrames, 1024);
	CHECK(player.graph.prefetchLostEvents() == 2); // one at 0, and one at 1024, which is prefetched already
	CHECK(keeper->messages == 5);
	CHECK(keeper->notes == 1);
	player.play(g_maxFrames, 1024);
	CHECK(keeper->messages == 10);
	CHECK(keeper->notes == 2);
	CHECK(keeper->damaged == 0);
}

TEST_CASE("flushing gives a link back the room of the messages it drops", "[unit]")
{
	const auto keeper = std::make_shared<SysexKeeper>();
	const std::vector<uint32_t> sizes = {static_cast<uint32_t>(g_maxLinkedSysex)};
	Player player(oneLink(std::make_shared<SysexBurst>(sizes, g_block), keeper), 1);
	for (int jump = 0; jump < 10; ++jump)
	{
		// Once with played bytes in the ring, once with none.
		if (jump % 2 == 0)
			player.play(g_maxFrames, g_maxFrames);
		while (player.prefetchOne())
		{
		}
		player.flush();
		player.played = player.head;
	}
	CHECK(player.graph.prefetchLostEvents() == 0);
	const size_t before = keeper->messages;
	player.play(g_maxFrames, g_maxFrames);
	CHECK(keeper->messages == before + 2);
	CHECK(keeper->damaged == 0);
}

TEST_CASE("events that find a link full after dropouts are counted, and the rest play late", "[unit]")
{
	const auto keeper = std::make_shared<SysexKeeper>();
	// With the note, a whole buffer of events, and long enough for the link's ring to take five such blocks.
	constexpr uint32_t size = 64;
	const std::vector<uint32_t> sizes(g_maxEventsPerBlock - 1, size);
	Player player(oneLink(std::make_shared<SysexBurst>(sizes, g_block), keeper), 1);
	player.play(g_maxFrames, 256, false);
	REQUIRE(player.graph.prefetchLead() == -256);
	// The link catches up four blocks and holds three more, with room for the events of three.
	int blocks = 0;
	while (player.prefetchOne())
		++blocks;
	CHECK(blocks == 7);
	CHECK(player.graph.prefetchLostEvents() == 4 * g_maxEventsPerBlock);
	CHECK(keeper->messages == 0);

	// The three blocks' events play late, at the start of the next block, which takes a node's buffer of them.
	player.play(g_maxFrames, g_maxFrames, false);
	CHECK(keeper->messages == sizes.size());
	CHECK(keeper->notes == 1);
	REQUIRE(keeper->kept == keeper->events.size());
	for (const ProcessEvent& event : keeper->events)
	{
		CHECK(event.offset == 0);
		CHECK(isSysexOf(event, size, size));
	}

	// Their room is free again: the link takes block after block, more than its ring holds at once, and loses nothing
	// more. The first of them plays the last block that found the link full.
	constexpr size_t after = 8;
	player.play(g_block, after * g_block);
	CHECK(keeper->messages == after * sizes.size()); // the late ones and all but that first block's
	CHECK(keeper->notes == after);
	CHECK(keeper->damaged == 0);
	CHECK(player.graph.prefetchLostEvents() == 4 * g_maxEventsPerBlock);
	CHECK(player.graph.prefetchDropouts() == 2);
}

TEST_CASE("the ring of message bytes keeps each message whole and takes exactly its capacity", "[unit]")
{
	constexpr size_t capacity = 100;
	const std::vector<uint8_t> bytes(capacity, 0x55);
	std::array<uint8_t, 60> message{};
	for (size_t i = 0; i < message.size(); ++i)
		message[i] = static_cast<uint8_t>(i);
	// Wherever the ring stands, it takes the longest message and then the bytes up to its capacity, no more.
	for (size_t start = 0; start < capacity; ++start)
	{
		CAPTURE(start);
		SysexRing ring(capacity, message.size());
		REQUIRE(ring.write(bytes.data(), start / 2) != nullptr);
		REQUIRE(ring.write(bytes.data(), start - (start / 2)) != nullptr);
		ring.release(ring.written());
		CHECK(ring.write(bytes.data(), message.size() + 1) == nullptr);
		CHECK(ring.written() == start);

		const uint8_t* const first = ring.write(message.data(), message.size());
		REQUIRE(first != nullptr);
		const uint64_t end = ring.written();
		CHECK(ring.write(bytes.data(), 41) == nullptr);
		REQUIRE(ring.write(bytes.data(), 40) != nullptr);
		CHECK(ring.write(bytes.data(), 1) == nullptr);
		CHECK(ring.write(nullptr, 0) != nullptr); // an empty message needs no room
		CHECK(std::equal(message.begin(), message.end(), first));
		ring.release(end);
		CHECK(ring.write(bytes.data(), 60) != nullptr);
		CHECK(ring.write(bytes.data(), 1) == nullptr);
	}
}

TEST_CASE("message bytes cross from one thread to another whole", "[unit]")
{
	struct Message
	{
		const uint8_t* data = nullptr;
		uint32_t size = 0;
		uint64_t end = 0;
	};
	constexpr int64_t count = 20000;
	const auto sizeOf = [](int64_t n) { return static_cast<uint32_t>(2 + (n * 13 % 63)); };
	SysexRing ring(256, 64);
	gnubase::rt::SpscQueue<Message> queue(32);
	std::thread writer(
		[&ring, &queue, sizeOf]
		{
			std::array<uint8_t, 64> bytes{};
			for (int64_t n = 0; n < count; ++n)
			{
				Message message;
				message.size = sizeOf(n);
				for (uint32_t i = 0; i < message.size; ++i)
					bytes[i] = sysexByte(n, message.size, i);
				while (message.data == nullptr)
				{
					message.data = ring.write(bytes.data(), message.size);
					if (message.data == nullptr)
						std::this_thread::yield();
				}
				message.end = ring.written();
				while (!queue.tryPush(message))
					std::this_thread::yield();
			}
		});
	int64_t damaged = 0;
	for (int64_t n = 0; n < count; ++n)
	{
		Message message;
		while (!queue.tryPop(message))
			std::this_thread::yield();
		ProcessEvent event;
		event.type = ProcessEvent::Type::SysEx;
		event.data = message.data;
		event.size = message.size;
		if (!isSysexOf(event, n, sizeOf(n)))
			++damaged;
		ring.release(message.end);
	}
	writer.join();
	CHECK(damaged == 0);
}
