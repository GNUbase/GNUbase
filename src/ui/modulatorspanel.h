// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
}

namespace gnubase::ui
{
	// The Modulators tab in the lower zone and its window (#187, reference manual pp. 1064-1073,
	// docs/features/modulators.md): the toolbar with Keep track, Activate Track, Bypass All Modulators of Track and
	// Remove All Modulators of Track, and the track's 8 modulator slots. An empty slot shows the modulator types as
	// tiles, which add one; a filled one shows the modulator's bypass, name, Functions menu (Remove, Duplicate, the
	// presets: Load, Save, Save as Default, Reset to Default, Remove Default), its parameters, its side-chain routing
	// if its type takes one (pp. 1075-1076), and its modulation connections with their destination, depth, polarity,
	// bypass and remove, and Add Connection with a destination chosen from the track's parameters. It shows
	// modulator.list of the shown track, whichever client changes it, and changes the modulators with the
	// modulator.* commands. Use it on the UI thread; the binding must outlive it.
	class ModulatorsPanel final : private Rml::EventListener
	{
	public:
		ModulatorsPanel(EngineBinding& binding, const StringTable& strings, Rml::Element& element);
		~ModulatorsPanel() override;
		ModulatorsPanel(const ModulatorsPanel&) = delete;
		ModulatorsPanel& operator=(const ModulatorsPanel&) = delete;
		ModulatorsPanel(ModulatorsPanel&&) = delete;
		ModulatorsPanel& operator=(ModulatorsPanel&&) = delete;

		// The track whose modulators the panel shows: the first selected one, unless Keep track pins one.
		void update(uint64_t track, const engine::Json& project, uint64_t loads, uint64_t read);
		// The track it shows, 0 for none.
		uint64_t track() const { return m_track; }

	private:
		void ProcessEvent(Rml::Event& event) override;
		void request();
		void requestTypes();
		void requestPresets();
		void show(const engine::Json& modulators);
		// What the slots contain: each modulator's id with its connections' and side-chain sources' ids.
		static std::string slotsKey(const engine::Json& modulators);
		// Whether a field inside the slots has the focus: while it does, show updates the values in place instead of
		// rebuilding the slots, so that the field keeps the focus.
		bool fieldFocused() const;
		void fillTracks(const engine::Json& project);
		// Reads parameter.list of the shown track's channel, only when the track or its plugins changed (its key of
		// slots and plugins, as the insert rack's).
		void fillDestinations(const engine::Json& project);
		void fillSelects(const engine::Json& modulators);
		void updateValues(const engine::Json& modulators);
		void updateToolbar(const engine::Json& modulators);
		void action(Rml::Element& target, const Rml::Event& event);
		void change(Rml::Element& target, const Rml::Event& event);
		void send(const std::string& command, engine::Json parameters);
		// Sends a command as a step of the widget's gesture (EngineBinding::sendStep), so that a drag, wheel turns
		// or held arrow keys are one undo step.
		void sendStepped(int gesture, const std::string& what, const char* description, const std::string& command,
			engine::Json parameters);
		// A refused command: the message shows, and the real state comes back.
		void refused(const engine::Result& result);
		void showMessage(const std::string& text);
		std::string slotRml(size_t slot, const engine::Json& modulator, bool showTypes) const;
		static std::string parameterRml(const engine::Json& modulator, const engine::Json& parameter);
		std::string sideChainRml(const engine::Json& modulator) const;
		std::string connectionsRml(const engine::Json& modulator) const;
		std::string targetText(const engine::Json& target) const;
		const engine::Json* typeOf(const std::string& id) const;
		const engine::Json* modulatorById(uint64_t id) const;
		static uint64_t idOf(const Rml::Element& element); // the data-id of the element or an ancestor
		std::vector<std::pair<uint64_t, std::string>> sideChainSources() const; // other tracks' channels

		EngineBinding& m_binding;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_slots;
		Rml::ObserverPtr<Rml::Element> m_trackSelect;
		Rml::ObserverPtr<Rml::Element> m_functions; // the Functions menu
		uint64_t m_track = 0;                       // the shown track, pinned or followed
		uint64_t m_followed = 0;                    // the last selected track from update
		uint64_t m_loads = 0;                       // the project read update last filled the tracks from
		const engine::Json* m_project = nullptr;    // the project of the last update
		bool m_keep = false;
		double m_maxVolume = 12.0;                           // the project's, for the side-chain level's maximum
		std::string m_steps;                                 // the prefix of this panel's sendStep whats
		engine::Json m_types = engine::Json::array();        // modulator.types
		engine::Json m_modulators = engine::Json::array();   // modulator.list of m_track
		engine::Json m_destinations = engine::Json::array(); // parameter.list of m_track's channel
		std::string m_destinationsKey;                       // the slots and plugins it was read for
		std::string m_slotsKey;                              // what the slots showed last
		std::map<std::string, engine::Json> m_presets;       // modulator.presets, by type
		std::map<uint64_t, engine::Json> m_sideChain;        // each modulator's side-chain, for off and on
		std::vector<std::pair<uint64_t, std::string>> m_trackOptions; // the tracks with an audio channel
		std::map<uint64_t, uint64_t> m_trackChannels;                 // their channels, by track
		uint64_t m_menuFor = 0;                                       // the modulator whose Functions menu is open
		bool m_presetDefault = false;                                 // the menu's Save as Default Preset was chosen
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
		Subscription m_changed;
		Subscription m_presetsChanged;
	};
}
