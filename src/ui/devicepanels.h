// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace Rml
{
	class Element;
	class ElementDocument;
}

// The Device Panel sections of the inspector and the mixer (#877, reference manual pp. 1115-1117,
// docs/features/midi-devices.md).
namespace gnubase::ui
{
	class StringTable;

	// Fills sections with the panels of MIDI devices: a list of the device's panels, of which the user setting
	// ui.devicePanels names the one shown (none at first), a button that opens the device's panel window
	// (Ctrl/Cmd-click opens a browser menu of all its panels, grouped by node), and the panel's controls, whose moves
	// send midiDevice.sendControl. The sections of one device show the same panel and the same values, also those that
	// another client sends. Use it on the UI thread; the binding must outlive it.
	class DevicePanels final : private Rml::EventListener
	{
	public:
		// open opens the panel window of the device by its name, showing that panel (empty for the one it shows now).
		DevicePanels(EngineBinding& binding, const StringTable& strings,
			std::function<void(const std::string& device, const std::string& panel)> open);
		~DevicePanels() override;
		DevicePanels(const DevicePanels&) = delete;
		DevicePanels& operator=(const DevicePanels&) = delete;
		DevicePanels(DevicePanels&&) = delete;
		DevicePanels& operator=(DevicePanels&&) = delete;

		// Shows the device, by its name (empty for none), in the element, which it fills and keeps following until the
		// element goes or shows another one.
		void show(Rml::Element& element, const std::string& device);

	private:
		// An object on the panel a section shows: the panel that it belongs to (in Section::panels, which starts with
		// the panel shown), its control there, its place on the panel shown, a subpanel's objects moved by the
		// subpanel's own place, and the node whose view of that panel it is (empty for the device itself).
		struct Object
		{
			size_t panel = 0;
			size_t control = 0;
			int x = 0;
			int y = 0;
			std::string node;
		};

		// A panel that a section shows as one node sees it: the panel shown, or one that a subpanel embeds, with the
		// node whose view of it (empty for the device itself) (MIDI Devices pp. 19-20).
		struct ShownPanel
		{
			engine::Json panel;
			std::string node;

			bool operator==(const ShownPanel& other) const { return panel == other.panel && node == other.node; }
		};

		struct Section
		{
			Rml::ObserverPtr<Rml::Element> element;
			std::string device;
			engine::Json panel;             // whose objects the element has, null for none
			std::vector<ShownPanel> panels; // the panel shown and the panels that its subpanels embed, resolved
			std::vector<Object> objects;    // its objects, by the index in their control attribute
		};

		struct Browser
		{
			Rml::ObserverPtr<Rml::Element> document;
			Rml::ObserverPtr<Rml::Element> menu;
		};

		void ProcessEvent(Rml::Event& event) override;
		void openBrowser(Rml::Element& button, const std::string& device);
		void takeSettings(const engine::Json& values);
		void readValues(const std::string& device, const std::string& node);
		std::string objectsRml(const engine::Json& device, ShownPanel panel, Section& section,
			std::vector<std::string>& path, int x, int y);
		// By value: the panel is one of those that panels holds, which a subpanel adds to.
		void collectPanels(const engine::Json& device, ShownPanel panel, std::vector<ShownPanel>& panels,
			std::vector<std::string>& path);
		// The pictures that the panels have as their background (MIDI Devices p. 12): asked again when the devices'
		// panels change, as a picture comes in with them.
		void readPictures();
		// The picture that a panel has as its background, as RML, behind its objects; nothing for a panel without
		// one, or whose picture the folder no longer has.
		std::string bitmapRml(const engine::Json& panel) const;
		void fill(Section& section);
		void fillValues(const Section& section);
		void fillAll(const std::string& device = {}); // of every device when empty
		const engine::Json& panels(const std::string& device) const;

		EngineBinding& m_binding;
		const StringTable& m_strings;
		std::function<void(const std::string& device, const std::string& panel)> m_open;
		std::vector<Section> m_sections;
		std::vector<Browser> m_browsers;
		engine::Json m_devices = engine::Json::object(); // midi.devices
		engine::Json m_shown = engine::Json::object();   // ui.devicePanels
		// midiDevice.panelValues by device and by the node whose view of the panels it is (empty for each panel's own
		// node), for the views that a section shows.
		std::map<std::string, std::map<std::string, engine::Json>> m_values;
		// The pictures that the panels have as their background, by the name each has in the folder they are kept
		// in (MIDI Devices p. 12), with the path that shows it.
		std::map<std::string, std::string> m_pictures;
		bool m_devicesKnown = false;
		bool m_shownKnown = false;
		bool m_filling = false; // while setting values, whose changes aren't the user's
		int m_sending = 0;      // moves without an answer: the controls are ahead of the engine
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it's gone
	};
}
