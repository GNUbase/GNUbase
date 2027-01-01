// SPDX-License-Identifier: GPL-3.0-or-later
// Insert chains that run ahead of the device on threads of their own (#1866): the graph's side with a stream the test
// drives.
#include "engine/audio/meters.h"
#include "engine/graph/graph.h"
#include "engine/graph/prefetch.h"
#include "platform/rt/realtime.h"
#include "platform/rt/workerpool.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

using Catch::Approx;
using namespace gnubase::engine;
using namespace gnubase::engine::graph;

namespace
{
	constexpr double g_rate = 48000.0;
	constexpr uint32_t g_frames = 64; // the device's blocks
	constexpr uint32_t g_capacity = 4096;

	// What a track plays: a signal of the project position, silence while it doesn't play. It leaves the position of
	// each block it processes as an event, as a channel's source leaves its fader's automation.
	class Track : public Processor
	{
	public:
		Track(int seed, std::shared_ptr<EventBuffer> made) : m_seed(seed), m_made(std::move(made)) {}

		void process(const ProcessContext& context) noexcept override
		{
			m_made->clear();
			direct->clear();
			for (size_t s = 0; s < context.transport.segmentCount; ++s)
			{
				const TransportSegment& segment = context.transport.segments[s];
				for (int c = 0; c < context.channels; ++c)
					for (uint32_t i = 0; i < segment.frames; ++i)
						context.audio[c][segment.offset + i] =
							static_cast<float>(((segment.position + i) * (m_seed + c + 3)) % 997) / 997.0f;
				for (uint32_t i = 0; i < segment.frames; ++i)
					if ((segment.position + i) % 50 == 0)
					{
						ProcessEvent event;
						event.type = ProcessEvent::Type::Parameter;
						event.offset = segment.offset + i;
						event.parameterValue = static_cast<double>(segment.position + i);
						m_made->add(event);
						direct->add(event);
					}
			}
		}

		bool readyAhead(const TransportBlock& transport) const noexcept override
		{
			return transport.position + transport.segments[0].frames <= there.load();
		}

		std::shared_ptr<EventBuffer> direct = std::make_shared<EventBuffer>(g_maxEventsPerBlock); // the same events
		std::atomic<int64_t> there{int64_t{1} << 40}; // the position up to which it could play ahead

	private:
		int m_seed;
		std::shared_ptr<EventBuffer> m_made;
	};

	// An insert with state, and output that depends on how its blocks are cut, as a plugin's may.
	class Insert : public Processor
	{
	public:
		void process(const ProcessContext& context) noexcept override
		{
			for (size_t c = 0; c < std::min(static_cast<size_t>(context.channels), m_state.size()); ++c)
				for (uint32_t i = 0; i < context.frames; ++i)
				{
					m_state.at(c) = (m_state.at(c) * 0.97f) + (context.audio[c][i] * 0.1f);
					context.audio[c][i] = m_state.at(c) + (i == 0 ? 0.01f : 0.0f);
				}
			blocks.fetch_add(1);
		}

		std::atomic<int> blocks{0};

	private:
		std::array<float, 2> m_state{};
	};

	// Stalls for a while every so many blocks, as a plugin that computes a long FFT now and then does.
	class Stalling : public Processor
	{
	public:
		Stalling(int every, std::chrono::milliseconds length) : m_every(every), m_length(length) {}

		void process(const ProcessContext& /*context*/) noexcept override
		{
			if (++m_blocks % m_every != 0)
				return;
			const auto until = std::chrono::steady_clock::now() + m_length;
			while (std::chrono::steady_clock::now() < until)
				gnubase::rt::cpuPause();
		}

	private:
		int m_every;
		std::chrono::milliseconds m_length;
		int m_blocks = 0;
	};

	// The channel's fader: scales the audio by the events played with it.
	class Fader : public Processor
	{
	public:
		explicit Fader(std::shared_ptr<EventBuffer> events) : m_events(std::move(events)) {}

		void process(const ProcessContext& context) noexcept override
		{
			uint32_t frame = 0;
			const auto until = [&](uint32_t end)
			{
				for (; frame < end; ++frame)
					for (int c = 0; c < context.channels; ++c)
						context.audio[c][frame] *= m_gain;
			};
			for (const ProcessEvent& event : *m_events)
			{
				until(event.offset);
				m_gain = 0.5f + (static_cast<float>(static_cast<int64_t>(event.parameterValue) % 700) / 1400.0f);
			}
			until(context.frames);
		}

	private:
		std::shared_ptr<EventBuffer> m_events;
		float m_gain = 1.0f;
	};

