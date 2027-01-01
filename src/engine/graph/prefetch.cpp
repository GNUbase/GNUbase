// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/graph/prefetch.h"

#include "engine/graph/graph.h"
#include "engine/time/tempomap.h"
#include "platform/rt/denormals.h"
#include "platform/rt/realtime.h"

#include <algorithm>
#include <tuple>

namespace gnubase::engine::graph
{
	namespace
	{
		// How long a prefetch thread works without sleeping. On Linux RLIMIT_RTTIME ends a real-time thread that
		// never sleeps, as WorkerPool says.
		constexpr auto g_maxAwake = std::chrono::milliseconds(50);

		double tempoAt(const TransportBlock& transport, int64_t position, double sampleRate) noexcept
		{
			return transport.tempoMap != nullptr
				? transport.tempoMap->bpmAt(transport.tempoMap->toTicks(position, sampleRate))
				: transport.tempo;
		}
	}

	PrefetchRing::PrefetchRing(int channelCount, uint32_t frames)
		: channels(channelCount), capacity(frames),
		  samples(static_cast<size_t>(std::max(channelCount, 0)) * frames, 0.0f)
	{
	}

	PrefetchChain::PrefetchChain(int channelCount, uint32_t frames)
		: main(channelCount, frames), events(2 * g_maxEventsPerBlock)
	{
	}

	bool PrefetchStream::pause() noexcept
	{
		// Sequentially consistent, as in work: either this sees the thread at work or that sees the pause.
		m_paused.store(true, std::memory_order_seq_cst);
		return m_working.load(std::memory_order_seq_cst) == 0;
	}

	void PrefetchStream::begin(
		const CompiledGraph& graph, const TransportBlock& transport, uint32_t frames, double sampleRate) noexcept
	{
		m_sampleRate = sampleRate;
		// What the chains hold, also beyond the limit: a cycle that was set just now may jump before its end. And with
		// nothing ahead, what a thread may be processing now or may still take, up to the limit.
		const uint64_t next = m_next.load(std::memory_order_relaxed);
		const uint64_t limit = m_timeline.epoch == m_epoch.load(std::memory_order_relaxed) ? m_timeline.limit : 0;
		const uint64_t until = std::max(graph.prefetchHead(), limit);
		if (until <= next)
			return;
		const uint64_t expected = std::min<uint64_t>(frames, until - next);
		if (transport.playing && transport.countInFrames == 0 && transport.segmentCount > 0 &&
			transport.segments[0].offset == 0 &&
			transport.segments[0].position == m_timeline.origin + static_cast<int64_t>(next) &&
			transport.segments[0].frames >= expected)
			return;
		static_cast<void>(pause()); // end() writes a new timeline once none works along the old one
		m_epoch.fetch_add(1, std::memory_order_acq_rel);
	}

	void PrefetchStream::end(const CompiledGraph& graph, uint32_t frames, const TransportBlock& transport,
		int64_t position, int64_t steady, bool resume) noexcept
	{
		const uint64_t next = m_next.load(std::memory_order_relaxed) + frames;
		const CompiledGraph* const wanted = graph.prefetchChains() > 0 ? &graph : nullptr;
		Timeline timeline;
		timeline.sampleRate = m_sampleRate;
		timeline.block = transport;
		timeline.block.segments = nullptr;
		timeline.block.segmentCount = 0;
		timeline.block.position = 0;
		timeline.block.tempo = 0.0;
		timeline.limit = next;
		timeline.epoch = m_epoch.load(std::memory_order_relaxed);
		timeline.origin = position - static_cast<int64_t>(next);
		if (steady > 0 && transport.playing && transport.segmentCount > 0)
		{
			timeline.limit = next + static_cast<uint64_t>(steady);
			timeline.segment = transport.segments[transport.segmentCount - 1];
		}
		const auto flags = [](const Timeline& t)
		{
			const TransportSegment& s = t.segment;
			return std::make_tuple(t.limit, t.origin, t.sampleRate, t.block.click, t.block.cycle, t.block.discards,
				t.block.tempoMap, t.block.generation, s.recording, s.cycleLaps, s.arrangerJumps, s.locates, s.lapFrom,
				s.arrangerJumpFrom, s.punchedOut);
		};
		const bool standing =
			timeline.limit == next && m_timeline.limit <= next; // nothing to run ahead to, as before: the
		// chains may still hold frames along the old timeline
		if (wanted != m_graph || m_paused.load(std::memory_order_relaxed) ||
			(!standing && flags(timeline) != flags(m_timeline)))
		{
			if (pause())
			{
				m_graph = wanted;
				m_timeline = timeline;
				if (resume)
					m_paused.store(false, std::memory_order_seq_cst);
			}
		}
		m_next.store(next, std::memory_order_release);
		if (m_graph == nullptr || m_timeline.limit <= next || lead() == 0)
			return;
		if (const int sleeping = m_sleeping.exchange(0, std::memory_order_acq_rel); sleeping > 0)
			m_wake.release(sleeping);
	}

	void PrefetchStream::detach()
	{
		rt::assertNotRealtime("detaching the prefetch threads");
		while (!pause())
			std::this_thread::sleep_for(std::chrono::microseconds(100));
		m_graph = nullptr;
		m_timeline = Timeline();
		m_epoch.fetch_add(1, std::memory_order_acq_rel);
		// Past everything the chains have processed: they start again without a fade from it.
		m_next.fetch_add(uint64_t{1} << 32U, std::memory_order_acq_rel);
		m_paused.store(false, std::memory_order_seq_cst);
	}

