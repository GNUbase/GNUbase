// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/midiremotepanel.h"

#include "ui/docking.h"
#include "ui/keycommands.h"
#include "ui/localization.h"
#include "ui/rmlui.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/Property.h>
#include <RmlUi/Core/StringUtilities.h>
#include <RmlUi/Core/Traits.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		class MidiRemoteFrame final : public Rml::Element
		{
		public:
			explicit MidiRemoteFrame(const Rml::String& tag) : Rml::Element(tag) {}

			void setOnResize(std::function<void()> onResize) { m_onResize = std::move(onResize); }

		protected:
			void OnResize() override
			{
				Rml::Element::OnResize();
				if (m_onResize)
					m_onResize();
				if (Rml::Context* context = GetContext())
					context->RequestNextUpdate(0.0);
			}

		private:
			std::function<void()> m_onResize;
		};

		// The gap between controls and the smallest size a control may take, in dp; a control never grows past its
		// place in the surface, so small controls don't overlap. Zoom 1 shows the whole surface in the tab; the zoom
		// limits are relative to that, and g_fallbackUnit is used until the tab has a size.
		constexpr double g_gap = 4.0;
		constexpr double g_minControl = 12.0;
		constexpr double g_padding = 4.0;
		constexpr double g_gridCell = 36.0;
		constexpr double g_fallbackUnit = 56.0;
		constexpr double g_minZoom = 0.25;
		constexpr double g_maxZoom = 8.0;
		// How long the incoming indicator stays lit after another controller's last movement, in milliseconds.
		constexpr std::chrono::milliseconds g_incomingHold{500};

		std::string encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}

		void setClass(Rml::Element* element, const char* name, bool set)
		{
			if (element != nullptr && element->IsClassSet(name) != set)
				element->SetClass(name, set);
		}

		void setText(Rml::Element* element, const std::string& text)
		{
			if (element == nullptr)
				return;
			const std::string rml = encode(text);
			if (element->GetInnerRML() != rml)
				element->SetInnerRML(rml);
		}

		void setDisabled(Rml::Element* element, bool disabled)
		{
			if (element == nullptr || element->HasAttribute("disabled") == disabled)
				return;
			if (disabled)
				element->SetAttribute("disabled", "");
			else
				element->RemoveAttribute("disabled");
		}

		void setChecked(Rml::Element* element, bool checked)
		{
			if (element == nullptr || element->HasAttribute("checked") == checked)
				return;
			if (checked)
				element->SetAttribute("checked", "");
			else
				element->RemoveAttribute("checked");
		}

		bool textField(const Rml::Element* element)
		{
			return element != nullptr && element->GetTagName() == "input" &&
				element->GetAttribute<Rml::String>("type", "text") != "checkbox";
		}

		Rml::Property dp(double value)
		{
			return {static_cast<float>(value), Rml::Unit::DP};
		}

		std::string percentage(double value)
		{
			return std::to_string(std::lround(value * 100.0)) + "%";
		}

		std::string mappingKey(const Json* mapping)
		{
			return mapping != nullptr && mapping->is_object() && mapping->contains("target")
				? mapping->at("target").dump()
				: std::string("none");
		}

		struct Place
		{
			double x = 0.0;
			double y = 0.0;
			double width = 1.0;
			double height = 1.0;
		};

		// The control types of the MIDI Controller Surface Editor (reference manual pp. 1029-1030). An X/Y pad, an X/Y
		// joystick and a push encoder add two controls.
		struct PaletteType
		{
			const char* id;
			const char* labelId;
			const char* engineType;
			const char* secondType;
			const char* baseName;
			const char* secondBaseName;

			bool learnable() const
			{
				return secondType == nullptr && std::string_view(engineType) != "keys" &&
					std::string_view(engineType) != "panel";
			}
		};
		constexpr PaletteType g_palette[] = {
			{"knob", "midiRemote.type.knob", "knob", nullptr, "Knob", nullptr},
			{"fader", "midiRemote.type.fader", "fader", nullptr, "Fader", nullptr},
			{"button", "midiRemote.type.button", "button", nullptr, "Button", nullptr},
			{"pad", "midiRemote.type.pad", "pad", nullptr, "Trigger Pad", nullptr},
			{"pitchbend", "midiRemote.type.pitchbend", "pitchbend", nullptr, "Pitchbend", nullptr},
			{"modulation", "midiRemote.type.modulation", "modulation", nullptr, "Modulation", nullptr},
			{"xyPad", "midiRemote.type.xyPad", "knob", "knob", "XY Pad X", "XY Pad Y"},
			{"joystick", "midiRemote.type.joystick", "knob", "knob", "Joystick X", "Joystick Y"},
			{"pushEncoder", "midiRemote.type.pushEncoder", "encoder", "button", "Push Encoder", "Push Encoder Push"},
			{"keys", "midiRemote.type.keys", "keys", nullptr, "Keys", nullptr},
			{"lamp", "midiRemote.type.lamp", "lamp", nullptr, "Lamp", nullptr},
			{"panel", "midiRemote.type.panel", "panel", nullptr, "Blind Panel", nullptr},
		};

		const PaletteType* paletteType(const std::string& id)
		{
			for (const PaletteType& type : g_palette)
				if (id == type.id)
					return &type;
			return nullptr;
		}

		bool drawnOnly(const std::string& type)
		{
			return type == "keys" || type == "panel";
		}

		Place placeOf(const Json& control)
		{
			Place place;
			place.x = control.value("x", 0.0);
			place.y = control.value("y", 0.0);
			place.width = control.value("width", 1.0);
			place.height = control.value("height", 1.0);
			if (place.width <= 0.0)
				place.width = 1.0;
			if (place.height <= 0.0)
				place.height = 1.0;
			return place;
		}

		std::string uniqueName(const Json& controls, const std::string& base)
		{
			for (int number = 1;; ++number)
			{
				const std::string name = base + " " + std::to_string(number);
				const bool taken = std::any_of(controls.begin(), controls.end(),
					[&name](const Json& control) { return control.value("name", std::string()) == name; });
				if (!taken)
					return name;
			}
		}

		Json defaultMessage(const std::string& engineType)
		{
			const bool bend = engineType == "pitchbend";
			return {{"status", bend ? "pitchBend" : "cc"}, {"channel", 0}, {"number", 0}, {"valueMode", "absolute"},
				{"minimum", 0}, {"maximum", bend ? 16383 : 127}};
		}

		struct Layout
		{
			std::vector<Place> places;
			double minX = 0.0;
			double minY = 0.0;
			double maxX = 1.0;
			double maxY = 1.0;
		};

		// Where the controls of a surface are: the places the script gave them, or a grid when it gave none.
		Layout layoutOf(const Json& controls)
		{
			Layout layout;
			bool placed = false;
			for (const Json& control : controls)
				if (control.contains("x") || control.contains("y") || control.contains("width") ||
					control.contains("height"))
					placed = true;
			if (!placed)
			{
				const size_t columns = std::max<size_t>(1,
					std::min<size_t>(8,
						static_cast<size_t>(
							std::ceil(std::sqrt(static_cast<double>(std::max<size_t>(controls.size(), 1)))))));
				for (size_t i = 0; i < controls.size(); ++i)
				{
					const size_t column = i % columns;
					const size_t row = i / columns;
					layout.places.push_back({static_cast<double>(column), static_cast<double>(row), 1.0, 1.0});
				}
			}
			else
			{
				for (const Json& control : controls)
				{
					Place place;
					place.x = control.value("x", 0.0);
					place.y = control.value("y", 0.0);
					place.width = control.value("width", 1.0);
					place.height = control.value("height", 1.0);
					if (place.width <= 0.0)
						place.width = 1.0;
					if (place.height <= 0.0)
						place.height = 1.0;
					layout.places.push_back(place);
				}
			}
			if (!layout.places.empty())
			{
				layout.minX = layout.minY = std::numeric_limits<double>::max();
				layout.maxX = layout.maxY = std::numeric_limits<double>::lowest();
				for (const Place& place : layout.places)
				{
					layout.minX = std::min(layout.minX, place.x);
					layout.minY = std::min(layout.minY, place.y);
					layout.maxX = std::max(layout.maxX, place.x + place.width);
					layout.maxY = std::max(layout.maxY, place.y + place.height);
				}
				if (layout.maxX <= layout.minX)
					layout.maxX = layout.minX + 1.0;
				if (layout.maxY <= layout.minY)
					layout.maxY = layout.minY + 1.0;
			}
			return layout;
		}

		std::string panelRml()
		{
			return R"(
<midi-remoteframe class="midi-remote-panel">
	<div class="midi-remote-info-line" data-i18n-help="help.midiRemote.infoLine" help-link="controller-surfaces.md" sections="midiRemoteInfoLine" contextmenu="midi-remote-info-setup">
		<div class="midi-remote-section" section="overview" data-i18n-label="midiRemote.section.overview">
			<button class="icon-only" action="overview" data-i18n-title="midiRemote.overview" data-i18n-help="help.midiRemote.overview"><svg class="icon" src="../icons/general-menu.svg"/></button>
		</div>
		<div class="midi-remote-section midi-remote-group" section="controller" data-i18n-label="midiRemote.section.controller" data-i18n-help="help.midiRemote.controller">
			<button action="previousController" data-i18n-title="midiRemote.previousController">&lt;</button>
			<span class="midi-controller-name text-label" data-i18n-user=""></span>
			<span class="midi-incoming" data-i18n-title="midiRemote.incoming"><svg class="icon" src="../icons/general-rhombus.svg"/></span>
			<button action="nextController" data-i18n-title="midiRemote.nextController">&gt;</button>
			<button action="editSurface" data-i18n-title="midiRemote.editSurface" data-i18n="midiRemote.editShort" data-i18n-help="help.midiRemote.editSurface"></button>
			<div class="midi-controller-editor-tools hidden">
				<button action="undoEdit" data-i18n-title="midiRemote.undo" data-i18n="midiRemote.undo" data-i18n-help="help.midiRemote.undoEdit"></button>
				<button action="redoEdit" data-i18n-title="midiRemote.redo" data-i18n="midiRemote.redo" data-i18n-help="help.midiRemote.redoEdit"></button>
				<button action="closeEditor" data-i18n-title="midiRemote.closeEditor" data-i18n="midiRemote.closeEditor" data-i18n-help="help.midiRemote.closeEditor"></button>
			</div>
		</div>
		<div class="midi-remote-section midi-remote-group" section="page" data-i18n-label="midiRemote.section.page" data-i18n-help="help.midiRemote.page">
			<button action="previousPage" data-i18n-title="midiRemote.previousPage">&lt;</button>
			<select action="page" data-i18n-title="midiRemote.mappingPage"/>
			<button action="nextPage" data-i18n-title="midiRemote.nextPage">&gt;</button>
		</div>
		<div class="midi-remote-section midi-remote-group" section="zoom" data-i18n-label="midiRemote.section.zoom" data-i18n-help="help.midiRemote.zoom">
			<button action="zoomOut" data-i18n-title="midiRemote.zoomOut">-</button>
			<button action="zoomIn" data-i18n-title="midiRemote.zoomIn">+</button>
			<button action="zoomFit" data-i18n-title="midiRemote.zoomFit" data-i18n="midiRemote.fitShort"></button>
		</div>
		<div class="midi-remote-section midi-remote-field midi-last-touched" section="lastTouched" data-i18n-label="midiRemote.section.lastTouched" data-i18n-help="help.midiRemote.lastTouched">
			<span class="midi-field-label text-small" data-i18n="midiRemote.lastTouched"></span>
			<span class="midi-field-description text-small" data-i18n-user=""></span>
			<span class="midi-field-value text-small" data-i18n-user=""></span>
		</div>
		<div class="midi-remote-section midi-remote-field midi-last-hovered" section="lastHovered" data-i18n-label="midiRemote.section.lastHovered" data-i18n-help="help.midiRemote.lastHovered">
			<span class="midi-field-label text-small" data-i18n="midiRemote.lastHovered"></span>
			<span class="midi-field-description text-small" data-i18n-user=""></span>
			<span class="midi-field-value text-small" data-i18n-user=""></span>
		</div>
		<div class="midi-remote-section midi-remote-group scripting" section="scripting" data-i18n-label="midiRemote.section.scripting" data-i18n-help="help.midiRemote.scripting">
			<button action="reloadScripts" data-i18n-title="midiRemote.reloadScripts" data-i18n="midiRemote.reloadShort"></button>
			<button action="openScriptsFolder" data-i18n-title="midiRemote.openScriptsFolder" data-i18n="midiRemote.folderShort"></button>
			<button action="showRectangles" type="toggle" data-i18n-title="midiRemote.showRectangles" data-i18n="midiRemote.rectanglesShort"></button>
			<button action="separateWindow" data-i18n-title="midiRemote.separateWindow" data-i18n="midiRemote.windowShort"></button>
		</div>
	</div>
	<div class="midi-remote-body">
		<div class="midi-remote-overview hidden">
			<div class="midi-overview-title text-small" data-i18n="midiRemote.overviewTitle"></div>
			<div class="midi-overview-actions">
				<button class="midi-overview-add" action="addSurface" data-i18n="midiRemote.addSurface" data-i18n-help="help.midiRemote.addSurface"></button>
			</div>
			<div class="midi-overview-list" data-i18n-help="help.midiRemote.overview" help-link="controller-surfaces.md"></div>
		</div>
		<div class="midi-remote-surface">
			<div class="midi-surface-canvas hidden" data-i18n-help="help.midiRemote.surface" help-link="controller-surfaces.md"></div>
			<div class="midi-empty" data-i18n="midiRemote.noSurfaces"></div>
		</div>
		<div class="midi-controller-editor hidden">
			<div class="midi-controller-editor-message text-small" data-i18n-help="help.midiRemote.editor.messageBoard"></div>
			<div class="midi-controller-editor-toolbar">
				<div class="midi-controller-editor-palette" data-i18n-help="help.midiRemote.editor.palette">
					<div class="midi-controller-editor-label text-small" data-i18n="midiRemote.editor.controls"></div>
					<div class="midi-controller-editor-types"></div>
				</div>
				<div class="midi-controller-editor-actions" data-i18n-help="help.midiRemote.editor.actions">
					<button action="addControl" data-i18n="midiRemote.editor.addControl" data-i18n-help="help.midiRemote.editor.actions"></button>
					<button action="learnPlace" data-i18n="midiRemote.editor.learn" data-i18n-help="help.midiRemote.editor.actions"></button>
					<button action="removeControl" data-i18n="midiRemote.editor.removeControl" data-i18n-help="help.midiRemote.editor.actions"></button>
				</div>
			</div>
			<div class="midi-controller-editor-main">
				<div class="midi-controller-editor-display" data-i18n-help="help.midiRemote.editor.display">
					<div class="midi-controller-editor-grid"></div>
				</div>
				<div class="midi-controller-editor-properties" data-i18n-help="help.midiRemote.editor.properties">
					<div class="midi-controller-editor-label text-small" data-i18n="midiRemote.editor.properties"></div>
					<div class="midi-controller-editor-fields"></div>
				</div>
			</div>
		</div>
	</div>
</midi-remoteframe>)";
		}
	}

	MidiRemotePanel::MidiRemotePanel(EngineBinding& binding, ProjectReads& reads, const StringTable& strings,
		Rml::Element& root, const KeyCommands& keys, std::function<void(const std::string& folder)> openFolder,
		std::function<void()> separateWindow, std::function<void()> openAdd)
		: m_binding(binding), m_reads(reads), m_strings(strings), m_keys(keys), m_openFolder(std::move(openFolder)),
		  m_separateWindow(std::move(separateWindow)), m_openAdd(std::move(openAdd))
	{
		root.SetInnerRML(panelRml());
		localize(root, m_strings);
		Rml::Element* content = root.GetFirstChild();
		m_root = content != nullptr ? content->GetObserverPtr() : nullptr;
		if (m_root)
		{
			m_root->AddEventListener(Rml::EventId::Click, this);
			m_root->AddEventListener(Rml::EventId::Change, this);
			m_root->AddEventListener(Rml::EventId::Blur, this, true); // blur doesn't bubble
			m_root->AddEventListener(Rml::EventId::Mouseover, this);
			m_root->AddEventListener(Rml::EventId::Keydown, this);
		}
		if (auto* frame = dynamic_cast<MidiRemoteFrame*>(content))
			frame->setOnResize(
				[this, alive = std::weak_ptr<bool>(m_alive)]
				{
					if (!alive.expired())
					{
						refresh();
						requestSurfaceFit();
					}
				});
		if (Rml::ElementDocument* document = root.GetOwnerDocument())
		{
			m_document = document->GetObserverPtr();
			document->AddEventListener(Rml::EventId::Resize, this);
			document->AddEventListener(Rml::EventId::Tabchange, this);
			const Rml::ElementPtr holder = document->CreateElement("div");
			holder->SetInnerRML(setupPaneRml("midi-remote-info-setup", "midiRemoteInfoLine"));
			Rml::Element* pane = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
			m_setupPane = pane->GetObserverPtr();
			sectionsAdded(root);
			sectionsAdded(*pane);
		}
		m_subscriptions.push_back(
			m_binding.on("controllerSurface.changed", [this](const engine::Event&) { requestList(); }));
		m_subscriptions.push_back(
			m_binding.on("controllerSurface.touched", [this](const engine::Event& event) { touch(event.data); }));
		m_subscriptions.push_back(
			m_binding.on("controllerSurface.failed", [this](const engine::Event&) { requestList(); }));
		// A step that changed only channels or a bus's volume leaves the surface's tracks, channels and parameters as
		// they were, so each step of a fader drag reads no project (#1881).
		m_subscriptions.push_back(m_binding.on("history.changed",
			[this](const engine::Event& changed)
			{
				if (!changedOnly(changed, {"channel.changed", "bus.volume.changed", "bus.sections.changed"}))
					requestProject();
			}));
		m_subscriptions.push_back(
			m_binding.on("channel.changed", [this](const engine::Event& event) { channelChanged(event); }));
		// A hosted instrument may tell its parameters only after it loaded: ask for their names again, so that a
		// control mapped to one shows its name at once (modulatorspanel.cpp does the same).
		m_subscriptions.push_back(m_binding.on("instrument.parametersChanged",
			[this](const engine::Event& event)
			{
				if (!event.data.value("metadata", false))
					return;
				const auto channel = event.data.find("channel");
				if (channel == event.data.end() || !channel->is_number())
					return;
				if (m_parametersAsked.erase(channel->get<uint64_t>()) == 0)
					return;
				if (isShown())
					render();
			}));
		m_subscriptions.push_back(m_binding.on("project.reset", [this](const engine::Event&) { requestProject(); }));
		// A layout change can show the tab again after updates skipped while it was hidden.
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				if (event.data.at("values").contains("ui.layout"))
					refresh();
			}));
	}

	MidiRemotePanel::~MidiRemotePanel()
	{
		*m_alive = false;
		if (Rml::Element* root = m_root.get())
		{
			root->RemoveEventListener(Rml::EventId::Click, this);
			root->RemoveEventListener(Rml::EventId::Change, this);
			root->RemoveEventListener(Rml::EventId::Blur, this, true);
			root->RemoveEventListener(Rml::EventId::Mouseover, this);
			root->RemoveEventListener(Rml::EventId::Keydown, this);
		}
		if (Rml::Element* document = m_document.get())
		{
			document->RemoveEventListener(Rml::EventId::Resize, this);
			document->RemoveEventListener(Rml::EventId::Tabchange, this);
		}
		if (Rml::Element* pane = m_setupPane.get())
			if (Rml::Element* parent = pane->GetParentNode())
				parent->RemoveChild(pane);
	}

	void MidiRemotePanel::editSurface(const std::string& id)
	{
		if (id.empty())
			return;
		if (id != m_selected)
			cancelLearn();
		m_pendingEditor = id;
		m_selected = id;
		m_overview = false;
		m_editing = true;
		m_edit = EditorState();
		clearIncoming();
		render();
		if (m_listStale)
			refresh();
	}

	Rml::Element* MidiRemotePanel::find(const char* selector) const
	{
		Rml::Element* root = m_root.get();
		return root != nullptr ? root->QuerySelector(selector) : nullptr;
	}

	double MidiRemotePanel::dpRatio() const
	{
		const Rml::Element* root = m_root.get();
		const Rml::Context* context = root != nullptr ? root->GetContext() : nullptr;
		return context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0;
	}

	bool MidiRemotePanel::isShown() const
	{
		const Rml::Element* root = m_root.get();
		return root != nullptr && root->IsVisible(true);
	}

	void MidiRemotePanel::refresh()
	{
		if (!isShown())
			return;
		if (m_listStale)
			requestList();
		if (m_projectStale)
			requestProject();
	}

	void MidiRemotePanel::channelChanged(const engine::Event& changed)
	{
		const auto described = changed.data.find("channel");
		if (described == changed.data.end() || !described->is_object())
			return;
		const uint64_t id = described->value("id", uint64_t{0});
		const std::string instrument = described->value("instrument", std::string());
		for (Channel& channel : m_channels)
		{
			if (channel.id != id)
				continue;
			if (channel.instrument == instrument)
				return;
			channel.instrument = instrument;
			m_parametersAsked.erase(id);
			if (isShown())
				render();
			else
				m_projectStale = true;
			return;
		}
	}

	void MidiRemotePanel::requestList()
	{
		if (!isShown())
		{
			m_listStale = true;
			return;
		}
		m_listStale = false;
		m_binding.send("controllerSurface.list", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					showList(result.value);
			});
	}

	void MidiRemotePanel::showList(const Json& list)
	{
		m_list = list;
		const Json& surfaces = m_list.at("surfaces");
		const auto exists = [&surfaces](const std::string& id)
		{
			return std::any_of(surfaces.begin(), surfaces.end(),
				[&id](const Json& each) { return each.value("surface", std::string()) == id; });
		};
		if (!m_pendingEditor.empty() && exists(m_pendingEditor))
		{
			const bool changed = m_selected != m_pendingEditor || !m_editing;
			m_selected = m_pendingEditor;
			m_pendingEditor.clear();
			m_overview = false;
			m_editing = true;
			if (changed)
				m_edit = EditorState();
		}
		if (surfaces.empty())
		{
			m_selected.clear();
			if (m_pendingEditor.empty())
				m_editing = false;
		}
		else if (m_selected.empty() || !exists(m_selected))
		{
			m_selected = surfaces.front().at("surface").get<std::string>();
		}
		if (m_editing)
		{
			const Json* shown = surface();
			if (shown != nullptr && !shown->value("editor", false))
			{
				m_editing = false;
				m_edit = EditorState();
			}
			else if (shown != nullptr && !m_edit.selected.empty() &&
				std::none_of(shown->at("controls").begin(), shown->at("controls").end(),
					[this](const Json& control) { return control.value("name", std::string()) == m_edit.selected; }))
			{
				m_edit.selected.clear();
			}
		}
		if (m_edit.placed)
		{
			const Json* shown = surface();
			const Json* control = selectedControl();
			if (shown == nullptr || control == nullptr || m_selected != m_edit.placedSurface ||
				m_edit.selected != m_edit.placedControl)
			{
				m_edit.placed = false;
			}
			else
			{
				const Place place = placeOf(*control);
				if (place.x == m_edit.placedX && place.y == m_edit.placedY && place.width == m_edit.placedWidth &&
					place.height == m_edit.placedHeight)
					m_edit.placed = false;
			}
		}
		render();
	}

	void MidiRemotePanel::requestProject()
	{
		if (!isShown())
		{
			m_projectStale = true;
			return;
		}
		m_projectStale = false;
		m_reads.read(
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					showProject(result.value);
			});
	}

	void MidiRemotePanel::showProject(const Json& project)
	{
		std::map<uint64_t, std::string> instruments;
		for (const Json& channel : project.value("channels", Json::array()))
			instruments[channel.value("id", uint64_t{0})] = channel.value("instrument", std::string());
		std::vector<Channel> channels;
		for (const Json& track : project.value("tracks", Json::array()))
			if (const auto channel = track.value("channel", uint64_t{0}); channel != 0)
			{
				const auto instrument = instruments.find(channel);
				channels.push_back({channel, instrument != instruments.end() ? instrument->second : std::string()});
			}
		// A project change may add or remove a plug-in or an instrument, whose parameter names the channel didn't have
		// when parameter.list was read. Ask again, but keep the names shown until the answer arrives, so that the
		// history.changed of every gesture doesn't make mapped parameters flicker.
		m_parametersAsked.clear();
		m_channels = std::move(channels);
		render();
	}

	void MidiRemotePanel::ensureParameters(uint64_t channel)
	{
		if (!isShown() || !m_parametersAsked.insert(channel).second)
			return;
		m_binding.send("parameter.list", {{"channel", channel}},
			[this, alive = std::weak_ptr<bool>(m_alive), channel](const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_parameters[channel] = result.ok() ? result.value.value("parameters", Json::array()) : Json::array();
				render();
			});
	}

	const Json* MidiRemotePanel::surface() const
	{
		if (m_selected.empty())
			return nullptr;
		for (const Json& each : m_list.at("surfaces"))
			if (each.value("surface", std::string()) == m_selected)
				return &each;
		return nullptr;
	}

	const Json* MidiRemotePanel::selectedControl() const
	{
		const Json* shown = surface();
		if (shown == nullptr || m_edit.selected.empty())
			return nullptr;
		for (const Json& control : shown->at("controls"))
			if (control.value("name", std::string()) == m_edit.selected)
				return &control;
		return nullptr;
	}

	const Json* MidiRemotePanel::pageOf(const Json& shown)
	{
		const std::string active = shown.value("page", std::string());
		for (const Json& page : shown.at("pages"))
			if (page.value("name", std::string()) == active)
				return &page;
		return nullptr;
	}

	const Json* MidiRemotePanel::mappingOf(const Json& shown, const std::string& control)
	{
		const Json* page = pageOf(shown);
		if (page == nullptr)
			return nullptr;
		const Json& mappings = page->at("mappings");
		const auto found = mappings.find(control);
		return found != mappings.end() ? &*found : nullptr;
	}

	std::string MidiRemotePanel::describeMapping(const Json* mapping)
	{
		if (mapping == nullptr || !mapping->is_object() || !mapping->contains("target"))
			return m_strings.text("midiRemote.unmapped");
		const Json& target = mapping->at("target");
		const std::string type = target.value("type", std::string());
		if (type == "parameter")
		{
			const auto channel = target.find("channel");
			const bool focused = channel == target.end() || channel->is_null();
			const std::string name = parameterName(target);
			if (focused)
				return m_strings.text("midiRemote.focusedTrack") + ": " + name;
			return m_strings.text("midiRemote.channel", {{"number", std::to_string(channel->get<int>() + 1)}}) + ": " +
				name;
		}
		if (type == "page")
		{
			if (const auto page = target.find("page"); page != target.end() && page->is_string())
				return m_strings.text("midiRemote.pageFunction", {{"page", page->get<std::string>()}});
			return m_strings.text(
				target.value("step", 0) < 0 ? "midiRemote.previousPageFunction" : "midiRemote.nextPageFunction");
		}
		const std::string command = target.value("command", std::string());
		const std::string description = command.empty() ? std::string() : m_keys.description(command);
		return description.empty() ? command : description;
	}

	std::string MidiRemotePanel::parameterName(const Json& target)
	{
		const Json& parameterTarget = target.at("target");
		std::string fallback = parameterTarget.value("type", std::string());
		const auto channel = target.find("channel");
		if (channel != target.end() && channel->is_number_integer())
		{
			const auto position = channel->get<size_t>();
			if (position < m_channels.size())
			{
				const uint64_t id = m_channels.at(position).id;
				ensureParameters(id);
				const auto found = m_parameters.find(id);
				if (found != m_parameters.end())
					for (const Json& parameter : found->second)
						if (parameter.value("target", Json()) == parameterTarget)
							return parameter.value("name", fallback);
			}
		}
		if (fallback == "volume")
			return m_strings.text("midiRemote.volume");
		if (fallback == "pan")
			return m_strings.text("midiRemote.pan");
		if (fallback == "mute")
			return m_strings.text("midiRemote.mute");
		return fallback;
	}

	void MidiRemotePanel::requestParameterText(const Json* mapping, std::function<void(const std::string&)> done)
	{
		if (!isShown() || mapping == nullptr || !mapping->is_object() || !mapping->contains("target"))
			return;
		const Json& target = mapping->at("target");
		if (target.value("type", std::string()) != "parameter" || !target.contains("target"))
			return;
		const auto channel = target.find("channel");
		if (channel == target.end() || !channel->is_number_integer())
			return;
		const auto position = channel->get<size_t>();
		if (position >= m_channels.size())
			return;
		m_binding.send("parameter.get", {{"channel", m_channels.at(position).id}, {"target", target.at("target")}},
			[alive = std::weak_ptr<bool>(m_alive), done = std::move(done)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				const auto parameter = result.value.find("parameter");
				if (parameter != result.value.end())
					done(parameter->value("text", std::string()));
			});
	}

	void MidiRemotePanel::render()
	{
		if (!m_root)
			return;
		renderInfo();
		renderOverview();
		renderSurface();
		renderEditor();
	}

	void MidiRemotePanel::renderInfo()
	{
		setClass(m_root.get(), "rectangles", m_rectangles);
		setChecked(find("[action=showRectangles]"), m_rectangles);
		updateIncoming();
		const Json* shown = surface();
		const Json& surfaces = m_list.at("surfaces");
		Rml::Element* name = find(".midi-controller-name");
		if (name != nullptr)
		{
			std::string text;
			if (m_overview)
				text = m_strings.text("midiRemote.overview");
			else if (shown != nullptr)
				text = shown->at("surface").get<std::string>();
			setText(name, text);
		}
		const bool multiple = surfaces.size() > 1;
		setDisabled(find("[action=previousController]"), !multiple);
		setDisabled(find("[action=nextController]"), !multiple);
		const bool hasSurface = shown != nullptr && !m_overview;
		const bool multiplePages = hasSurface && shown->at("pages").size() > 1;
		setDisabled(find("[action=previousPage]"), !multiplePages);
		setDisabled(find("[action=nextPage]"), !multiplePages);
		setDisabled(find("select[action=page]"), !hasSurface);
		setDisabled(find("[action=zoomOut]"), !hasSurface);
		setDisabled(find("[action=zoomIn]"), !hasSurface);
		setDisabled(find("[action=zoomFit]"), !hasSurface);
		fillPages(hasSurface ? shown : nullptr);
		const bool editable = hasSurface && shown != nullptr && shown->value("editor", false);
		if (m_editing && shown != nullptr && !shown->value("editor", false))
			m_editing = false;
		setDisabled(find("[action=editSurface]"), !editable || m_editing);
		setClass(find(".midi-controller-editor-tools"), "hidden", !m_editing);
		setDisabled(find("[action=undoEdit]"), !hasSurface || shown == nullptr || !shown->value("canUndo", false));
		setDisabled(find("[action=redoEdit]"), !hasSurface || shown == nullptr || !shown->value("canRedo", false));
		showLastTouched();
		showLastHovered();
	}

	void MidiRemotePanel::fillPages(const Json* shown)
	{
		Rml::Element* element = find("select[action=page]");
		if (element == nullptr || rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(element) == nullptr)
			return;
		const std::string active = shown != nullptr ? shown->value("page", std::string()) : std::string();
		widgets::Options options;
		if (shown != nullptr)
			for (const Json& page : shown->at("pages"))
			{
				const std::string name = page.value("name", std::string());
				options.emplace_back(name, name);
			}
		m_showing = true;
		widgets::fill(*element, options, active);
		widgets::markUserOptions(*element);
		m_showing = false;
	}

	void MidiRemotePanel::showLastTouched()
	{
		if (find(".midi-last-touched .midi-field-description") == nullptr)
			return;
		const Json* shown = surface();
		const Json touched = shown != nullptr ? shown->value("touched", Json()) : Json();
		if (!touched.is_object())
		{
			m_touchedKey.clear();
			m_touchedControl.clear();
			m_touchedFunction.clear();
			m_touchedValue.clear();
			showTouchedText();
			return;
		}
		const std::string control = touched.value("control", std::string());
		const Json* mapping = mappingOf(*shown, control);
		const std::string key =
			m_selected + "\n" + control + "\n" + touched.value("value", Json()).dump() + "\n" + mappingKey(mapping);
		m_touchedControl = control;
		m_touchedFunction = describeMapping(mapping);
		if (key != m_touchedKey && isShown())
		{
			m_touchedKey = key;
			const Json value = touched.value("value", Json());
			m_touchedValue = value.is_number() ? percentage(value.get<double>()) : std::string();
			requestParameterText(mapping,
				[this, alive = std::weak_ptr<bool>(m_alive), key](const std::string& text)
				{
					if (alive.expired() || key != m_touchedKey)
						return;
					m_touchedValue = text;
					showTouchedText();
				});
		}
		showTouchedText();
	}

	void MidiRemotePanel::showTouchedText()
	{
		Rml::Element* description = find(".midi-last-touched .midi-field-description");
		Rml::Element* value = find(".midi-last-touched .midi-field-value");
		if (description == nullptr || value == nullptr)
			return;
		setText(description,
			m_touchedControl.empty() ? m_strings.text("midiRemote.noControl")
									 : m_touchedControl + " · " + m_touchedFunction);
		setText(value, m_touchedValue);
	}

	void MidiRemotePanel::showLastHovered()
	{
		if (find(".midi-last-hovered .midi-field-description") == nullptr)
			return;
		const Json* shown = surface();
		if (shown == nullptr || m_hoveredControl.empty() || m_hoveredSurface != m_selected || m_overview)
		{
			m_hoveredKey.clear();
			m_hoveredControl.clear();
			m_hoveredFunction.clear();
			m_hoveredValue.clear();
			showHoveredText();
			return;
		}
		const Json* mapping = mappingOf(*shown, m_hoveredControl);
		const std::string key = m_selected + "\n" + m_hoveredControl + "\n" + mappingKey(mapping);
		m_hoveredFunction = describeMapping(mapping);
		if (key != m_hoveredKey && isShown())
		{
			m_hoveredKey = key;
			m_hoveredValue.clear();
			requestParameterText(mapping,
				[this, alive = std::weak_ptr<bool>(m_alive), key](const std::string& text)
				{
					if (alive.expired() || key != m_hoveredKey)
						return;
					m_hoveredValue = text;
					showHoveredText();
				});
		}
		showHoveredText();
	}

	void MidiRemotePanel::showHoveredText()
	{
		Rml::Element* description = find(".midi-last-hovered .midi-field-description");
		Rml::Element* value = find(".midi-last-hovered .midi-field-value");
		if (description == nullptr || value == nullptr)
			return;
		setText(description,
			m_hoveredControl.empty() ? m_strings.text("midiRemote.noControl")
									 : m_hoveredControl + " · " + m_hoveredFunction);
		setText(value, m_hoveredValue);
	}

	void MidiRemotePanel::renderOverview()
	{
		Rml::Element* overview = find(".midi-remote-overview");
		Rml::Element* list = find(".midi-overview-list");
		if (overview == nullptr || list == nullptr)
			return;
		const bool show = m_overview && !m_editing;
		setClass(overview, "hidden", !show);
		if (!show)
			return;
		std::string rml;
		for (const Json& each : m_list.at("surfaces"))
		{
			const std::string id = each.value("surface", std::string());
			const bool connected = each.value("connected", false);
			rml += R"(<div class="midi-overview-item)" + std::string(id == m_selected ? " selected" : "") +
				R"(" surface=")" + encode(id) + R"("><span class="midi-overview-name text-label" data-i18n-user="">)" +
				encode(id) + R"(</span><span class="midi-overview-status text-small)" +
				std::string(connected ? " connected" : "") + R"(">)" +
				encode(m_strings.text(connected ? "midiRemote.connected" : "midiRemote.disconnected")) +
				"</span></div>";
		}
		if (list->GetInnerRML() != rml)
			list->SetInnerRML(rml);
	}

	void MidiRemotePanel::renderSurface()
	{
		Rml::Element* area = find(".midi-remote-surface");
		Rml::Element* canvas = find(".midi-surface-canvas");
		Rml::Element* empty = find(".midi-empty");
		if (area == nullptr || canvas == nullptr || empty == nullptr)
			return;
		const bool overview = m_overview || m_editing;
		setClass(area, "hidden", overview);
		const Json* shown = surface();
		const bool visible = !overview && shown != nullptr;
		setClass(canvas, "hidden", !visible);
		setClass(empty, "hidden", visible);
		if (!visible)
		{
			if (canvas->GetInnerRML().find("midi-surface") != std::string::npos)
				canvas->SetInnerRML("");
			return;
		}
		const Json& controls = shown->at("controls");
		const Layout layout = layoutOf(controls);
		const double extentWidth = layout.maxX - layout.minX;
		const double extentHeight = layout.maxY - layout.minY;
		const std::pair<double, double> available = availableSize();
		double unit = g_fallbackUnit;
		if (available.first > 0.0 && available.second > 0.0)
			unit = std::min(available.first / extentWidth, available.second / extentHeight);
		else
			requestSurfaceFit();
		const double scale = unit * m_zoom;
		const Json touched = shown->value("touched", Json());
		std::string rml = R"(<div class="midi-surface">)";
		for (size_t i = 0; i < controls.size(); ++i)
		{
			const Json& control = controls.at(i);
			const std::string name = control.value("name", std::string());
			const std::string type = control.value("type", std::string());
			const Json* mapping = mappingOf(*shown, name);
			std::string classes = "midi-control type-" + type;
			if (control.value("shape", std::string("rectangular")) == "circular")
				classes += " shape-circular";
			if (mapping != nullptr)
				classes += " mapped";
			if (touched.is_object() && touched.value("control", std::string()) == name)
				classes += " touched";
			if (m_selected == m_hoveredSurface && name == m_hoveredControl)
				classes += " hovered";
			const Place& place = layout.places.at(i);
			if (place.width * scale < g_minControl || place.height * scale < g_minControl)
				classes += " compact";
			rml += R"(<div class=")" + classes + R"(" control=")" + encode(name) + R"(" data-i18n-user="">)" +
				R"(<div class="midi-control-name text-label">)" + encode(name) + R"(</div>)" +
				R"(<div class="midi-control-function text-small">)" + encode(describeMapping(mapping)) + R"(</div>)" +
				R"(<div class="midi-control-place text-small">)" +
				encode(widgets::format(static_cast<float>(place.x)) + ", " +
					widgets::format(static_cast<float>(place.y)) + " · " +
					widgets::format(static_cast<float>(place.width)) + " × " +
					widgets::format(static_cast<float>(place.height))) +
				"</div></div>";
		}
		rml += "</div>";
		canvas->SetInnerRML(rml);
		Rml::Element* inner = canvas->QuerySelector(".midi-surface");
		if (inner == nullptr)
			return;
		inner->SetProperty(Rml::PropertyId::Width, dp(extentWidth * scale));
		inner->SetProperty(Rml::PropertyId::Height, dp(extentHeight * scale));
		std::map<std::string, const Place*> byName;
		for (size_t i = 0; i < controls.size(); ++i)
			byName[controls.at(i).value("name", std::string())] = &layout.places.at(i);
		Rml::ElementList elements;
		inner->QuerySelectorAll(elements, ".midi-control");
		for (Rml::Element* element : elements)
		{
			const auto found = byName.find(std::string(element->GetAttribute<Rml::String>("control", "")));
			if (found == byName.end())
				continue;
			const Place& place = *found->second;
			const double cellWidth = place.width * scale;
			const double cellHeight = place.height * scale;
			element->SetProperty(Rml::PropertyId::Left, dp((place.x - layout.minX) * scale));
			element->SetProperty(Rml::PropertyId::Top, dp((place.y - layout.minY) * scale));
			element->SetProperty(
				Rml::PropertyId::Width, dp(std::min(cellWidth, std::max(cellWidth - g_gap, g_minControl))));
			element->SetProperty(
				Rml::PropertyId::Height, dp(std::min(cellHeight, std::max(cellHeight - g_gap, g_minControl))));
		}
	}

	void MidiRemotePanel::renderEditor()
	{
		Rml::Element* editor = find(".midi-controller-editor");
		if (editor == nullptr)
			return;
		const Json* shown = surface();
		if (m_editing && shown != nullptr && !shown->value("editor", false))
			m_editing = false;
		const bool active = m_editing && shown != nullptr && shown->value("editor", false);
		setClass(editor, "hidden", !active);
		if (!active)
			return;
		const Json learn = shown->value("learn", Json());
		const char* messageId =
			m_edit.placement ? "midiRemote.editor.messagePlacement" : "midiRemote.editor.messageEdit";
		if (!learn.is_null() && learn.is_string() && !learn.get<std::string>().empty())
			messageId = "midiRemote.editor.learning";
		setText(find(".midi-controller-editor-message"), m_strings.text(messageId));

		std::string palette;
		for (const PaletteType& type : g_palette)
			palette += R"(<button class="midi-type type-)" + std::string(type.id) +
				(m_edit.type == type.id ? " selected" : "") + R"(" action="selectType" type=")" + type.id + R"(">)" +
				encode(m_strings.text(type.labelId)) + "</button>";
		if (Rml::Element* types = find(".midi-controller-editor-types"))
		{
			if (types->GetInnerRML() != palette)
				types->SetInnerRML(palette);
		}
		const PaletteType* type = paletteType(m_edit.type);
		setDisabled(find("[action=addControl]"), !m_edit.placement);
		setDisabled(find("[action=learnPlace]"), !m_edit.placement || type == nullptr || !type->learnable());
		setDisabled(find("[action=removeControl]"), m_edit.placement || selectedControl() == nullptr);

		const Json& controls = shown->at("controls");
		int columns = 8;
		int rows = 4;
		const auto extend = [&](double x, double y, double width, double height)
		{
			columns = std::max(columns, static_cast<int>(std::ceil(x + width)) + 1);
			rows = std::max(rows, static_cast<int>(std::ceil(y + height)) + 1);
		};
		for (const Json& control : controls)
		{
			const Place place = placeOf(control);
			extend(place.x, place.y, place.width, place.height);
		}
		if (m_edit.placement)
			extend(m_edit.cursorX, m_edit.cursorY, m_edit.cursorWidth, m_edit.cursorHeight);
		Rml::Element* grid = find(".midi-controller-editor-grid");
		if (grid == nullptr)
			return;
		m_edit.gridColumns = columns;
		m_edit.gridRows = rows;
		// The cells are the repeating background of the grid: no element per cell, however far a control lies.
		std::string rml;
		for (const Json& control : controls)
		{
			const std::string name = control.value("name", std::string());
			const std::string controlType = control.value("type", std::string());
			std::string classes = "midi-controller-editor-control midi-control type-" + controlType;
			if (control.value("shape", std::string("rectangular")) == "circular")
				classes += " shape-circular";
			if (name == m_edit.selected)
				classes += " selected mapped";
			const std::string typeId = "midiRemote.type." + controlType;
			const auto typeLabel = m_strings.text(typeId);
			rml += R"(<div class=")" + classes + R"(" control=")" + encode(name) + R"(" data-i18n-user="">)" +
				R"(<div class="midi-control-name text-label">)" + encode(name) + R"(</div>)" +
				R"(<div class="midi-control-function text-small">)" + encode(typeLabel) + "</div></div>";
		}
		if (m_edit.placement)
			rml += R"(<div class="midi-controller-editor-cursor midi-control touched"></div>)";
		grid->SetInnerRML(rml);
		grid->SetProperty(Rml::PropertyId::Width, dp(columns * g_gridCell));
		grid->SetProperty(Rml::PropertyId::Height, dp(rows * g_gridCell));
		std::map<std::string, Place> byName;
		for (const Json& control : controls)
			byName[control.value("name", std::string())] = placeOf(control);
		Rml::ElementList elements;
		grid->QuerySelectorAll(elements, ".midi-controller-editor-control");
		for (Rml::Element* element : elements)
		{
			const auto found = byName.find(std::string(element->GetAttribute<Rml::String>("control", "")));
			if (found == byName.end())
				continue;
			const Place& place = found->second;
			element->SetProperty(Rml::PropertyId::Left, dp(place.x * g_gridCell));
			element->SetProperty(Rml::PropertyId::Top, dp(place.y * g_gridCell));
			element->SetProperty(Rml::PropertyId::Width, dp(std::max(8.0, (place.width * g_gridCell) - 2.0)));
			element->SetProperty(Rml::PropertyId::Height, dp(std::max(8.0, (place.height * g_gridCell) - 2.0)));
		}
		if (Rml::Element* cursor = grid->QuerySelector(".midi-controller-editor-cursor"))
		{
			cursor->SetProperty(Rml::PropertyId::Left, dp(m_edit.cursorX * g_gridCell));
			cursor->SetProperty(Rml::PropertyId::Top, dp(m_edit.cursorY * g_gridCell));
			cursor->SetProperty(Rml::PropertyId::Width, dp(m_edit.cursorWidth * g_gridCell));
			cursor->SetProperty(Rml::PropertyId::Height, dp(m_edit.cursorHeight * g_gridCell));
		}
		Rml::Element* fields = find(".midi-controller-editor-fields");
		if (fields == nullptr)
			return;
		if (const Json* control = selectedControl(); control != nullptr)
		{
			renderProperties(fields, *control);
		}
		else if (m_edit.propertiesKey != "<none>")
		{
			fields->SetInnerRML(encode(m_strings.text("midiRemote.editor.noSelection")));
			m_edit.propertiesKey = "<none>";
		}
	}

	void MidiRemotePanel::renderProperties(Rml::Element* fields, const Json& control)
	{
		const std::string key = m_selected + "\n" + control.dump();
		const std::string type = control.value("type", std::string());
		if (m_edit.propertiesKey != key)
		{
			m_edit.propertiesKey = key;
			renderPropertiesMarkup(fields, control);
		}
		setDisabled(find("#midi-prop-learn"), drawnOnly(type));
	}

	void MidiRemotePanel::renderPropertiesMarkup(Rml::Element* fields, const Json& control)
	{
		const std::string type = control.value("type", std::string());
		m_edit.propertyValues.clear();
		const auto label = [this](const char* id) { return encode(m_strings.text(id)); };
		const auto row = [&label](const char* labelId, const std::string& element)
		{
			return R"(<div class="midi-prop-row"><label class="midi-prop-label">)" + label(labelId) + "</label>" +
				element + "</div>";
		};
		const auto textInput = [this, &row](
								   const char* labelId, const char* id, const char* field, const std::string& value)
		{
			m_edit.propertyValues[field] = value;
			return row(labelId,
				R"(<input type="text" class="text midi-prop-input" id=")" + std::string(id) + R"(" data-field=")" +
					field + R"(" value=")" + encode(value) + R"("/>)");
		};
		const auto select = [&row](const char* labelId, const char* id, const char* field,
								const std::vector<std::pair<std::string, std::string>>& options,
								const std::string& current)
		{
			std::string element =
				R"(<select class="midi-prop-select" id=")" + std::string(id) + R"(" data-field=")" + field + R"(">)";
			for (const auto& [value, text] : options)
				element += R"(<option value=")" + encode(value) + R"(")" + (value == current ? " selected" : "") + ">" +
					encode(text) + "</option>";
			element += "</select>";
			return row(labelId, element);
		};
		const auto number = [](double value) { return widgets::format(static_cast<float>(value)); };
		std::string rml = R"(<div class="midi-prop-row"><span class="midi-prop-label">)" +
			label("midiRemote.editor.name") + R"(</span><span class="midi-prop-name" data-i18n-user="">)" +
			encode(control.value("name", std::string())) + "</span></div>";
		const Place place = placeOf(control);
		rml += textInput("midiRemote.editor.x", "midi-prop-x", "x", number(place.x));
		rml += textInput("midiRemote.editor.y", "midi-prop-y", "y", number(place.y));
		rml += textInput("midiRemote.editor.width", "midi-prop-width", "width", number(place.width));
		rml += textInput("midiRemote.editor.height", "midi-prop-height", "height", number(place.height));
		if (!drawnOnly(type))
		{
			const Json message = control.value("message", Json::object());
			const std::string status = message.value("status", std::string("cc"));
			const std::string messageChoice = status == "cc14" || status == "nrpn" ? "cc" : status;
			std::vector<std::pair<std::string, std::string>> messages;
			for (const char* choice : {"note", "cc", "pitchBend", "channelPressure", "polyPressure"})
				messages.emplace_back(choice, m_strings.text(std::string("midiRemote.message.") + choice));
			rml += select("midiRemote.editor.message", "midi-prop-message", "message", messages, messageChoice);
			if (messageChoice == "cc")
			{
				std::vector<std::pair<std::string, std::string>> resolutions;
				for (const char* resolution : {"standard", "cc14", "nrpn"})
					resolutions.emplace_back(resolution == std::string("standard") ? "cc" : resolution,
						m_strings.text(std::string("midiRemote.resolution.") + resolution));
				rml +=
					select("midiRemote.editor.resolution", "midi-prop-resolution", "resolution", resolutions, status);
			}
			rml += textInput("midiRemote.editor.channel", "midi-prop-channel", "channel",
				std::to_string(message.value("channel", 0) + 1));
			if (status != "pitchBend" && status != "channelPressure")
				rml += textInput("midiRemote.editor.number", "midi-prop-number", "number",
					std::to_string(message.value("number", 0)));
			if (status == "cc")
			{
				std::vector<std::pair<std::string, std::string>> modes;
				for (const char* mode :
					{"absolute", "relativeSignedBit", "relativeBinaryOffset", "relativeTwosComplement"})
					modes.emplace_back(mode, m_strings.text(std::string("midiRemote.valueMode.") + mode));
				rml += select("midiRemote.editor.valueMode", "midi-prop-valueMode", "valueMode", modes,
					message.value("valueMode", std::string("absolute")));
			}
			rml += textInput("midiRemote.editor.minimum", "midi-prop-minimum", "minimum",
				std::to_string(message.value("minimum", 0)));
			rml += textInput("midiRemote.editor.maximum", "midi-prop-maximum", "maximum",
				std::to_string(message.value("maximum", 127)));
			rml +=
				R"(<label class="midi-prop-check"><input type="checkbox" id="midi-prop-transmit" data-field="transmit")" +
				std::string(control.value("transmit", true) ? " checked" : "") + "/><span>" +
				label("midiRemote.editor.transmit") + "</span></label>";
		}
		if (type == "lamp" || type == "panel")
		{
			std::vector<std::pair<std::string, std::string>> shapes;
			for (const char* shape : {"rectangular", "circular"})
				shapes.emplace_back(shape, m_strings.text(std::string("midiRemote.shape.") + shape));
			rml += select("midiRemote.editor.shape", "midi-prop-shape", "shape", shapes,
				control.value("shape", std::string("rectangular")));
		}
		if (type == "keys")
		{
			rml += textInput("midiRemote.editor.firstKey", "midi-prop-firstKey", "firstKey",
				std::to_string(control.value("firstKey", 0)));
			rml += textInput("midiRemote.editor.lastKey", "midi-prop-lastKey", "lastKey",
				std::to_string(control.value("lastKey", 127)));
		}
		rml += R"(<button action="learnControl" id="midi-prop-learn">)" + label("midiRemote.editor.midiMonitor") +
			"</button>";
		// Filling the lists selects their values, which announces changes that aren't the user's.
		m_showing = true;
		fields->SetInnerRML(rml);
		m_showing = false;
	}

	void MidiRemotePanel::selectControl(const std::string& name)
	{
		if (name.empty())
			return;
		if (m_edit.selected != name)
		{
			cancelLearn();
			m_edit.placed = false;
		}
		m_edit.selected = name;
		m_edit.placement = false;
		if (Rml::Element* root = m_root.get())
			root->Focus();
		renderEditor();
	}

	void MidiRemotePanel::addEditorControl()
	{
		const Json* shown = surface();
		const PaletteType* type = paletteType(m_edit.type);
		if (shown == nullptr || !shown->value("editor", false) || type == nullptr)
			return;
		const Json& controls = shown->at("controls");
		Json list = Json::array();
		const auto add = [&](const char* controlType, const char* baseName, double x)
		{
			const std::string name = uniqueName(controls, baseName);
			Json control = {{"name", name}, {"type", controlType}, {"x", x}, {"y", m_edit.cursorY},
				{"width", m_edit.cursorWidth}, {"height", m_edit.cursorHeight}};
			if (!drawnOnly(controlType))
				control["message"] = defaultMessage(controlType);
			list.push_back(std::move(control));
		};
		add(type->engineType, type->baseName, m_edit.cursorX);
		if (type->secondType != nullptr)
			add(type->secondType, type->secondBaseName, m_edit.cursorX + m_edit.cursorWidth);
		m_binding.send("controllerSurface.addControl", {{"surface", m_selected}, {"controls", std::move(list)}});
	}

	void MidiRemotePanel::learnPlacementControl()
	{
		const Json* shown = surface();
		const PaletteType* type = paletteType(m_edit.type);
		if (shown == nullptr || !shown->value("editor", false) || type == nullptr || !type->learnable())
			return;
		if (isLearning())
		{
			cancelLearn();
			return;
		}
		const std::string name = uniqueName(shown->at("controls"), type->baseName);
		m_binding.send("controllerSurface.learn",
			{{"surface", m_selected}, {"control", name}, {"type", type->engineType}, {"x", m_edit.cursorX},
				{"y", m_edit.cursorY}, {"width", m_edit.cursorWidth}, {"height", m_edit.cursorHeight}});
	}

	bool MidiRemotePanel::isLearning() const
	{
		const Json* shown = surface();
		if (shown == nullptr)
			return false;
		const Json learn = shown->value("learn", Json());
		return learn.is_string() && !learn.get<std::string>().empty();
	}

	void MidiRemotePanel::cancelLearn()
	{
		if (!isLearning())
			return;
		m_binding.send("controllerSurface.learn", {{"surface", m_selected}});
	}

	void MidiRemotePanel::sendPropertyChange()
	{
		const Json* shown = surface();
		const Json* control = selectedControl();
		if (shown == nullptr || control == nullptr)
			return;
		const std::string type = control->value("type", std::string());
		const auto value = [this](const char* selector, const std::string& fallback) -> std::string
		{
			const Rml::Element* element = find(selector);
			return element != nullptr ? element->GetAttribute<Rml::String>("value", fallback) : fallback;
		};
		const auto parsed = [&value](const char* selector, double fallback) -> double
		{
			const std::optional<float> number = widgets::parse(value(selector, ""));
			return number ? static_cast<double>(*number) : fallback;
		};
		const Place place = placeOf(*control);
		const double x = std::max(0.0, parsed("#midi-prop-x", place.x));
		const double y = std::max(0.0, parsed("#midi-prop-y", place.y));
		const double width = std::max(1.0, parsed("#midi-prop-width", place.width));
		const double height = std::max(1.0, parsed("#midi-prop-height", place.height));
		Json changes = {{"x", x}, {"y", y}, {"width", width}, {"height", height}};
		bool different = x != place.x || y != place.y || width != place.width || height != place.height;
		const Json currentMessage = control->value("message", Json::object());
		const std::string currentStatus = currentMessage.value("status", std::string("cc"));
		if (drawnOnly(type))
		{
			if (type == "keys")
			{
				auto first = static_cast<int64_t>(std::lround(parsed("#midi-prop-firstKey", 0)));
				auto last = static_cast<int64_t>(std::lround(parsed("#midi-prop-lastKey", 127)));
				first = std::clamp<int64_t>(first, 0, 127);
				last = std::clamp<int64_t>(last, 0, 127);
				if (first > last)
					std::swap(first, last);
				if (first != control->value("firstKey", 0) || last != control->value("lastKey", 127))
				{
					changes["firstKey"] = first;
					changes["lastKey"] = last;
					different = true;
				}
			}
		}
		else
		{
			const std::string choice = value("#midi-prop-message", "cc");
			const std::string status = choice == "cc" ? value("#midi-prop-resolution", "cc") : choice;
			const bool wide = status == "pitchBend" || status == "nrpn" || status == "cc14";
			const bool oldWide = currentStatus == "pitchBend" || currentStatus == "nrpn" || currentStatus == "cc14";
			const int64_t limit = wide ? 16383 : 127;
			int64_t numberLimit = 127;
			if (status == "cc14")
				numberLimit = 31;
			else if (status == "nrpn")
				numberLimit = 16383;
			else if (status == "pitchBend" || status == "channelPressure")
				numberLimit = 0;
			const auto oldChannel = currentMessage.value("channel", 0);
			auto channel = static_cast<int64_t>(std::lround(parsed("#midi-prop-channel", oldChannel + 1))) - 1;
			channel = std::clamp<int64_t>(channel, 0, 15);
			auto number = static_cast<int64_t>(std::lround(parsed("#midi-prop-number", 0)));
			number = std::clamp<int64_t>(number, 0, numberLimit);
			int64_t minimum = 0;
			int64_t maximum = limit;
			if (oldWide == wide)
			{
				minimum = static_cast<int64_t>(std::lround(parsed("#midi-prop-minimum", 0)));
				maximum = static_cast<int64_t>(std::lround(parsed("#midi-prop-maximum", 127)));
				minimum = std::clamp<int64_t>(minimum, 0, limit);
				maximum = std::clamp<int64_t>(maximum, 0, limit);
				if (maximum <= minimum)
				{
					if (minimum < limit)
					{
						maximum = minimum + 1;
					}
					else
					{
						minimum = limit - 1;
						maximum = limit;
					}
				}
			}
			const Json message = {{"status", status}, {"channel", channel}, {"number", number},
				{"valueMode", status == "cc" ? value("#midi-prop-valueMode", "absolute") : std::string("absolute")},
				{"minimum", minimum}, {"maximum", maximum}};
			const Json oldMessage = {{"status", currentStatus}, {"channel", currentMessage.value("channel", 0)},
				{"number", currentMessage.value("number", 0)},
				{"valueMode", currentMessage.value("valueMode", std::string("absolute"))},
				{"minimum", currentMessage.value("minimum", 0)}, {"maximum", currentMessage.value("maximum", 127)}};
			if (message != oldMessage)
			{
				changes["message"] = message;
				different = true;
			}
			const Rml::Element* transmit = find("#midi-prop-transmit");
			const bool checked = transmit != nullptr && transmit->HasAttribute("checked");
			if (checked != control->value("transmit", true))
			{
				changes["transmit"] = checked;
				different = true;
			}
		}
		if (type == "lamp" || type == "panel")
		{
			const std::string shape = value("#midi-prop-shape", control->value("shape", std::string("rectangular")));
			if (shape != control->value("shape", std::string("rectangular")))
			{
				changes["shape"] = shape;
				different = true;
			}
		}
		if (!different)
			return;
		m_edit.placed = false;
		m_binding.send("controllerSurface.updateControl",
			{{"surface", m_selected}, {"control", m_edit.selected}, {"changes", changes}});
	}

	void MidiRemotePanel::markTouched(const std::string& surfaceId, const std::string& control)
	{
		if (surfaceId != m_selected || m_overview)
			return;
		Rml::Element* canvas = find(".midi-surface-canvas");
		if (canvas == nullptr)
			return;
		Rml::ElementList elements;
		canvas->QuerySelectorAll(elements, ".midi-control");
		for (Rml::Element* element : elements)
			setClass(element, "touched", std::string(element->GetAttribute<Rml::String>("control", "")) == control);
	}

	void MidiRemotePanel::selectSurface(const std::string& id)
	{
		if (m_selected != id)
		{
			cancelLearn();
			m_edit.placed = false;
			m_hoveredSurface.clear();
			m_hoveredControl.clear();
			m_hoveredFunction.clear();
			m_hoveredValue.clear();
			m_hoveredKey.clear();
			m_touchedKey.clear();
			m_zoom = 1.0;
		}
		m_selected = id;
		m_overview = false;
		clearIncoming();
		render();
	}

	void MidiRemotePanel::stepController(int step)
	{
		const Json& surfaces = m_list.at("surfaces");
		if (surfaces.empty())
			return;
		size_t index = 0;
		for (size_t i = 0; i < surfaces.size(); ++i)
			if (surfaces.at(i).value("surface", std::string()) == m_selected)
				index = i;
		const int count = static_cast<int>(surfaces.size());
		const auto next = static_cast<size_t>((static_cast<int>(index) + step + count) % count);
		selectSurface(surfaces.at(next).at("surface").get<std::string>());
	}

	void MidiRemotePanel::stepPage(int step)
	{
		const Json* shown = surface();
		if (shown == nullptr || m_overview)
			return;
		const Json& pages = shown->at("pages");
		if (pages.size() < 2)
			return;
		const std::string active = shown->value("page", std::string());
		size_t index = 0;
		for (size_t i = 0; i < pages.size(); ++i)
			if (pages.at(i).value("name", std::string()) == active)
				index = i;
		const int count = static_cast<int>(pages.size());
		const auto next = static_cast<size_t>((static_cast<int>(index) + step + count) % count);
		setPage(pages.at(next).at("name").get<std::string>());
	}

	void MidiRemotePanel::setPage(const std::string& page)
	{
		if (m_selected.empty() || page.empty())
			return;
		const Json* shown = surface();
		if (shown == nullptr || shown->value("page", std::string()) == page)
			return;
		m_binding.send("controllerSurface.set", {{"surface", m_selected}, {"page", page}});
	}

	void MidiRemotePanel::zoom(double factor)
	{
		if (surface() == nullptr || m_overview)
			return;
		m_zoom = std::clamp(m_zoom * factor, g_minZoom, g_maxZoom);
		renderSurface();
	}

	void MidiRemotePanel::zoomFull()
	{
		if (surface() == nullptr || m_overview)
			return;
		m_zoom = 1.0;
		renderSurface();
	}

	void MidiRemotePanel::updateIncoming()
	{
		setClass(find(".midi-incoming"), "active", !m_incoming.empty() && m_incoming != m_selected);
	}

	void MidiRemotePanel::clearIncoming()
	{
		m_incoming.clear();
		m_incomingWatch.reset();
		updateIncoming();
	}

	std::pair<double, double> MidiRemotePanel::availableSize() const
	{
		Rml::Element* body = find(".midi-remote-body");
		const double ratio = dpRatio();
		if (body == nullptr || ratio <= 0.0)
			return {0.0, 0.0};
		return {std::max(0.0, (body->GetClientWidth() / ratio) - (2.0 * g_padding)),
			std::max(0.0, (body->GetClientHeight() / ratio) - (2.0 * g_padding))};
	}

	void MidiRemotePanel::requestSurfaceFit()
	{
		if (m_layoutWatch || !m_root)
			return;
		auto frames = std::make_shared<int>(0);
		m_layoutWatch = m_binding.watch<std::tuple<double, double, int>>(
			m_root.get(),
			[this, frames]
			{
				const std::pair<double, double> size = availableSize();
				return std::make_tuple(size.first, size.second, ++*frames);
			},
			[this](const std::tuple<double, double, int>& state) -> bool
			{
				const auto [width, height, count] = state;
				if (width <= 0.0 || height <= 0.0)
				{
					if (count > 20)
						m_layoutWatch.reset();
					return false;
				}
				m_layoutWatch.reset();
				renderSurface();
				return true;
			});
	}

	void MidiRemotePanel::touch(const Json& data)
	{
		if (!isShown())
		{
			m_listStale = true;
			return;
		}
		const std::string surfaceId = data.value("surface", std::string());
		const std::string control = data.value("control", std::string());
		Json touched = Json::object();
		touched["control"] = control;
		if (const auto value = data.find("value"); value != data.end())
			touched["value"] = *value;
		else
			touched["value"] = nullptr;
		for (Json& each : m_list.at("surfaces"))
			if (each.value("surface", std::string()) == surfaceId)
				each["touched"] = touched;
		if (!surfaceId.empty() && surfaceId != m_selected)
		{
			m_incoming = surfaceId;
			m_incomingAt = std::chrono::steady_clock::now();
			if (!m_incomingWatch)
				m_incomingWatch = m_binding.watch<bool>(
					m_root.get(), [this] { return std::chrono::steady_clock::now() - m_incomingAt >= g_incomingHold; },
					[this](const bool& elapsed)
					{
						if (elapsed)
							clearIncoming();
					});
		}
		updateIncoming();
		if (surfaceId == m_selected)
		{
			markTouched(surfaceId, control);
			showLastTouched();
		}
	}

	void MidiRemotePanel::hover(Rml::Element* target)
	{
		if (m_overview || surface() == nullptr)
			return;
		Rml::Element* control = nullptr;
		for (Rml::Element* up = target; up != nullptr; up = up->GetParentNode())
			if (up->IsClassSet("midi-control"))
			{
				control = up;
				break;
			}
		if (control == nullptr)
			return;
		const auto name = control->GetAttribute<Rml::String>("control", "");
		if (name.empty() || (m_hoveredSurface == m_selected && m_hoveredControl == name))
			return;
		if (Rml::Element* canvas = find(".midi-surface-canvas"))
		{
			Rml::ElementList marked;
			canvas->QuerySelectorAll(marked, ".midi-control.hovered");
			for (Rml::Element* element : marked)
				element->SetClass("hovered", false);
		}
		control->SetClass("hovered", true);
		m_hoveredSurface = m_selected;
		m_hoveredControl = name;
		m_hoveredKey.clear();
		m_hoveredValue.clear();
		showLastHovered();
	}

	void MidiRemotePanel::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		switch (event.GetId())
		{
		case Rml::EventId::Resize:
		case Rml::EventId::Tabchange:
			refresh();
			requestSurfaceFit();
			return;
		case Rml::EventId::Click:
		{
			if (m_editing)
				for (Rml::Element* up = target; up != nullptr && up != m_root.get(); up = up->GetParentNode())
				{
					if (const auto controlName = up->GetAttribute<Rml::String>("control", ""); !controlName.empty())
					{
						selectControl(std::string(controlName));
						return;
					}
					if (up->IsClassSet("midi-controller-editor-grid"))
					{
						const Rml::Vector2f origin = up->GetAbsoluteOffset(Rml::BoxArea::Border);
						const Rml::Vector2f size = up->GetBox().GetSize(Rml::BoxArea::Border);
						const int columns = std::max(1, m_edit.gridColumns);
						const int rows = std::max(1, m_edit.gridRows);
						const double fx =
							size.x > 0.0F ? (event.GetParameter<float>("mouse_x", 0.0F) - origin.x) / size.x : 0.0;
						const double fy =
							size.y > 0.0F ? (event.GetParameter<float>("mouse_y", 0.0F) - origin.y) / size.y : 0.0;
						const int column = std::clamp(static_cast<int>(std::floor(fx * columns)), 0, columns - 1);
						const int row = std::clamp(static_cast<int>(std::floor(fy * rows)), 0, rows - 1);
						if (m_edit.placement)
						{
							m_edit.cursorX = column;
							m_edit.cursorY = row;
						}
						else
						{
							m_edit.selected.clear();
						}
						if (Rml::Element* root = m_root.get())
							root->Focus();
						renderEditor();
						return;
					}
				}
			for (const Rml::Element* up = target; up != nullptr && up != m_root.get(); up = up->GetParentNode())
			{
				if (const auto surfaceId = up->GetAttribute<Rml::String>("surface", ""); !surfaceId.empty())
				{
					selectSurface(std::string(surfaceId));
					return;
				}
				const auto action = up->GetAttribute<Rml::String>("action", "");
				if (!action.empty() && up->GetTagName() == "button")
				{
					if (action == "overview")
					{
						m_overview = !m_overview;
						if (m_overview)
						{
							cancelLearn();
							m_editing = false;
							m_edit = EditorState();
						}
						render();
					}
					else if (action == "editSurface")
					{
						const Json* shown = surface();
						if (shown != nullptr && shown->value("editor", false))
						{
							m_overview = false;
							m_editing = true;
							m_edit = EditorState();
							render();
						}
					}
					else if (action == "closeEditor")
					{
						cancelLearn();
						m_editing = false;
						m_edit = EditorState();
						render();
					}
					else if (action == "undoEdit")
					{
						m_edit.placed = false;
						m_binding.send("controllerSurface.undo", {{"surface", m_selected}});
					}
					else if (action == "redoEdit")
					{
						m_edit.placed = false;
						m_binding.send("controllerSurface.redo", {{"surface", m_selected}});
					}
					else if (action == "addSurface" && m_openAdd)
					{
						m_openAdd();
					}
					else if (action == "selectType")
					{
						const auto type = up->GetAttribute<Rml::String>("type", "");
						if (paletteType(type) != nullptr)
						{
							m_edit.type = type;
							m_edit.placement = true;
							renderEditor();
						}
					}
					else if (action == "addControl")
					{
						addEditorControl();
					}
					else if (action == "learnPlace")
					{
						learnPlacementControl();
					}
					else if (action == "removeControl")
					{
						if (!m_edit.selected.empty())
							m_binding.send("controllerSurface.removeControl",
								{{"surface", m_selected}, {"control", m_edit.selected}});
					}
					else if (action == "learnControl")
					{
						if (!m_edit.selected.empty())
						{
							if (isLearning())
								cancelLearn();
							else
								m_binding.send(
									"controllerSurface.learn", {{"surface", m_selected}, {"control", m_edit.selected}});
						}
					}
					else if (action == "previousController")
					{
						stepController(-1);
					}
					else if (action == "nextController")
					{
						stepController(1);
					}
					else if (action == "previousPage")
					{
						stepPage(-1);
					}
					else if (action == "nextPage")
					{
						stepPage(1);
					}
					else if (action == "zoomIn")
					{
						zoom(1.25);
					}
					else if (action == "zoomOut")
					{
						zoom(1.0 / 1.25);
					}
					else if (action == "zoomFit")
					{
						zoomFull();
					}
					else if (action == "reloadScripts")
					{
						m_binding.send("controllerSurface.reload", Json::object());
					}
					else if (action == "openScriptsFolder" && m_openFolder)
					{
						m_openFolder(m_list.value("folder", std::string()));
					}
					else if (action == "showRectangles")
					{
						m_rectangles = !m_rectangles;
						renderInfo();
					}
					else if (action == "separateWindow" && m_separateWindow)
					{
						m_separateWindow();
					}
					return;
				}
			}
			if (target->IsClassSet("midi-control"))
				m_root->Focus();
			return;
		}
		case Rml::EventId::Change:
		{
			if (m_showing)
				return;
			bool property = false;
			for (const Rml::Element* up = target; up != nullptr && up != m_root.get(); up = up->GetParentNode())
				if (up->HasAttribute("data-field"))
				{
					property = true;
					break;
				}
			if (property)
			{
				if (!textField(target))
				{
					sendPropertyChange();
					return;
				}
				if (!event.GetParameter<bool>("linebreak", false))
					return;
				target->Blur();
				return;
			}
			if (target->GetAttribute<Rml::String>("action", "") == "page")
				setPage(event.GetParameter<Rml::String>("value", ""));
			return;
		}
		case Rml::EventId::Blur:
		{
			if (m_showing)
				return;
			bool property = false;
			for (const Rml::Element* up = target; up != nullptr && up != m_root.get(); up = up->GetParentNode())
				if (up->HasAttribute("data-field"))
				{
					property = true;
					break;
				}
			if (property)
			{
				sendPropertyChange();
				if (textField(target))
				{
					const std::string field = target->GetAttribute<Rml::String>("data-field", "");
					const auto found = m_edit.propertyValues.find(field);
					if (found != m_edit.propertyValues.end() &&
						target->GetAttribute<Rml::String>("value", "") != found->second)
					{
						m_showing = true;
						target->SetAttribute("value", found->second);
						m_showing = false;
					}
				}
			}
			return;
		}
		case Rml::EventId::Mouseover:
			hover(target);
			return;
		case Rml::EventId::Keydown:
		{
			const Rml::String& tag = target->GetTagName();
			if (tag == "input" || tag == "textarea" || tag == "select" || tag == "valuefield")
				return;
			const int key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
			const bool shift = event.GetParameter("shift_key", 0) != 0;
			const bool modified = event.GetParameter("ctrl_key", 0) != 0 || shift ||
				event.GetParameter("alt_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
			if (m_editing && !m_overview && surface() != nullptr)
			{
				if (event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("alt_key", 0) != 0 ||
					event.GetParameter("meta_key", 0) != 0)
					return;
				if (key == Rml::Input::KI_ESCAPE)
				{
					cancelLearn();
					m_editing = false;
					m_edit = EditorState();
					render();
					event.StopPropagation();
					return;
				}
				int stepX = 0;
				int stepY = 0;
				if (key == Rml::Input::KI_LEFT)
					stepX = -1;
				else if (key == Rml::Input::KI_RIGHT)
					stepX = 1;
				else if (key == Rml::Input::KI_UP)
					stepY = -1;
				else if (key == Rml::Input::KI_DOWN)
					stepY = 1;
				else
					return;
				if (m_edit.placement)
				{
					if (shift)
					{
						m_edit.cursorWidth = std::max(1.0, m_edit.cursorWidth + stepX);
						m_edit.cursorHeight = std::max(1.0, m_edit.cursorHeight + stepY);
					}
					else
					{
						m_edit.cursorX = std::max(0.0, m_edit.cursorX + stepX);
						m_edit.cursorY = std::max(0.0, m_edit.cursorY + stepY);
					}
					renderEditor();
				}
				else if (const Json* control = selectedControl())
				{
					Place place = placeOf(*control);
					if (m_edit.placed && m_edit.placedSurface == m_selected && m_edit.placedControl == m_edit.selected)
						place = {m_edit.placedX, m_edit.placedY, m_edit.placedWidth, m_edit.placedHeight};
					double x = place.x;
					double y = place.y;
					double width = place.width;
					double height = place.height;
					if (shift)
					{
						width = std::max(1.0, width + stepX);
						height = std::max(1.0, height + stepY);
					}
					else
					{
						x = std::max(0.0, x + stepX);
						y = std::max(0.0, y + stepY);
					}
					m_edit.placed = true;
					m_edit.placedSurface = m_selected;
					m_edit.placedControl = m_edit.selected;
					m_edit.placedX = x;
					m_edit.placedY = y;
					m_edit.placedWidth = width;
					m_edit.placedHeight = height;
					const uint64_t sequence = ++m_edit.placeSequence;
					m_binding.send("controllerSurface.updateControl",
						{{"surface", m_selected}, {"control", m_edit.selected},
							{"changes", {{"x", x}, {"y", y}, {"width", width}, {"height", height}}}},
						[this, alive = std::weak_ptr<bool>(m_alive), sequence](const engine::Result& result)
						{
							if (alive.expired() || result.ok() || sequence != m_edit.placeSequence)
								return;
							m_edit.placed = false;
						});
				}
				event.StopPropagation();
				return;
			}
			if (modified || m_overview || surface() == nullptr)
				return;
			if (key == Rml::Input::KI_G)
			{
				zoom(1.25);
				event.StopPropagation();
			}
			else if (key == Rml::Input::KI_H)
			{
				zoom(1.0 / 1.25);
				event.StopPropagation();
			}
			return;
		}
		default:
			break;
		}
	}

	void registerMidiRemotePanel(RmlUi& rmlui)
	{
		rmlui.registerElement<MidiRemoteFrame>("midi-remoteframe");
	}
}
