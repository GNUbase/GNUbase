// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace gnubase::ui
{
	class StringTable;

	// The plugins of the project that couldn't be loaded (the engine's plugin.problems, #2933), for the views that mark
	// their slots and the notice that lists them (docs/features/plugin-slots.md). Use it on the UI thread; the binding
	// and the strings must outlive it.
	class PluginProblems
	{
	public:
		// changed is called whenever the engine answered.
		PluginProblems(EngineBinding& binding, const StringTable& strings, std::function<void()> changed);

		// Whether the engine has tried to load every plugin.
		bool settled() const { return m_settled; }
		// plugin.problems' plugins.
		const engine::Json& plugins() const { return m_plugins; }
		// The entry of a slot, or null if its plugin loads. A slot that got another plugin since has none.
		const engine::Json* find(uint64_t slot, const std::string& plugin) const;
		// Why an entry's plugin isn't loaded, to follow its name.
		std::string reason(const engine::Json& problem) const;
		// The tooltip for an entry's slot.
		std::string tip(const engine::Json& problem) const;

	private:
		void request();

		EngineBinding& m_binding;
		const StringTable& m_strings;
		std::function<void()> m_changed;
		bool m_settled = false;
		engine::Json m_plugins = engine::Json::array();
		Subscription m_reset;
		Subscription m_problemsChanged;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
	};
}
