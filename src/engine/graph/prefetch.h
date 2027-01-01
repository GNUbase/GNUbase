// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/graph/events.h"
#include "engine/graph/processor.h"
#include "platform/rt/workerpool.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

// Anticipative processing in real time (#1866, docs/features/prefetch.md): threads of their own process the insert
// chains that no live input reaches ahead of the device, in the device's own blocks, and the graph plays them back from
// rings. Whatever isn't there in time is processed in the device's block, as without prefetching.
namespace gnubase::engine
{
	struct MeterPublication;
}

namespace gnubase::engine::graph
{
	class CompiledGraph;

	// ponytail: a part of a block has at most this many segments, more than a cycle of a few hundred frames makes.
	inline constexpr size_t g_partSegments = 32;

	// A ring of a chain's output: frames per channel, one channel after the other.
	struct PrefetchRing
	{
		PrefetchRing(int channelCount, uint32_t frames);

		const int channels;
		const uint32_t capacity;    // frames per channel
		std::vector<float> samples; // channels rings, one after the other
	};

	// The meters of a channel or bus whose chain runs ahead (#3209): what a block measured ahead is published when
	// the block plays, so meters show what is heard rather than what is rendered. The sink owns those measurements,
	// as the audio engine does; the graph only knows their slots.
	class MeterSink
	{
	public:
		virtual ~MeterSink() = default;
		// Prefetch thread: the publication that a block starting at frame measures into, in slot.
		virtual MeterPublication* beginMeters(uint64_t frame, uint64_t& slot) noexcept = 0;
		// Prefetch thread: the slot's publication is complete.
		virtual void endMeters(uint64_t slot) noexcept = 0;
		// Audio thread: publishes, in order, what measured ahead whose frames start before end.
		virtual void publishMeters(uint64_t end) noexcept = 0;
		// Audio thread, while nothing measures: the chain restarts, so what ran ahead is dropped and the meters'
		// windows start over.
		virtual void restartMeters() noexcept = 0;
	};

	// What one chain has processed ahead: its main output, its events and its state, by stream frame. The engine keeps
	// it across graph rebuilds, so a new graph plays on from where the chain is. Whoever processes the chain or
	// restarts it holds claimed meanwhile; the audio thread's side reads the frames below head without it.
	struct PrefetchChain
	{
		PrefetchChain(int channelCount, uint32_t frames);

		struct Event
		{
			uint64_t frame = 0;
			ProcessEvent event;
			bool instrument = false; // from the chain's instrumentMade, not its made
		};

		PrefetchRing main;
		std::vector<Event> events; // a ring too
		std::atomic<bool> claimed{false};
		std::atomic<uint64_t> head{0};     // the stream frame after the last one processed
		std::atomic<uint64_t> epoch{0};    // PrefetchStream::epoch() that its frames are for
		std::atomic<int64_t> position{-1}; // the project position after the last one, or -1 while playback stood
		std::atomic<uint64_t> eventsHead{0};
		std::atomic<uint64_t> eventsTail{0};
	};

	// One of a chain's outputs: a node of the chain and the ring its frames go to, for the live side or a chain that
	// reads them.
	struct PrefetchOutput
	{
		int node = 0;
		std::shared_ptr<PrefetchRing> ring;
	};

