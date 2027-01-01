// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

// What the views of modulators share (#187, docs/features/modulators.md, reference manual pp. 1049-1077): the
// Modulators tab and control panels (ui/modulatorspanel.h), the connections on effect, instrument and modulator
// control panels (ui/modulationconnections.h) and the parameters' context menus.
namespace gnubase::ui
{
	// What these views open in the app's windows. One without a function isn't offered.
	struct ModulatorActions
	{
		std::function<void(uint64_t track, uint64_t modulator)> openModulator; // its control panel
		std::function<void(uint64_t track, uint64_t slot)> openEffect;         // an insert effect's control panel
		std::function<void(uint64_t channel)> openInstrument;                  // the instrument's control panel
		std::function<void(uint64_t track)> editChannel;                       // the channel settings window
		std::function<void(uint64_t track)> showModulators;                    // the Modulators tab with the track's
		std::function<void(bool window)> moveModulators; // the Modulators tab into its own window, or back
	};

	// The parameter, as parameter.list names it, of a channel's control by its param in the mixer and the inspector
	// ("volume", "eq.bands.1.gain", "sends.2.level"), or null for one that modulators don't move.
	engine::Json modulationTarget(const std::string& param);
	// Whether modulator.connect takes a parameter, by its target, as a destination: not the switches, the strip's
	// slopes and band types and the routing.
	bool modulationDestination(const engine::Json& target);

	// The parameters of the modulators but one as destinations, each as parameter.list describes a parameter, named
	// "<modulator>: <parameter>". types and modulators are the lists of modulator.types and modulator.list.
	engine::Json modulatorDestinations(
		const StringTable& strings, const engine::Json& types, const engine::Json& modulators, uint64_t but = 0);

	// The controls of a connection's depth, polarity, bypass and removal (p. 1067), in a row with the connection's id
	// as data-connection, and their values in the controls there now.
	std::string connectionControlsRml(const StringTable& strings, const engine::Json& connection);
	void showConnection(Rml::Element& control, const engine::Json& connection);
	// Does what a control of connectionControlsRml asks for with a click or a change; false for another control. steps
	// begins the names of the view's undo steps, and modulators is what the view shows.
	bool changeConnection(EngineBinding& binding, const StringTable& strings, const std::string& steps,
		const engine::Json& modulators, const Rml::Element& control, const Rml::Event& event,
		const std::function<void(const engine::Result&)>& done);

	// Learn mode (p. 1066): the first parameter of a track that is moved after start, in any window or a plugin's
	// editor, is the destination. Use it on the UI thread; the binding must outlive it.
	class ModulationLearn
	{
	public:
		explicit ModulationLearn(EngineBinding& binding);
		void start(uint64_t track, std::function<void(const engine::Json& target)> done);
		void stop() { m_done = {}; }
		bool active() const { return static_cast<bool>(m_done); }

	private:
		uint64_t m_track = 0;
		std::function<void(const engine::Json&)> m_done;
		Subscription m_touched; // automation.touched
	};

	// The items that every parameter's context menu has: Assign to Modulator: <track name> (p. 1072), with Add
	// Modulator and its types, which adds one that is connected to the parameter, and Modulator with those the track
	// has, and Pick for MIDI Remote Mapping (p. 1022), which sends controllerSurface.pick. It appends them to the menu;
	// use it on the UI thread, and the binding and the strings must outlive it.
	class ModulatorMenu final : private Rml::EventListener
	{
	public:
		ModulatorMenu(EngineBinding& binding, const StringTable& strings, Rml::Element& menu);
		~ModulatorMenu() override;
		ModulatorMenu(const ModulatorMenu&) = delete;
		ModulatorMenu& operator=(const ModulatorMenu&) = delete;
		ModulatorMenu(ModulatorMenu&&) = delete;
		ModulatorMenu& operator=(ModulatorMenu&&) = delete;

		// Before the menu opens, or as it does: the parameter that was clicked, on the track's channel, or null for
		// something else, which hides the items. A parameter that no modulator can move has only the second one.
		void show(uint64_t track, const std::string& trackName, const engine::Json& target);

	private:
		void ProcessEvent(Rml::Event& event) override;
		void fill();

		EngineBinding& m_binding;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_item;
		Rml::ObserverPtr<Rml::Element> m_pick; // Pick for MIDI Remote Mapping
		uint64_t m_track = 0;
		engine::Json m_target;
		engine::Json m_types = engine::Json::array();
		engine::Json m_modulators; // null until modulator.list answers
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
	};
}
