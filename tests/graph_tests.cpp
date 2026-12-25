// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/automation.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/graph/graph.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using namespace gnubase::engine::graph;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;

namespace
{
	constexpr double g_sampleRate = 48000.0;
	constexpr uint32_t g_maxFrames = 64;

	// Writes the same value to every sample of every channel.
	class Constant : public Processor
	{
	public:
		explicit Constant(float value) : m_value(value) {}

		void process(const ProcessContext& context) noexcept override
		{
			for (int c = 0; c < context.channels; ++c)
				for (uint32_t i = 0; i < context.frames; ++i)
					context.audio[c][i] = m_value;
		}

	private:
		float m_value;
	};

	// Writes a 1 at the offset of every note-on and leaves the rest silent.
	class ImpulseOnNote : public Processor
	{
	public:
		void process(const ProcessContext& context) noexcept override
		{
			for (int c = 0; c < context.channels; ++c)
				std::memset(context.audio[c], 0, context.frames * sizeof(float));
			for (const ProcessEvent& event : context.eventsIn)
				if (event.type == ProcessEvent::Type::NoteOn)
					for (int c = 0; c < context.channels; ++c)
						context.audio[c][event.offset] = 1.0f;
		}
	};

	// Multiplies its input by parameter 0, which parameter events change from their offset on.
	class Gain : public Processor
	{
	public:
		void process(const ProcessContext& context) noexcept override
		{
			size_t next = 0;
			for (uint32_t i = 0; i < context.frames; ++i)
			{
				for (; next < context.eventsIn.size() && context.eventsIn[next].offset <= i; ++next)
				{
					const ProcessEvent& event = context.eventsIn[next];
					if (event.type == ProcessEvent::Type::Parameter && event.parameter == 0)
						m_gain = static_cast<float>(event.parameterValue);
				}
				for (int c = 0; c < context.channels; ++c)
					context.audio[c][i] *= m_gain;
			}
		}

	private:
		float m_gain = 1.0f;
	};

	// Counts up by one per sample, continuing where the last block stopped.
	class Ramp : public Processor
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

		int prepared = 0;

	protected:
		void prepare(double /*sampleRate*/, uint32_t /*maxFrames*/) override { ++prepared; }

	private:
		float m_next = 0.0f;
	};

	// Delays its input by the latency it reports, so the graph's compensation can align it with other paths.
	class Delayed : public Processor
	{
	public:
		explicit Delayed(uint32_t latency) : m_latency(latency) {}

		void process(const ProcessContext& context) noexcept override
		{
			if (m_latency == 0)
				return;
			for (uint32_t i = 0; i < context.frames; ++i)
			{
				for (int c = 0; c < context.channels && c < 2; ++c)
				{
					std::vector<float>& line = m_lines[static_cast<size_t>(c)];
					const float in = context.audio[c][i];
					context.audio[c][i] = line[m_position];
					line[m_position] = in;
				}
				m_position = m_position + 1 == m_latency ? 0 : m_position + 1;
			}
		}

		uint32_t latency() const override { return m_latency; }

	protected:
		void prepare(double /*sampleRate*/, uint32_t /*maxFrames*/) override
		{
			for (std::vector<float>& line : m_lines)
				line.assign(m_latency, 0.0f);
			m_position = 0;
		}

	private:
		uint32_t m_latency;
		uint32_t m_position = 0;
		std::vector<float> m_lines[2];
	};

	// Reports a latency without sounding, so it only shifts the graph's compensation.
	class Latent : public Processor
	{
	public:
		explicit Latent(uint32_t latency) : m_latency(latency) {}

		void process(const ProcessContext& context) noexcept override
		{
			for (int c = 0; c < context.channels; ++c)
				std::memset(context.audio[c], 0, context.frames * sizeof(float));
		}

		uint32_t latency() const override { return m_latency; }

	private:
		uint32_t m_latency;
	};

	ProcessEvent noteOn(uint32_t offset, uint8_t pitch = 60)
	{
		ProcessEvent event;
		event.offset = offset;
		event.type = ProcessEvent::Type::NoteOn;
		event.key = pitch;
		event.velocity = 0xffff;
		return event;
	}

	ProcessEvent parameter(uint32_t offset, uint32_t id, double value)
	{
		ProcessEvent event;
		event.offset = offset;
		event.type = ProcessEvent::Type::Parameter;
		event.parameter = id;
		event.parameterValue = value;
		return event;
	}

	// A node with mono, stereo or no audio channels.
	NodeDesc node(NodeKind kind, int channels, std::shared_ptr<Processor> processor = nullptr, ObjectId object = 0)
	{
		return {kind, object, defaultFormat(channels), std::move(processor)};
	}

	// An output bus that plays on the device, as describe marks it.
	NodeDesc deviceBus(int channels, std::shared_ptr<Processor> processor = nullptr)
	{
		NodeDesc bus = node(NodeKind::OutputBus, channels, std::move(processor));
		bus.toDevice = true;
		return bus;
	}

	// Writes the node's first side-chain input to its output, so a test can see what the graph delivered.
	class SideChainOutput : public Processor
	{
	public:
		void process(const ProcessContext& context) noexcept override
		{
			const AudioBus& bus = context.sideChain[0];
			for (int c = 0; c < context.channels; ++c)
				for (uint32_t i = 0; i < context.frames; ++i)
				{
					const int source = bus.channels == 1 ? 0 : c;
					context.audio[c][i] = bus.audio != nullptr && source < bus.channels ? bus.audio[source][i] : 0.0f;
				}
		}
	};

	std::vector<float> channel(const CompiledGraph& graph, int node, int index, uint32_t frames)
	{
		const float* samples = graph.audio(node)[index];
		return {samples, samples + frames};
	}
}

TEST_CASE("every node is processed after the nodes it receives from, whatever the connection order", "[unit]")
{
	GraphDesc graph;
	for (int i = 0; i < 5; ++i)
		graph.nodes.push_back(node(NodeKind::Channel, 2));
	// 3 -> 1 -> 0, 4 -> 0, and 2 feeds events to 3.
	graph.audio = {{1, 0}, {4, 0}, {3, 1}};
	graph.events = {{2, 3}};
	CHECK(processingOrder(graph) == std::vector<int>{2, 3, 1, 4, 0});

	std::swap(graph.audio[0], graph.audio[2]);
	CHECK(processingOrder(graph) == std::vector<int>{2, 3, 1, 4, 0});
}

TEST_CASE("a processing graph with a cycle is rejected", "[unit]")
{
	GraphDesc graph;
	for (int i = 0; i < 3; ++i)
		graph.nodes.push_back(node(NodeKind::Channel, 2));
	graph.audio = {{0, 1}, {1, 2}};
	graph.events = {{2, 0}};
	CHECK_THROWS_WITH(processingOrder(graph), ContainsSubstring("cycle"));

	graph.events = {{0, 7}};
	CHECK_THROWS_WITH(processingOrder(graph), ContainsSubstring("no node 7"));
}

