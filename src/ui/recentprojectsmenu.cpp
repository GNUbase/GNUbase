// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/recentprojectsmenu.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <utility>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		std::string encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}
	}

	RecentProjectsMenu::RecentProjectsMenu(
		EngineBinding& binding, Rml::Element& menu, std::function<void(const std::string& file)> open)
		: m_binding(binding), m_open(std::move(open)), m_menu(menu.GetObserverPtr())
	{
		if (Rml::Element* item = menu.GetParentNode(); item != nullptr && item->GetTagName() == "menuitem")
			m_item = item->GetObserverPtr();
		menu.AddEventListener(Rml::EventId::Click, this);
		m_subscriptions.push_back(m_binding.on("project.reset", [this](const engine::Event&) { request(); }));
		m_subscriptions.push_back(m_binding.on("project.recentChanged", [this](const engine::Event&) { request(); }));
		request();
	}

	RecentProjectsMenu::~RecentProjectsMenu()
	{
		if (Rml::Element* menu = m_menu.get())
			menu->RemoveEventListener(Rml::EventId::Click, this);
	}

	void RecentProjectsMenu::request()
	{
		m_binding.send("project.recent", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				show(result.value);
			});
	}

	void RecentProjectsMenu::show(const Json& recent)
	{
		Rml::Element* menu = m_menu.get();
		if (menu == nullptr)
			return;
		std::string rml;
		for (const Json& project : recent.value("projects", Json::array()))
		{
			if (!project.value("exists", false))
				continue;
			const std::string file = project.at("file").get<std::string>();
			const std::string name = project.at("name").get<std::string>();
			rml +=
				R"(<menuitem data-i18n-user="" recent-file=")" + encode(file) + R"(">)" + encode(name) + "</menuitem>";
		}
		while (menu->GetNumChildren() > 0)
			menu->RemoveChild(menu->GetLastChild());
		if (!rml.empty())
		{
			// Parsed into a holder, then moved over, so that the menu moves inside the window when its size changes.
			const Rml::ElementPtr holder = menu->GetOwnerDocument()->CreateElement("div");
			holder->SetInnerRML(rml);
			while (holder->HasChildNodes())
				menu->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
		}
		if (Rml::Element* item = m_item.get())
		{
			const bool empty = rml.empty();
			if (empty && !item->HasAttribute("disabled"))
				item->SetAttribute("disabled", "");
			else if (!empty && item->HasAttribute("disabled"))
				item->RemoveAttribute("disabled");
		}
	}

	void RecentProjectsMenu::ProcessEvent(Rml::Event& event)
	{
		for (const Rml::Element* element = event.GetTargetElement(); element != nullptr && element != m_menu.get();
			element = element->GetParentNode())
			if (element->HasAttribute("recent-file"))
			{
				const std::string file = element->GetAttribute<Rml::String>("recent-file", "");
				if (!file.empty() && m_open)
					m_open(file);
				return;
			}
	}
}
