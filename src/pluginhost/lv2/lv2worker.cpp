// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginhost/lv2/lv2worker.h"

#include <chrono>

namespace gnubase::pluginhost::lv2
{
	namespace
	{
		constexpr uint32_t g_ringSize = 1U << 18U; // bytes; a request may have half of it
		constexpr auto g_wait = std::chrono::seconds(1);
	}

	Messages::Messages(uint32_t capacity)
		: m_memory(capacity / sizeof(uint64_t)), m_message(capacity / sizeof(uint64_t) / 2),
		  m_ring(*m_indices, reinterpret_cast<std::byte*>(m_memory.data()), capacity)
	{
	}

	const std::byte* Messages::read(ipc::MessageHeader& header) noexcept
	{
		if (m_ring.tryRead(header, m_message.data(), m_message.size() * sizeof(uint64_t)) != ipc::ReadStatus::Ok)
			return nullptr;
		return reinterpret_cast<const std::byte*>(m_message.data());
	}

	Worker::Worker() : m_bell(ipc::Doorbell::create(m_word, "lv2-worker"))
	{
		m_feature = {this, [](LV2_Worker_Schedule_Handle self, uint32_t size, const void* data)
			{ return static_cast<Worker*>(self)->schedule(size, data); }};
		m_restoreFeature = {this, [](LV2_Worker_Schedule_Handle self, uint32_t size, const void* data)
			{
				auto* const worker = static_cast<Worker*>(self);
				if (worker->m_interface == nullptr)
					return LV2_WORKER_ERR_UNKNOWN;
				worker->work(size, data);
				return LV2_WORKER_SUCCESS;
			}};
	}

	Worker::~Worker()
	{
		stop();
	}

	void Worker::start()
	{
		if (m_interface != nullptr && !m_offline)
			m_thread = std::thread([this] { run(); });
	}

	void Worker::stop()
	{
		if (!m_thread.joinable())
			return;
		m_stopping = true;
		m_bell.ring();
		m_thread.join();
		m_stopping = false;
	}

	void Worker::attach(LilvInstance* instance)
	{
		stop();
		m_interface = instance != nullptr ? static_cast<const LV2_Worker_Interface*>(
												lilv_instance_get_extension_data(instance, LV2_WORKER__interface))
										  : nullptr;
		m_handle = instance != nullptr ? lilv_instance_get_handle(instance) : nullptr;
		if (m_interface == nullptr || m_interface->work == nullptr)
		{
			m_interface = nullptr;
			return;
		}
		m_requests = std::make_unique<Messages>(g_ringSize);
		m_responses = std::make_unique<Messages>(g_ringSize);
		start();
	}

	void Worker::setOffline(bool offline)
	{
		if (offline == m_offline)
			return;
		stop();
		if (m_interface != nullptr)
			workQueued();
		m_offline = offline;
		start();
	}

	LV2_Worker_Status Worker::schedule(uint32_t size, const void* data) noexcept
	{
		if (m_interface == nullptr)
			return LV2_WORKER_ERR_UNKNOWN;
		if (m_offline)
		{
			work(size, data);
			return LV2_WORKER_SUCCESS;
		}
		if (!m_requests->write(1, data, size))
			return LV2_WORKER_ERR_NO_SPACE;
		m_bell.ring();
		return LV2_WORKER_SUCCESS;
	}

	void Worker::work(uint32_t size, const void* data) noexcept
	{
		const auto respond = [](LV2_Worker_Respond_Handle self, uint32_t bytes, const void* answer)
		{
			return static_cast<Worker*>(self)->m_responses->write(1, answer, bytes) ? LV2_WORKER_SUCCESS
																					: LV2_WORKER_ERR_NO_SPACE;
		};
		m_interface->work(m_handle, respond, this, size, data);
	}

	void Worker::workQueued()
	{
		ipc::MessageHeader header;
		while (!m_stopping)
		{
			const std::byte* request = m_requests->read(header);
			if (request == nullptr)
				break;
			const std::scoped_lock lock(m_busy);
			work(header.size, request);
		}
	}

	void Worker::run()
	{
		while (!m_stopping)
		{
			const uint32_t seen = m_bell.value();
			workQueued();
			if (!m_stopping)
				m_bell.wait(seen, g_wait);
		}
	}

	void Worker::deliver() noexcept
	{
		if (m_interface == nullptr)
			return;
		ipc::MessageHeader header;
		while (const std::byte* answer = m_responses->read(header))
			if (m_interface->work_response != nullptr)
				m_interface->work_response(m_handle, header.size, answer);
		if (m_interface->end_run != nullptr)
			m_interface->end_run(m_handle);
	}
}