	TransportBlock PrefetchStream::transportAt(
		uint64_t frame, uint32_t frames, TransportSegment& segment) const noexcept
	{
		segment = m_timeline.segment;
		segment.offset = 0;
		segment.frames = frames;
		segment.position = m_timeline.origin + static_cast<int64_t>(frame);
		segment.lap = false;
		TransportBlock block = m_timeline.block;
		block.playing = true;
		block.position = segment.position;
		block.segments = &segment;
		block.segmentCount = 1;
		block.recording = segment.recording;
		block.countInFrames = 0;
		block.tempo = tempoAt(block, block.position, m_timeline.sampleRate);
		return block;
	}

	TransportBlock PrefetchStream::partOf(const TransportBlock& transport, uint32_t offset,
		std::array<TransportSegment, g_partSegments>& segments) const noexcept
	{
		TransportBlock block = transport;
		block.segments = segments.data();
		block.segmentCount = 0;
		block.recording = false;
		for (size_t i = 0; i < transport.segmentCount && block.segmentCount < segments.size(); ++i)
		{
			TransportSegment segment = transport.segments[i];
			if (segment.offset + segment.frames <= offset)
				continue;
			const uint32_t played = offset > segment.offset ? offset - segment.offset : 0;
			segment.offset = segment.offset + played - offset;
			segment.frames -= played;
			segment.position += played;
			segment.lap = segment.lap && played == 0;
			block.recording = block.recording || segment.recording;
			segments.at(block.segmentCount++) = segment;
		}
		block.playing = block.segmentCount > 0;
		if (block.playing)
			block.position = segments.front().position;
		block.tempo = tempoAt(block, block.position, m_sampleRate);
		return block;
	}

	bool PrefetchStream::waitedTooLong(std::chrono::steady_clock::time_point start, double blockSeconds) const noexcept
	{
		return !m_patient.load(std::memory_order_relaxed) &&
			std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() > blockSeconds * 0.5;
	}

	bool PrefetchStream::queued(const PrefetchChain& chain) const noexcept
	{
		return chain.epoch.load(std::memory_order_acquire) == epoch() &&
			chain.head.load(std::memory_order_acquire) > next();
	}

	int64_t PrefetchStream::readTo(const PrefetchChain& chain) const noexcept
	{
		const uint64_t run = epoch();
		if (chain.epoch.load(std::memory_order_acquire) != run)
			return -1;
		const int64_t position = chain.position.load(std::memory_order_acquire);
		return chain.epoch.load(std::memory_order_acquire) == run && epoch() == run ? position : -1;
	}

	bool PrefetchStream::work(size_t thread) noexcept
	{
		const auto start = std::chrono::steady_clock::now();
		m_working.fetch_add(1, std::memory_order_seq_cst);
		const bool worked = !m_paused.load(std::memory_order_seq_cst) && m_graph != nullptr && m_graph->prefetchChain();
		if (worked && thread < m_busy.size())
		{
			const auto busy =
				std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start);
			m_busy[thread].fetch_add(static_cast<uint64_t>(busy.count()), std::memory_order_relaxed);
		}
		m_working.fetch_sub(1, std::memory_order_seq_cst);
		return worked;
	}

	void PrefetchStream::setThreads(size_t threads) noexcept
	{
		// What earlier ones did since the last block isn't the load of these.
		for (std::atomic<uint64_t>& busy : m_busy)
			busy.store(0, std::memory_order_relaxed);
		m_threads.store(threads, std::memory_order_relaxed);
	}

	void PrefetchStream::sleep() noexcept
	{
		// ponytail: what the audio thread leaves between the last look for work and this waits for its next block.
		m_sleeping.fetch_add(1, std::memory_order_acq_rel);
		m_wake.wait();
	}

	PrefetchThreads::PrefetchThreads(PrefetchStream& stream, size_t threads, double periodSeconds) : m_stream(stream)
	{
		m_stream.setThreads(threads);
		try
		{
			for (size_t i = 0; i < threads; ++i)
				m_threads.emplace_back([this, i, periodSeconds] { run(i, periodSeconds); });
		}
		catch (...)
		{
			stop();
			throw;
		}
	}

	PrefetchThreads::~PrefetchThreads()
	{
		stop();
	}

	void PrefetchThreads::stop() noexcept
	{
		m_stop.store(true, std::memory_order_seq_cst);
		m_stream.wakeAll(static_cast<int>(m_threads.size()));
		for (std::thread& thread : m_threads)
			thread.join();
		m_threads.clear();
		m_stream.setThreads(0);
	}

	void PrefetchThreads::run(size_t thread, double periodSeconds) noexcept
	{
		const rt::ScopedRealtimePriority priority(periodSeconds, rt::RealtimeRole::Ahead);
		while (!m_stop.load(std::memory_order_seq_cst))
		{
			const auto woken = std::chrono::steady_clock::now();
			bool worked = true;
			while (worked && !m_stop.load(std::memory_order_seq_cst) &&
				std::chrono::steady_clock::now() - woken < g_maxAwake)
			{
				// The audio thread's floating-point mode, so that the output is the same whoever processes a block.
				const rt::ScopedDenormalsDisabled denormals;
				const rt::ScopedRealtimeContext realtime;
				worked = m_stream.work(thread);
			}
			if (m_stop.load(std::memory_order_seq_cst))
				break;
			if (worked)
				std::this_thread::sleep_for(std::chrono::microseconds(50));
			else
				m_stream.sleep();
		}
	}
}
