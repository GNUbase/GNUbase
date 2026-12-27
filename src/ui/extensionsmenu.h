// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Rml
{
	class Element;
}

// The Audio menu's Extensions submenu (docs/features/extensions.md, reference manual pp. 703-704).
namespace gnubase::ui
{
	// Adds an item for each plugin that can be an extension after the menu's own ones, by name (user data):
	// menuitem[extension=<plugin id>], or a disabled one that says there are none. A click calls choose with the
	// plugin's id. Follows plugins.changed and plugins.scanned. Use it on the UI thread; the binding, the strings and
	// the menu must outlive it.
	class ExtensionsMenu final : private Rml::EventListener
	{
	public:
		ExtensionsMenu(EngineBinding& binding, const StringTable& strings, Rml::Element& menu,
			std::function<void(const std::string& plugin)> choose);
		~ExtensionsMenu() override;
		ExtensionsMenu(const ExtensionsMenu&) = delete;
		ExtensionsMenu& operator=(const ExtensionsMenu&) = delete;
		ExtensionsMenu(ExtensionsMenu&&) = delete;
		ExtensionsMenu& operator=(ExtensionsMenu&&) = delete;

	private:
		void ProcessEvent(Rml::Event& event) override;
		void request();
		void show(const engine::Json& plugins);

		EngineBinding& m_binding;
		const StringTable& m_strings;
		std::function<void(const std::string& plugin)> m_choose;
		Rml::ObserverPtr<Rml::Element> m_menu;
		int m_fixed = 0; // the menu's own items
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
	};
}
