// SPDX-License-Identifier: GPL-3.0-or-later
// The Modulators tab in the lower zone and its window (#187, reference manual pp. 1064-1073,
// docs/features/modulators.md): the toolbar and the track's modulator slots, built here and driven with the
// modulator.* commands.
#include "ui/modulatorspanel.h"

#include "platform/log.h"
#include "ui/localization.h"
#include "ui/meterpanel.h"
#include "ui/modulatorgraph.h"
#include "ui/widgets.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>
#include <RmlUi/Core/SystemInterface.h>

#include <algorithm>
#include <cstdlib>
#include <optional>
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

		// The help text of a modulator's waveform display: the two editors' own, the Envelope Follower's, which
		// shows no waveform, and the general one of the rest, which play a cycle of their speed (four, for Random).
		const char* graphTipId(const std::string& type)
		{
			if (type == "step")
				return "modulators.graphStepTip";
			if (type == "shaper")
				return "modulators.graphShapeTip";
			if (type == "envelopeFollower")
				return "modulators.graphFollowerTip";
			return "modulators.graphTip";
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

		// The settings Functions > Copy Setting copied: a modulator's type, parameters and nodes, which Paste gives
		// another one of the type, in whichever panel. On the UI thread only.
		Json& copiedSettings()
		{
			static Json copied = Json::object();
			return copied;
		}

		// The settings of a modulator as modulator.set and modulator.add take them.
		Json settingsOf(const Json& modulator)
		{
			Json settings = {{"parameters", modulator.at("parameters")}};
			if (modulator.contains("nodes"))
				settings["nodes"] = modulator.at("nodes");
			return settings;
		}

		// The fields of a connection's destination (p. 1067): its value before modulation, which is edited, and the
		// lowest and the highest value that the connection's depth and polarity can move it to, which only show. The
		// engine has that range (modulator.list), because a destination that plays as a linear gain, such as the
		// fader's volume, has the depth move the gain and not the decibels; a destination whose parameter went has
		// none of the last two.
		std::string valueRml(const StringTable& strings, const Json& parameter, const Json& connection)
		{
			const std::string type = parameter.at("target").value("type", std::string());
			const auto field = [&](const char* action, double value, const char* tip, bool fixed)
			{
				std::ostringstream shown;
				shown << R"(<valuefield action=")" << action << R"(" min=")" << parameter.at("minimum").get<double>()
					  << R"(" max=")" << parameter.at("maximum").get<double>() << R"(" value=")" << value
					  << R"(" decimals="2" unit=")" << encode(parameter.value("unit", std::string())) << R"(" title=")"
					  << encode(strings.text(tip)) << '"';
				if (parameter.value("stepped", false))
					shown << R"( step="1")";
				if (type == "volume" || type == "sendLevel")
					shown << R"( scale="volume")";
				if (fixed)
					shown << R"( disabled="")";
				shown << "/>";
				return shown.str();
			};
			std::string rml = field("value", parameter.at("value").get<double>(), "modulators.valueTip", false);
			if (const auto lowest = connection.find("lowest"); lowest != connection.end())
				rml += field("rangeLow", lowest->get<double>(), "modulators.rangeLowTip", true);
			if (const auto highest = connection.find("highest"); highest != connection.end())
				rml += field("rangeHigh", highest->get<double>(), "modulators.rangeHighTip", true);
			return rml;
		}

		// Sets a connection's destination's value and the range its depth and polarity move it over, in the fields
		// that the place has: whether a field changed. The range is the engine's (the connection in modulator.list).
		bool showRangeValues(Rml::Element& place, const Json& connection)
		{
			bool changed = false;
			for (const auto& [action, key] : {std::pair{"rangeLow", "lowest"}, std::pair{"rangeHigh", "highest"}})
			{
				const auto value = connection.find(key);
				if (value == connection.end())
					continue;
				Rml::Element* field = place.QuerySelector(std::string("valuefield[action=") + action + "]");
				if (field == nullptr || field->GetAttribute<double>("value", 0.0) == value->get<double>())
					continue;
				field->SetAttribute("value", value->get<double>());
				changed = true;
			}
			return changed;
		}

		// The same for the destination's own value, which is the one that is edited.
		bool showOwnValue(Rml::Element& place, const Json& parameter)
		{
			Rml::Element* field = place.QuerySelector("valuefield[action=value]");
			const double value = parameter.at("value").get<double>();
			if (field == nullptr || field->GetAttribute<double>("value", 0.0) == value)
				return false;
			field->SetAttribute("value", value);
			return true;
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

		// What the panel listens for: the clicks and changes of its toolbar and slots, and the drags that move a
		// modulator to another slot or out of the panel (pp. 1072, 1077).
		constexpr Rml::EventId g_events[] = {Rml::EventId::Click, Rml::EventId::Change, Rml::EventId::Dragstart,
			Rml::EventId::Drag, Rml::EventId::Dragend};
	}

	ModulatorsPanel::ModulatorsPanel(EngineBinding& binding, const StringTable& strings, MeterReader& meters,
		Rml::Element& element, ModulatorActions actions, bool window, uint64_t track, uint64_t only)
		: m_binding(binding), m_strings(strings), m_meters(meters), m_actions(std::move(actions)), m_window(window),
		  m_only(only), m_track(track), m_keep(only != 0), m_learn(binding),
		  m_changed(binding.on("modulators.changed", [this](const engine::Event&) { request(); })),
		  m_presetsChanged(binding.on("modulator.presetsChanged",
			  [this](const engine::Event&)
			  {
				  m_presets.clear(); // a save, load, remove or default change: read the types' lists again
				  if (m_presetBrowser && m_presetBrowser->IsClassSet("open"))
					  fillPresetBrowser(); // with none, until the type's list comes back
				  requestPresets();
			  })),
		  m_projectChanged(binding.on("history.changed", [this](const engine::Event&) { requestValues(); })),
		  m_projectReset(binding.on("project.reset", [this](const engine::Event&) { forgetProject(); })),
		  m_instrumentChanged(binding.on("instrument.parametersChanged",
			  [this](const engine::Event& event)
			  {
				  const auto shown = m_trackChannels.find(m_track);
				  if (shown == m_trackChannels.end() || event.data.at("channel") != shown->second ||
					  event.data.at("metadata") != true)
					  return;
				  m_destinationsKey.clear(); // its plugin has other parameters now
				  if (m_project != nullptr)
					  fillDestinations(*m_project);
			  }))
	{
		// A control panel, which shows one modulator, has only the tools for a track that it needs, and its own A/B
		// settings buttons (p. 1069).
		// A control panel also has the event received indicator, Load previous Program and Load next Program and the
		// preset browser (p. 1069). Its window is 440 dp wide, so the two arrows are icon-only buttons as in the
		// effects' panels, and the A/B buttons carry the settings' short names, their long texts in their tooltips.
		const std::string programs = only != 0 ? R"(<span id="modulator-received" class="event-indicator" title=")" +
				encode(strings.text("modulators.receivedTip")) +
				R"("/><button id="modulator-previous-program" class="icon-only" action="previousProgram" title=")" +
				encode(strings.text("modulators.previousProgramTip")) +
				R"(">&lt;</button><button id="modulator-next-program" class="icon-only" action="nextProgram" title=")" +
				encode(strings.text("modulators.nextProgramTip")) +
				R"(">&gt;</button><button id="modulator-preset-browser-button" action="presetBrowser" title=")" +
				encode(strings.text("modulators.presetBrowserTip")) + R"(">)" +
				encode(strings.text("modulators.presetBrowser")) + R"(</button>)"
											   : std::string();
		const std::string ab = only != 0
			? std::string(R"(<button id="modulator-switch-setting" class="modulator-ab" action="compare" title=")") +
				encode(strings.text("modulators.switchSettingTip")) + R"(">)" +
				encode(strings.text("modulators.settingsA")) + R"(</button>)" +
				R"(<button id="modulator-apply-compare" class="modulator-ab" action="applyCompare" title=")" +
				encode(strings.text("modulators.applyCompareTip")) + R"(">)" +
				encode(strings.text("modulators.applyToB")) + R"(</button>)"
			: std::string();
		element.SetInnerRML(std::string(R"(<div class="modulators)") + (only != 0 ? " single" : "") +
			R"("><div class="toolbar modulators-toolbar">)"
			R"(<button id="modulators-keep" class="track-tool" type="toggle" action="keep" title=")" +
			encode(strings.text("modulators.keepTip")) + R"(">)" + encode(strings.text("modulators.keep")) +
			R"(</button>)"
			R"(<select id="modulators-track" class="track-tool" action="track" title=")" +
			encode(strings.text("modulators.trackTip")) +
			R"("></select>)"
			R"(<button id="modulators-read" class="toggle read" action="read" title=")" +
			encode(strings.text("undo.readAutomation")) +
			R"("><svg class="icon" src="../icons/track-read-automation.svg"/></button>)"
			R"(<button id="modulators-write" class="toggle write" action="write" title=")" +
			encode(strings.text("undo.writeAutomation")) +
			R"("><svg class="icon" src="../icons/track-write-automation.svg"/></button>)" + ab + programs +
			R"(<button id="modulators-bypass-all" class="track-tool" type="toggle" action="bypassAll" title=")" +
			encode(strings.text("modulators.bypassAllTip")) + R"(">)" + encode(strings.text("modulators.bypassAll")) +
			R"(</button>)"
			R"(<button id="modulators-remove-all" class="track-tool" action="removeAll" title=")" +
			encode(strings.text("modulators.removeAllTip")) + R"(">)" + encode(strings.text("modulators.removeAll")) +
			R"(</button>)"
			R"(<button id="modulators-window" class="track-tool" action="window" title=")" +
			encode(strings.text(window ? "modulators.lowerZoneTip" : "modulators.windowTip")) + R"(">)" +
			encode(strings.text(window ? "modulators.lowerZone" : "modulators.window")) +
			R"(</button>)"
			R"(<div class="modulator-save-preset"><input id="modulator-preset-name" type="text" action="presetName" title=")" +
			encode(strings.text("modulators.presetNameTip")) + R"("/><button action="savePreset">)" +
			encode(strings.text("modulators.savePreset")) +
			R"(</button></div>)"
			R"(</div><div class="modulators-message"></div><div id="modulators-slots" class="modulators-slots"></div>)"
			R"(<div id="modulator-connections"></div><menu id="modulator-functions-menu"></menu>)"
			R"(<menu id="modulator-destinations-menu"></menu>)" +
			(only != 0 ? std::string(R"(<menu id="modulator-preset-browser" class="modulator-preset-browser"></menu>)")
					   : std::string()) +
			R"(</div>)");
		m_root = element.GetObserverPtr();
		m_slots = element.QuerySelector("#modulators-slots")->GetObserverPtr();
		m_trackSelect = element.QuerySelector("#modulators-track")->GetObserverPtr();
		m_functions = element.QuerySelector("#modulator-functions-menu")->GetObserverPtr();
		m_destinationsMenu = element.QuerySelector("#modulator-destinations-menu")->GetObserverPtr();
		if (Rml::Element* browser = element.QuerySelector("#modulator-preset-browser"))
			m_presetBrowser = browser->GetObserverPtr();
		m_steps = m_binding.stepOwner("modulators");
		for (const Rml::EventId id : g_events)
			element.AddEventListener(id, this);
		// A control panel's event received indicator lights at the MIDI activity of its channel (MidiActivityLights,
		// meter.get's midiActivity), as the instruments' rack slots' do (p. 1069).
		if (only != 0)
			m_lights.emplace(m_meters, binding,
				[this]
				{
					Rml::ElementList lights;
					if (m_root)
						m_root->QuerySelectorAll(lights, ".event-indicator");
					return lights;
				});
		requestTypes();
	}

	ModulatorsPanel::~ModulatorsPanel()
	{
		if (!m_root)
			return;
		for (const Rml::EventId id : g_events)
			m_root->RemoveEventListener(id, this);
	}

	std::function<void(const engine::Result&)> ModulatorsPanel::answered()
	{
		return [this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
		{
			if (alive.expired())
				return;
			if (!result.ok())
				refused(result);
			else
				showMessage(std::string());
		};
	}

	void ModulatorsPanel::send(const std::string& command, Json parameters)
	{
		m_binding.send(command, std::move(parameters), answered());
	}

	void ModulatorsPanel::sendStepped(
		int gesture, const std::string& what, const char* textId, const std::string& command, Json parameters)
	{
		const Json step = {{"command", command}, {"parameters", std::move(parameters)}};
		m_binding.sendStep(gesture, what, m_strings.text(textId), Json::array({step}), answered());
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
		m_binding.send("modulator.types", Json::object(),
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
			m_binding.send("modulator.presets", {{"type", type}},
				[this, type, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (alive.expired() || !result.ok())
						return;
					m_presets[type] = result.value.at("presets");
					// The browser that is open lists them: a preset that a program loaded empties the lists until
					// this answer comes, and it stays open meanwhile.
					if (m_presetBrowser && m_presetBrowser->IsClassSet("open"))
						fillPresetBrowser();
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
		m_binding.send("modulator.list", {{"track", m_track}},
			[this, track = m_track, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && track == m_track)
					show(result.value.at("modulators"));
			});
	}

	void ModulatorsPanel::forgetProject()
	{
		if (m_only != 0) // the app closes the control panels
			return;
		learn(false);
		m_track = 0; // the next update with a selected track shows that one
		m_followed = 0;
		m_keep = false;
		if (Rml::Element* keep = m_root ? m_root->QuerySelector("#modulators-keep") : nullptr)
			setChecked(*keep, false);
		m_destinations = Json::array();
		m_destinationsKey.clear();
		m_values.clear();
		m_sideChain.clear();
		request();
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
		if (m_only != 0 && m_connections == nullptr)
			if (const Json* own = findIn(project, "tracks", Json(m_track)); own != nullptr && m_root)
				m_connections = std::make_unique<ModulationConnections>(m_binding, m_strings,
					*m_root->QuerySelector("#modulator-connections"), m_actions, m_track,
					own->value("channel", uint64_t{0}), Json{{"type", "modulator"}, {"modulator", m_only}});
		m_maxVolume = project.value("maxVolume", 12.0);
		if (!m_keep && track != 0 && track != m_track)
		{
			m_track = track;
			m_destinationsKey.clear();
			learn(false);
			request();
		}
		fillTracks(project); // with the track shown now
		// The destinations are read only when the track or its plugins change, as the insert rack does with its key
		// of slots and plugins: parameter.list asks a plugin for the text of every parameter.
		fillDestinations(project);
		showAutomation();
		showReceived(); // the indicator's channel, from the track that triggers the modulator
	}

	void ModulatorsPanel::showAutomation()
	{
		const Json* track = m_project == nullptr ? nullptr : findIn(*m_project, "tracks", Json(m_track));
		if (track == nullptr || !m_root)
			return;
		// As the inspector's R and W (pp. 1064-1065): R is lit while all of the track's automation is read.
		bool any = false;
		bool read = true;
		if (const auto lanes = m_project->find("automation"); lanes != m_project->end())
			for (const Json& lane : *lanes)
				if (lane.at("track") == m_track)
				{
					any = true;
					read = read && lane.at("read") == true;
				}
		if (Rml::Element* button = m_root->QuerySelector("#modulators-read"))
		{
			setClass(button, "checked", any && read);
			if (any)
				button->RemoveAttribute("disabled");
			else
				button->SetAttribute("disabled", "");
		}
		setClass(m_root->QuerySelector("#modulators-write"), "checked", track->value("writeAutomation", false));
	}

	void ModulatorsPanel::switchAutomation(const Rml::Element& button)
	{
		if (m_project == nullptr || button.HasAttribute("disabled"))
			return;
		const bool on = !button.IsClassSet("checked");
		if (button.GetId() == "modulators-write")
		{
			send("track.set", {{"track", m_track}, {"writeAutomation", on}});
			return;
		}
		Json commands = Json::array();
		for (const Json& lane : m_project->value("automation", Json::array()))
			if (lane.at("track") == m_track)
				commands.push_back(
					{{"command", "automationLane.set"}, {"parameters", {{"lane", lane.at("id")}, {"read", on}}}});
		if (!commands.empty())
			send("history.transaction",
				{{"description", m_strings.text("undo.readAutomation")}, {"commands", std::move(commands)}});
	}

	void ModulatorsPanel::requestValues()
	{
		const auto channel = m_trackChannels.find(m_track);
		if (channel == m_trackChannels.end())
			return;
		if (m_valuesOut != 0) // one round at a time, also while a fader is dragged
		{
			m_valuesAgain = true;
			return;
		}
		m_rangesAgain = false;
		for (const Json& modulator : m_modulators)
		{
			if (m_only != 0 && modulator.at("id") != m_only)
				continue;
			for (const Json& connection : modulator.at("connections"))
			{
				if (connection.at("target").at("type") == "modulator")
					continue; // modulator.list has it
				++m_valuesOut;
				m_binding.sendQuietly("parameter.get",
					{{"channel", channel->second}, {"target", connection.at("target")}},
					[this, id = connection.at("id").get<uint64_t>(), target = connection.at("target"),
						listed = connection, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
					{
						if (alive.expired())
							return;
						if (result.ok())
						{
							Json parameter = result.value.at("parameter");
							// The range that the list has belongs to the value it was calculated from, which the list
							// gives too: a destination that has another value now, or that had none when the list was
							// read, needs the list again, which has its range (p. 1067).
							const bool ranged =
								listed.contains("value") && listed.contains("lowest") && listed.contains("highest");
							if (ranged)
								m_rangeAsked.erase(id);
							// A connection without a range is read again once, so that one that never gets it doesn't
							// make the two read each other over and over.
							if ((!ranged && m_rangeAsked.insert(id).second) ||
								(ranged && listed.at("value") != parameter.at("value")))
								m_rangesAgain = true;
							parameter["target"] = target;
							m_values[id] = std::move(parameter);
						}
						if (--m_valuesOut != 0)
							return;
						showValues();
						if (std::exchange(m_rangesAgain, false))
							request();
						else if (std::exchange(m_valuesAgain, false))
							requestValues();
					});
			}
		}
	}

	const Json* ModulatorsPanel::ownValue(uint64_t connection, const Json& target) const
	{
		if (target.at("type") == "modulator")
		{
			for (const Json& each : m_modulatorParameters)
				if (each.at("target") == target)
					return &each;
			return nullptr;
		}
		const auto found = m_values.find(connection);
		return found != m_values.end() && found->second.at("target") == target ? &found->second : nullptr;
	}

	void ModulatorsPanel::showValues()
	{
		if (!m_slots)
			return;
		for (const Json& modulator : m_modulators)
			for (const Json& connection : modulator.at("connections"))
			{
				const auto id = connection.at("id").get<uint64_t>();
				Rml::Element* place =
					m_slots->QuerySelector("[data-connection=\"" + std::to_string(id) + "\"] .connection-value");
				if (place == nullptr)
					continue;
				// The range is the engine's, and follows the value the destination has, also while the value's field
				// is being typed into: only that field waits for the answer.
				bool changed = showRangeValues(*place, connection);
				const Json* parameter = ownValue(id, connection.at("target"));
				if (parameter != nullptr && !m_binding.sending(m_steps + "value " + std::to_string(id)))
				{
					const std::string target = connection.at("target").dump();
					// The range comes from the list, which may have it only once the destination's own value is
					// known (p. 1067): a place that shows none yet, or one for a destination that has none now, is
					// built again with the fields that the connection has.
					const bool ranged = connection.contains("lowest") && connection.contains("highest");
					const bool showsRange = place->QuerySelector("valuefield[action=rangeLow]") != nullptr;
					if (place->GetAttribute<Rml::String>("data-target", "") != target || ranged != showsRange)
					{
						place->SetInnerRML(valueRml(m_strings, *parameter, connection));
						place->SetAttribute("data-target", target);
						changed = true;
					}
					else
					{
						changed = showOwnValue(*place, *parameter) || changed;
					}
				}
				if (changed)
					if (Rml::Context* context = place->GetContext())
						context->RequestNextUpdate(0.0); // the values are asked for quietly
			}
	}

	void ModulatorsPanel::changeValue(const Rml::Element& control, const Rml::Event& event)
	{
		const Rml::Element* row = control.Closest("[data-connection]");
		const uint64_t id = row == nullptr ? 0 : row->GetAttribute<uint64_t>("data-connection", 0);
		const auto channel = m_trackChannels.find(m_track);
		const auto value = event.GetParameter<double>("value", 0.0);
		for (const Json& modulator : m_modulators)
			for (const Json& connection : modulator.at("connections"))
			{
				if (connection.at("id") != id || channel == m_trackChannels.end())
					continue;
				const Json& target = connection.at("target");
				if (const Json* shown = ownValue(id, target); shown == nullptr || shown->at("value") == value)
					return; // the fill of the field echoing the shown value, not a change
				const bool ofModulator = target.at("type") == "modulator";
				const Json parameters = ofModulator
					? Json{{"modulator", target.at("modulator")},
						  {"parameters", {{target.at("parameter").get<std::string>(), value}}}}
					: Json{{"channel", channel->second}, {"target", target}, {"value", value}};
				sendStepped(event.GetParameter<int>("gesture", 0), m_steps + "value " + std::to_string(id),
					"undo.changeDestinationParameter", ofModulator ? "modulator.set" : "parameter.set", parameters);
				// The range the row shows follows the engine's answer, which has the depth move a gain destination's
				// gain and not its decibels (p. 1067).
				return;
			}
	}

	void ModulatorsPanel::showTrack(uint64_t track)
	{
		if (track == m_track || !m_root)
			return;
		m_track = track;
		m_keep = true; // choosing a track pins it
		if (Rml::Element* keep = m_root->QuerySelector("#modulators-keep"))
			keep->SetAttribute("checked", "");
		learn(false);
		m_destinationsKey.clear();
		if (m_project != nullptr)
		{
			fillTracks(*m_project); // the list shows it too
			fillDestinations(*m_project);
		}
		showAutomation();
		request();
	}

	void ModulatorsPanel::fillTracks(const engine::Json& project)
	{
		m_trackOptions.clear();
		m_trackChannels.clear();
		m_channelTypes.clear();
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
					m_channelTypes[channelId] = {id, track.value("type", std::string())};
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
		// The key of the channel's instrument, its slots and their plugins: another plugin reports other parameters, so
		// the list is read again then, and only then.
		std::string key = std::to_string(channel);
		if (const Json* one = findIn(project, "channels", Json(channel)); one != nullptr)
		{
			key += ":" + one->value("instrument", std::string());
			for (const Json& slotId : one->value("slots", Json::array()))
				if (const Json* slot = findIn(project, "slots", slotId); slot != nullptr)
					key += ";" + slot->at("id").dump() + ":" + slot->at("plugin").get<std::string>();
		}
		if (key == m_destinationsKey)
			return;
		m_destinationsKey = key;
		m_binding.send("parameter.list", {{"channel", channel}},
			[this, key, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& parameters)
			{
				if (alive.expired() || !parameters.ok() || key != m_destinationsKey)
					return;
				// Offer only what the engine takes as a destination (modulator.connect).
				m_destinations = Json::array();
				for (const Json& parameter : parameters.value.at("parameters"))
					if (modulationDestination(parameter.at("target")))
						m_destinations.push_back(parameter);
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
		for (const Json* list : {&m_destinations, &m_modulatorParameters})
			for (const Json& parameter : *list)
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
			rows += R"(</select><span class="sidechain-type"></span>)";
			rows += R"(<meter class="sidechain-meter" min="-60" max="0" title=")";
			rows += encode(m_strings.text("modulators.sidechainMeterTip"));
			rows += R"("/><valuefield action="sidechainLevel" min="-144" max=")";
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
			if (m_actions.editChannel)
			{
				rows += R"(<button action="sidechainEdit" title=")";
				rows += encode(m_strings.text("modulators.sidechainEditTip"));
				rows += R"(">)";
				rows += encode(m_strings.text("modulators.sidechainEdit"));
				rows += R"(</button>)";
			}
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
		// Learn mode's light, also when the slots are built anew while it is on.
		const auto learns = [&](uint64_t connection)
		{ return m_learn.active() && m_learnFor == modulator.at("id") && m_learnConnection == connection; };
		std::string rml = R"(<div class="modulator-connections">)";
		for (const Json& connection : modulator.at("connections"))
		{
			const Json& target = connection.at("target");
			const std::string type = target.at("type").get<std::string>();
			rml += R"(<div class="modulator-connection" data-connection=")";
			rml += connection.at("id").dump();
			rml += R"("><button class="connection-target)";
			rml += learns(connection.at("id").get<uint64_t>()) ? " checked" : "";
			rml += R"(" action="changeDestination" data-i18n-user="" title=")";
			rml += encode(m_strings.text("modulators.changeDestinationTip"));
			rml += R"(">)";
			rml += encode(targetText(target));
			rml += R"(</button>)";
			if ((type == "plugin" && m_actions.openEffect) || (type == "instrument" && m_actions.openInstrument) ||
				(type == "modulator" && m_actions.openModulator))
			{
				rml += R"(<button action="openDestination" title=")";
				rml += encode(m_strings.text("modulators.openDestinationTip"));
				rml += R"(">)";
				rml += encode(m_strings.text("modulators.openDestination"));
				rml += R"(</button>)";
			}
			rml += R"(<span class="connection-value"></span>)";
			rml += connectionControlsRml(m_strings, connection);
			rml += R"(</div>)";
		}
		rml += R"(<button class="modulator-add-connection)";
		rml += learns(0) ? " checked" : "";
		rml += R"(" action="addConnection" title=")";
		rml += encode(m_strings.text("modulators.addConnectionTip"));
		rml += R"(">)";
		rml += encode(m_strings.text("modulators.addConnection"));
		rml += R"(</button></div>)";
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
			// The modulator's type, which drags it to another slot or out of the panel. A control panel has one slot
			// and a small window, where a drag out of it would remove the modulator at a slip, so its label doesn't
			// drag and doesn't carry the tooltip that says it does (pp. 1072, 1077).
			const std::string name = encode(info != nullptr ? info->at("name").get<std::string>() : type);
			const std::string grip = m_only != 0 ? R"(<span>)" + name + R"(</span>)"
												 : R"(<span class="modulator-grip" title=")" +
					encode(m_strings.text("modulators.dragTip")) + R"(">)" + name + R"(</span>)";
			rml += R"(<div class="modulator" data-id=")" + std::to_string(modulator.at("id").get<uint64_t>()) +
				R"(" data-slot=")" + std::to_string(slot) + R"("><div class="modulator-header">)" + grip +
				R"(<button class="toggle modulator-bypass" type="toggle" action="bypass" title=")" +
				encode(m_strings.text("modulators.bypassTip")) + R"(")" +
				(modulator.at("bypass").get<bool>() ? R"( checked="")" : "") + ">" +
				encode(m_strings.text("inserts.bypassShort")) +
				R"(</button>)"
				R"(<input class="modulator-name" type="text" action="rename" value=")" +
				encode(modulator.at("name").get<std::string>()) + R"(" title=")" +
				encode(m_strings.text("modulators.renameTip")) + R"("/>"
				R"(<button class="modulator-functions" action="functions" title=")" +
				encode(m_strings.text("modulators.functionsTip")) + R"(">)" +
				encode(m_strings.text("modulators.functions")) +
				R"(</button></div>)"
				R"(<modulator-graph class="modulator-graph" title=")" +
				encode(m_strings.text(graphTipId(type))) + R"("/>)" + graphToolsRml(type) +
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

	bool ModulatorsPanel::graphChanging() const
	{
		Rml::ElementList graphs;
		if (m_slots)
			m_slots->QuerySelectorAll(graphs, "modulator-graph");
		return std::any_of(graphs.begin(), graphs.end(),
			[](const Rml::Element* element)
			{
				const auto* graph = dynamic_cast<const ModulatorGraph*>(element);
				return graph != nullptr && graph->changing();
			});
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

	// The tools of a Step Modulator's or a Shaper's graphical editor, under its graph (pp. 1053, 1055): Snap to Grid
	// for both, Reverse and Shift Left and Shift Right for the steps, and the Shaper's Grid Resolution and curve types.
	std::string ModulatorsPanel::graphToolsRml(const std::string& type) const
	{
		// Only the two editors' tools are these: an LFO, a Random, an Envelope Follower and a Sample & Hold have
		// nothing for them to change (pp. 1053, 1055).
		if (type != "step" && type != "shaper")
			return {};
		std::string rml = R"(<div class="modulator-graph-tools">)";
		if (type == "step")
		{
			// A Step Modulator's Reverse and its Shift Left and Shift Right (p. 1053).
			const auto tool = [&](const char* action, const char* text, const char* tip)
			{
				rml += R"(<button action=")" + std::string(action) + R"(" title=")" +
					encode(m_strings.text(std::string("modulators.") + tip)) + R"(">)";
				rml += encode(m_strings.text(std::string("modulators.") + text)) + R"(</button>)";
			};
			tool("reverseSteps", "reverse", "reverseTip");
			tool("shiftLeft", "shiftLeft", "shiftLeftTip");
			tool("shiftRight", "shiftRight", "shiftRightTip");
		}
		rml += R"(<button type="toggle" action="graphSnap" title=")" +
			encode(m_strings.text("modulators.snapToGridTip")) + R"(")" + (m_snapToGrid ? R"( checked="")" : "") + ">" +
			encode(m_strings.text("modulators.snapToGrid")) + R"(</button>)";
		if (type == "shaper")
		{
			rml += R"(<valuefield action="gridResolution" min="0" max="16" step="1" decimals="0" value=")" +
				std::to_string(m_gridLines) + R"(" title=")" + encode(m_strings.text("modulators.gridResolutionTip")) +
				R"("/>)";
			// The curve types replace the envelope with a shape of their own, which its nodes shape further (p. 1055).
			for (const char* curve : {"adsr", "rampDown", "rampUp", "ducker", "swell", "sweep", "bowl", "flat"})
			{
				rml += R"(<button class="curve-type" action="curveType" data-curve=")" + std::string(curve) +
					R"(" title=")" + encode(m_strings.text("modulators.curveTypeTip")) + R"(">)";
				rml += encode(m_strings.text(std::string("modulators.curve.") + curve)) + R"(</button>)";
			}
		}
		return rml + R"(</div>)";
	}

	// A Step Modulator's steps as modulator.list has them, and its Number of Steps.
	std::vector<double> ModulatorsPanel::levelValues(uint64_t modulator, int& count) const
	{
		count = 0;
		std::vector<double> levels;
		const Json* shown = modulatorById(modulator);
		if (shown == nullptr)
			return levels;
		const Json& parameters = shown->at("parameters");
		count = std::clamp(static_cast<int>(std::lround(parameters.value("numberOfSteps", 16.0))), 1, 32);
		for (int step = 0; step < count; ++step)
			levels.push_back(std::clamp(parameters.value("step" + std::to_string(step + 1), 0.0), 0.0, 1.0));
		return levels;
	}

	void ModulatorsPanel::reverseLevels(uint64_t modulator)
	{
		// Reverse turns the order of the steps around (p. 1053), one undo step.
		int count = 0;
		const std::vector<double> levels = levelValues(modulator, count);
		if (levels.empty())
			return;
		const std::vector<double> turned(levels.rbegin(), levels.rend());
		sendLevels(modulator, turned);
	}

	void ModulatorsPanel::shiftLevels(uint64_t modulator, int by)
	{
		// Shift Left and Shift Right move the pattern by one step, and around at its ends (p. 1053).
		int count = 0;
		const std::vector<double> levels = levelValues(modulator, count);
		if (levels.empty())
			return;
		std::vector<double> moved(levels.size(), 0.0);
		for (int step = 0; step < count; ++step)
			moved.at(static_cast<size_t>(step)) =
				levels.at(static_cast<size_t>((((step - by) % count) + count) % count));
		sendLevels(modulator, moved);
	}

	// A Step Modulator's new levels, which the panel's own copy takes at once: modulator.list is only as new as the
	// last one, so two clicks in a row would otherwise calculate from the same levels twice.
	void ModulatorsPanel::sendLevels(uint64_t modulator, const std::vector<double>& levels)
	{
		Json parameters = Json::object();
		for (size_t step = 0; step < levels.size(); ++step)
			parameters["step" + std::to_string(step + 1)] = levels.at(step);
		for (Json& shown : m_modulators)
			if (shown.at("id").get<uint64_t>() == modulator)
			{
				Json& shownParameters = shown.at("parameters");
				for (size_t step = 0; step < levels.size(); ++step)
					shownParameters["step" + std::to_string(step + 1)] = levels.at(step);
				break;
			}
		send("modulator.set", {{"modulator", modulator}, {"parameters", std::move(parameters)}});
	}

	void ModulatorsPanel::applyCurveType(uint64_t modulator, const std::string& curve)
	{
		// The curve types put a shape of the manual's into the envelope, which its nodes then shape further (p. 1055).
		// The first and the last node stay at the ends of the cycle, their levels linked, so a shape that a loop
		// cannot hold comes back to its first level at the last node.
		const auto nodes = [](std::initializer_list<std::array<double, 3>> points)
		{
			Json list = Json::array();
			for (const std::array<double, 3>& point : points)
				list.push_back({{"position", point.at(0)}, {"value", point.at(1)}, {"curve", point.at(2)}});
			return list;
		};
		Json shape;
		if (curve == "adsr")
			shape = nodes({{0.0, 0.0, 0.0}, {0.1, 1.0, 0.0}, {0.35, 0.7, 0.0}, {0.75, 0.7, 0.0}, {1.0, 0.0, 0.0}});
		else if (curve == "rampDown")
			shape = nodes({{0.0, 1.0, 0.0}, {0.98, 0.0, 0.0}, {1.0, 1.0, 0.0}});
		else if (curve == "rampUp")
			shape = nodes({{0.0, 0.0, 0.0}, {0.98, 1.0, 0.0}, {1.0, 0.0, 0.0}});
		else if (curve == "ducker")
			shape = nodes({{0.0, 1.0, 0.0}, {0.05, 1.0, 0.0}, {0.2, 0.0, 0.0}, {0.6, 0.0, 0.0}, {0.8, 1.0, 0.0},
				{1.0, 1.0, 0.0}});
		else if (curve == "swell")
			shape = nodes({{0.0, 0.0, -0.5}, {0.5, 1.0, -0.5}, {1.0, 0.0, 0.0}});
		else if (curve == "sweep")
			shape = nodes({{0.0, 0.0, 0.0}, {0.75, 1.0, 0.0}, {1.0, 0.0, 0.0}});
		else if (curve == "bowl")
			shape = nodes({{0.0, 1.0, 0.0}, {0.5, 0.0, 0.0}, {1.0, 1.0, 0.0}});
		else if (curve == "flat")
			shape = nodes({{0.0, 0.5, 0.0}, {1.0, 0.5, 0.0}});
		if (shape.empty())
			return;
		send("modulator.set", {{"modulator", modulator}, {"nodes", std::move(shape)}});
	}

	// What the slots contain: each modulator's id with its connections' and side-chain sources' ids.
	std::string ModulatorsPanel::slotsKey(const Json& modulators)
	{
		std::string key;
		for (const Json& modulator : modulators)
		{
			key += std::to_string(modulator.at("id").get<uint64_t>()) + ":";
			for (const Json& connection : modulator.at("connections"))
				key += std::to_string(connection.at("id").get<uint64_t>()) + connection.at("target").dump() + ",";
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
		m_modulatorParameters = modulatorDestinations(m_strings, m_types, modulators);
		m_gone = m_only != 0 && !m_types.empty() && modulatorById(m_only) == nullptr;
		requestPresets();
		showReceived(); // the indicator's channel, from the track that triggers the modulator
		// What side-chaining is off remembers, so that switching it on again doesn't lose the sources and their levels.
		for (const Json& modulator : modulators)
			if (!modulator.at("sideChain").empty())
				m_sideChain[modulator.at("id").get<uint64_t>()] = modulator.at("sideChain");
		// What the slots contain: their modulators with their connections and side-chain sources. While a field has
		// the focus the values go in place, so that the field keeps it, but a change of what they contain, as an undo
		// that removes a modulator, a connection or a source, builds them anew.
		const std::string key = slotsKey(modulators);
		if ((fieldFocused() || graphChanging()) && key == m_slotsKey)
		{
			updateValues(modulators);
			fillSelects(modulators);
			fillGraphs();
		}
		else
		{
			m_slotsKey = key;
			std::string rml;
			size_t firstEmpty = 8;
			for (size_t slot = 0; slot < 8; ++slot)
			{
				const Json& modulator = slot < modulators.size() ? modulators.at(slot) : Json();
				if (m_only != 0 && (modulator.is_null() || modulator.at("id") != m_only))
					continue;
				if (modulator.is_null() && firstEmpty == 8)
					firstEmpty = slot;
				rml += slotRml(slot, modulator, slot == firstEmpty);
			}
			if (m_slots->GetInnerRML() != rml)
				m_slots->SetInnerRML(rml);
			fillSelects(modulators);
			fillGraphs();
		}
		showSources();
		showValues();
		requestValues();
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

	void ModulatorsPanel::fillGraphs()
	{
		if (!m_slots)
			return;
		Rml::ElementList graphs;
		m_slots->QuerySelectorAll(graphs, "modulator-graph");
		for (Rml::Element* element : graphs)
		{
			auto* graph = dynamic_cast<ModulatorGraph*>(element);
			if (graph == nullptr)
				continue;
			const uint64_t id = idOf(*element);
			const Json* modulator = modulatorById(id);
			if (modulator == nullptr)
				continue;
			graph->setSnapToGrid(m_snapToGrid);
			graph->setGridLines(m_gridLines);
			graph->setModulator(*modulator,
				[this, id, alive = std::weak_ptr<bool>(m_alive)](const engine::Json& parameters, int gesture)
				{
					if (alive.expired())
						return;
					// A press and its drag are one undo step, as a value field's are.
					Json command = parameters;
					command["modulator"] = id;
					sendStepped(gesture, m_steps + "modulator " + std::to_string(id) + " graph",
						"undo.changeModulatorParameter", "modulator.set", std::move(command));
				});
		}
	}

	void ModulatorsPanel::applyEditorOptions(const Rml::Element* clicked)
	{
		if (!m_slots)
			return;
		// Snap to Grid and Grid Resolution are the panel's, not a slot's: every editor shows the state that a click
		// changed, so all of their buttons and fields follow it, not only the one clicked. A button that was clicked
		// shows it itself once its own click is through, which would turn it back if it were set here as well.
		Rml::ElementList buttons;
		m_slots->QuerySelectorAll(buttons, "button[action=graphSnap]");
		for (Rml::Element* button : buttons)
			if (button != clicked)
				setChecked(*button, m_snapToGrid);
		Rml::ElementList fields;
		m_slots->QuerySelectorAll(fields, "valuefield[action=gridResolution]");
		for (Rml::Element* field : fields)
			field->SetAttribute("value", std::to_string(m_gridLines));
		Rml::ElementList graphs;
		m_slots->QuerySelectorAll(graphs, "modulator-graph");
		for (Rml::Element* element : graphs)
			if (auto* graph = dynamic_cast<ModulatorGraph*>(element))
			{
				graph->setSnapToGrid(m_snapToGrid);
				graph->setGridLines(m_gridLines);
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
						showConnection(*control, each);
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
		// A control panel's switch button names the bank that is active, and the apply button the other one, which a
		// click copies the settings to (pp. 1066, 1069).
		if (m_only != 0 && m_root)
			if (const Json* shown = modulatorById(m_only); shown != nullptr)
			{
				const bool settingsB = shown->value("settingsB", false);
				setText(m_root->QuerySelector("#modulator-switch-setting"),
					m_strings.text(settingsB ? "modulators.settingsB" : "modulators.settingsA"));
				setText(m_root->QuerySelector("#modulator-apply-compare"),
					m_strings.text(settingsB ? "modulators.applyToA" : "modulators.applyToB"));
			}
	}

	int ModulatorsPanel::slotOf(uint64_t modulator) const
	{
		for (size_t index = 0; index < m_modulators.size(); ++index)
			if (m_modulators.at(index).at("id") == modulator)
				return static_cast<int>(index);
		return -1;
	}

	int ModulatorsPanel::slotUnderMouse(const Rml::Event& event) const
	{
		const Rml::Context* context = m_root ? m_root->GetContext() : nullptr;
		if (context == nullptr || !m_slots)
			return -1;
		// The modulator that a drag takes stays where it is, so the element under the mouse is the one it is over.
		const Rml::Element* over =
			context->GetElementAtPoint({event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)});
		for (; over != nullptr && over != m_slots.get(); over = over->GetParentNode())
			if (over->IsClassSet("modulator-slot"))
				return over->GetAttribute<int>("data-slot", -1);
		return -1;
	}

	bool ModulatorsPanel::outsidePanel(const Rml::Event& event) const
	{
		const Rml::Context* context = m_root ? m_root->GetContext() : nullptr;
		if (context == nullptr || !m_root)
			return false;
		Rml::Element* over =
			context->GetElementAtPoint({event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)});
		return over == nullptr || !m_root->Contains(over);
	}

	void ModulatorsPanel::showDrop(int slot)
	{
		if (slot == m_dropSlot || !m_slots)
			return;
		m_dropSlot = slot;
		Rml::ElementList marked;
		m_slots->QuerySelectorAll(marked, ".modulator-slot.drop-target");
		for (Rml::Element* each : marked)
			each->SetClass("drop-target", false);
		if (slot < 0)
			return;
		if (Rml::Element* target =
				m_slots->QuerySelector(".modulator-slot[data-slot=\"" + std::to_string(slot) + "\"]"))
			target->SetClass("drop-target", true);
	}

	void ModulatorsPanel::drag(Rml::Element& target, const Rml::Event& event)
	{
		if (event == Rml::EventId::Dragstart)
		{
			// A modulator's type label takes it to another slot, or out of the panel (pp. 1072, 1077). A text field is
			// a drag element of its own, for its selection, so the name keeps the mouse.
			if (target.GetTagName() == "input")
				return;
			const Rml::Element* header =
				target.IsClassSet("modulator-header") ? &target : target.Closest(".modulator-header");
			m_dragModulator = header != nullptr ? idOf(*header) : 0;
			showDrop(-1);
			if (Rml::Element* modulator =
					m_dragModulator != 0 && header != nullptr ? header->Closest(".modulator") : nullptr)
				modulator->SetClass("dragging", true);
			return;
		}
		if (m_dragModulator == 0)
			return;
		const int over = slotUnderMouse(event);
		if (event == Rml::EventId::Drag)
		{
			showDrop(slotOf(m_dragModulator) == over ? -1 : over);
			return;
		}
		// The drag ends: the slot it let go on moves the modulator there, its connections staying, and a release
		// outside the panel removes it.
		const uint64_t modulator = std::exchange(m_dragModulator, 0);
		const bool outside = outsidePanel(event);
		showDrop(-1);
		if (Rml::Element* moved = m_slots ? m_slots->QuerySelector(".modulator.dragging") : nullptr)
			moved->SetClass("dragging", false);
		// A slot behind the last modulator moves it to the end, where it already is: a step that changes nothing
		// would come of a drop there, so the slot counts to the last modulator's.
		const int to = std::min(over, static_cast<int>(m_modulators.size()) - 1);
		if (over >= 0 && slotOf(modulator) != to)
			send("modulator.set", {{"modulator", modulator}, {"index", to}});
		else if (over < 0 && outside)
			send("modulator.remove", {{"modulator", modulator}});
	}

	const Json* ModulatorsPanel::modulatorById(uint64_t id) const
	{
		for (const Json& modulator : m_modulators)
			if (modulator.at("id").get<uint64_t>() == id)
				return &modulator;
		return nullptr;
	}

	uint64_t ModulatorsPanel::receivedChannel() const
	{
		// The channel whose MIDI activity lights the indicator (p. 1069): the trigger track's, which may be a MIDI
		// track, or the modulator's own as an instrument track. An audio track's own MIDI input says nothing of what
		// reaches the modulator, so it lights nothing.
		const Json* modulator = m_only == 0 ? nullptr : modulatorById(m_only);
		if (modulator == nullptr || m_project == nullptr)
			return 0;
		const uint64_t trigger = modulator->value("trigger", uint64_t{0});
		const Json* track = findIn(*m_project, "tracks", Json(trigger != 0 ? trigger : m_track));
		if (track == nullptr)
			return 0;
		const std::string type = track->value("type", std::string());
		if (trigger == 0 && type != "instrument" && type != "rackInstrument")
			return 0;
		return track->value("channel", uint64_t{0});
	}

	void ModulatorsPanel::showReceived()
	{
		if (m_only == 0 || !m_root)
			return;
		if (Rml::Element* indicator = m_root->QuerySelector("#modulator-received"))
			indicator->SetAttribute("channel", std::to_string(receivedChannel()));
	}

	void ModulatorsPanel::openPresetBrowser()
	{
		if (!m_presetBrowser || (m_only == 0 || modulatorById(m_only) == nullptr))
			return;
		fillPresetBrowser();
	}

	// What the browser lists: the presets of the modulator's type, which a click loads (p. 1069). The lists are
	// read again after every preset that a program or a click loaded, so the browser that is open shows none for a
	// moment, until the type's list arrives, and only then says that the type has no presets.
	void ModulatorsPanel::fillPresetBrowser()
	{
		const Json* modulator = m_only == 0 ? nullptr : modulatorById(m_only);
		if (!m_presetBrowser || modulator == nullptr)
			return;
		const std::string type = modulator->at("type").get<std::string>();
		const auto found = m_presets.find(type);
		std::string rml = R"(<div class="modulator-presets-title">)" +
			encode(m_strings.text("modulators.presetBrowser")) + R"(</div><div class="modulator-presets">)";
		size_t count = 0;
		if (found != m_presets.end())
			for (const Json& preset : found->second)
			{
				const std::string name = preset.at("name").get<std::string>();
				rml += R"(<button class="modulator-preset" action="browsePreset" data-name=")" + encode(name) +
					R"(" data-i18n-user="" title=")" + encode(m_strings.text("modulators.loadPresetTip")) + R"(">)" +
					encode(name);
				if (preset.value("default", false))
					rml += R"( <span class="modulator-preset-default">)" +
						encode(m_strings.text("modulators.defaultPresetMark")) + "</span>";
				rml += R"(</button>)";
				++count;
			}
		if (found != m_presets.end() && count == 0)
			rml +=
				R"(<div class="modulator-presets-none">)" + encode(m_strings.text("modulators.noPresets")) + "</div>";
		rml += R"(</div><div class="modulator-presets-buttons"><button action="closePresetBrowser">)" +
			encode(m_strings.text("common.close")) + R"(</button></div>)";
		m_presetBrowser->SetInnerRML(rml);
		m_presetBrowser->SetClass("open", true);
	}

	void ModulatorsPanel::closePresetBrowser()
	{
		if (m_presetBrowser)
			m_presetBrowser->SetClass("open", false);
	}

	void ModulatorsPanel::openFunctions(Rml::Element& anchor)
	{
		// The Functions menu of the modulator whose button this is (pp. 1065-1066): its presets are the ones read for
		// its type.
		m_menuFor = idOf(anchor);
		const Json* modulator = modulatorById(m_menuFor);
		if (!m_functions || modulator == nullptr)
			return;
		const std::string type = modulator->at("type").get<std::string>();
		const std::string name = modulator->at("name").get<std::string>();
		const auto text = [this](const char* id) { return encode(m_strings.text(id)); };
		std::string rml;
		const auto item = [&](const char* action, const char* textId, const char* tipId, bool enabled = true)
		{
			rml += R"(<menuitem action=")";
			rml += action;
			rml += R"(" title=")";
			rml += text(tipId);
			rml += enabled ? R"(">)" : R"(" disabled="">)";
			rml += text(textId);
			rml += R"(</menuitem>)";
		};
		item("remove", "modulators.remove", "modulators.removeTip");
		if (m_only == 0) // its control panel closes with it
		{
			rml += R"(<menuitem submenu="replace">)" + text("modulators.replace") + "<menu>";
			for (const Json& each : m_types)
			{
				rml += R"(<menuitem action="replace" data-type=")";
				rml += encode(each.at("id").get<std::string>());
				rml += R"(">)";
				rml += encode(each.at("name").get<std::string>());
				rml += R"(</menuitem>)";
			}
			rml += "</menu></menuitem>";
		}
		item("duplicate", "modulators.duplicate", "modulators.duplicateTip", m_modulators.size() < 8);
		rml += R"(<menuitem submenu="move">)" + text("modulators.move") + "<menu>";
		for (size_t slot = 0; slot < m_modulators.size(); ++slot)
		{
			rml += R"(<menuitem action="move" data-index=")";
			rml += std::to_string(slot);
			rml += m_modulators.at(slot).at("id") == m_menuFor ? R"(" disabled="">)" : R"(">)";
			rml += localizedRml(m_strings, "modulators.slotName",
				{{"number", std::to_string(slot + 1)}, {"name", m_modulators.at(slot).at("name").get<std::string>()}});
			rml += R"(</menuitem>)";
		}
		rml += R"(</menu></menuitem><menuseparator/><menuitem action="copySettings">)";
		rml += localizedRml(m_strings, "modulators.copySettings", {{"name", name}});
		rml += R"(</menuitem><menuitem action="pasteSettings")";
		rml += copiedSettings().value("type", std::string()) == type ? ">" : R"( disabled="">)";
		rml += localizedRml(m_strings, "modulators.pasteSettings", {{"name", name}});
		rml += R"(</menuitem><menuseparator/>)";
		item("savePreset", "modulators.savePreset", "modulators.savePresetTip");
		item("saveDefaultPreset", "modulators.saveDefaultPreset", "modulators.saveDefaultPresetTip");
		item("resetDefaultPreset", "modulators.resetDefaultPreset", "modulators.resetDefaultPresetTip");
		item("removeDefaultPreset", "modulators.removeDefaultPreset", "modulators.removeDefaultPresetTip");
		if (const auto found = m_presets.find(type); found != m_presets.end() && !found->second.empty())
		{
			rml += R"(<menuseparator/>)";
			for (const Json& preset : found->second)
			{
				const std::string preserved = encode(preset.at("name").get<std::string>());
				rml += R"(<menuitem action="loadPreset" data-name=")";
				rml += preserved;
				rml += R"(">)";
				rml += preserved;
				rml += R"(</menuitem>)";
			}
		}
		// Switch to A Setting/Switch to B Setting and Apply Current Settings to A and B (p. 1066).
		rml += R"(<menuseparator/><menuitem action="compare" title=")";
		rml += text("modulators.switchSettingTip");
		rml += R"(">)";
		rml += text(modulator->at("settingsB").get<bool>() ? "modulators.switchToA" : "modulators.switchToB");
		rml += R"(</menuitem><menuitem action="applyCompare" title=")";
		rml += text("modulators.applyCompareTip");
		rml += R"(">)";
		rml += text("modulators.applyCompare");
		rml += R"(</menuitem>)";
		if (m_only == 0 && m_actions.openModulator)
		{
			rml += R"(<menuseparator/>)";
			item("openPanel", "modulators.openPanel", "modulators.openPanelTip");
		}
		m_functions->SetInnerRML(rml);
		openMenu(*m_functions.get(), {anchor.GetAbsoluteLeft(), anchor.GetAbsoluteTop() + anchor.GetOffsetHeight()});
	}

	void ModulatorsPanel::openDestinations(Rml::Element& anchor, uint64_t modulator, uint64_t connection)
	{
		if (!m_destinationsMenu)
			return;
		m_learnFor = modulator;
		m_learnConnection = connection;
		m_offered = m_destinations;
		for (Json& each : modulatorDestinations(m_strings, m_types, m_modulators, modulator))
			m_offered.push_back(std::move(each));
		std::string rml;
		// A connection's list has Learn Parameter (p. 1072); for a new one learn mode is on already (p. 1066).
		if (connection != 0)
			rml += R"(<menuitem action="learnDestination">)" + encode(m_strings.text("modulators.learn")) +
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
		m_destinationsMenu->SetInnerRML(rml);
		openMenu(
			*m_destinationsMenu.get(), {anchor.GetAbsoluteLeft(), anchor.GetAbsoluteTop() + anchor.GetOffsetHeight()});
	}

	void ModulatorsPanel::learn(bool on)
	{
		if (on)
			m_learn.start(m_track, [this](const Json& target) { assign(target); });
		else
			m_learn.stop();
		Rml::ElementList buttons;
		if (m_slots)
			m_slots->QuerySelectorAll(buttons, ".modulator-add-connection, .connection-target");
		for (Rml::Element* button : buttons)
		{
			const Rml::Element* row = button->Closest("[data-connection]");
			const uint64_t connection = row == nullptr ? 0 : row->GetAttribute<uint64_t>("data-connection", 0);
			setClass(button, "checked", on && idOf(*button) == m_learnFor && connection == m_learnConnection);
		}
	}

	void ModulatorsPanel::assign(const Json& target)
	{
		learn(false);
		if (m_learnConnection != 0)
			send("modulator.setConnection", {{"connection", m_learnConnection}, {"target", target}});
		else
			send("modulator.connect", {{"modulator", m_learnFor}, {"target", target}, {"depth", 1.0}});
	}

	void ModulatorsPanel::openDestination(uint64_t connection)
	{
		for (const Json& modulator : m_modulators)
			for (const Json& each : modulator.at("connections"))
			{
				if (each.at("id") != connection)
					continue;
				const Json& target = each.at("target");
				const std::string type = target.at("type").get<std::string>();
				if (type == "plugin" && m_actions.openEffect)
					m_actions.openEffect(m_track, target.at("slot").get<uint64_t>());
				else if (type == "modulator" && m_actions.openModulator)
					m_actions.openModulator(m_track, target.at("modulator").get<uint64_t>());
				else if (const auto channel = m_trackChannels.find(m_track);
					type == "instrument" && m_actions.openInstrument && channel != m_trackChannels.end())
					m_actions.openInstrument(channel->second);
				return;
			}
	}

	void ModulatorsPanel::showSources()
	{
		m_sources.clear();
		std::vector<uint64_t> channels;
		Rml::ElementList rows;
		if (m_slots)
			m_slots->QuerySelectorAll(rows, ".sidechain-source");
		for (Rml::Element* row : rows)
		{
			const Json* modulator = modulatorById(idOf(*row));
			const auto index = row->GetAttribute<size_t>("data-index", 0);
			if (modulator == nullptr || index >= modulator->at("sideChain").size())
				continue;
			const auto channel = modulator->at("sideChain").at(index).at("channel").get<uint64_t>();
			const auto type = m_channelTypes.find(channel);
			const std::string id = type == m_channelTypes.end() ? std::string() : "trackType." + type->second.second;
			setText(row->QuerySelector(".sidechain-type"), id.empty() ? id : m_strings.text(id));
			if (Rml::Element* meter = row->QuerySelector(".sidechain-meter"))
			{
				m_sources.emplace_back(meter->GetObserverPtr(), channel);
				channels.push_back(channel);
			}
		}
		if (m_sources.empty())
		{
			m_meterWatch.reset(); // it keeps the shell stepping once a frame, so only while there are meters
			m_meterChannels.reset();
			return;
		}
		if (!m_meterWatch)
		{
			m_meterChannels = m_meters.show(); // before the watch, so that the reader reads first
			m_meterWatch = m_binding.watch<std::vector<std::string>>(
				m_root.get(), [this] { return readMeters(); },
				[this](const std::vector<std::string>& levels) { showMeters(levels); });
		}
		*m_meterChannels = channels;
		showMeters(readMeters()); // the watch shows only what changes
	}

	std::vector<std::string> ModulatorsPanel::readMeters() const
	{
		std::vector<std::string> levels;
		for (const auto& source : m_sources)
		{
			const engine::LevelReading* level = m_meters.level(source.second);
			float peak = 0.0F;
			for (int channel = 0; level != nullptr && channel < level->channels; ++channel)
				peak = std::max(peak, level->peak.at(static_cast<size_t>(channel)));
			levels.push_back(meterValue(peak));
		}
		return levels;
	}

	void ModulatorsPanel::showMeters(const std::vector<std::string>& levels)
	{
		for (size_t i = 0; i < levels.size() && i < m_sources.size(); ++i)
			if (Rml::Element* meter = m_sources[i].first.get())
				meter->SetAttribute("value", levels[i]);
	}

	void ModulatorsPanel::ProcessEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		if (event == Rml::EventId::Dragstart || event == Rml::EventId::Drag || event == Rml::EventId::Dragend)
		{
			drag(*const_cast<Rml::Element*>(target), event);
			return;
		}
		const Rml::Element* actor = withAttribute(target, "action");
		if (actor == nullptr)
			return;
		if (event == Rml::EventId::Click)
		{
			const auto name = actor->GetAttribute<Rml::String>("action", "");
			if (name == "functions")
			{
				openFunctions(*const_cast<Rml::Element*>(actor));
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
		if (changeConnection(m_binding, m_strings, m_steps, m_modulators, target, event, answered()))
			return;
		if (name == "keep")
		{
			m_keep = !target.HasAttribute("checked"); // the button checks itself after the click
			if (m_followed != 0)
				m_track = m_followed;
			learn(false);
			request();
			m_destinationsKey.clear();
			if (m_project != nullptr)
			{
				fillTracks(*m_project);
				fillDestinations(*m_project);
			}
			showAutomation();
		}
		else if (name == "track")
		{
			const uint64_t chosen = std::strtoull(event.GetParameter<Rml::String>("value", "0").c_str(), nullptr, 10);
			// A fill of the list with the shown track sends the same change: not a choice.
			if (chosen != 0)
				showTrack(chosen);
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
				{{"description", m_strings.text("undo.bypassAllModulators")}, {"commands", std::move(commands)}});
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
		else if (name == "reverseSteps" || name == "shiftLeft" || name == "shiftRight")
		{
			if (name == "reverseSteps")
				reverseLevels(modulator);
			else
				shiftLevels(modulator, name == "shiftLeft" ? -1 : 1);
		}
		else if (name == "graphSnap")
		{
			// The button checks itself after the click, so what it shows now is the state before it.
			m_snapToGrid = !target.HasAttribute("checked");
			applyEditorOptions(&target);
		}
		else if (name == "curveType")
		{
			applyCurveType(modulator, target.GetAttribute<Rml::String>("data-curve", ""));
		}
		else if (name == "read" || name == "write")
		{
			switchAutomation(target);
		}
		else if (name == "window")
		{
			if (m_actions.moveModulators)
				m_actions.moveModulators(!m_window);
		}
		else if (name == "compare" || name == "applyCompare")
		{
			const uint64_t id = m_only != 0 ? m_only : m_menuFor;
			if (id != 0)
				send(name == "compare" ? "modulator.compare" : "modulator.applyCompare", {{"modulator", id}});
		}
		else if (name == "openPanel")
		{
			m_actions.openModulator(m_track, m_menuFor);
		}
		else if (name == "replace")
		{
			// The modulator goes with its settings and connections, and one of the type takes its place (p. 1065).
			size_t index = 0;
			while (index < m_modulators.size() && m_modulators.at(index).at("id") != m_menuFor)
				++index;
			const Json type = target.GetAttribute<Rml::String>("data-type", "");
			send("history.transaction",
				{{"description", m_strings.text("undo.replaceModulator")},
					{"commands",
						Json::array({Json{{"command", "modulator.remove"}, {"parameters", {{"modulator", m_menuFor}}}},
							Json{{"command", "modulator.add"},
								{"parameters", {{"track", m_track}, {"type", type}, {"index", index}}}}})}});
		}
		else if (name == "move")
		{
			send("modulator.set", {{"modulator", m_menuFor}, {"index", target.GetAttribute<int>("data-index", 0)}});
		}
		else if (name == "copySettings")
		{
			if (const Json* copied = modulatorById(m_menuFor); copied != nullptr)
				copiedSettings() = {{"type", copied->at("type")}, {"settings", settingsOf(*copied)}};
		}
		else if (name == "pasteSettings")
		{
			const Json* to = modulatorById(m_menuFor);
			if (to == nullptr || copiedSettings().value("type", Json()) != to->at("type"))
				return;
			Json parameters = copiedSettings().at("settings");
			parameters["modulator"] = m_menuFor;
			send("modulator.set", std::move(parameters));
		}
		else if (name == "duplicate")
		{
			send("modulator.add", {{"copy", m_menuFor}});
		}
		else if (name == "previousProgram" || name == "nextProgram")
		{
			const uint64_t id = m_only != 0 ? m_only : m_menuFor;
			if (id != 0)
				send("modulator.stepPreset", {{"modulator", id}, {"direction", name == "nextProgram" ? 1 : -1}});
		}
		else if (name == "presetBrowser")
		{
			openPresetBrowser();
		}
		else if (name == "closePresetBrowser")
		{
			closePresetBrowser();
		}
		else if (name == "browsePreset")
		{
			const uint64_t id = m_only != 0 ? m_only : m_menuFor;
			closePresetBrowser();
			if (id != 0)
				send("modulator.loadPreset",
					{{"modulator", id}, {"name", target.GetAttribute<Rml::String>("data-name", "")}});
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
		else if (name == "addConnection")
		{
			// Learn mode is on until a destination is chosen or moved; another click cancels it (p. 1066).
			const bool cancel = m_learn.active() && m_learnFor == modulator && m_learnConnection == 0;
			if (!cancel)
				openDestinations(target, modulator, 0);
			learn(!cancel);
		}
		else if (name == "changeDestination" || name == "openDestination")
		{
			const Rml::Element* row = withAttribute(&target, "data-connection");
			const uint64_t connection = row == nullptr ? 0 : row->GetAttribute<uint64_t>("data-connection", 0);
			if (name == "openDestination")
			{
				openDestination(connection);
				return;
			}
			learn(false);
			openDestinations(target, modulator, connection);
		}
		else if (name == "learnDestination")
		{
			learn(true);
		}
		else if (name == "destination")
		{
			const auto index = target.GetAttribute<size_t>("data-index", 0);
			if (index < m_offered.size())
				assign(m_offered.at(index).at("target"));
		}
		else if (name == "sidechainEdit")
		{
			const Json* shown = modulatorById(modulator);
			const Rml::Element* row = withAttribute(&target, "data-index");
			const size_t index = row == nullptr ? 0 : row->GetAttribute<size_t>("data-index", 0);
			if (shown == nullptr || index >= shown->at("sideChain").size())
				return;
			const auto source = m_channelTypes.find(shown->at("sideChain").at(index).at("channel").get<uint64_t>());
			if (source != m_channelTypes.end())
				m_actions.editChannel(source->second.first);
		}
	}

	void ModulatorsPanel::change(Rml::Element& target, const Rml::Event& event)
	{
		const auto name = target.GetAttribute<Rml::String>("action", "");
		const uint64_t modulator = idOf(target);
		const int gesture = event.GetParameter<int>("gesture", 0);
		if (changeConnection(m_binding, m_strings, m_steps, m_modulators, target, event, answered()))
			return;
		if (name == "value")
		{
			changeValue(target, event);
		}
		else if (name == "parameter")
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
				const Json moved = {{"type", "modulator"}, {"modulator", modulator}, {"parameter", key}};
				if (m_learn.active() && modulator != m_learnFor)
					assign(moved);
				if (m_connections != nullptr) // a control panel's, whose learn mode takes this modulator's
					m_connections->moved(moved);
				// A drag, wheel turns or held arrow keys are one undo step (the change's gesture), as in the insert
				// rack.
				sendStepped(gesture, m_steps + "modulator " + std::to_string(modulator) + " parameter " + key,
					"undo.changeModulatorParameter", "modulator.set",
					{{"modulator", modulator}, {"parameters", {{key, value}}}});
			}
		}
		else if (name == "gridResolution")
		{
			// A Shaper's Grid Resolution: the lines that the envelope's nodes snap to (p. 1055).
			const auto lines = static_cast<int>(std::lround(event.GetParameter<double>("value", 0.0)));
			m_gridLines = std::clamp(lines, 0, 16);
			applyEditorOptions();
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
			sendStepped(gesture, what, "undo.changeSideChainInput", "modulator.set",
				{{"modulator", id}, {"sideChain", std::move(sideChain)}});
		}
		else if (name == "track" || name == "rename")
		{
			action(target, event);
		}
	}

}