TEST_CASE("a side-chain connection orders its source before its node and counts in the cycle check", "[unit]")
{
	GraphDesc graph;
	for (int i = 0; i < 3; ++i)
		graph.nodes.push_back(node(NodeKind::Channel, 2));
	// Node 0 feeds node 2's first side-chain input, and node 2 feeds node 1.
	graph.audio = {{0, 2, 0}, {2, 1}};
	CHECK(processingOrder(graph) == std::vector<int>{0, 2, 1});

	// A side-chain from a node to itself closes a cycle, as any other connection does.
	graph.audio.push_back({2, 2, 0});
	CHECK_THROWS_WITH(processingOrder(graph), ContainsSubstring("cycle"));
}

TEST_CASE("each node gets its own side-chain bus", "[unit]")
{
	// Two nodes, each with a side-chain source of its own: node 0's audio and node 1's. If they shared a bus, the
	// output would carry one source twice.
	GraphDesc graph;
	graph.nodes = {node(NodeKind::InputBus, 1), node(NodeKind::InputBus, 1),
		node(NodeKind::Builtin, 1, std::make_shared<SideChainOutput>()),
		node(NodeKind::Builtin, 1, std::make_shared<SideChainOutput>()), node(NodeKind::OutputBus, 1)};
	graph.audio = {{0, 2, 0}, {1, 3, 0}, {2, 4}, {3, 4}};
	const CompiledGraph compiled(graph, g_sampleRate, g_maxFrames);
	for (uint32_t i = 0; i < g_maxFrames; ++i)
	{
		compiled.audio(0)[0][i] = 1.0f;
		compiled.audio(1)[0][i] = 2.0f;
	}
	compiled.process(g_maxFrames);
	CHECK(channel(compiled, 4, 0, g_maxFrames) == std::vector<float>(g_maxFrames, 3.0f));
}

TEST_CASE("a node sums its inputs in a fixed order, so the output is bit-identical", "[unit]")
{
	// In float, (1e8 + 1) - 1e8 is 0 but (1e8 - 1e8) + 1 is 1: the order of the sum shows in the result.
	GraphDesc graph;
	graph.nodes.push_back(node(NodeKind::Builtin, 1, std::make_shared<Constant>(1e8f)));
	graph.nodes.push_back(node(NodeKind::Builtin, 1, std::make_shared<Constant>(1.0f)));
	graph.nodes.push_back(node(NodeKind::Builtin, 1, std::make_shared<Constant>(-1e8f)));
	graph.nodes.push_back(node(NodeKind::OutputBus, 1));
	graph.audio = {{2, 3}, {0, 3}, {1, 3}};

	const CompiledGraph first(graph, g_sampleRate, g_maxFrames);
	first.process(g_maxFrames);
	CHECK(channel(first, 3, 0, g_maxFrames) == std::vector<float>(g_maxFrames, 0.0f)); // 1e8 + 1 - 1e8

	graph.audio = {{1, 3}, {2, 3}, {0, 3}};
	const CompiledGraph second(graph, g_sampleRate, g_maxFrames);
	second.process(g_maxFrames);
	CHECK(channel(second, 3, 0, g_maxFrames) == channel(first, 3, 0, g_maxFrames));
}

TEST_CASE("inputs are converted to a node's format: mono reaches L and R at -3 dB, stereo maps one to one", "[unit]")
{
	GraphDesc graph;
	graph.nodes.push_back(node(NodeKind::InputBus, 1));
	graph.nodes.push_back(node(NodeKind::InputBus, 2));
	graph.nodes.push_back(node(NodeKind::OutputBus, 2));
	graph.nodes.push_back(node(NodeKind::OutputBus, 1));
	graph.audio = {{0, 2}, {1, 2}, {1, 3}};
	const CompiledGraph compiled(graph, g_sampleRate, g_maxFrames);

	constexpr uint32_t frames = 8;
	for (uint32_t i = 0; i < frames; ++i)
	{
		compiled.audio(0)[0][i] = 1.0f;
		compiled.audio(1)[0][i] = 10.0f;
		compiled.audio(1)[1][i] = 20.0f;
	}
	compiled.process(frames);
	const auto center = static_cast<float>(std::pow(10.0, -3.0 / 20.0));
	CHECK(channel(compiled, 2, 0, frames) == std::vector<float>(frames, 10.0f + center));
	CHECK(channel(compiled, 2, 1, frames) == std::vector<float>(frames, 20.0f + center));
	// Stereo to mono: L and R at -3.01 dB each.
	CHECK(channel(compiled, 3, 0, 1)[0] == Approx(30.0 * std::sqrt(0.5)).epsilon(1e-6));
}

TEST_CASE("note events reach a processor at their sample offsets", "[unit]")
{
	GraphDesc graph;
	graph.nodes.push_back(node(NodeKind::Builtin, 2, std::make_shared<ImpulseOnNote>()));
	const CompiledGraph compiled(graph, g_sampleRate, g_maxFrames);

	// Added out of order: the buffer sorts them by offset.
	for (const uint32_t offset : {63u, 0u, 17u})
		REQUIRE(compiled.events(0).add(noteOn(offset)));
	compiled.process(g_maxFrames);

	std::vector<float> expected(g_maxFrames, 0.0f);
	expected[0] = expected[17] = expected[63] = 1.0f;
	CHECK(channel(compiled, 0, 0, g_maxFrames) == expected);
	CHECK(channel(compiled, 0, 1, g_maxFrames) == expected);

	// Events are used up by the block they were added for.
	compiled.process(g_maxFrames);
	CHECK(channel(compiled, 0, 0, g_maxFrames) == std::vector<float>(g_maxFrames, 0.0f));
}

TEST_CASE("event connections carry MIDI from a MIDI channel to an instrument", "[unit]")
{
	GraphDesc graph;
	graph.nodes.push_back(node(NodeKind::Channel, 0)); // MIDI track: no audio channels
	graph.nodes.push_back(node(NodeKind::PluginSlot, 2, std::make_shared<ImpulseOnNote>()));
	graph.nodes.push_back(node(NodeKind::OutputBus, 2));
	graph.events = {{0, 1}};
	graph.audio = {{1, 2}};
	const CompiledGraph compiled(graph, g_sampleRate, g_maxFrames);

	REQUIRE(compiled.events(0).add(noteOn(5)));
	REQUIRE(compiled.events(0).add(noteOn(40, 64)));
	compiled.process(g_maxFrames);

	std::vector<float> expected(g_maxFrames, 0.0f);
	expected[5] = expected[40] = 1.0f;
	CHECK(channel(compiled, 2, 0, g_maxFrames) == expected);
}

