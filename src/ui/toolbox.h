// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/enginebinding.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Rml
{
	class Element;
	class Event;
}

namespace gnubase::ui
{
	// An item of a toolbox menu (reference manual p. 65): its name, the title shown as its tooltip, and either an icon
	// in resources/icons or a label for a tool without one.
	struct ToolboxItem
	{
		std::string name;
		std::string title;
		std::string icon;
		std::string label;
	};

	// A toolbox menu (reference manual p. 65, docs/features/tools.md): the editing tools at the mouse on a right click,
	// opened by the user setting ui.toolboxOnRightClick or else with a modifier key. The menu is a `<menu
	// class="toolbox">` whose menuitems carry the editor's tool attribute; a click calls chosen with the item's name.
	// The target element's contextmenu and modifiercontextmenu attributes name the menu, or are empty for the right
	// click that opens nothing, and follow settings.changed. Use it on the UI thread; the binding must outlive it.
	class Toolbox final : private Rml::EventListener
	{
	public:
		// An existing menu element in target's document, such as one the key editor builds with a suffix.
		Toolbox(EngineBinding& binding, Rml::Element& menu, Rml::Element& target, std::string itemAttribute,
			const std::vector<ToolboxItem>& items, std::function<void(const std::string&)> chosen);
		// A menu of this id, created and appended to target's document, outside any clipped zone.
		Toolbox(EngineBinding& binding, Rml::Element& target, std::string id, std::string itemAttribute,
			const std::vector<ToolboxItem>& items, std::function<void(const std::string&)> chosen);
		~Toolbox() override;
		Toolbox(const Toolbox&) = delete;
		Toolbox& operator=(const Toolbox&) = delete;
		Toolbox(Toolbox&&) = delete;
		Toolbox& operator=(Toolbox&&) = delete;

		// Marks the item of the value checked (.checked), and the others not.
		void check(const std::string& value);
		// The menu of the other right click (reference manual p. 65), such as the key editor's note context menu:
		// with the setting on, the toolbox opens without a modifier key and this menu with one; off, the other way
		// round. Empty, as for the other toolboxes, the other right click opens nothing.
		void setOtherMenu(std::string id);

	private:
		void ProcessEvent(Rml::Event& event) override;
		void setUp(std::string itemAttribute, const std::vector<ToolboxItem>& items,
			std::function<void(const std::string&)> chosen);
		void apply();

		EngineBinding& m_binding;
		Rml::ObserverPtr<Rml::Element> m_menu;
		Rml::ObserverPtr<Rml::Element> m_target;
		std::string m_id;
		std::string m_otherMenu;
		std::string m_itemAttribute;
		std::function<void(const std::string&)> m_chosen;
		bool m_ownedMenu = false;
		bool m_onRightClick = false;      // ui.toolboxOnRightClick
		bool m_onRightClickKnown = false; // changed since it was asked for
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it's gone
	};
}
