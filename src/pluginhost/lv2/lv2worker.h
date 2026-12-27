// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ipc/doorbell.h"
#include "ipc/rings.h"

#include <lilv/lilv.h>
#include <lv2/worker/worker.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace gnubase::pluginhost::lv2
{
	// Messages between the main or the worker thread and the audio thread, in memory of this process.
	class Messages
	{
	public:
		explicit Messages(uint32_t capacity);

		// Producer. False if there is no room.
		bool write(uint16_t type, const void* data, uint32_t size) noexcept
		{
			return m_ring.tryWrite(type, 0, data, size);
		}
		// Consumer. Null if there is none; the bytes stay until the next call.
		const std::byte* read(ipc::MessageHeader& header) noexcept;

	private:
		std::vector<uint64_t> m_memory; // for its alignment
		std::vector<uint64_t> m_message;
		std::unique_ptr<ipc::RingIndices> m_indices = std::make_unique<ipc::RingIndices>();
		ipc::MessageRing m_ring;
	};

	// LV2's worker extension: work that a plugin asks for in run() and that may take its time, such as loading a
	// sample, runs on a thread of its own, and what it answers comes back into the plugin's audio thread. Offline the
	// work runs at once, so that a render doesn't depend on how fast the thread is.
	class Worker
	{
	public:
		Worker();
		~Worker();
		Worker(const Worker&) = delete;
		Worker& operator=(const Worker&) = delete;
		Worker(Worker&&) = delete;
		Worker& operator=(Worker&&) = delete;

		// For the plugin, from instantiation on.
		LV2_Worker_Schedule* feature() { return &m_feature; }
		// For restoring the state, with busy() held: runs the work at once.
		LV2_Worker_Schedule* restoreFeature() { return &m_restoreFeature; }

		// [main, not processing] The plugin's side; a null instance ends the work. Drops what is still queued.
		void attach(LilvInstance* instance);
		// [main, not processing] Finishes what is queued first.
		void setOffline(bool offline);
		// [main] Whether schedule() runs the work at once.
		bool offline() const noexcept { return m_offline; }

		// [audio] After run(), or [main] while run() can't come: hands the plugin the answers that are in.
		void deliver() noexcept;

		// Held by the thread while it works: the main thread takes it for calls that must not come at the same time:
		// activating, deactivating and restoring the state.
		std::mutex& busy() { return m_busy; }

	private:
		LV2_Worker_Status schedule(uint32_t size, const void* data) noexcept;
		void work(uint32_t size, const void* data) noexcept;
		void workQueued();
		void run();
		void start();
		void stop();

		LV2_Worker_Schedule m_feature{};
		LV2_Worker_Schedule m_restoreFeature{};
		const LV2_Worker_Interface* m_interface = nullptr;
		LV2_Handle m_handle = nullptr;
		bool m_offline = false;
		std::unique_ptr<Messages> m_requests;
		std::unique_ptr<Messages> m_responses;
		std::mutex m_busy;
		std::atomic<uint32_t> m_word{0};
		ipc::Doorbell m_bell;
		std::atomic<bool> m_stopping{false};
		std::thread m_thread;
	};
}