	// Where a chain is in a graph: its nodes, which run ahead together in processing order. Nodes outside read its
	// outputs through the rings of outputs, or the main ring for its last node when outputs is empty.
	struct PrefetchChainDesc
	{
		std::vector<int> nodes;
		std::shared_ptr<PrefetchChain> chain;
		// Whether it may run ahead. Otherwise it plays what it has processed ahead and then goes on in the device's
		// blocks, as a chain does whose channel starts monitoring.
		bool ahead = true;
		// Events that a processor of the chain leaves for one behind it, outside the graph's connections: made is what
		// it leaves in each block, and the graph hands them over in played with the audio they belong to. Or none.
		std::shared_ptr<const EventBuffer> made = nullptr;
		std::shared_ptr<EventBuffer> played = nullptr;
		// Events that a processor of a chain that isn't ahead leaves for nodes behind it that read them as they are. In
		// a block that still plays what ran ahead they are kept in line with the audio: they come as much later, and
		// there are none where the chain has nothing to process.
		std::shared_ptr<EventBuffer> direct = nullptr;
		// What the chain's instrument played (InstrumentChannel::played), made in each block and played at the frames
		// where it is heard, for midi.capture (#3209), as made and played are for the chain's events.
		std::shared_ptr<const EventBuffer> instrumentMade = nullptr;
		std::shared_ptr<EventBuffer> instrumentPlayed = nullptr;
		uint64_t channel = 0; // the channel whose chain this is, the bus's id, or 0 for the metronome
		// Where the chain's nodes write their output for the live side or another chain. Empty: the chain's last node
		// writes to the chain's main ring.
		std::vector<PrefetchOutput> outputs;
		// The channel's or bus's meters, which publish the measurements of blocks that ran ahead when they play.
		std::shared_ptr<MeterSink> meters;
	};

	// The device's stream as the prefetch threads see it: which frame plays next, where the transport will be from
	// there on, and the graph whose chains run ahead.
	//
	// The audio thread changes the graph and the timeline only while no prefetch thread is at work: pause() keeps new
	// work from starting and says whether none is left. It never waits for that: it plays on as before and tries
	// again in its next block.
	class PrefetchStream
	{
	public:
		// More prefetch threads than this work, but aren't measured.
		static constexpr size_t g_maxMeasuredThreads = 64;

		// Command thread: how many frames ahead of the device the chains run; 0 for none. Applies at once: a shorter
		// lead lets the chains wait until the device has caught up.
		void setLead(uint32_t frames) noexcept { m_lead.store(frames, std::memory_order_relaxed); }
		uint32_t lead() const noexcept { return m_lead.load(std::memory_order_relaxed); }

		// How long the audio thread's side waits for a prefetch thread that is just processing the frames it needs,
		// before it plays silence: half the block's duration, or with patient, for tests, as long as it takes.
		void setPatient(bool patient) noexcept { m_patient.store(patient, std::memory_order_relaxed); }

		// Any thread: the blocks of a chain that played silence, as that wait took too long.
		uint64_t dropouts() const noexcept { return m_dropouts.load(std::memory_order_relaxed); }

		// Audio thread: whether the prefetch threads have a graph. It stays alive until pause() succeeded.
		bool attached() const noexcept { return m_graph != nullptr; }
		// Audio thread: no new work starts until end() resumes it. Returns whether none is left either.
		bool pause() noexcept;
		// Audio thread, before graph processes a block that plays at transport, at the project's sample rate:
		// finds whether playback goes on where the chains expected it. If not, as after a stop or a locate, they
		// start again there.
		void begin(
			const CompiledGraph& graph, const TransportBlock& transport, uint32_t frames, double sampleRate) noexcept;
		// Audio thread, after it: the next block starts at the project position, and playback goes on from there for
		// steady frames, at least, without a jump, a stop or a change of recording. graph is the one that played;
		// resume false keeps the work paused.
		void end(const CompiledGraph& graph, uint32_t frames, const TransportBlock& transport, int64_t position,
			int64_t steady, bool resume = true) noexcept;

		// Off the audio thread, once it has stopped: waits for the work to end and forgets the graph and what the
		// chains have processed ahead.
		void detach();

