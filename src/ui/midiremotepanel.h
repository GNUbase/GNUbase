// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
}

namespace gnubase::ui
{
	class KeyCommands;
	class RmlUi;

	// The MIDI Remote tab in the project window's lower zone (#193, docs/features/controller-surfaces.md, reference
	// manual pp. 1014-1032): the surfaces that the scripts in the controllers folder define, and the MIDI Remote info
	// line with the controllers overview and selection, the mapping page, zoom, the last touched and hovered controls
	// and the scripting tools, and the MIDI Controller Surface Editor for the surfaces made by the surface editor. The
	// panel follows controllerSurface.list and the controllerSurface.* events. Use it on the UI thread; the binding,
	// the reads, the strings and the keys must outlive it.
	class MidiRemotePanel final : private Rml::EventListener
	{
	public:
		// openFolder opens the controllers folder with the OS; separateWindow opens the panel in a window of its own;
		// openAdd opens the Add MIDI Controller Surface dialog; openAssistant opens the MIDI Remote Mapping Assistant
		// on a surface, with one of its controls chosen unless its name is empty.
		MidiRemotePanel(EngineBinding& binding, ProjectReads& reads, const StringTable& strings, Rml::Element& root,
			const KeyCommands& keys, std::function<void(const std::string& folder)> openFolder,
			std::function<void()> separateWindow, std::function<void()> openAdd,
			std::function<void(const std::string& surface, const std::string& control)> openAssistant);
		~MidiRemotePanel() override;
		MidiRemotePanel(const MidiRemotePanel&) = delete;
		MidiRemotePanel& operator=(const MidiRemotePanel&) = delete;
		MidiRemotePanel(MidiRemotePanel&&) = delete;
		MidiRemotePanel& operator=(MidiRemotePanel&&) = delete;

		// Shows a surface in the MIDI Controller Surface Editor, or opens the surface of another id.
		void editSurface(const std::string& id);
		// The id of the surface that the tab shows, empty for none.
		const std::string& selectedSurface() const { return m_selected; }

	private:
		struct Channel
		{
			uint64_t id = 0;
			std::string instrument;
		};

		struct EditorState
		{
			bool placement = true;
			std::string type = "knob";
			double cursorX = 0.0;
			double cursorY = 0.0;
			double cursorWidth = 1.0;
			double cursorHeight = 1.0;
			std::string selected;
			std::string propertiesKey;
			std::map<std::string, std::string> propertyValues;
			int gridColumns = 8;
			int gridRows = 4;
			bool placed = false;
			std::string placedSurface;
			std::string placedControl;
			double placedX = 0.0;
			double placedY = 0.0;
			double placedWidth = 1.0;
			double placedHeight = 1.0;
			uint64_t placeSequence = 0;
		};

		void ProcessEvent(Rml::Event& event) override;
		bool isShown() const;
		void refresh();
		void channelChanged(const engine::Event& changed);
		void requestList();
		void showList(const engine::Json& list);
		void requestProject();
		void showProject(const engine::Json& project);
		void ensureParameters(uint64_t channel);
		const engine::Json* surface() const;
		const engine::Json* selectedControl() const;
		std::string describeMapping(const engine::Json* mapping);
		std::string parameterName(const engine::Json& target);
		void requestParameterText(const engine::Json* mapping, std::function<void(const std::string&)> done);
		void render();
		void renderInfo();
		void renderOverview();
		void renderSurface();
		void renderEditor();
		void renderProperties(Rml::Element* fields, const engine::Json& control);
		void renderPropertiesMarkup(Rml::Element* fields, const engine::Json& control);
		void fillPages(const engine::Json* shown);
		void showLastTouched();
		void showLastHovered();
		void showHoveredText();
		void showTouchedText();
		void updateIncoming();
		void clearIncoming();
		void requestSurfaceFit();
		std::pair<double, double> availableSize() const;
		void selectSurface(const std::string& id);
		void selectControl(const std::string& name);
		void addEditorControl();
		void learnPlacementControl();
		bool isLearning() const;
		void cancelLearn();
		void sendPropertyChange();
		void stepController(int step);
		void stepPage(int step);
		void setPage(const std::string& page);
		void zoom(double factor);
		void zoomFull();
		void touch(const engine::Json& data);
		void hover(Rml::Element* target);
		// A right click: which control the context menu is for, and whether the user mapped it.
		void showControlMenu(const Rml::Element* target);
		void markTouched(const std::string& surfaceId, const std::string& control);
		Rml::Element* find(const char* selector) const;

		EngineBinding& m_binding;
		ProjectReads& m_reads;
		const StringTable& m_strings;
		const KeyCommands& m_keys;
		std::function<void(const std::string& folder)> m_openFolder;
		std::function<void()> m_separateWindow;
		std::function<void()> m_openAdd;
		std::function<void(const std::string& surface, const std::string& control)> m_openAssistant;
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_document;
		Rml::ObserverPtr<Rml::Element> m_setupPane;
		Rml::ObserverPtr<Rml::Element> m_controlMenu; // a control's context menu, with Remove Mapping
		std::string m_menuControl;                    // the control that it is for
		engine::Json m_list = {{"folder", ""}, {"running", false}, {"scripts", engine::Json::array()},
			{"surfaces", engine::Json::array()}};
		std::string m_selected;
		bool m_overview = false;
		double m_zoom = 1.0;
		bool m_rectangles = false;
		std::string m_incoming;
		std::chrono::steady_clock::time_point m_incomingAt;
		std::optional<Subscription> m_incomingWatch;
		std::optional<Subscription> m_layoutWatch;
		std::string m_hoveredSurface;
		std::string m_hoveredControl;
		std::string m_hoveredFunction;
		std::string m_hoveredValue;
		std::string m_hoveredKey;
		std::string m_touchedControl;
		std::string m_touchedFunction;
		std::string m_touchedValue;
		std::string m_touchedKey;
		bool m_showing = false;
		bool m_listStale = true;
		bool m_projectStale = true;
		bool m_editing = false;
		std::string m_pendingEditor;
		EditorState m_edit;
		std::vector<Channel> m_channels;
		std::map<uint64_t, engine::Json> m_parameters;
		std::set<uint64_t> m_parametersAsked;
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
	};

	// The panel's root element, which tells the panel when the tab's own size changes, such as when the lower zone's
	// splitter moves.
	void registerMidiRemotePanel(RmlUi& rmlui);
}
