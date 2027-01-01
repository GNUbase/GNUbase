// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/enginebinding.h"
#include "ui/instrumentchoices.h"
#include "ui/meterpanel.h"
#include "ui/pluginproblems.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace gnubase::ui
{
	// The right zone's track instruments and standalone returns (#118), also shown in a separate window.
	// Reads and writes only through the engine API. Each slot's Input Options light shows its instrument's MIDI
	// activity (MidiActivityLights). The binding, the meter reader and shared project reads must outlive the rack.
	class InstrumentRack final : private Rml::EventListener
	{
	public:
		InstrumentRack(EngineBinding& binding, MeterReader& meters, ProjectReads& reads, const StringTable& strings,
			Rml::Element& element, std::function<void()> addTrack, std::function<void()> addRack,
			std::function<void(uint64_t, bool)> editInstrument, std::function<void(uint64_t)> selectTrack,
			std::function<void(Rml::Element&, uint64_t)> freezeInstrument,
			std::function<void(Rml::Element&, uint64_t)> presetInstrument);
		~InstrumentRack() override;
		InstrumentRack(const InstrumentRack&) = delete;
		InstrumentRack& operator=(const InstrumentRack&) = delete;
		InstrumentRack(InstrumentRack&&) = delete;
		InstrumentRack& operator=(InstrumentRack&&) = delete;

		// The project window's selected tracks, as the track selection changes: the remote-control focus of the VST
		// quick controls follows them while that mode is on (reference manual pp. 94-95, 986-987).
		void selectionChanged(const std::vector<uint64_t>& selection);

	private:
		void ProcessEvent(Rml::Event& event) override;
		void processors();
		// The instrument selector (reference manual p. 984): the active collection's offered built-in and third-party
		// instruments, the external instruments that are set up, its search field and the Plug-in Collections and
		// Options submenu, for the slot it opened for.
		void fillSelector();
		// The display name of an instrument id: a built-in's from processor.list, a plugin's from plugins.get, and an
		// external instrument's without the prefix of its id.
		std::string displayName(const std::string& id) const;
		void request();
		void read(const engine::Json& project);
		void show();
		void updateTools();
		void locate(uint64_t track);
		void expand(uint64_t track, bool expanded);
		void updatePrograms();
		void updateInputs();
		std::string listRml() const; // the entries as show shows them
		void keepShown();            // after the elements changed in place to what listRml gives now
		void quickControls();
		void showQuickControls(uint64_t track, const engine::Json& slots);
		std::string quickControlKey(uint64_t track, int slot) const;
		// The global (VST) quick controls (reference manual pp. 243-244, 985-986, 1089-1090): the instrument's own 8
		// slots from quickControl.globalList, edited through parameter.set. These helpers query and show them, decide
		// whether an entry shows them, and keep the toolbar, focus and modes in step.
		void globalQuickControls();
		// The slots of both kinds that the last automation.values moved.
		void showPlaying();
		void showGlobalQuickControls(uint64_t track, const engine::Json& slots);
		std::string globalQuickControlKey(uint64_t track, int slot) const;
		bool globalControlShows(uint64_t track) const;
		const engine::Json* entryFor(uint64_t track) const;
		std::vector<uint64_t> loadedTracks() const;
		uint64_t focusedFromSelection(const std::vector<uint64_t>& selection) const;
		void refreshGlobalControls();
		void setGlobalFocus(uint64_t track);
		void notifyGlobalFocus();
		void message(const std::string& text);
		void compareJobEnded(const engine::Json& job);

		EngineBinding& m_binding;
		ProjectReads& m_reads;
		const StringTable& m_strings;
		std::function<void()> m_addTrack;
		std::function<void()> m_addRack;
		std::function<void(uint64_t, bool)> m_editInstrument;
		std::function<void(uint64_t)> m_selectTrack;
		std::function<void(Rml::Element&, uint64_t)> m_freezeInstrument;
		std::function<void(Rml::Element&, uint64_t)> m_presetInstrument;
		Rml::ObserverPtr<Rml::Element> m_view;
		Rml::ObserverPtr<Rml::Element> m_menu;
		Rml::ObserverPtr<Rml::Element> m_editorMenu;
		Rml::ObserverPtr<Rml::Element> m_inputsMenu;
		Rml::ObserverPtr<Rml::Element> m_selectorMenu;
		Rml::ObserverPtr<Rml::Element> m_globalSettingsMenu;
		uint64_t m_selectorFor = 0; // the channel the selector opened for
		uint64_t m_editorFor = 0;   // the channel the editor context menu opened for
		std::set<uint64_t> m_compareJobs;
		std::string m_sort;     // the Default collection's sorting: empty, "category" or "vendor"
		engine::Json m_plugins; // plugins.get: the collections and each plugin's vendor and features
		uint64_t m_inputsFor = 0;
		std::string m_inputsShown;
		engine::Json m_outputs =
			engine::Json::array(); // the instrument's further outputs, listed under its inputs (instrument.outputs)
		engine::Json m_project = engine::Json::object();
		engine::Json m_entries = engine::Json::array();
		std::map<std::string, std::string> m_names; // processor id to display name, from processor.list
		std::map<std::string, engine::Json> m_processorInfo;
		uint64_t m_located = 0;
		std::set<uint64_t> m_expanded; // quick controls start collapsed, including in compact windows
		std::set<uint64_t> m_globalExpanded;
		std::map<uint64_t, engine::Json> m_globalControls;
		std::map<uint64_t, engine::Json> m_quickControls; // the same for the tracks' own, from quickControl.list
		uint64_t m_globalFocus = 0;
		uint64_t m_globalGeneration = 0;
		bool m_globalOneSlot = false;
		bool m_globalFocusFollows = false;
		std::vector<uint64_t> m_selection;
		uint64_t m_quickGeneration = 0;
		std::string m_stepOwner;
		std::string m_shown;        // listRml as the elements have it
		bool m_listCurrent = false; // not after project.reset, until show makes the elements anew
		bool m_showing = false;
		ChannelSteps m_channelSteps; // channel-only steps update controls without full reads unless the slot changes
		PluginProblems m_problems;
		InstrumentChoices m_choices; // the external instruments that are set up, which the selector lists
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
		std::vector<Subscription> m_changed;
		std::optional<MidiActivityLights> m_lights;
	};
}