TEST_CASE("parameter events change a processor's parameter from their sample offset on", "[unit]")
{
	GraphDesc graph;
	graph.nodes.push_back(node(NodeKind::InputBus, 1));
	graph.nodes.push_back(node(NodeKind::Builtin, 1, std::make_shared<Gain>()));
	graph.audio = {{0, 1}};
	const CompiledGraph compiled(graph, g_sampleRate, g_maxFrames);

	constexpr uint32_t frames = 16;
	for (uint32_t i = 0; i < frames; ++i)
		compiled.audio(0)[0][i] = 1.0f;
	REQUIRE(compiled.events(1).add(parameter(10, 0, 0.5)));
	compiled.process(frames);

	std::vector<float> expected(frames, 1.0f);
	for (uint32_t i = 10; i < frames; ++i)
		expected[i] = 0.5f;
	CHECK(channel(compiled, 1, 0, frames) == expected);
}

TEST_CASE("an event buffer keeps events in offset order and drops what doesn't fit", "[unit]")
{
	EventBuffer events(3);
	CHECK(events.add(noteOn(8, 1)));
	CHECK(events.add(noteOn(2, 2)));
	CHECK(events.add(noteOn(8, 3))); // same offset: after the earlier one
	CHECK_FALSE(events.add(noteOn(0, 4)));

	REQUIRE(events.size() == 3);
	CHECK(events[0].key == 2);
	CHECK(events[1].key == 1);
	CHECK(events[2].key == 3);
	events.clear();
	CHECK(events.empty());
	CHECK(events.capacity() == 3);
}

namespace
{
	ProcessEvent event(uint32_t offset, ProcessEvent::Type type, uint8_t key)
	{
		ProcessEvent result;
		result.offset = offset;
		result.type = type;
		result.key = key;
		return result;
	}

	std::vector<int> keys(const EventBuffer& events)
	{
		std::vector<int> result;
		for (const ProcessEvent& e : events)
			result.push_back(e.key);
		return result;
	}
}

TEST_CASE("at one offset an event buffer puts note-offs first, then other events, then note-ons", "[unit]")
{
	// Whichever source adds its events first, e.g. a MIDI track whose note starts where the instrument track's own
	// note of the same pitch ends: the note-off must not end the new note. Here every event comes from a source of
	// its own.
	using Type = ProcessEvent::Type;
	EventBuffer events(8);
	for (const ProcessEvent& e : {event(4, Type::NoteOn, 1), event(4, Type::Controller, 2), event(4, Type::NoteOff, 3),
			 event(2, Type::NoteOn, 4), event(4, Type::NoteOff, 5), event(4, Type::Parameter, 6),
			 event(4, Type::NoteOn, 7), event(6, Type::NoteOff, 8)})
	{
		events.nextSource();
		CHECK(events.add(e));
	}
	CHECK(keys(events) == std::vector<int>{4, 3, 5, 2, 6, 1, 7, 8});
}

TEST_CASE("an event buffer keeps the order of one source's events at one offset", "[unit]")
{
	// A note of no length, a note-on followed by pressure on it, from live MIDI input or a plugin. Another source's
	// note-off still goes before the note-ons.
	using Type = ProcessEvent::Type;
	EventBuffer events(8);
	for (const ProcessEvent& e : {event(4, Type::NoteOn, 1), event(4, Type::NoteOff, 1), event(4, Type::NoteOn, 2),
			 event(4, Type::PolyPressure, 2), event(6, Type::NoteOn, 3), event(6, Type::NoteOff, 3)})
		CHECK(events.add(e));
	events.nextSource();
	CHECK(events.add(event(4, Type::NoteOff, 2)));
	CHECK(keys(events) == std::vector<int>{2, 1, 1, 2, 2, 3, 3});
	CHECK(events[0].type == Type::NoteOff);
	CHECK(events[1].type == Type::NoteOn);
	CHECK(events[2].type == Type::NoteOff);
}

TEST_CASE("merging into a full event buffer drops other events before note-offs", "[unit]")
{
	using Type = ProcessEvent::Type;
	EventBuffer events(3);
	for (const ProcessEvent& e : {event(1, Type::NoteOn, 1), event(2, Type::Controller, 2), event(3, Type::NoteOff, 3)})
		REQUIRE(events.add(e));
	EventBuffer source(3);
	for (const ProcessEvent& e : {event(0, Type::NoteOff, 4), event(0, Type::NoteOn, 5), event(4, Type::NoteOff, 6)})
		REQUIRE(source.add(e));
	// The note-offs take the places of the latest other events; the note-on finds no room.
	events.merge(source);
	CHECK(keys(events) == std::vector<int>{4, 3, 6});
	// A buffer of note-offs keeps them.
	source.clear();
	REQUIRE(source.add(event(0, Type::NoteOff, 7)));
	events.merge(source);
	CHECK(keys(events) == std::vector<int>{4, 3, 6});
}

TEST_CASE("pedals that hold notes going up end notes as note-offs do, also in a full event buffer", "[unit]")
{
	using Type = ProcessEvent::Type;
	const auto controller = [](uint32_t offset, uint8_t number, uint32_t value)
	{
		ProcessEvent result = event(offset, Type::Controller, number);
		result.value = value;
		return result;
	};
	// Sustain, sostenuto and hold 2 below 64 in MIDI 1.0; not pressed, nor other controllers or a note-on.
	for (const uint8_t number : {uint8_t{64}, uint8_t{66}, uint8_t{69}})
	{
		CHECK(endsNotes(controller(0, number, 0)));
		CHECK(endsNotes(controller(0, number, 0x7FFFFFFFU)));
		CHECK(!endsNotes(controller(0, number, 0x80000000U)));
	}
	CHECK(!endsNotes(controller(0, 1, 0)));
	CHECK(!endsNotes(controller(0, 67, 0))); // the soft pedal holds nothing
	CHECK(!endsNotes(event(0, Type::NoteOn, 64)));
	CHECK(endsNotes(event(0, Type::NoteOff, 64)));

	// At capacity, a pedal going up takes the place of the latest event that doesn't end notes.
	EventBuffer events(3);
	for (const ProcessEvent& e :
		{event(1, Type::NoteOn, 1), controller(2, 64, 0x80000000U), event(3, Type::NoteOff, 3)})
		REQUIRE(events.add(e));
	CHECK(!events.add(controller(4, 66, 0)));
	CHECK(events.addEnd(controller(4, 66, 0)));
	CHECK(keys(events) == std::vector<int>{1, 3, 66});
	// Merged, too, before a note-on; then the buffer holds only ends and keeps them.
	EventBuffer source(2);
	REQUIRE(source.add(controller(0, 64, 0)));
	REQUIRE(source.add(controller(5, 1, 0)));
	events.merge(source);
	CHECK(keys(events) == std::vector<int>{64, 3, 66});
	CHECK(!events.addEnd(controller(6, 69, 0)));
	CHECK(keys(events) == std::vector<int>{64, 3, 66});
}

