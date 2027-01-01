// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/audioparteditor.h"

#include "engine/audio/fades.h"
#include "engine/document/serialize.h"
#include "engine/midi/quantizesettings.h"
#include "platform/log.h"
#include "ui/colormenu.h"
#include "ui/docking.h"
#include "ui/localization.h"
#include "ui/presetdialog.h"
#include "ui/quantizepanel.h"
#include "ui/stringtable.h"
#include "ui/timeformat.h"
#include "ui/toolbox.h"
#include "ui/trackloop.h"
#include "ui/volumecurve.h"
#include "ui/wheel.h"
#include "ui/widgets.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <limits>
#include <map>
#include <string_view>
#include <tuple>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr double g_laneHeight = 48.0;   // dp, each lane of the part display before vertical zoom
		constexpr double g_dragThreshold = 3.0; // dp the mouse moves before a press becomes a drag
		constexpr double g_borderRoom = 0.25;   // of the parts' range, beyond them on each side with Show Part Borders
		constexpr double g_verticalZoomStep = 1.25; // lane heights per vertical zoom step (p. 101)
		constexpr double g_minLaneZoom = 0.25;
		constexpr double g_maxLaneZoom = 8.0;

		constexpr std::array<std::pair<AudioPartTool, const char*>, 12> g_tools = {{
			{AudioPartTool::ObjectSelection, "objectSelection"},
			{AudioPartTool::RangeSelection, "rangeSelection"},
			{AudioPartTool::Draw, "draw"},
			{AudioPartTool::Erase, "erase"},
			{AudioPartTool::Split, "split"},
			{AudioPartTool::Glue, "glue"},
			{AudioPartTool::Mute, "mute"},
			{AudioPartTool::Zoom, "zoom"},
			{AudioPartTool::Comp, "comp"},
			{AudioPartTool::Scrub, "scrub"},
			{AudioPartTool::TimeWarp, "timeWarp"},
			{AudioPartTool::Play, "play"},
		}};
		// The tools' titles and the labels that the toolbar's buttons show, with the table ids of both.
		constexpr std::array<const char*, 12> g_toolTitleIds = {"toolbar.objectSelection", "toolbar.rangeSelection",
			"toolbar.draw", "toolbar.erase", "toolbar.split", "toolbar.glue", "toolbar.mute", "toolbar.zoom",
			"toolbar.comp", "playMode.scrub", "toolbar.timeWarp", "playMode.play"};
		constexpr std::array<const char*, 12> g_toolLabelIds = {"menu.edit.select", "menu.edit.range", "toolbar.draw",
			"toolbar.erase", "toolbar.split", "toolbar.glue", "toolbar.mute", "toolbar.zoom", "toolbar.comp",
			"playMode.scrub", "toolbar.timeWarp", "playMode.play"};
		constexpr std::array<const char*, 12> g_toolIcons = {"tool-pointer", "tool-range", "tool-draw", "tool-erase",
			"tool-split", "tool-glue", "tool-mute", "tool-zoom", "tool-comp", "", "tool-timewarp", "tool-audition"};
		constexpr std::array<const char*, 3> g_warpModes = {"warpGrid", "warpGridFollow", "freeWarp"};

		double gain(double db)
		{
			return std::pow(10.0, db / 20.0);
		}
		struct Nudge
		{
			const char* action;
			const char* title;
			const char* command;
		};
		constexpr std::array<Nudge, 6> g_nudges = {{{"startLeft", "toolbar.nudgeStartLeft", "edit.nudgeStartLeft"},
			{"startRight", "toolbar.nudgeStartRight", "edit.nudgeStartRight"},
			{"left", "toolbar.moveLeft", "edit.nudgeLeft"}, {"right", "toolbar.moveRight", "edit.nudgeRight"},
			{"endLeft", "toolbar.nudgeEndLeft", "edit.nudgeEndLeft"},
			{"endRight", "toolbar.nudgeEndRight", "edit.nudgeEndRight"}}};
		constexpr std::array<const char*, 6> g_nudgeLabelIds = {"audioPartEditor.nudgeStartLeft",
			"audioPartEditor.nudgeStartRight", "audioPartEditor.nudgeLeft", "audioPartEditor.nudgeRight",
			"audioPartEditor.nudgeEndLeft", "audioPartEditor.nudgeEndRight"};
		constexpr std::array<std::pair<const char*, const char*>, 17> g_nudgeSteps = {{{"bar", "gridType.bar"},
			{"beat", "gridType.beat"}, {"quantize", "gridType.quantize"}, {"1ms", "nudgeStep.ms1"},
			{"10ms", "nudgeStep.ms10"}, {"100ms", "nudgeStep.ms100"}, {"1000ms", "nudgeStep.ms1000"},
			{"subframe", "gridType.subframe"}, {"quarterFrame", "gridType.quarterFrame"},
			{"halfFrame", "gridType.halfFrame"}, {"frame", "gridType.frame"}, {"twoFrames", "gridType.twoFrames"},
			{"second", "gridType.second"}, {"1sample", "gridType.1sample"}, {"10samples", "gridType.10samples"},
			{"100samples", "gridType.100samples"}, {"44100samples", "gridType.44100samples"}}};

		// The Snap Type menu's items (p. 696), as snap.set's type names them.
		constexpr std::array<const char*, 8> g_snapTypeItems = {{
			R"(<menuitem ape-snap-type="grid" data-i18n="snapType.grid">Grid</menuitem>)",
			R"(<menuitem ape-snap-type="gridRelative" data-i18n="snapType.gridRelative">Grid Relative</menuitem>)",
			R"(<menuitem ape-snap-type="events" data-i18n="snapType.events">Events</menuitem>)",
			R"(<menuitem ape-snap-type="shuffle" data-i18n="snapType.shuffle">Shuffle</menuitem>)",
			R"(<menuitem ape-snap-type="cursor" data-i18n="snapType.cursor">Cursor</menuitem>)",
			R"(<menuitem ape-snap-type="gridCursor" data-i18n="snapType.gridCursor">Grid + Cursor</menuitem>)",
			R"(<menuitem ape-snap-type="eventsCursor" data-i18n="snapType.eventsCursor">Events + Cursor</menuitem>)",
			R"(<menuitem ape-snap-type="eventsGridCursor" data-i18n="snapType.eventsGridCursor">)"
			R"(Events + Grid + Cursor</menuitem>)",
		}};
		// The Grid Type menu's items (pp. 107-108), as snap.set's grid type names them.
		constexpr std::array<std::pair<std::string_view, const char*>, 18> g_gridTypeItems = {{
			{"bar", R"(<menuitem ape-grid-type="bar" data-i18n="gridType.bar">Bar</menuitem>)"},
			{"beat", R"(<menuitem ape-grid-type="beat" data-i18n="gridType.beat">Beat</menuitem>)"},
			{"quantize", R"(<menuitem ape-grid-type="quantize" data-i18n="gridType.quantize">Use Quantize</menuitem>)"},
			{"adaptToZoom",
				R"(<menuitem ape-grid-type="adaptToZoom" data-i18n="gridType.adaptToZoom">Adapt to Zoom</menuitem>)"},
			{"1ms", R"(<menuitem ape-grid-type="1ms" data-i18n="gridType.1ms">1ms</menuitem>)"},
			{"10ms", R"(<menuitem ape-grid-type="10ms" data-i18n="gridType.10ms">10ms</menuitem>)"},
			{"100ms", R"(<menuitem ape-grid-type="100ms" data-i18n="gridType.100ms">100ms</menuitem>)"},
			{"1000ms", R"(<menuitem ape-grid-type="1000ms" data-i18n="gridType.1000ms">1000ms</menuitem>)"},
			{"subframe", R"(<menuitem ape-grid-type="subframe" data-i18n="gridType.subframe">Subframe</menuitem>)"},
			{"quarterFrame",
				R"(<menuitem ape-grid-type="quarterFrame" data-i18n="gridType.quarterFrame">1/4 Frame</menuitem>)"},
			{"halfFrame", R"(<menuitem ape-grid-type="halfFrame" data-i18n="gridType.halfFrame">1/2 Frame</menuitem>)"},
			{"frame", R"(<menuitem ape-grid-type="frame" data-i18n="gridType.frame">1 Frame</menuitem>)"},
			{"twoFrames", R"(<menuitem ape-grid-type="twoFrames" data-i18n="gridType.twoFrames">2 Frames</menuitem>)"},
			{"second", R"(<menuitem ape-grid-type="second" data-i18n="gridType.second">1 Second</menuitem>)"},
			{"1sample", R"(<menuitem ape-grid-type="1sample" data-i18n="gridType.1sample">1 Sample</menuitem>)"},
			{"10samples",
				R"(<menuitem ape-grid-type="10samples" data-i18n="gridType.10samples">10 Samples</menuitem>)"},
			{"100samples",
				R"(<menuitem ape-grid-type="100samples" data-i18n="gridType.100samples">100 Samples</menuitem>)"},
			{"44100samples",
				R"(<menuitem ape-grid-type="44100samples" data-i18n="gridType.44100samples">44100 Samples</menuitem>)"},
		}};

		// The root's. What a press that starts a gesture hits is an RmlUi drag element (drag: drag in the style sheet,
		// by tool): a gesture's mouse moves come as its drag events, and its dragend comes wherever the button goes up,
		// also outside the window, where no element gets a mouseup. A gesture's mouseup in the window comes from the
		// document (listen()), also for a press that didn't move, which makes no drag.
		// The body's scroll comes up to the root too: it changes where the mouse is on the display.
		constexpr std::array<Rml::EventId, 8> g_events = {Rml::EventId::Mousedown, Rml::EventId::Mousemove,
			Rml::EventId::Click, Rml::EventId::Dblclick, Rml::EventId::Drag, Rml::EventId::Dragend,
			Rml::EventId::Scroll, Rml::EventId::Mousescroll};

		std::string attribute(const Rml::Element& element, const char* name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		uint64_t idAttribute(const Rml::Element& element, const char* name)
		{
			const std::string value = attribute(element, name);
			return value.empty() ? 0 : std::stoull(value);
		}

		Rml::Element* withAttribute(Rml::Element* element, const char* name, const Rml::Element* stop)
		{
			for (; element != nullptr && element != stop; element = element->GetParentNode())
				if (element->HasAttribute(name))
					return element;
			return nullptr;
		}

		Rml::Element* closestTag(Rml::Element* element, const std::string& tag)
		{
			while (element != nullptr && element->GetTagName() != tag)
				element = element->GetParentNode();
			return element;
		}

		void setClass(Rml::Element* element, const char* name, bool set)
		{
			if (element != nullptr && element->IsClassSet(name) != set)
				element->SetClass(name, set);
		}

		void setChecked(Rml::Element* element, bool checked)
		{
			if (element == nullptr)
				return;
			if (checked)
				element->SetAttribute("checked", "");
			else
				element->RemoveAttribute("checked");
		}

		void setInner(Rml::Element* element, const std::string& rml)
		{
			if (element != nullptr && element->GetInnerRML() != rml)
				element->SetInnerRML(rml);
		}

		Rml::Property percent(double value)
		{
			return {static_cast<float>(value), Rml::Unit::PERCENT};
		}

		Rml::Property dp(double value)
		{
			return {static_cast<float>(value), Rml::Unit::DP};
		}

	}

	const char* audioPartToolName(AudioPartTool tool)
	{
		for (const auto& [each, name] : g_tools)
			if (each == tool)
				return name;
		return "objectSelection";
	}

	std::optional<AudioPartTool> audioPartToolFromName(const std::string& name)
	{
		for (const auto& [tool, each] : g_tools)
			if (name == each)
				return tool;
		return std::nullopt;
	}

	AudioPartEditor::AudioPartEditor(EngineBinding& binding, const StringTable& strings, Rml::Element& root,
		std::string view, std::function<void(const std::string&, Rml::Element*)> runCommand,
		std::function<void(uint64_t)> openSample)
		: m_binding(binding), m_strings(strings), m_curveSteps(binding.stepOwner("audio part editor") + "curve"),
		  m_userFrames(binding,
			  [this](int)
			  {
				  if (!m_view.empty())
					  render();
			  }),
		  m_root(root.GetObserverPtr()), m_name(std::move(view)), m_runCommand(std::move(runCommand)),
		  m_openSample(std::move(openSample)), m_autoScroll(binding, g_editorAutoScrollKey,
												   [this]
												   {
													   showAutoScroll();
													   followCursor();
												   })
	{
		root.SetId("audio-part-editor-" + m_name);
		root.SetAttribute("focuszone", "audioPartEditor"); // the nudge key commands act on the focused one
		root.SetAttribute("sizing", m_sizingMode);
		// The toolbar's, the info line's and the menus' text comes from the string table: what is built here is
		// looked up as it is built, and the markup below carries the ids of its own text in data-i18n and
		// data-i18n-title attributes, which ui::localize translates once it is in place.
		const auto text = [this](const char* id) { return Rml::StringUtilities::EncodeRml(m_strings.text(id)); };
		std::string tools;
		for (size_t i = 0; i < g_tools.size(); ++i)
			tools += std::string(R"(<button class="ape-tool" ape-tool=")") + g_tools[i].second + R"(" title=")" +
				text(g_toolTitleIds[i]) + R"(">)" + text(g_toolLabelIds[i]) + "</button>";
		std::string info;
		std::string nudges;
		for (size_t i = 0; i < g_nudges.size(); ++i)
			nudges += std::string(R"(<button class="ape-nudge" ape-nudge=")") + g_nudges[i].action + R"(" command=")" +
				g_nudges[i].command + R"(" title=")" + text(g_nudges[i].title) + R"(">)" + text(g_nudgeLabelIds[i]) +
				"</button>";
		for (const auto& [field, label] : std::vector<std::pair<const char*, const char*>>{{"start", "infoLine.start"},
				 {"end", "infoLine.end"}, {"length", "infoLine.length"}, {"volume", "infoLine.volume"}})
			info += std::string(R"(<div class="info-field" info-field=")") + field + R"(" section=")" + field +
				R"(" label=")" + text(label) + R"("><span class="info-label">)" + text(label) +
				R"(</span><textdisplay class="display" field=")" + field + R"(" data-i18n-user=""/></div>)";
		// The toolbar's and the info line's sections, which their setup panes show, hide and order (p. 1575): sets of
		// this editor's own (docs/features/docking.md). The info line's switch stays on the right. A hidden section
		// starts hidden in its setup pane (default="hidden").
		const auto section = [&text](
								 const char* id, const char* labelId, const std::string& content, bool hidden = false)
		{
			return std::string(R"(<div class="toolbar-section" section=")") + id + R"(" label=")" + text(labelId) +
				(hidden ? R"(" default="hidden">)" : R"(">)") + content + "</div>";
		};
		root.SetInnerRML(
			R"(<div class="toolbar audio-part-editor-toolbar" data-i18n-help="help.audioPartEditor.toolbar" sections="audioPartEditorToolbar" )"
			R"(contextmenu="ape-toolbar-setup-)" +
			m_name + R"(">)" +
			section("solo", "keyEditor.soloEditor",
				R"(<button class="ape-solo icon-only" ape-solo="" title="Solo Editor" data-i18n-title="keyEditor.soloEditor"><svg class="icon" src="../icons/track-solo.svg"/></button>)"
				R"(<button class="ape-solo-mode icon-only" title="Solo Editor Mode" data-i18n-title="keyEditor.soloEditorMode">)"
				R"(<svg class="icon" src="../icons/general-arrow-down.svg"/></button>)") +
			section("autoScroll", "toolbar.autoScroll",
				(m_name == "lower"
						? std::string(
							  R"(<button class="ape-link-cursors icon-only" ape-link-cursors="" )"
							  R"(command="edit.linkProjectCursors" )"
							  R"(title="Link Project and Lower Zone Editor Cursors" data-i18n-title="keyEditor.linkCursors">)"
							  R"(<svg class="icon" src="../icons/general-link.svg"/></button>)")
						: std::string()) +
					R"(<button class="ape-auto-scroll" ape-auto-scroll="on" command="view.autoScroll" title="Auto-Scroll" data-i18n-title="toolbar.autoScroll" data-i18n="toolbar.autoScroll">)"
					R"(Auto-Scroll</button>)"
					R"(<button class="ape-auto-scroll-settings icon-only" title="Select Auto-Scroll Settings" data-i18n-title="toolbar.autoScrollSettings">)"
					R"(<svg class="icon" src="../icons/general-arrow-down.svg"/></button>)") +
			section("zoomPresets", "toolbar.section.zoomPresets",
				R"(<button class="ape-zoom-presets icon-only" title="Horizontal Zoom Presets" )"
				R"(data-i18n-title="toolbar.zoomPresets">)"
				R"(<svg class="icon" src="../icons/tool-zoom.svg"/></button>)") +
			section("tools", "toolbar.section.tools",
				R"(<button class="ape-combine-selection icon-only" ape-combine-selection="" title="Combine Selection Tools" data-i18n-title="toolbar.combineTools"><svg class="icon" src="../icons/tool-combine-selection.svg"/></button>)" +
					tools) +
			section("color", "toolbar.color",
				R"(<button class="ape-colors" disabled="" title="Select Color for Selected Events" data-i18n-title="audioPartEditor.selectColor" data-i18n="toolbar.color">Color</button>)") +
			section("nudge", "toolbar.section.nudge",
				R"(<button class="ape-nudge-settings" title="Nudge Settings" data-i18n-title="toolbar.nudgeSettings" data-i18n="toolbar.nudgeSettings">Nudge Settings</button>)"
				R"(<button class="ape-nudge-toggle" title="Show Nudge Buttons" data-i18n-title="toolbar.showNudgeButtons">...</button>)") +
			section("snap", "toolbar.section.snap",
				R"(<button class="ape-snap icon-only" ape-snap="on" command="edit.snap" title="Snap On/Off" data-i18n-title="toolbar.snap">)"
				R"(<svg class="icon" src="../icons/general-snap.svg"/></button>)"
				R"(<button class="ape-snap-zero icon-only" ape-snap="zeroCrossing" title="Snap to Zero Crossing" data-i18n-title="toolbar.snapZeroCrossing">)"
				R"(<svg class="icon" src="../icons/general-zero-crossing.svg"/></button>)"
				R"(<button class="ape-snap-type" data-i18n-title="toolbar.snapType" data-i18n="snapType.grid">Grid</button>)"
				R"(<button class="ape-grid-type" data-i18n-title="toolbar.gridType" data-i18n="gridType.bar">Bar</button>)") +
			section("partBorders", "audioPartEditor.partBordersTip",
				R"(<button class="ape-part-borders-toggle" title="Show Part Borders" data-i18n-title="audioPartEditor.partBordersTip" data-i18n="audioPartEditor.partBorders">Part Borders</button>)") +
			section("quantize", "toolbar.section.quantize", R"(<div class="ape-quantize toolbar-quantize"/>)") +
			// Hidden at first (p. 1142): the toolbar's context menu shows it, leaving small windows two rows.
			section("trackLoop", "trackLoop.independent", trackLoopControls(), true) +
			section("audition", "editor.audition",
				R"(<button class="ape-audition icon-only" ape-audition="" title="Audition" data-i18n-title="editor.audition"><svg class="icon" src="../icons/tool-audition.svg"/></button>)"
				R"(<button class="ape-audition-loop icon-only" ape-audition-loop="" title="Audition Loop" data-i18n-title="editor.auditionLoop"><svg class="icon" src="../icons/transport-loop.svg"/></button>)"
				R"(<slider class="ape-audition-volume" title="Audition Volume" data-i18n-title="editor.auditionVolume" min="-40" max="0" default="0" step="0.5" value="0"/>)") +
			R"(<div class="spacer"/><button class="ape-info-toggle" checked="" title="Show/Hide Info" data-i18n-title="audioPartEditor.showInfoTip" data-i18n="audioPartEditor.info">Info</button>)"
			R"(</div><div class="toolbar ape-nudge-buttons hidden">)" +
			nudges + R"(</div>)" +
			R"(<div class="info-line ape-info empty" data-i18n-help="help.audioPartEditor.infoLine" sections="audioPartEditorInfoLine" contextmenu="ape-info-setup-)" +
			m_name + R"("><span class="info-empty" data-i18n="keyEditor.noObjectSelected">No Object Selected</span>)" +
			info +
			R"(</div><div class="editor-parts"/><div class="ape-timeline"><ruler class="ape-ruler"/>)"
			R"(<div class="ape-track-loop"><div class="ruler-track-loop"/></div>)"
			R"(<div class="ape-part-borders"><div class="ape-part-border" edge="start"/>)"
			R"(<div class="ape-part-border" edge="end"/></div>)"
			R"(<button class="ape-ruler-format ruler-format icon-only" title="Ruler Time Format" data-i18n-title="toolbar.rulerFormat">)"
			R"(<svg class="icon" src="../icons/general-arrow-down.svg"/></button></div>)"
			R"(<div class="ape-body"><div class="ape-display"><div class="ape-lanes"/>)"
			R"(<div class="ape-events"/><div class="ape-waveforms"/><div class="ape-range"/>)"
			R"(<fade-lines class="ape-volume"/><div class="project-cursor off"/>)"
			R"(<div class="ape-rectangle"/></div></div>)"
			R"(<notification id="ape-refused" class="ape-refused edit-refused tool-notification tooltip" duration="4"/>)");
		localize(root, m_strings);
		if (Rml::Element* refusal = root.QuerySelector("#ape-refused"))
			m_refusal = refusal->GetObserverPtr();
		Rml::ElementList toolbarSections;
		root.QuerySelectorAll(toolbarSections, ".toolbar-section");
		for (Rml::Element* toolbarSection : toolbarSections)
			toolbarSection->SetAttribute("help",
				m_strings.text(
					std::string("help.audioPartEditor.") + toolbarSection->GetAttribute<Rml::String>("section", "")));
		// The toolbar's Quantize section (p. 697): Apply Quantize, Quantize Presets, Soft Quantize, Warp Quantize
		// and Open Quantize Panel, which ui::QuantizePanel fills, with ids of its own in this document. Apply Quantize
		// quantizes what the editor's zone says (the editor's selected events).
		if (Rml::Element* quantize = root.QuerySelector(".ape-quantize"))
			m_quantizePanel = std::make_unique<QuantizePanel>(
				m_binding, m_strings, *quantize, QuantizePanel::Layout::Toolbar,
				[this](const std::string& command)
				{
					if (m_runCommand)
						m_runCommand(command, m_root.get());
				},
				std::function<void(const std::string&, engine::Json)>(), std::function<void(int)>(), "ape-quantize");
		if (Rml::Element* waves = root.QuerySelector(".ape-waveforms"))
			m_waveforms = std::make_unique<EventWaveforms>(m_binding, *waves);
		if (Rml::Element* volume = root.QuerySelector(".ape-volume"))
			m_volumeElement = volume->GetObserverPtr();
		std::vector<ToolboxItem> toolboxItems;
		toolboxItems.reserve(g_tools.size());
		for (size_t i = 0; i < g_tools.size(); ++i)
			toolboxItems.push_back({g_tools[i].second, m_strings.text(g_toolTitleIds[i]), g_toolIcons[i],
				g_toolIcons[i][0] == '\0' ? m_strings.text(g_toolLabelIds[i]) : std::string()});
		if (Rml::Element* display = root.QuerySelector(".ape-display"))
			m_toolbox = std::make_unique<Toolbox>(m_binding, *display, "ape-toolbox", "ape-tool", toolboxItems,
				[this](const std::string& name)
				{
					if (const std::optional<AudioPartTool> chosen = audioPartToolFromName(name))
						setTool(*chosen);
				});
		for (const Rml::EventId event : g_events)
			root.AddEventListener(event, this);
		root.AddEventListener(Rml::EventId::Change, this);
		// A window that changes its size changes the display's width, which the waveforms' scale follows.
		if (Rml::ElementDocument* document = root.GetOwnerDocument())
		{
			const std::string menuId = "ape-ruler-format-" + m_name;
			const Rml::ElementPtr holder = document->CreateElement("div");
			holder->SetInnerRML(R"(<menu id=")" + menuId +
				R"(">)"
				R"(<menuitem ape-format="barsBeats" data-i18n="timeFormat.barsBeats">Bars+Beats</menuitem>)"
				R"(<menuitem ape-format="seconds" data-i18n="timeFormat.seconds">Seconds</menuitem>)"
				R"(<menuitem ape-format="timecode" data-i18n="timeFormat.timecode">Timecode</menuitem>)"
				R"(<menuitem ape-format="samples" data-i18n="timeFormat.samples">Samples</menuitem>)"
				R"(<menuitem ape-format="userFrames" data-i18n="timeFormat.userFrames">fps (User)</menuitem>)"
				R"(</menu>)");
			localize(*holder, m_strings);
			Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
			menu->AddEventListener(Rml::EventId::Click, this);
			m_formatMenu = menu->GetObserverPtr();
			root.QuerySelector(".ape-ruler-format")->SetAttribute("menu", menuId);
			root.QuerySelector(".ape-ruler")->SetAttribute("contextmenu", menuId);
			root.QuerySelector(".ape-part-borders")->SetAttribute("contextmenu", menuId); // the markers over it
			document->AddEventListener(Rml::EventId::Resize, this);
			m_document = document->GetObserverPtr();
			holder->SetInnerRML(setupPaneRml("ape-toolbar-setup-" + m_name, "audioPartEditorToolbar") +
				setupPaneRml("ape-info-setup-" + m_name, "audioPartEditorInfoLine"));
			sectionsAdded(root);
			while (holder->HasChildNodes())
			{
				Rml::Element* pane = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
				localize(*pane, m_strings);
				m_setupPanes.push_back(pane->GetObserverPtr());
				sectionsAdded(*pane);
			}
		}
		m_projectChanged.emplace(m_binding.on("project.changed",
			[this](const engine::Event& event)
			{
				const std::optional<TimeFormat> format = timeFormatFromName(event.data.value("timeFormat", ""));
				if (!format || format == m_primaryFormat)
					return;
				m_primaryFormat = format;
				m_rulerFormat.reset();
				if (!m_view.empty())
					render();
			}));
		makeNudgeMenu();
		makeSnapMenus();
		makeSoloMenu();
		makeWarpMenu();
		makeAutoScrollMenu();
		makeZoomPresetsMenu();
		makeSizingMenu();
		makeColorMenu();
		setWarpMode(WarpMode::Grid);
		m_settingsSubscription.emplace(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				const Json& values = event.data.at("values");
				if (const auto presets = values.find("ui.zoomPresets"); presets != values.end())
				{
					m_zoomPresets = *presets;
					m_zoomPresetsKnown = true;
					showZoomPresets();
				}
				if (const auto zoom = values.find("ui.zoomToolHorizontalOnly");
					zoom != values.end() && zoom->is_boolean())
					setZoomToolHorizontalOnly(zoom->get<bool>());
			}));
		requestZoomPresets();
		m_binding.send("settings.get", {{"key", "ui.zoomToolHorizontalOnly"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_zoomHorizontalOnlyKnown &&
					result.value.at("value").is_boolean())
					setZoomToolHorizontalOnly(result.value.at("value").get<bool>());
			});
		for (const bool nudge : {false, true})
			m_gridSubscriptions.push_back(m_binding.on(nudge ? "nudge.changed" : "snap.changed",
				[this, nudge](const engine::Event& event)
				{
					m_gridHanded.at(static_cast<size_t>(nudge)) = m_binding.handed();
					if (m_gridSettingsPending.at(static_cast<size_t>(nudge)) == 0)
						takeGridSettings(nudge, event.data);
				}));
		m_transportSubscription.emplace(
			m_binding.on("transport.changed", [this](const engine::Event& event) { followTransport(event.data); }));
		m_binding.send("transport.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					followTransport(result.value);
			});
		// The Audition button stays on until its audition ends: stopped, or replaced by another, which plays another
		// track, a media file or a clip.
		m_auditionSubscription.emplace(m_binding.on("audition.changed",
			[this](const engine::Event& event)
			{
				if (m_auditioning &&
					(event.data.value("mode", "") != "play" ||
						event.data.value("track", uint64_t{0}) != m_auditionTrack ||
						event.data.value("media", uint64_t{0}) != 0 || event.data.value("clip", uint64_t{0}) != 0))
				{
					m_auditioning = false;
					renderAudition();
				}
			}));
		setTool(AudioPartTool::ObjectSelection);
	}

	AudioPartEditor::~AudioPartEditor()
	{
		listen(false);
		m_colorMenu.reset();
		if (Rml::Element* palette = m_colorPalette.get())
			if (Rml::Element* parent = palette->GetParentNode())
				parent->RemoveChild(palette);
		if (Rml::Element* root = m_root.get())
		{
			for (const Rml::EventId event : g_events)
				root->RemoveEventListener(event, this);
			root->RemoveEventListener(Rml::EventId::Change, this);
		}
		if (Rml::Element* document = m_document.get())
			document->RemoveEventListener(Rml::EventId::Resize, this);
		if (Rml::Element* menu = m_formatMenu.get())
		{
			menu->RemoveEventListener(Rml::EventId::Click, this);
			if (Rml::Element* parent = menu->GetParentNode())
				parent->RemoveChild(menu);
		}
		for (const Rml::ObserverPtr<Rml::Element>& each : m_setupPanes)
			if (Rml::Element* pane = each.get())
				if (Rml::Element* parent = pane->GetParentNode())
					parent->RemoveChild(pane);
		if (Rml::Element* menu = m_nudgeMenu.get())
		{
			menu->RemoveEventListener(Rml::EventId::Click, this);
			if (Rml::Element* parent = menu->GetParentNode())
				parent->RemoveChild(menu);
		}
		for (const Rml::ObserverPtr<Rml::Element>& menu : {m_snapTypeMenu, m_gridTypeMenu})
			if (Rml::Element* element = menu.get())
			{
				element->RemoveEventListener(Rml::EventId::Click, this);
				if (Rml::Element* parent = element->GetParentNode())
					parent->RemoveChild(element);
			}
		if (Rml::Element* menu = m_soloMenu.get())
		{
			menu->RemoveEventListener(Rml::EventId::Click, this);
			if (Rml::Element* parent = menu->GetParentNode())
				parent->RemoveChild(menu);
		}
		if (Rml::Element* menu = m_warpMenu.get())
		{
			menu->RemoveEventListener(Rml::EventId::Click, this);
			if (Rml::Element* parent = menu->GetParentNode())
				parent->RemoveChild(menu);
		}
		if (Rml::Element* menu = m_autoScrollMenu.get())
		{
			menu->RemoveEventListener(Rml::EventId::Click, this);
			if (Rml::Element* parent = menu->GetParentNode())
				parent->RemoveChild(menu);
		}
		if (Rml::Element* menu = m_zoomPresetsMenu.get())
		{
			menu->RemoveEventListener(Rml::EventId::Click, this);
			if (Rml::Element* parent = menu->GetParentNode())
				parent->RemoveChild(menu);
		}
		if (Rml::Element* dialog = m_zoomPresetDialog.get())
		{
			dialog->RemoveEventListener(Rml::EventId::Click, this);
			if (Rml::ElementDocument* document = dialog->GetOwnerDocument())
				document->Close();
		}
		if (Rml::Element* menu = m_sizingMenu.get())
		{
			menu->RemoveEventListener(Rml::EventId::Click, this);
			if (Rml::Element* parent = menu->GetParentNode())
				parent->RemoveChild(menu);
		}
		if (m_gesture == Gesture::Audition || m_auditioning)
		{
			try
			{
				m_binding.send("audition.stop"); // what the play or scrub tool auditions ends with the editor
			}
			catch (const std::exception&) // NOLINT(bugprone-empty-catch): nothing to do about it while it goes
			{
			}
		}
	}

	void AudioPartEditor::setTool(AudioPartTool tool)
	{
		m_bendShown = {0, std::nullopt};
		if (tool != m_tool &&
			(rectangleGesture() || m_gesture == Gesture::Range || m_gesture == Gesture::Curve ||
				m_gesture == Gesture::Comp || m_gesture == Gesture::TimeWarp))
			cancel();
		// Switching from a range to another tool selects the events in it (reference manual p. 286).
		if (m_range && tool != AudioPartTool::RangeSelection)
		{
			selectRange();
			m_range.reset();
			renderRange();
		}
		if (tool == AudioPartTool::RangeSelection && m_tool != tool)
			select({});
		m_tool = tool;
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		Rml::ElementList buttons;
		root->QuerySelectorAll(buttons, ".ape-tool");
		for (Rml::Element* button : buttons)
		{
			setClass(button, "checked", attribute(*button, "ape-tool") == audioPartToolName(tool));
			if (attribute(*button, "ape-tool") == "objectSelection")
			{
				if (tool == AudioPartTool::ObjectSelection && m_sizingMenu)
					button->SetAttribute("menu", m_sizingMenu->GetId());
				else
					button->RemoveAttribute("menu");
			}
			else if (attribute(*button, "ape-tool") == "timeWarp")
			{
				if (tool == AudioPartTool::TimeWarp && m_warpMenu)
					button->SetAttribute("menu", m_warpMenu->GetId());
				else
					button->RemoveAttribute("menu");
			}
		}
		root->SetAttribute("tool", audioPartToolName(tool));
		if (m_toolbox)
			m_toolbox->check(audioPartToolName(tool));
	}

	void AudioPartEditor::setWarpMode(WarpMode mode)
	{
		m_warpMode = mode;
		const std::string chosen = g_warpModes.at(static_cast<size_t>(m_warpMode));
		if (Rml::Element* root = m_root.get())
			root->SetAttribute("warp-mode", chosen);
		if (const Rml::Element* menu = m_warpMenu.get())
			for (int i = 0; i < menu->GetNumChildren(); ++i)
			{
				Rml::Element* item = menu->GetChild(i);
				if (item->HasAttribute("ape-warp-mode"))
					setChecked(item, attribute(*item, "ape-warp-mode") == chosen);
			}
	}

	void AudioPartEditor::chooseTool(const std::string& name)
	{
		if (name == "next" || name == "previous")
		{
			size_t at = 0;
			for (size_t i = 0; i < g_tools.size(); ++i)
				if (g_tools[i].first == m_tool)
					at = i;
			const size_t count = g_tools.size();
			setTool(g_tools[(at + (name == "next" ? 1 : count - 1)) % count].first);
		}
		else if (const std::optional<AudioPartTool> tool = audioPartToolFromName(name))
		{
			setTool(*tool);
		}
	}

	void AudioPartEditor::toggleCombineSelection()
	{
		m_combine = !m_combine;
		if (!m_combine && m_tool == AudioPartTool::ObjectSelection && m_range)
		{
			selectRange();
			m_range.reset();
			renderRange();
		}
		setClass(m_root ? m_root->QuerySelector(".ape-combine-selection") : nullptr, "checked", m_combine);
	}

	void AudioPartEditor::show(const Json& project, const Json& view, uint64_t read)
	{
		if (project != m_project)
		{
			++m_projectVersion;
			if (m_resizeCommitted)
				clearResize();
			else if (resizing())
				m_resizePreview = Json::object();
		}
		// After the initial project, project.changed supplies the primary format: a display choice adds no undo step,
		// and the framework may hand the cached project on again before it reads that choice.
		if (!m_primaryFormat)
			m_primaryFormat = timeFormatFromName(project.value("timeFormat", std::string("barsBeats")));
		const bool paletteChanged = project.value("colors", Json::array()) != m_project.value("colors", Json::array());
		m_project = project;
		if (paletteChanged && m_colorMenu)
			m_colorMenu->fill();
		// The project's nudge and snap settings on the first show and from every project read after the last
		// nudge.changed or snap.changed: an editor made after those events comes with the project read before them,
		// and the window reads it again. Its own nudge.set or snap.set keeps its choice until answered.
		if (m_gridSettingsPending.at(1) == 0 && (!m_nudge || read > m_gridHanded.at(1)))
			m_nudge = engine::nudgeSettingsFrom(
				project.value("nudge", Json::object()), m_nudge.value_or(engine::NudgeSettings{}));
		if (m_gridSettingsPending.at(0) == 0 && (!m_nudgeSnap || read > m_gridHanded.at(0)))
			m_nudgeSnap = engine::snapSettingsFrom(
				project.value("snap", Json::object()), m_nudgeSnap.value_or(engine::SnapSettings{}));
		m_view = view;
		m_read = read;
		m_events.clear();
		m_parts.clear();
		m_waves.clear();
		// A view that comes while select()'s editor.set is unanswered may be older than the selection it sent (results
		// and events come in order, and that command's editor.changed after its result), so the selection stays.
		const bool selectionIsCurrent = m_selecting == 0;
		if (selectionIsCurrent)
			m_selection.clear();
		if (!m_project.contains("tracks") || !m_view.contains("parts"))
		{
			m_range.reset();
			m_curveEvent = 0;
			placeCursor();
			renderRange();
			return;
		}
		const TimeContext time = projectTime(m_project, m_userFrames.framesPerSecond());
		std::map<uint64_t, bool> linear;
		std::map<uint64_t, std::string> colors;
		std::map<uint64_t, bool> locked; // by its Lock, which locks all its events (reference manual p. 276)
		for (const Json& track : m_project.at("tracks"))
		{
			const uint64_t id = track.at("id").get<uint64_t>();
			linear[id] = track.value("timeBase", std::string("musical")) == "linear";
			locked[id] = track.value("lock", false);
			const Json color = track.value("color", Json());
			colors[id] = color.is_string() ? color.get<std::string>() : std::string{};
		}
		const auto seconds = [&](int64_t position, uint64_t track)
		{ return linear[track] ? static_cast<double>(position) / time.sampleRate : time.tempo.toSeconds(position); };
		std::map<uint64_t, const Json*> media;
		for (const Json& file : m_project.at("media"))
			media[file.at("id").get<uint64_t>()] = &file;
		std::map<uint64_t, uint64_t> clipMedia;
		std::map<uint64_t, const Json*> clips;
		std::map<uint64_t, double> clipDefinitionTempos;
		for (const Json& clip : m_project.at("clips"))
		{
			const auto id = clip.at("id").get<uint64_t>();
			clipMedia[id] = clip.at("media").get<uint64_t>();
			clips[id] = &clip;
			clipDefinitionTempos[id] = clip.at("definitionTempo").get<double>();
		}
		std::map<uint64_t, engine::ClipWarp> clipWarps;
		// The shown parts: their time and whether the editing mode reaches them.
		const Json& editable = m_view.at("editable");
		double baseFrom = 0.0;
		double baseTo = 1.0;
		bool first = true;
		for (const Json& part : m_project.value("audioParts", Json::array()))
		{
			const Json& shown = m_view.at("parts");
			if (std::find(shown.begin(), shown.end(), part.at("id")) == shown.end())
				continue;
			const auto track = part.at("track").get<uint64_t>();
			const auto position = part.at("position").get<int64_t>();
			const double start = seconds(position, track);
			const double end = seconds(position + part.at("length").get<int64_t>(), track);
			m_parts[part.at("id").get<uint64_t>()] = {start, end, track,
				std::find(editable.begin(), editable.end(), part.at("id")) != editable.end(),
				part.value("lock", false) || locked[track]};
			baseFrom = first ? start : std::min(baseFrom, start);
			baseTo = first ? end : std::max(baseTo, end);
			first = false;
		}
		for (const Json& audio : m_project.value("audioEvents", Json::array()))
		{
			const auto part = m_parts.find(audio.value("part", uint64_t{0}));
			if (part == m_parts.end())
				continue;
			const auto track = audio.at("track").get<uint64_t>();
			const auto clipId = audio.at("clip").get<uint64_t>();
			const auto mediaId = clipMedia.find(clipId);
			const auto file = mediaId == clipMedia.end() ? media.end() : media.find(mediaId->second);
			const double rate = file == media.end() ? 0.0 : file->second->at("sampleRate").get<double>();
			const auto position = audio.at("position").get<int64_t>();
			const double start = seconds(position, track);
			// A warped event ends where its warp puts its end (playedLength, in project samples); its waveform is drawn
			// stretched evenly over it.
			const auto played = audio.find("playedLength");
			double length = 0.0;
			if (played != audio.end())
				length = played->get<double>() / time.sampleRate;
			else if (rate > 0.0)
				length = audio.at("length").get<double>() / rate;
			if (!(length > 0.0) || file == media.end())
				continue;
			// What the part lets play of it; all of it where the part hides it entirely, so that it can be selected
			// and moved back.
			double from = std::max(start, part->second.start);
			double to = std::min(start + length, part->second.end);
			const bool outside = !(to > from);
			if (outside)
			{
				from = start;
				to = start + length;
				baseFrom = std::min(baseFrom, from);
				baseTo = std::max(baseTo, to);
			}
			const Json color = audio.value("color", Json());
			const time::Position eventPosition{
				linear[track] ? time::TimeBase::Linear : time::TimeBase::Musical, position};
			auto warp = clipWarps.find(clipId);
			if (warp == clipWarps.end())
			{
				const auto clip = clips.find(clipId);
				warp = clipWarps
						   .emplace(clipId,
							   clip != clips.end() && clip->second->contains("warp")
								   ? engine::clipWarpFromJson(clip->second->at("warp"))
								   : engine::ClipWarp{})
						   .first;
			}
			const double definitionTempo = clipDefinitionTempos.at(clipId);
			const double waveRate = audio.at("length").get<double>() / length;
			// The clip's snap point counts while it is inside the event, as in the project window (p. 105).
			const Json& snapPoint = audio.value("snapPoint", Json());
			const double intoClip = snapPoint.is_null() || waveRate <= 0.0
				? -1.0
				: (snapPoint.get<double>() - audio.at("offset").get<double>()) / waveRate;
			std::optional<double> snapPointAt;
			if (intoClip >= 0.0 && intoClip < length)
				snapPointAt = start + intoClip;
			const Event event{audio.at("id").get<uint64_t>(), part->first, track, start, start + length, from, to,
				std::max(audio.value("lane", 0), 0), audio.value("volume", 0.0), audio.value("mute", false),
				part->second.editable, outside, clipId, audio.at("offset").get<int64_t>(),
				audio.at("length").get<int64_t>(), rate, audio.value("lock", false) || locked[track],
				color.is_string() ? color.get<std::string>() : colors[track], eventPosition,
				file->second->at("length").get<double>(), warp->second, definitionTempo, snapPointAt,
				engine::volumeCurveFromJson(audio.value("volumeCurve", Json::array())), waveRate};
			m_events.push_back(event);
			m_waves.push_back({event.id, static_cast<size_t>(event.lane), {from, to - from}, file->first, waveRate,
				file->second->at("channels").get<int>(),
				audio.at("offset").get<int64_t>() + static_cast<int64_t>(std::llround((from - start) * waveRate))});
		}
		m_minView = time.tempo.toSeconds(time::g_ticksPerQuarter / 4);
		m_partsRange = {baseFrom, baseTo};
		setRange();
		updateMove();
		if (selectionIsCurrent)
			for (const Json& id : m_view.value("eventSelection", Json::array()))
				m_selection.push_back(id.get<uint64_t>());
		if (m_curveSelected != 0 &&
			std::find(m_selection.begin(), m_selection.end(), m_curveSelected) == m_selection.end())
		{
			m_curveSelected = 0;
			m_curvePoints.clear();
		}
		if (m_waveforms)
			m_waveforms->setEvents(m_waves);
		// The display needs its width for the waveforms' scale: lay it out once if it hasn't been yet.
		Rml::Element* display = m_root ? m_root->QuerySelector(".ape-display") : nullptr;
		if (display != nullptr && !(display->GetClientWidth() > 0.0F))
		{
			render();
			m_root->GetOwnerDocument()->UpdateDocument();
		}
		render();
		// The project window is where the user works: showing another part, or a part moved or lengthened, doesn't
		// move its view. It takes the project window's stretch instead, as far as the parts allow.
		if (m_shown && !m_parts.empty())
			m_shown();
	}

	void AudioPartEditor::setRange()
	{
		// With Show Part Borders, room beyond the parts, so that their borders can be dragged to lengthen them.
		const auto [from, to] = m_partsRange;
		const double room = m_partBorders ? (to - from) * g_borderRoom : 0.0;
		m_zoom.setRange(std::max(0.0, from - room), to + room, m_minView);
	}

	bool AudioPartEditor::moving() const
	{
		return m_gesture == Gesture::Move || m_gesture == Gesture::MoveVertical;
	}

	// A move goes on with its event as it is now. An event that went or that the part editing mode no longer reaches
	// ends it without its effect: the event's selection went with it, and so may its drag element (renderEvents()).
	void AudioPartEditor::updateMove()
	{
		if ((!moving() && !resizing()) || !m_pressed)
			return;
		const auto found =
			std::find_if(m_events.begin(), m_events.end(), [&](const Event& each) { return each.id == m_pressed->id; });
		if (found == m_events.end() || !found->editable)
		{
			cancel();
			return;
		}
		// An event that plays another clip now, as when it is flattened into a new file, keeps the press where it was
		// in the event: there is no time in the new clip that the press was at.
		if (found->clip != m_pressed->clip)
			m_pressedInClip = clipFrameAt(*found, timelineInto(*m_pressed, m_pressedInClip));
		// The project shown has the move the element showed at the press, or one of its own: the move goes from there.
		if (found->start != m_pressed->start || found->lane != m_pressed->lane)
			m_pressedAhead = {0.0, 0};
		// The move goes on from the event as it is now; render() works it out again once the display is laid out.
		m_pressed = *found;
	}

	// What a dragged move has moved so far, by the mouse's last place in the drag, on the display and the grid as they
	// are now: a change of the range, of the layout or of snap shows before the mouse moves again.
	void AudioPartEditor::updateMoved()
	{
		if (!m_pressed)
			return;
		const auto [seconds, lane] = movedAt(m_draggedTo);
		m_moved = {
			m_gesture == Gesture::Move ? movedBy(*m_pressed, seconds) : m_pressedAhead.first, lane - m_pressed->lane};
	}

	// At a scale whose pixels aren't whole dp at() may read an event's top pixel row as the lane above. The press
	// counts as on the lane the event shows on: the mouse comes half a pixel into the event's element by what the press
	// was at its edge, so that the move goes from that lane, as its time goes from the pressed point.
	std::pair<double, int> AudioPartEditor::movedAt(Rml::Vector2f mouse) const
	{
		return at(Rml::Vector2f(mouse.x, mouse.y + m_intoEvent));
	}

	// How far the pressed event's start goes for the mouse over seconds, from where the event is now: to the start that
	// puts the point pressed, kept as a frame in the event's clip, under the mouse, on the grid. So a command that
	// moves the pressed event or the display's range during the drag, or both together as a move of the part does,
	// doesn't take the event away from the mouse, nor does one that resizes or splits it, also through the clip's warp.
	// The lanes go the same way: the pressed event to the lane under the mouse (updateMoved(), release()).
	double AudioPartEditor::movedBy(const Event& pressed, double seconds) const
	{
		return snap(seconds - timelineInto(pressed, m_pressedInClip), pressed.start) - pressed.start;
	}

	double AudioPartEditor::clipFrameAt(const Event& event, double secondsIntoEvent) const
	{
		const TimeContext time = projectTime(m_project, m_userFrames.framesPerSecond());
		const engine::EventWarp warp(event.warp, event.definitionTempo, event.mediaLength, event.rate, time.sampleRate,
			time.tempo, event.position, static_cast<double>(event.offset), static_cast<double>(event.length));
		return warp.frameAt(secondsIntoEvent * time.sampleRate);
	}

	double AudioPartEditor::timelineInto(const Event& event, double frame) const
	{
		const TimeContext time = projectTime(m_project, m_userFrames.framesPerSecond());
		const engine::EventWarp warp(event.warp, event.definitionTempo, event.mediaLength, event.rate, time.sampleRate,
			time.tempo, event.position, static_cast<double>(event.offset), static_cast<double>(event.length));
		return warp.offset(frame) / time.sampleRate;
	}

	// Works a dragged move out again on the display as it is now, which a window that changes its size, a scroll and a
	// new lane's scrollbar change while the mouse stays. layout: the document is laid out first, as after a render; a
	// scroll only moves the display's absolute offset, which at() reads as it is, so there is nothing to lay out then.
	void AudioPartEditor::moveAgain(bool layout)
	{
		if (!moving() || !m_dragged || !m_pressed)
			return;
		if (const Rml::Element* root = m_root.get(); layout && root != nullptr)
			if (Rml::ElementDocument* document = root->GetOwnerDocument())
				document->UpdateDocument();
		updateMoved();
		preview();
	}

	float AudioPartEditor::dpRatio() const
	{
		const Rml::Context* context = m_root ? m_root->GetContext() : nullptr;
		return context == nullptr ? 1.0F : context->GetDensityIndependentPixelRatio();
	}

	// The lanes the events are on, and one more to move events onto.
	int AudioPartEditor::lanes() const
	{
		int count = 1;
		for (const Event& event : m_events)
			count = std::max(count, event.lane + 1);
		return count + 1;
	}

	void AudioPartEditor::place(Rml::Element& element, double start, double end, int lane) const
	{
		const double range = m_zoom.length();
		element.SetProperty(Rml::PropertyId::Left, percent((start - m_zoom.from()) / range * 100.0));
		element.SetProperty(Rml::PropertyId::Width, percent((end - start) / range * 100.0));
		element.SetProperty(Rml::PropertyId::Top, dp(lane * laneHeight()));
		element.SetProperty(Rml::PropertyId::Height, dp(laneHeight()));
	}

	// The parts by track, a row per track in the editor's order: each part at its time, .active and .editable as
	// MidiEditor's view says.
	std::string AudioPartEditor::partsRml() const
	{
		std::string rml;
		std::vector<uint64_t> tracks;
		for (const Json& id : m_view.at("parts"))
			for (const Json& part : m_project.value("audioParts", Json::array()))
				if (part.at("id") == id &&
					std::find(tracks.begin(), tracks.end(), part.at("track").get<uint64_t>()) == tracks.end())
					tracks.push_back(part.at("track").get<uint64_t>());
		const Json& editable = m_view.at("editable");
		for (const uint64_t track : tracks)
		{
			rml += R"(<div class="editor-part-row" track=")" + std::to_string(track) + R"(">)";
			for (const Json& id : m_view.at("parts"))
				for (const Json& part : m_project.value("audioParts", Json::array()))
					if (part.at("id") == id && part.at("track") == track)
						rml += R"(<div class="editor-part)" +
							std::string(id == m_view.at("activePart") ? " active" : "") +
							(std::find(editable.begin(), editable.end(), id) != editable.end() ? " editable" : "") +
							R"(" part=")" + id.dump() + R"(">)" +
							Rml::StringUtilities::EncodeRml(part.at("name").get<std::string>()) + "</div>";
			rml += "</div>";
		}
		return rml;
	}

	void AudioPartEditor::placeParts()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		Rml::ElementList shown;
		root->QuerySelectorAll(shown, ".editor-part");
		const double range = m_zoom.length();
		for (Rml::Element* element : shown)
		{
			const auto found = m_parts.find(idAttribute(*element, "part"));
			if (found == m_parts.end())
				continue;
			element->SetProperty(Rml::PropertyId::Left, percent((found->second.start - m_zoom.from()) / range * 100.0));
			element->SetProperty(
				Rml::PropertyId::Width, percent((found->second.end - found->second.start) / range * 100.0));
		}
	}

	// A zoom or scroll step only moves the parts, lanes and events, the waveforms and the ruler: the elements stay.
	void AudioPartEditor::placeRange()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		placeParts();
		if (const Rml::Element* laneList = root->QuerySelector(".ape-lanes"))
			for (int lane = 0; lane < laneList->GetNumChildren(); ++lane)
				place(*laneList->GetChild(lane), m_zoom.from(), m_zoom.to(), lane);
		if (const Rml::Element* events = root->QuerySelector(".ape-events"))
			for (int i = 0; i < events->GetNumChildren(); ++i)
				if (const Event* found = eventOf(events->GetChild(i)))
					place(*events->GetChild(i), found->shownStart, found->shownEnd, found->lane);
		renderRuler();
		placeCursor();
		Rml::Element* display = root->QuerySelector(".ape-display");
		if (m_waveforms && display != nullptr)
		{
			const double width = display->GetClientWidth() / dpRatio();
			if (width > 0.0)
			{
				const int count = lanes();
				std::vector<double> tops;
				for (int lane = 0; lane <= count; ++lane)
					tops.push_back(lane * laneHeight());
				m_waveforms->show(
					{m_zoom.from(), m_zoom.length() / width, 0.0, tops, width, count * laneHeight(), dpRatio()});
			}
		}
		moveAgain(true);
		if (resizing())
			resizeAgain();
		renderRectangle();
		renderRange();
		renderVolumes();
		if (Rml::Context* context = root->GetContext())
			context->RequestNextUpdate(0);
	}

	bool AudioPartEditor::showRange(double at, double fraction, double length)
	{
		if (!m_zoom.showRange(at, fraction, length))
			return false;
		placeRange();
		if (!m_linking && m_viewChanged)
			m_viewChanged();
		return true;
	}

	void AudioPartEditor::setLinkedRange(double start, double length)
	{
		if (!(length > 0.0))
			return;
		const bool linking = m_linking;
		m_linking = true;
		showRange(start, 0.0, length);
		m_linking = linking;
	}

	void AudioPartEditor::setLinkCursors(std::function<bool()> on, std::function<void()> toggle,
		std::function<void()> changed, std::function<void()> shown)
	{
		m_linkOn = std::move(on);
		m_linkToggle = std::move(toggle);
		m_viewChanged = std::move(changed);
		m_shown = std::move(shown);
		showLinkCursors();
	}

	void AudioPartEditor::showLinkCursors()
	{
		Rml::Element* button = m_root ? m_root->QuerySelector(".ape-link-cursors") : nullptr;
		if (button == nullptr)
			return;
		setClass(button, "checked", m_linkOn && m_linkOn());
	}

	double AudioPartEditor::laneHeight() const
	{
		return g_laneHeight * m_laneZoom;
	}

	double AudioPartEditor::lanesScroll() const
	{
		Rml::Element* body = m_root ? m_root->QuerySelector(".ape-body") : nullptr;
		return body != nullptr ? static_cast<double>(body->GetScrollTop()) : 0.0;
	}

	void AudioPartEditor::setLanesScroll(double top)
	{
		if (Rml::Element* body = m_root ? m_root->QuerySelector(".ape-body") : nullptr)
			body->SetScrollTop(static_cast<float>(top));
	}

	AudioPartEditor::ZoomState AudioPartEditor::zoomState() const
	{
		return {m_zoom.from(), m_zoom.length(), m_laneZoom, lanesScroll()};
	}

	// A zoom: one step of the zoom history, which scrolling isn't (as the project window's, p. 101).
	void AudioPartEditor::zoomStep(double at, double fraction, double length)
	{
		const ZoomState before = zoomState();
		if (!showRange(at, fraction, length))
			return;
		m_zoomUndo.push_back(before);
		m_zoomRedo.clear();
	}

	void AudioPartEditor::zoomAround(double factor, double at, double fraction)
	{
		zoomStep(at, fraction, m_zoom.length() * factor);
	}

	void AudioPartEditor::zoomVertically(double factor)
	{
		const double next = std::clamp(m_laneZoom * factor, g_minLaneZoom, g_maxLaneZoom);
		if (next == m_laneZoom)
			return;
		m_zoomUndo.push_back(zoomState());
		m_zoomRedo.clear();
		m_laneZoom = next;
		render();
	}

	void AudioPartEditor::setZoomToolHorizontalOnly(bool horizontalOnly)
	{
		m_zoomHorizontalOnly = horizontalOnly;
		m_zoomHorizontalOnlyKnown = true;
	}

	std::optional<std::string> AudioPartEditor::zoomAction(const std::string& command)
	{
		// The Zoom category's key commands (p. 1573), which the project window has too.
		for (const char* action : {"in", "out", "full", "undo", "redo"})
			if (command == std::string("zoom.") + action)
				return action;
		return std::nullopt;
	}

	std::optional<std::string> AudioPartEditor::zoomVerticalAction(const std::string& command)
	{
		if (command == "zoom.inVertically")
			return "inVertically";
		if (command == "zoom.outVertically")
			return "outVertically";
		return std::nullopt;
	}

	bool AudioPartEditor::canZoom(const std::string& action) const
	{
		if (action == "undo")
			return !m_zoomUndo.empty();
		if (action == "redo")
			return !m_zoomRedo.empty();
		return !m_view.empty();
	}

	// Zoom In and Out around the middle of what shows (the editor has no cursor of its own), Zoom Full, Zoom In and Out
	// Vertically, and Undo and Redo Zoom through the zoom history.
	void AudioPartEditor::zoom(const std::string& action)
	{
		if (!canZoom(action))
			return;
		if (action == "undo" || action == "redo")
		{
			auto& from = action == "undo" ? m_zoomUndo : m_zoomRedo;
			auto& to = action == "undo" ? m_zoomRedo : m_zoomUndo;
			const ZoomState now = zoomState();
			const ZoomState shown = from.back();
			from.pop_back();
			to.push_back(now);
			m_laneZoom = shown.laneZoom;
			showRange(shown.from, 0.0, shown.length);
			render();
			setLanesScroll(shown.scrollTop);
		}
		else if (action == "full")
		{
			zoomStep(m_zoom.from(), 0.0, std::numeric_limits<double>::max()); // clamped to the whole range
		}
		else if (action == "inVertically" || action == "outVertically")
		{
			zoomVertically(action == "inVertically" ? g_verticalZoomStep : 1.0 / g_verticalZoomStep);
		}
		else
		{
			zoomAround(action == "in" ? 0.5 : 2.0, m_zoom.from() + (m_zoom.length() / 2.0), 0.5);
		}
	}

	void AudioPartEditor::wheel(Rml::Event& event)
	{
		Rml::Element* root = m_root.get();
		Rml::Element* display = root != nullptr ? root->QuerySelector(".ape-display") : nullptr;
		const Rml::Element* ruler = root != nullptr ? root->QuerySelector(".ape-ruler") : nullptr;
		const Rml::Element* target = event.GetTargetElement();
		const bool overDisplay = display != nullptr && inside(target, display);
		// Show Part Borders' markers lie over the ruler and count as it.
		const bool overRuler = ruler != nullptr && (inside(target, ruler) || target->IsClassSet("ape-part-border"));
		const bool control = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
		const bool shift = event.GetParameter("shift_key", 0) != 0;
		// The plain wheel scrolls the lanes vertically.
		if ((!overDisplay && !overRuler) || (!control && !shift) || display == nullptr)
			return;
		const float turned = wheelLines(event);
		const double length = m_zoom.length();
		if (control && shift)
		{
			// The lanes' heights, as Ctrl (Cmd) - Shift and the wheel do in the project window (p. 101).
			zoomVertically(std::pow(g_verticalZoomStep, -turned));
		}
		else if (control)
		{
			// Around the time under the mouse.
			const Rml::Vector2f origin = display->GetAbsoluteOffset(Rml::BoxArea::Padding);
			const float width = std::max(display->GetBox().GetSize(Rml::BoxArea::Padding).x, 1.0F);
			const double fraction = std::clamp((event.GetParameter("mouse_x", 0.0F) - origin.x) / width, 0.0F, 1.0F);
			zoomAround(
				std::pow(TimelineZoom<double>::g_wheelZoom, turned), m_zoom.from() + (fraction * length), fraction);
		}
		else
		{
			showRange(m_zoom.from() + (turned * TimelineZoom<double>::g_wheelScroll * length), 0.0, length);
		}
		event.StopPropagation();
	}

	void AudioPartEditor::render()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr || !m_view.contains("parts"))
			return;
		setInner(root->QuerySelector(".editor-parts"), partsRml());
		placeParts();

		const int count = lanes();
		std::string lanesRml;
		for (int lane = 0; lane < count; ++lane)
			lanesRml += R"(<div class="ape-lane" lane=")" + std::to_string(lane) + R"("/>)";
		Rml::Element* laneList = root->QuerySelector(".ape-lanes");
		setInner(laneList, lanesRml);
		if (laneList != nullptr)
			for (int lane = 0; lane < laneList->GetNumChildren(); ++lane)
				place(*laneList->GetChild(lane), m_zoom.from(), m_zoom.to(), lane);
		Rml::Element* display = root->QuerySelector(".ape-display");
		if (display != nullptr)
			display->SetProperty(Rml::PropertyId::Height, dp(count * laneHeight()));

		Rml::Element* events = root->QuerySelector(".ape-events");
		if (events != nullptr)
		{
			renderEvents(*events);
			for (int i = 0; i < events->GetNumChildren(); ++i)
				if (const Event* found = eventOf(events->GetChild(i)))
				{
					place(*events->GetChild(i), found->shownStart, found->shownEnd, found->lane);
					setClass(events->GetChild(i), "selected", selected(*found));
					setClass(events->GetChild(i), "muted", found->mute);
					setClass(events->GetChild(i), "outside", found->outside);
					setClass(events->GetChild(i), "locked", found->locked);
					const bool otherPart = found->part != m_view.value("activePart", uint64_t{0});
					setClass(events->GetChild(i), "other-part", otherPart);
					setClass(events->GetChild(i), "clipped-start", found->shownStart > found->start);
					setClass(events->GetChild(i), "clipped-end", found->shownEnd < found->end);
					Rml::Element* element = events->GetChild(i);
					if (found->color.empty())
						element->RemoveAttribute("color");
					else
						element->SetAttribute("color", found->color);
					// Event colors are user data. Selection and dimmed states keep the theme's look, as in the
					// other editors; the attribute still reports the effective color in those states.
					if (!found->color.empty() && !selected(*found) && !found->mute && found->editable &&
						!found->outside && (!m_partBorders || !otherPart))
						element->SetProperty("background-color", found->color);
					else
						element->RemoveProperty("background-color");
				}
		}
		m_aheadEvents.clear();
		moveAgain(true); // a render while a move drags, as when the selection comes back, keeps showing it
		if (m_waveforms && display != nullptr)
		{
			const double width = display->GetClientWidth() / dpRatio();
			std::vector<double> tops;
			for (int lane = 0; lane <= count; ++lane)
				tops.push_back(lane * laneHeight());
			if (width > 0.0)
				m_waveforms->show(
					{m_zoom.from(), m_zoom.length() / width, 0.0, tops, width, count * laneHeight(), dpRatio()});
		}
		renderRuler();
		placeCursor();
		Rml::ElementList eventElements;
		root->QuerySelectorAll(eventElements, ".ape-event");
		for (Rml::Element* element : eventElements)
			setClass(element, "narrow", element->GetBox().GetSize(Rml::BoxArea::Border).x < 18.0F * dpRatio());
		renderSolo();
		showAutoScroll();
		showTrackLoop(*root, m_view, projectTime(m_project, m_userFrames.framesPerSecond()), rulerFormat());
		showLinkCursors();
		renderColors();
		resizeAgain();
		renderResize();
		renderRectangle();
		renderRange();
		renderVolumes();
		setClass(root->QuerySelector(".ape-combine-selection"), "checked", m_combine);
		if (Rml::Context* context = root->GetContext())
			context->RequestNextUpdate(0);
	}

	// The events' elements in m_events' order, made again only when the events or what the part editing mode reaches
	// change: the selection only changes classes, so that a press that selects keeps the element under the mouse. A
	// move's pressed element always stays: it is RmlUi's drag element, and when that goes RmlUi drops the drag without
	// a dragend (Context::OnElementDetach), so that the move would get no more of its events.
	void AudioPartEditor::renderEvents(Rml::Element& events)
	{
		std::string shown;
		for (const Event& event : m_events)
			shown +=
				std::to_string(event.part) + ' ' + std::to_string(event.id) + (event.editable ? "\n" : " inactive\n");
		Rml::ElementDocument* document = events.GetOwnerDocument();
		if (shown == m_shownEvents || document == nullptr)
			return;
		m_shownEvents = std::move(shown);

		Rml::Element* kept = nullptr;
		uint64_t keptId = 0;
		if ((moving() || resizing()) && m_pressed)
		{
			keptId = m_pressed->id;
			for (int i = 0; i < events.GetNumChildren() && kept == nullptr; ++i)
				if (idAttribute(*events.GetChild(i), "event") == keptId)
					kept = events.GetChild(i);
		}
		for (int i = events.GetNumChildren() - 1; i >= 0; --i)
			if (events.GetChild(i) != kept)
				events.RemoveChild(events.GetChild(i));
		bool afterKept = kept == nullptr;
		for (const Event& event : m_events)
		{
			if (kept != nullptr && event.id == keptId)
			{
				kept->SetAttribute("part", std::to_string(event.part));
				afterKept = true;
				continue;
			}
			Rml::ElementPtr element = document->CreateElement("div");
			element->SetClass("ape-event", true);
			element->SetClass("inactive", !event.editable);
			element->SetAttribute("part", std::to_string(event.part));
			element->SetAttribute("event", std::to_string(event.id));
			if (event.editable)
				element->SetInnerRML(R"(<div class="ape-resize-handle" edge="start"/>)"
									 R"(<div class="ape-resize-handle" edge="end"/>)");
			if (afterKept)
				events.AppendChild(std::move(element));
			else
				events.InsertBefore(std::move(element), kept);
		}
	}

	void AudioPartEditor::makeColorMenu()
	{
		Rml::Element* root = m_root.get();
		Rml::ElementDocument* document = root->GetOwnerDocument();
		Rml::Element* button = root->QuerySelector(".ape-colors");
		if (document == nullptr || button == nullptr)
			return;
		Rml::Element* palette = document->AppendChild(document->CreateElement("menu"));
		palette->SetId("ape-color-menu-" + m_name);
		m_colorPalette = palette->GetObserverPtr();
		button->SetId("ape-select-color-" + m_name);
		button->SetAttribute("menu", palette->GetId());
		m_colorMenu = std::make_unique<ColorMenu>(
			m_binding, m_strings, *button, *palette, [this]() -> const Json& { return m_project; },
			[this]
			{
				std::vector<uint64_t> ids;
				for (const Event* each : selectedEvents())
					if (each->editable)
						ids.push_back(each->id);
				return ids;
			});
	}

	void AudioPartEditor::renderColors()
	{
		if (!m_root)
			return;
		Rml::Element* button = m_root->QuerySelector(".ape-colors");
		if (button == nullptr)
			return;
		const std::vector<const Event*> events = selectedEvents();
		if (std::any_of(events.begin(), events.end(), [](const Event* each) { return each->editable; }))
			button->RemoveAttribute("disabled");
		else
			button->SetAttribute("disabled", "");
	}

	// The info line (p. 698): the first selected event's start, end and length in the ruler's format and volume in dB;
	// .multiple with several events selected. A selection range shows its Range Start, Range End and Range Length
	// instead (p. 286), which reading them changes (pp. 287-288); the volume is unavailable then.
	void AudioPartEditor::renderInfo()
	{
		Rml::Element* line = m_root.get()->QuerySelector(".ape-info");
		if (line == nullptr)
			return;
		const TimeContext time = projectTime(m_project, m_userFrames.framesPerSecond());
		const TimeFormat format = rulerFormat();
		const auto label = [this, line](const char* field, const char* id)
		{
			if (Rml::Element* shown = line->QuerySelector(std::string("[info-field=") + field + "] .info-label"))
			{
				const std::string text = Rml::StringUtilities::EncodeRml(m_strings.text(id));
				if (shown->GetInnerRML() != text)
					shown->SetInnerRML(text);
			}
		};
		if (m_range)
		{
			setClass(line, "empty", false);
			setClass(line, "multiple", false);
			const std::map<std::string, std::string> texts = {{"start", formatTime(format, m_range->start, time)},
				{"end", formatTime(format, m_range->end, time)},
				{"length", formatLength(format, m_range->start, m_range->end, time)}};
			for (const auto& [field, text] : texts)
				if (Rml::Element* display = line->QuerySelector("textdisplay[field=" + field + "]");
					display != nullptr && attribute(*display, "value") != text)
					display->SetAttribute("value", text);
			label("start", "infoLine.rangeStart");
			label("end", "infoLine.rangeEnd");
			label("length", "infoLine.rangeLength");
			setClass(line->QuerySelector("[info-field=volume]"), "unavailable", true);
			return;
		}
		label("start", "infoLine.start");
		label("end", "infoLine.end");
		label("length", "infoLine.length");
		setClass(line->QuerySelector("[info-field=volume]"), "unavailable", false);
		const std::vector<const Event*> events = selectedEvents();
		setClass(line, "empty", events.empty());
		setClass(line, "multiple", events.size() > 1);
		if (events.empty())
			return;
		const Event& first = *events.front();
		const std::map<std::string, std::string> texts = {{"start", formatTime(format, first.start, time)},
			{"end", formatTime(format, first.end, time)},
			{"length", formatLength(format, first.start, first.end, time)},
			{"volume", widgets::format(static_cast<float>(first.volume), 2)}};
		for (const auto& [field, text] : texts)
			if (Rml::Element* display = line->QuerySelector("textdisplay[field=" + field + "]");
				display != nullptr && attribute(*display, "value") != text)
				display->SetAttribute("value", text);
	}

	TimeFormat AudioPartEditor::rulerFormat() const
	{
		return m_rulerFormat.value_or(m_primaryFormat.value_or(TimeFormat::BarsBeats));
	}

	bool AudioPartEditor::rectangleGesture() const
	{
		return m_gesture == Gesture::SelectRectangle || m_gesture == Gesture::MuteRectangle ||
			m_gesture == Gesture::ZoomRectangle;
	}

	void AudioPartEditor::startRectangle(bool mute, bool add)
	{
		Rml::Element* display = m_root->QuerySelector(".ape-display");
		if (display == nullptr)
			return;
		m_gesture = mute ? Gesture::MuteRectangle : Gesture::SelectRectangle;
		m_rectangleBase = add ? m_selection : std::vector<uint64_t>{};
		m_rectangleStart = {at(m_pressedMouse).first,
			(m_pressedMouse.y - display->GetAbsoluteOffset(Rml::BoxArea::Padding).y) / dpRatio()};
		m_draggedTo = m_pressedMouse;
	}

	// The press follows the content through layout and scroll changes. Both corners are clipped to the lanes' client
	// area, so that a rectangle selects only the visible boxes, including what the part lets play of an event.
	std::pair<Rml::Vector2f, Rml::Vector2f> AudioPartEditor::rectangleBounds() const
	{
		Rml::Element* root = m_root.get();
		Rml::Element* display = root != nullptr ? root->QuerySelector(".ape-display") : nullptr;
		Rml::Element* body = root != nullptr ? root->QuerySelector(".ape-body") : nullptr;
		if (display == nullptr || body == nullptr)
			return {};
		const Rml::Vector2f origin = display->GetAbsoluteOffset(Rml::BoxArea::Padding);
		const Rml::Vector2f size = display->GetBox().GetSize(Rml::BoxArea::Padding);
		const Rml::Vector2f client = body->GetAbsoluteOffset(Rml::BoxArea::Padding);
		const Rml::Vector2f from(std::max(origin.x, client.x), std::max(origin.y, client.y));
		const Rml::Vector2f to(std::max(from.x, std::min(origin.x + size.x, client.x + body->GetClientWidth())),
			std::max(from.y, std::min(origin.y + size.y, client.y + body->GetClientHeight())));
		const float x0 = std::clamp(
			origin.x + (static_cast<float>((m_rectangleStart.first - m_zoom.from()) / m_zoom.length()) * size.x),
			from.x, to.x);
		const float y0 = std::clamp(origin.y + (static_cast<float>(m_rectangleStart.second) * dpRatio()), from.y, to.y);
		const float x1 = std::clamp(m_draggedTo.x, from.x, to.x);
		const float y1 = std::clamp(m_draggedTo.y, from.y, to.y);
		return {{std::min(x0, x1), std::min(y0, y1)}, {std::max(x0, x1), std::max(y0, y1)}};
	}

	std::pair<Rml::Vector2f, Rml::Vector2f> AudioPartEditor::compBounds() const
	{
		Rml::Element* root = m_root.get();
		Rml::Element* display = root != nullptr ? root->QuerySelector(".ape-display") : nullptr;
		Rml::Element* body = root != nullptr ? root->QuerySelector(".ape-body") : nullptr;
		if (display == nullptr || body == nullptr)
			return {};
		const Rml::Vector2f origin = display->GetAbsoluteOffset(Rml::BoxArea::Padding);
		const Rml::Vector2f size = display->GetBox().GetSize(Rml::BoxArea::Padding);
		const Rml::Vector2f client = body->GetAbsoluteOffset(Rml::BoxArea::Padding);
		const Rml::Vector2f from(std::max(origin.x, client.x), std::max(origin.y, client.y));
		const Rml::Vector2f to(std::max(from.x, std::min(origin.x + size.x, client.x + body->GetClientWidth())),
			std::max(from.y, std::min(origin.y + size.y, client.y + body->GetClientHeight())));
		const double pressed = snap(m_compStart);
		const double now = snap(at(m_draggedTo).first);
		const double rangeStart = std::min(pressed, now);
		const double rangeEnd = std::max(pressed, now);
		const float x0 = origin.x + (static_cast<float>((rangeStart - m_zoom.from()) / m_zoom.length()) * size.x);
		const float x1 = origin.x + (static_cast<float>((rangeEnd - m_zoom.from()) / m_zoom.length()) * size.x);
		const float ratio = dpRatio();
		const float y0 = origin.y + (static_cast<float>(m_compLane) * static_cast<float>(laneHeight()) * ratio);
		const float y1 = y0 + (static_cast<float>(laneHeight()) * ratio);
		return {{std::clamp(x0, from.x, to.x), std::clamp(y0, from.y, to.y)},
			{std::clamp(x1, from.x, to.x), std::clamp(y1, from.y, to.y)}};
	}

	void AudioPartEditor::renderRectangle()
	{
		Rml::Element* root = m_root.get();
		Rml::Element* display = root != nullptr ? root->QuerySelector(".ape-display") : nullptr;
		Rml::Element* rectangle = display != nullptr ? display->QuerySelector(".ape-rectangle") : nullptr;
		if (rectangle == nullptr)
			return;
		const bool comp = m_gesture == Gesture::Comp;
		const bool shown = (rectangleGesture() || comp) && m_dragged;
		setClass(rectangle, "shown", shown);
		if (!shown)
			return;
		const auto [from, to] = comp ? compBounds() : rectangleBounds();
		const Rml::Vector2f origin = display->GetAbsoluteOffset(Rml::BoxArea::Padding);
		rectangle->SetProperty(Rml::PropertyId::Left, dp((from.x - origin.x) / dpRatio()));
		rectangle->SetProperty(Rml::PropertyId::Top, dp((from.y - origin.y) / dpRatio()));
		rectangle->SetProperty(Rml::PropertyId::Width, dp((to.x - from.x) / dpRatio()));
		rectangle->SetProperty(Rml::PropertyId::Height, dp((to.y - from.y) / dpRatio()));
	}

	void AudioPartEditor::renderRange()
	{
		Rml::Element* range = m_root ? m_root->QuerySelector(".ape-range") : nullptr;
		if (range != nullptr)
		{
			const bool shown = m_range.has_value() && !m_parts.empty();
			setClass(range, "shown", shown);
			if (shown)
			{
				const Range& r = *m_range;
				const double top = r.topLane * laneHeight();
				const double bottom = (r.bottomLane + 1) * laneHeight();
				range->SetProperty(Rml::PropertyId::Left, percent((r.start - m_zoom.from()) / m_zoom.length() * 100.0));
				range->SetProperty(Rml::PropertyId::Width, percent((r.end - r.start) / m_zoom.length() * 100.0));
				range->SetProperty(Rml::PropertyId::Top, dp(top));
				range->SetProperty(Rml::PropertyId::Height, dp(bottom - top));
			}
		}
		renderInfo();
		renderNudge();
	}

	std::pair<double, double> AudioPartEditor::displayPoint(Rml::Vector2f mouse) const
	{
		Rml::Element* display = m_root ? m_root->QuerySelector(".ape-display") : nullptr;
		if (display == nullptr)
			return {0.0, 0.0};
		const Rml::Vector2f origin = display->GetAbsoluteOffset(Rml::BoxArea::Padding);
		const double ratio = dpRatio() > 0.0F ? dpRatio() : 1.0;
		return {(mouse.x - origin.x) / ratio, (mouse.y - origin.y) / ratio};
	}

	double AudioPartEditor::displayWidthDp() const
	{
		Rml::Element* display = m_root ? m_root->QuerySelector(".ape-display") : nullptr;
		if (display == nullptr)
			return 0.0;
		const double ratio = dpRatio() > 0.0F ? dpRatio() : 1.0;
		return display->GetBox().GetSize(Rml::BoxArea::Padding).x / ratio;
	}

	bool AudioPartEditor::upperHalf(int lane, Rml::Vector2f mouse) const
	{
		const double y = displayPoint(mouse).second;
		const double top = lane * laneHeight();
		return y >= top && y < top + (laneHeight() / 2.0);
	}

	void AudioPartEditor::startRange(Rml::Event& event)
	{
		m_pressed.reset();
		m_pressedMouse = {event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
		m_draggedTo = m_pressedMouse;
		m_dragged = false;
		m_rangePress = std::max(0.0, snap(at(event).first));
		m_rangeLane = std::clamp(at(event).second, 0, std::max(0, lanes() - 1));
		m_range = Range{m_rangePress, m_rangePress, m_rangeLane, m_rangeLane};
		m_gesture = Gesture::Range;
		if (!m_selection.empty())
			select({});
		renderRange();
	}

	void AudioPartEditor::updateRange(Rml::Vector2f mouse)
	{
		if (!m_range)
			return;
		const auto [seconds, lane] = at(mouse);
		const double end = std::max(0.0, snap(seconds));
		const int atLane = std::clamp(lane, 0, std::max(0, lanes() - 1));
		m_range->start = std::min(m_rangePress, end);
		m_range->end = std::max(m_rangePress, end);
		m_range->topLane = std::min(m_rangeLane, atLane);
		m_range->bottomLane = std::max(m_rangeLane, atLane);
	}

	void AudioPartEditor::finishRange(const Rml::Event& event)
	{
		m_draggedTo = {event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
		updateRange(m_draggedTo);
		listen(false);
		m_gesture = Gesture::None;
		renderRange();
	}

	std::map<uint64_t, std::pair<int64_t, int64_t>> AudioPartEditor::rangedSelection() const
	{
		std::map<uint64_t, std::pair<int64_t, int64_t>> sections;
		if (!m_range || m_range->end <= m_range->start)
			return sections;
		for (const Event& each : m_events)
		{
			if (!each.editable || each.lane < m_range->topLane || each.lane > m_range->bottomLane)
				continue;
			const double from = std::max(each.shownStart, m_range->start);
			const double to = std::min(each.shownEnd, m_range->end);
			if (!(to > from))
				continue;
			const auto first = static_cast<double>(each.offset);
			const double last = first + static_cast<double>(each.length);
			const auto frame = [&](double seconds)
			{
				return static_cast<int64_t>(
					std::llround(std::clamp(clipFrameAt(each, seconds - each.start), first, last)));
			};
			const int64_t start = from <= each.shownStart ? each.offset : frame(from);
			const int64_t end = to >= each.shownEnd ? each.offset + each.length : frame(to);
			if (end > start)
				sections[each.id] = {start, end};
		}
		return sections;
	}

	// The editable events on the range's lanes that it touches; a click's range of no length takes the events at it.
	void AudioPartEditor::selectRange()
	{
		if (!m_range)
			return;
		const Range range = *m_range;
		std::vector<uint64_t> ids;
		for (const Event& each : m_events)
		{
			if (!each.editable || each.lane < range.topLane || each.lane > range.bottomLane)
				continue;
			const bool hit = range.end > range.start ? each.shownEnd > range.start && each.shownStart < range.end
													 : each.shownStart <= range.start && range.start < each.shownEnd;
			if (hit)
				ids.push_back(each.id);
		}
		select(std::move(ids));
	}

	void AudioPartEditor::renderVolumes()
	{
		auto* lines = dynamic_cast<FadeLines*>(m_volumeElement.get());
		Rml::Element* root = m_root.get();
		const Rml::Element* display = root != nullptr ? root->QuerySelector(".ape-display") : nullptr;
		if (lines == nullptr || display == nullptr)
			return;
		const double width = displayWidthDp();
		if (!(width > 0.0) || m_parts.empty())
		{
			lines->setLanes({});
			if (m_waveforms)
				m_waveforms->setVolumes({});
			return;
		}
		lines->SetAttribute("start", m_zoom.from());
		lines->SetAttribute("scale", m_zoom.length() / width);
		const int count = lanes();
		std::vector<FadeLines::Lane> fadeLanes;
		fadeLanes.reserve(static_cast<size_t>(count));
		for (int lane = 0; lane < count; ++lane)
			fadeLanes.push_back({static_cast<float>(laneHeight()), {}, {}, {}, {}});
		std::map<uint64_t, VolumeLine> volumes;
		for (const Event& event : m_events)
		{
			if (!(event.timeRate > 0.0) || event.lane < 0 || event.lane >= count)
				continue;
			const bool dragging = m_gesture == Gesture::Curve && m_curveEvent == event.id;
			const std::vector<engine::VolumePoint>& curve = dragging ? m_curvePreview : event.volumeCurve;
			if (curve.empty() && event.volume == 0.0 && !dragging)
				continue;
			VolumeLine line;
			line.start = event.shownStart;
			line.end = event.shownEnd;
			line.rate = event.timeRate;
			line.offset =
				event.offset + static_cast<int64_t>(std::llround((event.shownStart - event.start) * event.timeRate));
			line.gain = gain(event.volume);
			line.points = engine::gainPoints(curve);
			line.handles = selected(event);
			if (line.handles)
			{
				line.selected = selectedCurvePoints(event.id, curve);
				if (dragging && m_curveBend)
					line.bend = m_curveBend;
				else if (m_bendShown.first == event.id)
					line.bend = m_bendShown.second;
			}
			fadeLanes.at(static_cast<size_t>(event.lane)).volumes.push_back(line);
			volumes[event.id] = std::move(line);
		}
		lines->setLanes(std::move(fadeLanes));
		if (m_waveforms)
			m_waveforms->setVolumes(std::move(volumes));
	}

	VolumeCurveEvent AudioPartEditor::curveEvent(const Event& event)
	{
		return VolumeCurveEvent{
			event.start, event.shownStart, event.shownEnd, event.offset, event.length, event.timeRate, event.volume};
	}

	VolumeCurvePlace AudioPartEditor::curvePlace(const Event& event) const
	{
		const double width = displayWidthDp();
		return VolumeCurvePlace{event.lane * laneHeight(), (event.lane + 1) * laneHeight(), m_zoom.from(),
			width > 0.0 ? m_zoom.length() / width : 0.0};
	}

	void AudioPartEditor::curveDown(const Event& pressed, bool ctrl, bool shift)
	{
		const VolumeCurvePlace place = curvePlace(pressed);
		if (!(place.secondsPerDp > 0.0) || !(pressed.timeRate > 0.0))
			return;
		const VolumeCurveEvent wire = curveEvent(pressed);
		if (!selected(pressed))
			select({pressed.id});
		m_curveEvent = pressed.id;
		m_curveShift = shift;
		m_curveBase = pressed.volumeCurve;
		m_curvePreview = m_curveBase;
		m_curvePressDp = displayPoint(m_pressedMouse);
		m_drawnCurve.clear();
		m_curvePoint = ctrl ? std::nullopt
							: volumeCurvePointAt(wire, place, m_curveBase, m_curvePressDp.first, m_curvePressDp.second);
		m_curveBend =
			ctrl || m_curvePoint ? std::nullopt : bendAt(pressed, m_curvePressDp.first, m_curvePressDp.second);
		if (ctrl)
		{
			m_drawnCurve.emplace_back(m_curvePressDp);
			m_curvePreview = volumeCurveDrawn(wire, place, m_curveBase, m_drawnCurve);
		}
		else if (!m_curvePoint && !m_curveBend)
		{
			m_curvePreview.push_back(volumeCurveNewPoint(wire, place, m_curvePressDp.first, m_curvePressDp.second));
			std::stable_sort(m_curvePreview.begin(), m_curvePreview.end(),
				[](const engine::VolumePoint& a, const engine::VolumePoint& b) { return a.position < b.position; });
		}
		m_gesture = Gesture::Curve;
		renderVolumes();
	}

	void AudioPartEditor::curveMove(Rml::Vector2f mouse)
	{
		if (m_curveEvent == 0 || m_gesture != Gesture::Curve)
			return;
		const auto found = std::find_if(
			m_events.begin(), m_events.end(), [this](const Event& each) { return each.id == m_curveEvent; });
		if (found == m_events.end() || !found->editable || !(found->timeRate > 0.0))
			return;
		const Event& event = *found;
		const VolumeCurvePlace place = curvePlace(event);
		if (!(place.secondsPerDp > 0.0))
			return;
		const VolumeCurveEvent wire = curveEvent(event);
		const auto point = displayPoint(mouse);
		if (m_curveBend)
		{
			// Up bends the line between the points upwards, down downwards: half the lane's height for half the bend
			// (reference manual p. 400).
			const double dy = point.second - m_curvePressDp.second;
			const double height = place.bottom - place.top;
			m_curvePreview = m_curveBase;
			if (*m_curveBend + 1 < m_curvePreview.size())
			{
				engine::VolumePoint& start = m_curvePreview[*m_curveBend];
				const double falls = m_curvePreview[*m_curveBend + 1].volume < start.volume ? -1.0 : 1.0;
				start.curve = std::clamp(start.curve - (height > 0.0 ? falls * 2.0 * dy / height : 0.0), -1.0, 1.0);
			}
			renderVolumes();
			return;
		}
		if (!m_drawnCurve.empty())
		{
			volumeCurveDrawTo(m_drawnCurve, wire, place, point.first, point.second, false);
			m_curvePreview = volumeCurveDrawn(wire, place, m_curveBase, m_drawnCurve);
		}
		else
		{
			const double dx = point.first - m_curvePressDp.first;
			const double dy = point.second - m_curvePressDp.second;
			m_curvePreview = m_curveBase;
			if (m_curvePoint && *m_curvePoint < m_curvePreview.size())
				m_curvePreview[*m_curvePoint] = volumeCurveMovedPoint(wire, place, m_curveBase[*m_curvePoint], dx, dy);
			else
				m_curvePreview.push_back(
					volumeCurveNewPoint(wire, place, m_curvePressDp.first + dx, m_curvePressDp.second + dy));
			std::stable_sort(m_curvePreview.begin(), m_curvePreview.end(),
				[](const engine::VolumePoint& a, const engine::VolumePoint& b) { return a.position < b.position; });
		}
		renderVolumes();
	}

	void AudioPartEditor::curveUp(Rml::Vector2f mouse)
	{
		const uint64_t id = m_curveEvent;
		if (id == 0)
			return;
		const auto found =
			std::find_if(m_events.begin(), m_events.end(), [id](const Event& each) { return each.id == id; });
		std::vector<engine::VolumePoint> curve = m_curvePreview;
		if (found != m_events.end() && found->editable && found->timeRate > 0.0)
		{
			const VolumeCurvePlace place = curvePlace(*found);
			if (place.secondsPerDp > 0.0)
			{
				const VolumeCurveEvent wire = curveEvent(*found);
				const auto point = displayPoint(mouse);
				if (!m_drawnCurve.empty())
				{
					volumeCurveDrawTo(m_drawnCurve, wire, place, point.first, point.second, true);
					curve = volumeCurveDrawn(wire, place, m_curveBase, m_drawnCurve);
				}
				else if (m_dragged)
				{
					curveMove(mouse);
					curve = m_curvePreview;
				}
				else
				{
					curve = m_curvePoint || m_curveBend ? m_curveBase : m_curvePreview;
				}
			}
		}
		const bool changed = curve != m_curveBase;
		// A click on a point selects it, with Shift adds it to the selected ones or takes it out again (p. 400).
		if (!changed && m_curvePoint && *m_curvePoint < m_curveBase.size() && found != m_events.end())
		{
			const engine::VolumePoint& clicked = m_curveBase[*m_curvePoint];
			if (m_curveSelected != id || !m_curveShift)
				m_curvePoints.clear();
			m_curveSelected = id;
			if (const auto at = std::find(m_curvePoints.begin(), m_curvePoints.end(), clicked);
				at != m_curvePoints.end())
				m_curvePoints.erase(at);
			else
				m_curvePoints.push_back(clicked);
		}
		m_curveEvent = 0;
		m_curvePreview.clear();
		m_curveBase.clear();
		m_curvePoint.reset();
		m_curveBend.reset();
		m_curveShift = false;
		m_drawnCurve.clear();
		if (changed)
			edit(m_strings.text("undo.changeVolumeCurve"),
				Json::array({{{"command", "audioEvent.setVolumeCurve"},
					{"parameters", {{"event", id}, {"points", engine::toJson(curve)}}}}}));
		renderVolumes();
	}

	std::vector<size_t> AudioPartEditor::selectedCurvePoints(
		uint64_t event, const std::vector<engine::VolumePoint>& curve) const
	{
		std::vector<size_t> points;
		if (event != m_curveSelected || std::find(m_selection.begin(), m_selection.end(), event) == m_selection.end())
			return points;
		for (size_t i = 0; i < curve.size(); ++i)
			if (std::find(m_curvePoints.begin(), m_curvePoints.end(), curve[i]) != m_curvePoints.end())
				points.push_back(i);
		return points;
	}

	std::optional<size_t> AudioPartEditor::bendAt(const Event& event, double x, std::optional<double> y) const
	{
		if (!(event.timeRate > 0.0) || !selected(event))
			return std::nullopt;
		const VolumeCurveEvent wire = curveEvent(event);
		const VolumeCurvePlace place = curvePlace(event);
		if (!(place.secondsPerDp > 0.0))
			return std::nullopt;
		const std::vector<engine::VolumePoint>& curve = event.volumeCurve;
		const auto seconds = [&wire](double position)
		{ return wire.start + ((position - static_cast<double>(wire.offset)) / wire.timeRate); };
		const auto dp = [&place](double at) { return (at - place.viewStart) / place.secondsPerDp; };
		for (size_t i = 0; i + 1 < curve.size(); ++i)
		{
			const double left = seconds(static_cast<double>(curve[i].position));
			const double right = seconds(static_cast<double>(curve[i + 1].position));
			if (left < wire.shownStart || right > wire.shownEnd || x <= dp(left) || x >= dp(right))
				continue;
			if (curve[i].volume == curve[i + 1].volume)
				return std::nullopt; // a level line has nothing to bend
			if (!y)
				return i;
			const double middle = static_cast<double>(curve[i].position + curve[i + 1].position) / 2.0;
			const double fraction = std::clamp(
				gain(event.volume) * engine::curveGain(engine::gainPoints(curve), middle) / g_volumeLineTop, 0.0, 1.0);
			const double height = place.bottom - place.top;
			if (std::abs(x - dp(seconds(middle))) <= g_curvePointReach &&
				std::abs(*y - (place.bottom - (fraction * height))) <= g_curvePointReach)
				return i;
			return std::nullopt;
		}
		return std::nullopt;
	}

	void AudioPartEditor::showBendHandle(Rml::Vector2f mouse)
	{
		std::pair<uint64_t, std::optional<size_t>> bend{0, std::nullopt};
		if (m_root)
		{
			const auto [seconds, lane] = at(mouse);
			const auto point = displayPoint(mouse);
			for (const Event& event : m_events)
				if (selected(event) && event.lane == lane && event.shownStart <= seconds && seconds <= event.shownEnd)
					if (const auto found = bendAt(event, point.first, std::nullopt))
					{
						bend = {event.id, found};
						break;
					}
		}
		if (bend == m_bendShown)
			return;
		m_bendShown = bend;
		renderVolumes();
	}

	std::vector<engine::VolumePoint> AudioPartEditor::sentCurve(
		uint64_t event, const std::vector<engine::VolumePoint>& read) const
	{
		const std::string key = std::to_string(event);
		const Json* record = m_binding.shown(m_curveSteps, m_read);
		return record != nullptr && record->contains(key) ? engine::volumeCurveFromJson(record->at(key)) : read;
	}

	void AudioPartEditor::sendCurve(uint64_t event, const std::vector<engine::VolumePoint>& curve)
	{
		const Json points = engine::toJson(curve);
		m_binding.sendStep(0, m_curveSteps, m_strings.text("undo.changeVolumeCurve"),
			Json::array(
				{{{"command", "audioEvent.setVolumeCurve"}, {"parameters", {{"event", event}, {"points", points}}}}}),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && !result.ok())
					showRefusal(result.error);
			},
			{{std::to_string(event), points}});
	}

	bool AudioPartEditor::nudgeCurvePoints(const engine::SnapGrid& grid, engine::GridType type, int direction)
	{
		if (m_curveSelected == 0)
			return false;
		const auto found = std::find_if(
			m_events.begin(), m_events.end(), [this](const Event& each) { return each.id == m_curveSelected; });
		if (found == m_events.end())
		{
			m_curvePoints.clear();
			m_curveSelected = 0;
			return false;
		}
		const Event& event = *found;
		std::vector<engine::VolumePoint> curve = sentCurve(event.id, event.volumeCurve);
		const std::vector<size_t> points = selectedCurvePoints(event.id, curve);
		if (points.empty())
			return false;
		if (!(event.timeRate > 0.0))
			return true;
		// A step of the nudge grid at the first selected point, as events nudge by one at the selection's start
		// (reference manual pp. 258, 400), in the event's clip frames.
		const int64_t from = samples(
			event.start + (static_cast<double>(curve[points.front()].position - event.offset) / event.timeRate));
		const time::Position step = engine::gridStep(type, grid, from);
		const int64_t to = step.base == time::TimeBase::Linear
			? from + (direction * step.value)
			: grid.tempo.toSamples(
				  grid.tempo.toTicks(from, grid.sampleRate) + (direction * step.value), grid.sampleRate);
		// The selected points stop together, with the first and last inside the event, as events do.
		const int64_t frames =
			std::clamp<int64_t>(std::llround(static_cast<double>(to - from) / grid.sampleRate * event.timeRate),
				std::min<int64_t>(0, event.offset - curve[points.front()].position),
				std::max<int64_t>(0, event.offset + event.length - curve[points.back()].position));
		if (frames == 0)
			return true;
		m_curvePoints.clear();
		for (const size_t i : points)
		{
			curve[i].position += frames;
			m_curvePoints.push_back(curve[i]); // they stay selected for the next nudge
		}
		std::stable_sort(curve.begin(), curve.end(),
			[](const engine::VolumePoint& a, const engine::VolumePoint& b) { return a.position < b.position; });
		sendCurve(event.id, curve);
		return true;
	}

	bool AudioPartEditor::canRemove() const
	{
		if (m_curveSelected == 0)
			return false;
		const auto found = std::find_if(
			m_events.begin(), m_events.end(), [this](const Event& each) { return each.id == m_curveSelected; });
		return found != m_events.end() &&
			!selectedCurvePoints(found->id, sentCurve(found->id, found->volumeCurve)).empty();
	}

	void AudioPartEditor::removeSelected()
	{
		if (m_curveSelected == 0)
			return;
		const auto found = std::find_if(
			m_events.begin(), m_events.end(), [this](const Event& each) { return each.id == m_curveSelected; });
		if (found == m_events.end())
			return;
		const uint64_t id = found->id;
		const std::vector<engine::VolumePoint> sent = sentCurve(id, found->volumeCurve);
		const std::vector<size_t> points = selectedCurvePoints(id, sent);
		if (points.empty())
			return;
		std::vector<engine::VolumePoint> curve;
		for (size_t i = 0; i < sent.size(); ++i)
			if (!std::binary_search(points.begin(), points.end(), i))
				curve.push_back(sent[i]);
		m_curvePoints.clear();
		sendCurve(id, curve);
	}

	// The comp tool's release (p. 228): a click brings the take to the front; a drag comps the pressed lane's range
	// in the pressed event's part (or the active part), snapped to the project's grid.
	void AudioPartEditor::compUp(Rml::Vector2f mouse, bool moved)
	{
		if (!moved)
		{
			if (m_pressed)
				edit(m_strings.text("undo.toFront"),
					Json::array({{{"command", "event.toFront"}, {"parameters", {{"events", {m_pressed->id}}}}}}));
			return;
		}
		const double released = at(mouse).first;
		const int64_t start = samples(std::max(0.0, snap(std::min(m_compStart, released))));
		const int64_t end = samples(std::max(0.0, snap(std::max(m_compStart, released))));
		if (end <= start)
			return;
		const uint64_t id = m_pressed ? m_pressed->part : m_view.value("activePart", uint64_t{0});
		const auto part = m_parts.find(id);
		if (part == m_parts.end() || !part->second.editable)
			return;
		edit(m_strings.text("undo.comp"),
			Json::array({{{"command", "event.comp"},
				{"parameters",
					{{"track", part->second.track}, {"part", id}, {"lane", m_compLane}, {"start", start},
						{"end", end}}}}}));
	}

	// The time warp tool's release (pp. 1465-1466): Warp Grid makes the musical position the press snapped to play
	// where the mouse is released; Free Warp inserts a warp marker at the audio under the press that plays there.
	void AudioPartEditor::timeWarpUp(Rml::Vector2f mouse, bool moved)
	{
		const double released = at(mouse).first;
		if (m_warpMode == WarpMode::Free)
		{
			if (!m_pressed)
				return;
			edit(m_strings.text("undo.insertWarpMarker"),
				Json::array({{{"command", "audioEvent.addWarpMarker"},
					{"parameters",
						{{"event", m_pressed->id}, {"position", samples(m_warpPress)}, {"to", samples(released)}}}}}));
			return;
		}
		if (!moved)
			return; // a click warps nothing
		const TimeContext time = projectTime(m_project, m_userFrames.framesPerSecond());
		edit(m_strings.text("undo.timeWarp"),
			Json::array({{{"command", "tempo.warp"},
				{"parameters",
					{{"position", time.tempo.toTicks(snap(m_warpPress))}, {"to", samples(released)},
						{"follow", m_warpMode == WarpMode::GridFollow}}}}}));
	}

	void AudioPartEditor::releaseZoomRectangle(Rml::Event& event)
	{
		const bool moved = dragged(event);
		m_draggedTo = {event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
		const auto [from, to] = rectangleBounds();
		listen(false);
		m_gesture = Gesture::None;
		renderRectangle();
		if (!moved)
		{
			const double seconds = m_rectangleStart.first;
			zoomAround(m_zoomOut ? 2.0 : 0.5, seconds, (seconds - m_zoom.from()) / m_zoom.length());
			return;
		}
		const double start = at(from).first;
		const double end = at(to).first;
		const ZoomState before = zoomState();
		const double oldLaneZoom = m_laneZoom;
		const double ratio = dpRatio() > 0.0F ? dpRatio() : 1.0;
		Rml::Element* root = m_root.get();
		Rml::Element* display = root != nullptr ? root->QuerySelector(".ape-display") : nullptr;
		Rml::Element* body = root != nullptr ? root->QuerySelector(".ape-body") : nullptr;
		// With Zoom Tool Standard Mode: Horizontal Zooming Only off, the lanes it spans fill the body's height,
		// scrolled to its top (p. 101), also while they keep the height they have.
		const bool vertical = !m_zoomHorizontalOnly && body != nullptr && display != nullptr && to.y > from.y &&
			body->GetClientHeight() > 0.0F;
		double laneZoom = oldLaneZoom;
		double topDp = 0.0;
		if (vertical)
		{
			laneZoom =
				std::clamp(oldLaneZoom * (body->GetClientHeight() / (to.y - from.y)), g_minLaneZoom, g_maxLaneZoom);
			topDp = (from.y - display->GetAbsoluteOffset(Rml::BoxArea::Padding).y) / ratio;
		}
		bool changed = false;
		if (end > start)
			changed = showRange(start, 0.0, end - start);
		if (laneZoom != oldLaneZoom)
		{
			changed = true;
			m_laneZoom = laneZoom;
			render();
		}
		if (vertical)
		{
			setLanesScroll(topDp * (laneZoom / oldLaneZoom) * ratio);
			if (lanesScroll() != before.scrollTop)
				changed = true;
		}
		if (changed)
		{
			m_zoomUndo.push_back(before);
			m_zoomRedo.clear();
		}
	}

	void AudioPartEditor::releaseRectangle(Rml::Event& event)
	{
		const bool mute = m_gesture == Gesture::MuteRectangle;
		const bool moved = dragged(event);
		m_draggedTo = {event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
		const auto [from, to] = rectangleBounds();
		listen(false);
		m_gesture = Gesture::None;
		renderRectangle();
		if (!moved)
		{
			// A click still toggles the pressed event's mute. A drag mutes everything touched (p. 277), including
			// events already muted, without changing the selection. The click uses the event as it is now.
			if (mute && m_pressed)
			{
				const uint64_t id = m_pressed->id;
				for (const Event& each : m_events)
					if (each.id == id && each.editable)
						edit(m_strings.text("undo.mute"),
							Json::array({{{"command", "event.set"},
								{"parameters", {{"events", {each.id}}, {"mute", !each.mute}}}}}));
			}
			return;
		}
		std::vector<uint64_t> ids;
		Rml::ElementList elements;
		m_root->QuerySelectorAll(elements, ".ape-event");
		for (Rml::Element* element : elements)
		{
			const uint64_t id = idAttribute(*element, "event");
			const auto found =
				std::find_if(m_events.cbegin(), m_events.cend(), [id](const Event& each) { return each.id == id; });
			if (found == m_events.cend() || !found->editable)
				continue;
			const Rml::Vector2f corner = element->GetAbsoluteOffset(Rml::BoxArea::Border);
			const Rml::Vector2f size = element->GetBox().GetSize(Rml::BoxArea::Border);
			const bool touched =
				corner.x < to.x && corner.x + size.x > from.x && corner.y < to.y && corner.y + size.y > from.y;
			if (touched ||
				(!mute && std::find(m_rectangleBase.begin(), m_rectangleBase.end(), id) != m_rectangleBase.end()))
				ids.push_back(id);
		}
		if (mute)
		{
			if (!ids.empty())
				edit(m_strings.text("undo.mute"),
					Json::array({{{"command", "event.set"}, {"parameters", {{"events", ids}, {"mute", true}}}}}));
		}
		else
		{
			select(std::move(ids));
		}
	}

	bool AudioPartEditor::resizing() const
	{
		return m_gesture == Gesture::ResizeStart || m_gesture == Gesture::ResizeEnd;
	}

	void AudioPartEditor::clearResize()
	{
		++m_resizeEpoch;
		m_resizePending = false;
		m_resizeCommitted = false;
		m_resizeWanted = m_resizeAsked = m_resizePreview = Json::object();
		if (m_waveforms)
			m_waveforms->setEvents(m_waves);
	}

	Json AudioPartEditor::resizeParameters(Rml::Vector2f mouse) const
	{
		if (!m_pressed)
			return Json::object();
		Json ids = Json::array();
		for (const Event* each : selectedEvents())
			if (each->editable && !each->locked)
				ids.push_back(each->id);
		if (ids.empty())
			return Json::object();
		const bool start = m_gesture == Gesture::ResizeStart;
		const double edge = (start ? m_pressed->start : m_pressed->end) + m_pressedAhead.first;
		const double target = snap(at(mouse).first - m_resizeGrab, edge);
		return {{"events", ids}, {"edge", start ? "start" : "end"}, {"mode", m_sizingMode},
			{"delta", samples(target) - samples(edge)}, {"zeroCrossing", zeroCrossing()}};
	}

	void AudioPartEditor::resizeAgain()
	{
		if (!resizing() || !m_dragged || !m_pressed)
			return;
		if (!selected(*m_pressed))
		{
			cancel();
			return;
		}
		if (const Rml::Element* root = m_root.get())
			if (Rml::ElementDocument* document = root->GetOwnerDocument())
				document->UpdateDocument();
		m_resizeWanted = resizeParameters(m_draggedTo);
		askResize();
	}

	void AudioPartEditor::askResize()
	{
		if (m_resizePending || m_resizeWanted.empty() || !resizing() ||
			(m_resizeWanted == m_resizeAsked && m_resizeVersion == m_projectVersion))
			return;
		m_resizePending = true;
		m_resizeAsked = m_resizeWanted;
		m_resizeVersion = m_projectVersion;
		m_binding.send("event.previewResize", m_resizeAsked,
			[this, epoch = m_resizeEpoch, version = m_projectVersion, asked = m_resizeAsked,
				alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || epoch != m_resizeEpoch)
					return;
				m_resizePending = false;
				if (!resizing())
					return;
				if (version == m_projectVersion && asked == m_resizeWanted)
				{
					m_resizePreview = result.ok() ? result.value : Json::object();
					render();
				}
				askResize(); // intermediate pointer positions coalesce into the newest one
			});
	}

	void AudioPartEditor::renderResize()
	{
		if (!m_root || !m_resizePreview.contains("audioEvents"))
			return;
		const TimeContext time = projectTime(m_project, m_userFrames.framesPerSecond());
		std::vector<EventWaveforms::Event> waves = m_waves;
		Rml::ElementList elements;
		m_root->QuerySelectorAll(elements, ".ape-event");
		for (const Json& audio : m_resizePreview.at("audioEvents"))
		{
			const auto found = std::find_if(
				m_events.begin(), m_events.end(), [&](const Event& each) { return each.id == audio.at("id"); });
			if (found == m_events.end())
				continue;
			bool linear = false;
			for (const Json& track : m_project.at("tracks"))
				if (track.at("id") == found->track)
					linear = track.value("timeBase", std::string("musical")) == "linear";
			const auto position = audio.at("position").get<int64_t>();
			const double start =
				linear ? static_cast<double>(position) / time.sampleRate : time.tempo.toSeconds(position);
			const auto played = audio.find("playedLength");
			double length = 0.0;
			if (played != audio.end())
				length = played->get<double>() / time.sampleRate;
			else if (found->rate > 0.0)
				length = audio.at("length").get<double>() / found->rate;
			const double end = start + length;
			const Part& part = m_parts.at(found->part);
			double from = std::max(start, part.start);
			double to = std::min(end, part.end);
			const bool outside = to <= from;
			if (outside)
			{
				from = start;
				to = end;
			}
			for (Rml::Element* element : elements)
				if (idAttribute(*element, "event") == found->id)
				{
					place(*element, from, to, found->lane);
					setClass(element, "outside", outside);
				}
			const double waveRate = length > 0.0 ? audio.at("length").get<double>() / length : found->rate;
			for (EventWaveforms::Event& wave : waves)
				if (wave.id == found->id)
				{
					wave.time = {from, to - from};
					wave.offset = audio.at("offset").get<int64_t>() + std::llround((from - start) * waveRate);
				}
		}
		if (m_waveforms)
			m_waveforms->setEvents(waves);
	}

	void AudioPartEditor::makeSizingMenu()
	{
		const Rml::Element* root = m_root.get();
		Rml::ElementDocument* document = root->GetOwnerDocument();
		if (document == nullptr)
			return;
		const Rml::ElementPtr holder = document->CreateElement("div");
		holder->SetInnerRML(R"(<menu id="ape-sizing-)" + m_name +
			R"(">)"
			R"(<menuitem ape-sizing="normal" checked="" data-i18n="objectSelection.normal">Normal Sizing</menuitem>)"
			R"(<menuitem ape-sizing="moveContents" data-i18n="objectSelection.moveContents">)"
			R"(Sizing Moves Contents</menuitem></menu>)");
		localize(*holder, m_strings);
		Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
		menu->AddEventListener(Rml::EventId::Click, this);
		m_sizingMenu = menu->GetObserverPtr();
	}

	void AudioPartEditor::makeNudgeMenu()
	{
		Rml::Element* root = m_root.get();
		Rml::ElementDocument* document = root->GetOwnerDocument();
		if (document == nullptr)
			return;
		const std::string id = "ape-nudge-settings-" + m_name;
		std::string contents = R"(<menu id=")" + id +
			R"(">)"
			R"(<menuitem ape-nudge-link="grid" data-i18n="nudge.linkGrid">Link to Grid</menuitem>)"
			R"(<menuitem ape-nudge-link="primary" data-i18n="nudge.linkPrimaryTimeFormat">)"
			R"(Link to Primary Time Format</menuitem><menuseparator/>)";
		for (const auto& [format, label] :
			std::vector<std::pair<const char*, const char*>>{{"barsBeats", "timeFormat.barsBeats"},
				{"seconds", "timeFormat.seconds"}, {"timecode", "timeFormat.timecode"},
				{"samples", "timeFormat.samples"}, {"userFrames", "timeFormat.userFrames"}})
			contents += std::string(R"(<menuitem ape-nudge-format=")") + format + R"(">)" +
				Rml::StringUtilities::EncodeRml(m_strings.text(label)) + "</menuitem>";
		contents += "<menuseparator/>";
		for (const auto& [step, label] : g_nudgeSteps)
			contents += std::string(R"(<menuitem ape-nudge-grid=")") + step + R"(">)" +
				Rml::StringUtilities::EncodeRml(m_strings.text(label)) + "</menuitem>";
		const Rml::ElementPtr holder = document->CreateElement("div");
		holder->SetInnerRML(contents + "</menu>");
		Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
		menu->AddEventListener(Rml::EventId::Click, this);
		localize(*menu, m_strings);
		m_nudgeMenu = menu->GetObserverPtr();
		root->QuerySelector(".ape-nudge-settings")->SetAttribute("menu", id);
	}

	void AudioPartEditor::makeSoloMenu()
	{
		Rml::Element* root = m_root.get();
		Rml::ElementDocument* document = root->GetOwnerDocument();
		if (document == nullptr)
			return;
		const std::string id = "ape-solo-mode-" + m_name;
		const Rml::ElementPtr holder = document->CreateElement("div");
		holder->SetInnerRML(R"(<menu id=")" + id +
			R"(">)"
			R"(<menuitem ape-solo-mode="allParts" checked="" data-i18n="keyEditor.soloAllParts">)"
			R"(Solo All Parts</menuitem>)"
			R"(<menuitem ape-solo-mode="editingMode" data-i18n="keyEditor.soloFollowsMode">)"
			R"(Solo follows 'Part Editing Mode'</menuitem></menu>)");
		localize(*holder, m_strings);
		Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
		menu->AddEventListener(Rml::EventId::Click, this);
		m_soloMenu = menu->GetObserverPtr();
		root->QuerySelector(".ape-solo-mode")->SetAttribute("menu", id);
	}

	void AudioPartEditor::renderSolo()
	{
		if (!m_root)
			return;
		setClass(m_root->QuerySelector(".ape-solo"), "checked", m_view.value("soloEditor", false));
		if (const Rml::Element* menu = m_soloMenu.get())
			for (int i = 0; i < menu->GetNumChildren(); ++i)
			{
				Rml::Element* item = menu->GetChild(i);
				if (attribute(*item, "ape-solo-mode") == m_view.value("soloEditorMode", "allParts"))
					item->SetAttribute("checked", "");
				else
					item->RemoveAttribute("checked");
			}
	}

	void AudioPartEditor::makeWarpMenu()
	{
		const Rml::Element* root = m_root.get();
		Rml::ElementDocument* document = root != nullptr ? root->GetOwnerDocument() : nullptr;
		if (document == nullptr)
			return;
		const std::string id = "ape-time-warp-menu-" + m_name;
		const Rml::ElementPtr holder = document->CreateElement("div");
		holder->SetInnerRML(R"(<menu id=")" + id +
			R"(">)"
			R"(<menuitem ape-warp-mode="warpGrid" data-i18n="warpMode.warpGrid" checked="">Warp Grid</menuitem>)"
			R"(<menuitem ape-warp-mode="warpGridFollow" data-i18n="warpMode.warpGridFollow">)"
			R"(Warp Grid (musical events follow)</menuitem>)"
			R"(<menuitem ape-warp-mode="freeWarp" data-i18n="warpMode.freeWarp">Free Warp</menuitem></menu>)");
		Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
		menu->AddEventListener(Rml::EventId::Click, this);
		localize(*menu, m_strings);
		m_warpMenu = menu->GetObserverPtr();
	}

	void AudioPartEditor::makeSnapMenus()
	{
		Rml::Element* root = m_root.get();
		Rml::ElementDocument* document = root != nullptr ? root->GetOwnerDocument() : nullptr;
		if (document == nullptr)
			return;
		std::string contents = R"(<menu id="ape-snap-type-)" + m_name + R"(">)";
		for (const char* item : g_snapTypeItems)
			contents += item;
		contents += "</menu>";
		const Rml::ElementPtr snapHolder = document->CreateElement("div");
		snapHolder->SetInnerRML(contents);
		Rml::Element* snapMenu = document->AppendChild(snapHolder->RemoveChild(snapHolder->GetFirstChild()));
		snapMenu->AddEventListener(Rml::EventId::Click, this);
		localize(*snapMenu, m_strings);
		m_snapTypeMenu = snapMenu->GetObserverPtr();
		if (Rml::Element* button = root->QuerySelector(".ape-snap-type"))
			button->SetAttribute("menu", snapMenu->GetId());
		const std::string gridId = "ape-grid-type-" + m_name;
		const Rml::ElementPtr gridHolder = document->CreateElement("div");
		gridHolder->SetInnerRML(R"(<menu id=")" + gridId + R"("></menu>)");
		Rml::Element* gridMenu = document->AppendChild(gridHolder->RemoveChild(gridHolder->GetFirstChild()));
		gridMenu->AddEventListener(Rml::EventId::Click, this);
		m_gridTypeMenu = gridMenu->GetObserverPtr();
		if (Rml::Element* button = root->QuerySelector(".ape-grid-type"))
			button->SetAttribute("menu", gridId);
	}

	void AudioPartEditor::rebuildGridTypeMenu(engine::GridFormat format)
	{
		Rml::Element* menu = m_gridTypeMenu.get();
		if (menu == nullptr)
			return;
		const std::vector<engine::GridType> types = engine::gridTypes(format);
		const Rml::ElementDocument* document = menu->GetOwnerDocument();
		if (document == nullptr)
			return;
		std::string contents;
		for (const engine::GridType type : types)
			for (const auto& [name, item] : g_gridTypeItems)
				if (name == engine::gridTypeName(type))
				{
					contents += item;
					break;
				}
		menu->SetInnerRML(contents);
		localize(*menu, m_strings);
		m_gridMenuFormat = format;
	}

	void AudioPartEditor::renderSnap()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr || !m_nudgeSnap)
			return;
		const engine::SnapSettings snap = *m_nudgeSnap;
		Rml::Element* button = root->QuerySelector(".ape-snap-type");
		if (const Rml::Element* menu = m_snapTypeMenu.get())
		{
			const std::string chosen = engine::snapTypeName(snap.type);
			for (int i = 0; i < menu->GetNumChildren(); ++i)
			{
				Rml::Element* item = menu->GetChild(i);
				const bool is = attribute(*item, "ape-snap-type") == chosen;
				setChecked(item, is);
				if (is)
					setInner(button, item->GetInnerRML());
			}
		}
		// The grid types of the editor's ruler format (p. 697), as the project window's menu lists them.
		const engine::GridFormat format =
			engine::gridFormatFromName(timeFormatName(rulerFormat())).value_or(snap.format);
		if (!m_gridMenuFormat || *m_gridMenuFormat != format)
			rebuildGridTypeMenu(format);
		button = root->QuerySelector(".ape-grid-type");
		if (const Rml::Element* menu = m_gridTypeMenu.get())
		{
			const engine::GridType chosen = snap.grid();
			bool listed = false;
			for (int i = 0; i < menu->GetNumChildren(); ++i)
			{
				Rml::Element* item = menu->GetChild(i);
				const std::optional<engine::GridType> type =
					engine::gridTypeFromName(attribute(*item, "ape-grid-type"));
				const bool is = type && *type == chosen;
				setChecked(item, is);
				if (is)
				{
					setInner(button, item->GetInnerRML());
					listed = true;
				}
			}
			// A grid of another format stays on the button, as in the project window.
			if (!listed && button != nullptr)
				for (const auto& [name, item] : g_gridTypeItems)
					if (name == engine::gridTypeName(chosen))
					{
						std::string text = item;
						for (size_t at; (at = text.find("menuitem")) != std::string::npos;)
							text.replace(at, 8, "span");
						setInner(button, text);
						localize(*button, m_strings);
						break;
					}
		}
	}

	void AudioPartEditor::snapSetting(Rml::Element& item)
	{
		if (!m_nudgeSnap)
			return;
		if (item.HasAttribute("ape-snap-type"))
			changeGridSettings(false, {{"type", attribute(item, "ape-snap-type")}});
		else if (item.HasAttribute("ape-grid-type"))
			changeGridSettings(false,
				{{"grid", attribute(item, "ape-grid-type")},
					{"format", engine::gridFormatName(m_gridMenuFormat.value_or(m_nudgeSnap->format))}});
	}

	void AudioPartEditor::setPlaybackPosition(std::function<int64_t()> read)
	{
		m_playbackPosition = std::move(read);
		m_position.reset();
		if (m_playing && m_playbackPosition && m_root)
			m_position = m_binding.watch<int64_t>(
				m_root.get(), m_playbackPosition, [this](const int64_t& sample) { moveCursor(sample); });
	}

	void AudioPartEditor::followTransport(const Json& status)
	{
		m_playing = status.value("playing", false);
		moveCursor(status.value("position", int64_t{0}));
		if (!m_playing || !m_playbackPosition)
			m_position.reset();
		else if (!m_position && m_root)
			m_position = m_binding.watch<int64_t>(
				m_root.get(), m_playbackPosition, [this](const int64_t& sample) { moveCursor(sample); });
		if (!m_playing && std::exchange(m_autoScrollSuspended, false))
			showAutoScroll();
	}

	void AudioPartEditor::moveCursor(int64_t sample)
	{
		m_cursor = sample;
		placeCursor();
		followCursor();
	}

	void AudioPartEditor::placeCursor()
	{
		Rml::Element* cursor = m_root ? m_root->QuerySelector(".ape-display .project-cursor") : nullptr;
		if (cursor == nullptr)
			return;
		if (m_parts.empty() || m_project.empty() || !m_project.contains("sampleRate"))
		{
			setClass(cursor, "off", true);
			return;
		}
		const double seconds = static_cast<double>(m_cursor) / m_project.at("sampleRate").get<double>();
		const double at = (seconds - m_zoom.from()) / m_zoom.length();
		setClass(cursor, "off", at < 0.0 || at > 1.0);
		cursor->SetProperty(Rml::PropertyId::Left, percent(at * 100.0));
	}

	void AudioPartEditor::followCursor()
	{
		if (m_parts.empty() || !m_autoScroll.on() || m_autoScrollSuspended || !m_playing)
			return;
		if (m_project.empty() || !m_project.contains("sampleRate"))
			return;
		const double cursor = static_cast<double>(m_cursor) / m_project.at("sampleRate").get<double>();
		const double length = m_zoom.length();
		if (m_autoScroll.mode() == AutoScrollMode::Stationary)
			showRange(cursor, 0.5, length);
		else if (cursor < m_zoom.from() || cursor >= m_zoom.to())
			showRange(cursor, 0.0, length);
	}

	void AudioPartEditor::suspendAutoScroll()
	{
		if (!m_autoScroll.on() || !m_autoScroll.suspendWhenEditing() || !m_playing)
			return;
		m_autoScrollSuspended = true;
		showAutoScroll();
	}

	void AudioPartEditor::toggleAutoScroll()
	{
		m_autoScroll.setOn(std::exchange(m_autoScrollSuspended, false) || !m_autoScroll.on());
		showAutoScroll();
		followCursor();
	}

	void AudioPartEditor::chooseAutoScroll(const std::string& choice)
	{
		if (choice == "on")
		{
			toggleAutoScroll();
			return;
		}
		if (choice == "suspend")
			m_autoScroll.setSuspendWhenEditing(!m_autoScroll.suspendWhenEditing());
		else
			m_autoScroll.setMode(choice == "stationary" ? AutoScrollMode::Stationary : AutoScrollMode::Page);
		showAutoScroll();
		followCursor();
	}

	void AudioPartEditor::showAutoScroll()
	{
		if (!m_root)
			return;
		setClass(m_root->QuerySelector(".ape-auto-scroll"), "checked", m_autoScroll.on());
		setClass(m_root->QuerySelector(".ape-auto-scroll"), "suspended", m_autoScrollSuspended);
		Rml::ElementDocument* document = m_root->GetOwnerDocument();
		const Rml::Element* menu =
			document != nullptr ? document->GetElementById("ape-auto-scroll-menu-" + m_name) : nullptr;
		if (menu == nullptr)
			return;
		const std::string mode = m_autoScroll.mode() == AutoScrollMode::Stationary ? "stationary" : "page";
		for (int i = 0; i < menu->GetNumChildren(); ++i)
		{
			Rml::Element* item = menu->GetChild(i);
			if (!item->HasAttribute("ape-auto-scroll"))
				continue;
			const std::string name = attribute(*item, "ape-auto-scroll");
			setChecked(item, name == "suspend" ? m_autoScroll.suspendWhenEditing() : name == mode);
		}
	}

	void AudioPartEditor::makeAutoScrollMenu()
	{
		Rml::Element* root = m_root.get();
		Rml::ElementDocument* document = root != nullptr ? root->GetOwnerDocument() : nullptr;
		if (document == nullptr)
			return;
		const std::string id = "ape-auto-scroll-menu-" + m_name;
		const Rml::ElementPtr holder = document->CreateElement("div");
		holder->SetInnerRML(R"(<menu id=")" + id +
			R"(">)"
			R"(<menuitem ape-auto-scroll="page" data-i18n="autoScroll.page">Page Scroll</menuitem>)"
			R"(<menuitem ape-auto-scroll="stationary" data-i18n="autoScroll.stationaryCursor">)"
			R"(Stationary Cursor</menuitem><menuseparator/>)"
			R"(<menuitem ape-auto-scroll="suspend" data-i18n="autoScroll.suspendWhenEditing">)"
			R"(Suspend Auto-Scroll when Editing</menuitem></menu>)");
		Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
		menu->AddEventListener(Rml::EventId::Click, this);
		localize(*menu, m_strings);
		m_autoScrollMenu = menu->GetObserverPtr();
		if (Rml::Element* button = root->QuerySelector(".ape-auto-scroll-settings"))
			button->SetAttribute("menu", id);
	}

	void AudioPartEditor::makeZoomPresetsMenu()
	{
		Rml::Element* root = m_root.get();
		Rml::ElementDocument* document = root != nullptr ? root->GetOwnerDocument() : nullptr;
		if (document == nullptr)
			return;
		const std::string id = "ape-zoom-presets-menu-" + m_name;
		const Rml::ElementPtr holder = document->CreateElement("div");
		holder->SetInnerRML(R"(<menu id=")" + id +
			R"(" data-i18n-help="help.audioPartEditor.zoomPresetsMenu">)"
			R"(<menuitem ape-zoom-action="full" data-i18n="zoomPresets.full"/>)"
			R"(<menuseparator/>)"
			R"(<menuitem ape-zoom-action="add" data-i18n="zoomPresets.add"/>)"
			R"(<menuitem ape-zoom-action="organize" data-i18n="zoomPresets.organize"/></menu>)");
		Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
		menu->AddEventListener(Rml::EventId::Click, this);
		localize(*menu, m_strings);
		m_zoomPresetsMenu = menu->GetObserverPtr();
		if (Rml::Element* button = root->QuerySelector(".ape-zoom-presets"))
			button->SetAttribute("menu", id);
	}

	void AudioPartEditor::requestZoomPresets()
	{
		m_binding.send("settings.get", {{"key", "ui.zoomPresets"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_zoomPresetsKnown)
					return;
				m_zoomPresets = result.value.at("value");
				m_zoomPresetsKnown = true;
				showZoomPresets();
			});
	}

	void AudioPartEditor::showZoomPresets()
	{
		Rml::Element* menu = m_zoomPresetsMenu.get();
		if (menu == nullptr)
			return;
		for (int i = menu->GetNumChildren() - 1; i >= 0; --i)
			if (Rml::Element* child = menu->GetChild(i); child != nullptr && child->HasAttribute("ape-zoom-preset"))
				menu->RemoveChild(child);
		Rml::Element* full = nullptr;
		for (int i = 0; i < menu->GetNumChildren() && full == nullptr; ++i)
			if (Rml::Element* child = menu->GetChild(i); attribute(*child, "ape-zoom-action") == "full")
				full = child;
		Rml::ElementDocument* document = menu->GetOwnerDocument();
		if (full == nullptr || document == nullptr)
			return;
		for (const Json& preset : m_zoomPresets)
		{
			const auto name = preset.at("name").get<std::string>();
			Rml::ElementPtr item = document->CreateElement("menuitem");
			item->SetAttribute("ape-zoom-preset", name);
			item->SetAttribute("data-i18n-user", "");
			item->SetInnerRML(Rml::StringUtilities::EncodeRml(name));
			menu->InsertBefore(std::move(item), full);
		}
	}

	bool AudioPartEditor::applyZoomPreset(const std::string& name)
	{
		const auto preset = std::find_if(
			m_zoomPresets.begin(), m_zoomPresets.end(), [&name](const Json& each) { return each.at("name") == name; });
		if (preset == m_zoomPresets.end())
			return false;
		zoomStep(m_zoom.from(), 0.0, preset->at("seconds").get<double>());
		return true;
	}

	void AudioPartEditor::addZoomPreset(const std::string& name)
	{
		const double seconds = m_zoom.length();
		Json presets = Json::array();
		for (const Json& preset : m_zoomPresets)
			if (preset.at("name") != name)
				presets.push_back(preset);
		presets.push_back({{"name", name}, {"seconds", seconds}});
		m_zoomPresets = std::move(presets);
		m_zoomPresetsKnown = true;
		m_binding.send("zoom.savePreset", {{"name", name}, {"seconds", seconds}});
		showZoomPresets();
	}

	void AudioPartEditor::openZoomPresetDialog(const char* file)
	{
		if (m_zoomPresetDialog)
			return;
		const Rml::Element* root = m_root.get();
		const Rml::ElementDocument* owner = root != nullptr ? root->GetOwnerDocument() : nullptr;
		Rml::Context* context = root != nullptr ? root->GetContext() : nullptr;
		if (owner == nullptr || context == nullptr)
			return;
		const std::string path =
			std::filesystem::u8path(owner->GetSourceURL()).replace_filename(file).generic_u8string();
		Rml::ElementDocument* dialog = context->LoadDocument(path);
		if (dialog == nullptr)
		{
			logging::warning("The audio part editor can't open the dialog {}", path);
			return;
		}
		if (Rml::Element* list = dialog->GetElementById("zoom-presets-list"))
		{
			m_organizedPresets = m_zoomPresets;
			list->SetInnerRML(presetdialog::rows(m_organizedPresets, m_strings.text("common.delete")));
		}
		dialog->AddEventListener(Rml::EventId::Click, this);
		dialog->Show(Rml::ModalFlag::Modal);
		m_zoomPresetDialog = dialog->GetObserverPtr();
	}

	void AudioPartEditor::showRefusal(const std::string& error)
	{
		logging::warning("An edit in the audio part editor failed: {}", error);
		if (Rml::Element* refusal = m_refusal.get())
			refusal->SetAttribute("text", error);
	}

	void AudioPartEditor::zoomPresetMenuClick(Rml::Element& target)
	{
		if (target.HasAttribute("ape-zoom-preset"))
		{
			applyZoomPreset(attribute(target, "ape-zoom-preset"));
			return;
		}
		const std::string action = attribute(target, "ape-zoom-action");
		if (action == "full")
			zoom("full");
		else if (action == "add")
			openZoomPresetDialog("zoom-preset.rml");
		else if (action == "organize")
			openZoomPresetDialog("zoom-presets.rml");
	}

	void AudioPartEditor::zoomPresetDialogClick(Rml::Event& event)
	{
		Rml::Element* dialog = event.GetCurrentElement();
		Rml::Element* target = event.GetTargetElement();
		if (presetdialog::resultOf(target) != "ok")
		{
			// A row's Delete button marks the row deleted, for the dialog's style sheet to hide it.
			if (const Rml::Element* button = closestTag(target, "button"))
				if (Rml::Element* row = button->GetParentNode(); row != nullptr && row->IsClassSet("preset"))
					row->SetClass("deleted", true);
			return;
		}
		if (Rml::Element* name = dialog != nullptr ? dialog->GetElementById("zoom-preset-name") : nullptr)
		{
			if (const std::string text = presetdialog::valueOf(name); !text.empty())
				addZoomPreset(text);
		}
		else if (Rml::Element* list = dialog != nullptr ? dialog->GetElementById("zoom-presets-list") : nullptr)
		{
			// The presets that weren't deleted, renamed as typed, from the presets the dialog listed. One command
			// applies them to the settings file together: a swap or a chain works, and a refusal changes nothing.
			presetdialog::Changes changes = presetdialog::read(*list, m_organizedPresets);
			if (!changes.any())
				return;
			m_zoomPresets = std::move(changes.presets);
			m_zoomPresetsKnown = true;
			showZoomPresets();
			Json removeJson = Json::array();
			for (const std::string& presetName : changes.removed)
				removeJson.push_back(presetName);
			Json renameJson = Json::object();
			for (const auto& [from, to] : changes.renamed)
				renameJson[from] = to;
			m_binding.send("zoom.applyPresets", {{"remove", std::move(removeJson)}, {"rename", std::move(renameJson)}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (alive.expired() || result.ok())
						return;
					showRefusal(result.error);
					m_zoomPresetsKnown = false;
					requestZoomPresets();
				});
		}
	}

	engine::GridFormat AudioPartEditor::nudgeFormat() const
	{
		const engine::GridFormat primary =
			engine::gridFormatFromName(timeFormatName(m_primaryFormat.value_or(TimeFormat::BarsBeats)))
				.value_or(engine::GridFormat::BarsBeats);
		return engine::nudgeFormat(
			m_nudge.value_or(engine::NudgeSettings{}), m_nudgeSnap.value_or(engine::SnapSettings{}), primary);
	}

	void AudioPartEditor::renderNudge()
	{
		if (!m_root)
			return;
		renderSnap();
		if (!m_nudge || !m_nudgeSnap)
			return;
		setClass(m_root->QuerySelector(".ape-snap"), "checked", m_nudgeSnap->on);
		setClass(m_root->QuerySelector(".ape-snap-zero"), "checked", m_nudgeSnap->zeroCrossing);
		const bool enabled = canNudge();
		Rml::ElementList buttons;
		m_root->QuerySelectorAll(buttons, ".ape-nudge");
		for (Rml::Element* button : buttons)
			if (enabled)
				button->RemoveAttribute("disabled");
			else
				button->SetAttribute("disabled", "");
		const Rml::Element* menu = m_nudgeMenu.get();
		if (menu == nullptr)
			return;
		const engine::GridFormat format = nudgeFormat();
		const std::vector<engine::GridType> types = engine::gridTypes(format);
		const engine::GridType grid = m_nudge->source == engine::NudgeGridSource::SnapGrid
			? m_nudgeSnap->grid()
			: m_nudge->grids.at(static_cast<size_t>(format));
		for (int i = 0; i < menu->GetNumChildren(); ++i)
		{
			Rml::Element* item = menu->GetChild(i);
			bool checked = false;
			if (item->HasAttribute("ape-nudge-link"))
				checked = attribute(*item, "ape-nudge-link") == "grid"
					? m_nudge->source == engine::NudgeGridSource::SnapGrid
					: m_nudge->source == engine::NudgeGridSource::PrimaryTimeFormat;
			if (item->HasAttribute("ape-nudge-format"))
				checked = m_nudge->source == engine::NudgeGridSource::Own &&
					attribute(*item, "ape-nudge-format") == engine::gridFormatName(format);
			if (item->HasAttribute("ape-nudge-grid"))
			{
				const auto type = engine::gridTypeFromName(attribute(*item, "ape-nudge-grid"));
				setClass(item, "hidden", !type || std::find(types.begin(), types.end(), *type) == types.end());
				checked = type == grid;
			}
			if (checked)
				item->SetAttribute("checked", "");
			else
				item->RemoveAttribute("checked");
		}
	}

	void AudioPartEditor::takeGridSettings(bool nudge, const Json& settings)
	{
		if (nudge)
			m_nudge = engine::nudgeSettingsFrom(settings, m_nudge.value_or(engine::NudgeSettings{}));
		else
			m_nudgeSnap = engine::snapSettingsFrom(settings, m_nudgeSnap.value_or(engine::SnapSettings{}));
		renderNudge();
	}

	void AudioPartEditor::changeGridSettings(bool nudge, const Json& settings)
	{
		takeGridSettings(nudge, settings);
		++m_gridSettingsPending.at(static_cast<size_t>(nudge));
		m_binding.send(nudge ? "nudge.set" : "snap.set", settings,
			[this, nudge, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (--m_gridSettingsPending.at(static_cast<size_t>(nudge)) == 0 && result.ok())
					takeGridSettings(nudge, result.value);
				if (!result.ok())
					logging::warning("The audio part editor can't change the grid settings: {}", result.error);
			});
	}

	void AudioPartEditor::nudgeSetting(Rml::Element& item)
	{
		if (!m_nudge || !m_nudgeSnap)
			return;
		if (item.HasAttribute("ape-nudge-link"))
		{
			const bool grid = attribute(item, "ape-nudge-link") == "grid";
			const bool linked = m_nudge->source ==
				(grid ? engine::NudgeGridSource::SnapGrid : engine::NudgeGridSource::PrimaryTimeFormat);
			changeGridSettings(true, {{grid ? "linkToGrid" : "linkToPrimaryTimeFormat", !linked}});
		}
		else if (item.HasAttribute("ape-nudge-format"))
		{
			changeGridSettings(true,
				{{"linkToGrid", false}, {"linkToPrimaryTimeFormat", false},
					{"format", attribute(item, "ape-nudge-format")}});
		}
		else if (item.HasAttribute("ape-nudge-grid"))
		{
			const std::string format = engine::gridFormatName(nudgeFormat());
			const std::string step = attribute(item, "ape-nudge-grid");
			if (m_nudge->source == engine::NudgeGridSource::SnapGrid)
				changeGridSettings(false, {{"format", format}, {"grid", step}});
			else
				changeGridSettings(true, {{"grids", {{format, step}}}});
		}
	}

	bool AudioPartEditor::canNudge(const std::string& action) const
	{
		if (m_range)
			return true;
		if (action == "topUp" || action == "topDown" || action == "bottomUp" || action == "bottomDown")
			return false;
		const std::vector<const Event*> events = selectedEvents();
		return std::any_of(events.begin(), events.end(), [](const Event* each) { return each->editable; });
	}

	std::optional<std::string> AudioPartEditor::nudgeAction(const std::string& command)
	{
		// The Nudge category's key commands (p. 1567), each with the toolbar button of the same name. The top and
		// bottom nudges of the selection range (p. 289) have no button.
		static constexpr std::array<std::pair<const char*, const char*>, 10> commands = {
			{{"edit.nudgeStartLeft", "startLeft"}, {"edit.nudgeStartRight", "startRight"}, {"edit.nudgeLeft", "left"},
				{"edit.nudgeRight", "right"}, {"edit.nudgeEndLeft", "endLeft"}, {"edit.nudgeEndRight", "endRight"},
				{"edit.nudgeTopUp", "topUp"}, {"edit.nudgeTopDown", "topDown"}, {"edit.nudgeBottomUp", "bottomUp"},
				{"edit.nudgeBottomDown", "bottomDown"}}};
		for (const auto& [id, action] : commands)
			if (command == id)
				return action;
		return std::nullopt;
	}

	void AudioPartEditor::renderAudition()
	{
		setClass(m_root ? m_root->QuerySelector(".ape-audition") : nullptr, "checked", m_auditioning);
	}

	// The Audition button (p. 700): the selection range if there is one, on the tracks of the events on its lanes;
	// else the section from the first to the last selected event, on every track that has a selected event; else
	// from the project cursor to the end of the active part. A second click ends it, and so does the engine at the
	// section's end (audition.changed), which unchecks the button.
	void AudioPartEditor::audition()
	{
		if (m_auditioning)
		{
			m_binding.send("audition.stop");
			return;
		}
		if (m_range && m_range->end > m_range->start)
		{
			std::vector<uint64_t> tracks;
			for (const Event& each : m_events)
				if (each.lane >= m_range->topLane && each.lane <= m_range->bottomLane &&
					std::find(tracks.begin(), tracks.end(), each.track) == tracks.end())
					tracks.push_back(each.track);
			if (!tracks.empty())
			{
				startAudition(tracks, samples(m_range->start), samples(m_range->end));
				return;
			}
		}
		const std::vector<const Event*> events = selectedEvents();
		if (!events.empty())
		{
			double start = events.front()->start;
			double end = events.front()->end;
			std::vector<uint64_t> tracks;
			for (const Event* each : events)
			{
				start = std::min(start, each->start);
				end = std::max(end, each->end);
				if (std::find(tracks.begin(), tracks.end(), each->track) == tracks.end())
					tracks.push_back(each->track);
			}
			startAudition(tracks, samples(start), samples(end));
			return;
		}
		const auto part = m_parts.find(m_view.value("activePart", uint64_t{0}));
		if (part == m_parts.end())
			return;
		m_binding.send("transport.get", Json::object(),
			[this, track = part->second.track, end = samples(part->second.end), alive = std::weak_ptr<bool>(m_alive)](
				const engine::Result& result)
			{
				const int64_t position = result.ok() ? result.value.value("position", int64_t{0}) : 0;
				if (!alive.expired() && result.ok() && position < end)
					startAudition({track}, std::max<int64_t>(0, position), end);
			});
	}

	void AudioPartEditor::startAudition(const std::vector<uint64_t>& tracks, int64_t position, int64_t end)
	{
		m_auditioning = true;
		m_auditionTrack = tracks.front(); // the result names the first of several
		renderAudition();
		Json parameters = {{"position", position}, {"end", end}};
		if (m_auditionLoop)
			parameters["loop"] = true;
		if (tracks.size() == 1)
			parameters["track"] = tracks.front();
		else
			parameters["tracks"] = tracks;
		if (m_auditionLevel < 1.0)
			parameters["level"] = m_auditionLevel;
		m_binding.send("audition.start", std::move(parameters),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || result.ok())
					return;
				m_auditioning = false;
				renderAudition();
				logging::warning("The audio part editor can't audition: {}", result.error);
			});
	}

	void AudioPartEditor::nudge(const std::string& action)
	{
		if (!m_nudge || !m_nudgeSnap)
			return;
		const TimeContext time = projectTime(m_project, m_userFrames.framesPerSecond());
		engine::SnapGrid grid;
		grid.tempo = time.tempo;
		grid.signatures = time.signatures;
		grid.sampleRate = time.sampleRate;
		grid.frameRate = nudgeFormat() == engine::GridFormat::UserFrames
			? time::FrameRate{time.userFramesPerSecond, false, false}
			: time.frameRate;
		grid.quantize = engine::midi::quantizeSettingsFromJson(m_project.value("quantize", Json::object()));
		const engine::GridType type = m_nudge->source == engine::NudgeGridSource::SnapGrid
			? m_nudgeSnap->grid()
			: m_nudge->grids.at(static_cast<size_t>(nudgeFormat()));
		// With the Range Selection tool's range, the nudges move it and its edges, and the top and bottom nudges
		// take a lane in or out, without its contents (reference manual pp. 288-290); the range adds no undo step.
		if (m_range)
		{
			Range range = *m_range;
			if (action == "topUp" || action == "topDown" || action == "bottomUp" || action == "bottomDown")
			{
				const int most = std::max(0, lanes() - 1);
				if (action == "topUp")
					range.topLane = std::max(0, range.topLane - 1);
				else if (action == "topDown")
					range.topLane = std::min(range.bottomLane, range.topLane + 1);
				else if (action == "bottomUp")
					range.bottomLane = std::max(range.topLane, range.bottomLane - 1);
				else
					range.bottomLane = std::min(most, range.bottomLane + 1);
			}
			else
			{
				const bool left = action == "left" || action == "startLeft" || action == "endLeft";
				const bool move = action == "left" || action == "right";
				const bool end = action == "endLeft" || action == "endRight";
				const time::Position step = engine::gridStep(type, grid, samples(end ? range.end : range.start));
				if (step.value != 0)
				{
					const auto moved = [&](double at)
					{
						if (step.base == time::TimeBase::Musical)
							return time.tempo.toSeconds(
								std::max<int64_t>(0, time.tempo.toTicks(at) + (left ? -step.value : step.value)));
						return static_cast<double>(
								   std::max<int64_t>(0, samples(at) + (left ? -step.value : step.value))) /
							time.sampleRate;
					};
					if (move)
					{
						const double length = range.end - range.start;
						range.start = moved(range.start);
						range.end = range.start + length;
					}
					else if (end)
					{
						range.end = std::max(moved(range.end), range.start);
					}
					else
					{
						range.start = std::min(moved(range.start), range.end);
					}
				}
			}
			m_range = range;
			renderRange();
			return;
		}
		if (action == "left" || action == "right")
			if (nudgeCurvePoints(grid, type, action == "left" ? -1 : 1))
				return;
		const std::vector<const Event*> events = selectedEvents();
		Json ids = Json::array();
		for (const Event* each : events)
			if (each->editable)
				ids.push_back(each->id);
		if (ids.empty())
			return;
		time::Position step = engine::gridStep(type, grid, samples(events.front()->start));
		const bool left = action == "left" || action == "startLeft" || action == "endLeft";
		const bool move = action == "left" || action == "right";
		if (move && left)
			for (const Event* each : events)
				if (each->editable)
					step.value = std::min(step.value,
						step.base == time::TimeBase::Musical ? time.tempo.toTicks(each->start) : samples(each->start));
		if (left)
			step.value = -step.value;
		if (step.value == 0)
			return;
		Json parameters = {{"events", ids}, {step.base == time::TimeBase::Musical ? "ticks" : "delta", step.value}};
		if (!move)
		{
			parameters["edge"] = action == "startLeft" || action == "startRight" ? "start" : "end";
			parameters["mode"] = m_sizingMode;
			parameters["zeroCrossing"] = zeroCrossing();
		}
		edit(m_strings.text("undo.nudge"),
			Json::array({{{"command", move ? "event.move" : "event.resize"}, {"parameters", parameters}}}));
	}

	// The ruler shares the display's seconds and width, including when a scrollbar takes room from the lanes. Only
	// its inset is geometry: the style sheet keeps it above the lanes, and resizing stretches it with the editor.
	void AudioPartEditor::renderRuler()
	{
		Rml::Element* root = m_root.get();
		auto* ruler = dynamic_cast<Ruler*>(root->QuerySelector(".ape-ruler"));
		Rml::Element* display = root->QuerySelector(".ape-display");
		Rml::Element* timeline = root->QuerySelector(".ape-timeline");
		if (ruler == nullptr || display == nullptr || timeline == nullptr)
			return;
		const std::string format = timeFormatName(rulerFormat());
		ruler->setScale(rulerScale(rulerFormat(), projectTime(m_project, m_userFrames.framesPerSecond())));
		ruler->SetAttribute("format", format);
		ruler->SetAttribute("start", Rml::CreateString("%.17g", m_zoom.from()));
		ruler->SetAttribute("end", Rml::CreateString("%.17g", m_zoom.to()));
		if (const Rml::Element* menu = m_formatMenu.get())
			for (int i = 0; i < menu->GetNumChildren(); ++i)
			{
				Rml::Element* choice = menu->GetChild(i);
				if (attribute(*choice, "ape-format") == format)
					choice->SetAttribute("checked", "");
				else
					choice->RemoveAttribute("checked");
			}
		// Lay out the new lane count and info-line visibility before reading the space the scrollbar takes.
		if (Rml::ElementDocument* document = root->GetOwnerDocument())
			document->UpdateDocument();
		const float left =
			display->GetAbsoluteOffset(Rml::BoxArea::Padding).x - timeline->GetAbsoluteOffset(Rml::BoxArea::Padding).x;
		const float right = timeline->GetBox().GetSize(Rml::BoxArea::Padding).x - left -
			display->GetBox().GetSize(Rml::BoxArea::Padding).x;
		ruler->SetProperty(Rml::PropertyId::Left, dp(left / dpRatio()));
		ruler->SetProperty(Rml::PropertyId::Right, dp(right / dpRatio()));
		if (Rml::Element* button = root->QuerySelector(".ape-ruler-format"))
			button->SetProperty(Rml::PropertyId::Right, dp(right / dpRatio()));
		if (Rml::Element* borders = root->QuerySelector(".ape-part-borders"))
		{
			borders->SetProperty(Rml::PropertyId::Left, dp(left / dpRatio()));
			borders->SetProperty(Rml::PropertyId::Right, dp(right / dpRatio()));
		}
		if (Rml::Element* loop = root->QuerySelector(".ape-track-loop"))
		{
			loop->SetProperty(Rml::PropertyId::Left, dp(left / dpRatio()));
			loop->SetProperty(Rml::PropertyId::Right, dp(right / dpRatio()));
		}
		renderPartBorders();
		renderTrackLoop();
	}

	// The independent track loop in the ruler (reference manual pp. 697, 1142): a bar along its upper edge, as far as
	// it lies in the stretch shown, which the theme colors apart from the project's locators.
	void AudioPartEditor::renderTrackLoop()
	{
		Rml::Element* loop = m_root ? m_root->QuerySelector(".ruler-track-loop") : nullptr;
		if (loop == nullptr)
			return;
		const TimeContext time = projectTime(m_project, m_userFrames.framesPerSecond());
		const double start = time.tempo.toSeconds(m_view.value("trackLoopStart", int64_t{0}));
		const double end = time.tempo.toSeconds(m_view.value("trackLoopEnd", int64_t{0}));
		const double left = std::clamp((start - m_zoom.from()) / m_zoom.length(), 0.0, 1.0);
		const double right = std::clamp((end - m_zoom.from()) / m_zoom.length(), 0.0, 1.0);
		setClass(loop, "shown", m_view.value("trackLoop", false) && right > left);
		loop->SetProperty(Rml::PropertyId::Left, percent(left * 100.0));
		loop->SetProperty(Rml::PropertyId::Width, percent((right - left) * 100.0));
	}

	// Show Part Borders (p. 695): the other parts' events grayed out (the .part-borders class, with each event's
	// .other-part), and the active part's start and end in the ruler with its name.
	void AudioPartEditor::renderPartBorders()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		root->SetClass("part-borders", m_partBorders);
		setClass(root->QuerySelector(".ape-part-borders-toggle"), "checked", m_partBorders);
		const uint64_t active = m_view.value("activePart", uint64_t{0});
		const auto part = m_parts.find(active);
		std::string name;
		if (part != m_parts.end())
			for (const Json& each : m_project.value("audioParts", Json::array()))
				if (each.at("id") == active)
					name = each.at("name").get<std::string>();
		for (const char* edge : {"start", "end"})
		{
			const bool start = edge[0] == 's';
			Rml::Element* border = root->QuerySelector(std::string(".ape-part-border[edge=") + edge + "]");
			if (border == nullptr)
				continue;
			double at = 0.0;
			if (part != m_parts.end())
				at = start ? part->second.start : part->second.end;
			// The dragged one stays in view: at the display's edge while the mouse is beyond it.
			if (m_dragged && m_draggedPart == active && m_gesture == (start ? Gesture::PartStart : Gesture::PartEnd))
				at = std::clamp(partEdgeAt(m_draggedTo), m_zoom.from(), m_zoom.to());
			setClass(border, "hidden", part == m_parts.end() || at < m_zoom.from() || at > m_zoom.to());
			border->SetInnerRML(Rml::StringUtilities::EncodeRml(name));
			border->SetProperty(Rml::PropertyId::Left, percent((at - m_zoom.from()) / m_zoom.length() * 100.0));
		}
	}

	bool AudioPartEditor::draggingBorder() const
	{
		return m_gesture == Gesture::PartStart || m_gesture == Gesture::PartEnd;
	}

	// Where the dragged part border goes for the mouse, snapped, not past the part's other edge.
	double AudioPartEditor::partEdgeAt(Rml::Vector2f mouse) const
	{
		const double to = std::max(0.0, snap(at(mouse).first - m_resizeGrab, m_partEdge));
		const auto part = m_parts.find(m_draggedPart);
		if (part == m_parts.end())
			return to;
		return m_gesture == Gesture::PartStart ? std::min(to, part->second.end) : std::max(to, part->second.start);
	}

	const AudioPartEditor::Event* AudioPartEditor::eventOf(Rml::Element* element) const
	{
		const Rml::Element* found = withAttribute(element, "event", m_root.get());
		if (found == nullptr)
			return nullptr;
		const uint64_t id = idAttribute(*found, "event");
		for (const Event& each : m_events)
			if (each.id == id)
				return &each;
		return nullptr;
	}

	bool AudioPartEditor::selected(const Event& event) const
	{
		return std::find(m_selection.begin(), m_selection.end(), event.id) != m_selection.end();
	}

	bool AudioPartEditor::continues(const Event& event, const Event& next) const
	{
		return next.id != event.id && next.part == event.part && next.clip == event.clip &&
			next.offset == event.offset + event.length && std::abs(samples(next.start) - samples(event.end)) <= 1;
	}

	std::vector<const AudioPartEditor::Event*> AudioPartEditor::selectedEvents() const
	{
		std::vector<const Event*> events;
		for (const Event& each : m_events)
			if (selected(each))
				events.push_back(&each);
		std::stable_sort(events.begin(), events.end(),
			[](const Event* a, const Event* b) { return std::tie(a->start, a->lane) < std::tie(b->start, b->lane); });
		return events;
	}

	std::pair<double, int> AudioPartEditor::at(const Rml::Event& event) const
	{
		return at(Rml::Vector2f(event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)));
	}

	std::pair<double, int> AudioPartEditor::at(Rml::Vector2f mouse) const
	{
		Rml::Element* display = m_root.get()->QuerySelector(".ape-display");
		if (display == nullptr)
			return {0.0, 0};
		// The padding box, which RmlUi places the lanes and the events in: a border of the display isn't part of it.
		const Rml::Vector2f origin = display->GetAbsoluteOffset(Rml::BoxArea::Padding);
		const float width = std::max(display->GetBox().GetSize(Rml::BoxArea::Padding).x, 1.0F);
		const double x = (mouse.x - origin.x) / width;
		const double y = (mouse.y - origin.y) / dpRatio();
		return {m_zoom.from() + (x * m_zoom.length()), std::max(0, static_cast<int>(std::floor(y / laneHeight())))};
	}

	bool AudioPartEditor::zeroCrossing() const
	{
		return m_nudgeSnap && m_nudgeSnap->zeroCrossing;
	}

	// To the project's snap settings (snap.set, pp. 105-109, 696-697): its grid of the format in use, the other
	// events' edges and snap points, and the cursor when near, as snap.position does.
	double AudioPartEditor::snap(double seconds, std::optional<double> from) const
	{
		if (!m_nudgeSnap || !m_nudgeSnap->on)
			return seconds;
		const TimeContext time = projectTime(m_project, m_userFrames.framesPerSecond());
		engine::SnapGrid grid;
		grid.tempo = time.tempo;
		grid.signatures = time.signatures;
		grid.sampleRate = time.sampleRate;
		grid.quantize = engine::midi::quantizeSettingsFromJson(m_project.value("quantize", Json::object()));
		grid.frameRate = m_nudgeSnap->format == engine::GridFormat::UserFrames
			? time::FrameRate{time.userFramesPerSecond, false, false}
			: time.frameRate;
		grid.startTime = time.startTime;
		engine::SnapTarget target;
		target.position = samples(seconds);
		if (from)
			target.from = samples(*from);
		target.cursor = m_cursor;
		target.range = std::llround(time.sampleRate / 10.0); // as snap.position's default
		for (const Event& event : m_events)
		{
			// The selected events move in a move or resize; a part border's drag leaves them where they are.
			if ((selected(event) && !draggingBorder()) || event.outside)
				continue;
			target.magnets.push_back(samples(event.shownStart));
			target.magnets.push_back(samples(event.shownEnd));
			if (event.snapPoint)
				target.magnets.push_back(samples(*event.snapPoint));
		}
		const time::Position snapped = engine::snap(*m_nudgeSnap, grid, target);
		return static_cast<double>(time::toSamples(snapped, time.tempo, time.sampleRate)) / time.sampleRate;
	}

	bool AudioPartEditor::dragged(const Rml::Event& event)
	{
		const double dx = (event.GetParameter("mouse_x", 0.0F) - m_pressedMouse.x) / dpRatio();
		const double dy = (event.GetParameter("mouse_y", 0.0F) - m_pressedMouse.y) / dpRatio();
		m_dragged = m_dragged || std::abs(dx) >= g_dragThreshold || std::abs(dy) >= g_dragThreshold;
		return m_dragged;
	}

	int64_t AudioPartEditor::samples(double seconds) const
	{
		return std::llround(seconds * projectTime(m_project, m_userFrames.framesPerSecond()).sampleRate);
	}

	void AudioPartEditor::select(std::vector<uint64_t> events)
	{
		m_selection = std::move(events);
		if (m_curveSelected != 0 &&
			std::find(m_selection.begin(), m_selection.end(), m_curveSelected) == m_selection.end())
		{
			m_curveSelected = 0;
			m_curvePoints.clear();
		}
		render(); // at once; editor.changed confirms it
		++m_selecting;
		m_binding.send("editor.set", {{"editor", m_name}, {"eventSelection", m_selection}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!result.ok())
					logging::warning("editor.set from the audio part editor failed: {}", result.error);
				if (!alive.expired())
					--m_selecting;
			});
	}

	void AudioPartEditor::edit(const std::string& description, Json commands)
	{
		if (commands.empty())
			return;
		if (commands.size() == 1)
			m_binding.send(commands[0].at("command").get<std::string>(), commands[0].at("parameters"));
		else
			m_binding.send("history.transaction", {{"description", description}, {"commands", std::move(commands)}});
	}

	// Edits on the info line go to every selected event, by as much as the first one's value changes. With a range,
	// they change its start, end or length instead (reference manual pp. 287-288), as the project window's info line
	// does; a start past the end or an end before the start is refused and the range stays as it was.
	void AudioPartEditor::editInfo(const std::string& field, const std::string& text)
	{
		const TimeContext time = projectTime(m_project, m_userFrames.framesPerSecond());
		const TimeFormat format = rulerFormat();
		if (m_range)
		{
			if (field != "start" && field != "end" && field != "length")
				return;
			Range range = *m_range;
			if (field == "length")
			{
				const std::optional<double> length = parseLength(format, text, range.start, time);
				if (!length)
					return;
				range.end = range.start + std::max(0.0, *length);
			}
			else
			{
				const std::optional<double> seconds = parseTime(format, text, time);
				if (!seconds)
				{
					renderRange();
					return;
				}
				if (field == "start" ? *seconds < 0.0 || *seconds > range.end : *seconds < range.start)
				{
					renderRange();
					return;
				}
				(field == "start" ? range.start : range.end) = *seconds;
			}
			m_range = range;
			renderRange();
			return;
		}
		const std::vector<const Event*> events = selectedEvents();
		if (events.empty())
			return;
		const Event& first = *events.front();
		Json ids = Json::array();
		for (const Event* each : events)
			ids.push_back(each->id);
		if (field == "volume")
		{
			const std::optional<float> parsed = widgets::parse(text);
			if (!parsed)
				return;
			const double typed = *parsed;
			Json commands = Json::array();
			for (const Event* each : events)
				commands.push_back({{"command", "audioEvent.set"},
					{"parameters",
						{{"event", each->id},
							{"volume", std::clamp(each->volume + typed - first.volume, -144.0, 6.0)}}}});
			edit(m_strings.text("undo.changeVolume"), std::move(commands));
			return;
		}
		std::optional<double> seconds;
		if (field == "length")
		{
			if (const std::optional<double> length = parseLength(format, text, first.start, time))
				seconds = first.start + *length;
		}
		else
		{
			seconds = parseTime(format, text, time);
		}
		if (!seconds)
			return;
		if (field == "start")
			edit(m_strings.text("undo.move"),
				Json::array({{{"command", "event.move"},
					{"parameters", {{"events", ids}, {"delta", samples(*seconds) - samples(first.start)}}}}}));
		else
			edit(m_strings.text("undo.resize"),
				Json::array({{{"command", "event.resize"},
					{"parameters",
						{{"events", ids}, {"edge", "end"}, {"delta", samples(*seconds) - samples(first.end)}}}}}));
	}

	void AudioPartEditor::ProcessEvent(Rml::Event& event)
	{
		if (event.GetId() == Rml::EventId::Click && event.GetCurrentElement() == m_zoomPresetDialog.get())
		{
			zoomPresetDialogClick(event);
			return;
		}
		const Rml::Element* target = event.GetTargetElement();
		if (target == nullptr || m_view.empty())
			return;
		switch (event.GetId())
		{
		case Rml::EventId::Mousedown:
			if (event.GetParameter("button", 0) != 0)
				break;
			if (event.GetCurrentElement() == m_listened.get())
			{
				// A left press anywhere in the document while a gesture goes on: the gesture's mouseup never came, as
				// when the mouse went up outside the window. It ends without its effect before anything hears the
				// press; the events go back where they are.
				if (cancel())
					render();
				break;
			}
			press(event);
			break;
		case Rml::EventId::Mousemove:
			if (rectangleGesture())
			{
				// RmlUi clears :active when a finger pan becomes a scroll. No drag element captures empty lanes,
				// so touch scrolling stays available there, and does not commit a rectangle when the finger lifts.
				if (!m_root->IsPseudoClassSet("active"))
				{
					cancel();
				}
				else if (dragged(event))
				{
					m_draggedTo = {event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
					renderRectangle();
				}
			}
			else if (m_tool == AudioPartTool::Draw && m_gesture == Gesture::None)
			{
				showBendHandle({event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)});
			}
			break;
		case Rml::EventId::Mouseout:
			if (rectangleGesture() && target == m_document.get())
				cancel();
			break;
		case Rml::EventId::Drag:
			drag(event);
			break;
		case Rml::EventId::Dragend:
			// After the button went up outside the window; in it, the mouseup has ended the gesture already.
			if (m_gesture != Gesture::None)
				release(event);
			break;
		case Rml::EventId::Mouseup:
			if (event.GetParameter("button", 0) == 0)
				release(event);
			break;
		case Rml::EventId::Dblclick:
			doubleClick(event);
			break;
		case Rml::EventId::Click:
			if (event.GetCurrentElement() == m_zoomPresetsMenu.get())
			{
				zoomPresetMenuClick(*event.GetTargetElement());
				break;
			}
			if (target->HasAttribute("ape-sizing"))
			{
				const std::string mode = attribute(*target, "ape-sizing");
				if (mode == "normal" || mode == "moveContents")
				{
					m_sizingMode = mode;
					m_root->SetAttribute("sizing", mode);
					if (const Rml::Element* menu = m_sizingMenu.get())
						for (int i = 0; i < menu->GetNumChildren(); ++i)
						{
							Rml::Element* item = menu->GetChild(i);
							if (attribute(*item, "ape-sizing") == mode)
								item->SetAttribute("checked", "");
							else
								item->RemoveAttribute("checked");
						}
				}
			}
			if (target->IsClassSet("ape-nudge-toggle"))
			{
				Rml::Element* row = m_root->QuerySelector(".ape-nudge-buttons");
				const bool shown = row->IsClassSet("hidden");
				row->SetClass("hidden", !shown);
				setClass(event.GetTargetElement(), "checked", shown);
				render();
			}
			if (target->HasAttribute("ape-nudge"))
				nudge(attribute(*target, "ape-nudge"));
			// The icon buttons are hit through their icon.
			if (const Rml::Element* button = withAttribute(event.GetTargetElement(), "ape-snap", m_root.get()))
			{
				if (m_nudgeSnap)
				{
					const bool zero = attribute(*button, "ape-snap") == "zeroCrossing";
					changeGridSettings(
						false, {{zero ? "zeroCrossing" : "on", !(zero ? m_nudgeSnap->zeroCrossing : m_nudgeSnap->on)}});
				}
			}
			else if (withAttribute(event.GetTargetElement(), "ape-audition", m_root.get()) != nullptr)
			{
				audition();
			}
			else if (Rml::Element* loop = withAttribute(event.GetTargetElement(), "ape-audition-loop", m_root.get()))
			{
				m_auditionLoop = !m_auditionLoop;
				setClass(loop, "checked", m_auditionLoop);
			}
			if (withAttribute(event.GetTargetElement(), "ape-link-cursors", m_root.get()) != nullptr)
			{
				// Independent Track Loop rules out Link Project and Lower Zone Editor Cursors (pp. 694, 697).
				if (!m_view.value("trackLoop", false) && m_linkToggle)
					m_linkToggle();
			}
			if (const Rml::Element* button = withAttribute(event.GetTargetElement(), "setting", m_root.get());
				button != nullptr && attribute(*button, "setting") == "trackLoop")
				m_binding.send("editor.set", {{"editor", m_name}, {"trackLoop", !m_view.value("trackLoop", false)}});
			if (event.GetCurrentElement() == m_nudgeMenu.get())
				nudgeSetting(*event.GetTargetElement());
			if (event.GetCurrentElement() == m_snapTypeMenu.get() || event.GetCurrentElement() == m_gridTypeMenu.get())
				snapSetting(*event.GetTargetElement());
			if (withAttribute(event.GetTargetElement(), "ape-combine-selection", m_root.get()) != nullptr)
				toggleCombineSelection();
			if (withAttribute(event.GetTargetElement(), "ape-solo", m_root.get()) != nullptr)
				m_binding.send("editor.set", {{"editor", m_name}, {"soloEditor", !m_view.value("soloEditor", false)}});
			if (event.GetCurrentElement() == m_soloMenu.get() && target->HasAttribute("ape-solo-mode"))
				m_binding.send(
					"editor.set", {{"editor", m_name}, {"soloEditorMode", attribute(*target, "ape-solo-mode")}});
			if (event.GetCurrentElement() == m_warpMenu.get() && target->HasAttribute("ape-warp-mode"))
				for (size_t i = 0; i < g_warpModes.size(); ++i)
					if (attribute(*target, "ape-warp-mode") == g_warpModes[i])
					{
						setWarpMode(static_cast<WarpMode>(i));
						setTool(AudioPartTool::TimeWarp);
					}
			if (event.GetCurrentElement() == m_autoScrollMenu.get() && target->HasAttribute("ape-auto-scroll"))
				chooseAutoScroll(attribute(*target, "ape-auto-scroll"));
			else if (const Rml::Element* scroll =
						 withAttribute(event.GetTargetElement(), "ape-auto-scroll", m_root.get()))
				chooseAutoScroll(attribute(*scroll, "ape-auto-scroll"));
			if (target->IsClassSet("ape-part-borders-toggle"))
			{
				m_partBorders = !m_partBorders;
				setRange();
				render();
			}
			if (target->IsClassSet("ape-info-toggle"))
			{
				Rml::Element* root = m_root.get();
				const bool shown = root->IsClassSet("no-info");
				root->SetClass("no-info", !shown);
				if (shown)
					event.GetTargetElement()->SetAttribute("checked", "");
				else
					event.GetTargetElement()->RemoveAttribute("checked");
				render();
			}
			if (target->HasAttribute("ape-format"))
				if (const std::optional<TimeFormat> format = timeFormatFromName(attribute(*target, "ape-format")))
				{
					m_rulerFormat = format;
					if (event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0)
						m_binding.send("project.setTimeFormat", {{"timeFormat", timeFormatName(*format)}});
					render();
				}
			if (target->HasAttribute("ape-tool"))
				if (const std::optional<AudioPartTool> tool = audioPartToolFromName(attribute(*target, "ape-tool")))
					setTool(*tool);
			break;
		case Rml::EventId::Change:
			if (target->IsClassSet("ape-audition-volume")) // decibels, 0 at the top
				m_auditionLevel = std::pow(10.0, event.GetParameter<float>("value", 0.0F) / 20.0);
			if (target->HasAttribute("loop-field"))
			{
				if (std::optional<Json> loop =
						typedTrackLoop(attribute(*target, "loop-field"), event.GetParameter<Rml::String>("value", ""),
							projectTime(m_project, m_userFrames.framesPerSecond()), rulerFormat()))
				{
					Json parameters = std::move(*loop);
					parameters["editor"] = m_name;
					m_binding.send("editor.set", std::move(parameters));
				}
				break;
			}
			if (target->HasAttribute("field"))
				editInfo(attribute(*target, "field"), event.GetParameter<Rml::String>("value", ""));
			break;
		case Rml::EventId::Resize:
			render();
			break;
		case Rml::EventId::Scroll:
			if (target->IsClassSet("ape-body")) // the lanes' scroll; the mouse is over other lanes
			{
				moveAgain(false);
				resizeAgain();
				renderRectangle();
			}
			break;
		case Rml::EventId::Mousescroll:
			wheel(event);
			break;
		case Rml::EventId::Keydown:
			if ((resizing() || rectangleGesture() || draggingBorder() || m_gesture == Gesture::Range ||
					m_gesture == Gesture::Curve || m_gesture == Gesture::Comp || m_gesture == Gesture::TimeWarp) &&
				event.GetParameter("key_identifier", 0) == Rml::Input::KI_ESCAPE)
			{
				cancel();
				render();
				event.StopPropagation();
			}
			break;
		default:
			break;
		}
	}

	void AudioPartEditor::press(Rml::Event& event)
	{
		if (m_resizeCommitted)
		{
			clearResize();
			render();
		}
		// The document's mousedown (ProcessEvent) has ended a gesture whose mouseup never came already.
		m_gesture = Gesture::None;
		begin(event);
		if (m_gesture != Gesture::None)
			listen(true);
	}

	bool AudioPartEditor::cancel()
	{
		listen(false);
		const Gesture gesture = std::exchange(m_gesture, Gesture::None);
		const bool rectangle = gesture == Gesture::SelectRectangle || gesture == Gesture::MuteRectangle ||
			gesture == Gesture::ZoomRectangle || gesture == Gesture::Comp;
		renderRectangle();
		m_rectangleBase.clear();
		const bool sized = gesture == Gesture::ResizeStart || gesture == Gesture::ResizeEnd;
		if (sized || m_resizeCommitted)
			clearResize();
		if (gesture == Gesture::Range)
		{
			m_range.reset();
			renderRange();
		}
		if (gesture == Gesture::Curve)
		{
			m_curveEvent = 0;
			m_curvePreview.clear();
			m_curveBase.clear();
			m_curvePoint.reset();
			m_curveBend.reset();
			m_drawnCurve.clear();
			renderVolumes();
		}
		if (gesture == Gesture::Audition)
			m_binding.send("audition.stop");
		return rectangle || sized || gesture == Gesture::Move || gesture == Gesture::MoveVertical ||
			gesture == Gesture::PartStart || gesture == Gesture::PartEnd || gesture == Gesture::Range ||
			gesture == Gesture::Curve;
	}

	void AudioPartEditor::listen(bool document)
	{
		if (Rml::Element* listened = m_listened.get())
		{
			listened->RemoveEventListener(Rml::EventId::Mouseup, this);
			listened->RemoveEventListener(Rml::EventId::Mousedown, this, true);
			listened->RemoveEventListener(Rml::EventId::Keydown, this, true);
			listened->RemoveEventListener(Rml::EventId::Mousemove, this, true);
			listened->RemoveEventListener(Rml::EventId::Mouseout, this);
		}
		m_listened.reset();
		if (const Rml::Element* root = m_root.get(); document && root != nullptr)
			if (Rml::ElementDocument* owner = root->GetOwnerDocument())
			{
				owner->AddEventListener(Rml::EventId::Mouseup, this);
				// In the capture phase: before the press reaches the root or anything else in the document.
				owner->AddEventListener(Rml::EventId::Mousedown, this, true);
				owner->AddEventListener(Rml::EventId::Keydown, this, true);
				owner->AddEventListener(Rml::EventId::Mousemove, this, true);
				owner->AddEventListener(Rml::EventId::Mouseout, this);
				m_listened = owner->GetObserverPtr();
			}
	}

	void AudioPartEditor::begin(Rml::Event& event)
	{
		Rml::Element* root = m_root.get();
		Rml::Element* target = event.GetTargetElement();
		if (Rml::Element* ruler = root->QuerySelector(".ape-ruler"); ruler != nullptr && inside(target, ruler))
		{
			// While the independent track loop is on, Ctrl (Cmd) and a click set its start and Alt (Opt) and a click
			// its end (reference manual p. 1142), snapped as the display's positions are.
			const bool setsStart = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
			if (m_view.value("trackLoop", false) && (setsStart || event.GetParameter("alt_key", 0) != 0))
			{
				const TimeContext time = projectTime(m_project, m_userFrames.framesPerSecond());
				const int64_t ticks = std::max<int64_t>(0, time.tempo.toTicks(std::max(0.0, snap(at(event).first))));
				m_binding.send(
					"editor.set", {{"editor", m_name}, {setsStart ? "trackLoopStart" : "trackLoopEnd", ticks}});
				return;
			}
			// A drag down in the ruler's lower half zooms in, up zooms out, around where it started, which stays under
			// the mouse as it goes across (#719, p. 101). The upper half is for the locators.
			const float y = event.GetParameter("mouse_y", 0.0F);
			if (y < ruler->GetAbsoluteOffset(Rml::BoxArea::Border).y +
					(ruler->GetBox().GetSize(Rml::BoxArea::Border).y / 2.0F))
				return;
			m_pressed.reset();
			m_gesture = Gesture::Zoom;
			m_zoomLeft = ruler->GetAbsoluteOffset(Rml::BoxArea::Border).x;
			m_zoomWidth = std::max(ruler->GetBox().GetSize(Rml::BoxArea::Border).x, 1.0F);
			m_zoomAnchor =
				m_zoom.from() + (((event.GetParameter("mouse_x", 0.0F) - m_zoomLeft) / m_zoomWidth) * m_zoom.length());
			m_zoomPressY = y;
			m_zoomLength = m_zoom.length();
			m_zoomBefore = zoomState();
			return;
		}
		// Show Part Borders' markers move the active part's start or end (p. 702).
		if (const Rml::Element* border = withAttribute(target, "edge", root);
			border != nullptr && border->IsClassSet("ape-part-border"))
		{
			const uint64_t active = m_view.value("activePart", uint64_t{0});
			const auto part = m_parts.find(active);
			if (part == m_parts.end() || !part->second.editable || part->second.locked)
				return;
			const bool start = attribute(*border, "edge") == "start";
			m_pressed.reset();
			m_pressedMouse = {event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
			m_dragged = false;
			m_gesture = start ? Gesture::PartStart : Gesture::PartEnd;
			m_draggedPart = active;
			m_partEdge = start ? part->second.start : part->second.end;
			m_resizeGrab = at(event).first - m_partEdge;
			return;
		}
		if (!inside(target, root->QuerySelector(".ape-display")))
			return;
		suspendAutoScroll();
		const Rml::Vector2f pressMouse{event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
		if (m_tool == AudioPartTool::RangeSelection ||
			(m_tool == AudioPartTool::ObjectSelection && m_combine && upperHalf(at(event).second, pressMouse)))
		{
			startRange(event);
			return;
		}
		if (m_tool == AudioPartTool::Zoom)
		{
			// The zoom tool zooms in by 2 around the click, with Alt (Opt) out, or to the time of a rectangle dragged
			// (p. 101; vertically too only with Zoom Tool Standard Mode off, and the editor has no vertical zoom).
			m_pressed.reset();
			m_pressedMouse = {event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
			m_dragged = false;
			m_zoomOut = event.GetParameter("alt_key", 0) != 0;
			startRectangle(false, false);
			m_gesture = Gesture::ZoomRectangle;
			return;
		}
		const bool shift = event.GetParameter("shift_key", 0) != 0;
		const bool ctrl = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
		const double seconds = at(event).first;
		m_pressedMouse = {event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
		m_dragged = false;
		const Event* pressed = eventOf(target);
		const bool inactive = pressed != nullptr && !pressed->editable;
		if (inactive)
			pressed = nullptr;
		m_pressed.reset();
		if (pressed != nullptr)
			m_pressed = *pressed;
		m_pressedInClip = 0.0;
		m_pressedAhead = {0.0, 0};
		m_intoEvent = 0.0F;
		if (Rml::Element* element = withAttribute(target, "event", root); pressed != nullptr && element != nullptr)
		{
			// The press's place in the pressed event's element: its time in the clip, and px kept half a pixel off the
			// element's edges (movedAt()). From the element, not the event: until the editor shows the engine's answer
			// to a move, the element shows where the move took it, in time and lane.
			if (std::find(m_aheadEvents.begin(), m_aheadEvents.end(), pressed->id) != m_aheadEvents.end())
				m_pressedAhead = m_ahead;
			m_pressedInClip = clipFrameAt(*pressed, seconds - (pressed->start + m_pressedAhead.first));
			const Rml::Vector2f corner = element->GetAbsoluteOffset(Rml::BoxArea::Border);
			const float height = element->GetBox().GetSize(Rml::BoxArea::Border).y;
			const float inEvent = m_pressedMouse.y - corner.y;
			m_intoEvent =
				std::clamp(inEvent, std::min(0.5F, height / 2.0F), std::max(height - 0.5F, height / 2.0F)) - inEvent;
		}
		switch (m_tool)
		{
		case AudioPartTool::ObjectSelection:
			if (m_range)
			{
				m_range.reset();
				renderRange();
			}
			if (pressed == nullptr)
			{
				if (!inactive)
					startRectangle(false, shift || ctrl);
				if (!shift && !ctrl)
					select({}); // a click in the empty display deselects
				return;
			}
			if (const Rml::Element* handle = withAttribute(target, "edge", root);
				handle != nullptr && handle->IsClassSet("ape-resize-handle") && !pressed->locked)
			{
				clearResize();
				const bool start = attribute(*handle, "edge") == "start";
				m_gesture = start ? Gesture::ResizeStart : Gesture::ResizeEnd;
				m_resizeGrab = seconds - (start ? pressed->start : pressed->end) - m_pressedAhead.first;
				if (!selected(*pressed))
					select({pressed->id});
				return;
			}
			if (shift)
			{
				std::vector<uint64_t> events = m_selection;
				const auto found = std::find(events.begin(), events.end(), pressed->id);
				if (found != events.end())
					events.erase(found);
				else
					events.push_back(pressed->id);
				select(std::move(events));
				return;
			}
			// With Ctrl, a drag moves across lanes only (p. 699) and a click toggles the selection.
			m_gesture = ctrl ? Gesture::MoveVertical : Gesture::Move;
			if (!ctrl && !selected(*pressed))
				select({pressed->id});
			return;
		case AudioPartTool::RangeSelection:
			startRange(event);
			return;
		case AudioPartTool::Draw:
			if (pressed != nullptr)
				curveDown(*pressed, ctrl, shift);
			return;
		case AudioPartTool::Erase:
			if (pressed != nullptr)
				edit(m_strings.text("undo.erase"),
					Json::array({{{"command", "event.remove"}, {"parameters", {{"events", {pressed->id}}}}}}));
			return;
		case AudioPartTool::Split:
		{
			// At the snapped position; on a selected event, every selected event there.
			if (pressed == nullptr)
				return;
			Json ids = Json::array({pressed->id});
			if (selected(*pressed))
			{
				ids = Json::array();
				for (const Event* each : selectedEvents())
					ids.push_back(each->id);
			}
			const double cut = snap(seconds);
			if (cut > pressed->start && cut < pressed->end)
				edit(m_strings.text("undo.split"),
					Json::array({{{"command", "event.split"},
						{"parameters",
							{{"events", ids}, {"positions", {samples(cut)}}, {"zeroCrossing", zeroCrossing()}}}}}));
			return;
		}
		case AudioPartTool::Glue:
		{
			// Glues the event to the one on its lane that continues it in the clip, as after a split; the engine glues
			// no other audio events in a part, so a click on one that nothing continues does nothing.
			if (pressed == nullptr)
				return;
			const auto next = std::find_if(m_events.begin(), m_events.end(),
				[&](const Event& each) { return each.lane == pressed->lane && continues(*pressed, each); });
			if (next != m_events.end())
				edit(m_strings.text("undo.glue"),
					Json::array({{{"command", "event.glue"}, {"parameters", {{"events", {pressed->id, next->id}}}}}}));
			return;
		}
		case AudioPartTool::Mute:
			if (!inactive)
				startRectangle(true, false);
			return;
		case AudioPartTool::Comp:
		{
			// A click brings the take to the front; a drag on a lane comps the range (p. 228).
			m_compLane = std::clamp(at(event).second, 0, std::max(0, lanes() - 1));
			m_compStart = seconds;
			m_draggedTo = m_pressedMouse;
			m_gesture = Gesture::Comp;
			return;
		}
		case AudioPartTool::TimeWarp:
			// The drag warps: the musical position pressed plays where the mouse is released, or a warp marker
			// moves there (pp. 1465-1466).
			m_warpPress = seconds;
			m_gesture = Gesture::TimeWarp;
			return;
		case AudioPartTool::Zoom:
			return; // handled above
		case AudioPartTool::Play:
		case AudioPartTool::Scrub:
		{
			// Auditions the track of the event pressed, or of the active part, from the mouse until the release
			// (pp. 700-701); the play tool up to the end of that part.
			const auto part =
				m_parts.find(pressed != nullptr ? pressed->part : m_view.value("activePart", uint64_t{0}));
			if (part == m_parts.end())
				return;
			const int64_t position = std::max<int64_t>(0, samples(seconds));
			Json parameters = {{"track", part->second.track}, {"position", position}};
			if (m_tool == AudioPartTool::Play)
			{
				const int64_t end = samples(part->second.end);
				if (end <= position)
					return; // after the part's end
				parameters["end"] = end;
				if (m_auditionLevel < 1.0)
					parameters["level"] = m_auditionLevel;
			}
			m_auditioned = part->second.track;
			m_auditioning = false; // the tool's audition replaces the button's
			renderAudition();
			m_gesture = Gesture::Audition;
			m_binding.send(m_tool == AudioPartTool::Play ? "audition.start" : "audition.scrub", std::move(parameters));
			return;
		}
		}
	}

	void AudioPartEditor::drag(Rml::Event& event)
	{
		if (m_gesture == Gesture::None)
			return;
		if (m_gesture == Gesture::Range)
		{
			m_draggedTo = {event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
			m_dragged = dragged(event);
			updateRange(m_draggedTo);
			renderRange();
			return;
		}
		if (m_gesture == Gesture::Curve)
		{
			m_draggedTo = {event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
			m_dragged = dragged(event);
			curveMove(m_draggedTo);
			return;
		}
		if (m_gesture == Gesture::Comp || m_gesture == Gesture::TimeWarp)
		{
			m_draggedTo = {event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
			m_dragged = dragged(event);
			if (m_gesture == Gesture::Comp)
				renderRectangle();
			return;
		}
		if (m_gesture == Gesture::Zoom)
		{
			const double down = (event.GetParameter("mouse_y", 0.0F) - m_zoomPressY) / dpRatio();
			const double length = m_zoomLength * std::pow(2.0, -down / TimelineZoom<double>::g_zoomDrag);
			const double fraction = (event.GetParameter("mouse_x", 0.0F) - m_zoomLeft) / m_zoomWidth;
			showRange(m_zoomAnchor, fraction, length);
			return;
		}
		if (m_gesture == Gesture::Audition)
		{
			if (m_tool == AudioPartTool::Scrub)
				m_binding.send("audition.scrub",
					{{"track", m_auditioned}, {"position", std::max<int64_t>(0, samples(at(event).first))}});
			return;
		}
		if (draggingBorder())
		{
			if (dragged(event))
			{
				m_draggedTo = {event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
				renderPartBorders();
			}
			return;
		}
		if (!dragged(event) || !m_pressed)
			return; // a click only selects
		m_draggedTo = {event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
		if (resizing())
		{
			resizeAgain();
			return;
		}
		updateMoved();
		preview();
	}

	void AudioPartEditor::preview()
	{
		if (!moving() || !m_dragged || !m_pressed)
			return;
		const auto [dt, dl] = m_moved;
		const Rml::Element* events = m_root.get()->QuerySelector(".ape-events");
		if (events == nullptr)
			return;
		// What release() moves: the selected events, or with Ctrl the pressed one if it isn't selected.
		const bool alone = m_gesture == Gesture::MoveVertical && !selected(*m_pressed);
		m_ahead = m_moved;
		m_aheadEvents.clear();
		for (int i = 0; i < events->GetNumChildren(); ++i)
		{
			Rml::Element* element = events->GetChild(i);
			const Event* shown = eventOf(element);
			if (shown != nullptr && (alone ? shown->id == m_pressed->id : selected(*shown)))
			{
				place(*element, shown->shownStart + dt, shown->shownEnd + dt, std::max(shown->lane + dl, 0));
				m_aheadEvents.push_back(shown->id);
			}
		}
	}

	void AudioPartEditor::release(Rml::Event& event)
	{
		if (m_gesture == Gesture::Range)
		{
			finishRange(event);
			return;
		}
		if (m_gesture == Gesture::Curve)
		{
			const Rml::Vector2f mouse{event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
			curveUp(mouse);
			listen(false);
			m_gesture = Gesture::None;
			renderVolumes();
			return;
		}
		if (m_gesture == Gesture::ZoomRectangle)
		{
			releaseZoomRectangle(event);
			return;
		}
		if (rectangleGesture())
		{
			releaseRectangle(event);
			return;
		}
		if (draggingBorder())
		{
			if (dragged(event))
			{
				const double to =
					partEdgeAt({event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)});
				const int64_t delta = samples(to) - samples(m_partEdge);
				if (delta != 0)
					edit(m_strings.text("undo.resize"),
						Json::array({{{"command", "event.resize"},
							{"parameters",
								{{"events", {m_draggedPart}},
									{"edge", m_gesture == Gesture::PartStart ? "start" : "end"}, {"delta", delta}}}}}));
			}
			listen(false);
			m_gesture = Gesture::None;
			renderPartBorders();
			return;
		}
		if (resizing())
		{
			const Json parameters =
				resizeParameters({event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)});
			const bool commit = dragged(event) && !parameters.empty() && parameters.at("delta") != 0;
			listen(false);
			m_gesture = Gesture::None;
			if (commit)
			{
				m_resizeCommitted = true;
				edit(m_strings.text("undo.resize"),
					Json::array({{{"command", "event.resize"}, {"parameters", parameters}}}));
			}
			else
			{
				clearResize();
				render();
			}
			return;
		}
		if (m_gesture == Gesture::Comp || m_gesture == Gesture::TimeWarp)
		{
			const Rml::Vector2f mouse{event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)};
			const bool moved = dragged(event);
			const bool comp = m_gesture == Gesture::Comp;
			listen(false);
			m_gesture = Gesture::None;
			if (comp)
				compUp(mouse, moved);
			else
				timeWarpUp(mouse, moved);
			renderRectangle();
			return;
		}
		listen(false);
		const Gesture gesture = std::exchange(m_gesture, Gesture::None);
		if (gesture == Gesture::Zoom)
		{
			// The drag in the ruler is one step of the zoom history.
			if (m_zoomBefore.from != m_zoom.from() || m_zoomBefore.length != m_zoom.length())
			{
				m_zoomUndo.push_back(m_zoomBefore);
				m_zoomRedo.clear();
			}
			return;
		}
		if (gesture == Gesture::None)
			return;
		if (gesture == Gesture::Audition)
		{
			m_binding.send("audition.stop");
			return;
		}
		const bool isDrag = dragged(event); // a click only selects, even on an event off the grid
		if (!m_pressed)
			return;
		const auto [seconds, lane] =
			movedAt(Rml::Vector2f(event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)));
		// The time from the event as the engine will have it by then: a move the element showed at the press and the
		// project shown doesn't have yet is queued before this one.
		const double dt =
			gesture == Gesture::Move && isDrag ? movedBy(*m_pressed, seconds) - m_pressedAhead.first : 0.0;
		const int dl = isDrag ? lane - m_pressed->lane : 0;
		if (gesture == Gesture::MoveVertical && !isDrag)
		{
			// A click with Ctrl adds the event to the selection or takes it out; a drag doesn't, also when it ends with
			// the event on the lane under the mouse.
			std::vector<uint64_t> events = m_selection;
			const auto found = std::find(events.begin(), events.end(), m_pressed->id);
			if (found != events.end())
				events.erase(found);
			else
				events.push_back(m_pressed->id);
			select(std::move(events));
			return;
		}
		// The selected events, or with Ctrl the pressed one if it isn't selected: each with its lane.
		std::vector<std::pair<uint64_t, int>> moved;
		for (const Event* each : selectedEvents())
			moved.emplace_back(each->id, each->lane);
		if (gesture == Gesture::MoveVertical && !selected(*m_pressed))
			moved = {{m_pressed->id, m_pressed->lane}};
		Json ids = Json::array();
		std::map<int, Json> lanes; // the events by the lane they go to
		for (const auto& [id, from] : moved)
		{
			ids.push_back(id);
			// Also back to the lane the project shown has, from the one a queued move takes the events to.
			if (isDrag && (dl != 0 || m_pressedAhead.second != 0))
				lanes[std::max(from + dl, 0)].push_back(id);
		}
		Json commands = Json::array();
		if (samples(dt) != 0)
			commands.push_back({{"command", "event.move"}, {"parameters", {{"events", ids}, {"delta", samples(dt)}}}});
		for (auto& [to, events] : lanes)
			commands.push_back({{"command", "event.set"}, {"parameters", {{"events", events}, {"lane", to}}}});
		edit(m_strings.text("undo.move"), std::move(commands));
	}

	// With the object selection tool, a double click on an event opens it in the sample editor.
	void AudioPartEditor::doubleClick(Rml::Event& event)
	{
		if (m_tool != AudioPartTool::ObjectSelection)
			return;
		if (const Rml::Element* handle = withAttribute(event.GetTargetElement(), "edge", m_root.get());
			handle != nullptr && handle->IsClassSet("ape-resize-handle"))
			return;
		cancel(); // the second press's move
		const Event* pressed = eventOf(event.GetTargetElement());
		if (pressed == nullptr)
			return;
		if (m_openSample)
			m_openSample(pressed->id);
		else
			m_binding.send("sampleEditor.open", {{"event", pressed->id}});
	}
}
