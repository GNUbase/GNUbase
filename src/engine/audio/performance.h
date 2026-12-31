// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gnubase::engine
{
	// What the performance monitor shows (#24, #45). Loads are the share of a block's duration spent processing it:
	// 1 means processing took exactly as long as the block plays, above 1 the device would drop out.
	struct PerformanceData
	{
		static constexpr size_t g_maxThreads = 64;

		double load = 0.0;        // the processing load, averaged over about a third of a second
		double peak = 0.0;        // the highest load of a single block since the last reset
		uint64_t overloads = 0;   // blocks with a load above 1 since the last reset
		uint64_t cycles = 0;      // blocks processed since the last reset
		double busySeconds = 0.0; // how long processing them took, and how long they play
		double blockSeconds = 0.0;
		// The period jitter (#3335): how far the time between the starts of two blocks is off the time the first one
		// plays, in seconds, averaged like load, and the most since the last reset.
		double jitter = 0.0;
		double maxJitter = 0.0;
		size_t threads = 0;                            // processing threads, the audio thread first
		std::array<double, g_maxThreads> threadLoad{}; // per thread, averaged like load

		// The load of all blocks since the last reset together.
		double average() const { return blockSeconds > 0.0 ? busySeconds / blockSeconds : 0.0; }
	};

	// Turns the time of every processed block into PerformanceData. Audio thread; nothing allocates.
	class PerformanceMeter
	{
	public:
		// A block that plays for blockSeconds starts at this time of a steady clock. Returns its period jitter in
		// seconds, 0 for the first one.
		double started(double atSeconds, double blockSeconds) noexcept;
		// The device stopped: the time until the next block isn't jitter.
		void stopped() noexcept { m_nextStart = -1.0; }

		// One block: how long processing took, how long the block plays, and how long each thread worked on it.
		void cycle(double busySeconds, double blockSeconds, const double* threadSeconds, size_t threads) noexcept;

		// Starts a new measurement: clears the peak, the overloads and the cycle count.
		void reset() noexcept;

		// Goes on with the peak, the overloads and the cycle count of an earlier measurement, e.g. of the device
		// before it restarted.
		void resume(const PerformanceData& earlier) noexcept;

		const PerformanceData& data() const { return m_data; }

	private:
		PerformanceData m_data;
		double m_nextStart = -1.0; // when the next block is due, or -1
	};

	// A stretch of the load over time (#3335): the blocks of about PerformanceHistory::g_sliceSeconds.
	struct PerformanceSlice
	{
		double seconds = 0.0; // how long its blocks play
		double load = 0.0;    // their load together
		double peak = 0.0;    // the load of the block with the highest
		double jitter = 0.0;  // the highest period jitter, in seconds
		uint32_t overloads = 0;
	};

	// The load over the last minute, or more with blocks longer than a slice, which the audio thread writes and one or
	// more other threads read. Slices are counted from 0 on, across resets and devices, so that a reader takes only
	// those it doesn't have yet.
	class PerformanceHistory
	{
	public:
		static constexpr size_t g_capacity = 1200;
		static constexpr double g_sliceSeconds = 0.05;

		// Audio thread, or another while no block runs: one block, and the dropouts since the one before, its own
		// overload included.
		void add(double busySeconds, double blockSeconds, double jitterSeconds, uint32_t overloads) noexcept;

		// How many slices there have been.
		uint64_t end() const noexcept { return m_end.load(std::memory_order_acquire); }
		// The slices from first up to the one before last, which end() returned, without those that are gone: the
		// newest g_capacity - 1 at most.
		std::vector<PerformanceSlice> since(uint64_t first, uint64_t last) const;

	private:
		struct Slot
		{
			std::atomic<float> seconds{0.0F};
			std::atomic<float> load{0.0F};
			std::atomic<float> peak{0.0F};
			std::atomic<float> jitter{0.0F};
			std::atomic<uint32_t> overloads{0};
		};

		std::array<Slot, g_capacity> m_slots;
		std::atomic<uint64_t> m_end{0};
		PerformanceSlice m_open; // audio thread: the slice that isn't full yet; load is its blocks' processing time
	};

	// The load of one plugin (#3335): the share of the blocks' duration that a thread spent on it, averaged like
	// PerformanceData::load, and the highest of a block. For a plugin in a host process that includes the wait for it.
	class PluginLoad
	{
	public:
		// The thread that processes the plugin's block. Real-time safe.
		void add(double busySeconds, double blockSeconds) noexcept;

		// Any thread.
		double load() const noexcept { return m_load.load(std::memory_order_relaxed); }
		double peak() const noexcept
		{
			return m_reset.load(std::memory_order_acquire) ? 0.0 : m_peak.load(std::memory_order_relaxed);
		}
		// Any thread: the peak starts over with the next block.
		void reset() noexcept { m_reset.store(true, std::memory_order_release); }

	private:
		std::atomic<double> m_load{0.0};
		std::atomic<double> m_peak{0.0};
		std::atomic<bool> m_reset{false};
	};
}