TEST_CASE("processors keep their state when the graph is rebuilt", "[unit]")
{
	auto ramp = std::make_shared<Ramp>();
	GraphDesc graph;
	graph.nodes.push_back(node(NodeKind::Builtin, 1, ramp));
	const CompiledGraph before(graph, g_sampleRate, g_maxFrames);
	before.process(4);
	CHECK(channel(before, 0, 0, 4) == std::vector<float>{0, 1, 2, 3});

	// A new graph with another node, built while the old one is still in use, continues the ramp.
	graph.nodes.push_back(node(NodeKind::OutputBus, 1));
	graph.audio = {{0, 1}};
	const CompiledGraph after(graph, g_sampleRate, g_maxFrames);
	after.process(4);
	CHECK(channel(after, 1, 0, 4) == std::vector<float>{4, 5, 6, 7});

	// Prepared once for the format; only a new sample rate or block size prepares it again.
	CHECK(ramp->prepared == 1);
	const CompiledGraph larger(graph, g_sampleRate, g_maxFrames * 2);
	CHECK(ramp->prepared == 2);
}

TEST_CASE("the path latency adds up the processors' latencies along the longest path", "[unit]")
{
	GraphDesc graph;
	graph.nodes.push_back(node(NodeKind::InputBus, 2));
	graph.nodes.push_back(node(NodeKind::PluginSlot, 2, std::make_shared<Delayed>(64)));
	graph.nodes.push_back(node(NodeKind::PluginSlot, 2, std::make_shared<Delayed>(100)));
	graph.nodes.push_back(node(NodeKind::PluginSlot, 2, std::make_shared<Delayed>(32)));
	graph.nodes.push_back(node(NodeKind::OutputBus, 2));
	graph.audio = {{0, 1}, {1, 2}, {0, 3}, {2, 4}, {3, 4}};
	const CompiledGraph compiled(graph, g_sampleRate, g_maxFrames);

	CHECK(compiled.pathLatency(0) == 0);
	CHECK(compiled.pathLatency(2) == 164);
	CHECK(compiled.pathLatency(3) == 32);
	CHECK(compiled.pathLatency(4) == 164);
}

TEST_CASE("a node delays its shorter input paths so all of them arrive at the same time", "[unit]")
{
	// The input reaches the output twice: directly, and through a processor that delays it by 5 samples. The direct
	// path is delayed by as much, so the sum is the input twice, 5 samples late. 5 is shorter than a block, so the
	// delay line wraps within the blocks it fills.
	GraphDesc graph;
	graph.nodes.push_back(node(NodeKind::InputBus, 2));
	graph.nodes.push_back(node(NodeKind::PluginSlot, 2, std::make_shared<Delayed>(5)));
	graph.nodes.push_back(node(NodeKind::OutputBus, 2));
	graph.audio = {{0, 1}, {0, 2}, {1, 2}};
	const CompiledGraph compiled(graph, g_sampleRate, g_maxFrames);
	CHECK(compiled.pathLatency(2) == 5);

	constexpr uint32_t frames = 16;
	const auto input = [](uint32_t frame, int channel)
	{ return channel == 0 ? static_cast<float>(frame + 1) : -static_cast<float>(frame + 1); };
	std::vector<float> expected[2];
	for (uint32_t block = 0; block < 4; ++block)
	{
		for (uint32_t i = 0; i < frames; ++i)
		{
			const uint32_t frame = (block * frames) + i;
			compiled.audio(0)[0][i] = input(frame, 0);
			compiled.audio(0)[1][i] = input(frame, 1);
			for (int c = 0; c < 2; ++c)
				expected[c].push_back(frame >= 5 ? 2.0f * input(frame - 5, c) : 0.0f);
		}
		compiled.process(frames);

		// Both paths reach the output aligned, whichever block they cross.
		for (int c = 0; c < 2; ++c)
			for (uint32_t i = 0; i < frames; ++i)
				CHECK(compiled.audio(2)[c][i] == expected[c][(block * frames) + i]);
	}
}

TEST_CASE("a rebuilt graph carries over the delay lines of paths whose compensation stays the same", "[unit]")
{
	// The input reaches the output directly and through a processor that delays it by 5 samples. The direct path's
	// delay line is filled while the first graph plays; the graph that replaces it keeps the same compensation, so it
	// takes the line over instead of starting it from silence.
	GraphDesc graph;
	auto delayed = std::make_shared<Delayed>(5);
	graph.nodes.push_back(node(NodeKind::InputBus, 2));
	graph.nodes.push_back(node(NodeKind::PluginSlot, 2, delayed));
	graph.nodes.push_back(node(NodeKind::OutputBus, 2));
	graph.audio = {{0, 1}, {0, 2}, {1, 2}};

	constexpr uint32_t frames = 16;
	const auto input = [](uint32_t frame) { return static_cast<float>(frame + 1); };
	std::vector<float> expected;
	expected.reserve(size_t{8} * frames);
	for (uint32_t frame = 0; frame < 8 * frames; ++frame)
		expected.push_back(frame >= 5 ? 2.0f * input(frame - 5) : 0.0f);

	const auto play = [&](const CompiledGraph& compiled, uint32_t block)
	{
		for (uint32_t i = 0; i < frames; ++i)
			for (int c = 0; c < 2; ++c)
				compiled.audio(0)[c][i] = input((block * frames) + i);
		compiled.process(frames);
	};

	const CompiledGraph first(graph, g_sampleRate, g_maxFrames);
	for (uint32_t block = 0; block < 4; ++block)
	{
		play(first, block);
		for (uint32_t i = 0; i < frames; ++i)
			CHECK(first.audio(2)[0][i] == expected[(block * frames) + i]);
	}

	// The graph is replaced while it plays: no block goes silent at the start of the compensated path.
	const CompiledGraph second(graph, g_sampleRate, g_maxFrames, &first);
	for (uint32_t block = 4; block < 8; ++block)
	{
		play(second, block);
		for (uint32_t i = 0; i < frames; ++i)
			CHECK(second.audio(2)[0][i] == expected[(block * frames) + i]);
	}
}