	// Tracks with two inserts each, a fader and the bus they play into. Chains: whether the tracks have chains, and
	// ahead whether those may run ahead.
	struct Song
	{
		explicit Song(int tracks) : count(tracks)
		{
			for (int t = 0; t < tracks; ++t)
			{
				made.push_back(std::make_shared<EventBuffer>(g_maxEventsPerBlock));
				played.push_back(std::make_shared<EventBuffer>(g_maxEventsPerBlock));
				sources.push_back(std::make_shared<Track>(t, made.back()));
				inserts.push_back(std::make_shared<Insert>());
				inserts.push_back(std::make_shared<Insert>());
				links.push_back(std::make_shared<PrefetchChain>(2, g_capacity));
			}
		}

		std::unique_ptr<CompiledGraph> compile(bool chains, bool ahead = true)
		{
			GraphDesc desc;
			desc.nodes.push_back({NodeKind::OutputBus, 1, ChannelFormat::Stereo, nullptr});
			if (chains)
				desc.stream = stream;
			for (int t = 0; t < count; ++t)
			{
				const auto i = static_cast<size_t>(t);
				const int first = static_cast<int>(desc.nodes.size());
				desc.nodes.push_back({NodeKind::ChannelSource, 0, ChannelFormat::Stereo, sources[i]});
				desc.nodes.push_back({NodeKind::PluginSlot, 0, ChannelFormat::Stereo, inserts[2 * i]});
				desc.nodes.push_back({NodeKind::PluginSlot, 0, ChannelFormat::Stereo, inserts[(2 * i) + 1]});
				if (faders.size() <= i)
					faders.push_back(std::make_shared<Fader>(chains ? played[i] : made[i]));
				desc.nodes.push_back({NodeKind::Channel, 0, ChannelFormat::Stereo, faders[i]});
				for (int n = 0; n < 3; ++n)
					desc.audio.push_back({first + n, first + n + 1});
				desc.audio.push_back({first + 3, 0});
				if (chains)
				{
					PrefetchChainDesc chain;
					chain.nodes = {first, first + 1, first + 2};
					chain.chain = links[i];
					chain.ahead = ahead;
					chain.made = made[i];
					chain.played = played[i];
					chain.direct = ahead ? nullptr : sources[i]->direct;
					desc.chains.push_back(chain);
				}
			}
			return std::make_unique<CompiledGraph>(desc, g_rate, g_frames);
		}

		int blocks() const
		{
			int most = 0;
			for (const auto& insert : inserts)
				most = std::max(most, insert->blocks.load());
			return most;
		}

		int count;
		std::shared_ptr<PrefetchStream> stream = std::make_shared<PrefetchStream>();
		std::vector<std::shared_ptr<EventBuffer>> made;
		std::vector<std::shared_ptr<EventBuffer>> played;
		std::vector<std::shared_ptr<Track>> sources;
		std::vector<std::shared_ptr<Insert>> inserts;
		std::vector<std::shared_ptr<Fader>> faders;
		std::vector<std::shared_ptr<PrefetchChain>> links;
	};

	// Plays a song as the audio engine does: a cycle from left to right, if there is one.
	struct Player
	{
		Player(Song& playedSong, std::unique_ptr<CompiledGraph> compiled) : song(playedSong), graph(std::move(compiled))
		{
		}

		void block(uint32_t frames = g_frames)
		{
			std::vector<TransportSegment> segments;
			if (playing)
				for (uint32_t offset = 0; offset < frames;)
				{
					const int64_t left = right > position ? right - position : frames;
					const auto length = static_cast<uint32_t>(std::min<int64_t>(left, frames - offset));
					segments.push_back({offset, length, position});
					offset += length;
					position += length;
					if (position == right)
						position = 0;
				}
			TransportBlock transport;
			transport.playing = playing;
			transport.position = playing ? segments.front().position : position;
			transport.segments = segments.data();
			transport.segmentCount = segments.size();
			const int64_t onwards = right > position ? right - position : int64_t{1} << 40;
			{
				const gnubase::rt::ScopedRealtimeContext realtime;
				song.stream->begin(*graph, transport, frames, g_rate);
				graph->process(frames, transport, pool);
				if (beforeEnd)
					beforeEnd();
				song.stream->end(*graph, frames, transport, position, playing ? onwards : 0);
			}
			for (size_t c = 0; c < out.size(); ++c)
			{
				const float* samples = graph->audio(0)[c];
				out.at(c).insert(out.at(c).end(), samples, samples + frames);
			}
		}

		Song& song;
		std::unique_ptr<CompiledGraph> graph;
		gnubase::rt::WorkerPool* pool = nullptr;
		bool playing = true;
		int64_t position = 0;
		int64_t right = 0; // the cycle's end, back to 0; 0 for no cycle
		std::function<void()> beforeEnd;
		std::array<std::vector<float>, 2> out;
	};

	void work(PrefetchStream& stream, int blocks)
	{
		const gnubase::rt::ScopedRealtimeContext realtime;
		for (int i = 0; i < blocks && stream.work(); ++i)
		{
		}
	}

