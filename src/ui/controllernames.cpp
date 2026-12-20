// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/controllernames.h"

#include "engine/midi/controllernames.h"

#include <algorithm>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		bool hasNames(const std::string& type)
		{
			return std::find(engine::midi::g_controllerNameKinds.begin(), engine::midi::g_controllerNameKinds.end(),
					   type) != engine::midi::g_controllerNameKinds.end();
		}
	}

	ControllerNames::ControllerNames(EngineBinding& binding, std::function<void()> changed)
		: m_changed(std::move(changed))
	{
		m_subscriptions.push_back(
			binding.on("settings.changed", [this](const engine::Event& event) { take(event.data.at("values")); }));
		// The settings as they are now; a change that came before the answer wins.
		for (const char* key : {"midi.controllerNames", "midi.devices"})
			binding.send("settings.get", {{"key", key}},
				[this, key = std::string(key), alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					const bool known = key == "midi.devices" ? m_devicesKnown : m_namesKnown;
					if (!alive.expired() && result.ok() && !known)
						take({{key, result.value.at("value")}});
				});
	}

	void ControllerNames::take(const engine::Json& values)
	{
		bool changed = false;
		if (const auto names = values.find("midi.controllerNames"); names != values.end())
		{
			m_names = *names;
			m_namesKnown = true;
			changed = true;
		}
		if (const auto devices = values.find("midi.devices"); devices != values.end())
		{
			m_devices = *devices;
			m_devicesKnown = true;
			changed = true;
		}
		if (changed && m_changed)
			m_changed();
	}

	std::string ControllerNames::label(
		const std::string& type, int number, const std::string& device, bool standard) const
	{
		if (!hasNames(type))
			return {};
		return engine::midi::controllerLabel(
			m_names, engine::midi::deviceControllerNames(m_devices, device), type, number, standard);
	}

	std::string ControllerNames::name(const std::string& type, int number, const std::string& device) const
	{
		if (!hasNames(type))
			return {};
		return engine::midi::controllerName(
			m_names, engine::midi::deviceControllerNames(m_devices, device), type, number);
	}

	std::string ControllerNames::deviceOf(const engine::Json& project, uint64_t track)
	{
		for (const engine::Json& channel : project.value("channels", engine::Json::array()))
			if (channel.value("track", uint64_t{0}) == track)
				return channel.value("device", std::string());
		return {};
	}
}
