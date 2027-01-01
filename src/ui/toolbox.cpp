// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/toolbox.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <utility>

namespace gnubase::ui
{
	namespace
	{
		std::string attribute(const Rml::Element& element, const char* name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		std::string itemsRml(const std::vector<ToolboxItem>& items, const std::string& itemAttribute)
		{
			std::string rml;
			for (const ToolboxItem& item : items)
			{
				rml += R"(<menuitem )" + itemAttribute + R"(=")" + Rml::StringUtilities::EncodeRml(item.name) +
					R"(" title=")" + Rml::StringUtilities::EncodeRml(item.title) + R"(">)";
				if (item.icon.empty())
					rml += Rml::StringUtilities::EncodeRml(item.label);
				else
					rml += R"(<svg class="icon" src="../icons/)" + Rml::StringUtilities::EncodeRml(item.icon) +
						R"(.svg"/>)";
				rml += "</menuitem>";
			}
			return rml;
		}
	}

	Toolbox::Toolbox(EngineBinding& binding, Rml::Element& menu, Rml::Element& target, std::string itemAttribute,
		const std::vector<ToolboxItem>& items, std::function<void(const std::string&)> chosen)
		: m_binding(binding), m_menu(menu.GetObserverPtr()), m_target(target.GetObserverPtr()), m_id(menu.GetId())
	{
		setUp(std::move(itemAttribute), items, std::move(chosen));
	}

	Toolbox::Toolbox(EngineBinding& binding, Rml::Element& target, std::string id, std::string itemAttribute,
		const std::vector<ToolboxItem>& items, std::function<void(const std::string&)> chosen)
		: m_binding(binding), m_target(target.GetObserverPtr()), m_id(std::move(id)), m_ownedMenu(true)
	{
		if (Rml::ElementDocument* document = target.GetOwnerDocument())
		{
			Rml::Element* menu = document->AppendChild(document->CreateElement("menu"));
			menu->SetId(m_id);
			m_menu = menu->GetObserverPtr();
		}
		setUp(std::move(itemAttribute), items, std::move(chosen));
	}

	Toolbox::~Toolbox()
	{
		if (Rml::Element* menu = m_menu.get())
		{
			menu->RemoveEventListener(Rml::EventId::Click, this);
			if (m_ownedMenu)
				if (Rml::Element* parent = menu->GetParentNode())
					parent->RemoveChild(menu);
		}
	}

	void Toolbox::setUp(std::string itemAttribute, const std::vector<ToolboxItem>& items,
		std::function<void(const std::string&)> chosen)
	{
		m_itemAttribute = std::move(itemAttribute);
		m_chosen = std::move(chosen);
		if (Rml::Element* menu = m_menu.get())
		{
			menu->SetClass("toolbox", true);
			menu->SetInnerRML(itemsRml(items, m_itemAttribute));
			menu->AddEventListener(Rml::EventId::Click, this);
		}
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				const auto& values = event.data.at("values");
				if (const auto setting = values.find("ui.toolboxOnRightClick"); setting != values.end())
				{
					m_onRightClick = setting->get<bool>();
					m_onRightClickKnown = true;
					apply();
				}
			}));
		m_binding.send("settings.get", {{"key", "ui.toolboxOnRightClick"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_onRightClickKnown) // newer changes win
					return;
				m_onRightClick = result.value.at("value").get<bool>();
				apply();
			});
		apply();
	}

	void Toolbox::apply()
	{
		Rml::Element* target = m_target.get();
		if (target == nullptr)
			return;
		if (!m_otherMenu.empty())
		{
			if (m_onRightClick)
			{
				target->SetAttribute("contextmenu", m_id);
				target->SetAttribute("modifiercontextmenu", m_otherMenu);
			}
			else
			{
				target->SetAttribute("contextmenu", m_otherMenu);
				target->SetAttribute("modifiercontextmenu", m_id);
			}
			return;
		}
		// Where the context menu would be, an empty attribute: no menu, nor one of the elements around the target
		// (docs/features/widgets.md).
		if (m_onRightClick)
		{
			target->SetAttribute("contextmenu", m_id);
			target->SetAttribute("modifiercontextmenu", "");
		}
		else
		{
			target->SetAttribute("contextmenu", "");
			target->SetAttribute("modifiercontextmenu", m_id);
		}
	}

	void Toolbox::setOtherMenu(std::string id)
	{
		m_otherMenu = std::move(id);
		apply();
	}

	void Toolbox::check(const std::string& value)
	{
		const Rml::Element* menu = m_menu.get();
		if (menu == nullptr)
			return;
		for (int i = 0; i < menu->GetNumChildren(); ++i)
		{
			Rml::Element* item = menu->GetChild(i);
			if (item == nullptr || !item->HasAttribute(m_itemAttribute))
				continue;
			const bool chosen = attribute(*item, m_itemAttribute.c_str()) == value;
			if (chosen != item->HasAttribute("checked"))
			{
				if (chosen)
					item->SetAttribute("checked", "");
				else
					item->RemoveAttribute("checked");
			}
		}
	}

	void Toolbox::ProcessEvent(Rml::Event& event)
	{
		if (event.GetId() != Rml::EventId::Click)
			return;
		const Rml::Element* menu = m_menu.get();
		for (const Rml::Element* element = event.GetTargetElement(); element != nullptr && element != menu;
			element = element->GetParentNode())
			if (element->HasAttribute(m_itemAttribute))
			{
				if (m_chosen)
					m_chosen(attribute(*element, m_itemAttribute.c_str()));
				return;
			}
	}
}
