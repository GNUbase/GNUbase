// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/schema.h"
#include "ui/enginebinding.h"
#include "ui/widgetutils.h"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// An instrument track's instrument and program lists, which the inspector, the track list and the instrument rack share
// (docs/features/instrument-rack.md).
namespace gnubase::ui
{
	class StringTable;

	// An instrument that the selectors offer: the id channel.set takes for it, and its name.
	struct OfferedInstrument
	{
		std::string id;
		std::string name;

		bool operator==(const OfferedInstrument& other) const { return id == other.id && name == other.name; }
	};

	// The instrument that a collection's entry id names, from what plugins.get and processor.list (for built-in ones)
	// say about it, each null if they don't list it: nothing for an effect, a hidden or a blocklisted plugin.
	std::optional<OfferedInstrument> offeredInstrument(
		const std::string& id, const engine::Json* plugin, const engine::Json* processor);

	// The instruments and their programs as the engine lists them (processor.list, plugins.get, and the external
	// instruments the computer has set up), read again when the plugins or the external instruments change. Use it on
	// the UI thread; the binding must outlive it.
	class InstrumentChoices
	{
	public:
		// changed runs after each read.
		InstrumentChoices(EngineBinding& binding, std::function<void()> changed);

		// The choices of an instrument list: none for No Instrument (value ""), the active instrument collection's
		// offered instruments in its order, the external instruments that are set up, and the loaded one if they
		// don't have it.
		widgets::Options instruments(const std::string& none, const std::string& loaded) const;

		// The formats of all instruments as tags of those choices (#3165), and "External" for an external instrument.
		widgets::OptionTags formats(const StringTable& strings) const;

		// The external instruments that are set up, in the order the lists put them after the collection's
		// instruments, each with the id channel.set takes for it (#1867).
		const std::vector<OfferedInstrument>& externals() const { return m_externals; }

		// The choices of an instrument track's Programs (reference manual p. 194): No Program, then the programs of
		// the channel's instrument by name, with the value: the program whose values the channel's instrument
		// parameters have, the others at their defaults, or "none".
		std::pair<widgets::Options, std::string> programs(const engine::Json& channel) const;

		// Whether the channel plays an external instrument, whose programs are patches: channel.set chooses them
		// (midipatches::choose), not instrument.loadProgram.
		static bool external(const engine::Json& channel);

		// Fills the program selector of such a channel: the patches of its instrument's MIDI device, as a MIDI track's
		// that plays to the device. False if there is no device to choose from: then it has Off and the channel's own
		// patch, if any.
		bool showPatches(Rml::Element& select, const engine::Json& channel, const StringTable& strings) const;

	private:
		void read();
		void readExternals(); // externalInstrument.list
		void offer();         // fills m_offered

		EngineBinding& m_binding;
		std::function<void()> m_changed;
		std::map<std::string, engine::Json> m_processors;     // processor.list's, by id
		std::map<std::string, engine::Json> m_plugins;        // plugins.get's, by id
		std::vector<OfferedInstrument> m_externals;           // externalInstrument.list's, the ones that are set up
		std::map<std::string, std::string> m_externalDevices; // their MIDI devices, by the instruments' ids
		engine::Json m_devices = engine::Json::object();      // the user setting midi.devices
		bool m_devicesKnown = false;
		engine::Json m_collections; // plugins.get's instrument collections
		widgets::Options m_offered;
		Subscription m_pluginsChanged;
		Subscription m_externalsChanged;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
	};
}
