// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/extensionsmenu.h"

#include "ui/collectionmenu.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <utility>

namespace gnubase::ui
{
	ExtensionsMenu::ExtensionsMenu(EngineBinding& binding, const StringTable& strings, Rml::Element& menu,
		std::function<void(const std::string& plugin)> choose)
		: m_strings(strings), m_choose(std::move(choose)), m_menu(menu.GetObserverPtr()),
		  m_fixed(menu.GetNumChildren()), m_choices(binding, [this] { show(); })
	{
		menu.AddEventListener(Rml::EventId::Click, this);
	}

	ExtensionsMenu::~ExtensionsMenu()
	{
		if (Rml::Element* menu = m_menu.get())
			menu->RemoveEventListener(Rml::EventId::Click, this);
	}

	void ExtensionsMenu::show()
	{
		Rml::Element* menu = m_menu.get();
		if (menu == nullptr)
			return;
		const auto encode = [](const std::string& text) { return Rml::StringUtilities::EncodeRml(text); };
		std::string rml;
		for (const ExtensionChoices::Installed& each : m_choices.installed())
			rml += R"(<menuitem data-i18n-user="" extension=")" + encode(each.id) + R"(">)" + encode(each.name) +
				widgets::tagRml(pluginFormatName(m_strings, each.format)) + "</menuitem>";
		if (rml.empty())
			rml = R"(<menuitem disabled="">)" + encode(m_strings.text("menu.audio.noExtensions")) + "</menuitem>";
		while (menu->GetNumChildren() > m_fixed)
			menu->RemoveChild(menu->GetLastChild());
		// Parsed into a holder, then moved over, so that the menu's own items stay as they are.
		const Rml::ElementPtr holder = menu->GetOwnerDocument()->CreateElement("div");
		holder->SetInnerRML(rml);
		while (holder->HasChildNodes())
			menu->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
	}

	void ExtensionsMenu::ProcessEvent(Rml::Event& event)
	{
		for (const Rml::Element* element = event.GetTargetElement(); element != nullptr && element != m_menu.get();
			element = element->GetParentNode())
			if (element->HasAttribute("extension"))
			{
				m_choose(element->GetAttribute<Rml::String>("extension", ""));
				return;
			}
	}
}
