// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"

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
	// vertical view (the user setting ui.automationPanel). The Operations page has the Read, Write and Suspend buttons
	// for all tracks, the write mode, Trim, Fill, Suspend and Show controls and the Automation Functions menu; its
	// settings and the Settings page's options are the ones automation.get and automation.set carry. Use it on the UI
	// thread; the binding and the table must outlive it. The strings are read while it is made and for its steps.
	class AutomationPanel final : private Rml::EventListener
	{
	public:
		// runCommand runs a UI command, such as the Automation Functions menu's copy and paste ones, in the project
		// window, wherever the panel shows.
		AutomationPanel(EngineBinding& binding, ProjectReads& reads, const StringTable& strings, Rml::Element& element,
			std::function<void(const std::string& command)> runCommand);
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
		void savePanelState(); // shows it and keeps it in ui.automationPanel
		void setPage(const std::string& page);
		void setView(const std::string& view);
		void changeSetting(const std::string& name, const engine::Json& value);
		void change(const engine::Json& settings);        // automation.set
		void takeSuspended(const engine::Json& settings); // the lists of automation.get or automation.set
		void showSuspended();
		// A Suspend Read or Suspend Write button (setting suspendRead or suspendWrite) of a group, or "all".
		void toggleSuspend(const std::string& setting, const std::string& group);
		// What the R and W buttons for all tracks show, from project.get.
		void requestSwitches();
		void showSwitches(const engine::Json& project);
		void switchAll(const std::string& what, bool on);     // what: "read" or "write"
		void showNumber(Rml::ElementFormControlInput& field); // the field's setting
		void sendNumber(Rml::ElementFormControlInput& field); // what was typed, if it changes the setting
		void function(const std::string& name);

		EngineBinding& m_binding;
		ProjectReads& m_reads;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_menu; // #automation-functions-menu in the panel's document
		std::function<void(const std::string&)> m_runCommand;
		std::string m_view = "horizontal"; // ui.automationPanel's view, page and usedOnly
		std::string m_page = "operations";
		bool m_usedOnly = false;
		engine::Json m_suspendRead = engine::Json::array(); // the suspended groups, as automation.get has them
		engine::Json m_suspendWrite = engine::Json::array();
		int m_suspendsOut = 0;                            // the panel's changes of the lists not answered yet
		engine::Json m_settings = engine::Json::object(); // as shown last
		bool m_showing = false; // the panel shows the settings itself: no change goes back to the engine
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
	};
}
