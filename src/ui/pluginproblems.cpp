// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pluginproblems.h"

#include "ui/stringtable.h"

#include <algorithm>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	PluginProblems::PluginProblems(EngineBinding& binding, const StringTable& strings, std::function<void()> changed)
		: m_binding(binding), m_strings(strings), m_changed(std::move(changed)),
		  m_reset(binding.on("project.reset",
			  [this](const engine::Event&)
			  {
				  m_settled = false;
				  m_plugins = Json::array(); // the next project may reuse the slots' ids
				  request();
			  })),
		  m_problemsChanged(binding.on("plugin.problemsChanged", [this](const engine::Event&) { request(); }))
	{
		request();
	}

	void PluginProblems::request()
	{
		m_binding.send("plugin.problems", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_settled = result.value.at("settled").get<bool>();
				m_plugins = result.value.at("plugins");
				m_changed();
			});
	}

	const Json* PluginProblems::find(uint64_t slot, const std::string& plugin) const
	{
		const auto found = std::find_if(m_plugins.begin(), m_plugins.end(),
			[&](const Json& each) { return each.at("slot") == slot && each.at("plugin") == plugin; });
		return found != m_plugins.end() ? &*found : nullptr;
	}

	std::string PluginProblems::reason(const Json& problem) const
	{
		const auto error = problem.at("error").get<std::string>();
		if (!error.empty())
			return m_strings.text("plugin.notLoaded.error", {{"error", error}});
		return m_strings.text(std::string("plugin.notLoaded.") + problem.at("reason").get<std::string>());
	}

	std::string PluginProblems::tip(const Json& problem) const
	{
		return m_strings.text(
			"plugin.notLoaded.tip", {{"name", problem.at("name").get<std::string>()}, {"reason", reason(problem)}});
	}
}