	// The blocks that a device with g_frames frames asks for; one that asks for others now and then, too.
	uint32_t framesOf(int block, bool uneven)
	{
		return uneven && block % 5 == 3 ? 24 : g_frames;
	}

	float largestStep(const std::vector<float>& samples, size_t from, size_t to)
	{
		float step = 0.0f;
		for (size_t i = from; i + 1 < to; ++i)
			step = std::max(step, std::abs(samples[i + 1] - samples[i]));
		return step;
	}

	// A processor that reports the project position of each block it processes as its channel's meter level (#3209).
	class MeteredTrack : public Processor
	{
	public:
		void process(const ProcessContext& context) noexcept override
		{
			for (int c = 0; c < context.channels; ++c)
				for (uint32_t i = 0; i < context.frames; ++i)
					context.audio[c][i] = 0.0f;
			if (context.meters == nullptr)
				return;
			context.meters->levelMeasured = true;
			context.meters->level.channels = 1;
			context.meters->level.peak[0] = static_cast<float>(context.transport.position);
		}
	};

	struct RecordingMeterSink : MeterSink
	{
		explicit RecordingMeterSink(size_t blocks = 16) : m_entries(blocks) {}

		MeterPublication* beginMeters(uint64_t frame, uint64_t& slot) noexcept override
		{
			slot = m_head;
			Entry& entry = m_entries[static_cast<size_t>(slot % m_entries.size())];
			entry.frame = frame;
			entry.publication = MeterPublication{};
			return &entry.publication;
		}

		void endMeters(uint64_t slot) noexcept override { m_head = slot + 1; }

		void publishMeters(uint64_t end) noexcept override
		{
			while (m_tail < m_head)
			{
				const Entry& entry = m_entries[static_cast<size_t>(m_tail % m_entries.size())];
				if (entry.frame >= end)
					break;
				if (entry.publication.levelMeasured && count < published.size())
					published[count++] = entry.publication.level.peak[0];
				++m_tail;
			}
		}

		void restartMeters() noexcept override
		{
			m_tail = m_head;
			++restarts;
		}

		std::array<float, 16> published{};
		size_t count = 0;
		int restarts = 0;

	private:
		struct Entry
		{
			uint64_t frame = 0;
			MeterPublication publication;
		};
		std::vector<Entry> m_entries;
		uint64_t m_head = 0;
		uint64_t m_tail = 0;
	};

	// A processor whose channels play a constant amplitude, measured by a LevelMeter that a sink publishes into.
	class MeteredSignal : public Processor
	{
	public:
		explicit MeteredSignal(std::shared_ptr<LevelMeter> meter) : m_meter(std::move(meter)) {}

		void process(const ProcessContext& context) noexcept override
		{
			const float level = context.transport.playing ? amplitude.load(std::memory_order_relaxed) : 0.0f;
			for (int c = 0; c < context.channels; ++c)
				for (uint32_t i = 0; i < context.frames; ++i)
					context.audio[c][i] = level;
			m_meter->process(context.audio, context.channels, context.frames, g_rate, context.meters);
		}

		std::atomic<float> amplitude{0.1f};

	private:
		std::shared_ptr<LevelMeter> m_meter;
	};

	class LevelMeterSink : public MeterSink
	{
	public:
		LevelMeterSink(std::shared_ptr<LevelMeter> meter, size_t blocks) : m_meter(std::move(meter)), m_entries(blocks)
		{
		}

		MeterPublication* beginMeters(uint64_t frame, uint64_t& slot) noexcept override
		{
			slot = m_head;
			Entry& entry = m_entries[static_cast<size_t>(slot % m_entries.size())];
			entry.frame = frame;
			entry.publication = MeterPublication{};
			return &entry.publication;
		}

		void endMeters(uint64_t slot) noexcept override { m_head = slot + 1; }

		void publishMeters(uint64_t end) noexcept override
		{
			while (m_tail < m_head)
			{
				const Entry& entry = m_entries[static_cast<size_t>(m_tail % m_entries.size())];
				if (entry.frame >= end)
					break;
				if (entry.publication.levelMeasured)
					m_meter->publish(entry.publication.level);
				++m_tail;
			}
		}

		void restartMeters() noexcept override
		{
			m_tail = m_head;
			m_meter->restart();
			++restarts;
		}

		int restarts = 0;

	private:
		struct Entry
		{
			uint64_t frame = 0;
			MeterPublication publication;
		};
		std::shared_ptr<LevelMeter> m_meter;
		std::vector<Entry> m_entries;
		uint64_t m_head = 0;
		uint64_t m_tail = 0;
	};

