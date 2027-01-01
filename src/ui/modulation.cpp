// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/modulation.h"

#include "engine/document/stripparameters.h"
#include "ui/localization.h"

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <array>
#include <cstdlib>
#include <string_view>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		using Strip = engine::StripParameter;

		constexpr size_t g_slots = 8; // of a track (p. 1070)

		std::string encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}

		constexpr std::array<std::pair<std::string_view, uint32_t>, 14> g_stripControls = {{
			{"pre.gain", Strip::PreGain},
			{"pre.lowCut.frequency", Strip::LowCutFrequency},
			{"pre.highCut.frequency", Strip::HighCutFrequency},
			{"strip.gate.threshold", Strip::GateThreshold},
			{"strip.gate.range", Strip::GateRange},
			{"strip.gate.attack", Strip::GateAttack},
			{"strip.gate.release", Strip::GateRelease},
			{"strip.compressor.threshold", Strip::CompressorThreshold},
			{"strip.compressor.ratio", Strip::CompressorRatio},
			{"strip.compressor.attack", Strip::CompressorAttack},
			{"strip.compressor.release", Strip::CompressorRelease},
			{"strip.compressor.makeup", Strip::CompressorMakeup},
			{"strip.limiter.threshold", Strip::LimiterThreshold},
			{"strip.limiter.release", Strip::LimiterRelease},
		}};

		// The number and the field of a control such as "eq.bands.1.gain", or 0.
		std::pair<int, std::string> numbered(const std::string& param, const std::string& prefix)
		{
			if (param.rfind(prefix, 0) != 0)
				return {0, {}};
			const size_t dot = param.find('.', prefix.size());
			if (dot == std::string::npos)
				return {0, {}};
			const auto number = std::strtoul(param.c_str() + prefix.size(), nullptr, 10);
			return {number < 100 ? static_cast<int>(number) : 0, param.substr(dot + 1)};
		}

		Json stripTarget(uint32_t id)
		{
			Json target = {{"type", "strip"}, {"parameter", id}};
			return modulationDestination(target) ? target : Json();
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

	Json modulationTarget(const std::string& param)
	{
		if (param == "volume" || param == "pan" || param == "panLeft" || param == "panRight")
			return {{"type", param}};
		if (const auto [send, field] = numbered(param, "sends."); send > 0)
			return field == "level" ? Json{{"type", "sendLevel"}, {"number", send}} : Json();
		if (const auto [band, field] = numbered(param, "eq.bands."); band > 0)
		{
			if (field == "frequency")
				return stripTarget(Strip::band(band, Strip::BandFrequency));
			if (field == "gain")
				return stripTarget(Strip::band(band, Strip::BandGain));
			return field == "q" ? stripTarget(Strip::band(band, Strip::BandQ)) : Json();
		}
		for (const auto& [name, id] : g_stripControls)
			if (param == name)
				return stripTarget(id);
		for (const engine::StripField& field : engine::g_stripFields)
			if (param == std::string("strip.") + field.module + "." + field.key)
				return stripTarget(field.id);
		for (size_t i = 0; i < engine::g_surroundFields.size(); ++i)
			if (param == std::string("surround.") + engine::g_surroundFields.at(i).key)
				return stripTarget(Strip::SurroundFront + static_cast<uint32_t>(i));
		return {};
	}

	bool modulationDestination(const Json& target)
	{
		const std::string type = target.value("type", std::string());
		if (type == "strip")
		{
			const auto* parameter = engine::findStripParameter(target.value("parameter", uint32_t{0}));
			return parameter != nullptr && !parameter->stepped;
		}
		return type == "volume" || type == "pan" || type == "panLeft" || type == "panRight" || type == "sendLevel" ||
			type == "instrument" || type == "plugin" || type == "modulator";
	}

	Json modulatorDestinations(const StringTable& strings, const Json& types, const Json& modulators, uint64_t but)
	{
		Json destinations = Json::array();
		for (const Json& modulator : modulators)
		{
			if (modulator.at("id") == but)
				continue;
			for (const Json& type : types)
				if (type.at("id") == modulator.at("type"))
					for (Json parameter : type.at("parameters"))
					{
						const std::string key = parameter.at("key").get<std::string>();
						parameter["target"] = {
							{"type", "modulator"}, {"modulator", modulator.at("id")}, {"parameter", key}};
						parameter["value"] = modulator.at("parameters").value(key, parameter.at("default"));
						parameter["name"] = strings.text("modulators.modulatorTarget",
							{{"modulator", modulator.at("name").get<std::string>()},
								{"parameter", parameter.at("name").get<std::string>()}});
						destinations.push_back(std::move(parameter));
					}
		}
		return destinations;
	}

	std::string connectionControlsRml(const StringTable& strings, const Json& connection)
	{
		const auto text = [&strings](const char* id) { return encode(strings.text(id)); };
		const auto toggle = [&](const char* action, const char* label, const char* tip, bool on)
		{
			std::string rml = R"(<button type="toggle" action=")";
			rml += action;
			rml += R"(" title=")";
			rml += text(tip);
			rml += on ? R"(" checked="">)" : R"(">)";
			rml += text(label);
			return rml + "</button>";
		};
		std::string rml = R"(<valuefield action="depth" min="-1" max="1" step="0.01" decimals="2" value=")";
		rml += std::to_string(connection.at("depth").get<double>());
		rml += R"(" title=")";
		rml += text("modulators.depthTip");
		rml += R"("/>)";
		rml +=
			toggle("polarity", "modulators.polarity", "modulators.polarityTip", connection.at("bipolar").get<bool>());
		rml += toggle("connectionBypass", "modulators.connectionBypass", "modulators.connectionBypassTip",
			connection.at("bypass").get<bool>());
		rml += R"(<button action="removeConnection" title=")";
		rml += text("modulators.removeConnectionTip");
		rml += R"(">)";
		rml += text("modulators.removeConnection");
		return rml + "</button>";
	}

	void showConnection(Rml::Element& control, const Json& connection)
	{
		const auto action = control.GetAttribute<Rml::String>("action", "");
		if (action == "depth")
			control.SetAttribute("value", connection.at("depth").get<double>());
		else if (action == "polarity")
			setAttribute(control, "checked", connection.at("bipolar").get<bool>());
		else if (action == "connectionBypass")
			setAttribute(control, "checked", connection.at("bypass").get<bool>());
	}

	bool changeConnection(EngineBinding& binding, const StringTable& strings, const std::string& steps,
		const Json& modulators, const Rml::Element& control, const Rml::Event& event,
		const std::function<void(const engine::Result&)>& done)
	{
		const auto action = control.GetAttribute<Rml::String>("action", "");
		const Rml::Element* row = control.Closest("[data-connection]");
		const uint64_t id = row == nullptr ? 0 : row->GetAttribute<uint64_t>("data-connection", 0);
		const bool click = event == Rml::EventId::Click;
		if (action == "removeConnection")
		{
			if (click && id != 0)
				binding.send("modulator.disconnect", {{"connection", id}}, done);
			return true;
		}
		if (action == "polarity" || action == "connectionBypass")
		{
			if (click && id != 0)
				binding.send("modulator.setConnection",
					{{"connection", id},
						{action == "polarity" ? "bipolar" : "bypass", !control.HasAttribute("checked")}},
					done);
			return true;
		}
		if (action != "depth")
			return false;
		if (click || id == 0)
			return true;
		const auto value = event.GetParameter<double>("value", 0.0);
		for (const Json& modulator : modulators)
			for (const Json& connection : modulator.at("connections"))
				if (connection.at("id") == id && connection.at("depth") == value)
					return true; // the fill of the field echoing the shown value, not a change
		const Json step = {
			{"command", "modulator.setConnection"}, {"parameters", {{"connection", id}, {"depth", value}}}};
		binding.sendStep(event.GetParameter<int>("gesture", 0), steps + "connection " + std::to_string(id) + " depth",
			strings.text("undo.changeModulationDepth"), Json::array({step}), done);
		return true;
	}

	ModulationLearn::ModulationLearn(EngineBinding& binding)
		: m_touched(binding.on("automation.touched",
			  [this](const engine::Event& event)
			  {
				  const Json& touched = event.data.at("touched");
				  if (!m_done || touched.empty() || touched.at(0).value("track", uint64_t{0}) != m_track ||
					  !modulationDestination(touched.at(0).at("target")))
					  return;
				  const auto done = std::exchange(m_done, {}); // once: a drag moves it in many steps
				  done(touched.at(0).at("target"));
			  }))
	{
	}

	void ModulationLearn::start(uint64_t track, std::function<void(const Json& target)> done)
	{
		m_track = track;
		m_done = std::move(done);
	}

	ModulatorMenu::ModulatorMenu(EngineBinding& binding, const StringTable& strings, Rml::Element& menu)
		: m_binding(binding), m_strings(strings)
	{
		Rml::Element* item = menu.AppendChild(menu.GetOwnerDocument()->CreateElement("menuitem"));
		item->SetClass("assign-modulator", true);
		item->SetClass("hidden", true);
		item->SetAttribute("submenu", "modulator");
		item->SetInnerRML(R"(<span class="assign-modulator-label"/><menu>)"
						  R"(<menuitem class="assign-modulator-add" submenu="types">)" +
			encode(strings.text("modulators.addModulator")) +
			R"(<menu/></menuitem><menuitem class="assign-modulator-existing" submenu="modulators">)" +
			encode(strings.text("modulators.modulator")) + "<menu/></menuitem></menu>");
		m_item = item->GetObserverPtr();
		item->AddEventListener(Rml::EventId::Click, this);
		Rml::Element* pick = menu.AppendChild(menu.GetOwnerDocument()->CreateElement("menuitem"));
		pick->SetClass("pick-mapping", true);
		pick->SetClass("hidden", true);
		pick->SetAttribute("help", strings.text("help.mappingAssistant.pick"));
		pick->SetInnerRML(encode(strings.text("mappingAssistant.pick")));
		m_pick = pick->GetObserverPtr();
		pick->AddEventListener(Rml::EventId::Click, this);
		m_binding.send("modulator.types", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_types = result.value.at("types");
				fill();
			});
	}

	ModulatorMenu::~ModulatorMenu()
	{
		if (m_item)
			m_item->RemoveEventListener(Rml::EventId::Click, this);
		if (m_pick)
			m_pick->RemoveEventListener(Rml::EventId::Click, this);
	}

	void ModulatorMenu::show(uint64_t track, const std::string& trackName, const Json& target)
	{
		if (!m_item)
			return;
		const bool parameter = track != 0 && target.is_object();
		const bool offered = parameter && modulationDestination(target);
		m_track = parameter ? track : 0; // an answer that comes after the menu was for another thing fills nothing
		m_target = target;
		m_modulators = Json();
		m_item->SetClass("hidden", !offered);
		if (m_pick)
			m_pick->SetClass("hidden", !parameter);
		if (!offered)
			return;
		if (Rml::Element* label = m_item->QuerySelector(".assign-modulator-label"))
			label->SetInnerRML(localizedRml(m_strings, "modulators.assignTo", {{"name", trackName}}));
		fill();
		m_binding.send("modulator.list", {{"track", track}},
			[this, track, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || track != m_track)
					return;
				m_modulators = result.value.at("modulators");
				fill();
			});
	}

	void ModulatorMenu::fill()
	{
		if (!m_item)
			return;
		std::string types;
		for (const Json& type : m_types)
		{
			types += R"(<menuitem assign-type=")";
			types += encode(type.at("id").get<std::string>());
			types += R"(">)";
			types += encode(type.at("name").get<std::string>());
			types += "</menuitem>";
		}
		std::string modulators;
		size_t slot = 0;
		for (const Json& modulator : m_modulators)
		{
			++slot;
			if (m_target.value("modulator", Json()) == modulator.at("id"))
				continue; // a modulator can't modulate itself
			modulators += R"(<menuitem assign-modulator=")";
			modulators += std::to_string(modulator.at("id").get<uint64_t>());
			modulators += R"(">)";
			modulators += localizedRml(m_strings, "modulators.slotName",
				{{"number", std::to_string(slot)}, {"name", modulator.at("name").get<std::string>()}});
			modulators += "</menuitem>";
		}
		const std::pair<const char*, const std::string*> items[] = {
			{".assign-modulator-add", &types}, {".assign-modulator-existing", &modulators}};
		for (const auto& [selector, rml] : items)
			if (Rml::Element* item = m_item->QuerySelector(selector))
			{
				const bool full = rml == &types && m_modulators.size() >= g_slots;
				setAttribute(*item, "disabled", rml->empty() || !m_modulators.is_array() || full);
				if (Rml::Element* menu = item->QuerySelector("menu"))
					menu->SetInnerRML(*rml);
			}
	}

	void ModulatorMenu::ProcessEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		const Rml::Element* item =
			target == nullptr || target->GetTagName() == "menuitem" ? target : target->Closest("menuitem");
		if (item == nullptr || m_track == 0 || !m_target.is_object())
			return;
		if (item == m_pick.get())
			m_binding.send("controllerSurface.pick", {{"track", m_track}, {"target", m_target}});
		else if (const auto type = item->GetAttribute<Rml::String>("assign-type", ""); !type.empty())
			m_binding.send("modulator.add",
				{{"track", m_track}, {"type", type},
					{"connections", Json::array({{{"target", m_target}, {"depth", 1.0}}})}});
		else if (const auto modulator = item->GetAttribute<uint64_t>("assign-modulator", 0); modulator != 0)
			m_binding.send("modulator.connect", {{"modulator", modulator}, {"target", m_target}, {"depth", 1.0}});
	}
}