		// The graph's side: the stream frame the next block starts at, and which run of playback the chains' frames
		// must be for.
		uint64_t next() const noexcept { return m_next.load(std::memory_order_acquire); }
		uint64_t epoch() const noexcept { return m_epoch.load(std::memory_order_acquire); }
		// The frame up to which transportAt holds, and the epoch it holds for: after a jump another one than epoch(),
		// until end() has written the new timeline.
		uint64_t limit() const noexcept { return m_timeline.limit; }
		uint64_t timelineEpoch() const noexcept { return m_timeline.epoch; }
		// The transport for a block that starts at a stream frame below limit(). segment is its only segment.
		TransportBlock transportAt(uint64_t frame, uint32_t frames, TransportSegment& segment) const noexcept;
		// Audio thread's side: the part of the block at transport from offset on, with its segments in segments.
		TransportBlock partOf(const TransportBlock& transport, uint32_t offset,
			std::array<TransportSegment, g_partSegments>& segments) const noexcept;
		// Audio thread's side: whether a wait for a prefetch thread that began at start is over (setPatient).
		bool waitedTooLong(std::chrono::steady_clock::time_point start, double blockSeconds) const noexcept;
		void dropped() noexcept { m_dropouts.fetch_add(1, std::memory_order_relaxed); }

		// Command thread: whether the chain has processed frames that haven't played.
		bool queued(const PrefetchChain& chain) const noexcept;
		// Any thread: the project position the chain has got to, or -1 while playback stands or has just gone
		// elsewhere.
		int64_t readTo(const PrefetchChain& chain) const noexcept;

		// A prefetch thread, by its number: processes a block of the chain that is furthest behind. False if there is
		// nothing to do.
		bool work(size_t thread = 0) noexcept;
		// A prefetch thread: sleeps until the audio thread has played a block, or wakeAll.
		void sleep() noexcept;
		void wakeAll(int threads) noexcept { m_wake.release(threads); }

		// PrefetchThreads, while none of them works: how many do for the stream. Any thread reads it.
		void setThreads(size_t threads) noexcept;
		size_t threads() const noexcept { return m_threads.load(std::memory_order_relaxed); }
		// Audio thread: how long a thread has processed blocks since the last call, for the performance data (#3209). A
		// block counts when it is done.
		uint64_t takeBusyNanoseconds(size_t thread) noexcept
		{
			return thread < m_busy.size() ? m_busy[thread].exchange(0, std::memory_order_relaxed) : 0;
		}

	private:
		// Playback without a jump: project position origin + frame at each stream frame below limit.
		struct Timeline
		{
			uint64_t limit = 0;
			uint64_t epoch = 0;
			int64_t origin = 0;
			TransportBlock block{};     // the flags of its blocks; no segments
			TransportSegment segment{}; // and of their segments
			double sampleRate = 48000.0;
		};
		// Written by the audio thread while no work runs (pause).
		const CompiledGraph* m_graph = nullptr;
		Timeline m_timeline;

		double m_sampleRate = 48000.0; // audio thread: the project's, of the block that plays
		std::atomic<uint32_t> m_lead{0};
		std::atomic<bool> m_patient{false};
		std::atomic<uint64_t> m_next{0};
		std::atomic<uint64_t> m_epoch{1};
		std::atomic<uint64_t> m_dropouts{0};
		std::atomic<bool> m_paused{false};
		std::atomic<int> m_working{0};
		std::atomic<int> m_sleeping{0};
		std::atomic<size_t> m_threads{0};
		std::array<std::atomic<uint64_t>, g_maxMeasuredThreads> m_busy{};
		rt::Semaphore m_wake;
	};

	// The threads that work for a stream. They get real-time priority below the audio thread's and its workers'
	// where the OS lets them; without it they run at normal priority, as their lead absorbs what that costs.
	class PrefetchThreads
	{
	public:
		// Starts them, for a device with blocks of periodSeconds. Throws std::system_error if one can't be started.
		PrefetchThreads(PrefetchStream& stream, size_t threads, double periodSeconds);
		~PrefetchThreads(); // ends them, each after the block it is processing
		PrefetchThreads(const PrefetchThreads&) = delete;
		PrefetchThreads& operator=(const PrefetchThreads&) = delete;

	private:
		void run(size_t thread, double periodSeconds) noexcept;
		void stop() noexcept;

		PrefetchStream& m_stream;
		std::atomic<bool> m_stop{false};
		std::vector<std::thread> m_threads;
	};
}
