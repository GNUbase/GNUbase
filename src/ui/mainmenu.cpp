// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/mainmenu.h"

#include "ui/widgets.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		// The element or its nearest ancestor with that attribute, or null.
		Rml::Element* closestWith(Rml::Element* element, const char* attribute)
		{
			while (element != nullptr && !element->HasAttribute(attribute))
				element = element->GetParentNode();
			return element;
		}

		// Whether the element or one of its ancestors is a <menu> or a <menubar>.
		bool inMenu(const Rml::Element* element)
		{
			for (; element != nullptr; element = element->GetParentNode())
				if (element->GetTagName() == "menu" || element->GetTagName() == "menubar")
					return true;
			return false;
		}

		// The commands that the OS's application menu has instead of the File and Edit menus, in its order.
		constexpr std::array<std::string_view, 2> g_applicationCommands = {"window.preferences", "file.quit"};

		std::string commandOf(const Rml::Element& item)
		{
			return item.GetAttribute<Rml::String>("command", "");
		}

		// An item's attributes but those that show its state, to know it again by.
		Rml::ElementAttributes lastingAttributes(const Rml::Element& item)
		{
			Rml::ElementAttributes attributes = item.GetAttributes();
			attributes.erase("disabled");
			attributes.erase("checked");
			attributes.erase("class"); // e.g. "track-version checked"
			return attributes;
		}

		// Whether a modal document has the window's keyboard focus: key commands don't run then either.
		bool modal(const Window& window)
		{
			const Rml::Element* focused = window.context().GetFocusElement();
			const Rml::ElementDocument* document = focused != nullptr ? focused->GetOwnerDocument() : nullptr;
			return document != nullptr && document->IsModal();
		}
	}

	MainMenu::MainMenu(
		KeyCommands& keys, Window& window, Rml::ElementDocument& document, std::function<Window&()> barWindow)
		: m_keys(keys), m_window(window), m_document(document.GetObserverPtr()), m_barWindow(std::move(barWindow))
	{
		// Every item is checked before any changes, so that a menu refused leaves the document as it was.
		Rml::ElementList titles;
		document.QuerySelectorAll(titles, "menubar [menu]");
		std::set<Rml::String> barMenus;
		for (const Rml::Element* title : titles)
			barMenus.insert(title->GetAttribute<Rml::String>("menu", ""));
		Rml::ElementList found;
		document.QuerySelectorAll(found, "menuitem[command]");
		for (Rml::Element* element : found)
		{
			auto command = element->GetAttribute<Rml::String>("command", "");
			const auto text = element->GetAttribute<Rml::String>("parameters", "{}");
			engine::Json parameters = engine::Json::parse(text, nullptr, false);
			if (!parameters.is_object())
			{
				std::string message = "the parameters of the menu item for ";
				message.append(command).append(" aren't a JSON object: ").append(text);
				throw std::invalid_argument(message);
			}
			m_keys.check(command, parameters);
			bool inMenuBar = false;
			for (const Rml::Element* up = element; up != nullptr && !inMenuBar; up = up->GetParentNode())
				inMenuBar = up->GetTagName() == "menu" && barMenus.count(up->GetId()) != 0;
			m_items.push_back(
				{element->GetObserverPtr(), {}, std::move(command), std::move(parameters), {}, inMenuBar});
		}
		for (Item& item : m_items)
		{
			// First, so that it floats right of the item's text.
			Rml::Element* element = item.element.get();
			Rml::Element* shown = element->InsertBefore(document.CreateElement("span"), element->GetFirstChild());
			shown->SetClass("menu-keys", true);
			item.keys = shown->GetObserverPtr();
		}
		// In the bubble phase, after the listeners of the elements below the document, and of the document's added
		// before the menu; the document's bubble phase click listeners added later run after it (see update()).
		document.AddEventListener(Rml::EventId::Click, this);
		// In the capture phase, so that it sees the focus going to any element of the document.
		document.AddEventListener(Rml::EventId::Focus, this, true);
		// Context menus built after the document loaded, such as the key editor's note menu, show their keys when
		// they open.
		document.AddEventListener(g_menuOpenEvent, this);
		update();
	}

	MainMenu::~MainMenu()
	{
		if (Rml::Element* document = m_document.get())
		{
			document->RemoveEventListener(Rml::EventId::Click, this);
			document->RemoveEventListener(Rml::EventId::Focus, this, true);
			document->RemoveEventListener(g_menuOpenEvent, this);
		}
		// A menu built again on the same document adds spans of its own.
		for (const Item& item : m_items)
		{
			Rml::Element* shown = item.keys.get();
			if (shown != nullptr && shown->GetParentNode() != nullptr)
				shown->GetParentNode()->RemoveChild(shown);
		}
	}

	void MainMenu::enable(Rml::Element& element, bool enabled)
	{
		if (enabled && element.HasAttribute("disabled"))
			element.RemoveAttribute("disabled");
		else if (!enabled && !element.HasAttribute("disabled"))
			element.SetAttribute("disabled", "");
	}

	void MainMenu::showItemKeys(Rml::Element& item)
	{
		const auto command = item.GetAttribute<Rml::String>("key-command", "");
		const std::vector<std::string> keys = m_keys.keysFor(command);
		std::string joined;
		for (size_t index = 0; index < keys.size(); ++index)
		{
			if (index != 0)
				joined += ", ";
			joined += keys[index];
		}
		const std::string text = Rml::StringUtilities::EncodeRml(joined);
		Rml::Element* shown = nullptr;
		for (int i = 0; i < item.GetNumChildren(); ++i)
			if (Rml::Element* child = item.GetChild(i); child->GetTagName() == "span" && child->IsClassSet("menu-keys"))
			{
				shown = child;
				break;
			}
		if (shown == nullptr)
		{
			shown = item.InsertBefore(item.GetOwnerDocument()->CreateElement("span"), item.GetFirstChild());
			shown->SetClass("menu-keys", true);
		}
		if (shown->GetInnerRML() != text)
			shown->SetInnerRML(text);
	}

	void MainMenu::showMenuKeys(Rml::Element& menu)
	{
		Rml::ElementList items;
		menu.QuerySelectorAll(items, "menuitem[key-command]");
		for (Rml::Element* item : items)
			showItemKeys(*item);
	}

	void MainMenu::update()
	{
		const uint64_t revision = m_keys.bindingsRevision();
		const bool keysChanged = m_keysRevision != revision;
		m_keysRevision = revision;
		if (keysChanged)
		{
			if (Rml::Element* document = m_document.get())
			{
				Rml::ElementList items;
				document->QuerySelectorAll(items, "menuitem[key-command]");
				for (Rml::Element* item : items)
					showItemKeys(*item);
			}
		}
		// The items of a menu come one after the other: they share their parent's zone. Items of one command in one
		// zone get the same answer for the whole update, wherever they are, as the enabled callbacks get the window
		// and the zone, not the parameters.
		Window& barsWindow = barWindow();
		Rml::Element* const focusZone = barZone(barsWindow);
		const Rml::Element* parent = nullptr;
		Rml::Element* parentZone = nullptr;
		std::map<std::tuple<std::string_view, const Window*, const Rml::Element*>, bool> answers;
		for (Item& item : m_items)
		{
			Rml::Element* element = item.element.get();
			Rml::Element* shown = item.keys.get();
			if (element == nullptr || shown == nullptr)
				continue;
			Rml::Element* zone = element;
			Window& window = item.inMenuBar ? barsWindow : m_window;
			if (item.inMenuBar && (focusZone != nullptr || &window != &m_window))
			{
				zone = focusZone;
			}
			else if (!element->HasAttribute("focuszone"))
			{
				if (element->GetParentNode() != parent)
				{
					parent = element->GetParentNode();
					parentZone = closestWith(element->GetParentNode(), "focuszone");
				}
				zone = parentZone;
			}
			const auto [answer, isNew] = answers.try_emplace({item.command, &window, zone}, false);
			if (isNew)
				answer->second = m_keys.canRun(item.command, window, zone);
			enable(*element, answer->second);
			// Only where checkWhen says: the window menu's panel items are the docking's (ui/docking.h).
			if (const std::optional<bool> checked = m_keys.checked(item.command, item.parameters))
			{
				if (*checked && !element->HasAttribute("checked"))
					element->SetAttribute("checked", "");
				else if (!*checked && element->HasAttribute("checked"))
					element->RemoveAttribute("checked");
			}
			if (!keysChanged)
				continue;
			const std::vector<std::string> keys = m_keys.keysFor(item.command, item.parameters);
			std::string joined;
			for (size_t index = 0; index < keys.size(); ++index)
			{
				if (index != 0)
					joined += ", ";
				joined += keys[index];
			}
			std::string text = Rml::StringUtilities::EncodeRml(joined);
			if (text != item.shownKeys)
			{
				shown->SetInnerRML(text);
				item.shownKeys = std::move(text);
			}
		}
	}

	Rml::Element* MainMenu::barZone(const Window& window) const
	{
		// The focus moves to an ancestor without a Focus event, e.g. when the focused element goes away
		// (Rml::Element::RemoveChild), so it is the context's focus, not the last Focus event's target.
		Rml::Element* focused = window.context().GetFocusElement();
		if (&window != &m_window || (focused != nullptr && !inMenu(focused)))
			return closestWith(focused, "focuszone");
		return m_focusZone.get();
	}

	std::vector<SystemMenuBar::Menu> MainMenu::systemMenus() const
	{
		std::vector<SystemMenuBar::Menu> menus{{g_applicationMenu, "Kuhbeat"}};
		Rml::ElementList titles;
		if (Rml::Element* document = m_document.get())
			document->QuerySelectorAll(titles, "menubar [menu]");
		for (const Rml::Element* title : titles)
			menus.push_back({title->GetAttribute<Rml::String>("menu", ""), labelOf(*title)});
		return menus;
	}

	std::vector<SystemMenuItem> MainMenu::systemItems(
		const std::string& menu, const std::function<void(std::function<void()>)>& later)
	{
		Rml::Element* document = m_document.get();
		if (document == nullptr)
			return {};
		update();
		std::vector<SystemMenuItem> items;
		if (menu == g_applicationMenu)
		{
			for (const std::string_view command : g_applicationCommands)
				for (const Item& item : m_items)
					if (Rml::Element* element = item.element.get();
						element != nullptr && item.inMenuBar && item.command == command)
					{
						items.push_back(systemItem(*element->GetParentNode(), *element, later));
						break;
					}
		}
		else if (Rml::Element* element = document->QuerySelector("#" + menu))
		{
			items = systemItems(*element, later);
		}
		return items;
	}

	std::vector<SystemMenuItem> MainMenu::systemItems(
		Rml::Element& menu, const std::function<void(std::function<void()>)>& later) const
	{
		std::vector<SystemMenuItem> items;
		bool separate = false; // no separators at the ends or next to each other, e.g. where Quit was
		for (int i = 0; i < menu.GetNumChildren(); ++i)
		{
			Rml::Element& child = *menu.GetChild(i);
			if (child.IsClassSet("hidden"))
				continue;
			if (child.GetTagName() == "menuseparator")
				separate = !items.empty();
			if (child.GetTagName() != "menuitem" ||
				std::find(g_applicationCommands.begin(), g_applicationCommands.end(), commandOf(child)) !=
					g_applicationCommands.end())
				continue;
			if (separate)
				items.emplace_back();
			separate = false;
			items.push_back(systemItem(menu, child, later));
			if (Rml::Element* submenu = child.QuerySelector("menu"))
			{
				items.back().items = systemItems(*submenu, later);
				items.back().choose = {};
			}
		}
		return items;
	}

	SystemMenuItem MainMenu::systemItem(
		Rml::Element& menu, Rml::Element& element, const std::function<void(std::function<void()>)>& later) const
	{
		SystemMenuItem shown;
		shown.text = labelOf(element);
		shown.enabled = !element.HasAttribute("disabled") && !modal(barWindow());
		shown.checked = element.HasAttribute("checked") || element.IsClassSet("checked");
		if (const std::string command = commandOf(element); !command.empty())
			shown.key = m_keys.keyFor(
				command, engine::Json::parse(element.GetAttribute<Rml::String>("parameters", "{}"), nullptr, false));
		shown.choose = [later, in = menu.GetObserverPtr(), chosen = element.GetObserverPtr(), text = shown.text,
						   attributes = lastingAttributes(element), barWindow = m_barWindow, &own = m_window]
		{
			later(
				[in, chosen, text, attributes, barWindow, &own]
				{
					Rml::Element* clicked = chosen.get();
					// The UI works on while the OS's menu is open: a list, such as the recent projects, may have been
					// built again.
					for (int i = 0; clicked == nullptr && in && i < in->GetNumChildren(); ++i)
						if (Rml::Element* child = in->GetChild(i); child->GetTagName() == "menuitem" &&
							labelOf(*child) == text && lastingAttributes(*child) == attributes)
							clicked = child;
					// Without the item, the main menu's window may be gone too. A modal document may have opened since
					// the menu did; the click asks once more whether the item's command can run.
					if (clicked != nullptr && !clicked->HasAttribute("disabled") &&
						!modal(barWindow ? barWindow() : own))
						clicked->Click();
				});
		};
		return shown;
	}

	void MainMenu::ProcessEvent(Rml::Event& event)
	{
		if (event.GetType() == g_menuOpenEvent)
		{
			if (Rml::Element* menu = event.GetTargetElement())
				showMenuKeys(*menu);
			return;
		}
		if (event.GetId() == Rml::EventId::Focus)
		{
			// The context sets the new focus after it sent the Focus events, so going into a menu or the menu bar it
			// still has the element that had the focus (Rml::Context::OnFocusChange). Its zone, not the element, as
			// an editor may build that element anew while the menu is open (#761).
			const Rml::Element* target = event.GetTargetElement();
			Rml::Context* context = target != nullptr ? target->GetContext() : nullptr;
			Rml::Element* focused = context != nullptr ? context->GetFocusElement() : nullptr;
			if (inMenu(target) && focused != nullptr && !inMenu(focused))
			{
				Rml::Element* zone = closestWith(focused, "focuszone");
				m_focusZone = zone != nullptr ? zone->GetObserverPtr() : Rml::ObserverPtr<Rml::Element>();
			}
			return;
		}
		// The clicked item follows what the click's listeners changed before it runs (#1120). The other items, and
		// what the click's default actions and the item's own command change, follow after the input (update).
		Rml::Element* element = closestWith(event.GetTargetElement(), "command");
		if (element == nullptr)
			return;
		for (const Item& item : m_items)
			if (item.element.get() == element)
			{
				Window& window = item.inMenuBar ? barWindow() : m_window;
				Rml::Element* zone = item.inMenuBar ? barZone(window) : nullptr;
				if (zone == nullptr && &window == &m_window)
					zone = closestWith(element, "focuszone");
				const bool enabled = m_keys.canRun(item.command, window, zone);
				enable(*element, enabled);
				if (enabled)
					m_keys.run(item.command, item.parameters, window, zone);
				return;
			}
	}
}
