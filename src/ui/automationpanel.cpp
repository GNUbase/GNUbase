// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/automationpanel.h"

#include "ui/widgetutils.h"

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/Traits.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>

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

		void setChecked(Rml::Element& element, bool checked)
		{
			if (checked && !element.HasAttribute("checked"))
				element.SetAttribute("checked", "");
			else if (!checked && element.HasAttribute("checked"))
				element.RemoveAttribute("checked");
		}

		// The panel's own markup: the Operations and Settings pages (reference manual pp. 882-883), the view switch,
		// the Automation Functions menu button and the write mode, Trim and Fill controls (pp. 884-891).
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
			R"(<button class="toggle text" mode="touch" title="Touch">Touch</button>)"
			R"(<button class="toggle text" mode="latch" title="Auto-Latch">Auto-Latch</button>)"
			R"(<button class="toggle text" mode="crossover" title="Cross-Over">Cross-Over</button>)"
			R"(<button class="toggle text" setting="trim" title="Trim">Trim</button>)"
			R"(<div class="automation-group">)"
			R"(<span class="automation-group-label">Fill</span>)"
			R"(<button class="toggle text" setting="fillToPunch" title="Fill To Punch">To Punch</button>)"
			R"(<button class="toggle text" setting="fillToStart" title="Fill To Start">To Start</button>)"
			R"(<button class="toggle text" setting="fillToEnd" title="Fill To End">To End</button>)"
			R"(<button class="toggle text" setting="fillLoop" title="Fill Loop">Loop</button>)"
			R"(<button class="toggle text" setting="fillGaps" title="Fill Gaps">Gaps</button>)"
			R"(</div>)"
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

		// The Settings page's number fields.
		constexpr std::array<const char*, 3> g_numberFields = {"returnTime", "reductionLevel", "spikeDetectionRange"};

		std::string shownNumber(const Json& settings, const std::string& name)
		{
			return widgets::format(static_cast<float>(settings.value(name, 0.0)));
		}

		Rml::ElementFormControlInput* numberField(Rml::Element& element)
		{
			const auto name = element.GetAttribute<Rml::String>("setting", "");
			return std::find(g_numberFields.begin(), g_numberFields.end(), name) != g_numberFields.end()
				? rmlui_dynamic_cast<Rml::ElementFormControlInput*>(&element)
				: nullptr;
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
			m_root->AddEventListener(Rml::EventId::Blur, this, true);    // blur doesn't bubble
			m_root->AddEventListener(Rml::EventId::Keydown, this, true); // before the number fields take Escape
		}
		// The Operations page's write mode, Trim and Fill controls and the Settings page follow the settings, whichever
		// client changed them; the panel's own state follows ui.automationPanel, so MCP and Lua switch the view and the
		// page too.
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
			m_root->RemoveEventListener(Rml::EventId::Blur, this, true);
			m_root->RemoveEventListener(Rml::EventId::Keydown, this, true);
		}
	}

	void AutomationPanel::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr || !m_root)
			return;
		if (Rml::ElementFormControlInput* field = numberField(*target))
		{
			// Enter and Escape leave the field; leaving it sends what was typed, which Escape takes back first (#2963).
			if (event.GetId() == Rml::EventId::Blur)
			{
				sendNumber(*field);
			}
			else if (event.GetId() == Rml::EventId::Change && event.GetParameter<bool>("linebreak", false))
			{
				field->Blur();
			}
			else if (event.GetId() == Rml::EventId::Keydown &&
				event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN) == Rml::Input::KI_ESCAPE)
			{
				showNumber(*field);
				field->Blur();
				event.StopPropagation();
			}
			return;
		}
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
				if (const auto mode = up->GetAttribute<Rml::String>("mode", ""); !mode.empty())
				{
					changeSetting("writeMode", mode);
					return;
				}
				const auto setting = up->GetAttribute<Rml::String>("setting", "");
				if (setting == "trim" || (setting.rfind("fill", 0) == 0 && setting.size() > 4))
				{
					changeSetting(setting, !up->HasAttribute("checked"));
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
		else if (target->GetTagName() == "select")
			changeSetting(name, event.GetParameter<Rml::String>("value", ""));
	}

	void AutomationPanel::showNumber(Rml::ElementFormControlInput& field)
	{
		const auto name = field.GetAttribute<Rml::String>("setting", "");
		field.SetValue(shownNumber(m_settings, name));
	}

	void AutomationPanel::sendNumber(Rml::ElementFormControlInput& field)
	{
		const auto name = field.GetAttribute<Rml::String>("setting", "");
		const std::string text = field.GetValue();
		if (text == shownNumber(m_settings, name))
			return; // as shown, which may have fewer decimals than the setting
		if (const auto value = number(text); value.has_value() && *value != m_settings.value(name, 0.0))
			changeSetting(name, *value);
		else
			showNumber(field);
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
		const Json before = std::exchange(m_settings, settings);
		// What is shown here mustn't go back to the engine as a change: an older answer would undo a click whose
		// automation.set is still on its way.
		m_showing = true;
		for (const char* name : {"showDataOnTracks", "virginTerritory", "continueOnTransportJump", "revealOnWrite"})
			if (Rml::Element* control = settingControl(root, name))
				setChecked(*control, settings.value(name, false));
		for (const char* mode : {"touch", "latch", "crossover"})
			if (Rml::Element* control = root.QuerySelector(std::string("button[mode=\"") + mode + "\"]"))
				setChecked(*control, settings.value("writeMode", "latch") == mode);
		for (const char* name : {"trim", "fillToPunch", "fillToStart", "fillToEnd", "fillLoop", "fillGaps"})
			if (Rml::Element* control = settingControl(root, name))
				setChecked(*control, settings.value(name, false));
		for (const char* name : {"lastTouchedParameter", "freezeTrim"})
			if (Rml::Element* control = settingControl(root, name))
				if (auto* select = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(control))
					select->SetValue(settings.value(name, std::string()));
		for (const char* name : g_numberFields)
			if (Rml::Element* control = settingControl(root, name))
				if (Rml::ElementFormControlInput* field = numberField(*control); field != nullptr &&
					(!field->IsPseudoClassSet("focus") || field->GetValue() == shownNumber(before, name)))
					showNumber(*field); // what the user is typing stays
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
