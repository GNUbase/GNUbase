// SPDX-License-Identifier: GPL-3.0-or-later
// The event display's menus, buttons and dialogs in its document (ui/eventdisplay.h): the ruler's time format menu,
// the horizontal zoom presets menu with its dialogs, the auto-scroll button with its settings menu, and the Repeat
// Events dialog.
#include "ui/eventdisplay.h"

#include "engine/time/tempomap.h"
#include "platform/log.h"
#include "ui/mixer.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		// The checked attribute gives a widget the state class .checked.
		void check(Rml::Element& element, bool on)
		{
			if (on)
				element.SetAttribute("checked", "");
			else
				element.RemoveAttribute("checked");
		}

		// The element or its nearest ancestor with the tag, or null.
		Rml::Element* closest(Rml::Element* element, const std::string& tag)
		{
			while (element != nullptr && element->GetTagName() != tag)
				element = element->GetParentNode();
			return element;
		}

		// The result that a click on the element closes a dialog with: its own, or its nearest ancestor's.
		std::string resultOf(Rml::Element* element)
		{
			while (element != nullptr && !element->HasAttribute("result"))
				element = element->GetParentNode();
			return element != nullptr && !element->HasAttribute("disabled")
				? element->GetAttribute<Rml::String>("result", "")
				: std::string();
		}

		std::string valueOf(Rml::Element* field)
		{
			auto* control = dynamic_cast<Rml::ElementFormControl*>(field);
			return control != nullptr ? control->GetValue() : std::string();
		}

		// An element for a menu, with the text and the attribute that says what it stands for.
		Rml::ElementPtr menuElement(Rml::Element& menu, const char* tag, const char* attribute,
			const std::string& value, const std::string& text)
		{
			Rml::ElementPtr element = menu.GetOwnerDocument()->CreateElement(tag);
			element->SetAttribute(attribute, value);
			element->SetInnerRML(Rml::StringUtilities::EncodeRml(text));
			return element;
		}

		struct ToolInfo
		{
			Tool tool;
			const char* name;
			const char* title;
			bool crossHair; // whether the tool uses the cross-hair cursor (reference manual p. 110)
		};

		constexpr std::array<ToolInfo, 13> g_tools{{
			{Tool::ObjectSelection, "objectSelection", "Object Selection", true},
			{Tool::RangeSelection, "rangeSelection", "Range Selection", true},
			{Tool::Comp, "comp", "Comp", false},
			{Tool::Draw, "draw", "Draw", true},
			{Tool::Erase, "erase", "Erase", false},
			{Tool::Split, "split", "Split", true},
			{Tool::Glue, "glue", "Glue", false},
			{Tool::Mute, "mute", "Mute", false},
			{Tool::Zoom, "zoom", "Zoom", false},
			{Tool::Line, "line", "Line", true},
			{Tool::Play, "play", "Play", false},
			{Tool::TimeWarp, "timeWarp", "Time Warp", false},
			{Tool::Color, "color", "Color", false},
		}};

		constexpr std::array<const char*, 5> g_lineModes = {"line", "parabola", "sine", "triangle", "square"};
		constexpr std::array<const char*, 2> g_playModes = {"play", "scrub"};
		constexpr std::array<const char*, 3> g_warpModes = {"warpGrid", "warpGridFollow", "freeWarp"};
		// What the display listens to in a floating toolbar's window (#1322): its controls' clicks and changes.
		constexpr std::array<Rml::EventId, 2> g_toolbarEvents = {Rml::EventId::Click, Rml::EventId::Change};
	}

	const char* toolName(Tool tool)
	{
		return g_tools.at(static_cast<size_t>(tool)).name;
	}

	const char* toolTitle(Tool tool)
	{
		return g_tools.at(static_cast<size_t>(tool)).title;
	}

	std::optional<Tool> toolFromName(const std::string& name)
	{
		for (const ToolInfo& info : g_tools)
			if (name == info.name)
				return info.tool;
		return std::nullopt;
	}

	void EventDisplay::findControls()
	{
		// The project window's controls, and a floating toolbar's window keeps its own (#1322).
		m_toolbars.erase(std::remove_if(m_toolbars.begin(), m_toolbars.end(), [this](const ToolbarControls& each)
							 { return each.document == nullptr || each.document == m_document; }),
			m_toolbars.end());
		ToolbarControls& controls = m_toolbars.emplace_back();
		controls.document = m_document->GetObserverPtr();
		findControls(*m_document, controls);
		m_toolbox = m_document->GetElementById("toolbox");
		m_contextMenu = m_document->GetElementById("event-display-menu");
		m_notification = m_document->GetElementById("tool-notification");
		m_refusal = m_document->GetElementById("edit-refused");
		if (controls.formatMenu != nullptr)
			m_ruler->SetAttribute("contextmenu", controls.formatMenu->GetId()); // a right click in the ruler opens it
		showContextMenus();
	}

	void EventDisplay::findControls(Rml::Element& document, ToolbarControls& controls)
	{
		controls.formatMenu = document.GetElementById("ruler-format-menu");
		controls.presetsMenu = document.GetElementById("zoom-presets-menu");
		controls.autoScrollButton = document.GetElementById("auto-scroll");
		controls.autoScrollMenu = document.GetElementById("auto-scroll-menu");
		controls.snapButton = document.GetElementById("snap");
		controls.snapTypeButton = document.GetElementById("snap-type");
		controls.snapTypeMenu = document.GetElementById("snap-type-menu");
		controls.gridTypeButton = document.GetElementById("grid-type");
		controls.gridTypeMenu = document.GetElementById("grid-type-menu");
		controls.zeroCrossingButton = document.GetElementById("snap-zero-crossing");
		controls.constrainLatencyButton = document.GetElementById("constrain-latency");
		controls.nudgeMenu = document.GetElementById("nudge-settings-menu");
		controls.nudgeButtonsToggle = document.GetElementById("nudge-show-buttons");
		controls.nudgeButtonsRow = document.GetElementById("nudge-commands");
		controls.rootKeyButton = document.GetElementById("root-key");
		controls.rootKeyMenu = document.GetElementById("root-key-menu");
		controls.followsEventsButton = document.GetElementById("automation-follows-events");
		controls.automationModeButton = document.GetElementById("global-automation-mode");
		controls.automationModeMenu = document.GetElementById("automation-mode-menu");
		Rml::ElementList buttons;
		document.QuerySelectorAll(buttons, "button[tool], menuitem[tool]");
		controls.toolButtons.assign(buttons.begin(), buttons.end());
		buttons.clear();
		document.QuerySelectorAll(buttons, "[strip=toolbar] button[deactivate]");
		controls.stateButtons.assign(buttons.begin(), buttons.end());
		controls.combineButton = document.GetElementById("combine-selection-tools");
		controls.objectMenu = document.GetElementById("object-selection-menu");
		controls.lineMenu = document.GetElementById("line-menu");
		controls.playMenu = document.GetElementById("play-menu");
		controls.timeWarpMenu = document.GetElementById("time-warp-menu");
		controls.timeWarpToolbarMenu = document.GetElementById("time-warp-toolbar-menu");
	}

	void EventDisplay::addToolbar(Rml::Element& toolbar)
	{
		Rml::ElementDocument* document = toolbar.GetOwnerDocument();
		if (document == nullptr || document == m_document || controlsOf(*document) != nullptr)
			return;
		// Its window is the toolbar's own (#1322): the display listens to its clicks and changes, which the
		// project window's document has too.
		for (const Rml::EventId id : g_toolbarEvents)
			document->AddEventListener(id, this);
		ToolbarControls& controls = m_toolbars.emplace_back();
		controls.document = document->GetObserverPtr();
		findControls(*document, controls);
		showTools();
		showSnap();
		showNudge();
		showFormat();
		showPresets();
		showAutoScroll();
		showAutomationMode();
		showConstrainLatency();
		if (m_project.is_object())
			showRootKey(m_project);
	}

	std::vector<const EventDisplay::ToolbarControls*> EventDisplay::toolbars()
	{
		// A floating toolbar's window closes, and its document goes with it: its controls are no more.
		m_toolbars.erase(std::remove_if(m_toolbars.begin(), m_toolbars.end(),
							 [](const ToolbarControls& controls) { return controls.document == nullptr; }),
			m_toolbars.end());
		std::vector<const ToolbarControls*> found;
		found.reserve(m_toolbars.size());
		for (const ToolbarControls& controls : m_toolbars)
			found.push_back(&controls);
		return found;
	}

	const EventDisplay::ToolbarControls* EventDisplay::controlsOf(const Rml::Element& document)
	{
		for (const ToolbarControls& controls : m_toolbars)
			if (controls.document.get() == &document)
				return &controls;
		return nullptr;
	}

	// The cycle markers of the active marker track, for the zoom presets menu.
	void EventDisplay::requestMarkers()
	{
		m_binding.send("marker.list", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_cycleMarkers.clear();
				for (const Json& marker : result.value.at("markers"))
				{
					if (marker.at("type") != "cycle")
						continue;
					std::string name = marker.at("name").get<std::string>();
					if (name.empty())
						name = "Cycle Marker " + std::to_string(marker.at("number").get<int64_t>());
					m_cycleMarkers.push_back({std::move(name), marker.at("positionSamples").get<int64_t>(),
						marker.at("endSamples").get<int64_t>()});
				}
				showPresets();
			});
	}

	// What attracts with snap to events besides the events (reference manual p. 106: markers are events on the marker
	// tracks): every marker track's markers, the active one's or not, as in snap.position. Each marker's position, and
	// a cycle marker's end, in project samples as project.get gives them, from the same answer as the events, so that
	// they never come from different revisions and the display doesn't convert them itself.
	void EventDisplay::readMarkerMagnets(const Json& project)
	{
		m_markers.clear();
		for (const Json& marker : project.at("markers"))
		{
			m_markers.push_back(marker.at("positionSamples").get<time::Samples>());
			if (!marker.at("endSamples").is_null()) // position markers have no end
				m_markers.push_back(marker.at("endSamples").get<time::Samples>());
		}
	}

	void EventDisplay::click(Rml::Element* target, bool control)
	{
		// A tool button chooses its tool; once it has, a second click opens its menu (showTools). So do the tools in
		// the toolbox and the context menu.
		if (const Rml::Element* button = closest(target, "button"); button != nullptr && button->HasAttribute("tool"))
		{
			if (const std::optional<Tool> tool = toolFromName(button->GetAttribute<Rml::String>("tool", "")))
				setTool(*tool);
			return;
		}
		// The points beside the Nudge Settings show the toolbar's Nudge section's buttons, and hide them again (p. 62).
		if (const Rml::Element* button = closest(target, "button");
			button != nullptr && button->GetId() == "nudge-show-buttons")
		{
			showNudgeButtons(!m_nudgeButtonsShown);
			return;
		}
		// The toolbar's Nudge section (reference manual pp. 62-63): with Mod, Move Left and Move Right nudge what lies
		// in the selection range (p. 257).
		if (const Rml::Element* button = closest(target, "button"); button != nullptr && button->HasAttribute("nudge"))
		{
			const auto action = m_actions.find(button->GetAttribute<Rml::String>(
				control && button->HasAttribute("nudge-contents") ? "nudge-contents" : "nudge", ""));
			if (action != m_actions.end())
				action->second();
			return;
		}
		if (const Rml::Element* button = closest(target, "button"); button != nullptr &&
			std::any_of(m_toolbars.begin(), m_toolbars.end(),
				[button](const ToolbarControls& each)
				{
					return std::find(each.stateButtons.begin(), each.stateButtons.end(), button) !=
						each.stateButtons.end();
				}))
		{
			m_binding.send("channel.deactivateAll", {{"state", button->GetAttribute<Rml::String>("deactivate", "")}});
			return;
		}
		const Rml::Element* item = closest(target, "menuitem");
		if (item == nullptr || item->HasAttribute("disabled"))
			return;
		if (item->HasAttribute("tool"))
		{
			if (const std::optional<Tool> tool = toolFromName(item->GetAttribute<Rml::String>("tool", "")))
				setTool(*tool);
			return;
		}
		// The nudge settings menu (reference manual pp. 62, 258, 267): a link takes the other's place, or goes off
		// again and leaves the nudge grid a time format of its own; choosing a format deactivates both links, and a
		// step is that of the format the nudge grid follows.
		if (item->HasAttribute("nudge-link"))
		{
			const bool grid = item->GetAttribute<Rml::String>("nudge-link", "") == "grid";
			const bool on = grid ? m_nudge.source == engine::NudgeGridSource::SnapGrid
								 : m_nudge.source == engine::NudgeGridSource::PrimaryTimeFormat;
			if (on)
				setNudge({{"linkToGrid", false}, {"linkToPrimaryTimeFormat", false}});
			else if (grid)
				setNudge({{"linkToGrid", true}});
			else
				setNudge({{"linkToPrimaryTimeFormat", true}});
			return;
		}
		if (item->HasAttribute("nudge-format"))
		{
			setNudge({{"linkToGrid", false}, {"linkToPrimaryTimeFormat", false},
				{"format", item->GetAttribute<Rml::String>("nudge-format", "")}});
			return;
		}
		if (item->HasAttribute("nudge-grid"))
		{
			// The step of the format the nudge grid follows, which leaves the own format as it is. Under Link to Grid,
			// where that step is the snap grid's, the grid type menu's own step changes instead (p. 62).
			const auto step = item->GetAttribute<Rml::String>("nudge-grid", "");
			const std::string format = engine::gridFormatName(nudgeFormat());
			if (m_nudge.source == engine::NudgeGridSource::SnapGrid)
			{
				setSnap({{"grid", step}, {"format", format}});
				return;
			}
			Json grids = Json::object();
			grids[format] = step;
			setNudge({{"grids", std::move(grids)}});
			return;
		}
		// The To Front submenu (reference manual p. 226); in an edit group, the corresponding takes too (p. 275).
		if (item->HasAttribute("to-front-event"))
		{
			const uint64_t event = std::stoull(item->GetAttribute<Rml::String>("to-front-event", "0"));
			edit("event.toFront", {{"events", withEditGroups({event})}});
			select({event});
			return;
		}
		const Rml::Element* menu = item->GetParentNode();
		const std::string& id = item->GetId();
		// A menu is the one of the toolbar the item is in (#1322).
		const std::string menuId = menu != nullptr ? menu->GetId() : std::string();
		if (menuId == "ruler-format-menu" && item->HasAttribute("click-emphasis"))
		{
			// Use Metronome Click Pattern Level for Grid Line Emphasis (reference manual p. 320).
			setSnap({{"clickPatternEmphasis", !m_snap.clickPatternEmphasis}});
		}
		else if (menuId == "ruler-format-menu")
		{
			// With Ctrl/Cmd, the format is the primary time format too, for all windows (reference manual p. 69).
			if (const auto format = timeFormatFromName(item->GetAttribute<Rml::String>("format", "")))
			{
				setRulerFormat(*format);
				if (control)
					m_binding.send("project.setTimeFormat", {{"timeFormat", timeFormatName(*format)}});
			}
		}
		else if (menuId == "zoom-presets-menu")
		{
			const int marker = item->GetAttribute<int>("cycle-marker", -1);
			if (item->HasAttribute("preset"))
				applyZoomPreset(item->GetAttribute<Rml::String>("preset", ""));
			else if (marker >= 0 && marker < static_cast<int>(m_cycleMarkers.size()))
				zoomTo(static_cast<double>(m_cycleMarkers[static_cast<size_t>(marker)].start) / m_time.sampleRate,
					static_cast<double>(m_cycleMarkers[static_cast<size_t>(marker)].end) / m_time.sampleRate);
			else if (id == "zoom-full")
				zoomFull();
			else if (id == "zoom-preset-add")
				openDialog("zoom-preset.rml");
			else if (id == "zoom-presets-organize")
				openDialog("zoom-presets.rml");
		}
		else if (menuId == "root-key-menu")
		{
			m_binding.send("project.set", {{"rootKey", item->GetAttribute<Rml::String>("root-key", "")}});
		}
		else if (menuId == "automation-mode-menu")
		{
			m_binding.send("automation.set", {{"writeMode", item->GetAttribute<Rml::String>("write-mode", "")}});
		}
		else if (menuId == "snap-type-menu")
		{
			setSnap({{"type", item->GetAttribute<Rml::String>("snap-type", "")}});
		}
		else if (menuId == "grid-type-menu")
		{
			// In the format the menu shows, which may not be the engine's yet.
			setSnap({{"grid", item->GetAttribute<Rml::String>("grid-type", "")}, {"format", timeFormatName(m_format)}});
		}
		else if (menuId == "object-selection-menu")
		{
			const auto mode = item->GetAttribute<Rml::String>("sizing", "");
			for (size_t i = 0; i < g_sizingModes.size(); ++i)
				if (mode == g_sizingModes[i])
					setSizing(static_cast<SizingMode>(i));
		}
		else if (menuId == "line-menu")
		{
			const auto mode = item->GetAttribute<Rml::String>("line-mode", "");
			for (size_t i = 0; i < g_lineModes.size(); ++i)
				if (mode == g_lineModes[i])
					setLineMode(static_cast<LineMode>(i));
		}
		else if (menuId == "play-menu")
		{
			setPlayMode(item->GetAttribute<Rml::String>("play-mode", "") == "scrub" ? PlayMode::Scrub : PlayMode::Play);
		}
		else if (menuId == "time-warp-menu" || menuId == "time-warp-toolbar-menu")
		{
			const auto mode = item->GetAttribute<Rml::String>("warp-mode", "");
			for (size_t i = 0; i < g_warpModes.size(); ++i)
				if (mode == g_warpModes[i])
				{
					setTool(Tool::TimeWarp);
					setWarpMode(static_cast<WarpMode>(i));
				}
		}
		else if (menuId == "auto-scroll-menu")
		{
			if (id == "page-scroll")
				setAutoScrollMode(AutoScrollMode::Page);
			else if (id == "stationary-cursor")
				setAutoScrollMode(AutoScrollMode::Stationary);
			else if (id == "suspend-auto-scroll")
				setSuspendAutoScrollWhenEditing(!m_suspendWhenEditing);
		}
	}

	// Opens a dialog from the folder of the display's document, modal.
	void EventDisplay::openDialog(const char* file, Rml::Context* context)
	{
		if (m_dialog)
			return;
		const std::string path = std::filesystem::u8path(m_root->GetOwnerDocument()->GetSourceURL())
									 .replace_filename(file)
									 .generic_u8string();
		Rml::ElementDocument* dialog = (context != nullptr ? context : m_root->GetContext())->LoadDocument(path);
		if (dialog == nullptr)
		{
			logging::warning("The event display can't open the dialog {}", path);
			return;
		}
		if (Rml::Element* list = dialog->GetElementById("zoom-presets-list"))
		{
			// The organize dialog: a row per preset, with its name to edit and a button that deletes it.
			m_organized = m_presets;
			std::string rows;
			for (size_t i = 0; i < m_organized.size(); ++i)
				rows += R"(<div class="preset" index=")" + std::to_string(i) + R"("><input type="text" value=")" +
					Rml::StringUtilities::EncodeRml(m_organized[i].at("name").get<std::string>()) + R"("/><button>)" +
					Rml::StringUtilities::EncodeRml(m_strings.text("common.delete")) + "</button></div>";
			list->SetInnerRML(rows);
		}
		dialog->AddEventListener(Rml::EventId::Click, this);
		dialog->Show(Rml::ModalFlag::Modal);
		m_dialog = dialog->GetObserverPtr();
		// All but the zoom presets' are for the selected events or parts, or the files and tracks of an import.
		m_dialogForObjects = std::string_view(file).rfind("zoom-preset", 0) != 0;
	}

	void EventDisplay::calculateTempo(std::vector<uint64_t> parts, Rml::Context& context)
	{
		if (parts.empty() || m_dialog)
			return;
		m_tempoParts = std::move(parts);
		openDialog("calculate-tempo.rml", &context);
	}

	// A click in a dialog, before a button with a result closes it: OK, also when Enter clicks it, takes what the
	// dialog says.
	void EventDisplay::dialogEvent(Rml::Event& event)
	{
		Rml::Element* dialog = event.GetCurrentElement();
		Rml::Element* target = event.GetTargetElement();
		if (dialog->GetElementById("tempo-detection-dialog") != nullptr)
		{
			if (const Rml::Element* button = closest(target, "button"); button != nullptr && !button->GetId().empty())
				detectTempo(button->GetId());
			return;
		}
		if (dialog->GetElementById("bounce-selection-dialog") != nullptr)
		{
			const std::string result = resultOf(target);
			if (result != "ok" && result != "no")
				return;
			std::vector<uint64_t> events = selectedAudio();
			const std::vector<uint64_t> parts = selectedAudioParts();
			events.insert(events.end(), parts.begin(), parts.end());
			if (!events.empty())
				edit("event.bounce", {{"events", events}, {"replace", result == "ok"}});
			return;
		}
		if (resultOf(target) != "ok")
		{
			// A row's Delete button marks the row deleted, for the dialog's style sheet to hide it.
			if (const Rml::Element* button = closest(target, "button"))
				if (Rml::Element* row = button->GetParentNode(); row != nullptr && row->IsClassSet("preset"))
					row->SetClass("deleted", true);
			return;
		}
		if (const Rml::Element* count = dialog->GetElementById("repeat-count"))
		{
			const Rml::Element* shared = dialog->GetElementById("repeat-shared");
			repeat(static_cast<int>(std::lround(count->GetAttribute<float>("value", 1.0F))),
				shared != nullptr && shared->HasAttribute("checked"));
		}
		else if (Rml::Element* distance = dialog->GetElementById("calculate-tempo-distance"))
		{
			const Rml::Element* barStart = dialog->GetElementById("calculate-tempo-bar-start");
			edit("tempo.fromMidi",
				{{"parts", m_tempoParts}, {"distance", std::stoll(valueOf(distance))},
					{"beginAtBarStart", barStart != nullptr && barStart->HasAttribute("checked")}});
		}
		else if (dialog->GetElementById("import-copy") != nullptr)
		{
			importAudio(*dialog);
		}
		else if (Rml::Element* name = dialog->GetElementById("zoom-preset-name"))
		{
			if (const std::string text = valueOf(name); !text.empty())
				addZoomPreset(text);
		}
		else if (Rml::Element* list = dialog->GetElementById("zoom-presets-list"))
		{
			// The presets that weren't deleted, renamed as typed, from the presets the dialog listed. One command
			// applies them to the settings file together: a swap or a chain works, and a refusal changes nothing,
			// re-reads the presets and says why.
			Json presets = Json::array();
			std::vector<std::string> removed;
			std::vector<std::pair<std::string, std::string>> renamed;
			Rml::ElementList rows;
			list->QuerySelectorAll(rows, ".preset");
			for (Rml::Element* row : rows)
			{
				const int index = row->GetAttribute<int>("index", -1);
				if (index < 0 || index >= static_cast<int>(m_organized.size()))
					continue;
				Json preset = m_organized[static_cast<size_t>(index)];
				const std::string from = preset.at("name").get<std::string>();
				if (row->IsClassSet("deleted"))
				{
					removed.push_back(from);
					continue;
				}
				const std::string text = valueOf(row->QuerySelector("input"));
				if (!text.empty() && text != from)
				{
					renamed.emplace_back(from, text);
					preset["name"] = text;
				}
				presets.push_back(std::move(preset));
			}
			if (removed.empty() && renamed.empty())
				return;
			m_presets = std::move(presets);
			m_presetsKnown = true;
			showPresets();
			Json removeJson = Json::array();
			for (const std::string& presetName : removed)
				removeJson.push_back(presetName);
			Json renameJson = Json::object();
			for (const auto& [from, to] : renamed)
				renameJson[from] = to;
			m_binding.send("zoom.applyPresets", {{"remove", std::move(removeJson)}, {"rename", std::move(renameJson)}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (alive.expired() || result.ok())
						return;
					showRefusal(result.error);
					requestPresets();
				});
		}
	}

	// The Tempo Detection dialog's buttons (reference manual pp. 1460-1461): Analyze detects the tempo afresh, the
	// factors, Offbeat Correction and Smooth Tempo detect it again with them, Reset removes what it made. Offbeat
	// Correction and Smooth Tempo switch on and off, and are .checked while on (#812).
	void EventDisplay::detectTempo(const std::string& button)
	{
		TempoDetection& detection = m_detection;
		const auto showSwitches = [this, &detection]
		{
			if (Rml::Element* dialog = m_dialog.get())
			{
				if (Rml::Element* offbeat = dialog->GetElementById("tempo-detection-offbeat"))
					offbeat->SetClass("checked", detection.offbeat);
				if (Rml::Element* smooth = dialog->GetElementById("tempo-detection-smooth"))
					smooth->SetClass("checked", detection.smooth);
			}
		};
		Json parameters = {{"event", detection.event}};
		if (button == "tempo-detection-reset")
		{
			detection = TempoDetection{detection.event};
			showSwitches();
			parameters["reset"] = true;
			edit("tempo.detect", std::move(parameters));
			return;
		}
		if (button == "tempo-detection-analyze")
			detection = TempoDetection{detection.event};
		else if (button == "tempo-detection-double")
			detection.factor *= 2.0;
		else if (button == "tempo-detection-halve")
			detection.factor /= 2.0;
		else if (button == "tempo-detection-four-thirds")
			detection.factor *= 4.0 / 3.0;
		else if (button == "tempo-detection-three-quarters")
			detection.factor *= 3.0 / 4.0;
		else if (button == "tempo-detection-offbeat")
			detection.offbeat = !detection.offbeat;
		else if (button == "tempo-detection-smooth")
			detection.smooth = !detection.smooth;
		else
			return;
		showSwitches();
		parameters["factor"] = detection.factor;
		parameters["offbeat"] = detection.offbeat;
		parameters["smooth"] = detection.smooth;
		edit("tempo.detect", std::move(parameters));
	}

	void EventDisplay::showFormat()
	{
		if (!alive())
			return;
		for (const ToolbarControls* controls : toolbars())
			for (int i = 0; controls->formatMenu != nullptr && i < controls->formatMenu->GetNumChildren(); ++i)
				if (Rml::Element* item = controls->formatMenu->GetChild(i); item->HasAttribute("format"))
					check(*item, item->GetAttribute<Rml::String>("format", "") == timeFormatName(m_format));
	}

	// The presets before Zoom Full, the cycle markers after it.
	void EventDisplay::showPresets()
	{
		if (!alive())
			return;
		for (const ToolbarControls* controls : toolbars())
		{
			Rml::Element* menu = controls->presetsMenu;
			if (menu == nullptr)
				continue;
			for (int i = menu->GetNumChildren() - 1; i >= 0; --i)
				if (Rml::Element* child = menu->GetChild(i);
					child->HasAttribute("preset") || child->HasAttribute("cycle-marker"))
					menu->RemoveChild(child);
			Rml::Element* full = menu->QuerySelector("#zoom-full");
			if (full == nullptr)
				continue;
			for (const Json& preset : m_presets)
			{
				const auto name = preset.at("name").get<std::string>();
				menu->InsertBefore(menuElement(*menu, "menuitem", "preset", name, name), full);
			}
			Rml::Element* next = full->GetNextSibling();
			if (!m_cycleMarkers.empty())
				menu->InsertBefore(menuElement(*menu, "menuseparator", "cycle-marker", "", ""), next);
			for (size_t i = 0; i < m_cycleMarkers.size(); ++i)
				menu->InsertBefore(
					menuElement(*menu, "menuitem", "cycle-marker", std::to_string(i), m_cycleMarkers[i].name), next);
		}
	}

	void EventDisplay::showToFrontMenu(double x, double y)
	{
		Rml::Element* submenu = m_contextMenu != nullptr ? m_contextMenu->QuerySelector("#to-front-submenu") : nullptr;
		Rml::Element* menu = submenu != nullptr ? submenu->QuerySelector("menu") : nullptr;
		if (menu == nullptr)
			return;
		while (menu->HasChildNodes())
			menu->RemoveChild(menu->GetFirstChild());
		const std::optional<size_t> lane = visibleLaneAt(y);
		const double time = m_view.start + (x * m_view.scale);
		std::vector<const Shown*> found; // each once, also where the track's lanes show it too
		if (lane)
			for (auto shown = m_events.rbegin(); shown != m_events.rend(); ++shown)
				if (m_laneTracks[shown->lane] == m_laneTracks[*lane] && time >= shown->start && time < shown->end &&
					std::none_of(
						found.begin(), found.end(), [&shown](const Shown* other) { return other->id == shown->id; }))
					found.push_back(&*shown);
		submenu->SetClass("hidden", found.size() < 2);
		if (found.size() < 2)
			return;
		for (const Shown* shown : found)
		{
			const bool named = !shown->name.empty();
			Rml::ElementPtr item = menuElement(*menu, "menuitem", "to-front-event", std::to_string(shown->id),
				named ? shown->name : m_strings.text("eventDisplay.unnamedEvent"));
			if (named)
				item->SetAttribute("data-i18n-user", "");
			menu->AppendChild(std::move(item));
		}
	}

	namespace
	{
		// The grid types of the ruler's time format, from the engine's table.
		std::vector<engine::GridType> gridTypes(TimeFormat format)
		{
			const std::optional<engine::GridFormat> grid = engine::gridFormatFromName(timeFormatName(format));
			return grid ? engine::gridTypes(*grid) : std::vector<engine::GridType>();
		}

		// The string table's id for a grid type, as the grid type menus name them.
		const char* gridTypeMessageId(engine::GridType grid)
		{
			using engine::GridType;
			switch (grid)
			{
			case GridType::Bar:
				return "gridType.bar";
			case GridType::Beat:
				return "gridType.beat";
			case GridType::Quantize:
				return "gridType.quantize";
			case GridType::AdaptToZoom:
				return "gridType.adaptToZoom";
			case GridType::Ms1:
				return "gridType.1ms";
			case GridType::Ms10:
				return "gridType.10ms";
			case GridType::Ms100:
				return "gridType.100ms";
			case GridType::Ms1000:
				return "gridType.1000ms";
			case GridType::Subframe:
				return "gridType.subframe";
			case GridType::QuarterFrame:
				return "gridType.quarterFrame";
			case GridType::HalfFrame:
				return "gridType.halfFrame";
			case GridType::Frame:
				return "gridType.frame";
			case GridType::TwoFrames:
				return "gridType.twoFrames";
			case GridType::Second:
				return "gridType.second";
			case GridType::Samples1:
				return "gridType.1sample";
			case GridType::Samples10:
				return "gridType.10samples";
			case GridType::Samples100:
				return "gridType.100samples";
			case GridType::Samples44100:
				return "gridType.44100samples";
			}
			return "gridType.bar";
		}
	}

	// A format sent along counts until the engine answers: settings it sent before keep the display's (takeSnap).
	void EventDisplay::setSnap(const Json& settings)
	{
		const bool format = settings.contains("format");
		if (format)
			++m_formatsSent;
		m_binding.send("snap.set", settings,
			[this, format, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (format)
					--m_formatsSent;
				if (!result.ok())
					logging::warning("The event display can't change the snap settings: {}", result.error);
			});
	}

	// The Project Root Key button shows the project's, its menu checks it.
	void EventDisplay::showRootKey(const Json& project)
	{
		const std::string key = project.value("rootKey", std::string());
		for (const ToolbarControls* controls : toolbars())
			for (int i = 0; controls->rootKeyMenu != nullptr && i < controls->rootKeyMenu->GetNumChildren(); ++i)
			{
				Rml::Element* item = controls->rootKeyMenu->GetChild(i);
				const bool chosen = item->GetAttribute<Rml::String>("root-key", "") == key;
				check(*item, chosen);
				if (chosen && controls->rootKeyButton != nullptr &&
					controls->rootKeyButton->GetInnerRML() != item->GetInnerRML())
					controls->rootKeyButton->SetInnerRML(item->GetInnerRML());
			}
	}

	void EventDisplay::showAutomationMode()
	{
		for (const ToolbarControls* controls : toolbars())
		{
			if (controls->followsEventsButton != nullptr)
				check(*controls->followsEventsButton, m_followsEvents);
			for (int i = 0;
				controls->automationModeMenu != nullptr && i < controls->automationModeMenu->GetNumChildren(); ++i)
			{
				Rml::Element* item = controls->automationModeMenu->GetChild(i);
				const bool chosen = item->GetAttribute<Rml::String>("write-mode", "") == m_writeMode;
				check(*item, chosen);
				if (chosen && controls->automationModeButton != nullptr &&
					controls->automationModeButton->GetInnerRML() != item->GetInnerRML())
					controls->automationModeButton->SetInnerRML(item->GetInnerRML());
			}
		}
	}

	// The toolbar's state buttons light up while any channel has their state, as the mixer's do.
	void EventDisplay::showStates(const Json& project)
	{
		for (const ToolbarControls* controls : toolbars())
			for (Rml::Element* button : controls->stateButtons)
				button->SetClass(
					"checked", anyChannelHas(project, button->GetAttribute<Rml::String>("deactivate", "")));
	}

	// Constrain Delay Compensation (#119, reference manual pp. 57, 994) shows the user setting audio.constrainLatency.
	void EventDisplay::showConstrainLatency()
	{
		for (const ToolbarControls* controls : toolbars())
			if (controls->constrainLatencyButton != nullptr)
				check(*controls->constrainLatencyButton, m_constrainLatency);
	}

	// The buttons show the settings, the snap type menu checks the type, the grid type menu has the format's grid
	// types with the grid checked.
	void EventDisplay::showSnap()
	{
		if (!alive())
			return;
		showGrid();
		for (const ToolbarControls* controls : toolbars())
		{
			if (controls->snapButton != nullptr)
				check(*controls->snapButton, m_snap.on);
			if (controls->zeroCrossingButton != nullptr)
				check(*controls->zeroCrossingButton, m_snap.zeroCrossing);
			for (int i = 0; controls->formatMenu != nullptr && i < controls->formatMenu->GetNumChildren(); ++i)
				if (Rml::Element* item = controls->formatMenu->GetChild(i); item->HasAttribute("click-emphasis"))
					check(*item, m_snap.clickPatternEmphasis);
			for (int i = 0; controls->snapTypeMenu != nullptr && i < controls->snapTypeMenu->GetNumChildren(); ++i)
			{
				Rml::Element* item = controls->snapTypeMenu->GetChild(i);
				const bool chosen = item->GetAttribute<Rml::String>("snap-type", "") == snapTypeName(m_snap.type);
				check(*item, chosen);
				if (chosen && controls->snapTypeButton != nullptr)
					controls->snapTypeButton->SetInnerRML(item->GetInnerRML());
			}
			if (controls->gridTypeButton != nullptr)
				controls->gridTypeButton->SetInnerRML(
					Rml::StringUtilities::EncodeRml(m_strings.text(gridTypeMessageId(m_snap.grid()))));
			Rml::Element* menu = controls->gridTypeMenu;
			if (menu == nullptr)
				continue;
			while (menu->GetNumChildren() > 0)
				menu->RemoveChild(menu->GetChild(0));
			for (const engine::GridType grid : gridTypes(m_format))
			{
				Rml::ElementPtr item = menuElement(*menu, "menuitem", "grid-type", engine::gridTypeName(grid),
					m_strings.text(gridTypeMessageId(grid)));
				check(*item, grid == m_snap.grid());
				menu->AppendChild(std::move(item));
			}
		}
	}

	// The Nudge section's buttons, which the points beside its Nudge Settings show (reference manual p. 62); the points
	// are .checked while they are up.
	void EventDisplay::showNudgeButtons(bool shown)
	{
		m_nudgeButtonsShown = shown;
		for (const ToolbarControls* controls : toolbars())
		{
			if (controls->nudgeButtonsToggle != nullptr && controls->nudgeButtonsToggle->IsClassSet("checked") != shown)
				controls->nudgeButtonsToggle->SetClass("checked", shown);
			if (controls->nudgeButtonsRow != nullptr)
				controls->nudgeButtonsRow->SetClass("hidden", !shown);
		}
	}

	// The nudge grid's menu (reference manual pp. 62, 258, 267): which link is on, its own time format, and the step of
	// the format that the nudge grid follows, as the grid type menu has the ruler's.
	void EventDisplay::showNudge()
	{
		if (!alive())
			return;
		const engine::GridFormat format = nudgeFormat();
		const engine::GridType grid = nudgeGridType();
		for (const ToolbarControls* controls : toolbars())
		{
			Rml::Element* menu = controls->nudgeMenu;
			if (menu == nullptr)
				continue;
			std::vector<Rml::Element*> steps; // what the display adds to the menu
			for (int i = 0; i < menu->GetNumChildren(); ++i)
			{
				Rml::Element* item = menu->GetChild(i);
				if (item->HasAttribute("nudge-grid"))
					steps.push_back(item);
				else if (item->HasAttribute("nudge-link"))
					check(*item,
						item->GetAttribute<Rml::String>("nudge-link", "") == "grid"
							? m_nudge.source == engine::NudgeGridSource::SnapGrid
							: m_nudge.source == engine::NudgeGridSource::PrimaryTimeFormat);
				else if (item->HasAttribute("nudge-format"))
					check(*item,
						m_nudge.source == engine::NudgeGridSource::Own &&
							item->GetAttribute<Rml::String>("nudge-format", "") == engine::gridFormatName(format));
			}
			for (Rml::Element* item : steps)
				menu->RemoveChild(item);
			for (const engine::GridType each : engine::gridTypes(format))
			{
				// Adapt to zoom is the view's, not a nudge grid (reference manual p. 107).
				if (each == engine::GridType::AdaptToZoom)
					continue;
				Rml::ElementPtr item = menuElement(*menu, "menuitem", "nudge-grid", engine::gridTypeName(each),
					m_strings.text(gridTypeMessageId(each)));
				check(*item, each == grid);
				menu->AppendChild(std::move(item));
			}
		}
	}

	void EventDisplay::takeNudge(const Json& settings)
	{
		m_nudge = engine::nudgeSettingsFrom(settings, m_nudge);
		showNudge();
	}

	void EventDisplay::setNudge(const Json& settings)
	{
		m_binding.send("nudge.set", settings,
			[alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && !result.ok())
					logging::warning("The event display can't change the nudge grid: {}", result.error);
			});
	}

	// The root names the tool and shows the cross-hair cursor if the tool uses it; the tool's button is checked and
	// opens its menu (tool-menu) on the next click; the menus check the modes.
	void EventDisplay::showTools()
	{
		if (!alive())
			return;
		m_root->SetAttribute("tool", toolName(m_tool));
		m_root->SetAttribute("line-mode", g_lineModes.at(static_cast<size_t>(m_lineMode)));
		m_root->SetAttribute("play-mode", g_playModes.at(static_cast<size_t>(m_playMode)));
		m_root->SetAttribute("warp-mode", g_warpModes.at(static_cast<size_t>(m_warpMode)));
		m_root->SetClass("cross-hair", m_crossHair && g_tools.at(static_cast<size_t>(m_tool)).crossHair);
		for (const ToolbarControls* controls : toolbars())
		{
			for (Rml::Element* button : controls->toolButtons)
			{
				const bool chosen = button->GetAttribute<Rml::String>("tool", "") == toolName(m_tool);
				check(*button, chosen);
				if (chosen && button->HasAttribute("tool-menu"))
					button->SetAttribute("menu", button->GetAttribute<Rml::String>("tool-menu", ""));
				else
					button->RemoveAttribute("menu");
			}
			if (controls->combineButton != nullptr)
				check(*controls->combineButton, m_combine);
			if (controls->objectMenu != nullptr)
				for (int i = 0; i < controls->objectMenu->GetNumChildren(); ++i)
					if (Rml::Element* item = controls->objectMenu->GetChild(i); item->HasAttribute("sizing"))
						check(*item,
							item->GetAttribute<Rml::String>("sizing", "") ==
								g_sizingModes.at(static_cast<size_t>(m_sizing)));
			if (controls->lineMenu != nullptr)
				for (int i = 0; i < controls->lineMenu->GetNumChildren(); ++i)
					if (Rml::Element* item = controls->lineMenu->GetChild(i); item->HasAttribute("line-mode"))
						check(*item,
							item->GetAttribute<Rml::String>("line-mode", "") ==
								g_lineModes.at(static_cast<size_t>(m_lineMode)));
			if (controls->playMenu != nullptr)
				for (int i = 0; i < controls->playMenu->GetNumChildren(); ++i)
					if (Rml::Element* item = controls->playMenu->GetChild(i); item->HasAttribute("play-mode"))
						check(*item,
							item->GetAttribute<Rml::String>("play-mode", "") ==
								g_playModes.at(static_cast<size_t>(m_playMode)));
			for (const Rml::Element* menu : {controls->timeWarpMenu, controls->timeWarpToolbarMenu})
				if (menu != nullptr)
					for (int i = 0; i < menu->GetNumChildren(); ++i)
						if (Rml::Element* item = menu->GetChild(i); item->HasAttribute("warp-mode"))
							check(*item,
								item->GetAttribute<Rml::String>("warp-mode", "") ==
									g_warpModes.at(static_cast<size_t>(m_warpMode)));
		}
	}

	void EventDisplay::showAutoScroll()
	{
		if (!alive())
			return;
		const std::map<std::string, bool> items = {{"page-scroll", m_autoScrollMode == AutoScrollMode::Page},
			{"stationary-cursor", m_autoScrollMode == AutoScrollMode::Stationary},
			{"suspend-auto-scroll", m_suspendWhenEditing}};
		for (const ToolbarControls* controls : toolbars())
		{
			if (controls->autoScrollButton != nullptr)
			{
				check(*controls->autoScrollButton, m_autoScroll);
				controls->autoScrollButton->SetClass("suspended", m_suspended);
			}
			if (controls->autoScrollMenu == nullptr)
				continue;
			for (const auto& [id, on] : items)
				if (Rml::Element* item = controls->autoScrollMenu->QuerySelector("#" + id))
					check(*item, on);
		}
	}

	// What a change of one of the toolbar's toggles does (#1322), which of the toolbars it came from.
	void EventDisplay::toolbarChanged(const Rml::Element* target, bool on)
	{
		const Rml::ElementDocument* document = target != nullptr ? target->GetOwnerDocument() : nullptr;
		const ToolbarControls* controls = document != nullptr ? controlsOf(*document) : nullptr;
		if (controls == nullptr)
			return;
		// A click on the auto-scroll button switches it off, or on again while it's suspended.
		if (target == controls->autoScrollButton)
			setAutoScroll(m_suspended || on);
		else if (target == controls->snapButton)
			setSnap({{"on", on}});
		else if (target == controls->zeroCrossingButton)
			setSnap({{"zeroCrossing", on}});
		else if (target == controls->combineButton)
			setCombineSelectionTools(on);
		else if (target == controls->followsEventsButton)
			m_binding.send("automation.set", {{"followsEvents", on}});
		else if (target == controls->constrainLatencyButton)
			m_binding.send("settings.set", {{"key", "audio.constrainLatency"}, {"value", on}});
	}
}