TEST_CASE("a rebuilt graph shifts or crossfades a delay line whose compensation changed", "[unit]")
{
	constexpr uint32_t frames = 16;
	const auto input = [](uint32_t frame) { return static_cast<float>(frame + 1); };
	const auto desc = [](uint32_t latency)
	{
		GraphDesc graph;
		graph.nodes.push_back(node(NodeKind::InputBus, 2));
		graph.nodes.push_back(node(NodeKind::PluginSlot, 2, std::make_shared<Latent>(latency)));
		graph.nodes.push_back(node(NodeKind::OutputBus, 2));
		graph.audio = {{0, 1}, {0, 2}, {1, 2}};
		return graph;
	};
	const auto play = [&](const CompiledGraph& compiled, uint32_t block)
	{
		for (uint32_t i = 0; i < frames; ++i)
			for (int c = 0; c < 2; ++c)
				compiled.audio(0)[c][i] = input((block * frames) + i);
		compiled.process(frames);
	};

	// The delay shrinks from 8 to 5: the newest 5 samples are there, so the old line crossfades into them.
	{
		const CompiledGraph before(desc(8), g_sampleRate, g_maxFrames);
		for (uint32_t block = 0; block < 4; ++block)
			play(before, block);
		const CompiledGraph after(desc(5), g_sampleRate, g_maxFrames, &before);
		const uint32_t fade = std::min<uint32_t>(g_maxFrames, 8);
		for (uint32_t block = 4; block < 8; ++block)
		{
			play(after, block);
			for (uint32_t i = 0; i < frames; ++i)
			{
				const uint32_t frame = (block * frames) + i;
				// The line doesn't start from silence: every sample is the old or the new delay, or a blend.
				CHECK(after.audio(2)[0][i] > 0.0f);
				if (frame >= (4 * frames) + fade)
					CHECK(after.audio(2)[0][i] == input(frame - 5));
			}
		}
	}

	// The delay grows from 8 to 12: the old line plays on until the older samples would be due, then crossfades.
	{
		const CompiledGraph before(desc(8), g_sampleRate, g_maxFrames);
		for (uint32_t block = 0; block < 4; ++block)
			play(before, block);
		const CompiledGraph after(desc(12), g_sampleRate, g_maxFrames, &before);
		const uint32_t carry = (12 - 8) + std::min<uint32_t>(g_maxFrames, 12);
		for (uint32_t block = 4; block < 8; ++block)
		{
			play(after, block);
			for (uint32_t i = 0; i < frames; ++i)
			{
				const uint32_t frame = (block * frames) + i;
				CHECK(after.audio(2)[0][i] > 0.0f);
				if (frame >= (4 * frames) + carry)
					CHECK(after.audio(2)[0][i] == input(frame - 12));
			}
		}
	}
}

TEST_CASE("a graph compiled before the one it replaces has played carries over the line at the swap", "[unit]")
{
	// Two rebuilds come close together: the graph between the playing one and the newest has not processed a block
	// when the newest is compiled. The newest must take over the line the graph that actually played has at the swap,
	// not what the one that never played was built from.
	constexpr uint32_t frames = 16;
	const auto input = [](uint32_t frame) { return static_cast<float>(frame + 1); };
	const auto desc = [](uint32_t latency)
	{
		GraphDesc graph;
		graph.nodes.push_back(node(NodeKind::InputBus, 2));
		graph.nodes.push_back(node(NodeKind::PluginSlot, 2, std::make_shared<Latent>(latency)));
		graph.nodes.push_back(node(NodeKind::OutputBus, 2));
		graph.audio = {{0, 1}, {0, 2}, {1, 2}};
		return graph;
	};
	const auto play = [&](const CompiledGraph& compiled, uint32_t block)
	{
		for (uint32_t i = 0; i < frames; ++i)
			for (int c = 0; c < 2; ++c)
				compiled.audio(0)[c][i] = input((block * frames) + i);
		compiled.process(frames);
	};

	const CompiledGraph first(desc(8), g_sampleRate, g_maxFrames);
	for (uint32_t block = 0; block < 4; ++block)
		play(first, block);

	// Both are compiled while second, the graph between, hasn't played a block yet.
	const CompiledGraph second(desc(12), g_sampleRate, g_maxFrames, &first);
	const CompiledGraph third(desc(12), g_sampleRate, g_maxFrames, &second);
	// The same graph as second, compiled straight from first, which continues the line as it would without third.
	const CompiledGraph reference(desc(12), g_sampleRate, g_maxFrames, &first);

	// Second plays one block, then third replaces it. Third must continue exactly where second was, not replay what
	// first held when second was built.
	play(second, 4);
	play(reference, 4);
	play(third, 5);
	play(reference, 5);
	for (uint32_t c = 0; c < 2; ++c)
		for (uint32_t i = 0; i < frames; ++i)
			CHECK(third.audio(2)[c][i] == reference.audio(2)[c][i]);
}

