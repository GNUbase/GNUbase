// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/inplaceeditor.h"

#include "ui/docking.h"
#include "ui/eventdisplay.h"
#include "ui/stringtable.h"
#include "ui/timeformat.h"
#include "ui/tracklist.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <array>
#include <string>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr const char* g_prefix = "inPlace:";
		// Presses go on to the event display, which leaves those in an in-place editor alone: RmlUi sends double
		// clicks only for presses that propagate.
		constexpr std::array<Rml::EventId, 2> g_events = {Rml::EventId::Click, Rml::EventId::Dblclick};

		std::string viewName(uint64_t track)
		{
			return g_prefix + std::to_string(track);
		}

		Rml::Property dp(double value)
		{
			return {static_cast<float>(value), Rml::Unit::DP};
		}

		void setClass(Rml::Element& element, const char* name, bool set)
		{
			if (element.IsClassSet(name) != set)
				element.SetClass(name, set);
		}

		void setInner(Rml::Element* element, const std::string& rml)
		{
			if (element != nullptr && element->GetInnerRML() != rml)
				element->SetInnerRML(rml);
		}

		// The in-place editor's Part Editing Mode options (reference manual p. 1260), as editor.set names them, with
		// the ids of their text in the table (#52), which the editors' toolbar's options use too.
		constexpr std::array<std::pair<const char*, const char*>, 2> g_editingModes = {{
			{"allParts", "midiEditor.allParts"},
			{"activePart", "midiEditor.activePart"},
		}};

		std::string checked(bool on)
		{
			return on ? R"( checked="")" : "";
		}

		std::string encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}

		// Text that the user wrote, such as a part's name: marked as user data, which the audit of the text skips, as
		// it asks for the table's text only (#52).
		std::string userText(const std::string& text)
		{
			return R"(<span data-i18n-user="">)" + encode(text) + "</span>";
		}
	}

	InPlaceEditors::InPlaceEditors(EventDisplay& display, EngineBinding& binding, const StringTable& strings,
		std::function<TrackList*()> tracks, std::function<int64_t()> playbackPosition)
		: m_display(display), m_binding(binding), m_strings(strings), m_tracks(std::move(tracks)),
		  m_playbackPosition(std::move(playbackPosition))
	{
		Rml::Element& area = display.eventArea();
		Rml::ElementPtr element = area.GetOwnerDocument()->CreateElement("div");
		element->SetClass("in-place-editors", true);
		// Over the events, under the cross-hair cursor.
		Rml::Element* before = area.QuerySelector(".cross-hair-vertical");
		Rml::Element* added =
			before != nullptr ? area.InsertBefore(std::move(element), before) : area.AppendChild(std::move(element));
		m_area = added->GetObserverPtr();
		for (const Rml::EventId id : g_events)
			added->AddEventListener(id, this);
		m_subscriptions.push_back(
			m_binding.on("editor.changed", [this](const engine::Event& event) { follow(event.data); }));
	}

	InPlaceEditors::~InPlaceEditors()
	{
		for (auto& [track, editor] : m_editors)
		{
			editor.keys.reset();
			removeMenus(editor);
		}
		m_editors.clear();
		if (Rml::Element* area = m_area.get())
		{
			for (const Rml::EventId id : g_events)
				area->RemoveEventListener(id, this);
			if (Rml::Element* parent = area->GetParentNode())
				parent->RemoveChild(area);
		}
		m_display.setInPlaceTracks({});
	}

	std::set<uint64_t> InPlaceEditors::tracks() const
	{
		std::set<uint64_t> tracks;
		for (const auto& [track, editor] : m_editors)
			tracks.insert(track);
		return tracks;
	}

	KeyEditor* InPlaceEditors::keyEditor(uint64_t track)
	{
		const auto found = m_editors.find(track);
		return found != m_editors.end() ? found->second.keys.get() : nullptr;
	}

	const Json* InPlaceEditors::view(uint64_t track) const
	{
		const auto found = m_editors.find(track);
		return found != m_editors.end() ? &found->second.view : nullptr;
	}

	void InPlaceEditors::requestView(uint64_t track)
	{
		m_binding.send("editor.get", {{"editor", viewName(track)}},
			[this, track, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (result.ok())
					follow(result.value);
				else
					close(track); // its track is gone, such as with another project
			});
	}

	void InPlaceEditors::reconcile()
	{
		m_binding.sendState("editor.inPlace", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				std::set<uint64_t> open;
				for (const Json& track : result.value.at("tracks"))
					open.insert(track.get<uint64_t>());
				for (const uint64_t track : tracks())
					if (open.count(track) == 0)
						close(track);
				for (const uint64_t track : open)
					requestView(track);
			});
	}

	void InPlaceEditors::follow(const Json& view)
	{
		const std::string name = view.at("editor").get<std::string>();
		const std::string prefix = g_prefix;
		Rml::Element* area = m_area.get();
		if (name.rfind(prefix, 0) != 0 || area == nullptr)
			return;
		const uint64_t track = std::stoull(name.substr(prefix.size()));
		if (!view.at("open").get<bool>())
		{
			close(track);
			return;
		}
		Editor& editor = m_editors[track];
		editor.view = view;
		if (!editor.keys)
		{
			Rml::ElementPtr element = area->GetOwnerDocument()->CreateElement("div");
			element->SetClass("in-place-editor", true);
			element->SetAttribute("track", std::to_string(track));
			element->SetAttribute("focuszone", "inPlace");
			element->SetInnerRML(R"(<div class="key-editor"/>)");
			Rml::Element* added = area->AppendChild(std::move(element));
			editor.element = added->GetObserverPtr();
			editor.keys = std::make_unique<KeyEditor>(m_binding, m_strings, *added->GetFirstChild(), name);
			editor.keys->setPlaybackPosition(m_playbackPosition);
			addPartControls(track, editor);
			m_display.setInPlaceTracks(tracks());
		}
		editor.keys->show(m_display.project(), view, m_display.read());
		showPartControls(editor);
		place(track, editor);
	}

	void InPlaceEditors::addPartControls(uint64_t track, Editor& editor)
	{
		Rml::Element* element = editor.element.get();
		Rml::ElementDocument* document = element != nullptr ? element->GetOwnerDocument() : nullptr;
		if (document == nullptr)
			return;
		// First in the toolbar (p. 1260), with their menus in the body, so that no editor clips them.
		const std::string suffix = menuIdSuffix(viewName(track));
		if (Rml::Element* toolbar = element->QuerySelector(".key-editor-toolbar"))
		{
			const Rml::ElementPtr holder = document->CreateElement("div");
			// Its text comes from the table (#52), as the editors' toolbar's does.
			holder->SetInnerRML(std::string(R"(<div class="toolbar-section" section="parts" label=")") +
				encode(m_strings.text("inPlaceEditor.multiplePartControls")) +
				R"(">)"
				R"(<button class="in-place-editing-mode" menu="in-place-editing-mode-menu)" +
				suffix + R"(" title=")" + encode(m_strings.text("midiEditor.editingMode")) + R"(">)" +
				encode(m_strings.text("midiEditor.editingMode")) +
				R"(</button>)"
				R"(<button class="in-place-active-part" menu="in-place-active-part-menu)" +
				suffix + R"(" title=")" + encode(m_strings.text("midiEditor.activePartTip")) + R"("/></div>)");
			toolbar->InsertBefore(holder->RemoveChild(holder->GetFirstChild()), toolbar->GetFirstChild());
			sectionsAdded(*toolbar); // a section of the toolbar's setup pane (p. 1575)
		}
		for (const char* menu : {"in-place-editing-mode-menu", "in-place-active-part-menu"})
		{
			const Rml::ElementPtr holder = document->CreateElement("div");
			holder->SetInnerRML(
				std::string(R"(<menu id=")") + menu + suffix + R"(" track=")" + std::to_string(track) + R"("/>)");
			Rml::Element* added = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
			added->AddEventListener(Rml::EventId::Click, this);
			editor.menus.push_back(added->GetObserverPtr());
		}
	}

	void InPlaceEditors::showPartControls(Editor& editor)
	{
		const Json& view = editor.view;
		Rml::Element* element = editor.element.get();
		const Json& project = m_display.project();
		if (element == nullptr || editor.menus.size() != 2 || !project.is_object())
			return;
		// The active part's name on its button; the parts in the menu by position, as the view lists them.
		std::string active;
		std::string parts;
		for (const Json& id : view.at("parts"))
			for (const Json& part : project.at("midiParts"))
				if (part.at("id") == id)
				{
					const std::string name = Rml::StringUtilities::EncodeRml(part.at("name").get<std::string>());
					if (id == view.at("activePart"))
						active = name;
					parts += R"(<menuitem type="toggle" data-i18n-user="" active-part=")" + id.dump() + '"' +
						checked(id == view.at("activePart")) + ">" + name + "</menuitem>";
				}
		setInner(element->QuerySelector(".in-place-active-part"),
			active.empty() ? encode(m_strings.text("midiEditor.noPart")) : userText(active));
		std::string modes;
		for (const auto& [mode, labelId] : g_editingModes)
			modes += std::string(R"(<menuitem type="toggle" editing-mode=")") + mode + '"' +
				checked(view.at("editingMode") == mode) + ">" + encode(m_strings.text(labelId)) + "</menuitem>";
		setInner(editor.menus[0].get(), modes);
		setInner(editor.menus[1].get(), parts);
	}

	void InPlaceEditors::removeMenus(Editor& editor)
	{
		for (const Rml::ObserverPtr<Rml::Element>& menu : editor.menus)
			if (Rml::Element* element = menu.get())
			{
				element->RemoveEventListener(Rml::EventId::Click, this);
				if (Rml::Element* parent = element->GetParentNode())
					parent->RemoveChild(element);
			}
		editor.menus.clear();
	}

	void InPlaceEditors::close(uint64_t track)
	{
		const auto found = m_editors.find(track);
		if (found == m_editors.end())
			return;
		// The keyboard and the lane headers leave the track's row with the editor.
		found->second.keys->setKeysHost(nullptr);
		found->second.keys->setLaneHeaderHost(nullptr);
		found->second.keys.reset(); // before its element goes
		removeMenus(found->second);
		if (Rml::Element* element = found->second.element.get())
			element->GetParentNode()->RemoveChild(element);
		m_editors.erase(found);
		m_display.setInPlaceTracks(tracks());
	}

	void InPlaceEditors::update()
	{
		if (!m_area)
			return;
		// The project as the display read it first, another project, or a change to this one: the open editors, such
		// as ones an MCP client opened or one whose track an undo brought back, and their views' parts and selections
		// may have changed with it, without an editor.changed.
		if (m_display.answers() != m_loads)
		{
			m_loads = m_display.answers();
			reconcile();
		}
		for (auto& [track, editor] : m_editors)
		{
			// The keyboard and the lane headers sit in the track's row of the track list (reference manual p. 1259):
			// give the editor the row's .track-keyboard and .track-lane-headers, which the list makes while the editor
			// is open, also after it rebuilt its rows.
			if (m_tracks)
				if (const TrackList* list = m_tracks())
				{
					if (Rml::Element* host = list->inPlaceKeyboard(track))
						editor.keys->setKeysHost(host);
					if (Rml::Element* headers = list->inPlaceLaneHeaders(track))
						editor.keys->setLaneHeaderHost(headers);
				}
			place(track, editor);
		}
	}

	void InPlaceEditors::place(uint64_t track, Editor& editor)
	{
		Rml::Element* element = editor.element.get();
		const Json& project = m_display.project();
		if (element == nullptr || !project.is_object())
			return;
		// The track's own lane: not its lanes (#99) or automation tracks; none while a folded folder hides it.
		const std::vector<uint64_t>& lanes = m_display.laneTracks();
		const std::vector<double>& tops = m_display.laneTops();
		size_t lane = lanes.size();
		for (size_t i = 0; i < lanes.size(); ++i)
			if (lanes[i] == track && m_display.laneAutomation()[i] == 0 && m_display.laneTakes()[i] < 0)
				lane = i;
		const bool shown = lane + 1 < tops.size();
		setClass(*element, "hidden", !shown);
		if (!shown)
			return;
		const TimelineView& view = m_display.view();
		// The toolbar and the info line, as the triangle in the track list has them (reference manual p. 1259).
		setClass(*element, "toolbar-shown", m_display.inPlaceToolbarShown(track));
		const std::pair<double, double> place{tops[lane] - view.top, tops[lane + 1] - tops[lane]};
		if (editor.place != place)
		{
			element->SetProperty(Rml::PropertyId::Top, dp(place.first));
			element->SetProperty(Rml::PropertyId::Height, dp(place.second));
			editor.place = place;
		}
		// The notes on the timeline: the grid's left and right edges at the times the ruler has there. Until the
		// grid has its size, the whole width of the lanes.
		const Rml::Context* context = element->GetContext();
		const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
		Rml::Element& area = m_display.eventArea();
		const float areaLeft = area.GetAbsoluteOffset(Rml::BoxArea::Border).x;
		double offset = 0.0;
		double width = area.GetClientWidth() / ratio;
		if (Rml::Element* grid = element->QuerySelector(".key-editor-grid"))
			if (const float across = grid->GetBox().GetSize(Rml::BoxArea::Border).x; across > 0.0F)
			{
				offset = (grid->GetAbsoluteOffset(Rml::BoxArea::Border).x - areaLeft) / ratio;
				width = across / ratio;
			}
		// Linear in seconds on the display's tempo map, as the ruler is, also across tempo changes in the view.
		const TimeContext& time = m_display.time();
		const double start = view.start + (offset * view.scale);
		editor.keys->setTimeRange(
			std::make_pair(time.tempo.toTicks(start), time.tempo.toTicks(start + (width * view.scale))), &time.tempo);
		// The keyboard and the lane headers in the track list's row follow the editor: their places in the row, and
		// their scroll.
		editor.keys->placeKeys();
		editor.keys->placeLaneHeaders();
	}

	void InPlaceEditors::ProcessEvent(Rml::Event& event)
	{
		// A menu of the multiple part controls: editor.set for its editor.
		if (const Rml::Element* menu = event.GetCurrentElement(); menu != nullptr && menu != m_area.get())
		{
			const Rml::Element* item = event.GetTargetElement();
			const std::string editor = viewName(std::stoull(menu->GetAttribute<Rml::String>("track", "0")));
			if (item != nullptr && item->HasAttribute("editing-mode"))
				m_binding.send("editor.set",
					{{"editor", editor}, {"editingMode", item->GetAttribute<Rml::String>("editing-mode", "")}});
			else if (item != nullptr && item->HasAttribute("active-part"))
				m_binding.send("editor.set",
					{{"editor", editor},
						{"activePart", std::stoull(item->GetAttribute<Rml::String>("active-part", "0"))}});
			return;
		}
		// The key editor below has seen it; the event display mustn't select or edit what is under the editor.
		event.StopPropagation();
		if (event.GetId() == Rml::EventId::Dblclick)
		{
			// A double click on the lanes' footer strip, the place below the controller display (p. 1261), closes
			// the editor; one on the strip's buttons doesn't.
			const Rml::Element* editor = nullptr;
			bool footer = false;
			bool button = false;
			for (const Rml::Element* up = event.GetTargetElement(); up != nullptr && up != m_area.get();
				up = up->GetParentNode())
			{
				if (up->IsClassSet("controller-lanes-footer"))
					footer = true;
				else if (up->GetTagName() == "button")
					button = true;
				else if (up->IsClassSet("in-place-editor"))
					editor = up;
			}
			if (editor != nullptr && footer && !button)
				m_binding.send("editor.inPlace",
					{{"tracks", {std::stoull(editor->GetAttribute<Rml::String>("track", "0"))}}, {"open", false}});
			return;
		}
		if (event.GetId() != Rml::EventId::Click)
			return;
		const Rml::Element* editor = nullptr;
		const Rml::Element* part = nullptr;
		for (const Rml::Element* up = event.GetTargetElement(); up != nullptr && up != m_area.get();
			up = up->GetParentNode())
		{
			if (up->IsClassSet("editor-part") && up->HasAttribute("part"))
				part = up;
			else if (up->IsClassSet("in-place-editor"))
				editor = up;
		}
		// A click on a part activates it (p. 1152).
		if (editor != nullptr && part != nullptr)
			m_binding.send("editor.set",
				{{"editor", viewName(std::stoull(editor->GetAttribute<Rml::String>("track", "0")))},
					{"activePart", std::stoull(part->GetAttribute<Rml::String>("part", "0"))}});
	}
}
