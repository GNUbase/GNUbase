// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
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
}

// The File menu's Recent Projects submenu (docs/features/project-files.md, reference manual p. 132).
namespace gnubase::ui
{
	// Fills a menu with an item for each recent project that still exists, from project.recent, newest first, showing
	// each project's name (user data): menuitem[recent-file=<file>]. Disables the menuitem around the menu when there
	// is none. A click opens the project with open, as File > Open and the start screen do. Follows project.reset and
	// project.recentChanged. Use it on the UI thread; the binding and the menu must outlive it.
	class RecentProjectsMenu final : private Rml::EventListener
	{
	public:
		RecentProjectsMenu(
			EngineBinding& binding, Rml::Element& menu, std::function<void(const std::string& file)> open);
		~RecentProjectsMenu() override;
		RecentProjectsMenu(const RecentProjectsMenu&) = delete;
		RecentProjectsMenu& operator=(const RecentProjectsMenu&) = delete;
		RecentProjectsMenu(RecentProjectsMenu&&) = delete;
		RecentProjectsMenu& operator=(RecentProjectsMenu&&) = delete;

	private:
		void ProcessEvent(Rml::Event& event) override;
		void request();
		void show(const engine::Json& projects);

		EngineBinding& m_binding;
		std::function<void(const std::string& file)> m_open;
		Rml::ObserverPtr<Rml::Element> m_item; // the menuitem around m_menu
		Rml::ObserverPtr<Rml::Element> m_menu;
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
	};
}