	struct MeteredChain
	{
		explicit MeteredChain(int rmsMilliseconds = 10)
		{
			meter->setRms(rmsMilliseconds, false);
			signal = std::make_shared<MeteredSignal>(meter);
			sink = std::make_shared<LevelMeterSink>(meter, 16);
			const auto link = std::make_shared<PrefetchChain>(2, g_capacity);
			GraphDesc desc;
			desc.nodes.push_back({NodeKind::OutputBus, 1, ChannelFormat::Stereo, nullptr});
			desc.nodes.push_back({NodeKind::Channel, 0, ChannelFormat::Stereo, signal});
			desc.audio.push_back({1, 0});
			desc.stream = stream;
			PrefetchChainDesc chain;
			chain.nodes = {1};
			chain.chain = link;
			chain.meters = sink;
			desc.chains.push_back(chain);
			graph = std::make_unique<CompiledGraph>(desc, g_rate, g_frames);
			stream->setLead(4 * g_frames);
		}

		void play(int64_t position, uint32_t frames = g_frames, bool playing = true)
		{
			const TransportSegment segment{0, frames, position};
			TransportBlock transport;
			transport.playing = playing;
			transport.position = position;
			transport.segments = playing ? &segment : nullptr;
			transport.segmentCount = playing ? 1 : 0;
			const gnubase::rt::ScopedRealtimeContext realtime;
			stream->begin(*graph, transport, frames, g_rate);
			graph->process(frames, transport);
			stream->end(
				*graph, frames, transport, playing ? position + frames : position, playing ? int64_t{1} << 40 : 0);
		}

		std::shared_ptr<LevelMeter> meter = std::make_shared<LevelMeter>();
		std::shared_ptr<MeteredSignal> signal;
		std::shared_ptr<LevelMeterSink> sink;
		std::shared_ptr<PrefetchStream> stream = std::make_shared<PrefetchStream>();
		std::unique_ptr<CompiledGraph> graph;
	};
}

TEST_CASE("a chain publishes its meters when its frames play, not when it runs ahead", "[unit]")
{
	const auto link = std::make_shared<PrefetchChain>(2, g_capacity);
	const auto sink = std::make_shared<RecordingMeterSink>();
	auto track = std::make_shared<MeteredTrack>();
	GraphDesc desc;
	desc.nodes.push_back({NodeKind::OutputBus, 1, ChannelFormat::Stereo, nullptr});
	desc.nodes.push_back({NodeKind::Channel, 0, ChannelFormat::Stereo, track});
	desc.audio.push_back({1, 0});
	desc.stream = std::make_shared<PrefetchStream>();
	PrefetchChainDesc chain;
	chain.nodes = {1};
	chain.chain = link;
	chain.meters = sink;
	desc.chains.push_back(chain);
	CompiledGraph graph(desc, g_rate, g_frames);
	PrefetchStream& stream = *desc.stream;
	stream.setLead(4 * g_frames);

	// Plays one device block at position, as the audio engine does.
	const auto play = [&](int64_t position)
	{
		const TransportSegment segment{0, g_frames, position};
		TransportBlock transport;
		transport.playing = true;
		transport.position = position;
		transport.segments = &segment;
		transport.segmentCount = 1;
		const gnubase::rt::ScopedRealtimeContext realtime;
		stream.begin(graph, transport, g_frames, g_rate);
		graph.process(g_frames, transport);
		stream.end(graph, g_frames, transport, position + g_frames, int64_t{1} << 40);
	};

	play(0);
	CHECK(sink->count == 0);
	work(stream, 4);
	CHECK(sink->count == 0);
	for (size_t block = 1; block <= 4; ++block)
	{
		play(static_cast<int64_t>(block * g_frames));
		REQUIRE(sink->count == block);
		CHECK(sink->published[block - 1] == static_cast<float>(block * g_frames));
	}
}

TEST_CASE("a chain publishes its meters through blocks of uneven length and one that is partly ahead", "[unit]")
{
	const auto link = std::make_shared<PrefetchChain>(2, g_capacity);
	const auto sink = std::make_shared<RecordingMeterSink>();
	auto track = std::make_shared<MeteredTrack>();
	GraphDesc desc;
	desc.nodes.push_back({NodeKind::OutputBus, 1, ChannelFormat::Stereo, nullptr});
	desc.nodes.push_back({NodeKind::Channel, 0, ChannelFormat::Stereo, track});
	desc.audio.push_back({1, 0});
	desc.stream = std::make_shared<PrefetchStream>();
	PrefetchChainDesc chain;
	chain.nodes = {1};
	chain.chain = link;
	chain.meters = sink;
	desc.chains.push_back(chain);
	CompiledGraph graph(desc, g_rate, g_frames);
	PrefetchStream& stream = *desc.stream;
	stream.setLead(4 * g_frames);

	int64_t position = 0;
	const auto play = [&](uint32_t frames)
	{
		const TransportSegment segment{0, frames, position};
		TransportBlock transport;
		transport.playing = true;
		transport.position = position;
		transport.segments = &segment;
		transport.segmentCount = 1;
		const gnubase::rt::ScopedRealtimeContext realtime;
		stream.begin(graph, transport, frames, g_rate);
		graph.process(frames, transport);
		stream.end(graph, frames, transport, position + frames, int64_t{1} << 40);
		position += frames;
	};
	const auto expect = [&](size_t count, float last)
	{
		REQUIRE(sink->count == count);
		if (count > 0)
			CHECK(sink->published[count - 1] == last);
	};

	play(g_frames);
	CHECK(sink->count == 0);
	work(stream, 4);
	expect(0, 0.0f);
	play(framesOf(1, true));
	expect(1, 64.0f);
	play(framesOf(2, true));
	expect(2, 128.0f);
	play(framesOf(3, true)); // 24 frames: the entry at 192 starts in this block
	expect(3, 192.0f);
	play(framesOf(4, true));
	expect(4, 256.0f);
	play(framesOf(5, true)); // partly ahead: the head is 320, 40 frames in
	expect(4, 256.0f);
	work(stream, 4);
	play(framesOf(6, true));
	expect(5, 344.0f);
	play(framesOf(7, true));
	expect(6, 408.0f);
	play(framesOf(8, true));
	expect(7, 472.0f);
	play(framesOf(9, true));
	expect(8, 536.0f);
}

