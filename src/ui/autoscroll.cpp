// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/autoscroll.h"

#include <utility>

namespace gnubase::ui
{
	AutoScroll::AutoScroll(EngineBinding& binding, std::string key, std::function<void()> changed)
		: m_binding(binding), m_key(std::move(key)), m_notify(std::move(changed))
	{
		m_changed.emplace(binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				const engine::Json& values = event.data.at("values");
				if (const auto value = values.find(m_key); value != values.end() && m_sent == 0)
				{
					m_known = true;
					take(*value);
				}
			}));
		binding.send("settings.get", {{"key", m_key}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_known)
					take(result.value.at("value"));
			});
	}

	void AutoScroll::setOn(bool on)
	{
		m_on = on;
		send();
	}

	void AutoScroll::setMode(AutoScrollMode mode)
	{
		m_mode = mode;
		send();
	}

	void AutoScroll::setSuspendWhenEditing(bool suspend)
	{
		m_suspendWhenEditing = suspend;
		send();
	}

	void AutoScroll::take(const engine::Json& value)
	{
		m_on = value.value("on", false);
		m_mode = value.value("mode", std::string("page")) == "stationary" ? AutoScrollMode::Stationary
																		  : AutoScrollMode::Page;
		m_suspendWhenEditing = value.value("suspendWhenEditing", false);
		m_notify();
	}

	void AutoScroll::send()
	{
		m_known = true;
		++m_sent;
		const char* mode = m_mode == AutoScrollMode::Stationary ? "stationary" : "page";
		m_binding.send("settings.set",
			{{"key", m_key}, {"value", {{"on", m_on}, {"mode", mode}, {"suspendWhenEditing", m_suspendWhenEditing}}}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result&)
			{
				if (!alive.expired())
					--m_sent;
			});
	}
}
