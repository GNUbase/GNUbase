// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/controlroompanel.h"

#include "ui/localization.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		std::string encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}

		// A channel the panel shows a section for: the control room channel (room, number 0), the phones and a cue
		// channel, by the cue mix's slot.
		struct Revealed
		{
			std::string type;
			int number = 0;
			std::string room; // the section's room attribute: room, phones1, cue3
		};

		// A cue mix of the project, which the panel shows a section for and lists as a source.
		struct Cue
		{
			int slot = 0;
			std::string name;
		};

		// One of the Channels section's solos (reference manual pp. 524-525), and the speakers it solos: whether the
		// main mix has them says whether its switch is enabled.
		struct Solo
		{
			const char* field;
			std::vector<const char*> speakers;
		};

		const std::array<Solo, 6>& solos()
		{
			static const std::array<Solo, 6> list{{
				{"soloLeftRight", {"L", "R"}},
				{"soloFront", {"M", "L", "R", "C"}},
				{"soloSurround", {"Ls", "Rs", "Cs", "Sl", "Sr", "Tfl", "Tfr", "Tbl", "Tbr", "Tsl", "Tsr"}},
				{"soloCenter", {"M", "L", "R", "C"}},
				{"soloSurroundFront", {"Ls", "Rs", "Cs", "Sl", "Sr", "Tfl", "Tfr", "Tbl", "Tbr", "Tsl", "Tsr"}},
				{"soloLfe", {"LFE"}},
			}};
			return list;
		}

		// The text of a control room string id, which the Control Room window shows too.
		std::string text(const StringTable& strings, const std::string& id)
		{
			return encode(strings.text(id));
		}

		// The state of the channel that a control names, as the panel shows it, or nullptr while it has none of it.
		const Json* channelState(const Json& room, const std::string& type, int number)
		{
			if (type == "room")
				return &room;
			const auto list = room.find(type == "phones" ? "phones" : "cues");
			if (list == room.end())
				return nullptr;
			if (type == "phones")
			{
				if (!list->is_array() || number < 1 || static_cast<size_t>(number) > list->size())
					return nullptr;
				return &(*list)[number - 1];
			}
			if (!list->is_object())
				return nullptr;
			const auto found = list->find(std::to_string(number));
			return found == list->end() ? nullptr : &*found;
		}

		// What a control names: the channel's type and number and the field, as the Control Room window's controls do.
		std::string target(const Revealed& channel, const std::string& field)
		{
			return R"( room-type=")" + channel.type + R"(" room-number=")" + std::to_string(channel.number) +
				R"(" room-field=")" + field + "\"";
		}

		std::string toggle(
			const StringTable& strings, const Revealed& channel, const std::string& field, bool disabled = false)
		{
			const std::string tip = field == "on" ? "on" : field + "Tip";
			return R"(<button type="toggle" class="toggle text")" + target(channel, field) +
				(disabled ? R"( disabled="")" : std::string()) + R"( title=")" + text(strings, "controlRoom." + tip) +
				R"(">)" + text(strings, "controlRoom." + field) + "</button>";
		}

		std::string option(const std::string& value, const std::string& label, bool user)
		{
			return R"(<option value=")" + value + "\"" + (user ? R"( data-i18n-user="")" : "") + ">" + label +
				"</option>";
		}

		std::string level(const StringTable& strings, const Revealed& channel, const std::string& field,
			const std::string& label, float reference)
		{
			return R"(<div class="room-panel-row"><span class="room-panel-label">)" +
				text(strings, "controlRoom." + label) + R"(</span><valuefield)" + target(channel, field) +
				R"( min="-144" max="6" step="0.5" decimals="1" default=")" + widgets::format(reference) +
				R"(" unit=")" + text(strings, "controlRoom.decibels") + R"(" title=")" +
				text(strings, "controlRoom." + label) + R"("/></div>)";
		}

		// The project's cue mixes, in slot order.
		std::vector<Cue> cueMixes(const Json& project)
		{
			std::vector<Cue> list;
			if (const auto cues = project.find("cueMixes"); cues != project.end() && cues->is_array())
				for (const Json& cue : *cues)
					list.push_back({cue.value("slot", 0), cue.value("name", std::string())});
			return list;
		}

		// A channel's sources: the main mix, the project's cue mixes and the external inputs (p. 523), by name.
		std::vector<std::pair<std::string, std::string>> sources(const Json& room, const std::vector<Cue>& cues)
		{
			std::vector<std::pair<std::string, std::string>> list;
			list.emplace_back("mix", std::string());
			for (const Cue& cue : cues)
				list.emplace_back("cue" + std::to_string(cue.slot), cue.name);
			if (const auto externals = room.find("externals"); externals != room.end() && externals->is_array())
			{
				int number = 0;
				for (const Json& external : *externals)
					list.emplace_back("external" + std::to_string(++number), external.value("name", std::string()));
			}
			return list;
		}

		// A channel's source, with its signal indicator beside it, which lights while the source sends signal
		// (pp. 524, 526).
		std::string source(const StringTable& strings, const Revealed& channel, const std::string& current,
			const std::vector<std::pair<std::string, std::string>>& list)
		{
			std::string options;
			bool found = false;
			for (const auto& [value, name] : list)
			{
				options +=
					option(value, value == "mix" ? text(strings, "controlRoom.mix") : encode(name), value != "mix");
				found = found || value == current;
			}
			if (!found && !current.empty())
			{
				// A source that is gone stays listed, as the Control Room window keeps it.
				const size_t digits = current.find_first_of("0123456789");
				const std::string id = "controlRoom.missing." + current.substr(0, digits);
				options += option(current, encode(strings.text(id, {{"number", current.substr(digits)}})), false);
			}
			return R"(<div class="room-panel-row"><select)" + target(channel, "source") + R"( title=")" +
				text(strings, "controlRoom.source") + R"(">)" + options +
				R"(</select><span class="event-indicator" room-indicator="source"/></div>)";
		}

		bool has(const std::vector<std::string>& speakers, const std::vector<const char*>& names)
		{
			return std::any_of(names.begin(), names.end(), [&speakers](const char* name)
				{ return std::find(speakers.begin(), speakers.end(), name) != speakers.end(); });
		}

		// The main mix bus's speakers, which the Channels section displays (p. 524).
		std::vector<std::string> mainMixSpeakers(const Json& project)
		{
			if (const auto busses = project.find("busses"); busses != project.end() && busses->is_array())
				for (const Json& bus : *busses)
					if (bus.value("mainMix", false))
						return bus.value("speakers", std::vector<std::string>{});
			return {};
		}

		// The control room channel's signal meter, whose readings come as controlRoom.meters (p. 527).
		constexpr const char* g_meter =
			R"(<meter class="room-panel-meter" room-meter="" min="-60" max="6" value="-60" peak="-60" rms="-60"/>)";

		std::string channelSection(const StringTable& strings, const Revealed& channel, const std::string& title,
			bool user, const Json& state, const std::vector<std::pair<std::string, std::string>>& list, float reference)
		{
			std::string rml = R"(<div class="room-panel-section" room=")" + channel.room +
				R"("><div class="room-panel-title")" + (user ? R"( data-i18n-user="")" : "") + ">" + title + "</div>";
			rml += R"(<div class="room-panel-row">)" + toggle(strings, channel, "on");
			if (channel.type == "room")
				rml += toggle(strings, channel, "dim");
			// A cue channel takes the talkback and the metronome's click, the other channels listen and click instead
			// (p. 524).
			if (channel.type == "cue")
				rml += toggle(strings, channel, "talkback") + toggle(strings, channel, "click");
			else
				rml += toggle(strings, channel, "listen") + toggle(strings, channel, "click");
			rml += "</div>";
			rml += source(strings, channel, state.value("source", std::string()), list);
			rml += level(strings, channel, "level", "level", reference);
			return rml + "</div>";
		}
	}

	ControlRoomPanel::ControlRoomPanel(EngineBinding& binding, const StringTable& strings, Rml::Element& element)
		: m_binding(binding), m_strings(strings)
	{
		element.SetInnerRML(
			R"(<div id="control-room-panel" class="control-room-panel" data-i18n-help="help.dialog.controlRoom")"
			R"( help-link="control-room.md"><div id="room-panel-off" class="room-panel-off"><span>)" +
			text(strings, "controlRoom.disabled") +
			R"(</span><button id="room-panel-enable" class="panel-button" title=")" +
			text(strings, "controlRoom.enable") + R"(">)" + text(strings, "controlRoom.enable") +
			R"(</button></div><div id="room-panel-sections"/><div id="room-panel-message" class="room-panel-message"/></div>)");
		m_root = element.QuerySelector("#control-room-panel")->GetObserverPtr();
		localize(element, m_strings); // the panel's help text (#1869)
		m_root->AddEventListener(Rml::EventId::Change, this);
		m_root->AddEventListener(Rml::EventId::Click, this);
		m_root->AddEventListener("gestureend", this);
		// The control room comes with every change of it, which carries all of it; the project only for the cue mixes
		// and the main mix's speakers, which come and go with these.
		m_subscriptions.push_back(m_binding.on("controlRoom.changed",
			[this](const engine::Event& event)
			{
				m_room = event.data;
				show();
			}));
		for (const char* event :
			{"cue.added", "cue.changed", "cue.removed", "bus.added", "bus.changed", "bus.removed", "project.reset"})
			m_subscriptions.push_back(m_binding.on(event, [this](const engine::Event&) { readProject(); }));
		// controlRoom.meters announces the readings themselves: the control room channel's meter and the sources'.
		m_subscriptions.push_back(
			m_binding.on("controlRoom.meters", [this](const engine::Event& event) { showMeters(event.data); }));
		readProject();
		askRoom();
	}

	ControlRoomPanel::~ControlRoomPanel()
	{
		*m_alive = false;
		if (!m_root)
			return;
		m_root->RemoveEventListener(Rml::EventId::Change, this);
		m_root->RemoveEventListener(Rml::EventId::Click, this);
		m_root->RemoveEventListener("gestureend", this);
	}

	void ControlRoomPanel::readProject()
	{
		if (!m_root)
			return;
		m_binding.projectReads().read(
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& project)
			{
				if (alive.expired() || !project.ok())
					return;
				m_project = project.value;
				show();
			});
	}

	void ControlRoomPanel::askRoom()
	{
		if (!m_root)
			return;
		m_binding.send("controlRoom.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& room)
			{
				if (alive.expired() || !room.ok())
					return;
				m_room = room.value;
				show();
			});
	}

	void ControlRoomPanel::show()
	{
		if (!m_root)
			return;
		const Json& room = m_room;
		const Json& project = m_project;
		const bool enabled = room.value("enabled", false);
		m_root->SetClass("disabled", !enabled);
		if (Rml::Element* off = m_root->GetElementById("room-panel-off"))
			off->SetClass("hidden", enabled);
		const std::vector<Cue> cues = cueMixes(project);
		const auto list = sources(room, cues);
		const float reference = static_cast<float>(room.value("referenceLevel", 0.0));
		// The control room channel (pp. 526-527): its switches, its source, its level, the monitor it plays on and its
		// signal meter.
		const Revealed channel{"room", 0, "room"};
		std::string markup =
			channelSection(m_strings, channel, text(m_strings, "controlRoom.channel"), false, room, list, reference);
		if (const auto monitors = room.find("monitors");
			monitors != room.end() && monitors->is_array() && !monitors->empty())
		{
			std::string options;
			for (size_t i = 1; i <= monitors->size(); ++i)
				options += option(std::to_string(i), encode((*monitors)[i - 1].value("name", std::string())), true);
			markup +=
				R"(<div class="room-panel-section" room="monitors"><div class="room-panel-row"><span class="room-panel-label">)" +
				text(m_strings, "controlRoom.monitor") + R"(</span><select)" + target(channel, "monitor") +
				R"( title=")" + text(m_strings, "controlRoom.monitor") + R"(">)" + options + "</select></div></div>";
		}
		markup += g_meter;
		// The Channels section: the main mix's speakers, and the solos that listen to them (pp. 524-525), off for the
		// speakers the main mix lacks.
		const std::vector<std::string> speakers = mainMixSpeakers(project);
		markup += R"(<div class="room-panel-section" room="speakers"><div class="room-panel-title">)" +
			text(m_strings, "controlRoom.channels") + R"(</div><div class="room-panel-row room-panel-speakers">)";
		for (const std::string& speaker : speakers)
			markup += R"(<span class="room-panel-speaker" speaker=")" + encode(speaker) + R"(" data-i18n-user="">)" +
				encode(speaker) + "</span>";
		markup += R"(</div><div class="room-panel-row">)";
		for (const Solo& solo : solos())
			markup += toggle(m_strings, channel, solo.field, !has(speakers, solo.speakers));
		markup += "</div></div>";
		// The phones and the project's cue channels (pp. 526-528).
		if (const auto phones = room.find("phones"); phones != room.end() && phones->is_array() && !phones->empty())
		{
			const Revealed shown{"phones", 1, "phones1"};
			markup += channelSection(m_strings, shown, encode((*phones)[0].value("name", std::string())), true,
				(*phones)[0], list, reference);
		}
		const auto states = room.find("cues");
		for (const Cue& cue : cues)
		{
			if (states == room.end() || !states->is_object())
				break;
			const auto found = states->find(std::to_string(cue.slot));
			if (found == states->end())
				continue;
			const Revealed shown{"cue", cue.slot, "cue" + std::to_string(cue.slot)};
			markup += channelSection(m_strings, shown, encode(cue.name), true, *found, list, 0.0F);
		}
		showMarkup(markup);
	}

	void ControlRoomPanel::showMarkup(const std::string& markup)
	{
		if (!m_root)
			return;
		if (markup != m_shown)
		{
			if (Rml::Element* sections = m_root->GetElementById("room-panel-sections"))
				sections->SetInnerRML(markup);
			m_shown = markup;
		}
		// The controls show what the control room has: the switches lit and the lists and levels on their values.
		m_showing = true;
		Rml::ElementList controls;
		m_root->QuerySelectorAll(controls, "[room-field]");
		for (Rml::Element* control : controls)
		{
			const auto type = control->GetAttribute<Rml::String>("room-type", "");
			const auto field = control->GetAttribute<Rml::String>("room-field", "");
			const int number = control->GetAttribute<int>("room-number", 0);
			const Json* state = channelState(m_room, type, number);
			if (state == nullptr)
				continue;
			const Json value = state->contains(field) ? state->at(field) : Json();
			if (control->GetTagName() == "button")
			{
				if (value.is_boolean() && value.get<bool>())
					control->SetAttribute("checked", "");
				else
					control->RemoveAttribute("checked");
			}
			else if (auto* list = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(control))
			{
				if (value.is_string())
					list->SetValue(Rml::String(value.get<std::string>()));
				else if (value.is_number())
					list->SetValue(widgets::format(static_cast<float>(value.get<double>())));
			}
			else if (value.is_number())
			{
				control->SetAttribute("value", widgets::format(static_cast<float>(value.get<double>())));
			}
		}
		m_showing = false;
	}

	void ControlRoomPanel::showMeters(const Json& readings)
	{
		if (!m_root || !readings.is_object())
			return;
		// The control room channel's meter shows its loudest channel, as the Control Room window's does (p. 527).
		const auto loudest = [&readings](const char* name)
		{
			float top = -60.0F;
			const auto channel = readings.find("channel");
			if (channel == readings.end())
				return top;
			const auto values = channel->find(name);
			if (values == channel->end() || !values->is_array())
				return top;
			for (const Json& value : *values)
				if (value.is_number())
					top = std::max(top, static_cast<float>(value.get<double>()));
			return top;
		};
		if (Rml::Element* meter = m_root->QuerySelector("[room-meter]"))
		{
			meter->SetAttribute("value", widgets::format(loudest("peak")));
			meter->SetAttribute("peak", widgets::format(loudest("peakMax")));
			meter->SetAttribute("rms", widgets::format(loudest("rms")));
		}
		// A source's indicator lights while that source sends signal to the channel it is chosen on.
		Rml::ElementList selects;
		m_root->QuerySelectorAll(selects, "select[room-field=\"source\"]");
		for (const Rml::Element* select : selects)
		{
			Rml::Element* parent = select->GetParentNode();
			Rml::Element* indicator = parent == nullptr ? nullptr : parent->QuerySelector("[room-indicator]");
			if (indicator == nullptr)
				continue;
			const auto source = select->GetAttribute<Rml::String>("value", "");
			bool lit = false;
			if (const auto list = readings.find("sources"); list != readings.end() && list->is_array())
				for (const Json& each : *list)
					lit = lit ||
						(each.value("source", std::string()) == source && each.contains("peak") &&
							!each.at("peak").is_null());
			indicator->SetClass("lit", lit);
		}
	}

	void ControlRoomPanel::ProcessEvent(Rml::Event& event)
	{
		if (m_showing || !m_root)
			return;
		const Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		// The Enable button of the disabled panel's message.
		for (const Rml::Element* element = target; element != nullptr; element = element->GetParentNode())
			if (element->GetId() == "room-panel-enable")
			{
				if (event.GetType() == "click")
					send("controlRoom.set", {{"enabled", true}});
				return;
			}
		// The control belongs to a channel, as the Control Room window's controls name theirs; a value field's text
		// sends its changes from the field.
		const Rml::Element* control = target->HasAttribute("room-field") ? target : nullptr;
		if (control == nullptr)
			return;
		if (event == "gestureend")
		{
			// A level field's drag ends: its last step saves the change (p. 527).
			if (control->GetAttribute<Rml::String>("room-field", "") == "level")
				send("controlRoom.set", {{"save", true}});
			return;
		}
		if (!(event == Rml::EventId::Change))
			return;
		const auto field = control->GetAttribute<Rml::String>("room-field", "");
		const auto type = control->GetAttribute<Rml::String>("room-type", "");
		const int number = control->GetAttribute<int>("room-number", 0);
		Json parameters = Json::object();
		const bool levelField = control->GetTagName() == "valuefield";
		if (control->GetTagName() == "button")
		{
			parameters[field] = control->HasAttribute("checked");
		}
		else if (levelField)
		{
			parameters[field] = event.GetParameter<float>("value", 0.0F);
		}
		else if (const auto* list = rmlui_dynamic_cast<const Rml::ElementFormControlSelect*>(control))
		{
			const std::string chosen = Rml::String(list->GetValue());
			parameters[field] = field == "monitor" ? Json(std::strtol(chosen.c_str(), nullptr, 10)) : Json(chosen);
			// The lists showMarkup wrote sent their Change as it wrote them, while m_showing was set (SetInnerRML for
			// an option marked selected, else SetValue), so none follows the markup: a value the control room has
			// isn't a change either way.
			const Json* state = channelState(m_room, type, number);
			if (state != nullptr && state->value(field, Json()) == parameters[field])
				return;
		}
		else
		{
			return;
		}
		parameters["save"] = !levelField;
		if (type == "room")
		{
			send("controlRoom.set", parameters);
			return;
		}
		parameters["type"] = type;
		parameters["number"] = number;
		send("controlRoom.setChannel", parameters);
	}

	void ControlRoomPanel::send(const std::string& command, const Json& parameters)
	{
		m_binding.send(command, parameters,
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired())
					message(result.error);
			});
	}

	void ControlRoomPanel::message(const std::string& text)
	{
		if (!m_root)
			return;
		Rml::Element* shown = m_root->GetElementById("room-panel-message");
		if (shown == nullptr)
			return;
		// The themes color the message line itself while it shows a refused change, as the drum machine panel's does.
		shown->SetInnerRML(text.empty() ? std::string() : R"(<span data-i18n-user="">)" + encode(text) + "</span>");
		shown->SetClass("error", !text.empty());
	}
}
