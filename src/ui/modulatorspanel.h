// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/meterpanel.h"
#include "ui/modulation.h"
#include "ui/modulationconnections.h"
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
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
}

namespace gnubase::ui
{
	class MeterReader;

	// The Modulators tab in the lower zone and its window (#187, reference manual pp. 1064-1073,
	// docs/features/modulators.md): the toolbar with Keep track, Activate Track, Read and Write Automation, Bypass All
	// Modulators of Track, Remove All Modulators of Track and the button that moves it into a window or back, and the
	// track's 8 modulator slots. An empty slot shows the modulator types as tiles, which add one; a filled one shows
	// the modulator's bypass, name, Functions menu, its parameters, its side-chain routing if its type takes one (pp.
	// 1075-1076), and its modulation connections with their destination, its own value before modulation, depth,
	// polarity, bypass and remove, and Add Connection, which turns learn mode on and lists the destinations. As a
	// modulator's control panel (p. 1068) it shows that one alone, and the connections that move its parameters. It
	// shows modulator.list of the shown track, whichever client changes it, and changes the modulators with the
	// modulator.* commands. Use it on the UI thread; the binding, the strings and the meters must outlive it.
	class ModulatorsPanel final : private Rml::EventListener
	{
	public:
		// window: whether the tab is in a window of its own. only makes it the control panel of that modulator of the
		// track.
		ModulatorsPanel(EngineBinding& binding, const StringTable& strings, MeterReader& meters, Rml::Element& element,
			ModulatorActions actions, bool window = false, uint64_t track = 0, uint64_t only = 0);
		~ModulatorsPanel() override;
		ModulatorsPanel(const ModulatorsPanel&) = delete;
		ModulatorsPanel& operator=(const ModulatorsPanel&) = delete;
		ModulatorsPanel(ModulatorsPanel&&) = delete;
		ModulatorsPanel& operator=(ModulatorsPanel&&) = delete;

		// The track whose modulators the panel shows: the first selected one, unless Keep track pins one.
		void update(uint64_t track, const engine::Json& project, uint64_t loads, uint64_t read);
		// The track it shows, 0 for none.
		uint64_t track() const { return m_track; }
		// Whether Keep track or a choice in Activate Track pins it.
		bool pinned() const { return m_keep; }
		// Whether the modulator of a control panel is no more, so that its window can close.
		bool gone() const { return m_gone; }

	private:
		void ProcessEvent(Rml::Event& event) override;
		void request();
		void forgetProject(); // another project takes its place, whose tracks and modulators may have the same ids
		void requestTypes();
		void requestPresets();
		void showTrack(uint64_t track); // shows the track's modulators and pins them (Activate Track)
		void show(const engine::Json& modulators);
		// What the slots contain: each modulator's id with its connections' and side-chain sources' ids.
		static std::string slotsKey(const engine::Json& modulators);
		// Whether a field inside the slots has the focus: while it does, show updates the values in place instead of
		// rebuilding the slots, so that the field keeps the focus.
		bool fieldFocused() const;
		// Whether a graph of the slots is in the middle of a press and its drag, which the slots must not take away.
		bool graphChanging() const;
		void fillTracks(const engine::Json& project);
		// Reads parameter.list of the shown track's channel, only when the track or its plugins changed (its key of
		// slots and plugins, as the insert rack's).
		void fillDestinations(const engine::Json& project);
		void fillSelects(const engine::Json& modulators);
		// The graphs that show what each modulator plays and change a Step Modulator's levels and a Shaper's nodes.
		void fillGraphs();
		// The editors' Snap to Grid and the Shaper's Grid Resolution, which the panel's modulators share (pp. 1053,
		// 1055), and the tools under the graph that change them: Reverse, Shift Left and Shift Right for a Step
		// Modulator's steps, and the Shaper's curve types.
		void applyEditorOptions(const Rml::Element* clicked = nullptr);
		void reverseLevels(uint64_t modulator);
		void shiftLevels(uint64_t modulator, int by);
		void sendLevels(uint64_t modulator, const std::vector<double>& levels);
		void applyCurveType(uint64_t modulator, const std::string& curve);
		std::vector<double> levelValues(uint64_t modulator, int& count) const;
		void updateValues(const engine::Json& modulators);
		void updateToolbar(const engine::Json& modulators);
		// Dragging a modulator's header to another slot moves it there, its connections staying, and out of the panel
		// removes it (pp. 1072, 1077).
		void drag(Rml::Element& target, const Rml::Event& event);
		// The slot that the mouse of a drag is over, and whether it is outside the panel at all.
		int slotUnderMouse(const Rml::Event& event) const;
		bool outsidePanel(const Rml::Event& event) const;
		void showDrop(int slot);
		int slotOf(uint64_t modulator) const;
		void action(Rml::Element& target, const Rml::Event& event);
		void change(Rml::Element& target, const Rml::Event& event);
		void send(const std::string& command, engine::Json parameters);
		// Sends a command as a step of the widget's gesture (EngineBinding::sendStep), so that a drag, wheel turns
		// or held arrow keys are one undo step, whose name textId is in the string table.
		void sendStepped(int gesture, const std::string& what, const char* textId, const std::string& command,
			engine::Json parameters);
		std::function<void(const engine::Result&)> answered(); // what they do with the result
		// A refused command: the message shows, and the real state comes back.
		void refused(const engine::Result& result);
		void showMessage(const std::string& text);
		std::string slotRml(size_t slot, const engine::Json& modulator, bool showTypes) const;
		// The tools of a Step Modulator's or a Shaper's graphical editor, under its graph (pp. 1053, 1055).
		std::string graphToolsRml(const std::string& type) const;
		static std::string parameterRml(const engine::Json& modulator, const engine::Json& parameter);
		std::string sideChainRml(const engine::Json& modulator) const;
		std::string connectionsRml(const engine::Json& modulator) const;
		std::string targetText(const engine::Json& target) const;
		void openFunctions(Rml::Element& anchor);
		// The list of destinations for a connection of the modulator, or for a new one (0).
		void openDestinations(Rml::Element& anchor, uint64_t modulator, uint64_t connection);
		// Learn mode for the connection of openDestinations: the next parameter moved is assigned.
		void learn(bool on);
		void assign(const engine::Json& target);
		void openDestination(uint64_t connection); // Open Destination (p. 1067)
		// Read and Write Automation of the track, as the inspector's R and W.
		void showAutomation();
		void switchAutomation(const Rml::Element& button);
		// The destinations' own values, before modulation (p. 1067): read again after each undo step.
		void requestValues();
		void showValues();
		const engine::Json* ownValue(uint64_t connection, const engine::Json& target) const;
		void changeValue(const Rml::Element& control, const Rml::Event& event);
		// The event received indicator of a control panel lights up at the notes and controllers that the track
		// that triggers its modulator receives, or the modulator's own as an instrument track (p. 1069): the channel
		// whose MIDI activity it shows (meter.get's midiActivity, MidiActivityLights), 0 for none.
		uint64_t receivedChannel() const;
		void showReceived();
		// The presets of the modulator's type, which a control panel's browser lists and loads from (p. 1069).
		void openPresetBrowser();
		// What the browser lists, which is filled again whenever the type's list arrives: a preset that a program
		// loaded empties the lists, and the browser that is open lists them again then.
		void fillPresetBrowser();
		void closePresetBrowser();
		// The side-chain sources' types and meters.
		void showSources();
		std::vector<std::string> readMeters() const;
		void showMeters(const std::vector<std::string>& levels);
		const engine::Json* typeOf(const std::string& id) const;
		const engine::Json* modulatorById(uint64_t id) const;
		static uint64_t idOf(const Rml::Element& element); // the data-id of the element or an ancestor
		std::vector<std::pair<uint64_t, std::string>> sideChainSources() const; // other tracks' channels

