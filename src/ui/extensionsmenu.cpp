// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/extensionsmenu.h"

#include "plugin/extensions.h"
#include "ui/collectionmenu.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	ExtensionsMenu::ExtensionsMenu(EngineBinding& binding, const StringTable& strings, Rml::Element& menu,
		std::function<void(const std::string& plugin)> choose)
		: m_binding(binding), m_strings(strings), m_choose(std::move(choose)), m_menu(menu.GetObserverPtr()),
		  m_fixed(menu.GetNumChildren())
	{
		menu.AddEventListener(Rml::EventId::Click, this);
		for (const char* event : {"plugins.changed", "plugins.scanned", "project.reset"})
			m_subscriptions.push_back(m_binding.on(event, [this](const engine::Event&) { request(); }));
		request();
	}

	ExtensionsMenu::~ExtensionsMenu()
	{
		if (Rml::Element* menu = m_menu.get())
			menu->RemoveEventListener(Rml::EventId::Click, this);
	}

	void ExtensionsMenu::request()
	{
		m_binding.send("plugins.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					show(result.value.at("plugins"));
			});
	}

	void ExtensionsMenu::show(const Json& plugins)
	{
		Rml::Element* menu = m_menu.get();
		if (menu == nullptr)
			return;
		const auto encode = [](const std::string& text) { return Rml::StringUtilities::EncodeRml(text); };
		std::string rml;
		for (const Json& plugin : plugins)
		{
			const Json& features = plugin.at("features");
			if (std::find(features.begin(), features.end(), plugin::g_randomAccessFeature) == features.end() ||
				plugin.at("hidden") == true || plugin.at("blocklisted") == true)
				continue;
			rml += R"(<menuitem data-i18n-user="" extension=")" + encode(plugin.at("id").get<std::string>()) + R"(">)" +
				encode(plugin.at("name").get<std::string>()) +
				widgets::tagRml(pluginFormatName(m_strings, plugin.value("format", std::string()))) + "</menuitem>";
		}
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
