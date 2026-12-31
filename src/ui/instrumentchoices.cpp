// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/instrumentchoices.h"

#include "ui/collectionmenu.h"
#include "ui/stringtable.h"

#include <algorithm>
#include <cstdint>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr const char* g_builtin = "builtin:";
		constexpr const char* g_external = "externalInstrument:";

		// The name of an external instrument, as channel.set takes it without the prefix.
		std::string withoutExternal(const std::string& id)
		{
			const std::string prefix = g_external;
			return id.rfind(prefix, 0) == 0 ? id.substr(prefix.size()) : id;
		}

		const Json* find(const std::map<std::string, Json>& all, const std::string& id)
		{
			const auto found = all.find(id);
			return found != all.end() ? &found->second : nullptr;
		}

		std::string withoutBuiltin(const std::string& id)
		{
			const std::string prefix = g_builtin;
			return id.rfind(prefix, 0) == 0 ? id.substr(prefix.size()) : id;
		}
	}

	std::optional<OfferedInstrument> offeredInstrument(const std::string& id, const Json* plugin, const Json* processor)
	{
		if (plugin == nullptr || plugin->value("hidden", false) || plugin->value("blocklisted", false))
			return std::nullopt;
		const std::string builtin = withoutBuiltin(id);
		if (builtin != id)
		{
			if (processor == nullptr || !processor->value("instrument", false))
				return std::nullopt;
			return OfferedInstrument{builtin, processor->at("name").get<std::string>()};
		}
		if (plugin->value("format", std::string()) == "builtin" || plugin->value("kind", std::string()) != "instrument")
			return std::nullopt;
		return OfferedInstrument{id, plugin->at("name").get<std::string>()};
	}

	InstrumentChoices::InstrumentChoices(EngineBinding& binding, std::function<void()> changed)
		: m_binding(binding), m_changed(std::move(changed)),
		  m_pluginsChanged(binding.on("plugins.changed", [this](const engine::Event&) { read(); })),
		  m_externalsChanged(binding.on("settings.changed",
			  [this](const engine::Event& event)
			  {
				  const Json& values = event.data.at("values");
				  if (values.contains("audio.externalInstruments"))
					  readExternals();
			  }))
	{
		read();
	}

	void InstrumentChoices::read()
	{
		m_binding.send("processor.list", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_processors.clear();
				for (const Json& processor : result.value.at("processors"))
					m_processors[processor.at("id").get<std::string>()] = processor;
				offer();
			});
		m_binding.send("plugins.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_plugins.clear();
				for (const Json& plugin : result.value.at("plugins"))
					m_plugins[plugin.at("id").get<std::string>()] = plugin;
				m_collections = result.value.at("collections").at("instrument");
				offer();
			});
		readExternals();
	}

	void InstrumentChoices::readExternals()
	{
		m_binding.send("externalInstrument.list", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				// Each step of a value's drag in the External Instruments page changes the setting, so the names come
				// back the same: only new ones change the selectors, not every step.
				std::vector<OfferedInstrument> externals;
				for (const Json& instrument : result.value.at("instruments"))
				{
					const auto name = instrument.at("name").get<std::string>();
					externals.push_back({g_external + name, name});
				}
				if (externals == m_externals)
					return;
				m_externals = std::move(externals);
				offer();
			});
	}

	void InstrumentChoices::offer()
	{
		m_offered.clear();
		const auto add = [this](const std::string& id)
		{
			const auto offered = offeredInstrument(id, find(m_plugins, id), find(m_processors, withoutBuiltin(id)));
			if (offered &&
				std::none_of(m_offered.begin(), m_offered.end(),
					[&offered](const auto& option) { return option.first == offered->id; }))
				m_offered.emplace_back(offered->id, offered->name);
		};
		if (m_collections.is_object())
			for (const Json& collection : m_collections.at("collections"))
				if (collection.at("name") == m_collections.at("activeCollection"))
					for (const Json& entry : collection.at("entries"))
					{
						if (entry.at("type") == "plugin")
							add(entry.at("id").get<std::string>());
						else if (entry.at("type") == "folder")
							for (const Json& id : entry.at("plugins"))
								add(id.get<std::string>());
					}
		// The hardware instruments this computer has set up come after the collection's (reference manual p. 49).
		for (const OfferedInstrument& external : m_externals)
			if (std::none_of(m_offered.begin(), m_offered.end(),
					[&external](const auto& option) { return option.first == external.id; }))
				m_offered.emplace_back(external.id, external.name);
		m_changed();
	}

	widgets::Options InstrumentChoices::instruments(const std::string& none, const std::string& loaded) const
	{
		widgets::Options options{{"", none}};
		options.insert(options.end(), m_offered.begin(), m_offered.end());
		if (std::none_of(
				options.begin(), options.end(), [&loaded](const auto& option) { return option.first == loaded; }))
		{
			const Json* known = find(m_processors, loaded);
			if (known == nullptr)
				known = find(m_plugins, loaded);
			options.emplace_back(
				loaded, known != nullptr ? known->at("name").get<std::string>() : withoutExternal(loaded));
		}
		return options;
	}

	widgets::OptionTags InstrumentChoices::formats(const StringTable& strings) const
	{
		widgets::OptionTags tags;
		for (const auto& [id, plugin] : m_plugins)
			tags[withoutBuiltin(id)] = pluginFormatName(strings, plugin.value("format", std::string()));
		for (const OfferedInstrument& external : m_externals)
			tags[external.id] = strings.text("plugin.external");
		return tags;
	}

	std::pair<widgets::Options, std::string> InstrumentChoices::programs(const Json& channel) const
	{
		std::pair<widgets::Options, std::string> result{{{"none", "No Program"}}, "none"};
		const Json* processor = find(m_processors, channel.value("instrument", std::string()));
		if (processor == nullptr)
			return result;
		const auto values = [processor](const Json& set)
		{
			std::map<uint64_t, double> all;
			for (const Json& parameter : processor->at("parameters"))
				all[parameter.at("id").get<uint64_t>()] = parameter.at("default").get<double>();
			for (const Json& value : set)
				all[value.at("parameter").get<uint64_t>()] = value.at("value").get<double>();
			return all;
		};
		const std::map<uint64_t, double> current = values(channel.value("instrumentParameters", Json::array()));
		for (const Json& program : processor->at("programs"))
		{
			const auto name = program.at("name").get<std::string>();
			result.first.emplace_back(name, name);
			if (result.second == "none" && values(program.at("values")) == current)
				result.second = name;
		}
		return result;
	}
}
