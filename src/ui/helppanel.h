// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/keycommands.h"
#include "ui/shell.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

// Context help (#1869, docs/features/context-help.md): what the element under the mouse does.
namespace gnubase::ui
{
	// What the help panel shows for an element.
	struct Help
	{
		std::string name;              // what the element is called: its tooltip, or its label
		std::string description;       // what it does
		std::string command;           // the command it runs, if any
		std::vector<std::string> keys; // the keys bound to that command now, as the platform writes them
		std::string link;              // a file of docs/features that tells more, e.g. "docking.md"

		bool empty() const { return name.empty() && description.empty() && command.empty(); }
		bool operator==(const Help& other) const
		{
			return name == other.name && description == other.description && command == other.command &&
				keys == other.keys && link == other.link;
		}
	};

	// The help for an element, from itself and the elements around it, nearest first:
	//   title               the name, which is the tooltip (data-i18n-title);
	//   its text            the name of a button, menu item or option that has no title;
	//   help                what it does (data-i18n-help), so a menu, a toolbar section or a document can describe all
	//                       its items;
	//   command             a menu item's command, help-command on any element that runs one (the Lua call of its
	//                       onclick), or the command that a tool, nudge, control, time, field or toggle attribute
	//                       implies (KeyCommands::impliedCommand): the command's description says what it does where
	//                       no help does, unless the element passes parameters, which give the generic command a
	//                       meaning of its own; its keys are those bound now (KeyCommands::keysFor);
	//   help-link           a file of docs/features.
	// An element that none of them describe gets an empty Help.
	Help helpFor(const Rml::Element& element, const KeyCommands& keys);

	// Follows the mouse in every window it watches and keeps the help for the element under it, for the help panel
	// and for anything else that wants it: the panel is a view of this, so MCP's ui_move shows what a hover does in
	// the panel's DOM. Elements with only a name, and the elements of a help panel (.help-panel), keep what was shown,
	// so that its link can be reached. Use it on the UI thread; the key commands must outlive it.
	class ContextHelp final : private Rml::EventListener
	{
	public:
		explicit ContextHelp(const KeyCommands& keys) : m_keys(keys) {}
		~ContextHelp() override;
		ContextHelp(const ContextHelp&) = delete;
		ContextHelp& operator=(const ContextHelp&) = delete;
		ContextHelp(ContextHelp&&) = delete;
		ContextHelp& operator=(ContextHelp&&) = delete;

		// Follows the mouse in the window, from now on. Does nothing for a window that is watched already.
		void watch(Window& window);

		// The help for the element the mouse was last over that had any.
		const Help& current() const { return m_current; }

		// Runs the handler whenever current changes; returns what unsubscribe takes.
		uint64_t subscribe(std::function<void(const Help&)> handler);
		void unsubscribe(uint64_t id) { m_handlers.erase(id); }

	private:
		void ProcessEvent(Rml::Event& event) override;

		const KeyCommands& m_keys;
		std::vector<Rml::ObserverPtr<Rml::Element>> m_roots; // of the windows' contexts
		Help m_current;
		std::map<uint64_t, std::function<void(const Help&)>> m_handlers;
		uint64_t m_nextHandler = 1;
	};

	// The help panel of the left zone, or a window of its own: the help for the element under the mouse, with its
	// keys and a button that opens its page of the docs (openLink gets the URL). Use it on the UI thread; the
	// help, the strings and what openLink uses must outlive it.
	class HelpPanel final : private Rml::EventListener
	{
	public:
		HelpPanel(ContextHelp& help, const StringTable& strings, Rml::Element& element,
			std::function<void(const std::string& url)> openLink);
		~HelpPanel() override;
		HelpPanel(const HelpPanel&) = delete;
		HelpPanel& operator=(const HelpPanel&) = delete;
		HelpPanel(HelpPanel&&) = delete;
		HelpPanel& operator=(HelpPanel&&) = delete;

	private:
		void ProcessEvent(Rml::Event& event) override;
		void show(const Help& help);

		ContextHelp& m_help;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_element;
		std::function<void(const std::string&)> m_openLink;
		uint64_t m_subscription = 0;
		std::string m_link; // the page of the help shown, as a URL
	};
}
