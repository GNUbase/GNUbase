// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"
#include "ui/enginebinding.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Rml
{
	class ElementFormControlInput;
}

namespace gnubase::ui
{
	// The automation panel (#123, docs/features/automation-panel.md, reference manual pp. 882-894): its Operations and
	// Settings pages in the project window's right zone or a window of their own, in a horizontal or the more compact
	// vertical view (the user setting ui.automationPanel). The Operations page has the write mode, Trim and Fill
	// controls and the Automation Functions menu; the Settings page's options are the ones automation.get and
	// automation.set carry. Use it on the UI thread; the binding must outlive it.
	class AutomationPanel final : private Rml::EventListener
	{
	public:
		// runCommand runs a UI command, such as the Automation Functions menu's copy and paste ones, in the project
		// window, wherever the panel shows.
		AutomationPanel(
			EngineBinding& binding, Rml::Element& element, std::function<void(const std::string& command)> runCommand);
		~AutomationPanel() override;
		AutomationPanel(const AutomationPanel&) = delete;
		AutomationPanel& operator=(const AutomationPanel&) = delete;
		AutomationPanel(AutomationPanel&&) = delete;
		AutomationPanel& operator=(AutomationPanel&&) = delete;

	private:
		void ProcessEvent(Rml::Event& event) override;
		void requestSettings();
		void showSettings(const engine::Json& settings);
		void requestPanelState();
		void showPanelState(const engine::Json& state);
		void setPage(const std::string& page);
		void setView(const std::string& view);
		void changeSetting(const std::string& name, const engine::Json& value);
		void showNumber(Rml::ElementFormControlInput& field); // the field's setting
		void sendNumber(Rml::ElementFormControlInput& field); // what was typed, if it changes the setting
		void function(const std::string& name);

		EngineBinding& m_binding;
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_menu; // #automation-functions-menu in the panel's document
		std::function<void(const std::string&)> m_runCommand;
		std::string m_view = "horizontal"; // ui.automationPanel's view and page
		std::string m_page = "operations";
		engine::Json m_settings = engine::Json::object(); // as shown last
		bool m_showing = false; // the panel shows the settings itself: no change goes back to the engine
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
	};
}