TEST_CASE("a send keeps its delay line when another send of its channel gains a destination", "[unit]")
{
	// T1 reaches R directly and through send 2. A silent delayed T2 makes R compensate both T1 paths; when
	// T1's send 1 gains a destination, it is added before send 2, which must keep its delay-line identity.
	constexpr uint32_t latency = 5;
	const uint32_t frames = GENERATE(4U, 16U, 64U);
	const bool preFader = GENERATE(false, true);
	CAPTURE(frames, preFader);
	const auto input = [](uint32_t frame, int c) { return static_cast<float>(frame + 1) * static_cast<float>(c + 1); };
	const auto snapshot = [preFader](bool firstSend)
	{
		RenderSnapshot snapshot;
		snapshot.busses = {
			{1, BusDirection::Input, ChannelFormat::Stereo, {}, -1, {}, false, 0.0, 0, {}, {}, {}, {}, {}},
			{2, BusDirection::Output, ChannelFormat::Stereo, {}, -1, {}, false, 0.0, 0, {}, {}, {}, {}, {}}};
		RenderChannel t1;
		t1.id = 10;
		t1.input = 0;                                       // from the input bus
		t1.output = {RenderTarget::Kind::Channel, 2};       // into R
		t1.sends = {{2, 2, 1.0f, preFader, -1, 1.0, true}}; // send 2 to R
		RenderChannel delayed;
		delayed.id = 11;
		delayed.output = {RenderTarget::Kind::Channel, 2};
		RenderSlot slot;
		slot.id = 20;
		slot.plugin = "builtin:eq"; // the test gives it latency below
		delayed.slots.push_back(std::move(slot));
		RenderChannel r;
		r.id = 12;
		r.output = {RenderTarget::Kind::Bus, 1};
		snapshot.channels = {t1, delayed, r};
		if (firstSend)
			snapshot.channels[0].sends.insert(snapshot.channels[0].sends.begin(),
				{1, 2, 1.0f, preFader, -1, 1.0, true}); // send 1 to R, before send 2
		return snapshot;
	};
	const auto state = std::make_shared<ChannelState>();
	const auto compile = [latency, preFader, state](const RenderSnapshot& snapshot)
	{
		GraphDesc graph = describe(snapshot);
		// Both send positions use a fader tap, not an audio edge from the channel's dry output. Install the
		// writer and actual send processors as the audio engine does, with unity gains to isolate delay carryover.
		const auto fader = std::make_shared<ChannelStrip>(state, nullptr);
		const auto tap = preFader ? std::make_shared<PreFaderTap>(2) : fader->tapPostFader(2);
		if (preFader)
			fader->tapPreFader(tap, false);
		for (NodeDesc& node : graph.nodes)
			if (node.kind == NodeKind::PluginSlot)
				node.processor = std::make_shared<Delayed>(latency);
			else if (node.kind == NodeKind::Channel && node.object == 10)
				node.processor = fader;
			else if (node.kind == NodeKind::Send && node.object == 10)
				node.processor = std::make_shared<SendStrip>(
					state, static_cast<int>(node.identity), 0, 1.0f, tap, false, nullptr, true);
		return graph;
	};
	const auto play = [&](const CompiledGraph& compiled, uint32_t block)
	{
		for (uint32_t i = 0; i < frames; ++i)
			for (int c = 0; c < 2; ++c)
				compiled.audio(0)[c][i] = input((block * frames) + i, c);
		compiled.process(frames);
	};

	const CompiledGraph before(compile(snapshot(false)), g_sampleRate, g_maxFrames);
	const int oldReverb = before.find(12);
	REQUIRE(oldReverb >= 0);
	for (uint32_t block = 0; block < 4; ++block)
	{
		play(before, block);
		for (int c = 0; c < 2; ++c)
			for (uint32_t i = 0; i < frames; ++i)
				if ((block * frames) + i >= latency)
					CHECK(before.audio(oldReverb)[c][i] == 2.0f * input((block * frames) + i - latency, c));
	}

	// The graph is rebuilt with send 1 given a destination. Its own line starts from silence, but send 2's line
	// carries on, so the first frames still hold the delayed audio it played before.
	const CompiledGraph after(compile(snapshot(true)), g_sampleRate, g_maxFrames, &before);
	const int r = after.find(12);
	REQUIRE(r >= 0);
	for (uint32_t block = 4; block < 8; ++block)
	{
		play(after, block);
		for (int c = 0; c < 2; ++c)
			for (uint32_t i = 0; i < frames; ++i)
			{
				const float paths = ((block - 4) * frames) + i < latency ? 2.0f : 3.0f;
				CHECK(after.audio(r)[c][i] == paths * input((block * frames) + i - latency, c));
			}
	}
}

TEST_CASE("a delay line whose compensation drops to zero fades out into the input", "[unit]")
{
	// The direct path is delayed by 8 to line up with the plugin's. When the plugin's latency goes away, the path
	// needs no line anymore: the old one fades out into the input over its length instead of jumping forward.
	constexpr uint32_t frames = 16;
	const auto input = [](uint32_t frame) { return static_cast<float>(frame + 1); };
	const auto desc = [](uint32_t latency)
	{
		GraphDesc graph;
		graph.nodes.push_back(node(NodeKind::InputBus, 1));
		graph.nodes.push_back(node(NodeKind::PluginSlot, 1, std::make_shared<Latent>(latency)));
		graph.nodes.push_back(node(NodeKind::OutputBus, 1));
		graph.audio = {{0, 1}, {0, 2}, {1, 2}};
		return graph;
	};
	const auto play = [&](const CompiledGraph& compiled, uint32_t block)
	{
		for (uint32_t i = 0; i < frames; ++i)
			compiled.audio(0)[0][i] = input((block * frames) + i);
		compiled.process(frames);
	};

	const CompiledGraph before(desc(8), g_sampleRate, g_maxFrames);
	for (uint32_t block = 0; block < 4; ++block)
		play(before, block);

	const CompiledGraph after(desc(0), g_sampleRate, g_maxFrames, &before);
	for (uint32_t block = 4; block < 6; ++block)
	{
		play(after, block);
		for (uint32_t i = 0; i < frames; ++i)
		{
			const uint32_t frame = (block * frames) + i;
			const uint32_t fade = std::min<uint32_t>(g_maxFrames, 8);
			float expected = input(frame);
			if (block == 4 && i < fade)
			{
				const float old = input(frame - 8);
				const float ramp = static_cast<float>(i + 1) / static_cast<float>(fade);
				expected = old + ((expected - old) * ramp);
			}
			CHECK(after.audio(2)[0][i] == expected);
		}
	}
}

TEST_CASE("a merge with a single input path adds no delay", "[unit]")
{
	GraphDesc graph;
	graph.nodes.push_back(node(NodeKind::InputBus, 1));
	graph.nodes.push_back(node(NodeKind::PluginSlot, 1, std::make_shared<Delayed>(3)));
	graph.nodes.push_back(node(NodeKind::OutputBus, 1));
	graph.audio = {{0, 1}, {1, 2}};
	const CompiledGraph compiled(graph, g_sampleRate, g_maxFrames);
	CHECK(compiled.pathLatency(2) == 3);

	constexpr uint32_t frames = 8;
	for (uint32_t i = 0; i < frames; ++i)
		compiled.audio(0)[0][i] = static_cast<float>(i + 1);
	compiled.process(frames);
	// Only the processor delays: the graph adds nothing on top of it.
	CHECK(std::vector<float>(compiled.audio(2)[0], compiled.audio(2)[0] + frames) ==
		std::vector<float>{0.0f, 0.0f, 0.0f, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f});
}

TEST_CASE("every output bus on the device is late by the longest of them, so the outputs line up", "[unit]")
{
	// The input reaches output A through a processor that delays it by 6 samples and output B directly. B is delayed
	// by as much, so both play the input at the same time; the channel after B, like a track that records it, is late
	// by the same.
	GraphDesc graph;
	graph.nodes.push_back(node(NodeKind::InputBus, 1));
	graph.nodes.push_back(node(NodeKind::PluginSlot, 1, std::make_shared<Delayed>(6)));
	graph.nodes.push_back(deviceBus(1));
	graph.nodes.push_back(deviceBus(1));
	graph.nodes.push_back(node(NodeKind::Channel, 1));
	graph.audio = {{0, 1}, {1, 2}, {0, 3}, {3, 4}};
	const CompiledGraph compiled(graph, g_sampleRate, g_maxFrames);
	CHECK(compiled.pathLatency(2) == 6);
	CHECK(compiled.pathLatency(3) == 6);
	CHECK(compiled.pathLatency(4) == 6);

	constexpr uint32_t frames = 16;
	for (uint32_t block = 0; block < 2; ++block)
	{
		for (uint32_t i = 0; i < frames; ++i)
			compiled.audio(0)[0][i] = static_cast<float>((block * frames) + i + 1);
		compiled.process(frames);
		for (uint32_t i = 0; i < frames; ++i)
		{
			const uint32_t frame = (block * frames) + i;
			const float expected = frame >= 6 ? static_cast<float>(frame - 6 + 1) : 0.0f;
			CHECK(compiled.audio(2)[0][i] == expected);
			CHECK(compiled.audio(3)[0][i] == expected);
			CHECK(compiled.audio(4)[0][i] == expected);
		}
	}
}

