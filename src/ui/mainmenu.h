// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/keycommands.h"
#include "ui/shell.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Rml
{
	class ElementDocument;
}

// The main menu (#392): menu items that run engine and UI commands as keys do. docs/features/main-menu.md describes it.
namespace gnubase::ui
{
	// Gives a document's <menuitem command="..."> elements their command: a click runs it as a key would
	// (KeyCommands::run), with the JSON object in the item's parameters attribute, in the window and the focus zone
	// around the item. Items in the menus of a <menubar>'s titles run in the zone that had the focus before the menu
	// opened instead, as keys would, e.g. Edit > Quantize on the lower zone editor's notes (#761). Each item shows the
	// command's keys in a .menu-keys element, separated by ", ", and is disabled while the command can't run
	// (KeyCommands::canRun), and checked while KeyCommands::checked says so. Use it on the UI thread; the key
	// commands, the window and the document must outlive it.
	class MainMenu final : private Rml::EventListener
	{
	public:
		// Throws std::invalid_argument, leaving the document as it was, for an item whose parameters aren't a JSON
		// object, or whose command and parameters KeyCommands::check refuses: a command that doesn't exist, or
		// parameters the command doesn't take.
		// With barWindow, the items of the menu bar's menus run in the window it returns, in its focused element's
		// focus zone, instead of in this one: for the OS's menu bar, which every window shares. barWindow must return
		// an open window.
		MainMenu(
			KeyCommands& keys, Window& window, Rml::ElementDocument& document, std::function<Window&()> barWindow = {});
		~MainMenu() override;
		MainMenu(const MainMenu&) = delete;
		MainMenu& operator=(const MainMenu&) = delete;
		MainMenu(MainMenu&&) = delete;
		MainMenu& operator=(MainMenu&&) = delete;

		// Disables the items whose command can't run now and enables the others, and shows their keys. The app calls
		// it in every step of the shell and after each input of ui::Automation (Shell::onInputHandled), so the DOM
		// that MCP's UI tools read is up to date right after a click or a key, whatever changed (#1173). It asks each
		// command once whether it can run in an item's zone, and works out the keys only when the bindings changed
		// (KeyCommands::bindingsRevision), writing only those that differ from what it wrote (#1901). When a click
		// reaches its document, the menu asks the clicked item's command again before it runs it, for what the click's
		// listeners changed (#1120). That sees the listeners that ran before the menu's own on the document: those of
		// the elements below the document, the document's capture phase listeners and its listeners added before the
		// menu's. A bubble phase click listener added to the document after the menu runs after that, and what it
		// changes shows only in the update after the input.
		void update();

		// The menu bar's menus for the OS's menu bar (Shell::setSystemMenuBar), which mirrors them: first the
		// application menu, with the id g_applicationMenu, then a menu for each of the menu bar's titles.
		std::vector<SystemMenuBar::Menu> systemMenus() const;
		// The items of one of those menus, updated: what they show, and as their choose a click on the item, handed to
		// later (Shell::post), or on the one that took the item's place if its menu was built again since. They are all
		// disabled while a modal document has the focus, as key commands are, and do nothing if one got it since.
		// Preferences and Quit are in the application menu only.
		std::vector<SystemMenuItem> systemItems(
			const std::string& menu, const std::function<void(std::function<void()>)>& later);

		static constexpr const char* g_applicationMenu = "application";

	private:
		struct Item
		{
			Rml::ObserverPtr<Rml::Element> element;
			Rml::ObserverPtr<Rml::Element> keys; // its .menu-keys
			std::string command;
			engine::Json parameters;
			std::string shownKeys;  // the RML last written into keys
			bool inMenuBar = false; // in the menu of a <menubar>'s title, or in one of its submenus
		};

		// Enables or disables the item's element, if it changed.
		static void enable(Rml::Element& element, bool enabled);
		// Shows the keys of a menuitem whose key-command attribute names a command, in its .menu-keys element, as the
		// items with a command attribute show theirs.
		void showItemKeys(Rml::Element& item);
		void showMenuKeys(Rml::Element& menu);

		// The window the items of the menu bar's menus run in.
		Window& barWindow() const { return m_barWindow ? m_barWindow() : m_window; }
		// The focus zone they run in there: the focused element's, or while a menu or the menu bar has the focus, the
		// zone of the element that had it before. Null without a zone.
		Rml::Element* barZone(const Window& window) const;
		// The OS's menu bar's item for an item of the document's menu, without its submenu.
		SystemMenuItem systemItem(
			Rml::Element& menu, Rml::Element& element, const std::function<void(std::function<void()>)>& later) const;
		std::vector<SystemMenuItem> systemItems(
			Rml::Element& menu, const std::function<void(std::function<void()>)>& later) const;

		void ProcessEvent(Rml::Event& event) override;

		KeyCommands& m_keys;
		Window& m_window;
		Rml::ObserverPtr<Rml::Element> m_document;
		std::function<Window&()> m_barWindow;
		std::vector<Item> m_items;
		std::optional<uint64_t> m_keysRevision;     // of the bindings the items show the keys of
		Rml::ObserverPtr<Rml::Element> m_focusZone; // of the element that had the focus when a menu took it
	};
}
