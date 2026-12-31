// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/modulationconnections.h"

#include "platform/log.h"
#include "ui/localization.h"
#include "ui/widgets.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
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

		std::string button(const StringTable& strings, const char* action, const std::string& id, bool toggle = false)
		{
			std::string rml = toggle ? R"(<button type="toggle" action=")" : R"(<button action=")";
			rml += action;
			rml += R"(" title=")";
			rml += encode(strings.text(id + "Tip"));
			rml += R"(">)";
			rml += encode(strings.text(id));
			return rml + "</button>";
		}

		void setAttribute(Rml::Element& element, const char* attribute, bool set)
		{
			if (element.HasAttribute(attribute) == set)
				return;
			if (set)
				element.SetAttribute(attribute, "");
			else
				element.RemoveAttribute(attribute);
		}
	}

	ModulationConnections::ModulationConnections(EngineBinding& binding, const StringTable& strings,
		Rml::Element& element, ModulatorActions actions, uint64_t track, uint64_t channel, Json target, bool open)
		: m_binding(binding), m_strings(strings), m_root(element.GetObserverPtr()), m_actions(std::move(actions)),
		  m_track(track), m_channel(channel), m_target(std::move(target)), m_open(open),
		  m_steps(binding.stepOwner("modulation")), m_learn(binding),
		  m_changed(binding.on("modulators.changed", [this](const engine::Event&) { request(); }))
	{
		if (m_target.at("type") == "instrument")
		{
			m_instrumentChanged.push_back(binding.on("channel.changed",
				[this](const engine::Event& event)
				{
					const Json& changed = event.data.at("channel");
					if (changed.at("id") != m_channel)
						return;
					const std::string instrument = changed.value("instrument", std::string());
					if (std::exchange(m_instrument, instrument) != instrument)
						parametersChanged();
				}));
			m_instrumentChanged.push_back(binding.on("instrument.parametersChanged",
				[this](const engine::Event& event)
				{
					if (event.data.at("channel") == m_channel && event.data.at("metadata") == true)
						parametersChanged();
				}));
		}
		element.SetClass("modulation", true);
		std::string rml = button(strings, "modulation", "modulation.show");
		rml += R"(<div class="modulation-body"><div class="modulation-tools">)";
		rml += button(strings, "bypassAll", "modulation.bypassAll", true);
		rml += button(strings, "removeAll", "modulation.removeAll");
		if (m_actions.showModulators)
			rml += button(strings, "showModulators", "modulation.showModulators");
		rml += R"(</div><div class="modulation-rows"/><div class="modulation-add"><select action="source" title=")";
		rml += encode(strings.text("modulation.sourceTip"));
		rml += R"("/><select action="parameter" title=")";
		rml += encode(strings.text("modulators.destinationTip"));
		rml += R"("/>)";
		rml += button(strings, "add", "modulators.addConnection");
		rml += button(strings, "learn", "modulators.learn");
		rml += "</div></div>";
		element.SetInnerRML(rml);
		element.AddEventListener(Rml::EventId::Click, this);
		element.AddEventListener(Rml::EventId::Change, this);
		if (Rml::ElementDocument* document = element.GetOwnerDocument())
		{
			Rml::Element* menu = document->AppendChild(document->CreateElement("menu"));
			menu->SetClass("modulation-targets-menu", true);
			menu->AddEventListener(Rml::EventId::Click, this);
			m_menu = menu->GetObserverPtr();
		}
		element.SetClass("open", m_open);
		m_binding.send("modulator.types", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_types = result.value.at("types");
				request();
			});
	}

	ModulationConnections::~ModulationConnections()
	{
		if (m_root)
		{
			m_root->RemoveEventListener(Rml::EventId::Click, this);
			m_root->RemoveEventListener(Rml::EventId::Change, this);
		}
		if (Rml::Element* menu = m_menu.get())
		{
			menu->RemoveEventListener(Rml::EventId::Click, this);
			if (Rml::Element* parent = menu->GetParentNode())
				parent->RemoveChild(menu);
		}
	}

	std::function<void(const engine::Result&)> ModulationConnections::whenRefused()
	{
		return [this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
		{
			if (alive.expired() || result.ok())
				return;
			logging::warning("a modulation connection command failed: {}", result.error);
			m_shown.clear(); // the real state comes back
			request();
		};
	}

	void ModulationConnections::request()
	{
		if (!m_root) // its panel was made anew
			return;
		m_binding.send("modulator.list", {{"track", m_track}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_modulators = result.value.at("modulators");
				if (m_open && m_parametersStale)
					requestParameters();
				show();
			});
	}

	void ModulationConnections::requestParameters()
	{
		// Only once the connections show: parameter.list asks a plugin for the text of every parameter.
		m_parametersStale = false;
		m_binding.send("parameter.list", {{"channel", m_channel}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_destinations = Json::array();
				m_parameters = Json::array();
				for (const Json& parameter : result.value.at("parameters"))
				{
					if (modulationDestination(parameter.at("target")))
						m_destinations.push_back(parameter);
					if (m_target.at("type") != "modulator" && mine(parameter.at("target")) &&
						!parameter.value("file", false))
						m_parameters.push_back(parameter);
				}
				m_shown.clear();
				show();
				if (Rml::Element* menu = m_menu.get(); menu != nullptr && menu->IsClassSet("open"))
				{
					fillOffered(m_menuModulator);
					fillDestinationMenu(*menu);
				}
			});
	}

	void ModulationConnections::parametersChanged()
	{
		m_parametersStale = true;
		if (m_open)
			request();
	}

	bool ModulationConnections::mine(const Json& target) const
	{
		return std::all_of(m_target.items().begin(), m_target.items().end(),
			[&target](const auto& each) { return target.value(each.key(), Json()) == each.value(); });
	}

	Json ModulationConnections::myConnections() const
	{
		Json list = Json::array();
		for (const Json& modulator : m_modulators)
			for (const Json& connection : modulator.at("connections"))
				if (mine(connection.at("target")))
					list.push_back({{"modulator", modulator}, {"connection", connection}});
		return list;
	}

	std::string ModulationConnections::rowRml(const Json& modulator, const Json& connection) const
	{
		std::string name = m_strings.text("modulators.goneTarget", {{"type", m_target.at("type").get<std::string>()}});
		for (const Json& parameter : m_parameters)
			if (parameter.at("target") == connection.at("target"))
				name = parameter.at("name").get<std::string>();
		std::string rml = R"(<div class="modulation-row" data-connection=")";
		rml += std::to_string(connection.at("id").get<uint64_t>());
		rml += R"(" data-modulator=")";
		rml += std::to_string(modulator.at("id").get<uint64_t>());
		rml += R"("><button class="modulation-source" action="openModulator" data-i18n-user="" title=")";
		rml += encode(m_strings.text("modulation.openModulatorTip"));
		rml += R"(">)";
		rml += encode(modulator.at("name").get<std::string>());
		rml += R"(</button><button class="connection-target)";
		rml += m_learn.active() && m_learnConnection == connection.at("id").get<uint64_t>() ? " checked" : "";
		rml += R"(" action="changeDestination" data-i18n-user="" title=")";
		rml += encode(m_strings.text("modulators.changeDestinationTip"));
		rml += R"(">)";
		rml += encode(name);
		rml += "</button>";
		rml += connectionControlsRml(m_strings, connection);
		return rml + "</div>";
	}

	void ModulationConnections::show()
	{
		if (!m_root)
			return;
		if (m_target.at("type") == "modulator")
		{
			// The panel's modulator's own parameters: among those of the track's modulators.
			m_parameters = Json::array();
			for (Json& each : modulatorDestinations(m_strings, m_types, m_modulators))
				if (mine(each.at("target")))
					m_parameters.push_back(std::move(each));
		}
		const Json connections = myConnections();
		if (Rml::Element* toggle = m_root->QuerySelector("[action=modulation]"))
			toggle->SetClass("checked", !connections.empty());
		bool bypassed = !connections.empty();
		std::string key;
		for (const Json& modulator : m_modulators)
			key += modulator.at("id").dump() + modulator.at("name").dump();
		for (const Json& each : connections)
		{
			const Json& connection = each.at("connection");
			bypassed = bypassed && connection.at("bypass") == true;
			key += ";" + connection.at("id").dump() + connection.at("target").dump();
		}
		if (Rml::Element* bypassAll = m_root->QuerySelector("[action=bypassAll]"))
		{
			setAttribute(*bypassAll, "checked", bypassed);
			setAttribute(*bypassAll, "disabled", connections.empty()); // a click would light it and change nothing
		}
		if (key == m_shown)
		{
			for (const Json& each : connections)
			{
				Rml::ElementList controls;
				m_root->QuerySelectorAll(
					controls, "[data-connection=\"" + each.at("connection").at("id").dump() + "\"] [action]");
				for (Rml::Element* control : controls)
					showConnection(*control, each.at("connection"));
			}
			return;
		}
		m_shown = key;
		std::string rows;
		for (const Json& each : connections)
			rows += rowRml(each.at("modulator"), each.at("connection"));
		if (Rml::Element* element = m_root->QuerySelector(".modulation-rows"))
			element->SetInnerRML(rows);
		// An existing modulator but the panel's own, or a new one of a type (p. 1074).
		widgets::Options sources;
		size_t slot = 0;
		for (const Json& modulator : m_modulators)
		{
			++slot;
			if (modulator.at("id") != m_target.value("modulator", Json()))
				sources.emplace_back(modulator.at("id").dump(),
					m_strings.text("modulators.slotName",
						{{"number", std::to_string(slot)}, {"name", modulator.at("name").get<std::string>()}}));
		}
		if (m_modulators.size() < 8)
			for (const Json& type : m_types)
				sources.emplace_back("+" + type.at("id").get<std::string>(),
					m_strings.text("modulation.newModulator", {{"type", type.at("name").get<std::string>()}}));
		if (std::none_of(
				sources.begin(), sources.end(), [this](const auto& option) { return option.first == m_source; }))
			m_source = sources.empty() ? std::string() : sources.front().first;
		if (Rml::Element* select = m_root->QuerySelector("select[action=source]"))
			widgets::fill(*select, sources, m_source);
		widgets::Options parameters;
		for (size_t i = 0; i < m_parameters.size(); ++i)
			parameters.emplace_back(std::to_string(i), m_parameters.at(i).at("name").get<std::string>());
		if (Rml::Element* select = m_root->QuerySelector("select[action=parameter]"))
		{
			const auto chosen = select->GetAttribute<Rml::String>("value", "0");
			widgets::fill(*select, parameters,
				std::strtoull(chosen.c_str(), nullptr, 10) < parameters.size() && !chosen.empty() ? chosen : "0");
		}
	}

	void ModulationConnections::fillOffered(uint64_t modulator)
	{
		m_offered = m_destinations;
		for (Json& each : modulatorDestinations(m_strings, m_types, m_modulators, modulator))
			m_offered.push_back(std::move(each));
	}

	void ModulationConnections::fillDestinationMenu(Rml::Element& menu) const
	{
		std::string rml = R"(<menuitem action="learnDestination">)" + encode(m_strings.text("modulators.learn")) +
			R"(</menuitem><menuseparator/>)";
		size_t index = 0;
		for (const Json& each : m_offered)
		{
			rml += R"(<menuitem action="destination" data-index=")";
			rml += std::to_string(index++);
			rml += R"(" data-i18n-user="">)";
			rml += encode(each.at("name").get<std::string>());
			rml += R"(</menuitem>)";
		}
		menu.SetInnerRML(rml);
	}

	void ModulationConnections::openDestinations(Rml::Element& anchor, uint64_t modulator, uint64_t connection)
	{
		Rml::Element* menu = m_menu.get();
		if (menu == nullptr)
			return;
		m_menuConnection = connection;
		m_menuModulator = modulator;
		learn(false);
		fillOffered(modulator);
		fillDestinationMenu(*menu);
		openMenu(*menu, {anchor.GetAbsoluteLeft(), anchor.GetAbsoluteTop() + anchor.GetOffsetHeight()});
		requestParameters(); // inserts may have come or gone since the list was read
	}

	void ModulationConnections::connect(const Json& target)
	{
		if (m_source.empty())
			return;
		if (m_source.front() == '+')
			m_binding.send("modulator.add",
				{{"track", m_track}, {"type", m_source.substr(1)},
					{"connections", Json::array({{{"target", target}, {"depth", 1.0}}})}},
				whenRefused());
		else
			m_binding.send("modulator.connect",
				{{"modulator", std::strtoull(m_source.c_str(), nullptr, 10)}, {"target", target}, {"depth", 1.0}},
				whenRefused());
	}

	void ModulationConnections::assigned(uint64_t connection, const Json& target)
	{
		learn(false);
		if (connection != 0)
			m_binding.send("modulator.setConnection", {{"connection", connection}, {"target", target}}, whenRefused());
		else
			connect(target);
	}

	void ModulationConnections::learn(bool on, uint64_t connection)
	{
		m_learnConnection = on ? connection : 0;
		if (on)
			m_learn.start(m_track,
				[this, connection](const Json& target)
				{
					if (connection == 0 && !mine(target))
					{
						learn(true); // until it is one of the panel's: this section shows no other's connections
						return;
					}
					assigned(connection, target);
				});
		else
			m_learn.stop();
		if (Rml::Element* button = m_root ? m_root->QuerySelector("[action=learn]") : nullptr)
			button->SetClass("checked", on && m_learnConnection == 0);
		if (m_root)
		{
			Rml::ElementList targets;
			m_root->QuerySelectorAll(targets, ".modulation-row .connection-target");
			for (Rml::Element* button : targets)
			{
				const Rml::Element* row = button->Closest("[data-connection]");
				const uint64_t id = row == nullptr ? 0 : row->GetAttribute<uint64_t>("data-connection", 0);
				button->SetClass("checked", on && id != 0 && id == m_learnConnection);
			}
		}
	}

	void ModulationConnections::moved(const Json& target)
	{
		if (!m_learn.active() || !modulationDestination(target) || (m_learnConnection == 0 && !mine(target)))
			return;
		assigned(m_learnConnection, target);
	}

	void ModulationConnections::sendAll(const char* description, const char* command, const Json& change)
	{
		Json commands = Json::array();
		for (const Json& each : myConnections())
		{
			Json parameters = change;
			parameters["connection"] = each.at("connection").at("id");
			commands.push_back({{"command", command}, {"parameters", std::move(parameters)}});
		}
		if (!commands.empty())
			m_binding.send("history.transaction",
				{{"description", m_strings.text(description)}, {"commands", std::move(commands)}}, whenRefused());
	}

	void ModulationConnections::click(Rml::Element& control)
	{
		const auto action = control.GetAttribute<Rml::String>("action", "");
		if (action == "modulation")
		{
			m_open = !m_open;
			if (!m_open)
				learn(false);
			m_root->SetClass("open", m_open);
			request();
		}
		else if (action == "bypassAll")
		{
			sendAll("undo.bypassModulationConnections", "modulator.setConnection",
				{{"bypass", !control.HasAttribute("checked")}});
		}
		else if (action == "removeAll")
		{
			sendAll("undo.removeModulationConnections", "modulator.disconnect", Json::object());
		}
		else if (action == "showModulators" && m_actions.showModulators)
		{
			m_actions.showModulators(m_track);
		}
		else if (action == "openModulator" && m_actions.openModulator)
		{
			if (const Rml::Element* row = control.Closest("[data-modulator]"))
				m_actions.openModulator(m_track, row->GetAttribute<uint64_t>("data-modulator", 0));
		}
		else if (action == "add")
		{
			const Rml::Element* select = m_root->QuerySelector("select[action=parameter]");
			const size_t index = select == nullptr
				? 0
				: std::strtoull(select->GetAttribute<Rml::String>("value", "0").c_str(), nullptr, 10);
			if (index < m_parameters.size())
				connect(m_parameters.at(index).at("target"));
		}
		else if (action == "learn")
		{
			const bool cancel = m_learn.active() && m_learnConnection == 0;
			learn(!cancel);
		}
		else if (action == "changeDestination")
		{
			if (const Rml::Element* row = control.Closest("[data-connection]"))
				openDestinations(control, row->GetAttribute<uint64_t>("data-modulator", 0),
					row->GetAttribute<uint64_t>("data-connection", 0));
		}
		else if (action == "learnDestination")
		{
			learn(true, m_menuConnection);
		}
		else if (action == "destination")
		{
			const auto index = control.GetAttribute<size_t>("data-index", 0);
			if (index < m_offered.size())
				m_binding.send("modulator.setConnection",
					{{"connection", m_menuConnection}, {"target", m_offered.at(index).at("target")}}, whenRefused());
		}
	}

	void ModulationConnections::ProcessEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		Rml::Element* control = const_cast<Rml::Element*>(
			target == nullptr || target->HasAttribute("action") ? target : target->Closest("[action]"));
		if (control == nullptr)
			return;
		const bool inRoot = m_root && m_root->Contains(control);
		const bool inMenu = m_menu && m_menu->Contains(control);
		if (!(inRoot || inMenu))
			return;
		if (inRoot) // the panel around it has controls with actions of its own; the menu closes in its default action
			event.StopPropagation();
		if (changeConnection(m_binding, m_strings, m_steps, m_modulators, *control, event, whenRefused()))
			return;
		if (event == Rml::EventId::Click)
			click(*control);
		else if (control->GetAttribute<Rml::String>("action", "") == "source")
			m_source = event.GetParameter<Rml::String>("value", m_source);
	}
}
