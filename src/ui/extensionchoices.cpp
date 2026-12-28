// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/extensionchoices.h"

#include "plugin/extensions.h"

#include <algorithm>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	ExtensionChoices::ExtensionChoices(EngineBinding& binding, std::function<void()> changed)
		: m_binding(binding), m_changed(std::move(changed))
	{
		for (const char* event : {"plugins.changed", "plugins.scanned", "project.reset"})
			m_subscriptions.push_back(m_binding.on(event, [this](const engine::Event&) { read(); }));
		read();
	}

	void ExtensionChoices::read()
	{
		m_binding.send("plugins.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_installed.clear();
				for (const Json& plugin : result.value.at("plugins"))
				{
					const Json& features = plugin.at("features");
					if (std::find(features.begin(), features.end(), plugin::g_randomAccessFeature) != features.end() &&
						plugin.at("hidden") != true && plugin.at("blocklisted") != true)
						m_installed.push_back({plugin.at("id").get<std::string>(), plugin.at("name").get<std::string>(),
							plugin.value("format", std::string())});
				}
				m_changed();
			});
	}

	widgets::Options ExtensionChoices::options(const StringTable& strings, const Json& extension) const
	{
		widgets::Options options = {{"", strings.text("extension.none")}};
		for (const Installed& each : m_installed)
			options.emplace_back(each.id, each.name);
		if (extension.is_null())
			return options;
		const auto plugin = extension.at("plugin").get<std::string>();
		if (std::none_of(
				options.begin(), options.end(), [&plugin](const auto& option) { return option.first == plugin; }))
			options.emplace_back(plugin, extension.at("name").get<std::string>());
		options.emplace_back(g_permanentExtension, strings.text("menu.audio.makeExtensionPermanent"));
		return options;
	}

	Json extensionOf(const Json& clip)
	{
		const Json& processes = clip.at("processes");
		return !processes.empty() && processes.back().at("type") == "extension" ? processes.back().at("settings")
																				: Json(nullptr);
	}
}