TEST_CASE("a child bus keeps its own path latency and what it feeds isn't delayed twice", "[unit]")
{
	// A child bus feeds a parent behind a plugin that delays by 6, and a spare output bus plays the input directly.
	// Only the output busses on the device are raised: the child stays at 0, the parent and the spare end at 6.
	GraphDesc graph;
	graph.nodes.push_back(node(NodeKind::InputBus, 1));
	graph.nodes.push_back(node(NodeKind::OutputBus, 1)); // the child bus
	graph.nodes.push_back(node(NodeKind::PluginSlot, 1, std::make_shared<Delayed>(6)));
	graph.nodes.push_back(deviceBus(1));
	graph.nodes.push_back(deviceBus(1));
	graph.audio = {{0, 1}, {1, 2}, {2, 3}, {0, 4}};
	const CompiledGraph compiled(graph, g_sampleRate, g_maxFrames);
	CHECK(compiled.pathLatency(1) == 0);
	CHECK(compiled.pathLatency(3) == 6);
	CHECK(compiled.pathLatency(4) == 6);

	constexpr uint32_t frames = 16;
	for (uint32_t i = 0; i < frames; ++i)
		compiled.audio(0)[0][i] = static_cast<float>(i + 1);
	compiled.process(frames);
	for (uint32_t i = 0; i < frames; ++i)
	{
		const float expected = i >= 6 ? static_cast<float>(i - 6 + 1) : 0.0f;
		CHECK(compiled.audio(3)[0][i] == expected);
		CHECK(compiled.audio(4)[0][i] == expected);
	}
}

TEST_CASE("a child bus of an output bus with a processor of its own isn't raised", "[unit]")
{
	// The output bus delays by 4 and has a child bus; a spare output bus has none. Both end at 4, not at 8.
	GraphDesc graph;
	graph.nodes.push_back(node(NodeKind::InputBus, 1));
	graph.nodes.push_back(node(NodeKind::OutputBus, 1)); // the child bus
	graph.nodes.push_back(deviceBus(1, std::make_shared<Delayed>(4)));
	graph.nodes.push_back(deviceBus(1));
	graph.audio = {{0, 1}, {1, 2}, {0, 3}};
	const CompiledGraph compiled(graph, g_sampleRate, g_maxFrames);
	CHECK(compiled.pathLatency(1) == 0);
	CHECK(compiled.pathLatency(2) == 4);
	CHECK(compiled.pathLatency(3) == 4);
}

TEST_CASE("an output bus with a processor of its own lines up with the others after it", "[unit]")
{
	// Output B's processor delays by 4, output A's path by 10: B's input is delayed by 6, so both outputs are late
	// by 10 and not by more.
	GraphDesc graph;
	graph.nodes.push_back(node(NodeKind::InputBus, 1));
	graph.nodes.push_back(node(NodeKind::PluginSlot, 1, std::make_shared<Delayed>(10)));
	graph.nodes.push_back(deviceBus(1));
	graph.nodes.push_back(deviceBus(1, std::make_shared<Delayed>(4)));
	graph.audio = {{0, 1}, {1, 2}, {0, 3}};
	const CompiledGraph compiled(graph, g_sampleRate, g_maxFrames);
	CHECK(compiled.pathLatency(2) == 10);
	CHECK(compiled.pathLatency(3) == 10);

	constexpr uint32_t frames = 32;
	for (uint32_t i = 0; i < frames; ++i)
		compiled.audio(0)[0][i] = static_cast<float>(i + 1);
	compiled.process(frames);
	for (uint32_t i = 0; i < frames; ++i)
	{
		const float expected = i >= 10 ? static_cast<float>(i - 10 + 1) : 0.0f;
		CHECK(compiled.audio(2)[0][i] == expected);
		CHECK(compiled.audio(3)[0][i] == expected);
	}
}

TEST_CASE("output busses without latency keep the graph's path latency at zero", "[unit]")
{
	GraphDesc graph;
	graph.nodes.push_back(node(NodeKind::InputBus, 1));
	graph.nodes.push_back(deviceBus(1));
	graph.nodes.push_back(deviceBus(1));
	graph.audio = {{0, 1}, {0, 2}};
	const CompiledGraph compiled(graph, g_sampleRate, g_maxFrames);
	CHECK(compiled.pathLatency(1) == 0);
	CHECK(compiled.pathLatency(2) == 0);
}

TEST_CASE("only an output bus without a parent bus or channel plays on the device", "[unit]")
{
	RenderSnapshot snapshot;
	snapshot.busses = {{1, BusDirection::Output, ChannelFormat::Stereo, {}, -1, {}, false, 0.0, 0, {}, {}, {}, {}, {}},
		{2, BusDirection::Output, ChannelFormat::Stereo, {}, 0, {0, 1}, false, 0.0, 0, {}, {}, {}, {}, {}},
		{3, BusDirection::Output, ChannelFormat::Stereo, {}, -1, {}, false, 0.0, 0, {}, {}, {}, {}, {}}};
	snapshot.busses[2].parentChannel = 7; // a group's child bus; its parent channel is not in the snapshot
	const GraphDesc graph = describe(snapshot);
	REQUIRE(graph.nodes.size() == 3);
	CHECK(graph.nodes[0].toDevice);
	CHECK(!graph.nodes[1].toDevice);
	CHECK(!graph.nodes[2].toDevice);
}

