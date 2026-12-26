// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/automationpanel.h"

#include "ui/localization.h"
#include "ui/stringtable.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>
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

		// The parameter groups of Suspend Read and Suspend Write (reference manual pp. 892-893), as automation.set
		// names them, with the ids of their buttons' labels.
		constexpr std::array<std::pair<const char*, const char*>, 8> g_groups = {{{"volume", "automationPanel.volume"},
			{"pan", "automationPanel.pan"}, {"eq", "automationPanel.eq"}, {"dynamics", "automationPanel.dynamics"},
			{"sends", "automationPanel.sends"}, {"inserts", "automationPanel.inserts"},
			{"mute", "automationPanel.mute"}, {"others", "automationPanel.others"}}};

		Json allGroups()
		{
			Json groups = Json::array();
			for (const auto& [group, label] : g_groups)
				groups.push_back(group);
			return groups;
		}

		// A button as the panel's pages have them; it is on while it has the attribute checked. title is the tooltip's
		// plain text, label the contents' RML.
		std::string toggleButton(const std::string& attributes, const std::string& title, const std::string& label)
		{
			return R"(<button class="toggle text" )" + attributes + R"( title=")" +
				Rml::StringUtilities::EncodeRml(title) + R"(">)" + label + "</button>";
		}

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

		// The Operations page's columns: Fill (pp. 890-892), a lock on an option that stays on, and Suspend Read and
		// Suspend Write (pp. 892-893).
		std::string columnsRml(const StringTable& strings)
		{
			const auto encoded = [&strings](const char* id)
			{ return Rml::StringUtilities::EncodeRml(strings.text(id)); };
			std::string rml = R"(<div class="automation-columns"><div class="automation-column fill">)"
							  R"(<span class="automation-heading" data-i18n="automationPanel.fill"/>)";
			const std::array<std::pair<const char*, const char*>, 5> fills = {
				{{"fillToPunch", "automationPanel.toPunch"}, {"fillToStart", "automationPanel.toStart"},
					{"fillToEnd", "automationPanel.toEnd"}, {"fillLoop", "automationPanel.loop"},
					{"fillGaps", "automationPanel.gaps"}}};
			for (const auto& [setting, label] : fills)
				rml += toggleButton(std::string("setting=\"") + setting + "\"",
					strings.text("automationPanel.fillTip", {{"option", strings.text(label)}}),
					encoded(label) + R"(<svg class="icon automation-lock" src="../icons/general-lock.svg"/>)");
			rml += "</div>";
			struct Column
			{
				const char* setting;
				const char* heading;
				const char* tip;
			};
			const std::array<Column, 2> suspends = {
				{{"suspendRead", "automationPanel.suspendRead", "automationPanel.suspendReadTip"},
					{"suspendWrite", "automationPanel.suspendWrite", "automationPanel.suspendWriteTip"}}};
			for (const Column& column : suspends)
			{
				rml += R"(<div class="automation-column"><span class="automation-heading">)" + encoded(column.heading) +
					"</span>";
				const auto button = [&](const char* group, const char* label)
				{
					return toggleButton(std::string("suspend=\"") + column.setting + "\" group=\"" + group + "\"",
						strings.text(column.tip, {{"group", strings.text(label)}}), encoded(label));
				};
				for (const auto& [group, label] : g_groups)
					rml += button(group, label);
				rml += button("all", "automationPanel.setAll") + "</div>";
			}
			// The Show options (p. 893), UI commands of the project window but for Used Only, a setting of the panel.
			rml +=
				R"(<div class="automation-column show"><span class="automation-heading" data-i18n="automationPanel.show"/>)";
			const std::array<std::pair<const char*, const char*>, 6> shows = {
				{{"automation.showVolume", "automationPanel.volume"}, {"automation.showPan", "automationPanel.pan"},
					{"automation.showEq", "automationPanel.eq"},
					{"automation.showDynamics", "automationPanel.dynamics"},
					{"automation.showSends", "automationPanel.sends"},
					{"automation.showInserts", "automationPanel.inserts"}}};
			for (const auto& [command, label] : shows)
				rml += toggleButton(std::string("run=\"") + command + "\"",
					strings.text("automationPanel.showTip", {{"group", strings.text(label)}}), encoded(label));
			rml += toggleButton("option=\"usedOnly\"", strings.text("automationPanel.usedOnlyTip"),
					   encoded("automationPanel.usedOnly")) +
				toggleButton("run=\"track.showUsedAutomation\"", strings.text("automationPanel.showUsed"),
					encoded("automationPanel.showUsed")) +
				toggleButton("run=\"track.hideAllAutomation\"", strings.text("automationPanel.hideAll"),
					encoded("automationPanel.hideAll"));
			return rml + "</div></div>";
		}

		// The panel's own markup: the Operations and Settings pages (reference manual pp. 882-883), the view switch,
		// the Read, Write and Suspend buttons for all tracks (p. 885), the write mode and Trim buttons (pp. 885-888),
		// the Automation Functions menu button and the Operations page's columns. localize fills in the data-i18n
		// texts.
		std::string panelRml(const StringTable& strings)
		{
			return std::string(
					   R"(<div class="automation-panel">)"
					   R"(<div class="automation-tabs">)"
					   R"(<button class="automation-tab" page="operations" )"
					   R"(data-i18n-title="automationPanel.operations" data-i18n="automationPanel.operations"/>)"
					   R"(<button class="automation-tab" page="settings" )"
					   R"(data-i18n-title="automationPanel.settings" data-i18n="automationPanel.settings"/>)"
					   R"(<button class="automation-view icon-only" data-i18n-title="automationPanel.switchView">)"
					   R"(<svg class="icon" src="../icons/general-more.svg"/></button>)"
					   R"(</div>)"
					   R"(<div class="automation-page operations">)"
					   R"(<button class="automation-functions" menu="automation-functions-menu" )"
					   R"(data-i18n-title="automationPanel.functions" data-i18n="automationPanel.functions"/>)"
					   R"(<button class="toggle text" all="read" data-i18n-title="automationPanel.readAllTip" )"
					   R"(data-i18n="automationPanel.readAllShort"/>)"
					   R"(<button class="toggle text" all="write" data-i18n-title="automationPanel.writeAllTip" )"
					   R"(data-i18n="automationPanel.writeAllShort"/>)"
					   R"(<button class="toggle text" all="suspend" data-i18n-title="automationPanel.suspendAllTip" )"
					   R"(data-i18n="automationPanel.suspendAllShort"/>)"
					   R"(<button class="toggle text" mode="touch" data-i18n-title="automationMode.touch" )"
					   R"(data-i18n="automationMode.touch"/>)"
					   R"(<button class="toggle text" mode="latch" data-i18n-title="automationMode.latch" )"
					   R"(data-i18n="automationMode.latch"/>)"
					   R"(<button class="toggle text" mode="crossover" data-i18n-title="automationMode.crossover" )"
					   R"(data-i18n="automationMode.crossover"/>)"
					   R"(<button class="toggle text" setting="trim" data-i18n-title="automationPanel.trim" )"
					   R"(data-i18n="automationPanel.trim"/>)") +
				columnsRml(strings) +
				R"(</div>)"
				R"(<div class="automation-page settings">)"
				R"(<label class="automation-option"><input type="checkbox" setting="showDataOnTracks"/>)"
				R"(<span data-i18n="automationPanel.showDataOnTracks"/></label>)"
				R"(<label class="automation-option"><input type="checkbox" setting="virginTerritory"/>)"
				R"(<span data-i18n="automationPanel.virginTerritory"/></label>)"
				R"(<label class="automation-option"><input type="checkbox" setting="continueOnTransportJump"/>)"
				R"(<span data-i18n="automationPanel.continueOnTransportJump"/></label>)"
				R"(<label class="automation-option"><input type="checkbox" setting="revealOnWrite"/>)"
				R"(<span data-i18n="automationPanel.revealOnWrite"/></label>)"
				R"(<label class="automation-option"><span data-i18n="automationPanel.lastTouchedParameter"/>)"
				R"(<select setting="lastTouchedParameter" data-i18n-title="automationPanel.lastTouchedParameter">)"
				R"(<option value="off" data-i18n="common.off"/>)"
				R"(<option value="atTop" data-i18n="automationPanel.atTop"/>)"
				R"(<option value="nextAutomationTrack" data-i18n="automationPanel.nextAutomationTrack"/>)"
				R"(</select></label>)"
				R"(<label class="automation-option"><span data-i18n="automationPanel.returnTime"/>)"
				R"(<input type="text" setting="returnTime" data-i18n-title="automationPanel.returnTimeTip"/></label>)"
				R"(<label class="automation-option"><span data-i18n="automationPanel.reductionLevel"/>)"
				R"(<input type="text" setting="reductionLevel" )"
				R"(data-i18n-title="automationPanel.reductionLevelTip"/></label>)"
				R"(<label class="automation-option"><span data-i18n="automationPanel.spikeDetectionRange"/>)"
				R"(<input type="text" setting="spikeDetectionRange" )"
				R"(data-i18n-title="automationPanel.spikeDetectionRangeTip"/></label>)"
				R"(<label class="automation-option"><span data-i18n="automationPanel.freezeTrim"/>)"
				R"(<select setting="freezeTrim" data-i18n-title="automationPanel.freezeTrim">)"
				R"(<option value="manually" data-i18n="automationPanel.manually"/>)"
				R"(<option value="onPassEnd" data-i18n="automationPanel.onPassEnd"/>)"
				R"(<option value="onLeavingTrimMode" data-i18n="automationPanel.onLeavingTrimMode"/>)"
				R"(</select></label>)"
				R"(</div>)"
				R"(</div>)";
		}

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

	AutomationPanel::AutomationPanel(EngineBinding& binding, ProjectReads& reads, const StringTable& strings,
		Rml::Element& element, std::function<void(const std::string& command)> runCommand)
		: m_binding(binding), m_reads(reads), m_strings(strings), m_runCommand(std::move(runCommand))
	{
		element.SetInnerRML(panelRml(strings));
		localize(element, strings);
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
		m_subscriptions.push_back(m_binding.on("project.reset",
			[this](const engine::Event&)
			{
				requestSettings();
				requestSwitches();
			}));
		// What the R and W buttons for all tracks show follows the lanes, tracks and busses. Read after history.changed
		// as the other views do, so that they share one project.get: asked after an earlier event, the panel's read
		// would go out first and theirs would need a second one (#625).
		m_subscriptions.push_back(m_binding.on("history.changed",
			[this](const engine::Event& event)
			{
				if (!changedOnly(event, {"channel.changed", "bus.volume.changed", "bus.sections.changed"}))
					requestSwitches();
			}));
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				if (event.data.at("values").contains(g_panelStateKey))
					showPanelState(event.data.at("values").at(g_panelStateKey));
			}));
		requestSettings();
		requestSwitches();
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
				if (const auto command = up->GetAttribute<Rml::String>("run", ""); !command.empty())
				{
					m_runCommand(command);
					return;
				}
				if (up->GetAttribute<Rml::String>("option", "") == "usedOnly")
				{
					m_usedOnly = !m_usedOnly;
					savePanelState();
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
				const bool checked = up->HasAttribute("checked");
				if (const auto all = up->GetAttribute<Rml::String>("all", ""); !all.empty())
				{
					if (all == "suspend")
					{
						const Json groups = checked ? Json::array() : allGroups();
						m_suspendRead = groups;
						m_suspendWrite = groups;
						showSuspended();
						change({{"suspendRead", groups}, {"suspendWrite", groups}});
					}
					else
					{
						switchAll(all, !checked);
					}
					return;
				}
				if (const auto suspend = up->GetAttribute<Rml::String>("suspend", ""); !suspend.empty())
				{
					toggleSuspend(suspend, up->GetAttribute<Rml::String>("group", ""));
					return;
				}
				const auto setting = up->GetAttribute<Rml::String>("setting", "");
				if (setting == "trim")
				{
					changeSetting(setting, !checked);
					return;
				}
				if (setting.rfind("fill", 0) == 0)
				{
					// A click turns the option on for the next pass, a second one keeps it on (the lock), a third
					// turns it off (p. 892).
					if (!checked)
						change({{setting, true}, {setting + "Once", true}});
					else if (up->IsClassSet("locked"))
						changeSetting(setting, false);
					else
						changeSetting(setting + "Once", false);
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
			{
				setChecked(*control, settings.value(name, false));
				if (std::string(name) != "trim")
					setClass(*control, "locked",
						settings.value(name, false) && !settings.value(std::string(name) + "Once", false));
			}
		if (m_suspendsOut == 0)
			takeSuspended(settings);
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

	void AutomationPanel::takeSuspended(const Json& settings)
	{
		m_suspendRead = settings.value("suspendRead", Json::array());
		m_suspendWrite = settings.value("suspendWrite", Json::array());
		showSuspended();
	}

	void AutomationPanel::showSuspended()
	{
		if (!m_root)
			return;
		Rml::Element& root = *m_root.get();
		const std::array<std::pair<const char*, const Json*>, 2> columns = {
			{{"suspendRead", &m_suspendRead}, {"suspendWrite", &m_suspendWrite}}};
		for (const auto& [name, suspended] : columns)
		{
			const std::string column = std::string("button[suspend=\"") + name + "\"][group=\"";
			for (const auto& [group, label] : g_groups)
				if (Rml::Element* button = root.QuerySelector(column + group + "\"]"))
					setChecked(*button, std::find(suspended->begin(), suspended->end(), group) != suspended->end());
			if (Rml::Element* button = root.QuerySelector(column + "all\"]"))
				setChecked(*button, suspended->size() == g_groups.size());
		}
		if (Rml::Element* button = root.QuerySelector("button[all=\"suspend\"]"))
			setChecked(*button, m_suspendRead.size() == g_groups.size() && m_suspendWrite.size() == g_groups.size());
	}

	void AutomationPanel::toggleSuspend(const std::string& setting, const std::string& group)
	{
		Json& suspended = setting == "suspendRead" ? m_suspendRead : m_suspendWrite;
		if (group == "all")
			// With any of them on, Set All turns all off (pp. 892-893).
			suspended = suspended.empty() ? allGroups() : Json::array();
		else if (const auto found = std::find(suspended.begin(), suspended.end(), group); found != suspended.end())
			suspended.erase(found);
		else
			suspended.push_back(group);
		showSuspended(); // at once, so that a second click before the answer goes on from here
		changeSetting(setting, suspended);
	}

	void AutomationPanel::requestSwitches()
	{
		m_reads.read(
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					showSwitches(result.value);
			});
	}

	void AutomationPanel::showSwitches(const Json& project)
	{
		if (!m_root)
			return;
		const Json& lanes = project.at("automation");
		const bool read = !lanes.empty() &&
			std::all_of(lanes.begin(), lanes.end(), [](const Json& lane) { return lane.value("read", false); });
		size_t writers = 0;
		bool write = true;
		for (const char* kind : {"tracks", "busses"})
			for (const Json& each : project.at(kind))
				if (kind == std::string("busses") || each.value("channel", 0) != 0)
				{
					++writers;
					write = write && each.value("writeAutomation", false);
				}
		if (Rml::Element* button = m_root->QuerySelector("button[all=\"read\"]"))
			setChecked(*button, read);
		if (Rml::Element* button = m_root->QuerySelector("button[all=\"write\"]"))
			setChecked(*button, write && writers > 0);
	}

	void AutomationPanel::switchAll(const std::string& what, bool on)
	{
		m_binding.send("project.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive), what, on](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				Json commands = Json::array();
				const auto add = [&commands](const char* command, Json parameters)
				{ commands.push_back({{"command", command}, {"parameters", std::move(parameters)}}); };
				for (const Json& lane : result.value.at("automation"))
					if (what == "read" ? lane.value("read", false) != on : !on && lane.value("write", false))
						add("automationLane.set", {{"lane", lane.at("id")}, {what, on}});
				if (what == "write")
				{
					for (const Json& track : result.value.at("tracks"))
						if (track.value("channel", 0) != 0 && track.value("writeAutomation", false) != on)
							add("track.set", {{"track", track.at("id")}, {"writeAutomation", on}});
					for (const Json& bus : result.value.at("busses"))
						if (bus.value("writeAutomation", false) != on)
							add("bus.set", {{"bus", bus.at("id")}, {"writeAutomation", on}});
				}
				if (!commands.empty())
					m_binding.send("history.transaction",
						{{"description",
							 m_strings.text(what == "read" ? "undo.readAutomation" : "undo.writeAutomation")},
							{"commands", std::move(commands)}});
			});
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
		m_usedOnly = state.value("usedOnly", false);
		if (!m_root)
			return;
		Rml::Element& root = *m_root.get();
		setClass(root, "vertical", m_view == "vertical");
		if (Rml::Element* button = root.QuerySelector("button[option=\"usedOnly\"]"))
			setChecked(*button, m_usedOnly);
		for (const char* each : {"operations", "settings"})
		{
			if (Rml::Element* tab = root.QuerySelector(std::string(".automation-tab[page=\"") + each + "\"]"))
				setClass(*tab, "checked", m_page == each);
			if (Rml::Element* shown = root.QuerySelector(std::string(".automation-page.") + each))
				setClass(*shown, "hidden", m_page != each);
		}
	}

	void AutomationPanel::savePanelState()
	{
		const Json state = {{"view", m_view}, {"page", m_page}, {"usedOnly", m_usedOnly}};
		showPanelState(state);
		m_binding.send("settings.set", {{"key", g_panelStateKey}, {"value", state}});
	}

	void AutomationPanel::setPage(const std::string& page)
	{
		if (page == m_page || (page != "operations" && page != "settings"))
			return;
		m_page = page;
		savePanelState();
	}

	void AutomationPanel::setView(const std::string& view)
	{
		if (view == m_view || (view != "horizontal" && view != "vertical"))
			return;
		m_view = view;
		savePanelState();
	}

	void AutomationPanel::changeSetting(const std::string& name, const Json& value)
	{
		change({{name, value}});
	}

	void AutomationPanel::change(const Json& settings)
	{
		const bool suspends = settings.contains("suspendRead") || settings.contains("suspendWrite");
		if (suspends)
			++m_suspendsOut;
		m_binding.send("automation.set", settings,
			[this, alive = std::weak_ptr<bool>(m_alive), suspends](const engine::Result& result)
			{
				if (alive.expired())
					return;
				// The last one's answer has the lists as all of them left them.
				if (suspends && --m_suspendsOut == 0 && result.ok())
					takeSuspended(result.value);
				if (!result.ok())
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
