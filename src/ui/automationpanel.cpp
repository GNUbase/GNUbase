// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/automationpanel.h"

#include "ui/widgetutils.h"

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Traits.h>

#include <cstdlib>
#include <optional>
#include <string>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr const char* g_panelStateKey = "ui.automationPanel";

		void setClass(Rml::Element& element, const char* name, bool set)
		{
			if (element.IsClassSet(name) != set)
				element.SetClass(name, set);
		}

		// The panel's own markup: the Operations and Settings pages (reference manual pp. 882-883), the view switch,
		// and the Automation Functions menu button. The write modes, fill and suspend options of the Operations page
		// come with #122.
		const char* g_panelRml =
			R"(<div class="automation-panel">)"
			R"(<div class="automation-tabs">)"
			R"(<button class="automation-tab" page="operations" title="Operations">Operations</button>)"
			R"(<button class="automation-tab" page="settings" title="Settings">Settings</button>)"
			R"(<button class="automation-view icon-only" title="Switch Between Horizontal and Vertical View">)"
			R"(<svg class="icon" src="../icons/general-more.svg"/></button>)"
			R"(</div>)"
			R"(<div class="automation-page operations">)"
			R"(<button class="automation-functions" menu="automation-functions-menu" )"
			R"(title="Automation Functions">Automation Functions</button>)"
			R"(</div>)"
			R"(<div class="automation-page settings">)"
			R"(<label class="automation-option"><input type="checkbox" setting="showDataOnTracks"/>)"
			R"(<span>Show Data on Tracks</span></label>)"
			R"(<label class="automation-option"><input type="checkbox" setting="virginTerritory"/>)"
			R"(<span>Use Virgin Territory</span></label>)"
			R"(<label class="automation-option"><input type="checkbox" setting="continueOnTransportJump"/>)"
			R"(<span>Continue Writing on Transport Jump</span></label>)"
			R"(<label class="automation-option"><input type="checkbox" setting="revealOnWrite"/>)"
			R"(<span>Reveal Parameter on Write</span></label>)"
			R"(<label class="automation-option"><span>Last Touched Parameter</span>)"
			R"(<select setting="lastTouchedParameter" title="Last Touched Parameter">)"
			R"(<option value="off">Off</option>)"
			R"(<option value="atTop">Show at Top</option>)"
			R"(<option value="nextAutomationTrack">Show on Next Automation Track</option>)"
			R"(</select></label>)"
			R"(<label class="automation-option"><span>Return Time (s)</span>)"
			R"(<input type="text" setting="returnTime" title="Return Time"/></label>)"
			R"(<label class="automation-option"><span>Reduction Level (%)</span>)"
			R"(<input type="text" setting="reductionLevel" title="Reduction Level"/></label>)"
			R"(<label class="automation-option"><span>Spike Detection Range (ms)</span>)"
			R"(<input type="text" setting="spikeDetectionRange" title="Spike Detection Range"/></label>)"
			R"(<label class="automation-option"><span>Freeze Trim</span>)"
			R"(<select setting="freezeTrim" title="Freeze Trim">)"
			R"(<option value="manually">Manually</option>)"
			R"(<option value="onPassEnd">On Pass End</option>)"
			R"(<option value="onLeavingTrimMode">On Leaving Trim Mode</option>)"
			R"(</select></label>)"
			R"(</div>)"
			R"(</div>)";

		// The control with the setting name in the panel, e.g. the checkbox of showDataOnTracks.
		Rml::Element* settingControl(Rml::Element& root, const std::string& name)
		{
			return root.QuerySelector("[setting=\"" + name + "\"]");
		}

		std::optional<double> number(const std::string& text)
		{
			char* end = nullptr;
			const double value = std::strtod(text.c_str(), &end);
			if (end == text.c_str() || *end != '\0')
				return std::nullopt;
			return value;
		}
	}

	AutomationPanel::AutomationPanel(
		EngineBinding& binding, Rml::Element& element, std::function<void(const std::string& command)> runCommand)
		: m_binding(binding), m_runCommand(std::move(runCommand))
	{
		element.SetInnerRML(g_panelRml);
		m_root = element.GetFirstChild()->GetObserverPtr();
		if (Rml::ElementDocument* document = element.GetOwnerDocument())
			if (Rml::Element* menu = document->GetElementById("automation-functions-menu"))
			{
				m_menu = menu->GetObserverPtr();
				menu->AddEventListener(Rml::EventId::Click, this);
			}
		if (m_root)
		{
			m_root->AddEventListener(Rml::EventId::Click, this);
			m_root->AddEventListener(Rml::EventId::Change, this);
		}
		// The Settings page follows the settings, whichever client changed them; the panel's own state follows
		// ui.automationPanel, so MCP and Lua switch the view and the page too.
		m_subscriptions.push_back(
			m_binding.on("automation.changed", [this](const engine::Event& event) { showSettings(event.data); }));
		// Another project brings its own virgin territory and Settings page options.
		m_subscriptions.push_back(m_binding.on("project.reset", [this](const engine::Event&) { requestSettings(); }));
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				if (event.data.at("values").contains(g_panelStateKey))
					showPanelState(event.data.at("values").at(g_panelStateKey));
			}));
		requestSettings();
		requestPanelState();
	}

	AutomationPanel::~AutomationPanel()
	{
		*m_alive = false;
		if (m_menu)
			m_menu->RemoveEventListener(Rml::EventId::Click, this);
		if (m_root)
		{
			m_root->RemoveEventListener(Rml::EventId::Click, this);
			m_root->RemoveEventListener(Rml::EventId::Change, this);
		}
	}

	void AutomationPanel::ProcessEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		if (target == nullptr || !m_root)
			return;
		if (event.GetId() == Rml::EventId::Click)
		{
			for (const Rml::Element* up = target; up != nullptr; up = up->GetParentNode())
				if (m_menu && up == m_menu.get())
				{
					if (const auto name = target->GetAttribute<Rml::String>("function", ""); !name.empty())
						function(name);
					return;
				}
			// The tabs and the view switch, also when the click lands on the icon inside the button.
			for (const Rml::Element* up = target; up != nullptr && up != m_root->GetParentNode();
				up = up->GetParentNode())
			{
				if (const auto page = up->GetAttribute<Rml::String>("page", ""); !page.empty())
				{
					setPage(page);
					return;
				}
				if (up->IsClassSet("automation-view"))
				{
					setView(m_root->IsClassSet("vertical") ? "horizontal" : "vertical");
					return;
				}
			}
			return;
		}
		if (event.GetId() != Rml::EventId::Change || m_showing)
			return;
		const auto name = target->GetAttribute<Rml::String>("setting", "");
		if (name.empty())
			return;
		if (target->GetAttribute<Rml::String>("type", "") == "checkbox")
			changeSetting(name, target->HasAttribute("checked"));
		else if (const auto value = number(event.GetParameter<Rml::String>("value", "")); value.has_value())
			changeSetting(name, *value);
		else if (target->GetTagName() == "select")
			changeSetting(name, event.GetParameter<Rml::String>("value", ""));
		else // a text field whose text isn't a number: the engine would refuse it, so show the setting as it is
			requestSettings();
	}

	void AutomationPanel::requestSettings()
	{
		m_binding.send("automation.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					showSettings(result.value);
			});
	}

	void AutomationPanel::showSettings(const Json& settings)
	{
		if (!m_root)
			return;
		Rml::Element& root = *m_root.get();
		// What is shown here mustn't go back to the engine as a change: an older answer would undo a click whose
		// automation.set is still on its way.
		m_showing = true;
		for (const char* name : {"showDataOnTracks", "virginTerritory", "continueOnTransportJump", "revealOnWrite"})
			if (Rml::Element* control = settingControl(root, name))
			{
				if (settings.value(name, false))
					control->SetAttribute("checked", "");
				else
					control->RemoveAttribute("checked");
			}
		for (const char* name : {"lastTouchedParameter", "freezeTrim"})
			if (Rml::Element* control = settingControl(root, name))
				if (auto* select = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(control))
					select->SetValue(settings.value(name, std::string()));
		for (const char* name : {"returnTime", "reductionLevel", "spikeDetectionRange"})
			if (Rml::Element* control = settingControl(root, name))
				if (auto* input = rmlui_dynamic_cast<Rml::ElementFormControlInput*>(control))
					input->SetValue(widgets::format(static_cast<float>(settings.value(name, 0.0))));
		m_showing = false;
	}

	void AutomationPanel::requestPanelState()
	{
		m_binding.send("settings.get", {{"key", g_panelStateKey}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					showPanelState(result.value.at("value"));
			});
	}

	void AutomationPanel::showPanelState(const Json& state)
	{
		m_view = state.value("view", "horizontal");
		m_page = state.value("page", "operations");
		if (!m_root)
			return;
		Rml::Element& root = *m_root.get();
		setClass(root, "vertical", m_view == "vertical");
		for (const char* each : {"operations", "settings"})
		{
			if (Rml::Element* tab = root.QuerySelector(std::string(".automation-tab[page=\"") + each + "\"]"))
				setClass(*tab, "checked", m_page == each);
			if (Rml::Element* shown = root.QuerySelector(std::string(".automation-page.") + each))
				setClass(*shown, "hidden", m_page != each);
		}
	}

	void AutomationPanel::setPage(const std::string& page)
	{
		if (page == m_page || (page != "operations" && page != "settings"))
			return;
		m_page = page;
		if (m_root)
			showPanelState(Json{{"view", m_view}, {"page", m_page}});
		m_binding.send("settings.set", {{"key", g_panelStateKey}, {"value", {{"view", m_view}, {"page", m_page}}}});
	}

	void AutomationPanel::setView(const std::string& view)
	{
		if (view == m_view || (view != "horizontal" && view != "vertical"))
			return;
		m_view = view;
		if (m_root)
			showPanelState(Json{{"view", m_view}, {"page", m_page}});
		m_binding.send("settings.set", {{"key", g_panelStateKey}, {"value", {{"view", m_view}, {"page", m_page}}}});
	}

	void AutomationPanel::changeSetting(const std::string& name, const Json& value)
	{
		m_binding.send("automation.set", {{name, value}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && !result.ok())
					requestSettings(); // refused: show the setting as it is
			});
	}

	void AutomationPanel::function(const std::string& name)
	{
		// What a menu item runs (reference manual p. 889): a document command the panel sends itself without
		// parameters, or a UI command that runs in the project window, which has the selected tracks, the locators
		// and the automation clipboard.
		const std::pair<const char*, const char*> documentFunctions[] = {
			{"deleteAll", "automation.delete"},
			{"freezeTrimAll", "automation.freezeTrim"},
		};
		for (const auto& [item, command] : documentFunctions)
			if (name == item)
			{
				m_binding.send(command, Json::object());
				return;
			}
		const std::pair<const char*, const char*> functions[] = {
			{"deleteSelectedTracks", "automation.deleteSelectedTracks"},
			{"deleteInRange", "automation.deleteInRange"},
			{"fillGapsSelectedTracks", "automation.fillGapsSelectedTracks"},
			{"fillGapsCurrentValue", "automation.fillGapsCurrentValue"},
			{"freezeTrimSelectedTracks", "automation.freezeTrimSelectedTracks"},
			{"copyAll", "track.copyAutomationAll"},
			{"copySelected", "track.copyAutomationSelected"},
			{"copySelectedParameters", "track.copyAutomationSelectedParameters"},
			{"pasteAll", "track.pasteAutomationAll"},
			{"pasteSelected", "track.pasteAutomationSelected"},
			{"pasteSelectedParameters", "track.pasteAutomationSelectedParameters"},
		};
		for (const auto& [item, command] : functions)
			if (name == item)
			{
				m_runCommand(command);
				return;
			}
	}
}
