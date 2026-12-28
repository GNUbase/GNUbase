// SPDX-License-Identifier: GPL-3.0-or-later
// The Modulators tab in the lower zone and its window (#187, reference manual pp. 1064-1073,
// docs/features/modulators.md): the toolbar and the track's modulator slots, built here and driven with the
// modulator.* commands.
#include "ui/modulatorspanel.h"

#include "platform/log.h"
#include "ui/widgets.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <cstdlib>
#include <sstream>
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

		void setClass(Rml::Element* element, const char* name, bool set)
		{
			if (element != nullptr && element->IsClassSet(name) != set)
				element->SetClass(name, set);
		}

		void setText(Rml::Element* element, const std::string& text)
		{
			const std::string rml = encode(text);
			if (element != nullptr && element->GetInnerRML() != rml)
				element->SetInnerRML(rml);
		}

		void setChecked(Rml::Element& element, bool set)
		{
			if (element.HasAttribute("checked") == set)
				return;
			if (set)
				element.SetAttribute("checked", "");
			else
				element.RemoveAttribute("checked");
		}

		// The object of the project's list that has the id, or null.
		const Json* findIn(const Json& project, const char* list, const Json& id)
		{
			const auto objects = project.find(list);
			if (objects == project.end() || !objects->is_array())
				return nullptr;
			for (const Json& object : *objects)
				if (object.value("id", Json()) == id)
					return &object;
			return nullptr;
		}

		// The ancestor of the element that has the attribute, or null.
		const Rml::Element* withAttribute(const Rml::Element* element, const char* name)
		{
			for (; element != nullptr; element = element->GetParentNode())
				if (element->HasAttribute(name))
					return element;
			return nullptr;
		}

		double numberOf(const Json& json, const char* key, double fallback)
		{
			return json.contains(key) && json.at(key).is_number() ? json.at(key).get<double>() : fallback;
		}
	}

	ModulatorsPanel::ModulatorsPanel(EngineBinding& binding, const StringTable& strings, Rml::Element& element)
		: m_binding(binding), m_strings(strings),
		  m_changed(binding.on("modulators.changed", [this](const engine::Event&) { request(); })),
		  m_presetsChanged(binding.on("modulator.presetsChanged",
			  [this](const engine::Event&)
			  {
				  m_presets.clear(); // a save, load, remove or default change: read the types' lists again
				  requestPresets();
			  }))
	{
		element.SetInnerRML(R"(<div class="modulators"><div class="toolbar modulators-toolbar">)"
							R"(<button id="modulators-keep" type="toggle" action="keep" title=")" +
			encode(strings.text("modulators.keepTip")) + R"(">)" + encode(strings.text("modulators.keep")) +
			R"(</button>)"
			R"(<select id="modulators-track" action="track" title=")" +
			encode(strings.text("modulators.trackTip")) +
			R"("></select>)"
			R"(<button id="modulators-bypass-all" type="toggle" action="bypassAll" title=")" +
			encode(strings.text("modulators.bypassAllTip")) + R"(">)" + encode(strings.text("modulators.bypassAll")) +
			R"(</button>)"
			R"(<button id="modulators-remove-all" action="removeAll" title=")" +
			encode(strings.text("modulators.removeAllTip")) + R"(">)" + encode(strings.text("modulators.removeAll")) +
			R"(</button>)"
			R"(<div class="modulator-save-preset"><input id="modulator-preset-name" type="text" action="presetName" title=")" +
			encode(strings.text("modulators.presetNameTip")) + R"("/><button action="savePreset">)" +
			encode(strings.text("modulators.savePreset")) +
			R"(</button></div>)"
			R"(</div><div class="modulators-message"></div><div id="modulators-slots" class="modulators-slots"></div>)"
			R"(<menu id="modulator-functions-menu"></menu></div>)");
		m_root = element.GetObserverPtr();
		m_slots = element.QuerySelector("#modulators-slots")->GetObserverPtr();
		m_trackSelect = element.QuerySelector("#modulators-track")->GetObserverPtr();
		m_functions = element.QuerySelector("#modulator-functions-menu")->GetObserverPtr();
		m_steps = m_binding.stepOwner("modulators");
		for (const Rml::EventId id : {Rml::EventId::Click, Rml::EventId::Change})
			element.AddEventListener(id, this);
		requestTypes();
	}

	ModulatorsPanel::~ModulatorsPanel()
	{
		if (!m_root)
			return;
		for (const Rml::EventId id : {Rml::EventId::Click, Rml::EventId::Change})
			m_root->RemoveEventListener(id, this);
	}

	void ModulatorsPanel::send(const std::string& command, Json parameters)
	{
		m_binding.send(command, std::move(parameters),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (!result.ok())
					refused(result);
				else
					showMessage(std::string());
			});
	}

	void ModulatorsPanel::sendStepped(
		int gesture, const std::string& what, const char* description, const std::string& command, Json parameters)
	{
		const Json step = {{"command", command}, {"parameters", std::move(parameters)}};
		m_binding.sendStep(gesture, what, description, Json::array({step}),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (!result.ok())
					refused(result);
				else
					showMessage(std::string());
			});
	}

	void ModulatorsPanel::refused(const engine::Result& result)
	{
		logging::warning("a modulator command failed: {}", result.error);
		// What was refused stays off the screen: the message shows and the real state comes back.
		showMessage(result.error);
		request();
	}

	void ModulatorsPanel::showMessage(const std::string& text)
	{
		Rml::Element* message = m_root ? m_root->QuerySelector(".modulators-message") : nullptr;
		setText(message, text);
		setClass(message, "error", !text.empty());
		if (message != nullptr && !text.empty())
			message->SetAttribute("title", text);
	}

	void ModulatorsPanel::requestTypes()
	{
		m_binding.sendQuietly("modulator.types", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
				{
					m_types = result.value.at("types");
					request();
				}
			});
	}

	void ModulatorsPanel::requestPresets()
	{
		for (const Json& modulator : m_modulators)
		{
			const std::string type = modulator.at("type").get<std::string>();
			if (m_presets.find(type) != m_presets.end())
				continue;
			m_binding.sendQuietly("modulator.presets", {{"type", type}},
				[this, type, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok())
						m_presets[type] = result.value.at("presets");
				});
		}
	}

	void ModulatorsPanel::request()
	{
		if (m_track == 0)
		{
			m_modulators = Json::array();
			show(m_modulators);
			return;
		}
		m_binding.sendQuietly("modulator.list", {{"track", m_track}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					show(result.value.at("modulators"));
			});
	}

	void ModulatorsPanel::update(uint64_t track, const engine::Json& project, uint64_t loads, uint64_t /*read*/)
	{
		// As the sampler panel does: while the track and the project read are the same, nothing changed, also while
		// the panel is hidden.
		if (track == m_followed && loads == m_loads)
			return;
		m_followed = track;
		m_loads = loads;
		m_project = &project;
		m_maxVolume = project.value("maxVolume", 12.0);
		fillTracks(project);
		if (!m_keep && track != 0 && track != m_track)
		{
			m_track = track;
			m_destinationsKey.clear();
			request();
		}
		// The destinations are read only when the track or its plugins change, as the insert rack does with its key
		// of slots and plugins: parameter.list asks a plugin for the text of every parameter.
		fillDestinations(project);
	}

	void ModulatorsPanel::fillTracks(const engine::Json& project)
	{
		m_trackOptions.clear();
		m_trackChannels.clear();
		// The lists are read by reference: project.value would copy them, plugin states included.
		const auto tracks = project.find("tracks");
		const auto channels = project.find("channels");
		if (tracks != project.end() && tracks->is_array() && channels != project.end() && channels->is_array())
			for (const Json& track : *tracks)
			{
				const uint64_t channelId = track.value("channel", uint64_t{0});
				bool audio = false;
				for (const Json& channel : *channels)
					if (channel.value("id", uint64_t{0}) == channelId &&
						channel.value("format", std::string()) != "none")
						audio = true;
				// Only tracks with an audio channel have modulators (p. 1069).
				if (audio)
				{
					const uint64_t id = track.at("id").get<uint64_t>();
					m_trackOptions.emplace_back(id, track.value("name", std::string()));
					m_trackChannels[id] = channelId;
				}
			}
		if (Rml::Element* select = m_trackSelect.get())
		{
			widgets::Options options;
			for (const auto& [id, name] : m_trackOptions)
				options.emplace_back(std::to_string(id), name);
			widgets::fill(*select, options, std::to_string(m_track));
		}
	}

	void ModulatorsPanel::fillDestinations(const engine::Json& project)
	{
		const auto found = m_trackChannels.find(m_track);
		if (m_track == 0 || found == m_trackChannels.end())
			return;
		const uint64_t channel = found->second;
		// The key of the channel's slots and their plugins: another plugin reports other parameters, so the list is
		// read again then, and only then.
		std::string key = std::to_string(channel);
		if (const Json* one = findIn(project, "channels", Json(channel)); one != nullptr)
			for (const Json& slotId : one->value("slots", Json::array()))
				if (const Json* slot = findIn(project, "slots", slotId); slot != nullptr)
					key += ";" + slot->at("id").dump() + ":" + slot->at("plugin").get<std::string>();
		if (key == m_destinationsKey)
			return;
		m_destinationsKey = key;
		m_binding.sendQuietly("parameter.list", {{"channel", channel}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& parameters)
			{
				if (alive.expired() || !parameters.ok())
					return;
				// Offer only what the engine takes as a destination: the strip's switches, slopes and band types,
				// the mute and the send and routing switches aren't modulated (modulator.connect).
				m_destinations = Json::array();
				for (const Json& parameter : parameters.value.at("parameters"))
				{
					const std::string type = parameter.at("target").value("type", std::string());
					const bool keep = type == "volume" || type == "pan" || type == "panLeft" || type == "panRight" ||
						type == "sendLevel" || type == "instrument" || type == "plugin" ||
						(type == "strip" && !parameter.value("stepped", false));
					if (keep)
						m_destinations.push_back(parameter);
				}
				request();
			});
	}

	const Json* ModulatorsPanel::typeOf(const std::string& id) const
	{
		for (const Json& type : m_types)
			if (type.at("id") == id)
				return &type;
		return nullptr;
	}

	std::vector<std::pair<uint64_t, std::string>> ModulatorsPanel::sideChainSources() const
	{
		// The side-chain input comes from another track's channel (pp. 1075-1076): not the shown track's own.
		std::vector<std::pair<uint64_t, std::string>> sources;
		const auto own = m_trackChannels.find(m_track);
		for (const auto& [id, name] : m_trackOptions)
		{
			const auto channel = m_trackChannels.find(id);
			if (channel != m_trackChannels.end() && (own == m_trackChannels.end() || channel->second != own->second))
				sources.emplace_back(channel->second, name);
		}
		return sources;
	}

	uint64_t ModulatorsPanel::idOf(const Rml::Element& element)
	{
		const Rml::Element* with = withAttribute(&element, "data-id");
		return with == nullptr ? 0 : with->GetAttribute<uint64_t>("data-id", 0);
	}

	std::string ModulatorsPanel::targetText(const Json& target) const
	{
		if (target.value("type", std::string()) == "modulator")
			return m_strings.text("modulators.modulatorTarget", {{"name", target.value("parameter", std::string())}});
		for (const Json& parameter : m_destinations)
			if (parameter.at("target") == target)
				return parameter.value("name", target.dump());
		// A destination that isn't in the list any more, as after its effect went: not raw JSON.
		return m_strings.text("modulators.goneTarget", {{"type", target.value("type", std::string())}});
	}

	std::string ModulatorsPanel::parameterRml(const Json& modulator, const Json& parameter)
	{
		const std::string key = parameter.at("key").get<std::string>();
		const std::string name = encode(parameter.at("name").get<std::string>());
		const double value = modulator.at("parameters").value(key, parameter.at("default").get<double>());
		const Json& options = parameter.at("options");
		std::string control;
		if (!options.empty())
		{
			control = R"(<select action="parameter" data-key=")" + key + R"(" title=")" + name + R"("></select>)";
		}
		else
		{
			std::ostringstream field;
			field << R"(<valuefield action="parameter" data-key=")" << key << R"(" min=")"
				  << parameter.at("minimum").get<double>() << R"(" max=")" << parameter.at("maximum").get<double>();
			// A stepped parameter steps by 1; without the attribute the field takes a hundredth of the range, so
			// the wheel and the arrow keys change it too.
			if (parameter.value("stepped", false))
				field << R"(" step="1")";
			field << R"(" decimals="2" value=")" << value << R"(" title=")" << name << R"(" unit=")"
				  << encode(parameter.value("unit", std::string())) << R"("/>)";
			control = field.str();
		}
		return std::string(R"(<div class="modulator-parameter"><span class="parameter-name">)") + name + R"(</span>)" +
			control + R"(</div>)";
	}

	std::string ModulatorsPanel::sideChainRml(const Json& modulator) const
	{
		const Json& sideChain = modulator.at("sideChain");
		const bool on = !sideChain.empty();
		std::string sources;
		for (const auto& [channel, name] : sideChainSources())
		{
			sources += R"(<option value=")";
			sources += std::to_string(channel);
			sources += R"(">)";
			sources += encode(name);
			sources += R"(</option>)";
		}
		// Every source shows as its own row (a modulator can have eight, pp. 1075-1076), with its source, level and
		// pre-fader and one to remove it; one more adds a source.
		std::string rows;
		const std::string levelMax = std::to_string(std::min(12.0, m_maxVolume));
		for (size_t i = 0; i < sideChain.size() && i < 8; ++i)
		{
			const Json& source = sideChain.at(i);
			rows += R"(<div class="sidechain-source" data-index=")";
			rows += std::to_string(i);
			rows += R"(">)<select action="sidechainSource" title=")";
			rows += encode(m_strings.text("modulators.sidechainSourceTip"));
			rows += R"(">)";
			rows += sources;
			rows += R"(</select>)";
			rows += R"(<valuefield action="sidechainLevel" min="-144" max=")";
			rows += levelMax;
			rows += R"(" step="0.5" decimals="1" value=")";
			rows += std::to_string(numberOf(source, "level", 0.0));
			rows += R"(" unit="dB" title=")";
			rows += encode(m_strings.text("modulators.sidechainLevelTip"));
			rows += R"("/><button type="toggle" action="sidechainPre" title=")";
			rows += encode(m_strings.text("modulators.sidechainPreTip"));
			rows += R"(")";
			rows += source.value("preFader", false) ? R"( checked="")" : "";
			rows += R"(>)";
			rows += encode(m_strings.text("modulators.sidechainPre"));
			rows += R"(</button>)";
			rows += R"(<button action="sidechainRemove" title=")";
			rows += encode(m_strings.text("modulators.sidechainRemoveTip"));
			rows += R"(">)";
			rows += encode(m_strings.text("modulators.sidechainRemove"));
			rows += R"(</button></div>)";
		}
		if (sideChain.size() < 8)
		{
			rows += R"(<button action="sidechainAdd" title=")";
			rows += encode(m_strings.text("modulators.sidechainAddTip"));
			rows += R"(">)";
			rows += encode(m_strings.text("modulators.sidechainAdd"));
			rows += R"(</button>)";
		}
		return std::string(
				   R"(<div class="modulator-sidechain"><button type="toggle" action="sidechain" class="sidechain-toggle")") +
			(on ? R"( checked="")" : "") + R"( title=")" + encode(m_strings.text("modulators.sidechainTip")) + R"(">)" +
			encode(m_strings.text("modulators.sidechain")) + R"(</button>)" + rows + R"(</div>)";
	}

	std::string ModulatorsPanel::connectionsRml(const Json& modulator) const
	{
		std::string rml = R"(<div class="modulator-connections">)";
		for (const Json& connection : modulator.at("connections"))
		{
			rml += R"(<div class="modulator-connection" data-connection=")" +
				std::to_string(connection.at("id").get<uint64_t>()) + R"("><span class="connection-target">)" +
				encode(targetText(connection.at("target"))) +
				R"(</span>)"
				R"(<valuefield action="depth" min="-1" max="1" step="0.01" decimals="2" value=")" +
				std::to_string(connection.at("depth").get<double>()) + R"(" title=")" +
				encode(m_strings.text("modulators.depthTip")) +
				R"("/>)"
				R"(<button type="toggle" action="polarity" title=")" +
				encode(m_strings.text("modulators.polarityTip")) + R"(")" +
				(connection.at("bipolar").get<bool>() ? R"( checked="")" : "") + R"(>)" +
				encode(m_strings.text("modulators.polarity")) +
				R"(</button>)"
				R"(<button type="toggle" action="connectionBypass" title=")" +
				encode(m_strings.text("modulators.connectionBypassTip")) + R"(")" +
				(connection.at("bypass").get<bool>() ? R"( checked="")" : "") + R"(>)" +
				encode(m_strings.text("modulators.connectionBypass")) +
				R"(</button>)"
				R"(<button action="removeConnection" title=")" +
				encode(m_strings.text("modulators.removeConnectionTip")) + R"(">)" +
				encode(m_strings.text("modulators.removeConnection")) + R"(</button></div>)";
		}
		std::string destinations;
		for (size_t i = 0; i < m_destinations.size(); ++i)
			destinations += R"(<option value=")" + std::to_string(i) + R"(">)" +
				encode(m_destinations.at(i).value("name", std::string())) + R"(</option>)";
		rml += R"(<div class="modulator-add-connection"><select action="destination" title=")" +
			encode(m_strings.text("modulators.destinationTip")) + R"(">)" + destinations +
			R"(</select>)"
			R"(<button action="addConnection" title=")" +
			encode(m_strings.text("modulators.addConnectionTip")) + R"(">)" +
			encode(m_strings.text("modulators.addConnection")) + R"(</button></div></div>)";
		return rml;
	}

	std::string ModulatorsPanel::slotRml(size_t slot, const Json& modulator, bool showTypes) const
	{
		std::string rml = R"(<div class="modulator-slot" data-slot=")" + std::to_string(slot) + R"(">)";
		if (modulator.is_null())
		{
			// The first empty slot shows the modulator types as tiles to add one from (p. 1070).
			if (showTypes)
			{
				rml += R"(<div class="modulator-empty">)";
				for (const Json& type : m_types)
					rml += R"(<button class="modulator-tile" action="add" data-type=")" +
						type.at("id").get<std::string>() + R"(" title=")" +
						encode(type.at("description").get<std::string>()) + R"(">)" +
						encode(type.at("name").get<std::string>()) + R"(</button>)";
				rml += R"(</div>)";
			}
		}
		else
		{
			const std::string type = modulator.at("type").get<std::string>();
			const Json* info = typeOf(type);
			rml += R"(<div class="modulator" data-id=")" + std::to_string(modulator.at("id").get<uint64_t>()) +
				R"(" data-slot=")" + std::to_string(slot) +
				R"("><div class="modulator-header">)"
				R"(<button class="modulator-bypass" type="toggle" action="bypass" title=")" +
				encode(m_strings.text("modulators.bypassTip")) + R"(")" +
				(modulator.at("bypass").get<bool>() ? R"( checked="")" : "") +
				R"(/>)"
				R"(<input class="modulator-name" type="text" action="rename" value=")" +
				encode(modulator.at("name").get<std::string>()) + R"(" title=")" +
				encode(m_strings.text("modulators.renameTip")) + R"("/>"
				R"(<button class="modulator-functions" action="functions" title=")" +
				encode(m_strings.text("modulators.functionsTip")) + R"(">)" +
				encode(m_strings.text("modulators.functions")) +
				R"(</button></div>)"
				R"(<div class="modulator-parameters">)";
			if (info != nullptr)
				for (const Json& parameter : info->at("parameters"))
					rml += parameterRml(modulator, parameter);
			rml += R"(</div>)";
			if (type == "envelopeFollower" || type == "sampleHold")
				rml += sideChainRml(modulator);
			rml += connectionsRml(modulator);
			rml += R"(</div>)";
		}
		return rml + R"(</div>)";
	}

	bool ModulatorsPanel::fieldFocused() const
	{
		// While the user types in a field of a modulator, what comes back doesn't take the field away. A button with
		// the focus, as after a tile added a modulator, doesn't hold the slots back.
		if (!m_slots)
			return false;
		if (Rml::Context* context = m_slots->GetContext())
			if (const Rml::Element* focus = context->GetFocusElement(); focus != nullptr)
				for (const Rml::Element* parent = focus; parent != nullptr; parent = parent->GetParentNode())
					if (parent == m_slots.get())
					{
						const Rml::String tag = focus->GetTagName();
						return tag == "input" || tag == "valuefield" || tag == "select";
					}
		return false;
	}

	// What the slots contain: each modulator's id with its connections' and side-chain sources' ids.
	std::string ModulatorsPanel::slotsKey(const Json& modulators)
	{
		std::string key;
		for (const Json& modulator : modulators)
		{
			key += std::to_string(modulator.at("id").get<uint64_t>()) + ":";
			for (const Json& connection : modulator.at("connections"))
				key += std::to_string(connection.at("id").get<uint64_t>()) + ",";
			key += ";";
			for (const Json& source : modulator.at("sideChain"))
				key += std::to_string(source.at("channel").get<uint64_t>()) + ",";
			key += "|";
		}
		return key;
	}
	void ModulatorsPanel::show(const Json& modulators)
	{
		if (!m_slots)
			return;
		m_modulators = modulators;
		requestPresets();
		// What side-chaining is off remembers, so that switching it on again doesn't lose the sources and their levels.
		for (const Json& modulator : modulators)
			if (!modulator.at("sideChain").empty())
				m_sideChain[modulator.at("id").get<uint64_t>()] = modulator.at("sideChain");
		// What the slots contain: their modulators with their connections and side-chain sources. While a field has
		// the focus the values go in place, so that the field keeps it, but a change of what they contain, as an undo
		// that removes a modulator, a connection or a source, builds them anew.
		const std::string key = slotsKey(modulators);
		if (fieldFocused() && key == m_slotsKey)
		{
			updateValues(modulators);
			fillSelects(modulators);
		}
		else
		{
			m_slotsKey = key;
			std::string rml;
			size_t firstEmpty = 8;
			for (size_t slot = 0; slot < 8; ++slot)
			{
				const Json& modulator = slot < modulators.size() ? modulators.at(slot) : Json();
				if (modulator.is_null() && firstEmpty == 8)
					firstEmpty = slot;
				rml += slotRml(slot, modulator, slot == firstEmpty);
			}
			if (m_slots->GetInnerRML() != rml)
				m_slots->SetInnerRML(rml);
			fillSelects(modulators);
		}
		updateToolbar(modulators);
	}

	void ModulatorsPanel::fillSelects(const Json& modulators)
	{
		if (!m_slots)
			return;
		// Fill the selects the RML above left empty: a parameter that is a choice, a connection's destination, and each
		// side-chain source.
		for (const Json& modulator : modulators)
		{
			const std::string type = modulator.at("type").get<std::string>();
			const Json* info = typeOf(type);
			if (info == nullptr)
				continue;
			Rml::ElementList fields;
			m_slots->QuerySelectorAll(
				fields, "div.modulator[data-id=\"" + std::to_string(modulator.at("id").get<uint64_t>()) + "\"] select");
			for (Rml::Element* select : fields)
			{
				const auto action = select->GetAttribute<Rml::String>("action", "");
				if (action == "parameter")
				{
					const auto key = select->GetAttribute<Rml::String>("data-key", "");
					for (const Json& parameter : info->at("parameters"))
						if (parameter.at("key") == key)
						{
							widgets::Options choices;
							size_t option = 0;
							for (const Json& name : parameter.at("options"))
								choices.emplace_back(std::to_string(option++), name.get<std::string>());
							const double value =
								modulator.at("parameters").value(key, parameter.at("default").get<double>());
							widgets::fill(*select, choices, std::to_string(static_cast<int>(value)));
						}
				}
				else if (action == "destination")
				{
					widgets::Options choices;
					for (size_t i = 0; i < m_destinations.size(); ++i)
						choices.emplace_back(std::to_string(i), m_destinations.at(i).value("name", std::string()));
					if (!choices.empty())
						widgets::fill(*select, choices, "0");
				}
				else if (action == "sidechainSource")
				{
					const Rml::Element* row = withAttribute(select, "data-index");
					const size_t index = row == nullptr ? 0 : row->GetAttribute<size_t>("data-index", 0);
					widgets::Options sources;
					for (const auto& [channel, name] : sideChainSources())
						sources.emplace_back(std::to_string(channel), name);
					const Json& sideChain = modulator.at("sideChain");
					std::string shown;
					if (index < sideChain.size())
						shown = std::to_string(sideChain.at(index).at("channel").get<uint64_t>());
					else if (!sources.empty())
						shown = sources.front().first;
					else
						shown = "0";
					widgets::fill(*select, sources, shown);
				}
			}
		}
	}

	void ModulatorsPanel::updateValues(const Json& modulators)
	{
		// The values of the fields there now, in place: the name, the bypass, the parameters, the side-chain rows and
		// the connections' depth, polarity and bypass.
		if (!m_slots)
			return;
		Rml::ElementList controls;
		m_slots->QuerySelectorAll(
			controls, "div.modulator input, div.modulator valuefield, div.modulator select, div.modulator button");
		for (Rml::Element* control : controls)
		{
			const Rml::Element* box = withAttribute(control, "data-id");
			if (box == nullptr)
				continue;
			const auto id = box->GetAttribute<uint64_t>("data-id", 0);
			const Json* modulator = nullptr;
			for (const Json& each : modulators)
				if (each.at("id").get<uint64_t>() == id)
					modulator = &each;
			if (modulator == nullptr)
				continue;
			const auto action = control->GetAttribute<Rml::String>("action", "");
			if (action == "rename")
			{
				control->SetAttribute("value", modulator->at("name").get<std::string>());
			}
			else if (action == "bypass")
			{
				setChecked(*control, modulator->at("bypass").get<bool>());
			}
			else if (action == "parameter")
			{
				const auto key = control->GetAttribute<Rml::String>("data-key", "");
				const Json* info = typeOf(modulator->at("type").get<std::string>());
				double value = modulator->at("parameters").value(key, 0.0);
				if (info != nullptr)
					for (const Json& parameter : info->at("parameters"))
						if (parameter.at("key") == key)
							value = modulator->at("parameters").value(key, parameter.at("default").get<double>());
				if (control->GetTagName() == "select")
					control->SetAttribute("value", std::to_string(static_cast<int>(value)));
				else
					control->SetAttribute("value", value);
			}
			else if (const Rml::Element* row = withAttribute(control, "data-connection"))
			{
				const auto connection = row->GetAttribute<uint64_t>("data-connection", 0);
				for (const Json& each : modulator->at("connections"))
					if (each.at("id").get<uint64_t>() == connection)
					{
						if (action == "depth")
							control->SetAttribute("value", each.at("depth").get<double>());
						else if (action == "polarity")
							setChecked(*control, each.at("bipolar").get<bool>());
						else if (action == "connectionBypass")
							setChecked(*control, each.at("bypass").get<bool>());
					}
			}
			else if (action == "sidechain")
			{
				setChecked(*control, !modulator->at("sideChain").empty());
			}
			else if (action == "sidechainSource" || action == "sidechainLevel" || action == "sidechainPre")
			{
				const Rml::Element* sideRow = withAttribute(control, "data-index");
				const size_t index = sideRow == nullptr ? 0 : sideRow->GetAttribute<size_t>("data-index", 0);
				const Json& sideChain = modulator->at("sideChain");
				if (index >= sideChain.size())
					continue;
				const Json& source = sideChain.at(index);
				if (action == "sidechainSource")
					control->SetAttribute("value", std::to_string(source.at("channel").get<uint64_t>()));
				else if (action == "sidechainLevel")
					control->SetAttribute("value", source.value("level", 0.0));
				else
					setChecked(*control, source.value("preFader", false));
			}
		}
	}

	void ModulatorsPanel::updateToolbar(const Json& modulators)
	{
		// The toolbar's Bypass All Modulators of Track follows the modulators (p. 1065).
		if (Rml::Element* bypassAll = m_root ? m_root->QuerySelector("#modulators-bypass-all") : nullptr)
		{
			bool all = !modulators.empty();
			for (const Json& modulator : modulators)
				all = all && modulator.at("bypass").get<bool>();
			setChecked(*bypassAll, all);
		}
	}

	const Json* ModulatorsPanel::modulatorById(uint64_t id) const
	{
		for (const Json& modulator : m_modulators)
			if (modulator.at("id").get<uint64_t>() == id)
				return &modulator;
		return nullptr;
	}

	void ModulatorsPanel::ProcessEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		const Rml::Element* actor = withAttribute(target, "action");
		if (actor == nullptr)
			return;
		if (event == Rml::EventId::Click)
		{
			const auto name = actor->GetAttribute<Rml::String>("action", "");
			if (name == "functions")
			{
				// The Functions menu of the modulator whose button this is (p. 1065): its presets are the ones read
				// for its type.
				m_menuFor = idOf(*actor);
				const Json* modulator = nullptr;
				for (const Json& each : m_modulators)
					if (each.at("id").get<uint64_t>() == m_menuFor)
						modulator = &each;
				std::string rml;
				const auto item = [&](const char* action, const char* textId, const char* tipId)
				{
					rml += std::string(R"(<menuitem action=")") + action + R"(" title=")" +
						encode(m_strings.text(tipId)) + R"(">)" + encode(m_strings.text(textId)) + R"(</menuitem>)";
				};
				item("remove", "modulators.remove", "modulators.removeTip");
				item("duplicate", "modulators.duplicate", "modulators.duplicateTip");
				rml += R"(<menuseparator/>)";
				item("savePreset", "modulators.savePreset", "modulators.savePresetTip");
				item("saveDefaultPreset", "modulators.saveDefaultPreset", "modulators.saveDefaultPresetTip");
				item("resetDefaultPreset", "modulators.resetDefaultPreset", "modulators.resetDefaultPresetTip");
				item("removeDefaultPreset", "modulators.removeDefaultPreset", "modulators.removeDefaultPresetTip");
				if (modulator != nullptr)
				{
					const auto found = m_presets.find(modulator->at("type").get<std::string>());
					if (found != m_presets.end() && !found->second.empty())
					{
						rml += R"(<menuseparator/>)";
						for (const Json& preset : found->second)
							rml += std::string(R"(<menuitem action="loadPreset" data-name=")") +
								encode(preset.at("name").get<std::string>()) + R"(">)" +
								encode(preset.at("name").get<std::string>()) + R"(</menuitem>)";
					}
				}
				if (m_functions)
				{
					m_functions->SetInnerRML(rml);
					auto* anchor = const_cast<Rml::Element*>(actor);
					openMenu(*m_functions.get(),
						{anchor->GetAbsoluteLeft(), anchor->GetAbsoluteTop() + anchor->GetOffsetHeight()});
				}
				return;
			}
			action(*const_cast<Rml::Element*>(actor), event);
		}
		else if (event == Rml::EventId::Change)
		{
			change(*const_cast<Rml::Element*>(actor), event);
		}
	}

	void ModulatorsPanel::action(Rml::Element& target, const Rml::Event& event)
	{
		const auto name = target.GetAttribute<Rml::String>("action", "");
		const uint64_t modulator = idOf(target);
		if (name == "keep")
		{
			m_keep = !target.HasAttribute("checked");
			if (m_keep)
				m_track = m_followed != 0 ? m_followed : m_track;
			else if (m_followed != 0)
				m_track = m_followed;
			if (m_keep)
				target.SetAttribute("checked", "");
			else
				target.RemoveAttribute("checked");
			request();
			m_destinationsKey.clear();
			if (m_project != nullptr)
				fillDestinations(*m_project);
		}
		else if (name == "track")
		{
			const uint64_t chosen = std::strtoull(event.GetParameter<Rml::String>("value", "0").c_str(), nullptr, 10);
			// A fill of the list with the shown track sends the same change: not a choice.
			if (chosen != 0 && chosen != m_track)
			{
				m_track = chosen;
				m_keep = true; // choosing a track pins it
				if (Rml::Element* keep = m_root->QuerySelector("#modulators-keep"))
					keep->SetAttribute("checked", "");
				request();
				m_destinationsKey.clear();
				if (m_project != nullptr)
					fillDestinations(*m_project);
			}
		}
		else if (name == "bypassAll")
		{
			bool all = !m_modulators.empty();
			for (const Json& each : m_modulators)
				all = all && each.at("bypass").get<bool>();
			// One undo step for all of them (p. 1065).
			Json commands = Json::array();
			for (const Json& each : m_modulators)
				commands.push_back(
					{{"command", "modulator.set"}, {"parameters", {{"modulator", each.at("id")}, {"bypass", !all}}}});
			send("history.transaction",
				{{"description", "Bypass All Modulators of Track"}, {"commands", std::move(commands)}});
		}
		else if (name == "removeAll")
		{
			send("modulator.remove", {{"track", m_track}});
		}
		else if (name == "add")
		{
			const Rml::Element* slot = withAttribute(&target, "data-slot");
			const int64_t index = slot == nullptr ? 8 : slot->GetAttribute<int>("data-slot", 8);
			send("modulator.add",
				{{"track", m_track}, {"type", target.GetAttribute<Rml::String>("data-type", "")}, {"index", index}});
		}
		else if (name == "bypass")
		{
			send("modulator.set", {{"modulator", modulator}, {"bypass", !target.HasAttribute("checked")}});
		}
		else if (name == "rename")
		{
			if (event.GetParameter<bool>("linebreak", false))
			{
				const auto text = target.GetAttribute<Rml::String>("value", "");
				if (!text.empty())
				{
					send("modulator.set", {{"modulator", modulator}, {"name", text}});
				}
			}
		}
		else if (name == "remove")
		{
			send("modulator.remove", {{"modulator", m_menuFor}});
		}
		else if (name == "duplicate")
		{
			send("modulator.add", {{"copy", m_menuFor}});
		}
		else if (name == "loadPreset")
		{
			send("modulator.loadPreset",
				{{"modulator", m_menuFor}, {"name", target.GetAttribute<Rml::String>("data-name", "")}});
		}
		else if (name == "savePreset" || name == "saveDefaultPreset")
		{
			// The name field in the toolbar, for the modulator whose menu this is (p. 1066).
			m_menuFor = modulator != 0 ? modulator : m_menuFor;
			m_presetDefault = name == "saveDefaultPreset";
			if (Rml::Element* field = m_root->QuerySelector("#modulator-preset-name"))
			{
				field->SetAttribute("value", "");
				field->Focus();
			}
			if (Rml::Element* box = m_root->QuerySelector(".modulator-save-preset"))
			{
				setClass(box, "shown", true);
			}
		}
		else if (name == "resetDefaultPreset" || name == "removeDefaultPreset")
		{
			for (const Json& each : m_modulators)
				if (each.at("id").get<uint64_t>() == m_menuFor)
				{
					const auto type = each.at("type").get<std::string>();
					if (name == "removeDefaultPreset")
					{
						send("modulator.clearDefaultPreset", {{"type", type}});
					}
					else if (const auto found = m_presets.find(type); found != m_presets.end())
					{
						for (const Json& preset : found->second)
						{
							if (preset.at("default").get<bool>())
							{
								send("modulator.loadPreset", {{"modulator", m_menuFor}, {"name", preset.at("name")}});
							}
						}
					}
				}
		}
		else if (name == "sidechainAdd" || name == "sidechainRemove")
		{
			// A button's click: the pane's change builds the whole list of sources from it.
			change(target, event);
		}
		else if (name == "removeConnection")
		{
			const Rml::Element* row = withAttribute(&target, "data-connection");
			if (row != nullptr)
				send("modulator.disconnect", {{"connection", row->GetAttribute<uint64_t>("data-connection", 0)}});
		}
		else if (name == "addConnection")
		{
			const Rml::Element* box = withAttribute(&target, "data-id");
			if (box == nullptr)
			{
				return;
			}
			const auto id = box->GetAttribute<uint64_t>("data-id", 0);
			const Rml::Element* select = m_slots->QuerySelector(
				R"(div.modulator[data-id=")" + std::to_string(id) + R"("] select[action="destination"])");
			const auto destination = select == nullptr
				? 0
				: std::strtoull(select->GetAttribute<Rml::String>("value", "0").c_str(), nullptr, 10);
			if (select != nullptr && destination < m_destinations.size())
				send("modulator.connect",
					{{"modulator", id}, {"target", m_destinations.at(destination).at("target")}, {"depth", 1.0}});
		}
		else if (name == "polarity" || name == "connectionBypass")
		{
			const Rml::Element* row = withAttribute(&target, "data-connection");
			if (row != nullptr)
				send("modulator.setConnection",
					{{"connection", row->GetAttribute<uint64_t>("data-connection", 0)},
						{name == "polarity" ? "bipolar" : "bypass", !target.HasAttribute("checked")}});
		}
	}

	void ModulatorsPanel::change(Rml::Element& target, const Rml::Event& event)
	{
		const auto name = target.GetAttribute<Rml::String>("action", "");
		const uint64_t modulator = idOf(target);
		const int gesture = event.GetParameter<int>("gesture", 0);
		if (name == "parameter")
		{
			const auto key = target.GetAttribute<Rml::String>("data-key", "");
			if (modulator != 0 && !key.empty())
			{
				double value = 0.0;
				if (target.GetTagName() == "select")
				{
					// A fill of the list's options sends a change whose value isn't a number: not a choice.
					const auto text = event.GetParameter<Rml::String>("value", "");
					const char* begin = text.c_str();
					char* end = nullptr;
					const double parsed = std::strtod(begin, &end);
					if (end == begin || *end != '\0')
					{
						return;
					}
					value = parsed;
				}
				else
				{
					value = event.GetParameter<double>("value", 0.0);
				}
				for (const Json& each : m_modulators)
					if (each.at("id").get<uint64_t>() == modulator && each.at("parameters").value(key, value) == value)
						return; // the fill of the list echoing the shown value, not a change
				// A drag, wheel turns or held arrow keys are one undo step (the change's gesture), as in the insert
				// rack.
				sendStepped(gesture, m_steps + "modulator " + std::to_string(modulator) + " parameter " + key,
					"Change Modulator Parameter", "modulator.set",
					{{"modulator", modulator}, {"parameters", {{key, value}}}});
			}
		}
		else if (name == "depth")
		{
			const Rml::Element* row = withAttribute(&target, "data-connection");
			if (row != nullptr)
			{
				const auto connection = row->GetAttribute<uint64_t>("data-connection", 0);
				const auto value = event.GetParameter<double>("value", 0.0);
				for (const Json& each : m_modulators)
					for (const Json& one : each.at("connections"))
						if (one.at("id").get<uint64_t>() == connection && one.at("depth") == value)
							return; // the fill of the field echoing the shown value, not a change
				sendStepped(gesture, m_steps + "connection " + std::to_string(connection) + " depth",
					"Change Modulation Depth", "modulator.setConnection",
					{{"connection", connection}, {"depth", value}});
			}
		}
		else if (name == "presetName")
		{
			if (event.GetParameter<bool>("linebreak", false))
			{
				const auto preset = target.GetAttribute<Rml::String>("value", "");
				if (!preset.empty() && m_menuFor != 0)
				{
					send("modulator.savePreset",
						{{"modulator", m_menuFor}, {"name", preset}, {"default", m_presetDefault}});
				}
				if (Rml::Element* box = m_root->QuerySelector(".modulator-save-preset"))
				{
					setClass(box, "shown", false);
				}
			}
		}
		else if (name == "sidechain" || name == "sidechainSource" || name == "sidechainLevel" ||
			name == "sidechainPre" || name == "sidechainRemove" || name == "sidechainAdd")
		{
			// The side-chain pane's change goes in one modulator.set with every source (pp. 1075-1076): a modulator can
			// have eight, and the pane shows them all, each as its own row.
			const uint64_t id = idOf(target);
			const Json* shown = modulatorById(id);
			if (id == 0 || shown == nullptr)
			{
				return;
			}
			Json sideChain = shown->at("sideChain");
			if (name == "sidechain")
			{
				// A toggle button's change carries its new state; off clears the sources, which stay remembered, so
				// that on doesn't lose them and their levels; on starts from them, else from the first source track.
				if (!event.GetParameter<bool>("value", false))
				{
					if (!sideChain.empty())
						m_sideChain[id] = sideChain;
					sideChain = Json::array();
				}
				else if (sideChain.empty())
				{
					const auto remembered = m_sideChain.find(id);
					if (remembered != m_sideChain.end() && !remembered->second.empty())
					{
						sideChain = remembered->second;
					}
					else
					{
						const auto sources = sideChainSources();
						if (sources.empty())
							return;
						sideChain = Json::array(
							{Json{{"channel", sources.front().first}, {"level", 0.0}, {"preFader", false}}});
					}
				}
			}
			else
			{
				if (sideChain.empty())
				{
					return; // a fill of the pane while the side-chain input is off, not a change
				}
				const Rml::Element* row = withAttribute(&target, "data-index");
				const size_t index = row == nullptr ? 0 : row->GetAttribute<size_t>("data-index", 0);
				if (name == "sidechainRemove")
				{
					if (index < sideChain.size())
						sideChain.erase(sideChain.begin() + static_cast<ptrdiff_t>(index));
				}
				else if (name == "sidechainAdd")
				{
					if (sideChain.size() >= 8)
						return;
					const auto sources = sideChainSources();
					if (sources.empty())
						return;
					sideChain.push_back(Json{{"channel", sources.front().first}, {"level", 0.0}, {"preFader", false}});
				}
				else
				{
					if (index >= sideChain.size())
						return;
					Json& source = sideChain.at(index);
					if (name == "sidechainSource")
						source["channel"] =
							std::strtoull(event.GetParameter<Rml::String>("value", "0").c_str(), nullptr, 10);
					else if (name == "sidechainLevel")
						source["level"] = event.GetParameter<double>("value", 0.0);
					else if (name == "sidechainPre")
						source["preFader"] = event.GetParameter<bool>("value", false);
				}
			}
			if (sideChain == shown->at("sideChain"))
			{
				return; // the fill of the list echoing the shown routing, not a change
			}
			// The next change builds on this one, also when it comes before the engine's answer to this one.
			for (Json& each : m_modulators)
				if (each.at("id").get<uint64_t>() == id)
					each["sideChain"] = sideChain;
			const std::string what = m_steps + "modulator " + std::to_string(id) + " sideChain " + name;
			sendStepped(gesture, what, "Change Side-Chain Input", "modulator.set",
				{{"modulator", id}, {"sideChain", std::move(sideChain)}});
		}
		else if (name == "track" || name == "rename")
		{
			action(target, event);
		}
	}

}
