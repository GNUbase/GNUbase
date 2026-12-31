// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/devicepanels.h"

#include "engine/midi/deviceparameters.h"
#include "platform/log.h"
#include "ui/stringtable.h"
#include "ui/widgets.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		std::string encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}

		// The size a control of a panel gets when the panel places it without a size of its own, in dp.
		int defaultWidth(const std::string& kind)
		{
			if (kind == "fader" || kind == "switch")
				return 32;
			if (kind == "dataEntry")
				return 72;
			if (kind == "label")
				return 96;
			return 56; // knob
		}

		int defaultHeight(const std::string& kind)
		{
			if (kind == "fader")
				return 152;
			if (kind == "dataEntry" || kind == "switch")
				return 56;
			if (kind == "label")
				return 20;
			return 88; // knob
		}

		Rml::Property dp(int value)
		{
			return {static_cast<float>(value), Rml::Unit::DP};
		}

		// The panel that a subpanel control embeds, or null: one the device has and that isn't on the way down, so
		// that a setting that loops can't here.
		const Json* embeddedPanel(const Json& device, const Json& control, const std::vector<std::string>& path)
		{
			const auto name = control.value("panel", std::string());
			const Json* embedded = engine::midi::devicePanel(device, name);
			if (embedded == nullptr || std::find(path.begin(), path.end(), name) != path.end())
				return nullptr;
			return embedded;
		}

		// The node that a panel of the device belongs to: empty for the device itself.
		std::string ownNode(const Json& device, const std::string& name)
		{
			const Json* panel = engine::midi::devicePanel(device, name);
			return panel == nullptr ? std::string() : panel->value("node", std::string());
		}

		// A panel's name, with the path of its node before it when it belongs to one.
		std::string panelLabel(const Json& panel)
		{
			auto name = panel.at("name").get<std::string>();
			const auto node = panel.value("node", std::string());
			if (node.empty())
				return name;
			std::string label = node;
			label.append(" / ");
			label.append(name);
			return label;
		}

		// A control of a panel (midi.devices): its name, its widget at its default and the value it has. One the
		// panel places (its x) carries its place, which fill sets as geometry from the data.
		std::string controlRml(const Json& control, size_t index)
		{
			const auto kind = control.value("kind", std::string("knob"));
			const std::string number = std::to_string(index);
			const std::string place = control.contains("x") ? " placed" : "";
			if (kind == "background")
				return R"(<div class="device-control device-background)" + place + R"(" control=")" + number +
					R"(")/>")";
			const std::string name = R"(<span class="device-control-name" data-i18n-user="">)" +
				encode(control.at("name").get<std::string>()) + "</span>";
			if (kind == "label")
				return R"(<div class="device-control device-label)" + place + R"(" control=")" + number + R"(">)" +
					name + "</div>";
			const int min = control.value("min", 0);
			std::string rml = R"(<div class="device-control)" + place + R"(" control=")" + number + R"(">)" + name;
			if (kind == "switch")
			{
				rml += R"(<input type="checkbox" class="checkbox" device-control=")" + number + R"("/>)";
			}
			else
			{
				const std::string start = std::to_string(control.value("default", min));
				rml += "<" + (kind == "dataEntry" ? "valuefield" : kind) + R"( device-control=")" + number +
					R"(" min=")" + std::to_string(min) + R"(" max=")" + std::to_string(control.value("max", 127)) +
					R"(" step="1" decimals="0" value=")" + start + R"(" default=")" + start + R"("/>)";
			}
			if (kind != "dataEntry") // which shows its value itself
				rml += R"(<span class="device-value" device-value=")" + number + R"("/>)";
			return rml + "</div>";
		}
	}

	DevicePanels::DevicePanels(EngineBinding& binding, const StringTable& strings,
		std::function<void(const std::string& device, const std::string& panel)> open)
		: m_binding(binding), m_strings(strings), m_open(std::move(open))
	{
		m_subscriptions.push_back(m_binding.on(
			"settings.changed", [this](const engine::Event& event) { takeSettings(event.data.at("values")); }));
		m_subscriptions.push_back(m_binding.on("midiDevice.controlChanged",
			[this](const engine::Event& event)
			{
				const auto device = event.data.at("device").get<std::string>();
				const auto known = m_values.find(device);
				if (known == m_values.end())
					return; // read when a section shows the device
				// A panel of identical nodes has a value for each node that shares it, so the event names the view that
				// changed when it isn't the panel's own node's (MIDI Devices p. 19). Both of its own node's are that
				// one view: the panels without a node, and the panel that the node belongs to.
				const auto panel = event.data.at("panel").get<std::string>();
				const auto control = event.data.at("control").get<std::string>();
				const auto named = event.data.find("node");
				std::vector<std::string> views;
				if (named == event.data.end())
				{
					const auto devices = m_devices.find(device);
					views.emplace_back(devices == m_devices.end() ? std::string() : ownNode(*devices, panel));
					views.emplace_back();
				}
				else
				{
					views.emplace_back(named->get<std::string>());
				}
				bool changed = false;
				for (const std::string& view : views)
				{
					const auto values = known->second.find(view);
					if (values == known->second.end())
						continue; // no section shows that view
					values->second[panel][control] = event.data.at("value");
					changed = true;
				}
				if (changed && m_sending == 0)
					fillAll(device);
			}));
		readPictures();
		// The settings as they are now; a change that came before the answer wins.
		for (const char* key : {"midi.devices", "ui.devicePanels"})
			m_binding.send("settings.get", {{"key", key}},
				[this, key = std::string(key), alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok() && !(key == "midi.devices" ? m_devicesKnown : m_shownKnown))
						takeSettings({{key, result.value.at("value")}});
				});
	}

	DevicePanels::~DevicePanels()
	{
		for (const Section& section : m_sections)
			if (Rml::Element* element = section.element.get())
				for (const Rml::EventId id : {Rml::EventId::Change, Rml::EventId::Click})
					element->RemoveEventListener(id, this);
		for (const Browser& browser : m_browsers)
			if (Rml::Element* menu = browser.menu.get())
				menu->RemoveEventListener(Rml::EventId::Click, this);
	}

	void DevicePanels::takeSettings(const Json& values)
	{
		const auto devices = values.find("midi.devices");
		const auto shown = values.find("ui.devicePanels");
		if (devices != values.end())
		{
			m_devices = *devices;
			m_devicesKnown = true;
			readPictures();                    // a panel that came in or went may have a picture, or leave one unused
			for (const auto& entry : m_values) // a panel's controls and their ranges may have changed
				for (const auto& view : entry.second)
					readValues(entry.first, view.first);
		}
		if (shown != values.end())
		{
			m_shown = *shown;
			m_shownKnown = true;
		}
		if (devices != values.end() || shown != values.end())
			fillAll();
	}

	void DevicePanels::readValues(const std::string& device, const std::string& node)
	{
		if (!m_devices.contains(device))
			return;
		Json parameters = {{"device", device}};
		if (!node.empty())
			parameters["node"] = node;
		// A view asked for the first time is there, so that a second section doesn't ask again; one that is asked
		// again keeps its values, which it shows until the answer comes.
		if (m_values[device].find(node) == m_values[device].end())
			m_values[device][node] = Json::object();
		m_binding.send("midiDevice.panelValues", std::move(parameters),
			[this, device, node, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_values[device][node] = result.value.at("panels");
				fillAll(device);
			});
	}

	void DevicePanels::readPictures()
	{
		m_binding.send("midiDevice.bitmaps", engine::Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				const auto folder = result.value.value("folder", std::string());
				m_pictures.clear();
				for (const engine::Json& each : result.value.value("bitmaps", engine::Json::array()))
					m_pictures[each.at("file").get<std::string>()] =
						folder.empty() ? std::string() : folder + "/" + each.at("file").get<std::string>();
				fillAll();
			});
	}

	std::string DevicePanels::bitmapRml(const Json& panel) const
	{
		const auto bitmap = panel.find("bitmap");
		if (bitmap == panel.end())
			return {};
		const auto picture = m_pictures.find(bitmap->get<std::string>());
		if (picture == m_pictures.end() || picture->second.empty())
			return {};
		return R"(<img class="device-panel-bitmap" src=")" + encode(picture->second) + R"("/>)";
	}

	const Json& DevicePanels::panels(const std::string& device) const
	{
		static const Json none = Json::array();
		const auto found = m_devices.find(device);
		if (found == m_devices.end())
			return none;
		const auto list = found->find("panels");
		return list == found->end() ? none : *list;
	}

	void DevicePanels::show(Rml::Element& element, const std::string& device)
	{
		m_sections.erase(std::remove_if(m_sections.begin(), m_sections.end(),
							 [](const Section& section) { return !section.element; }),
			m_sections.end());
		auto section = std::find_if(m_sections.begin(), m_sections.end(),
			[&element](const Section& each) { return each.element.get() == &element; });
		if (section == m_sections.end())
		{
			element.SetInnerRML(R"(<div class="device-panel-head"><select device-panel="choose" title=")" +
				encode(m_strings.text("devicePanel.panel")) + R"("/><button device-panel="open" title=")" +
				encode(m_strings.text("devicePanel.open")) +
				R"("><svg class="icon" src="../icons/general-settings.svg"/></button></div>)"
				R"(<div class="device-controls"/>)");
			for (const Rml::EventId id : {Rml::EventId::Change, Rml::EventId::Click})
				element.AddEventListener(id, this);
			m_sections.push_back({element.GetObserverPtr(), device, nullptr, {}, {}});
			section = std::prev(m_sections.end());
		}
		else if (section->device == device)
		{
			return;
		}
		section->device = device;
		fill(*section);
	}

	void DevicePanels::fillAll(const std::string& device)
	{
		for (Section& section : m_sections)
			if (section.element && (device.empty() || section.device == device))
				fill(section);
	}

	// The objects of a panel and of the panels that its subpanels embed, as RML, each at its place on the panel shown
	// and added to the section's objects: the panel it belongs to (the section's panels, which starts with the one
	// shown), its control there and its place, a subpanel's objects moved by the subpanel's place. Each is the node
	// whose view of its panel it is, which a shared panel has one of per node (MIDI Devices pp. 19-20). path holds
	// the panels on the way down, so that a setting that loops can't here.
	std::string DevicePanels::objectsRml(
		const Json& device, ShownPanel panel, Section& section, std::vector<std::string>& path, int x, int y)
	{
		std::string rml;
		// This panel's own place among the section's panels, which a subpanel before them has just changed.
		const size_t own = section.panels.size() - 1;
		const Json& controls = panel.panel.at("controls");
		for (size_t i = 0; i < controls.size(); ++i)
		{
			const Json& control = controls[i];
			if (control.value("kind", std::string("knob")) == "subpanel")
			{
				const Json* embedded = embeddedPanel(device, control, path);
				if (embedded == nullptr)
					continue;
				// The node whose view of it the subpanel shows: the one it names, else the node of the panel that it
				// embeds.
				const std::string shown = control.value("node", embedded->value("node", std::string()));
				section.panels.push_back({engine::midi::resolvedPanel(device, *embedded, shown), shown});
				path.push_back(embedded->at("name").get<std::string>());
				rml += objectsRml(
					device, section.panels.back(), section, path, x + control.value("x", 0), y + control.value("y", 0));
				path.pop_back();
				continue;
			}
			section.objects.push_back({own, i, x + control.value("x", 0), y + control.value("y", 0), panel.node});
			rml += controlRml(control, section.objects.size() - 1);
		}
		return rml;
	}

	// The panels that a panel's subpanels embed, below the panel in the order that objectsRml follows, each resolved
	// as it shows. path holds the panels on the way down.
	void DevicePanels::collectPanels(
		const Json& device, ShownPanel panel, std::vector<ShownPanel>& panels, std::vector<std::string>& path)
	{
		for (const Json& control : panel.panel.at("controls"))
		{
			if (control.value("kind", std::string("knob")) != "subpanel")
				continue;
			const Json* embedded = embeddedPanel(device, control, path);
			if (embedded == nullptr)
				continue;
			const std::string shown = control.value("node", embedded->value("node", std::string()));
			panels.push_back({engine::midi::resolvedPanel(device, *embedded, shown), shown});
			path.push_back(embedded->at("name").get<std::string>());
			collectPanels(device, panels.back(), panels, path);
			path.pop_back();
		}
	}

	void DevicePanels::fill(Section& section)
	{
		Rml::Element& element = *section.element.get();
		const Json& list = panels(section.device);
		const std::string chosen = m_shown.value(section.device, std::string());
		Json panel; // none chosen, or it is gone
		// The options are numbered, as a panel may have any name.
		widgets::Options options{{"0", m_strings.text("devicePanel.none")}};
		std::string value = "0";
		for (const Json& each : list)
		{
			const auto name = each.at("name").get<std::string>();
			const std::string number = std::to_string(options.size());
			options.emplace_back(number, panelLabel(each));
			if (name != chosen)
				continue;
			value = number;
			panel = engine::midi::resolvedPanel(m_devices.at(section.device), each);
		}
		m_filling = true;
		if (Rml::Element* select = element.QuerySelector("[device-panel=choose]"))
		{
			widgets::fill(*select, options, value);
			if (list.empty())
				select->SetAttribute("disabled", "");
			else
				select->RemoveAttribute("disabled");
		}
		if (Rml::Element* open = element.QuerySelector("[device-panel=open]"))
		{
			if (m_devices.contains(section.device))
				open->RemoveAttribute("disabled");
			else
				open->SetAttribute("disabled", "");
		}
		// The panels that the panel shown and its subpanels embed: a rebuild also when that list changed, as an
		// embedded panel's own objects do while the panel that embeds it stays as it was. The panel shown is the one
		// that its own node sees it as.
		std::vector<ShownPanel> resolved;
		if (panel.is_object())
		{
			resolved.push_back({panel, panel.value("node", std::string())});
			std::vector<std::string> path{panel.at("name").get<std::string>()};
			collectPanels(m_devices.at(section.device), resolved.front(), resolved, path);
		}
		if (panel != section.panel || resolved != section.panels)
		{
			section.panels.clear();
			section.objects.clear();
			std::string rml = "<div class=\"device-panel-area\">";
			if (panel.is_object())
			{
				section.panels.push_back(resolved.front());
				rml += bitmapRml(panel);
				std::vector<std::string> path{panel.at("name").get<std::string>()};
				rml += objectsRml(m_devices.at(section.device), section.panels.front(), section, path, 0, 0);
			}
			rml += "</div>";
			if (Rml::Element* body = element.QuerySelector(".device-controls"))
			{
				body->SetInnerRML(rml);
				// The panel's size and its objects' places, as geometry from the data (MIDI Devices pp. 10-12).
				const int width = panel.is_object() ? panel.value("width", 0) : 0;
				const int height = panel.is_object() ? panel.value("height", 0) : 0;
				Rml::Element* area = body->QuerySelector(".device-panel-area");
				if (area != nullptr && width > 0 && height > 0)
				{
					area->SetProperty(Rml::PropertyId::Width, dp(width));
					area->SetProperty(Rml::PropertyId::Height, dp(height));
					// Only an area that has the panel's size clips its objects (resources/styles/base.rcss).
					area->SetClass("sized", true);
				}
				for (size_t i = 0; i < section.objects.size(); ++i)
				{
					const Object& object = section.objects[i];
					if (object.panel >= section.panels.size())
						continue; // the panel changed under a rebuild that came late
					const Json& embedded = section.panels[object.panel].panel;
					const Json& control = embedded.at("controls").at(object.control);
					const auto kind = control.value("kind", std::string("knob"));
					Rml::Element* objectElement =
						body->QuerySelector(".device-control[control=\"" + std::to_string(i) + "\"]");
					if (objectElement == nullptr)
						continue;
					if (control.contains("x"))
					{
						const int w = control.value(
							"width", kind == "background" ? embedded.value("width", 352) : defaultWidth(kind));
						const int h = control.value(
							"height", kind == "background" ? embedded.value("height", 352) : defaultHeight(kind));
						objectElement->SetProperty(Rml::PropertyId::Left, dp(object.x));
						objectElement->SetProperty(Rml::PropertyId::Top, dp(object.y));
						objectElement->SetProperty(Rml::PropertyId::Width, dp(w));
						objectElement->SetProperty(Rml::PropertyId::Height, dp(h));
					}
					if (kind == "background")
					{
						// The background's color is user data (tests/stylerules_tests.cpp).
						const std::string color = control.value("color", std::string());
						if (!color.empty())
							objectElement->SetProperty("background-color", color);
						else
							objectElement->RemoveProperty("background-color");
					}
				}
			}
			section.panel = std::move(panel);
		}
		// The values of each view that the section's objects are, read once for each node, also when another section
		// of the device shows it or the panel stays as it was.
		if (m_devices.contains(section.device))
		{
			std::vector<std::string> nodes;
			for (const Object& object : section.objects)
				if (std::find(nodes.begin(), nodes.end(), object.node) == nodes.end())
					nodes.push_back(object.node);
			const auto& known = m_values[section.device];
			for (const std::string& node : nodes)
				if (known.find(node) == known.end())
					readValues(section.device, node);
		}
		fillValues(section);
		m_filling = false;
		if (Rml::Context* context = element.GetContext())
			context->RequestNextUpdate(0);
	}

	void DevicePanels::fillValues(const Section& section)
	{
		if (m_sending != 0 || !section.panel.is_object())
			return; // the answer of the last move fills them
		const auto device = m_values.find(section.device);
		for (size_t i = 0; i < section.objects.size(); ++i)
		{
			const Object& object = section.objects[i];
			if (object.panel >= section.panels.size())
				continue; // the panel changed under an answer that came late
			const Json& panel = section.panels[object.panel].panel;
			const Json& control = panel.at("controls").at(object.control);
			Json values = Json::object();
			if (device != m_values.end())
				if (const auto view = device->second.find(object.node); view != device->second.end())
					values = view->second.value(panel.at("name").get<std::string>(), Json::object());
			const std::string number = std::to_string(i);
			Rml::Element* widget = section.element->QuerySelector("[device-control=\"" + number + "\"]");
			if (widget == nullptr)
				continue; // a label
			const int value =
				values.value(control.at("name").get<std::string>(), control.value("default", control.value("min", 0)));
			if (widget->GetTagName() == "input")
			{
				if (value == control.value("max", 127))
					widget->SetAttribute("checked", "");
				else
					widget->RemoveAttribute("checked");
			}
			else
			{
				widget->SetAttribute("value", std::to_string(value));
			}
			if (Rml::Element* text = section.element->QuerySelector("[device-value=\"" + number + "\"]"))
				text->SetInnerRML(std::to_string(value));
		}
	}

	// Ctrl/Cmd-click on Open Device Panels: the panel browser menu, with every panel of the device, named with its
	// node when it has one. Picking one opens the device's window on it.
	void DevicePanels::openBrowser(Rml::Element& button, const std::string& device)
	{
		Rml::Element* menu = nullptr;
		Rml::ElementDocument* document = button.GetOwnerDocument();
		for (const Browser& browser : m_browsers)
			if (browser.document.get() == document)
				menu = browser.menu.get();
		if (menu == nullptr && document != nullptr)
		{
			menu = document->AppendChild(document->CreateElement("menu"));
			menu->SetId("device-panel-browser");
			menu->AddEventListener(Rml::EventId::Click, this);
			m_browsers.push_back({document->GetObserverPtr(), menu->GetObserverPtr()});
		}
		if (menu == nullptr)
			return;
		std::string rml;
		for (const Json& each : panels(device))
		{
			const auto name = each.at("name").get<std::string>();
			rml += R"(<menuitem device-panel-pick=")" + encode(name) + R"(" device-panel-device=")" + encode(device) +
				R"(" data-i18n-user="">)" + encode(panelLabel(each)) + "</menuitem>";
		}
		menu->SetInnerRML(rml);
		openMenu(*menu, {button.GetAbsoluteLeft(), button.GetAbsoluteTop() + button.GetOffsetHeight()});
	}

	void DevicePanels::ProcessEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		if (event.GetId() == Rml::EventId::Click)
		{
			const Rml::Element* item =
				target->HasAttribute("device-panel-pick") ? target : target->Closest("menuitem[device-panel-pick]");
			if (item != nullptr)
			{
				if (m_open)
					m_open(item->GetAttribute<Rml::String>("device-panel-device", ""),
						item->GetAttribute<Rml::String>("device-panel-pick", ""));
				return;
			}
		}
		const auto section = std::find_if(m_sections.begin(), m_sections.end(),
			[&event](const Section& each) { return each.element.get() == event.GetCurrentElement(); });
		if (section == m_sections.end())
			return;
		if (event.GetId() == Rml::EventId::Click)
		{
			const Rml::Element* button = target->GetAttribute<Rml::String>("device-panel", "") == "open"
				? target
				: target->Closest("[device-panel=open]");
			if (button != nullptr && !button->HasAttribute("disabled"))
			{
				const bool modified = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
				if (modified && !panels(section->device).empty())
				{
					openBrowser(const_cast<Rml::Element&>(*button), section->device);
				}
				else if (m_open)
				{
					// The panel the list shows: the section's own controls change only once the engine has the choice.
					const std::string chosen = m_shown.value(section->device, std::string());
					const Json& list = panels(section->device);
					const bool exists = std::any_of(
						list.begin(), list.end(), [&chosen](const Json& each) { return each.at("name") == chosen; });
					m_open(section->device, exists ? chosen : std::string());
				}
			}
			return;
		}
		event.StopPropagation(); // the view's other controls have changes of their own
		if (m_filling)
			return;
		if (target->HasAttribute("device-panel"))
		{
			const auto index = std::strtoul(event.GetParameter<Rml::String>("value", "0").c_str(), nullptr, 10);
			const Json& list = panels(section->device);
			Json shown = m_shown;
			if (index == 0 || index > list.size())
				shown.erase(section->device);
			else
				shown[section->device] = list[index - 1].at("name");
			m_shown = shown; // a click that comes before the engine's answer finds it
			m_binding.send("settings.set", {{"key", "ui.devicePanels"}, {"value", std::move(shown)}});
			return;
		}
		if (!target->HasAttribute("device-control") || !section->panel.is_object())
			return;
		const auto index = static_cast<size_t>(target->GetAttribute<int>("device-control", 0));
		if (index >= section->objects.size())
			return; // stale, from before the panel was made again
		const Object& object = section->objects[index];
		if (object.panel >= section->panels.size())
			return; // the panel changed under a move that came late
		const Json& panel = section->panels[object.panel].panel;
		const Json& control = panel.at("controls").at(object.control);
		int value = 0;
		if (target->GetTagName() == "input")
			value = target->HasAttribute("checked") ? control.value("max", 127) : control.value("min", 0);
		else
			value = static_cast<int>(std::lround(event.GetParameter<float>("value", 0.0F)));
		if (Rml::Element* text = section->element->QuerySelector("[device-value=\"" + std::to_string(index) + "\"]"))
			text->SetInnerRML(std::to_string(value));
		Json parameters = {{"device", section->device}, {"panel", panel.at("name")}, {"control", control.at("name")},
			{"value", value}};
		// The node whose view of the panel it is, on whose channel a controller goes, as the panel window sends it
		// (MIDI Devices pp. 19-20).
		if (!object.node.empty())
			parameters["node"] = object.node;
		++m_sending;
		m_binding.send("midiDevice.sendControl", std::move(parameters),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (!result.ok())
					logging::warning("The device panel cannot send its control: {}", result.error);
				if (--m_sending == 0)
					fillAll(); // what the engine has, also after a refused move
			});
	}
}