TEST_CASE("a meter's reset while a chain runs ahead keeps the maxima of the blocks that play after it", "[unit]")
{
	MeteredChain chain;
	chain.signal->amplitude.store(0.8f);
	chain.play(0);
	LevelReading reading = chain.meter->read();
	REQUIRE(reading.channels == 2);
	CHECK(reading.peakMax[0] == Approx(0.8f).margin(0.01f));
	CHECK(reading.rmsMax[0] == Approx(0.8f).margin(0.02f));

	// Quiet blocks for longer than the RMS window, so only the maxima remember the loud block.
	chain.signal->amplitude.store(0.2f);
	int64_t position = g_frames;
	for (int block = 0; block < 10; ++block)
	{
		chain.play(position);
		position += g_frames;
	}
	work(*chain.stream, 4);
	(*chain.meter).reset();
	CHECK(chain.meter->read().peakMax[0] == 0.0f);
	CHECK(chain.meter->read().rmsMax[0] == 0.0f);

	for (int block = 1; block <= 4; ++block)
	{
		chain.play(position);
		position += g_frames;
		reading = chain.meter->read();
		CHECK(reading.peakMax[0] == Approx(0.2f).margin(0.01f));
		CHECK(reading.rmsMax[0] == Approx(0.2f).margin(0.02f));
		if (block == 1)
		{
			const LevelReading frame = chain.meter->readFrame();
			CHECK(frame.peak[0] == Approx(0.2f).margin(0.01f));
		}
	}
}

TEST_CASE("a stop starts the meters' windows over and drops what only ran ahead", "[unit]")
{
	MeteredChain chain;
	chain.signal->amplitude.store(0.1f);
	chain.play(0);
	CHECK(chain.meter->read().peakMax[0] == Approx(0.1f).margin(0.01f));

	chain.signal->amplitude.store(0.9f);
	work(*chain.stream, 4);
	chain.signal->amplitude.store(0.1f);
	int64_t position = 64;
	const int restarts = chain.sink->restarts;
	chain.play(position, g_frames, false); // stopped: the chain restarts in this block
	CHECK(chain.sink->restarts == restarts + 1);
	CHECK(chain.meter->read().peakMax[0] == Approx(0.1f).margin(0.01f));
	CHECK(chain.meter->read().rmsMax[0] == Approx(0.1f).margin(0.02f));

	chain.play(position);
	position += g_frames;
	CHECK(chain.meter->read().rms[0] < 0.2f);
	CHECK(chain.meter->read().rms[0] > 0.02f);
	for (int block = 0; block < 74; ++block)
	{
		chain.play(position);
		position += g_frames;
	}
	const LevelReading reading = chain.meter->read();
	CHECK(reading.peak[0] == Approx(0.1f).margin(0.01f));
	CHECK(reading.peakMax[0] == Approx(0.1f).margin(0.01f));
	CHECK(reading.rmsMax[0] == Approx(0.1f).margin(0.02f));
}

TEST_CASE("chains that run ahead play what they play in the device's blocks, however far ahead they get", "[unit]")
{
	const bool cycle = GENERATE(false, true);
	const int threads = GENERATE(0, 3);
	CAPTURE(cycle, threads);
	std::optional<gnubase::rt::WorkerPool> pool;
	if (threads > 0)
		pool.emplace(static_cast<size_t>(threads));
	Song plain(4);
	Song song(4);
	song.stream->setLead(1024);
	Player reference(plain, plain.compile(false));
	Player ahead(song, song.compile(true));
	ahead.pool = pool ? &*pool : nullptr;
	reference.right = ahead.right = cycle ? 1500 : 0;
	int most = 0;
	for (int b = 0; b < 300; ++b)
	{
		reference.block();
		ahead.block();
		work(*song.stream, (b * 7) % 11); // now none, now more than the four chains need for a block
		most = std::max(most, song.blocks() - plain.blocks());
	}
	CHECK(ahead.out[0] == reference.out[0]);
	CHECK(ahead.out[1] == reference.out[1]);
	CHECK(most > 4);
	CHECK(most <= 1024 / static_cast<int>(g_frames));
	CHECK(song.stream->dropouts() == 0);
}

