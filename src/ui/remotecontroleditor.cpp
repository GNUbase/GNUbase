// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/remotecontroleditor.h"

#include "ui/localization.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>
#include <RmlUi/Core/Types.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		// The control styles of knobs and switches with the string ids of their names, in the engine's order
		// (reference manual pp. 1085-1086).
		struct ControlType
		{
			const char* id;
			const char* stringId;
		};
		constexpr std::array<ControlType, 7> g_knobTypes = {{{"standard", "remoteControlEditor.knobStandard"},
			{"toggleSwitch", "remoteControlEditor.knobToggleSwitch"}, {"ledRing", "remoteControlEditor.knobLedRing"},
			{"ledRingCounterClockwise", "remoteControlEditor.knobLedRingCounterClockwise"},
			{"centerWidth", "remoteControlEditor.knobCenterWidth"},
			{"centerNeutral", "remoteControlEditor.knobCenterNeutral"},
			{"singleDot", "remoteControlEditor.knobSingleDot"}}};
		constexpr std::array<ControlType, 6> g_switchTypes = {{{"momentary", "remoteControlEditor.switchMomentary"},
			{"increasingStepwise", "remoteControlEditor.switchIncreasingStepwise"},
			{"decreasingStepwise", "remoteControlEditor.switchDecreasingStepwise"},
			{"increasingStepwiseCycle", "remoteControlEditor.switchIncreasingStepwiseCycle"},
			{"decreasingStepwiseCycle", "remoteControlEditor.switchDecreasingStepwiseCycle"},
			{"smartSwitch", "remoteControlEditor.switchSmartSwitch"}}};

		// The labels of a cell, as long as they may be, with the attribute that names their text.
		struct Label
		{
			const char* which;
			size_t characters;
			const char* attribute;
		};
		constexpr std::array<Label, 3> g_labels = {{{"long", 128, R"rml(data-i18n="remoteControlEditor.labelLong")rml"},
			{"short", 8, R"rml(data-i18n="remoteControlEditor.labelShort")rml"},
			{"tiny", 4, R"rml(data-i18n="remoteControlEditor.labelTiny")rml"}}};

		std::string encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}

		std::string option(const std::string& value, const std::string& text, bool selected, bool userData)
		{
			return "<option value=\"" + encode(value) + "\"" + (selected ? " selected" : "") +
				(userData ? " data-i18n-user=\"\"" : "") + ">" + encode(text) + "</option>";
		}

		// The text cut to the characters that a label of the cell allows.
		std::string clipped(const std::string& text, size_t characters)
		{
			size_t counted = 0;
			for (size_t at = 0; at < text.size(); ++at)
			{
				if ((static_cast<unsigned char>(text.at(at)) & 0xC0U) == 0x80U)
					continue;
				if (counted == characters)
					return text.substr(0, at);
				++counted;
			}
			return text;
		}

		// A checkbox of the inspector: its attributes, whether it is on and the attribute that names its text.
		std::string check(const char* attributes, bool on, const char* label)
		{
			return std::string(R"rml(<label class="remote-inspector-check"><input type="checkbox" )rml") + attributes +
				(on ? " checked" : "") + R"rml(/><span )rml" + label + R"rml(></span></label>)rml";
		}
		// The pages and the cells that a layout has, and the switches of a cell, as its schema allows (pp. 1083,
		// 1086), and the characters of a long label.
		constexpr size_t g_maxPages = 32;
		constexpr size_t g_maxCells = 8;
		constexpr size_t g_maxSwitches = 8;
		constexpr size_t g_maxLabelLong = 128;

		// What the window hears from its document: the mouse's drag between cells, which may end anywhere in it and,
		// as a Dragend that RmlUi sends the dragged element, also outside it; the mouse's entry into a page button,
		// which turns the page while the drag goes on; and the cursor keys that move the selection between the cells
		// (pp. 1086-1087).
		constexpr std::array<Rml::EventId, 6> g_documentEvents = {Rml::EventId::Mousedown, Rml::EventId::Mousemove,
			Rml::EventId::Mouseover, Rml::EventId::Mouseup, Rml::EventId::Dragend, Rml::EventId::Keydown};

		// The cell of the layout section that an element is in, or -1.
		int cellIndex(const Rml::Element* target)
		{
			if (target == nullptr)
				return -1;
			const Rml::Element* cell = target->IsClassSet("remote-cell") ? target : target->Closest(".remote-cell");
			return cell != nullptr ? cell->GetAttribute<int>("cell", -1) : -1;
		}

		// Whether the element is a page button, which a drag's entry into it turns: RmlUi sends Mouseover once for each
		// element that comes into the hover chain, so the button itself is what counts, not the moves inside it.
		bool pageButton(const Rml::Element& element)
		{
			const Rml::String& id = element.GetId();
			return id == "remote-page-next" || id == "remote-page-previous";
		}

		// Whether the element is one that the keys type into, whose keys the layout's cursor keys leave alone. A check
		// box of the inspector types nothing, so the cursor keys move the selection while it has the focus.
		bool typing(const Rml::Element& element)
		{
			const Rml::String& tag = element.GetTagName();
			if (tag == "select" || tag == "textarea")
				return true;
			return tag == "input" && element.GetAttribute<Rml::String>("type", "text") != "checkbox";
		}

		// Whether the element is a field that the keys type text into, which Esc belongs to too. A drop-down list isn't
		// one: the user chooses in it with the keys and ends Learn mode with Esc after that (p. 1086).
		bool texting(const Rml::Element& element)
		{
			const Rml::String& tag = element.GetTagName();
			if (tag == "textarea")
				return true;
			return tag == "input" && element.GetAttribute<Rml::String>("type", "text") != "checkbox";
		}

		// Whether the element is a drop-down list whose list of options is open, which the keys choose in and Esc
		// closes.
		bool listOpen(Rml::Element& element)
		{
			auto* list = dynamic_cast<Rml::ElementFormControlSelect*>(&element);
			return list != nullptr && list->IsSelectBoxVisible();
		}
	}

	RemoteControlEditorWindow::RemoteControlEditorWindow(
		EngineBinding& binding, const StringTable& strings, ContextHelp& help, Rml::ElementDocument& document)
		: m_binding(binding), m_strings(strings), m_help(&help),
		  m_changed(binding.on("remoteControlEditor.changed", [this](const engine::Event& event) { changed(event); })),
		  m_touched(binding.on("automation.touched", [this](const engine::Event& event) { touched(event); }))
	{
		m_statusSubscription = help.subscribe([this](const Help& shown) { showStatus(shown); });
		m_document = document.GetObserverPtr();
		for (const Rml::EventId id : g_documentEvents)
			m_document->AddEventListener(id, this);
		Rml::Element* root = document.GetElementById("remote-editor");
		if (root == nullptr)
			root = document.GetFirstChild();
		if (root == nullptr)
			return;
		m_root = root->GetObserverPtr();
		root->AddEventListener(Rml::EventId::Click, this);
		root->AddEventListener(Rml::EventId::Dblclick, this);
		root->AddEventListener(Rml::EventId::Change, this);
	}

	RemoteControlEditorWindow::~RemoteControlEditorWindow()
	{
		*m_alive = false;
		if (m_help != nullptr)
			m_help->unsubscribe(m_statusSubscription);
		if (Rml::Element* document = m_document.get())
			for (const Rml::EventId id : g_documentEvents)
				document->RemoveEventListener(id, this);
		if (Rml::Element* root = m_root.get())
		{
			root->RemoveEventListener(Rml::EventId::Click, this);
			root->RemoveEventListener(Rml::EventId::Dblclick, this);
			root->RemoveEventListener(Rml::EventId::Change, this);
		}
	}

	void RemoteControlEditorWindow::show(uint64_t slot)
	{
		if (slot == 0)
			return;
		// The slot whose plug-in the window already shows keeps its layouts and the changes in them: the window only
		// comes to the front, which the caller does.
		if (slot == m_slot && loaded())
			return;
		// A refusal's message was about the plug-in that the window showed: the help of the one that it reads now
		// belongs in the status bar, which the message would hide until the next click in the window.
		dismissError();
		m_slot = slot;
		m_page = 0;
		m_cell = 0;
		m_pressed = -1;
		m_dragMoved = false;
		m_edits = 0;
		// The window starts over for another plug-in, in neither Learn mode, the Assignment Inspection View nor the
		// Cell Layout Configuration.
		m_learning = false;
		m_inspecting = false;
		m_configuring = false;
		m_control = 0;
		m_layouts = Json();
		m_original = Json();
		request();
	}

	void RemoteControlEditorWindow::request()
	{
		if (m_slot == 0)
			return;
		m_binding.send("remoteControlEditor.get", {{"slot", m_slot}},
			[this, alive = std::weak_ptr<bool>(m_alive), edits = m_edits](const engine::Result& result)
			{
				if (alive.expired() || edits != m_edits) // changes made meanwhile stay
					return;
				if (!result.ok())
				{
					refuse(result.error);
					return;
				}
				taken(result.value);
			});
	}

	void RemoteControlEditorWindow::taken(const Json& state)
	{
		m_state = state;
		// The editor shows the layouts that the plug-in has saved, or its factory layouts until it has none.
		m_layouts = state.at("layouts").empty() ? state.at("factory") : state.at("layouts");
		m_original = m_layouts;
		const Json& hardware = state.at("hardware");
		const bool known = std::any_of(m_layouts.begin(), m_layouts.end(),
			[this](const Json& layout) { return layout.at("hardware") == m_hardware; });
		if (!known && !hardware.empty())
			m_hardware = hardware.at(0).at("id").get<std::string>();
		showToolbar();
		showCells();
		showInspector();
		showActions();
	}

	void RemoteControlEditorWindow::changed(const engine::Event& event)
	{
		// Another client saved layouts: unless the editor has changes of its own that the layouts would replace, it
		// shows them. Its own Apply answers what it saved: until then m_original isn't what the engine has, and changes
		// that go back to it, such as the factory layout, would look like none.
		if (!loaded() || event.data.value("plugin", std::string()) != m_state.value("plugin", std::string()))
			return;
		if (m_applying > 0 || event.data.value("layouts", Json::array()) == m_layouts || m_layouts != m_original)
			return;
		request();
	}

	void RemoteControlEditorWindow::touched(const engine::Event& event)
	{
		// Learn mode (p. 1085): what the plug-in panel touches is the parameter that the control it edits assigns.
		if (!m_learning || !loaded())
			return;
		const Json& touched = event.data.value("touched", Json::array());
		if (touched.empty())
			return;
		const Json& target = touched.at(0).value("target", Json::object());
		if (target.value("type", std::string()) != "plugin" || target.value("slot", uint64_t{0}) != m_slot ||
			!target.contains("parameter"))
			return;
		// A parameter that the plug-in's list here doesn't have, such as a hidden one that its own window moves or one
		// that it reported after the editor read the list, isn't one that a layout may assign: the engine would refuse
		// the whole Apply with it.
		const Json& parameter = target.at("parameter");
		const Json& listed = m_state.value("parameters", Json::array());
		if (std::none_of(
				listed.begin(), listed.end(), [&parameter](const Json& each) { return each.at("id") == parameter; }))
			return;
		Json* control = learned();
		if (control == nullptr || control->at("parameter") == parameter)
			return; // a drag touches its parameter many times
		control->at("parameter") = parameter;
		// A cell that has no label yet takes the parameter's name, which is how the factory layouts name their cells.
		Json* shown = cell();
		if (shown != nullptr && shown->at("label").at("long").get<std::string>().empty())
			shown->at("label")["long"] = clipped(parameterName(parameter), g_maxLabelLong);
		++m_edits;
		showCells();
		showInspector();
		showActions();
	}

	void RemoteControlEditorWindow::showToolbar()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		if (Rml::Element* name = root->QuerySelector("#remote-plugin"))
			name->SetInnerRML(encode(m_state.value("name", std::string())));
		if (Rml::Element* layouts = root->QuerySelector("#remote-layouts"))
		{
			std::string rml;
			// The hardware types' names are the engine's, not the string table's.
			for (const Json& hardware : m_state.value("hardware", Json::array()))
				rml += option(hardware.at("id").get<std::string>(), hardware.at("name").get<std::string>(),
					hardware.at("id").get<std::string>() == m_hardware, true);
			layouts->SetInnerRML(rml);
		}
	}

	void RemoteControlEditorWindow::showCells()
	{
		Rml::Element* root = m_root.get();
		Rml::Element* cells = root != nullptr ? root->QuerySelector("#remote-cells") : nullptr;
		if (cells == nullptr)
			return;
		std::string rml;
		const Json* shown = page() != nullptr ? &page()->at("cells") : nullptr;
		for (size_t index = 0; shown != nullptr && index < shown->size(); ++index)
		{
			const Json& each = shown->at(index);
			rml += R"rml(<div class="remote-cell list-item)rml" +
				std::string(static_cast<int>(index) == m_cell ? " selected" : "") + R"rml(" cell=")rml" +
				std::to_string(index) + R"rml(" data-i18n-user=""><span class="remote-cell-label">)rml" +
				encode(each.at("label").at("long").get<std::string>()) +
				R"rml(</span><span class="remote-cell-parameter">)rml" +
				encode(parameterName(each.at("knob").at("parameter"))) + "</span></div>";
		}
		cells->SetInnerRML(rml);
		const Json* layout = working();
		const auto pages = static_cast<int>(layout != nullptr ? layout->at("pages").size() : 0);
		if (Rml::Element* number = root->QuerySelector("#remote-page"))
			number->SetInnerRML(m_strings.text(
				"remoteControlEditor.page", {{"page", std::to_string(m_page + 1)}, {"pages", std::to_string(pages)}}));
		if (Rml::Element* previous = root->QuerySelector("#remote-page-previous"))
		{
			if (m_page > 0 && !m_inspecting)
				previous->RemoveAttribute("disabled");
			else
				previous->SetAttribute("disabled", "");
		}
		if (Rml::Element* next = root->QuerySelector("#remote-page-next"))
		{
			if (layout != nullptr && m_page + 1 < pages && !m_inspecting)
				next->RemoveAttribute("disabled");
			else
				next->SetAttribute("disabled", "");
		}
		showDrag();
		showInspection();
		showConfiguration();
	}

	void RemoteControlEditorWindow::showInspection()
	{
		// The Assignment Inspection View (p. 1084): every page of the layout at once, each cell with the label and the
		// parameter of each control that it assigns, instead of the page that the editor shows.
		Rml::Element* root = m_root.get();
		Rml::Element* inspection = root != nullptr ? root->QuerySelector("#remote-inspection") : nullptr;
		if (inspection == nullptr)
			return;
		if (Rml::Element* cells = root->QuerySelector("#remote-cells"))
			cells->SetClass("hidden", m_inspecting);
		inspection->SetClass("hidden", !m_inspecting);
		const Json* layout = m_inspecting ? working() : nullptr;
		if (layout == nullptr)
		{
			inspection->SetInnerRML(std::string());
			return;
		}
		std::string rml;
		const Json& pages = layout->at("pages");
		for (size_t index = 0; index < pages.size(); ++index)
		{
			rml += R"rml(<div class="remote-inspected-page" page=")rml" + std::to_string(index) +
				R"rml("><div class="remote-inspected-head">)rml" +
				encode(m_strings.text("remoteControlEditor.page",
					{{"page", std::to_string(index + 1)}, {"pages", std::to_string(pages.size())}})) +
				"</div>";
			const Json& shown = pages.at(index).at("cells");
			for (size_t cellIndex = 0; cellIndex < shown.size(); ++cellIndex)
			{
				const Json& each = shown.at(cellIndex);
				rml += R"rml(<div class="remote-inspected-cell" cell=")rml" + std::to_string(cellIndex) +
					R"rml(" data-i18n-user=""><span class="remote-inspected-label">)rml" +
					encode(each.at("label").at("long").get<std::string>()) + "</span>";
				const auto assigned = [this, &rml](const Json& control)
				{
					if (!control.at("parameter").is_null())
						rml += R"rml(<span class="remote-inspected-parameter">)rml" +
							encode(parameterName(control.at("parameter"))) + "</span>";
				};
				assigned(each.at("knob"));
				for (const Json& control : each.at("switches"))
					assigned(control);
				rml += "</div>";
			}
			rml += "</div>";
		}
		inspection->SetInnerRML(rml);
	}

	void RemoteControlEditorWindow::showDrag()
	{
		Rml::Element* root = m_root.get();
		Rml::Element* cells = root != nullptr ? root->QuerySelector("#remote-cells") : nullptr;
		if (cells == nullptr)
			return;
		Rml::ElementList shown;
		cells->QuerySelectorAll(shown, ".remote-cell");
		for (Rml::Element* each : shown)
		{
			const int index = each->GetAttribute<int>("cell", -1);
			const bool source = m_pressed >= 0 && m_dragMoved && m_pressedPage == m_page && index == m_pressed;
			each->SetClass("dragging", source);
			each->SetClass("drop-target", m_pressed >= 0 && m_dragMoved && index == m_dropTarget && !source);
		}
	}

	void RemoteControlEditorWindow::showInspector()
	{
		Rml::Element* root = m_root.get();
		Rml::Element* inspector = root != nullptr ? root->QuerySelector("#remote-inspector") : nullptr;
		if (inspector == nullptr)
			return;
		const Json* shown = cell();
		if (shown == nullptr)
		{
			inspector->SetInnerRML(std::string());
			return;
		}
		const Json& label = shown->at("label");
		const Json& knob = shown->at("knob");
		const Json& switches = shown->at("switches");
		// The control that Learn mode edits is one of the cell that the inspector shows: a page turn, a page that went
		// and a layout that another client saved leave the ones that the cell doesn't have behind, which would mark
		// no control at all.
		m_control = std::clamp(m_control, 0, static_cast<int>(switches.size()));
		// Learn mode marks the control that it assigns to (p. 1086).
		std::string rml = R"rml(<div id="remote-knob" class="remote-inspector-section)rml" +
			std::string(m_learning && m_control == 0 ? " selected" : "") + R"rml(">)rml";
		for (const Label& each : g_labels)
			rml += R"rml(<div class="remote-inspector-row"><label class="remote-inspector-label" )rml" +
				std::string(each.attribute) + R"rml(></label><input type="text" id="remote-label-)rml" + each.which +
				R"rml(" maxlength=")rml" + std::to_string(each.characters) + R"rml(" value=")rml" +
				encode(label.at(each.which).get<std::string>()) + R"rml("/></div>)rml";
		rml +=
			R"rml(<div class="remote-inspector-row"><label class="remote-inspector-label" data-i18n="remoteControlEditor.parameter"></label><select id="remote-knob-parameter">)rml" +
			parameterOptions(knob.at("parameter")) + "</select></div>";
		rml +=
			R"rml(<div class="remote-inspector-row"><label class="remote-inspector-label" data-i18n="remoteControlEditor.controlType"></label><select id="remote-knob-type">)rml" +
			typeOptions(true, knob.at("type").get<std::string>()) + "</select></div>";
		rml += R"rml(<div class="remote-inspector-checks">)rml" +
			check(R"rml(id="remote-knob-invert")rml", knob.at("invert").get<bool>(),
				R"rml(data-i18n="remoteControlEditor.invert")rml") +
			check(R"rml(id="remote-knob-hide")rml", knob.at("hideWhenInactive").get<bool>(),
				R"rml(data-i18n="remoteControlEditor.hideWhenInactive")rml") +
			"</div></div>";
		rml +=
			R"rml(<div class="remote-inspector-section"><div class="remote-inspector-head" data-i18n="remoteControlEditor.switches"></div><div id="remote-switches">)rml";
		for (size_t index = 0; index < switches.size(); ++index)
		{
			const Json& each = switches.at(index);
			rml += R"rml(<div class="remote-switch)rml" +
				std::string(m_learning && m_control == static_cast<int>(index) + 1 ? " selected" : "") +
				R"rml(" switch=")rml" + std::to_string(index) + R"rml(">)rml" +
				R"rml(<div class="remote-inspector-row"><label class="remote-inspector-label" data-i18n="remoteControlEditor.parameter"></label>)rml" +
				"<select class=\"remote-switch-parameter\">" + parameterOptions(each.at("parameter")) + "</select>" +
				R"rml(</div><div class="remote-inspector-row"><label class="remote-inspector-label" data-i18n="remoteControlEditor.controlType"></label>)rml" +
				"<select class=\"remote-switch-type\">" + typeOptions(false, each.at("type").get<std::string>()) +
				"</select></div>" + R"rml(<div class="remote-inspector-checks">)rml" +
				check(R"rml(class="remote-switch-invert")rml", each.at("invert").get<bool>(),
					R"rml(data-i18n="remoteControlEditor.invert")rml") +
				check(R"rml(class="remote-switch-hide")rml", each.at("hideWhenInactive").get<bool>(),
					R"rml(data-i18n="remoteControlEditor.hideWhenInactive")rml") +
				"</div></div>";
		}
		rml += "</div></div>";
		inspector->SetInnerRML(rml);
		localize(*inspector, m_strings);
	}

	void RemoteControlEditorWindow::showActions()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		const bool dirty = loaded() && m_layouts != m_original;
		// A layout has at least one page and at most 32 (p. 1087): Add New Page and Remove Current Page show which is
		// there to do.
		const Json* layout = working();
		const size_t pages = layout != nullptr ? layout->at("pages").size() : 0;
		const std::pair<const char*, bool> actions[] = {{"#remote-apply", dirty}, {"#remote-factory", loaded()},
			{"#remote-remove", loaded()}, {"#remote-page-add", loaded() && pages < g_maxPages && !m_inspecting},
			{"#remote-page-remove", loaded() && pages > 1 && !m_inspecting}};
		for (const auto& [selector, enabled] : actions)
			if (Rml::Element* action = root->QuerySelector(selector))
			{
				if (enabled)
					action->RemoveAttribute("disabled");
				else
					action->SetAttribute("disabled", "");
			}
		if (Rml::Element* layouts = root->QuerySelector("#remote-layouts"))
		{
			if (loaded())
				layouts->RemoveAttribute("disabled");
			else
				layouts->SetAttribute("disabled", "");
		}
		// Learn mode and the Assignment Inspection View are on only while the editor has a layout to edit.
		const std::pair<const char*, bool> toggles[] = {
			{"#remote-learn", m_learning}, {"#remote-inspect", m_inspecting}};
		for (const auto& [selector, on] : toggles)
			if (Rml::Element* toggle = root->QuerySelector(selector))
			{
				if (loaded())
					toggle->RemoveAttribute("disabled");
				else
					toggle->SetAttribute("disabled", "");
				toggle->SetClass("checked", on && loaded());
			}
		// Set up Cell Layout shows while the layout's page does, which the Assignment Inspection View hides.
		if (Rml::Element* setup = root->QuerySelector("#remote-cell-layout"))
		{
			const bool available = loaded() && !m_inspecting;
			if (available)
				setup->RemoveAttribute("disabled");
			else
				setup->SetAttribute("disabled", "");
			setup->SetClass("checked", m_configuring && available);
		}
	}

	void RemoteControlEditorWindow::showStatus(const Help& help)
	{
		Rml::Element* root = m_root.get();
		Rml::Element* status = root != nullptr ? root->QuerySelector("#remote-status") : nullptr;
		if (status == nullptr)
			return;
		// A refused Apply's message stays until the user acts on the window again: the help of the next element under
		// the mouse would replace it at once.
		if (!m_error.empty())
			return;
		// The help of every window comes here: only the elements of this one show.
		Rml::Context* context = root->GetContext();
		const Rml::Element* hovered = context != nullptr ? context->GetHoverElement() : nullptr;
		if (hovered == nullptr || hovered->GetOwnerDocument() != root->GetOwnerDocument())
			return;
		status->SetInnerRML(encode(help.description.empty() ? help.name : help.description));
	}

	void RemoteControlEditorWindow::showError(const std::string& message)
	{
		m_error = message;
		if (Rml::Element* root = m_root.get())
			if (Rml::Element* status = root->QuerySelector("#remote-status"))
				status->SetInnerRML(encode(message));
	}

	void RemoteControlEditorWindow::dismissError()
	{
		if (m_error.empty())
			return;
		m_error.clear();
		if (Rml::Element* root = m_root.get())
			if (Rml::Element* status = root->QuerySelector("#remote-status"))
				status->SetInnerRML(std::string());
	}

	void RemoteControlEditorWindow::refuse(const std::string& message)
	{
		m_layouts = Json();
		m_original = Json();
		m_learning = false;
		m_inspecting = false;
		m_configuring = false;
		if (Rml::Element* root = m_root.get())
		{
			if (Rml::Element* configuration = root->QuerySelector("#remote-cell-configuration"))
				configuration->SetClass("hidden", true);
			if (Rml::Element* cells = root->QuerySelector("#remote-cells"))
			{
				cells->SetInnerRML(std::string());
				cells->SetClass("hidden", false);
			}
			if (Rml::Element* inspection = root->QuerySelector("#remote-inspection"))
				inspection->SetClass("hidden", true);
			if (Rml::Element* inspector = root->QuerySelector("#remote-inspector"))
				inspector->SetInnerRML(std::string());
		}
		showError(message);
		showActions();
	}

	void RemoteControlEditorWindow::failed(const std::string& message)
	{
		// A refused set, such as one for a slot that went or a parameter that went away, keeps the copy and the changes
		// in it, and Apply on: only a refused get leaves nothing to show.
		showError(message);
		showActions();
	}

	void RemoteControlEditorWindow::select(int chosen)
	{
		const Json* cells = page() != nullptr ? &page()->at("cells") : nullptr;
		if (cells == nullptr || chosen < 0 || static_cast<size_t>(chosen) >= cells->size())
			return;
		const bool shown = chosen != m_cell || m_control != 0;
		m_cell = chosen;
		m_control = 0;
		// Only the cells' states change, and the inspector, which is outside the cell that was clicked: a click on the
		// cell that the inspector already shows keeps it, with the list of parameters that a double-click opened.
		if (Rml::Element* root = m_root.get())
			if (Rml::Element* container = root->QuerySelector("#remote-cells"))
			{
				Rml::ElementList list;
				container->QuerySelectorAll(list, ".remote-cell");
				for (Rml::Element* each : list)
					each->SetClass("selected", each->GetAttribute<int>("cell", -1) == m_cell);
			}
		if (shown)
			showInspector();
	}

	void RemoteControlEditorWindow::setLearning(bool on)
	{
		// Learn mode (p. 1085) and the Assignment Inspection View exclude each other: the view shows no page to
		// assign in, and the mode edits one.
		m_learning = on && loaded();
		if (m_learning)
			m_inspecting = false;
		m_control = 0;
		showInspector();
		showCells();
		showActions();
	}

	void RemoteControlEditorWindow::setInspecting(bool on)
	{
		m_inspecting = on && loaded();
		if (m_inspecting)
		{
			m_learning = false;
			m_configuring = false; // the view hides the page whose cells the configuration sets
		}
		showCells();
		showInspector();
		showActions();
	}

	void RemoteControlEditorWindow::setConfiguring(bool on)
	{
		// Set up Cell Layout (p. 1083): the Cell Layout Configuration shows while the editor has a layout to set.
		m_configuring = on && loaded() && !m_inspecting;
		showConfiguration();
		showActions();
	}

	void RemoteControlEditorWindow::showConfiguration()
	{
		// The Cell Layout Configuration (p. 1083): the number of cells that a page has, and the switches of each cell,
		// which the editor shows for the page that it shows and sets for every page of the layout.
		Rml::Element* root = m_root.get();
		Rml::Element* panel = root != nullptr ? root->QuerySelector("#remote-cell-configuration") : nullptr;
		if (panel == nullptr)
			return;
		if (!m_configuring || !loaded() || m_inspecting)
		{
			panel->SetClass("hidden", true);
			return;
		}
		panel->SetClass("hidden", false);
		const Json* shown = page();
		const size_t cells = shown != nullptr ? shown->at("cells").size() : 0;
		if (Rml::Element* number = root->QuerySelector("#remote-cells-per-page"))
		{
			// The list sends a change for the number that the editor shows here, which is no choice of the user's: a
			// page that turned or a layout whose pages have their own numbers would set them all to this one.
			const std::string value = std::to_string(cells);
			if (number->GetAttribute<Rml::String>("value", Rml::String()) != value)
			{
				m_filling = true;
				number->SetAttribute("value", value);
				m_filling = false;
			}
		}
		std::string rml;
		for (size_t index = 0; index < cells; ++index)
		{
			const Json& each = shown->at("cells").at(index);
			const auto& label = each.at("label").at("long").get_ref<const std::string&>();
			rml += R"rml(<div class="remote-config-cell" cell=")rml" + std::to_string(index) +
				R"rml("><span class="remote-config-cell-label")rml";
			if (label.empty())
				rml += ">" + encode(m_strings.text("remoteControlEditor.cell", {{"cell", std::to_string(index + 1)}})) +
					"</span>";
			else
				rml += R"rml( data-i18n-user="">)rml" + encode(label) + "</span>";
			rml += R"rml(<div class="remote-config-switches">)rml";
			const size_t switches = each.at("switches").size();
			for (size_t which = 0; which < g_maxSwitches; ++which)
				rml += R"rml(<button class="remote-config-switch)rml" +
					(which < switches ? R"rml( checked)rml" : std::string()) + R"rml(" cell=")rml" +
					std::to_string(index) + R"rml(" switch=")rml" + std::to_string(which) +
					R"rml(" data-i18n-help="help.remoteControlEditor.cellSwitch">)rml" + std::to_string(which + 1) +
					"</button>";
			rml += "</div></div>";
		}
		if (Rml::Element* list = root->QuerySelector("#remote-cell-switches"))
		{
			list->SetInnerRML(rml);
			localize(*list, m_strings);
		}
	}

	void RemoteControlEditorWindow::setCellCount(int count)
	{
		// The number of cells that a page has: a page that has more takes the last cells away, with what they assign,
		// and a page that has fewer gets cells that assign nothing. Every page of the layout takes the number.
		Json* layout = working();
		if (layout == nullptr || count < 1 || count > static_cast<int>(g_maxCells))
			return;
		bool changed = false;
		for (Json& each : layout->at("pages"))
		{
			Json& cells = each.at("cells");
			while (cells.size() > static_cast<size_t>(count))
			{
				cells.erase(cells.size() - 1);
				changed = true;
			}
			while (cells.size() < static_cast<size_t>(count))
			{
				cells.push_back(emptyCell());
				changed = true;
			}
		}
		if (!changed)
			return;
		++m_edits;
		m_cell = std::clamp(m_cell, 0, count - 1);
		m_control = 0;
		showCells();
		showInspector();
		showActions();
	}

	void RemoteControlEditorWindow::setSwitches(int index, int which)
	{
		// The switches of a cell (p. 1083): a switch that the page doesn't have gives the cell the switches up to it,
		// and one that it has takes it and the switches after it away. A cell gains the switches that it has fewer of
		// and only loses the ones after the switch that turns off: another page's cell may have more, with what they
		// assign, as moving, copying and swapping cells makes them.
		Json* layout = working();
		const Json* shown = page();
		if (layout == nullptr || shown == nullptr || index < 0 || which < 0 ||
			which >= static_cast<int>(g_maxSwitches) || static_cast<size_t>(index) >= shown->at("cells").size())
			return;
		const size_t had = shown->at("cells").at(static_cast<size_t>(index)).at("switches").size();
		const bool gained = static_cast<size_t>(which) >= had;
		const auto wanted = static_cast<size_t>(gained ? which + 1 : which);
		bool changed = false;
		for (Json& each : layout->at("pages"))
		{
			Json& cells = each.at("cells");
			if (static_cast<size_t>(index) >= cells.size())
				continue;
			Json& switches = cells.at(static_cast<size_t>(index)).at("switches");
			if (gained)
			{
				if (switches.size() >= wanted)
					continue; // a page whose cell has more keeps them, with what they assign
				while (switches.size() < wanted)
					switches.push_back(emptySwitch());
			}
			else
			{
				if (switches.size() <= wanted)
					continue;
				while (switches.size() > wanted)
					switches.erase(switches.size() - 1);
			}
			changed = true;
		}
		if (!changed)
			return;
		++m_edits;
		m_control = std::clamp(m_control, 0, static_cast<int>(wanted));
		showCells();
		showInspector();
		showActions();
	}

	void RemoteControlEditorWindow::stepControl(int by)
	{
		// Shift and the cursor keys step through the controls of the cell that Learn mode edits (p. 1086), which
		// stops at the knob and at its last switch.
		Json* shown = cell();
		if (shown == nullptr)
			return;
		const int chosen = std::clamp(m_control + by, 0, static_cast<int>(shown->at("switches").size()));
		if (chosen == m_control)
			return;
		m_control = chosen;
		showInspector();
	}

	void RemoteControlEditorWindow::clearControl()
	{
		// Delete and Backspace clear the assignment of the control that Learn mode edits (p. 1085).
		Json* control = learned();
		if (control == nullptr || control->at("parameter").is_null())
			return;
		control->at("parameter") = nullptr;
		++m_edits;
		showCells();
		showInspector();
		showActions();
	}

	Json RemoteControlEditorWindow::emptySwitch()
	{
		// A switch that assigns no parameter, as the cells that the editor adds have.
		return {{"parameter", nullptr}, {"type", "momentary"}, {"invert", false}, {"hideWhenInactive", false}};
	}

	void RemoteControlEditorWindow::step(int by)
	{
		Json* shown = page();
		if (shown == nullptr)
			return;
		select(std::clamp(m_cell + by, 0, static_cast<int>(shown->at("cells").size()) - 1));
	}

	void RemoteControlEditorWindow::turnPage(int by)
	{
		const Json* layout = working();
		if (layout == nullptr)
			return;
		const auto pages = static_cast<int>(layout->at("pages").size());
		m_page = std::clamp(m_page + by, 0, std::max(pages - 1, 0));
		m_cell = 0;
		m_control = 0;
		showCells();
		showInspector();
	}

	void RemoteControlEditorWindow::addPage()
	{
		// Add New Page (p. 1087): a page of the layout's cells after the last one, without parameters, which the editor
		// shows. A layout has at most 32 pages.
		Json* layout = working();
		if (layout == nullptr || layout->at("pages").size() >= g_maxPages)
			return;
		Json& pages = layout->at("pages");
		// A page has as many cells as the page shown, and each of them as many switches as the cell at its place has,
		// which the Cell Layout Configuration sets.
		std::vector<size_t> switches;
		if (!pages.empty())
			for (const Json& each : pages.at(static_cast<size_t>(m_page)).at("cells"))
				switches.push_back(each.at("switches").size());
		Json cells = Json::array();
		for (const size_t count : switches)
			cells.push_back(emptyCell(count));
		pages.push_back({{"cells", std::move(cells)}});
		++m_edits;
		m_page = static_cast<int>(pages.size()) - 1;
		m_cell = 0;
		m_control = 0;
		showCells();
		showInspector();
		showActions();
	}

	void RemoteControlEditorWindow::removePage()
	{
		// Remove Current Page (p. 1087): the page that the editor shows goes, and it shows the page that took its
		// place, or the last one while it was the last. A layout has at least one page.
		Json* layout = working();
		if (layout == nullptr || layout->at("pages").size() <= 1)
			return;
		Json& pages = layout->at("pages");
		pages.erase(static_cast<size_t>(m_page));
		++m_edits;
		m_page = std::clamp(m_page, 0, static_cast<int>(pages.size()) - 1);
		m_cell = 0;
		m_control = 0;
		showCells();
		showInspector();
		showActions();
	}

	void RemoteControlEditorWindow::dropCell(int to, bool copy, bool swap)
	{
		// Where a dragged cell goes (p. 1087): Alt copies it to the cell, Ctrl swaps the two, and without a modifier it
		// moves to a cell that assigns no parameter; a cell that the drag doesn't move stays empty.
		Json* layout = working();
		if (layout == nullptr || m_pressed < 0)
			return;
		Json& pages = layout->at("pages");
		if (m_pressedPage < 0 || static_cast<size_t>(m_pressedPage) >= pages.size() || m_page < 0 ||
			static_cast<size_t>(m_page) >= pages.size())
			return;
		Json& cells = pages.at(static_cast<size_t>(m_page)).at("cells");
		if (to < 0 || static_cast<size_t>(to) >= cells.size() ||
			static_cast<size_t>(m_pressed) >= pages.at(static_cast<size_t>(m_pressedPage)).at("cells").size())
			return;
		Json& source = pages.at(static_cast<size_t>(m_pressedPage)).at("cells").at(static_cast<size_t>(m_pressed));
		Json& target = cells.at(static_cast<size_t>(to));
		if (&source == &target)
			return;
		if (copy)
		{
			target = source;
		}
		else if (swap)
		{
			std::swap(source, target);
		}
		else if (unassigned(target))
		{
			// The cell that the dragged one came from keeps its switches, without parameters, as the Cell Layout
			// Configuration sets them.
			const size_t switches = source.at("switches").size();
			target = source;
			source = emptyCell(switches);
		}
		else
		{
			return;
		}
		++m_edits;
		showCells();
		// The selection follows a cell that the drag moved, so that the inspector keeps showing what the user just
		// moved; a copied cell stays the selected one, where the next copy takes it from.
		if (!copy && !swap)
			select(to);
		showInspector();
		showActions();
	}

	int RemoteControlEditorWindow::rowLength()
	{
		// The cells that a row of the layout section holds, which the cursor keys' Up and Down move the selection by:
		// the cells that start at the top of the first one, as the section lays them out.
		Rml::Element* root = m_root.get();
		Rml::Element* cells = root != nullptr ? root->QuerySelector("#remote-cells") : nullptr;
		if (cells == nullptr)
			return 1;
		Rml::ElementList shown;
		cells->QuerySelectorAll(shown, ".remote-cell");
		if (shown.empty())
			return 1;
		const float top = shown.front()->GetAbsoluteOffset(Rml::BoxArea::Border).y;
		int length = 0;
		for (Rml::Element* each : shown)
		{
			if (each->GetAbsoluteOffset(Rml::BoxArea::Border).y != top)
				break;
			++length;
		}
		return std::max(length, 1);
	}

	bool RemoteControlEditorWindow::unassigned(const Json& cell)
	{
		const Json& switches = cell.at("switches");
		return cell.at("knob").at("parameter").is_null() &&
			std::all_of(
				switches.begin(), switches.end(), [](const Json& each) { return each.at("parameter").is_null(); });
	}

	Json RemoteControlEditorWindow::emptyCell(size_t switches)
	{
		// A cell that assigns no parameter, as the engine's factory layouts have them, with as many switches as the
		// cell that it takes the place of had.
		Json each = Json::array();
		for (size_t index = 0; index < switches; ++index)
			each.push_back(
				{{"parameter", nullptr}, {"type", "momentary"}, {"invert", false}, {"hideWhenInactive", false}});
		return {{"label", {{"long", ""}, {"short", ""}, {"tiny", ""}}},
			{"knob", {{"parameter", nullptr}, {"type", "standard"}, {"invert", false}, {"hideWhenInactive", false}}},
			{"switches", std::move(each)}};
	}

	void RemoteControlEditorWindow::editLabel(const std::string& which, Rml::Element& field)
	{
		Json* shown = cell();
		const Label* label = nullptr;
		for (const Label& each : g_labels)
			if (which == each.which)
				label = &each;
		if (shown == nullptr || label == nullptr)
			return;
		shown->at("label")[label->which] = clipped(field.GetAttribute<Rml::String>("value", ""), label->characters);
		++m_edits;
		if (std::string(label->which) == "long")
			if (Rml::Element* root = m_root.get())
				if (Rml::Element* element = root->QuerySelector(
						"#remote-cells .remote-cell[cell=" + std::to_string(m_cell) + "] .remote-cell-label"))
					element->SetInnerRML(encode(shown->at("label").at("long").get<std::string>()));
		showActions();
	}

	void RemoteControlEditorWindow::editControl(Rml::Element& target, const std::string& value)
	{
		Json* shown = cell();
		if (shown == nullptr)
			return;
		// A switch's controls are in its row; the knob's are the inspector's own.
		Json* control = &shown->at("knob");
		const Rml::Element* row = target.Closest(".remote-switch");
		if (row != nullptr)
		{
			control = switched(static_cast<size_t>(row->GetAttribute<int>("switch", 0)));
			if (control == nullptr)
				return;
		}
		const Json before = *control;
		const bool parameter =
			target.IsClassSet("remote-switch-parameter") || target.GetId() == "remote-knob-parameter";
		const bool type = target.IsClassSet("remote-switch-type") || target.GetId() == "remote-knob-type";
		if (parameter)
		{
			if (value.empty())
				control->at("parameter") = nullptr;
			else
				control->at("parameter") = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
			if (row == nullptr)
				if (Rml::Element* root = m_root.get())
					if (Rml::Element* element = root->QuerySelector(
							"#remote-cells .remote-cell[cell=" + std::to_string(m_cell) + "] .remote-cell-parameter"))
						element->SetInnerRML(encode(parameterName(control->at("parameter"))));
		}
		else if (type)
		{
			control->at("type") = value;
		}
		else if (target.IsClassSet("remote-switch-invert") || target.GetId() == "remote-knob-invert")
		{
			control->at("invert") = target.HasAttribute("checked");
		}
		else if (target.IsClassSet("remote-switch-hide") || target.GetId() == "remote-knob-hide")
		{
			control->at("hideWhenInactive") = target.HasAttribute("checked");
		}
		if (*control == before) // a new drop-down list sends a Change for the option it shows
			return;
		++m_edits;
		showActions();
	}

	void RemoteControlEditorWindow::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		if (event.GetId() == Rml::EventId::Click || event.GetId() == Rml::EventId::Change)
			dismissError();
		switch (event.GetId())
		{
		case Rml::EventId::Click:
		{
			if (const Rml::Element* chosen =
					target->IsClassSet("remote-cell") ? target : target->Closest(".remote-cell");
				chosen != nullptr)
			{
				select(chosen->GetAttribute<int>("cell", -1));
				return;
			}
			const std::string id = target->GetId();
			if (id == "remote-page-previous" || id == "remote-page-next")
			{
				turnPage(id == "remote-page-next" ? 1 : -1);
				return;
			}
			if (!loaded() || target->HasAttribute("disabled"))
				return;
			if (id == "remote-page-add" || id == "remote-page-remove")
			{
				if (id == "remote-page-add")
					addPage();
				else
					removePage();
				return;
			}
			// Set up Cell Layout opens and closes the Cell Layout Configuration (p. 1083).
			if (id == "remote-cell-layout")
			{
				setConfiguring(!m_configuring);
				return;
			}
			if (id == "remote-cell-configuration-close")
			{
				setConfiguring(false);
				return;
			}
			// A switch of a cell in the configuration, which the cell gains or loses.
			if (target->IsClassSet("remote-config-switch"))
			{
				setSwitches(target->GetAttribute<int>("cell", -1), target->GetAttribute<int>("switch", -1));
				return;
			}
			if (id == "remote-learn")
			{
				setLearning(!m_learning);
				return;
			}
			if (id == "remote-inspect")
			{
				setInspecting(!m_inspecting);
				return;
			}
			if (id == "remote-apply")
			{
				// Apply Current Layout (p. 1084): the copy of the layouts goes to the engine, which saves it. Changes
				// that the user makes while the answer is on its way stay: the answer would replace them.
				const uint64_t edits = m_edits;
				const Json sent = m_layouts;
				++m_applying;
				m_binding.send("remoteControlEditor.set", {{"slot", m_slot}, {"layouts", sent}},
					[this, alive = std::weak_ptr<bool>(m_alive), edits, sent](const engine::Result& result)
					{
						if (alive.expired())
							return;
						--m_applying;
						if (!result.ok())
						{
							failed(result.error);
							return;
						}
						// What the engine saved is what the editor sent, also when the user changed more since.
						m_original = sent;
						if (edits != m_edits)
						{
							showActions();
							return;
						}
						taken(result.value);
					});
				return;
			}
			if (id == "remote-factory")
			{
				// Get Default Factory Layout (p. 1084): the factory layout of the hardware type that the editor
				// shows, which Apply saves.
				Json* layout = working();
				if (layout == nullptr)
					return;
				for (const Json& factory : m_state.value("factory", Json::array()))
					if (factory.at("hardware") == m_hardware)
						*layout = factory;
				++m_edits;
				m_page = 0;
				m_cell = 0;
				m_control = 0;
				showCells();
				showInspector();
				showActions();
				return;
			}
			if (id == "remote-remove")
			{
				// Remove All Assignments: no cell of the layout assigns a parameter, and the labels stay.
				if (Json* layout = working())
					for (Json& each : layout->at("pages"))
						for (Json& every : each.at("cells"))
						{
							every.at("knob").at("parameter") = nullptr;
							for (Json& control : every.at("switches"))
								control.at("parameter") = nullptr;
						}
				++m_edits;
				showCells();
				showInspector();
				showActions();
			}
			return;
		}
		case Rml::EventId::Dblclick:
		{
			// A double-click on a control picks its parameter from the list of the plug-in's parameters (p. 1086),
			// which is the inspector's list of the cell that the double-click selects.
			if (!loaded())
				return;
			const int chosen = cellIndex(target);
			if (chosen < 0)
				return;
			select(chosen);
			Rml::Element* root = m_root.get();
			if (root == nullptr)
				return;
			auto* list = dynamic_cast<Rml::ElementFormControlSelect*>(root->QuerySelector("#remote-knob-parameter"));
			if (list == nullptr)
				return;
			list->Focus();
			list->ShowSelectBox();
			return;
		}
		case Rml::EventId::Change:
		{
			const auto value = event.GetParameter<Rml::String>("value", "");
			const std::string id = target->GetId();
			if (id == "remote-layouts")
			{
				if (value == m_hardware || !loaded())
					return;
				if (std::none_of(m_layouts.begin(), m_layouts.end(),
						[&value](const Json& layout) { return layout.at("hardware") == value; }))
					return;
				m_hardware = value;
				m_page = 0;
				m_cell = 0;
				m_control = 0;
				showCells();
				showInspector();
				return;
			}
			if (!loaded())
				return;
			if (id == "remote-cells-per-page")
			{
				// A change that showing the configuration sent isn't the user's: it leaves every page as it is.
				if (!m_filling)
					setCellCount(static_cast<int>(std::strtol(value.c_str(), nullptr, 10)));
				return;
			}
			for (const Label& each : g_labels)
				if (id == std::string("remote-label-") + each.which)
				{
					editLabel(each.which, *target);
					return;
				}
			editControl(*target, value);
			return;
		}
		case Rml::EventId::Mousedown:
			// A press on a cell may become a drag that moves, copies or swaps it, also to another page (p. 1087).
			m_pressed = loaded() && event.GetParameter<int>("button", 0) == 0 ? cellIndex(target) : -1;
			m_pressedPage = m_page;
			m_mouseX = -1;
			m_mouseY = -1;
			m_dropTarget = -1;
			m_dragMoved = false;
			showDrag();
			return;
		case Rml::EventId::Mousemove:
		{
			if (m_pressed < 0)
				return;
			m_dragMoved = true;
			// Where the mouse is, which its entry into a page button comes from outside of.
			m_mouseX = event.GetParameter<int>("mouse_x", -1);
			m_mouseY = event.GetParameter<int>("mouse_y", -1);
			const int over = cellIndex(target);
			m_dropTarget = over == m_pressed && m_pressedPage == m_page ? -1 : over;
			showDrag();
			return;
		}
		case Rml::EventId::Mouseover:
		{
			// The page buttons turn the page while a cell is dragged, so that the drag reaches the other pages: once
			// for each time the mouse comes into one of them from outside it, and for none of the moves inside the
			// button after that. A page that a turn shows lays the row of the page buttons out again, which sends
			// Mouseover again for the button that the mouse already was in, and that turns nothing.
			if (m_pressed < 0 || !pageButton(*target))
				return;
			const Rml::Vector2f offset = target->GetAbsoluteOffset(Rml::BoxArea::Border);
			const Rml::Vector2f size = target->GetBox().GetSize(Rml::BoxArea::Border);
			const auto x = static_cast<float>(m_mouseX);
			const auto y = static_cast<float>(m_mouseY);
			if (x >= offset.x && x < offset.x + size.x && y >= offset.y && y < offset.y + size.y)
				return; // the mouse was in the button already: the layout moved the button under it
			m_dropTarget = -1;
			turnPage(target->GetId() == "remote-page-next" ? 1 : -1);
			return;
		}
		case Rml::EventId::Mouseup:
		{
			const bool dragged = m_dragMoved && event.GetParameter<int>("button", 0) == 0;
			const int over = cellIndex(target);
			if (dragged && over >= 0)
				dropCell(over, event.GetParameter<bool>("alt_key", false),
					event.GetParameter<bool>("ctrl_key", false) || event.GetParameter<bool>("meta_key", false));
			m_pressed = -1;
			m_dropTarget = -1;
			m_dragMoved = false;
			showDrag();
			return;
		}
		case Rml::EventId::Dragend:
			// The mouse that lets go outside the window gets no Mouseup, which RmlUi sends the element under the
			// mouse, and the drag of #remote-cells ends here instead, without a cell to drop the dragged one on.
			m_pressed = -1;
			m_dropTarget = -1;
			m_dragMoved = false;
			showDrag();
			return;
		case Rml::EventId::Keydown:
		{
			// The cursor keys move the selection between the cells of the page, and Home and End go to its first and
			// last cell. A key that a field of the inspector types belongs to it (p. 1086).
			if (!loaded())
				return;
			const int key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
			// Esc ends Learn mode (p. 1085) and closes the Cell Layout Configuration (p. 1083), also while a drop-down
			// list that the user chose in has the focus, which is how a parameter and the number of cells are chosen. A
			// text field keeps it, and so does a list that is open, which the keys choose in.
			if (key == Rml::Input::KI_ESCAPE && (m_learning || m_configuring) && !texting(*target) &&
				!listOpen(*target))
			{
				setLearning(false);
				setConfiguring(false);
				event.StopPropagation();
				return;
			}
			if (typing(*target))
				return;
			// Delete and Backspace clear the assignment of the control that Learn mode edits (pp. 1085-1086).
			if (m_learning && (key == Rml::Input::KI_DELETE || key == Rml::Input::KI_BACK))
			{
				clearControl();
				event.StopPropagation();
				return;
			}
			// The Assignment Inspection View shows every page, so the keys that move between the cells of one do
			// nothing while it is on.
			const Json* shown = m_inspecting ? nullptr : page();
			if (shown == nullptr || shown->at("cells").empty())
				return;
			const auto last = static_cast<int>(shown->at("cells").size()) - 1;
			// Shift and the cursor keys step through the controls of the cell that Learn mode edits (p. 1086).
			if (m_learning && event.GetParameter<bool>("shift_key", false))
			{
				switch (key)
				{
				case Rml::Input::KI_LEFT:
				case Rml::Input::KI_UP:
					stepControl(-1);
					break;
				case Rml::Input::KI_RIGHT:
				case Rml::Input::KI_DOWN:
					stepControl(1);
					break;
				default:
					return;
				}
				event.StopPropagation();
				return;
			}
			switch (key)
			{
			case Rml::Input::KI_LEFT:
				step(-1);
				break;
			case Rml::Input::KI_RIGHT:
				step(1);
				break;
			case Rml::Input::KI_UP:
				step(-rowLength());
				break;
			case Rml::Input::KI_DOWN:
				step(rowLength());
				break;
			case Rml::Input::KI_HOME:
				select(0);
				break;
			case Rml::Input::KI_END:
				select(last);
				break;
			default:
				return;
			}
			event.StopPropagation();
			return;
		}
		default:
			return;
		}
	}

	Json* RemoteControlEditorWindow::working()
	{
		if (!loaded())
			return nullptr;
		for (Json& layout : m_layouts)
			if (layout.at("hardware") == m_hardware)
				return &layout;
		return nullptr;
	}

	Json* RemoteControlEditorWindow::page()
	{
		Json* layout = working();
		if (layout == nullptr || layout->at("pages").empty())
			return nullptr;
		m_page = std::clamp(m_page, 0, static_cast<int>(layout->at("pages").size()) - 1);
		return &layout->at("pages").at(static_cast<size_t>(m_page));
	}

	Json* RemoteControlEditorWindow::cell()
	{
		Json* shown = page();
		if (shown == nullptr || shown->at("cells").empty())
			return nullptr;
		m_cell = std::clamp(m_cell, 0, static_cast<int>(shown->at("cells").size()) - 1);
		return &shown->at("cells").at(static_cast<size_t>(m_cell));
	}

	Json* RemoteControlEditorWindow::switched(size_t index)
	{
		Json* shown = cell();
		if (shown == nullptr || index >= shown->at("switches").size())
			return nullptr;
		return &shown->at("switches").at(index);
	}

	Json* RemoteControlEditorWindow::learned()
	{
		Json* shown = cell();
		if (shown == nullptr)
			return nullptr;
		const int last = static_cast<int>(shown->at("switches").size());
		m_control = std::clamp(m_control, 0, last);
		return m_control == 0 ? &shown->at("knob") : &shown->at("switches").at(static_cast<size_t>(m_control - 1));
	}

	std::string RemoteControlEditorWindow::parameterName(const Json& parameter) const
	{
		if (parameter.is_null())
			return {};
		for (const Json& each : m_state.value("parameters", Json::array()))
			if (each.at("id") == parameter)
				return each.at("name").get<std::string>();
		// A parameter that the plug-in doesn't have now, such as a hidden one, keeps its assignment.
		return m_strings.text("remoteControlEditor.missingParameter");
	}

	std::string RemoteControlEditorWindow::parameterOptions(const Json& selected) const
	{
		std::string rml =
			option(std::string(), m_strings.text("remoteControlEditor.noParameter"), selected.is_null(), false);
		bool listed = false;
		for (const Json& parameter : m_state.value("parameters", Json::array()))
		{
			rml += option(std::to_string(parameter.at("id").get<uint32_t>()), parameter.at("name").get<std::string>(),
				parameter.at("id") == selected, true);
			listed = listed || parameter.at("id") == selected;
		}
		// A parameter that the plug-in doesn't have now, such as a hidden one or one of a plug-in that isn't loaded,
		// keeps its assignment: without an option of its own the drop-down lists would select None and the cell would
		// lose it.
		if (!selected.is_null() && !listed)
			rml += option(std::to_string(selected.get<uint32_t>()),
				m_strings.text("remoteControlEditor.missingParameter"), true, false);
		return rml;
	}

	std::string RemoteControlEditorWindow::typeOptions(bool knob, const std::string& selected) const
	{
		std::string rml;
		const auto add = [this, &rml, &selected](const ControlType& type)
		{ rml += option(type.id, m_strings.text(type.stringId), selected == type.id, false); };
		if (knob)
			for (const ControlType& type : g_knobTypes)
				add(type);
		else
			for (const ControlType& type : g_switchTypes)
				add(type);
		return rml;
	}
}
