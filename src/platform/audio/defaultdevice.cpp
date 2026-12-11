// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/audio/defaultdevice.h"

#include "platform/log.h"

#include <utility>

namespace gnubase::audio
{
	DefaultDevices::DefaultDevices(DefaultDeviceHal& hal, DefaultDeviceHal::Post post, void* context)
		: m_hal(hal), m_post(post), m_postContext(context)
	{
		for (const DefaultDirection direction : {DefaultDirection::Output, DefaultDirection::Input})
			if (!m_hal.listen(direction, &DefaultDevices::notified, this))
				logging::warning("The default audio {} device can't be followed: its changes aren't reported",
					direction == DefaultDirection::Output ? "output" : "input");
	}

	uint32_t DefaultDevices::current()
	{
		const uint32_t output = m_hal.defaultDevice(DefaultDirection::Output);
		return output != 0 ? output : m_hal.defaultDevice(DefaultDirection::Input);
	}

	void DefaultDevices::subscribe(const void* key, uint32_t opened, std::function<void()> changed)
	{
		{
			const std::scoped_lock lock(m_mutex);
			m_subscribers[key] = Subscriber{opened, std::move(changed)};
		}
		m_post(m_postContext);
	}

	void DefaultDevices::unsubscribe(const void* key)
	{
		const std::scoped_lock lock(m_mutex);
		m_subscribers.erase(key);
	}

	void DefaultDevices::deliver()
	{
		const uint32_t now = current();
		const std::scoped_lock lock(m_mutex);
		for (auto it = m_subscribers.begin(); it != m_subscribers.end();)
		{
			Subscriber& subscriber = it->second;
			if (subscriber.opened == now || subscriber.told)
			{
				++it;
				continue;
			}
			subscriber.told = true;
			const void* key = it->first;
			const std::function<void()> changed = subscriber.changed; // calling it may unsubscribe it
			changed();
			it = m_subscribers.upper_bound(key);
		}
	}

	void DefaultDevices::notified(void* context) noexcept
	{
		const auto* devices = static_cast<const DefaultDevices*>(context);
		devices->m_post(devices->m_postContext);
	}
}