TEST_CASE("prefetch threads give the same output as the audio thread alone", "[unit]")
{
	Song plain(6);
	Song song(6);
	song.stream->setLead(2048);
	song.stream->setPatient(true);
	Player reference(plain, plain.compile(false));
	Player ahead(song, song.compile(true));
	reference.right = ahead.right = 20000;
	{
		const PrefetchThreads threads(*song.stream, 3, g_frames / g_rate);
		for (int b = 0; b < 3000; ++b)
		{
			reference.block();
			ahead.block();
			// Another graph with the same chains, as an edit makes one: it may only play once no thread is at work in
			// the one before, and plays on from where the chains are.
			if (b % 100 == 50)
			{
				std::unique_ptr<CompiledGraph> next = song.compile(true);
				while (!song.stream->pause())
					std::this_thread::yield();
				std::swap(ahead.graph, next);
				ahead.block();
				reference.block();
			}
		}
		song.stream->detach();
	}
	CHECK(ahead.out[0] == reference.out[0]);
	CHECK(song.stream->dropouts() == 0);
}

TEST_CASE("a chain in blocks of other lengths loses and repeats nothing", "[unit]")
{
	Song song(1);
	song.stream->setLead(512);
	Player ahead(song, song.compile(true));
	ahead.right = 1000;
	std::vector<double> events;
	for (int b = 0; b < 200; ++b)
	{
		ahead.block(framesOf(b, true));
		for (const ProcessEvent& event : *song.played[0])
			events.push_back(event.parameterValue);
		work(*song.stream, b % 4);
	}
	// The source's events are the positions it played, every 50 frames of a cycle of 1000.
	REQUIRE(events.size() > 200);
	for (size_t i = 0; i < events.size(); ++i)
		REQUIRE(events[i] == static_cast<double>((i * 50) % 1000));
}

TEST_CASE("a stop and a locate drop what ran ahead, with a fade and not a click", "[unit]")
{
	Song song(1);
	song.stream->setLead(2048);
	Player ahead(song, song.compile(true));
	for (int b = 0; b < 20; ++b)
	{
		ahead.block();
		work(*song.stream, 100);
	}
	REQUIRE(song.stream->queued(*song.links[0]));
	const int before = song.blocks();
	const float smooth = largestStep(ahead.out[0], 256, ahead.out[0].size());

	SECTION("a stop: the inserts go on from there, in the device's blocks")
	{
		ahead.playing = false;
		const size_t stopped = ahead.out[0].size();
		for (int b = 0; b < 10; ++b)
		{
			ahead.block();
			work(*song.stream, 100);
		}
		CHECK(song.blocks() == before + 10);
		CHECK(!song.stream->queued(*song.links[0]));
		CHECK(largestStep(ahead.out[0], stopped - 1, stopped + 64) < 2.0f * smooth);
	}
	SECTION("a locate: they run ahead again from there")
	{
		ahead.position = 100000;
		ahead.block();
		REQUIRE(!song.played[0]->empty());
		CHECK((*song.played[0])[0].parameterValue == 100000.0);
		CHECK(song.blocks() == before + 1);
		work(*song.stream, 100);
		CHECK(song.stream->queued(*song.links[0]));
		ahead.block();
		REQUIRE(!song.played[0]->empty());
		CHECK((*song.played[0])[0].parameterValue == 100100.0);
	}
}

TEST_CASE("after a locate nothing is processed along the old timeline", "[unit]")
{
	// A prefetch thread that was past the check for the pause as the block with the locate began, also where the chain
	// barely keeps up, so that nothing is ahead.
	const int blocksAhead = GENERATE(100, 0);
	CAPTURE(blocksAhead);
	Song song(1);
	song.stream->setLead(2048);
	Player ahead(song, song.compile(true));
	for (int b = 0; b < 20; ++b)
	{
		ahead.block();
		work(*song.stream, blocksAhead);
	}
	REQUIRE(song.stream->queued(*song.links[0]) == (blocksAhead > 0));
	ahead.position = 100000;
	bool processed = true;
	ahead.beforeEnd = [&] { processed = ahead.graph->prefetchChain(); };
	ahead.block();
	CHECK(!processed);
	ahead.beforeEnd = nullptr;
	ahead.block();
	REQUIRE(!song.played[0]->empty());
	CHECK((*song.played[0])[0].parameterValue == 100100.0);
}

