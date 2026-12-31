// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/modulation.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gnubase::ui
{
	// The modulation connections of a control panel (#187, reference manual pp. 1073-1074, docs/features/
	// modulators.md), of an insert effect, an instrument or a modulator: Show/Hide Modulation Connections, which is lit
	// while the track's modulators move one of the panel's parameters, and below it Bypass All and Remove All
	// Connections, Show Modulators in Lower Zone, a row per connection with its modulator, which opens it, its
	// parameter, depth, polarity, bypass and removal, and a new connection from an existing or a new modulator to a
	// parameter of the panel that is chosen or moved (learn mode). It fills an element of the panel; use it on the UI
	// thread, and the binding and the strings must outlive it.
	class ModulationConnections final : private Rml::EventListener
	{
	public:
		// target is what the panel's parameters have in common as targets: {"type": "plugin", "slot": id},
		// {"type": "instrument"} or {"type": "modulator", "modulator": id}, with the track and its channel.
		ModulationConnections(EngineBinding& binding, const StringTable& strings, Rml::Element& element,
			ModulatorActions actions, uint64_t track, uint64_t channel, engine::Json target, bool open = false);
		~ModulationConnections() override;
		ModulationConnections(const ModulationConnections&) = delete;
		ModulationConnections& operator=(const ModulationConnections&) = delete;
		ModulationConnections(ModulationConnections&&) = delete;
		ModulationConnections& operator=(ModulationConnections&&) = delete;

		// The element it fills, null once that is gone.
		const Rml::Element* element() const { return m_root.get(); }
		bool isOpen() const { return m_open; }
		// The panel's parameters may be others now, as with another preset of a plugin: reads them again.
		void parametersChanged();
		// A parameter of the panel was moved in a way that automation.touched doesn't tell, a modulator's: learn mode
		// takes it.
		void moved(const engine::Json& target);

	private:
		void ProcessEvent(Rml::Event& event) override;
		void request();
		void requestParameters();
		void show();
		void click(Rml::Element& control);
		void openDestinations(Rml::Element& anchor, uint64_t modulator, uint64_t connection);
		void fillOffered(uint64_t modulator);
		void fillDestinationMenu(Rml::Element& menu) const;
		void learn(bool on, uint64_t connection = 0);
		void assigned(uint64_t connection, const engine::Json& target);
		void connect(const engine::Json& target); // the chosen modulator to it
		std::string rowRml(const engine::Json& modulator, const engine::Json& connection) const;
		bool mine(const engine::Json& target) const; // a parameter of the panel
		engine::Json myConnections() const;          // with their modulators
		// Sends the same command for each connection as one undo step.
		void sendAll(const char* description, const char* command, const engine::Json& change);
		std::function<void(const engine::Result&)> whenRefused();

		EngineBinding& m_binding;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_menu; // the destination list, in the document's body
		ModulatorActions m_actions;
		uint64_t m_track;
		uint64_t m_channel;
		engine::Json m_target;
		bool m_open;
		std::string m_steps;                                 // the prefix of this view's sendStep whats
		std::string m_source;                                // the modulator to connect: its id, or "+" and a type
		engine::Json m_types = engine::Json::array();        // modulator.types
		engine::Json m_modulators = engine::Json::array();   // modulator.list of the track
		engine::Json m_parameters = engine::Json::array();   // the panel's
		engine::Json m_destinations = engine::Json::array(); // the track's parameters that modulator.connect takes
		engine::Json m_offered = engine::Json::array();      // what the destination list opened lists
		bool m_parametersStale = true;                       // m_parameters are to be read, once the connections show
		std::string m_instrument;      // the channel's, on an instrument's panel, once a change told it
		std::string m_shown;           // the connections and modulators the rows show
		uint64_t m_menuConnection = 0; // the connection whose destination list is open
		uint64_t m_menuModulator = 0;  // its modulator
		ModulationLearn m_learn;
		uint64_t m_learnConnection = 0; // its connection that gets another destination, 0 for a new one
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
		Subscription m_changed;
		std::vector<Subscription> m_instrumentChanged;
	};
}
