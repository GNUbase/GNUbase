// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/helppanel.h"

#include "ui/localization.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementText.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <string_view>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		// Where the docs are on the web, for the link of a page of docs/features.
		constexpr std::string_view g_docsUrl = "https://github.com/GNUbase/GNUbase/blob/main/docs/features/";

		// The tags whose own text names them.
		constexpr std::array<std::string_view, 4> g_labelled = {"button", "menuitem", "option", "tab"};

		std::string attribute(const Rml::Element& element, const char* name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		// The text of the element's descendants, one space for any white space, without the keys that a menu item
		// shows (ui/mainmenu.h).
		void collectText(const Rml::Element& element, std::string& text)
		{
			if (const auto* node = rmlui_dynamic_cast<const Rml::ElementText*>(&element))
				text += node->GetText();
			// Not the menu of a submenu's item, which has items of its own.
			if (element.IsClassSet("menu-keys") || element.GetTagName() == "menu")
				return;
			for (int i = 0; i < element.GetNumChildren(); ++i)
				collectText(*element.GetChild(i), text);
		}

		std::string label(const Rml::Element& element)
		{
			std::string text;
			collectText(element, text);
			std::string result;
			bool space = false;
			for (const char c : text)
			{
				if (c == ' ' || c == '\n' || c == '\t' || c == '\r')
				{
					space = !result.empty();
					continue;
				}
				if (space)
					result += ' ';
				space = false;
				result += c;
			}
			return result;
		}

		bool inPanel(const Rml::Element* element)
		{
			// The document of the help panel's own window is all part of the panel, its toolbar and empty space too.
			if (const Rml::ElementDocument* document = element->GetOwnerDocument())
				if (attribute(*document, "panel") == "help")
					return true;
			for (; element != nullptr; element = element->GetParentNode())
				if (element->IsClassSet("help-panel"))
					return true;
			return false;
		}
	}

	Help helpFor(const Rml::Element& element, const KeyCommands& keys)
	{
		Help help;
		engine::Json parameters = engine::Json::object();
		// An element that passes parameters runs a command with its own meaning, which the command's description, made
		// for all its uses, doesn't give.
		bool generic = false;
		for (const Rml::Element* up = &element; up != nullptr; up = up->GetParentNode())
		{
			if (help.name.empty())
				help.name = attribute(*up, "title");
			if (help.name.empty() &&
				std::find(g_labelled.begin(), g_labelled.end(), std::string_view(up->GetTagName())) != g_labelled.end())
				help.name = label(*up);
			if (help.command.empty())
			{
				const bool helpCommand = up->HasAttribute("help-command");
				help.command = attribute(*up, helpCommand ? "help-command" : "command");
				if (!help.command.empty())
				{
					const engine::Json found = engine::Json::parse(attribute(*up, "parameters"), nullptr, false);
					if (found.is_object())
						parameters = found;
					generic = !parameters.empty();
				}
				else if (!helpCommand)
				{
					help.command = impliedCommand(*up);
				}
			}
			if (help.description.empty())
			{
				help.description = attribute(*up, "help");
				if (help.description.empty() && !help.command.empty() && !generic &&
					!keys.description(help.command).empty())
					help.description = keys.description(help.command);
			}
			if (help.link.empty())
				help.link = attribute(*up, "help-link");
		}
		if (!help.command.empty())
			help.keys = keys.keysFor(help.command, parameters);
		return help;
	}

	ContextHelp::~ContextHelp()
	{
		for (const Rml::ObserverPtr<Rml::Element>& root : m_roots)
			if (Rml::Element* element = root.get())
				element->RemoveEventListener(Rml::EventId::Mouseover, this, true);
	}

	void ContextHelp::watch(Window& window)
	{
		Rml::Element* root = window.context().GetRootElement();
		m_roots.erase(std::remove_if(m_roots.begin(), m_roots.end(),
						  [](const Rml::ObserverPtr<Rml::Element>& watched) { return watched.get() == nullptr; }),
			m_roots.end());
		for (const Rml::ObserverPtr<Rml::Element>& watched : m_roots)
			if (watched.get() == root)
				return;
		root->AddEventListener(Rml::EventId::Mouseover, this, true);
		m_roots.push_back(root->GetObserverPtr());
	}

	uint64_t ContextHelp::subscribe(std::function<void(const Help&)> handler)
	{
		m_handlers.emplace(m_nextHandler, std::move(handler));
		return m_nextHandler++;
	}

	void ContextHelp::ProcessEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		// RmlUi sends mouseover to each element that came into the hover chain, the innermost first: only that one is
		// the element under the mouse, the others around it.
		if (target == nullptr || inPanel(target) || target->GetContext() == nullptr ||
			target->GetContext()->GetHoverElement() != target)
			return;
		Help help = helpFor(*target, m_keys);
		// A name alone, such as the help panel's own tab or a track button, doesn't replace what is shown: on the way
		// from a control to the panel's link the mouse crosses elements like these.
		if (help.description.empty() && help.command.empty())
			return;
		if (help == m_current)
			return;
		m_current = std::move(help);
		// A handler may unsubscribe itself, e.g. a panel that its window closed.
		const std::map<uint64_t, std::function<void(const Help&)>> handlers = m_handlers;
		for (const auto& entry : handlers)
			if (m_handlers.count(entry.first) != 0)
				entry.second(m_current);
	}

	HelpPanel::HelpPanel(ContextHelp& help, const StringTable& strings, Rml::Element& element,
		std::function<void(const std::string& url)> openLink)
		: m_help(help), m_strings(strings), m_element(element.GetObserverPtr()), m_openLink(std::move(openLink))
	{
		element.SetInnerRML(R"(<div class="help-panel">)"
							R"(<div class="help-empty" data-i18n="help.empty"></div>)"
							R"(<div class="help-content hidden">)"
							R"(<div class="help-name"></div>)"
							R"(<div class="help-description"></div>)"
							R"(<div class="help-command"><span class="help-label" data-i18n="help.command"></span> )"
							R"(<span class="help-keys"></span></div>)"
							R"(<button class="help-link" data-i18n="help.docs"></button>)"
							R"(</div></div>)");
		localize(element, m_strings);
		element.AddEventListener(Rml::EventId::Click, this);
		m_subscription = m_help.subscribe([this](const Help& shown) { show(shown); });
		if (!m_help.current().empty())
			show(m_help.current());
	}

	HelpPanel::~HelpPanel()
	{
		m_help.unsubscribe(m_subscription);
		if (Rml::Element* element = m_element.get())
			element->RemoveEventListener(Rml::EventId::Click, this);
	}

	void HelpPanel::show(const Help& help)
	{
		Rml::Element* element = m_element.get();
		if (element == nullptr)
			return;
		const auto text = [element](const char* selector, const std::string& value)
		{
			if (Rml::Element* found = element->QuerySelector(selector))
				found->SetInnerRML(Rml::StringUtilities::EncodeRml(value));
		};
		const auto hide = [element](const char* selector, bool hidden)
		{
			if (Rml::Element* found = element->QuerySelector(selector))
				found->SetClass("hidden", hidden);
		};
		std::string keys;
		for (const std::string& name : help.keys)
			keys += (keys.empty() ? "" : ", ") + name;
		if (keys.empty())
			keys = m_strings.text("help.noKeys");
		text(".help-name", help.name);
		text(".help-description", help.description);
		text(".help-keys", keys);
		m_link = help.link.empty() ? std::string() : std::string(g_docsUrl) + help.link;
		hide(".help-empty", true);
		hide(".help-content", false);
		hide(".help-description", help.description.empty());
		hide(".help-command", help.command.empty());
		hide(".help-link", m_link.empty());
	}

	void HelpPanel::ProcessEvent(Rml::Event& event)
	{
		for (const Rml::Element* target = event.GetTargetElement(); target != nullptr && target != m_element.get();
			target = target->GetParentNode())
			if (target->IsClassSet("help-link"))
			{
				if (!m_link.empty() && m_openLink)
					m_openLink(m_link);
				return;
			}
	}
}