TEST_CASE("a chain runs ahead no further than its source has what it plays", "[unit]")
{
	Song song(2);
	song.stream->setLead(1024);
	song.sources[0]->there = 400;
	Player ahead(song, song.compile(true));
	ahead.block();
	work(*song.stream, 100);
	CHECK(song.stream->readTo(*song.links[0]) == 384);
	CHECK(song.stream->readTo(*song.links[1]) == ahead.position + 1024);
	for (int b = 0; b < 10; ++b) // the device's blocks go on without it
		ahead.block();
	CHECK(song.stream->readTo(*song.links[0]) == ahead.position);
	song.sources[0]->there = 100000;
	work(*song.stream, 100);
	CHECK(song.stream->readTo(*song.links[0]) == ahead.position + 1024);
}

TEST_CASE("events for the nodes behind a chain that went live come with the audio they belong to", "[unit]")
{
	Song song(1);
	song.stream->setLead(512);
	Player ahead(song, song.compile(true));
	ahead.block(24); // so that what ran ahead ends inside a block
	work(*song.stream, 100);
	ahead.block();
	std::unique_ptr<CompiledGraph> live = song.compile(true, false);
	REQUIRE(song.stream->pause());
	std::swap(ahead.graph, live);
	const int64_t until = song.stream->readTo(*song.links[0]);
	REQUIRE(until > ahead.position);
	size_t events = 0;
	for (int b = 0; b < 20; ++b)
	{
		const int64_t start = ahead.position;
		ahead.block(framesOf(b, true));
		for (const ProcessEvent& event : *song.sources[0]->direct)
		{
			CHECK(event.parameterValue == static_cast<double>(start + event.offset));
			CHECK(event.parameterValue >= static_cast<double>(until));
			++events;
		}
	}
	CHECK(events == static_cast<size_t>(((ahead.position - 1) / 50) - ((until - 1) / 50)));
}

TEST_CASE("a cycle that ends before what ran ahead jumps where it ends", "[unit]")
{
	Song song(1);
	song.stream->setLead(2048);
	Player ahead(song, song.compile(true));
	for (int b = 0; b < 10; ++b)
	{
		ahead.block();
		work(*song.stream, 100);
	}
	ahead.right = 1000; // playback is at 640, the chain at 2688
	std::vector<double> events;
	for (int b = 0; b < 20; ++b)
	{
		ahead.block();
		for (const ProcessEvent& event : *song.played[0])
			events.push_back(event.parameterValue);
		work(*song.stream, 100);
	}
	REQUIRE(events.size() > 20);
	for (size_t i = 0; i < events.size(); ++i)
		CHECK(events[i] == static_cast<double>((650 + (i * 50)) % 1000));
}

TEST_CASE("a chain that must be live plays out what ran ahead and goes on in the device's blocks", "[unit]")
{
	Song plain(2);
	Song song(2);
	song.stream->setLead(1024);
	Player reference(plain, plain.compile(false));
	Player ahead(song, song.compile(true));
	const auto play = [&](int blocks)
	{
		for (int b = 0; b < blocks; ++b)
		{
			reference.block();
			ahead.block();
			work(*song.stream, 100);
		}
	};
	play(10);
	REQUIRE(song.stream->queued(*song.links[1]));
	std::unique_ptr<CompiledGraph> live = song.compile(true, false);
	REQUIRE(song.stream->pause());
	std::swap(ahead.graph, live);
	play(30);
	CHECK(!song.stream->queued(*song.links[1]));
	CHECK(song.blocks() == plain.blocks());
	CHECK(ahead.out[0] == reference.out[0]);
}

TEST_CASE("another lead applies while playing, without a gap", "[unit]")
{
	Song plain(1);
	Song song(1);
	Player reference(plain, plain.compile(false));
	Player ahead(song, song.compile(true));
	for (const uint32_t lead : {1024U, 2048U, 256U, 0U, 512U})
	{
		song.stream->setLead(lead);
		for (int b = 0; b < 40; ++b)
		{
			reference.block();
			ahead.block();
			work(*song.stream, 100);
		}
		CHECK(song.blocks() - plain.blocks() == static_cast<int>(lead / g_frames));
	}
	CHECK(ahead.out[0] == reference.out[0]);
}

TEST_CASE("a chain whose thread takes too long plays silence and is counted, then goes on", "[unit]")
{
	Song song(1);
	song.stream->setLead(1024);
	Player ahead(song, song.compile(true));
	ahead.block();
	song.links[0]->claimed.store(true); // a thread that is processing the next block
	ahead.block();
	CHECK(song.stream->dropouts() == 1);
	CHECK(std::all_of(ahead.out[0].begin() + g_frames, ahead.out[0].end(), [](float s) { return s == 0.0f; }));
	song.links[0]->claimed.store(false);
	ahead.block();
	work(*song.stream, 100);
	ahead.block();
	CHECK(song.stream->dropouts() == 1);
	CHECK(ahead.out[0].back() != 0.0f);
	// It went on where playback is, not where the thread was.
	REQUIRE(!song.played[0]->empty());
	CHECK((*song.played[0])[0].parameterValue == 200.0);
}

