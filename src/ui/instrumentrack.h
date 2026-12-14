// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/enginebinding.h"
#include "ui/meterpanel.h"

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
		InstrumentRack(EngineBinding& binding, MeterReader& meters, ProjectReads& reads, Rml::Element& element,
			std::function<void()> addTrack, std::function<void()> addRack, std::function<void(uint64_t)> editInstrument,
			std::function<void(uint64_t)> selectTrack, std::function<void(Rml::Element&, uint64_t)> freezeInstrument,
			std::function<void(Rml::Element&, uint64_t)> presetInstrument);
		~InstrumentRack() override;
		InstrumentRack(const InstrumentRack&) = delete;
		InstrumentRack& operator=(const InstrumentRack&) = delete;
		InstrumentRack(InstrumentRack&&) = delete;
		InstrumentRack& operator=(InstrumentRack&&) = delete;

	private:
		void ProcessEvent(Rml::Event& event) override;
		void processors();
		// The instrument selector (reference manual p. 984): the active collection's offered built-in instruments,
		// its search field and the Plug-in Collections and Options submenu, for the slot it opened for.
		void fillSelector();
		void request();
		void read(const engine::Json& project);
		void show();
		void updateTools();
		void locate(uint64_t track);
		void expand(uint64_t track, bool expanded);
		void updatePrograms();
		void updateInputs();
		void quickControls();
		void showQuickControls(uint64_t track, const engine::Json& slots);
		std::string quickControlKey(uint64_t track, int slot) const;
		void message(const std::string& text);

		EngineBinding& m_binding;
		ProjectReads& m_reads;
		std::function<void()> m_addTrack;
		std::function<void()> m_addRack;
		std::function<void(uint64_t)> m_editInstrument;
		std::function<void(uint64_t)> m_selectTrack;
		std::function<void(Rml::Element&, uint64_t)> m_freezeInstrument;
		std::function<void(Rml::Element&, uint64_t)> m_presetInstrument;
		Rml::ObserverPtr<Rml::Element> m_view;
		Rml::ObserverPtr<Rml::Element> m_menu;
		Rml::ObserverPtr<Rml::Element> m_inputsMenu;
		Rml::ObserverPtr<Rml::Element> m_selectorMenu;
		uint64_t m_selectorFor = 0; // the channel the selector opened for
		std::string m_sort;         // the Default collection's sorting: empty, "category" or "vendor"
		engine::Json m_plugins;     // plugins.get: the collections and each plugin's vendor and features
		uint64_t m_inputsFor = 0;
		std::string m_inputsShown;
		engine::Json m_project = engine::Json::object();
		engine::Json m_entries = engine::Json::array();
		std::map<std::string, std::string> m_names; // processor id to display name, from processor.list
		std::map<std::string, engine::Json> m_processorInfo;
		uint64_t m_located = 0;
		std::set<uint64_t> m_expanded; // quick controls start collapsed, including in compact windows
		uint64_t m_quickGeneration = 0;
		std::string m_stepOwner;
		std::string m_shown;
		bool m_showing = false;
		ChannelSteps m_channelSteps; // channel-only steps update controls without full reads unless the slot changes
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
		std::vector<Subscription> m_changed;
		std::optional<MidiActivityLights> m_lights;
	};
}
