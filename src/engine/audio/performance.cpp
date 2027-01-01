// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/performance.h"

#include <algorithm>
#include <cmath>

namespace gnubase::engine
{
	namespace
	{
		constexpr double g_averageSeconds = 0.3; // how long the load average takes to follow a change

		// How much a block that long moves an average.
		double weightOf(double blockSeconds) noexcept
		{
			return std::min(1.0, blockSeconds / g_averageSeconds);
		}
	}

	double PerformanceMeter::started(double atSeconds, double blockSeconds) noexcept
	{
		const double jitter = m_nextStart < 0.0 ? 0.0 : std::abs(atSeconds - m_nextStart);
		if (m_nextStart >= 0.0)
		{
			m_data.jitter += (jitter - m_data.jitter) * weightOf(blockSeconds);
			m_data.maxJitter = std::max(m_data.maxJitter, jitter);
		}
		m_nextStart = atSeconds + blockSeconds;
		return jitter;
	}

	void PerformanceMeter::cycle(
		double busySeconds, double blockSeconds, const double* threadSeconds, size_t threads) noexcept
	{
		if (blockSeconds <= 0.0)
			return;
		const double load = busySeconds / blockSeconds;
		const double weight = weightOf(blockSeconds);
		m_data.load += (load - m_data.load) * weight;
		m_data.peak = std::max(m_data.peak, load);
		if (load > 1.0)
			++m_data.overloads;
		++m_data.cycles;
		m_data.busySeconds += busySeconds;
		m_data.blockSeconds += blockSeconds;

		m_data.threads = std::min(threads, PerformanceData::g_maxThreads);
		for (size_t t = 0; t < m_data.threads; ++t)
			m_data.threadLoad[t] += ((threadSeconds[t] / blockSeconds) - m_data.threadLoad[t]) * weight;
	}

	double PerformanceData::prefetchLoad() const
	{
		double sum = 0.0;
		for (size_t t = 0; t < prefetchThreads; ++t)
			sum += prefetchThreadLoad[t];
		return prefetchThreads > 0 ? sum / static_cast<double>(prefetchThreads) : 0.0;
	}

	double PerformanceMeter::prefetched(
		double blockSeconds, const double* threadSeconds, size_t threads, uint64_t dropouts) noexcept
	{
		m_data.prefetchDropouts += dropouts;
		if (blockSeconds <= 0.0)
			return 0.0;
		const double weight = weightOf(blockSeconds);
		m_data.prefetchThreads = std::min(threads, PerformanceData::g_maxThreads);
		double sum = 0.0;
		for (size_t t = 0; t < m_data.prefetchThreads; ++t)
		{
			const double load = threadSeconds[t] / blockSeconds;
			sum += load;
			m_data.prefetchThreadLoad[t] += (load - m_data.prefetchThreadLoad[t]) * weight;
		}
		// Threads that come back later start from nothing.
		for (size_t t = m_data.prefetchThreads; t < PerformanceData::g_maxThreads; ++t)
			m_data.prefetchThreadLoad[t] = 0.0;
		return m_data.prefetchThreads > 0 ? sum / static_cast<double>(m_data.prefetchThreads) : 0.0;
	}

	void PerformanceMeter::reset() noexcept
	{
		m_data.peak = 0.0;
		m_data.overloads = 0;
		m_data.cycles = 0;
		m_data.busySeconds = 0.0;
		m_data.blockSeconds = 0.0;
		m_data.maxJitter = 0.0;
		m_data.prefetchDropouts = 0;
	}

	void PerformanceMeter::resume(const PerformanceData& earlier) noexcept
	{
		m_data.peak = earlier.peak;
		m_data.overloads = earlier.overloads;
		m_data.cycles = earlier.cycles;
		m_data.busySeconds = earlier.busySeconds;
		m_data.blockSeconds = earlier.blockSeconds;
		m_data.maxJitter = earlier.maxJitter;
		m_data.prefetchDropouts = earlier.prefetchDropouts;
	}

	void PerformanceHistory::add(double busySeconds, double blockSeconds, double jitterSeconds, uint32_t overloads,
		double prefetchLoad, uint32_t prefetchDropouts) noexcept
	{
		m_open.seconds += blockSeconds;
		m_open.load += busySeconds;
		if (blockSeconds > 0.0)
			m_open.peak = std::max(m_open.peak, busySeconds / blockSeconds);
		m_open.jitter = std::max(m_open.jitter, jitterSeconds);
		m_open.overloads += overloads;
		m_open.prefetchLoad += prefetchLoad * blockSeconds;
		m_open.prefetchDropouts += prefetchDropouts;
		// Block durations add up to a slice only to within rounding.
		if (m_open.seconds < g_sliceSeconds * (1.0 - 1e-9))
			return;
		// Released, so that a reader that sees any of these sees m_end as it was before them (since).
		const uint64_t end = m_end.load(std::memory_order_relaxed);
		Slot& slot = m_slots[end % g_capacity];
		slot.seconds.store(static_cast<float>(m_open.seconds), std::memory_order_release);
		slot.load.store(static_cast<float>(m_open.load / m_open.seconds), std::memory_order_release);
		slot.peak.store(static_cast<float>(m_open.peak), std::memory_order_release);
		slot.jitter.store(static_cast<float>(m_open.jitter), std::memory_order_release);
		slot.overloads.store(m_open.overloads, std::memory_order_release);
		slot.prefetchLoad.store(static_cast<float>(m_open.prefetchLoad / m_open.seconds), std::memory_order_release);
		slot.prefetchDropouts.store(m_open.prefetchDropouts, std::memory_order_release);
		m_end.store(end + 1, std::memory_order_release);
		m_open = PerformanceSlice();
	}

	std::vector<PerformanceSlice> PerformanceHistory::since(uint64_t first, uint64_t last) const
	{
		// The oldest one that isn't written over while the audio thread writes the one at end.
		const auto oldest = [](uint64_t end) { return end >= g_capacity ? end - g_capacity + 1 : 0; };
		first = std::min(std::max(first, oldest(last)), last);
		std::vector<PerformanceSlice> slices;
		slices.reserve(last - first);
		for (uint64_t i = first; i < last; ++i)
		{
			const Slot& slot = m_slots[i % g_capacity];
			slices.push_back({slot.seconds.load(std::memory_order_acquire), slot.load.load(std::memory_order_acquire),
				slot.peak.load(std::memory_order_acquire), slot.jitter.load(std::memory_order_acquire),
				slot.overloads.load(std::memory_order_acquire), slot.prefetchLoad.load(std::memory_order_acquire),
				slot.prefetchDropouts.load(std::memory_order_acquire)});
		}
		// The audio thread went on meanwhile.
		const uint64_t gone = std::min(std::max(first, oldest(end())), last) - first;
		slices.erase(slices.begin(), slices.begin() + static_cast<std::ptrdiff_t>(gone));
		return slices;
	}

	void PluginLoad::add(double busySeconds, double blockSeconds) noexcept
	{
		if (blockSeconds <= 0.0)
			return;
		const double load = busySeconds / blockSeconds;
		const double average = m_load.load(std::memory_order_relaxed);
		m_load.store(average + ((load - average) * weightOf(blockSeconds)), std::memory_order_relaxed);
		const bool reset = m_reset.load(std::memory_order_acquire);
		if (reset || load > m_peak.load(std::memory_order_relaxed))
			m_peak.store(load, std::memory_order_relaxed);
		if (reset)
			m_reset.store(false, std::memory_order_release); // after the new peak, so that nobody reads the old one
	}
}