TEST_CASE("the stream measures how long each prefetch thread processes", "[unit]")
{
	Song song(2);
	song.stream->setLead(1024);
	Player ahead(song, song.compile(true));
	ahead.block();
	CHECK(song.stream->threads() == 0);
	// The blocks of this song are short, so a clock with long ticks may measure none of them: count until it does.
	uint64_t busy = 0;
	while (busy == 0)
	{
		while (song.stream->work(1))
		{
		}
		busy = song.stream->takeBusyNanoseconds(1);
		ahead.block();
	}
	CHECK(song.stream->takeBusyNanoseconds(1) == 0); // taken
	CHECK(song.stream->takeBusyNanoseconds(0) == 0); // another thread's
	CHECK(song.stream->takeBusyNanoseconds(PrefetchStream::g_maxMeasuredThreads) == 0);

	// Looking for work that isn't there is no load.
	while (song.stream->work(1))
	{
	}
	static_cast<void>(song.stream->takeBusyNanoseconds(1));
	CHECK(!song.stream->work(1));
	CHECK(song.stream->takeBusyNanoseconds(1) == 0);
	{
		const PrefetchThreads threads(*song.stream, 3, g_frames / g_rate);
		CHECK(song.stream->threads() == 3);
	}
	CHECK(song.stream->threads() == 0);
	CHECK(song.stream->takeBusyNanoseconds(0) == 0); // ended threads leave nothing for later ones
}

TEST_CASE("a graph refuses a chain that something else plays into", "[unit]")
{
	Song song(1);
	GraphDesc desc;
	desc.stream = song.stream;
	for (int n = 0; n < 4; ++n)
		desc.nodes.push_back({NodeKind::Builtin, 0, ChannelFormat::Stereo, nullptr});
	desc.audio = {{0, 1}, {1, 2}, {3, 1}};
	{
		PrefetchChainDesc chain;
		chain.nodes = {0, 1};
		chain.chain = song.links[0];
		desc.chains.push_back(chain);
	}
	CHECK_THROWS_AS(CompiledGraph(desc, g_rate, g_frames), std::invalid_argument);
}

TEST_CASE("the highest level rides out stalls that the one below it doesn't", "[benchmark][realtime]")
{
	// An insert that stalls for 130 ms once a second: High is 85 ms ahead, Extra 171 ms.
	constexpr uint32_t block = 256;
	constexpr double seconds = 6.0;
	const auto dropouts = [&](PrefetchLevel level)
	{
		const auto stream = std::make_shared<PrefetchStream>();
		stream->setLead(prefetchFor(level, g_rate).latency());
		GraphDesc desc;
		desc.stream = stream;
		desc.nodes.push_back({NodeKind::OutputBus, 1, ChannelFormat::Stereo, nullptr});
		desc.nodes.push_back({NodeKind::ChannelSource, 0, ChannelFormat::Stereo, nullptr});
		desc.nodes.push_back({NodeKind::PluginSlot, 0, ChannelFormat::Stereo,
			std::make_shared<Stalling>(static_cast<int>(g_rate / block), std::chrono::milliseconds(130))});
		desc.audio = {{1, 2}, {2, 0}};
		PrefetchChainDesc chain;
		chain.nodes = {1, 2};
		chain.chain = std::make_shared<PrefetchChain>(2, 16384U);
		desc.chains.push_back(chain);
		const CompiledGraph graph(desc, g_rate, block);
		const PrefetchThreads threads(*stream, 1, block / g_rate);
		int64_t position = 0;
		auto next = std::chrono::steady_clock::now();
		for (int b = 0; b < static_cast<int>(seconds * g_rate / block); ++b)
		{
			const TransportSegment segment{0, block, position};
			TransportBlock transport;
			transport.playing = true;
			transport.position = position;
			transport.segments = &segment;
			transport.segmentCount = 1;
			position += block;
			stream->begin(graph, transport, block, g_rate);
			graph.process(block, transport);
			stream->end(graph, block, transport, position, int64_t{1} << 40);
			next += std::chrono::duration_cast<std::chrono::steady_clock::duration>(
				std::chrono::duration<double>(block / g_rate));
			std::this_thread::sleep_until(next);
		}
		stream->detach();
		return stream->dropouts();
	};
	const uint64_t high = dropouts(PrefetchLevel::High);
	const uint64_t extra = dropouts(PrefetchLevel::Extra);
	WARN("dropouts of " << block << " frames in " << seconds << " s: high " << high << ", extra " << extra);
	CHECK(extra < high);
}