TEST_CASE("the graph of a render snapshot routes channels to busses, groups and instruments", "[unit]")
{
	// Busses: stereo in, stereo out. Channels: audio track -> group -> out, MIDI track -> instrument -> out.
	RenderSnapshot snapshot;
	snapshot.busses = {{1, BusDirection::Input, ChannelFormat::Stereo, {}, -1, {}, false, 0.0, 0, {}, {}, {}, {}, {}},
		{2, BusDirection::Output, ChannelFormat::Stereo, {}, -1, {}, false, 0.0, 0, {}, {}, {}, {}, {}}};
	RenderChannel audio;
	audio.id = 10;
	audio.input = 0;
	audio.output = {RenderTarget::Kind::Channel, 1};
	RenderChannel group;
	group.id = 11;
	group.type = TrackType::Group;
	group.output = {RenderTarget::Kind::Bus, 1};
	RenderChannel midi;
	midi.id = 12;
	midi.type = TrackType::Midi;
	midi.format = ChannelFormat::None;
	midi.output = {RenderTarget::Kind::Channel, 3};
	RenderChannel instrument;
	instrument.id = 13;
	instrument.type = TrackType::Instrument;
	instrument.output = {RenderTarget::Kind::Bus, 1};
	snapshot.channels = {audio, group, midi, instrument};

	const GraphDesc graph = describe(snapshot);
	REQUIRE(graph.nodes.size() == 6);
	CHECK(graph.nodes[0].kind == NodeKind::InputBus);
	CHECK(graph.nodes[1].kind == NodeKind::OutputBus);
	CHECK(graph.nodes[1].toDevice);
	CHECK(!graph.nodes[0].toDevice);
	CHECK(graph.nodes[2].kind == NodeKind::Channel);
	CHECK(graph.nodes[2].object == 10);
	CHECK(graph.nodes[4].format == ChannelFormat::None);
	CHECK(graph.audio == std::vector<Connection>{{0, 2}, {2, 3}, {3, 1}, {5, 1}});
	CHECK(graph.events == std::vector<Connection>{{4, 5}});

	// The input reaches the output through the audio track and the group.
	const CompiledGraph compiled(graph, g_sampleRate, g_maxFrames);
	CHECK(compiled.find(13) == 5);
	CHECK(compiled.find(99) == -1);
	for (uint32_t i = 0; i < g_maxFrames; ++i)
	{
		compiled.audio(0)[0][i] = 0.25f;
		compiled.audio(0)[1][i] = -0.5f;
	}
	compiled.process(g_maxFrames);
	CHECK(channel(compiled, 1, 0, g_maxFrames) == std::vector<float>(g_maxFrames, 0.25f));
	CHECK(channel(compiled, 1, 1, g_maxFrames) == std::vector<float>(g_maxFrames, -0.5f));
}

TEST_CASE("graph.get describes the project's processing graph", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Result added = client.call("track.add", {{"type", "audio"}});
	REQUIRE(added.ok());

	const Result result = client.call("graph.get");
	REQUIRE(result.ok());
	const Json& nodes = result.value.at("nodes");
	REQUIRE(nodes.size() == 3); // stereo in, stereo out, the track's channel
	CHECK(nodes[0].at("kind") == "inputBus");
	CHECK(nodes[1].at("kind") == "outputBus");
	CHECK(nodes[2].at("kind") == "channel");
	CHECK(nodes[1].at("audioInputs") == Json::array({2}));
	CHECK(nodes[2].at("audioInputs") == Json::array({0})); // audio tracks record from the main input
	CHECK(nodes[2].at("eventInputs") == Json::array());
	CHECK(result.value.at("order") == Json::array({0, 2, 1}));
}

TEST_CASE("a channel with plugin slots has a source node and a node per slot before its own", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Result added = client.call("track.add", {{"type", "audio"}});
	REQUIRE(added.ok());
	const Json channel = added.value.at("channel").at("id");
	const Result group = client.call("track.add", {{"type", "group"}});
	REQUIRE(group.ok());
	REQUIRE(client.call("channel.set", {{"channel", channel}, {"output", group.value.at("channel").at("id")}}).ok());
	const Result first = client.call("plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}});
	const Result second = client.call("plugin.insert", {{"channel", channel}, {"plugin", "builtin:limiter"}});
	REQUIRE(first.ok());
	REQUIRE(second.ok());

	const Result result = client.call("graph.get");
	REQUIRE(result.ok());
	const Json& nodes = result.value.at("nodes");
	REQUIRE(nodes.size() == 7); // in, out, the track's channel, the group's, the source, two slots
	CHECK(nodes[4].at("kind") == "channelSource");
	CHECK(nodes[4].at("object") == channel);
	CHECK(nodes[4].at("audioInputs") == Json::array({0})); // the track's input reaches the source
	CHECK(nodes[5].at("kind") == "pluginSlot");
	CHECK(nodes[5].at("object") == first.value.at("slot").at("id"));
	CHECK(nodes[5].at("audioInputs") == Json::array({4}));
	CHECK(nodes[6].at("object") == second.value.at("slot").at("id"));
	CHECK(nodes[6].at("audioInputs") == Json::array({5}));
	CHECK(nodes[2].at("audioInputs") == Json::array({6})); // the fader after the slots
	CHECK(nodes[3].at("audioInputs") == Json::array({2}));
	CHECK(result.value.at("order") == Json::array({0, 4, 5, 6, 2, 3, 1}));

	// Channels that send to a channel with slots reach its source node.
	REQUIRE(
		client.call("plugin.insert", {{"channel", group.value.at("channel").at("id")}, {"plugin", "builtin:eq"}}).ok());
	const Json routed = client.call("graph.get").value.at("nodes");
	REQUIRE(routed.size() == 9);
	CHECK(routed[7].at("kind") == "channelSource");
	CHECK(routed[7].at("audioInputs") == Json::array({2}));
	CHECK(routed[3].at("audioInputs") == Json::array({8}));
}

TEST_CASE("an event buffer replaces events with several in place, as far as it has room", "[unit]")
{
	using graph::ProcessEvent;
	const auto doubled = [](const ProcessEvent& event, std::array<ProcessEvent, 4>& made)
	{
		if (event.key != 1)
			return size_t{0};
		made[0] = event;
		made[1] = event;
		made[1].key = 11;
		made[2] = event;
		made[2].key = 12;
		return size_t{3};
	};
	const auto filled = [](size_t capacity)
	{
		graph::EventBuffer events(capacity);
		for (const int each : {0, 1, 2})
		{
			ProcessEvent event;
			event.type = ProcessEvent::Type::Controller;
			event.key = static_cast<uint8_t>(each);
			event.offset = static_cast<uint32_t>(each);
			events.add(event);
		}
		return events;
	};
	const auto keys = [](const graph::EventBuffer& events)
	{
		std::vector<int> result;
		for (const ProcessEvent& event : events)
			result.push_back(event.key);
		return result;
	};
	graph::EventBuffer room = filled(8);
	room.expand(doubled);
	CHECK(keys(room) == std::vector<int>{0, 1, 11, 12, 2});
	// With room for one more only, the event takes its place and one more, and the rest keeps its order.
	graph::EventBuffer tight = filled(4);
	tight.expand(doubled);
	CHECK(keys(tight) == std::vector<int>{0, 1, 11, 2});
	graph::EventBuffer full = filled(3);
	full.expand(doubled);
	CHECK(keys(full) == std::vector<int>{0, 1, 2});
}
