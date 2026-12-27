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
			R"(</div><div id="modulators-slots" class="modulators-slots"></div>)"
			R"(<menu id="modulator-functions-menu"></menu></div>)");
		m_root = element.GetObserverPtr();
		m_slots = element.QuerySelector("#modulators-slots")->GetObserverPtr();
		m_trackSelect = element.QuerySelector("#modulators-track")->GetObserverPtr();
		m_functions = element.QuerySelector("#modulator-functions-menu")->GetObserverPtr();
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
			[alive = std::weak_ptr<bool>(m_alive), command](const engine::Result& result)
			{
				if (!alive.expired() && !result.ok())
					logging::warning("{} failed: {}", command, result.error);
			});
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

	void ModulatorsPanel::update(uint64_t track, const engine::Json& project, uint64_t /*loads*/, uint64_t /*read*/)
	{
		m_followed = track;
		fillTracks(project);
		if (!m_keep && track != 0 && track != m_track)
		{
			m_track = track;
			request();
			fillDestinations();
		}
	}

	void ModulatorsPanel::fillTracks(const engine::Json& project)
	{
		m_trackOptions.clear();
		m_trackChannels.clear();
		const Json& tracks = project.value("tracks", Json::array());
		const Json& channels = project.value("channels", Json::array());
		for (const Json& track : tracks)
		{
			const uint64_t channelId = track.value("channel", uint64_t{0});
			bool audio = false;
			for (const Json& channel : channels)
				if (channel.value("id", uint64_t{0}) == channelId && channel.value("format", std::string()) != "none")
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

	void ModulatorsPanel::fillDestinations()
	{
		const auto found = m_trackChannels.find(m_track);
		if (m_track == 0 || found == m_trackChannels.end())
			return;
		const uint64_t channel = found->second;
		m_binding.sendQuietly("parameter.list", {{"channel", channel}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& parameters)
			{
				if (alive.expired() || !parameters.ok())
					return;
				m_destinations = parameters.value.at("parameters");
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
		return target.dump();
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
				  << parameter.at("minimum").get<double>() << R"(" max=")" << parameter.at("maximum").get<double>()
				  << R"(" step=")" << (parameter.value("stepped", false) ? 1.0 : 0.0) << R"(" decimals="2" value=")"
				  << value << R"(" title=")" << name << R"(" unit=")" << encode(parameter.value("unit", std::string()))
				  << R"("/>)";
			control = field.str();
		}
		return std::string(R"(<div class="modulator-parameter"><span class="parameter-name">)") + name + R"(</span>)" +
			control + R"(</div>)";
	}

	std::string ModulatorsPanel::sideChainRml(const Json& modulator) const
	{
		const Json& sideChain = modulator.at("sideChain");
		const bool on = !sideChain.empty();
		const Json source = on ? sideChain.at(0) : Json::object();
		std::string sources;
		for (const auto& [channel, name] : sideChainSources())
			sources += R"(<option value=")" + std::to_string(channel) + R"(">)" + encode(name) + R"(</option>)";
		return std::string(
				   R"(<div class="modulator-sidechain"><button type="toggle" action="sidechain" class="sidechain-toggle")") +
			(on ? R"( checked="")" : "") + R"( title=")" + encode(m_strings.text("modulators.sidechainTip")) + R"(">)" +
			encode(m_strings.text("modulators.sidechain")) +
			R"(</button>)"
			R"(<select action="sidechainSource" title=")" +
			encode(m_strings.text("modulators.sidechainSourceTip")) + R"(">)" + sources +
			R"(</select>)"
			R"(<valuefield action="sidechainLevel" min="-144" max="12" step="0.5" decimals="1" value=")" +
			std::to_string(numberOf(source, "level", 0.0)) + R"(" unit="dB" title=")" +
			encode(m_strings.text("modulators.sidechainLevelTip")) +
			R"("/>)"
			R"(<button type="toggle" action="sidechainPre" title=")" +
			encode(m_strings.text("modulators.sidechainPreTip")) + R"(")" +
			(source.value("preFader", false) ? R"( checked="")" : "") + R"(>)" +
			encode(m_strings.text("modulators.sidechainPre")) + R"(</button></div>)";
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

	void ModulatorsPanel::show(const Json& modulators)
	{
		if (!m_slots)
			return;
		m_modulators = modulators;
		requestPresets();
		// While the user types in a field of a modulator, what comes back doesn't take the field away. A button
		// with the focus, as after a tile added a modulator, doesn't hold the slots back.
		if (Rml::Context* context = m_slots->GetContext())
			if (const Rml::Element* focus = context->GetFocusElement(); focus != nullptr)
				for (const Rml::Element* parent = focus; parent != nullptr; parent = parent->GetParentNode())
					if (parent == m_slots.get())
					{
						const Rml::String tag = focus->GetTagName();
						if (tag == "input" || tag == "valuefield" || tag == "select")
							return;
						break;
					}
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
		// Fill the selects the RML above left empty: a parameter that is a choice, and the side-chain source.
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
					widgets::Options sources;
					for (const auto& [channel, name] : sideChainSources())
						sources.emplace_back(std::to_string(channel), name);
					const Json& sideChain = modulator.at("sideChain");
					std::string shown;
					if (!sideChain.empty())
						shown = std::to_string(sideChain.at(0).at("channel").get<uint64_t>());
					else if (!sources.empty())
						shown = sources.front().first;
					else
						shown = "0";
					widgets::fill(*select, sources, shown);
				}
			}
		}
		// The toolbar's Bypass All Modulators of Track follows the modulators (p. 1065).
		if (Rml::Element* bypassAll = m_root->QuerySelector("#modulators-bypass-all"))
		{
			bool all = !modulators.empty();
			for (const Json& modulator : modulators)
				all = all && modulator.at("bypass").get<bool>();
			if (all)
				bypassAll->SetAttribute("checked", "");
			else
				bypassAll->RemoveAttribute("checked");
		}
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
			fillDestinations();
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
				fillDestinations();
			}
		}
		else if (name == "bypassAll")
		{
			bool all = !m_modulators.empty();
			for (const Json& each : m_modulators)
				all = all && each.at("bypass").get<bool>();
			for (const Json& each : m_modulators)
				send("modulator.set", {{"modulator", each.at("id")}, {"bypass", !all}});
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
				send("modulator.set", {{"modulator", modulator}, {"parameters", {{key, value}}}});
			}
		}
		else if (name == "depth")
		{
			const Rml::Element* row = withAttribute(&target, "data-connection");
			if (row != nullptr)
				send("modulator.setConnection",
					{{"connection", row->GetAttribute<uint64_t>("data-connection", 0)},
						{"depth", event.GetParameter<double>("value", 0.0)}});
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
		else if (name == "sidechain" || name == "sidechainSource" || name == "sidechainLevel" || name == "sidechainPre")
		{
			// The side-chain pane's change goes in one modulator.set, merged with what is shown (pp. 1075-1076).
			const uint64_t id = idOf(target);
			const Json* shown = nullptr;
			for (const Json& each : m_modulators)
				if (each.at("id").get<uint64_t>() == id)
					shown = &each;
			if (id == 0 || shown == nullptr)
			{
				return;
			}
			const Json& current = shown->at("sideChain");
			if (current.empty() && name != "sidechain")
			{
				return; // a fill of the pane while the side-chain input is off, not a change
			}
			Json source = current.empty() ? Json::object() : current.at(0);
			if (name == "sidechain")
			{
				// A toggle button's change carries its new state; off clears the sources, on starts from the
				// first source track (pp. 1075-1076).
				if (!event.GetParameter<bool>("value", false))
				{
					source = Json::object();
				}
				else if (source.empty())
				{
					const auto sources = sideChainSources();
					if (sources.empty())
					{
						return;
					}
					source["channel"] = sources.front().first;
				}
			}
			else if (name == "sidechainSource")
			{
				source["channel"] = std::strtoull(event.GetParameter<Rml::String>("value", "0").c_str(), nullptr, 10);
			}
			else if (name == "sidechainLevel")
			{
				source["level"] = event.GetParameter<double>("value", 0.0);
			}
			else if (name == "sidechainPre")
			{
				source["preFader"] = event.GetParameter<bool>("value", false);
			}
			Json sideChain = Json::array();
			if (!source.empty())
			{
				sideChain.push_back(source);
			}
			if (sideChain == current)
			{
				return; // the fill of the list echoing the shown routing, not a change
			}
			send("modulator.set", {{"modulator", id}, {"sideChain", sideChain}});
		}
		else if (name == "track" || name == "rename")
		{
			action(target, event);
		}
	}
}