		EngineBinding& m_binding;
		const StringTable& m_strings;
		MeterReader& m_meters;
		ModulatorActions m_actions;
		bool m_window;
		uint64_t m_only; // the modulator of a control panel, 0 for the tab
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_slots;
		Rml::ObserverPtr<Rml::Element> m_trackSelect;
		Rml::ObserverPtr<Rml::Element> m_functions; // the Functions menu
		Rml::ObserverPtr<Rml::Element> m_destinationsMenu;
		Rml::ObserverPtr<Rml::Element> m_presetBrowser; // a control panel's list of the type's presets (p. 1069)
		uint64_t m_track = 0;                           // the shown track, pinned or followed
		uint64_t m_followed = 0;                        // the last selected track from update
		uint64_t m_loads = 0;                           // the project read update last filled the tracks from
		const engine::Json* m_project = nullptr;        // the project of the last update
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
		uint64_t m_dragModulator = 0; // the modulator that a drag takes to another slot or out of the panel, 0 for none
		int m_dropSlot = -1;          // the slot that the drag would drop it on
		bool m_presetDefault = false; // the menu's Save as Default Preset was chosen
		bool m_snapToGrid = false;    // the editors' Snap to Grid (pp. 1053, 1055)
		// A Shaper's Grid Resolution. It starts at 3, so that a new Shaper's Snap to Grid puts its nodes on lines at
		// once, rather than doing nothing until the field is found.
		int m_gridLines = 3;
		std::map<uint64_t, std::pair<uint64_t, std::string>> m_channelTypes; // their tracks and types, by channel
		engine::Json m_modulatorParameters = engine::Json::array();          // modulatorDestinations of m_modulators
		engine::Json m_offered = engine::Json::array();                      // what the destinations menu lists
		std::map<uint64_t, engine::Json> m_values; // parameter.get of the connections' destinations
		size_t m_valuesOut = 0;
		bool m_valuesAgain = false;
		bool m_rangesAgain = false;   // a connection's range is missing or for another value, so the list is read again
		std::set<uint64_t> m_rangeAsked; // the connections whose range was read again, which a missing one is once
		bool m_gone = false;
		std::optional<MidiActivityLights> m_lights; // a control panel's event received indicator (p. 1069)
		ModulationLearn m_learn;
		uint64_t m_learnFor = 0;        // the modulator the destinations menu and learn mode are for
		uint64_t m_learnConnection = 0; // its connection that gets another destination, 0 for a new one
		std::unique_ptr<ModulationConnections> m_connections; // of a control panel: those to its parameters
		std::vector<std::pair<Rml::ObserverPtr<Rml::Element>, uint64_t>> m_sources; // the meters and their channels
		std::shared_ptr<std::vector<uint64_t>> m_meterChannels;
		std::optional<Subscription> m_meterWatch;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
		Subscription m_changed;
		Subscription m_presetsChanged;
		Subscription m_projectChanged; // history.changed, for the destinations' own values
		Subscription m_projectReset;
		Subscription m_instrumentChanged; // instrument.parametersChanged, for the destinations
	};
}
