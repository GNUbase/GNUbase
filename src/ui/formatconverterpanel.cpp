// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/formatconverterpanel.h"

#include "engine/document/serialize.h"
#include "ui/formatnames.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Factory.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		std::string attribute(const Rml::Element& element, const char* name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		void setText(Rml::Element& element, const std::string& text)
		{
			if (element.GetInnerRML() != Rml::StringUtilities::EncodeRml(text))
				widgets::showText(element, text);
		}

		void setFlag(Rml::Element& element, const char* name, bool on)
		{
			if (on == element.HasAttribute(name))
				return;
			if (on)
				element.SetAttribute(name, "");
			else
				element.RemoveAttribute(name);
		}

		// The kind of a speaker that a Solo Channel button takes (p. 834), or none for the front one's own name, which
		// the listens and the levels share.
		std::optional<engine::ConverterKind> soloKind(const std::string& key)
		{
			if (key == "converter.soloFront")
				return engine::ConverterKind::Front;
			if (key == "converter.soloSurround")
				return engine::ConverterKind::Surround;
			if (key == "converter.soloSide")
				return engine::ConverterKind::Side;
			if (key == "converter.soloTop")
				return engine::ConverterKind::Top;
			if (key == "converter.soloLfe")
				return engine::ConverterKind::Lfe;
			return std::nullopt;
		}

		// The levels of the channels a downmix folds (p. 834): the knob parm that sets each, and the kind of channel it
		// scales. The global gain scales every output channel, so it has no kind.
		struct Level
		{
			const char* key;
			double engine::FormatConverter::* member;
			std::optional<engine::ConverterKind> kind;
		};

		constexpr std::array<Level, 6> g_levels = {{
			{"centerLevel", &engine::FormatConverter::centerLevel, engine::ConverterKind::Center},
			{"lfeLevel", &engine::FormatConverter::lfeLevel, engine::ConverterKind::Lfe},
			{"surroundLevel", &engine::FormatConverter::surroundLevel, engine::ConverterKind::Surround},
			{"sideLevel", &engine::FormatConverter::sideLevel, engine::ConverterKind::Side},
			{"topLevel", &engine::FormatConverter::topLevel, engine::ConverterKind::Top},
			{"gain", &engine::FormatConverter::globalGain, std::nullopt},
		}};

		// The level that a channel.set key names, or null.
		const Level* levelOf(const std::string& key)
		{
			for (const Level& level : g_levels)
				if (key == level.key)
					return &level;
			return nullptr;
		}

		// Whether a format has a channel of a kind: a level that no channel of the downmix uses does nothing, so its
		// knob is disabled.
		bool hasKind(engine::ChannelFormat format, engine::ConverterKind kind)
		{
			const std::vector<engine::Speaker>& layout = engine::speakers(format);
			return std::any_of(layout.begin(), layout.end(),
				[kind](engine::Speaker speaker) { return engine::converterKind(speaker) == kind; });
		}

		// The name of the track that a channel plays: a channel has none of its own.
		std::string nameOf(const Json& project, uint64_t channel)
		{
			for (const Json& track : project.value("tracks", Json::array()))
				if (track.value("channel", uint64_t{0}) == channel)
					return track.value("name", std::string());
			return std::string();
		}

		// The names of the channels that are soloed or muted in a section, as channel.set takes them.
		Json namesOf(const engine::SpeakerStates& states, uint8_t flag)
		{
			Json names = Json::array();
			for (size_t s = 0; s < engine::g_speakerCount; ++s)
				if ((states.flags[s] & flag) != 0)
					names.push_back(engine::speakerName(static_cast<engine::Speaker>(s)));
			return names;
		}
	}

	FormatConverterPanel::FormatConverterPanel(
		EngineBinding& binding, const StringTable& strings, ProjectReads& reads, Rml::Element& root)
		: m_binding(binding), m_strings(strings), m_reads(reads), m_stepOwner(binding.stepOwner("format converter")),
		  m_root(root.GetObserverPtr()), m_changed(binding.on("channel.changed",
											 [this](const engine::Event& event)
											 {
												 takeChanged(event.data.value("channel", Json()));
												 fill();
											 })),
		  m_reset(binding.on("project.reset",
			  [this](const engine::Event&)
			  {
				  m_channel = 0;
				  m_channelData = Json();
				  m_input.reset();
				  m_output.reset();
				  m_stale = true;
				  fill();
			  }))
	{
		for (const Rml::EventId id : {Rml::EventId::Click, Rml::EventId::Change})
			root.AddEventListener(id, this, true);
	}

	FormatConverterPanel::~FormatConverterPanel()
	{
		*m_alive = false;
		if (m_root)
			for (const Rml::EventId id : {Rml::EventId::Click, Rml::EventId::Change})
				m_root->RemoveEventListener(id, this, true);
	}

	void FormatConverterPanel::show(uint64_t channel)
	{
		if (channel != m_channel)
		{
			m_channelData = Json();
			m_name.clear();
			m_input.reset();
			m_output.reset();
		}
		m_channel = channel;
		m_stale = true;
		m_reads.read(
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
				{
					takeChannel(result.value);
					fill();
				}
			});
	}

	void FormatConverterPanel::update(const engine::Json& project, uint64_t loads)
	{
		if (!m_stale && loads == m_loads)
			return;
		m_stale = false;
		m_loads = loads;
		// The read may be older than the channel.changed of a change the panel has: it gives the channel only
		// when the panel has none, and otherwise what a change of the converter never moves.
		if (m_channelData.is_object())
			takeDestination(project);
		else
			takeChannel(project);
		fill();
	}

	void FormatConverterPanel::takeChannel(const engine::Json& project)
	{
		m_channelData = Json();
		m_input.reset();
		m_output.reset();
		if (m_channel == 0)
			return;
		if (const auto channels = project.find("channels"); channels != project.end() && channels->is_array())
			for (const Json& each : *channels)
				if (each.at("id") == m_channel)
				{
					m_channelData = each;
					m_input = engine::formatFromName(each.value("format", std::string()));
					m_output = destinationFormatOf(project, each);
					m_name = nameOf(project, m_channel);
					return;
				}
	}

	void FormatConverterPanel::takeChanged(const engine::Json& channel)
	{
		if (!channel.is_object() || channel.value("id", uint64_t{0}) != m_channel)
			return;
		m_channelData = channel;
		// The converter's settings never move the channel, nor what it plays through, so its destination stays what
		// the last read of the project found.
		m_input = engine::formatFromName(channel.value("format", std::string()));
	}

	bool FormatConverterPanel::shows() const
	{
		// The panel has settings to show where the channel plays its converter: the routing's, or the one the channel
		// chose (p. 835). A bus has no converter in the project read, and no destination means none either.
		if (!m_channelData.is_object() || !m_channelData.contains("converter") || !m_input.has_value() ||
			!m_output.has_value())
			return false;
		const std::optional<engine::ChannelPanner> choice =
			engine::channelPannerFromName(m_channelData.value("channelPanner", std::string("panner")));
		return engine::channelPannerFor(*m_input, *m_output, choice.value_or(engine::ChannelPanner::Panner)) ==
			engine::Panner::Converter;
	}

	engine::FormatConverter FormatConverterPanel::settings() const
	{
		if (!m_channelData.is_object() || !m_channelData.contains("converter"))
			return engine::FormatConverter{};
		return engine::sectionsFromJson({{"converter", m_channelData.at("converter")}}).converter;
	}

	void FormatConverterPanel::fill()
	{
		if (!m_root)
			return;
		Rml::Element& root = *m_root.get();
		const bool shown = shows();
		root.SetClass("no-converter", !shown);
		// Which channel's converter the window shows, as a second double click gives it another one (p. 833).
		if (Rml::Element* name = root.QuerySelector("#converter-name"))
			setText(*name, m_name);
		if (!shown || m_channelData.is_null())
			return;
		// While a change waits for the engine, what the controls show stays ahead of it; update() fills again once it
		// went out.
		if (m_binding.sending(stepKey()))
		{
			m_stale = true;
			return;
		}
		if (!m_input.has_value() || !m_output.has_value())
			return;
		const engine::FormatConverter current = settings();
		const engine::ChannelFormat input = *m_input;
		const engine::ChannelFormat output = *m_output;
		// The configurations (p. 834): the channel's own format, and that of its destination, which its downmix plays
		// into (p. 835), in the names the mixer shows them by.
		if (Rml::Element* configuration = root.QuerySelector("#converter-input-configuration"))
			setText(*configuration, formatLabel(engine::formatName(input), m_strings));
		if (Rml::Element* configuration = root.QuerySelector("#converter-output-configuration"))
			setText(*configuration, formatLabel(engine::formatName(output), m_strings));
		buildSpeakers("inputs", input);
		buildSpeakers("outputs", output);
		fillSpeakers();
		// The levels and the switches. A knob without a channel of its kind in the channel's format does nothing, and
		// Lt/Rt and its phase shift go with a 5.1 mix into stereo (p. 835).
		const bool ltRt = engine::ltRtConversion(input, output);
		Rml::ElementList controls;
		root.QuerySelectorAll(controls, ".converter-section [param]");
		for (Rml::Element* control : controls)
		{
			const std::string param = attribute(*control, "param");
			if (param == "converter.soloFront" || param == "converter.soloSurround" || param == "converter.soloSide" ||
				param == "converter.soloTop" || param == "converter.soloLfe")
			{
				const std::optional<engine::ConverterKind> kind = soloKind(param);
				bool on = false;
				if (kind == engine::ConverterKind::Front)
					on = current.soloFront;
				else if (kind == engine::ConverterKind::Surround)
					on = current.soloSurround;
				else if (kind == engine::ConverterKind::Side)
					on = current.soloSide;
				else if (kind == engine::ConverterKind::Top)
					on = current.soloTop;
				else if (kind == engine::ConverterKind::Lfe)
					on = current.soloLfe;
				setFlag(*control, "checked", on);
				setFlag(*control, "disabled", kind.has_value() && !hasKind(input, *kind));
				continue;
			}
			if (param == "converter.listenToCenter" || param == "converter.listenSurroundFront" ||
				param == "converter.lfeLowPass" || param == "converter.ltRt" || param == "converter.ltRtPhaseShift")
			{
				if (param == "converter.listenToCenter")
					setFlag(*control, "checked", current.listenToCenter);
				else if (param == "converter.listenSurroundFront")
					setFlag(*control, "checked", current.listenSurroundFront);
				else if (param == "converter.lfeLowPass")
					setFlag(*control, "checked", current.lfeLowPass);
				else if (param == "converter.ltRt")
					setFlag(*control, "checked", current.ltRt);
				else
					setFlag(*control, "checked", current.ltRtPhaseShift);
				bool disabled = false;
				if (param == "converter.lfeLowPass")
					disabled = !hasKind(input, engine::ConverterKind::Lfe);
				else if (param == "converter.ltRt")
					disabled = !ltRt;
				else if (param == "converter.ltRtPhaseShift")
					disabled = !ltRt || !current.ltRt;
				setFlag(*control, "disabled", disabled);
				continue;
			}
			if (param.rfind("converter.", 0) != 0)
				continue;
			const Level* level = levelOf(param.substr(10));
			if (level == nullptr)
				continue;
			setFlag(*control, "disabled", level->kind.has_value() && !hasKind(input, *level->kind));
			const std::string text = widgets::format(static_cast<float>(current.*level->member));
			if (attribute(*control, "value") != text)
				control->SetAttribute("value", text);
		}
		// The section buttons show their section while it shows (pp. 833-834): both start hidden.
		Rml::ElementList toggles;
		root.QuerySelectorAll(toggles, ".converter-section-toggle");
		for (Rml::Element* toggle : toggles)
			setFlag(*toggle, "checked", root.IsClassSet("show-" + attribute(*toggle, "section")));
	}

	void FormatConverterPanel::buildSpeakers(const char* section, engine::ChannelFormat format)
	{
		if (!m_root)
			return;
		std::optional<engine::ChannelFormat>& built = std::string(section) == "inputs" ? m_builtInput : m_builtOutput;
		std::vector<Rml::Element*>& speakers = std::string(section) == "inputs" ? m_inputSpeakers : m_outputSpeakers;
		Rml::Element* row = m_root->QuerySelector(std::string(".converter-speakers[section=") + section + "]");
		if (row == nullptr)
			return;
		if (built.has_value() && *built == format && speakers.size() == engine::speakers(format).size())
			return;
		for (Rml::Element* button : speakers)
			row->RemoveChild(button);
		speakers.clear();
		built = format;
		for (const engine::Speaker speaker : engine::speakers(format))
		{
			// A speaker's name is the format's own label, as Ls or LFE, not a text to translate.
			const std::string name = engine::speakerName(speaker);
			Rml::XMLAttributes attributes;
			attributes["speaker"] = name;
			attributes["class"] = "toggle text converter-speaker";
			attributes["data-i18n-user"] = "";
			attributes["title"] = m_strings.text(
				std::string("converter.") + (std::string(section) == "inputs" ? "input" : "output") + "SpeakerTip");
			Rml::ElementPtr button = Rml::Factory::InstanceElement(row, "button", "button", attributes);
			button->SetInnerRML(name);
			speakers.push_back(row->AppendChild(std::move(button)));
		}
	}

	void FormatConverterPanel::fillSpeakers()
	{
		if (!m_root)
			return;
		const engine::FormatConverter current = settings();
		const auto show = [](const std::vector<Rml::Element*>& buttons, const engine::SpeakerStates& states,
							  engine::ChannelFormat format)
		{
			const std::vector<engine::Speaker>& layout = engine::speakers(format);
			for (size_t i = 0; i < buttons.size() && i < layout.size(); ++i)
			{
				const uint8_t flags = states.at(layout[i]);
				const bool soloed = (flags & engine::SpeakerStates::Solo) != 0;
				const bool muted = (flags & engine::SpeakerStates::Mute) != 0;
				// The shared toggles' looks: a soloed channel as the solo toggle, a muted one as the mute toggle.
				buttons[i]->SetClass("solo", soloed);
				buttons[i]->SetClass("mute", muted && !soloed);
				setFlag(*buttons[i], "checked", soloed || muted);
			}
		};
		if (!m_input.has_value() || !m_output.has_value())
			return;
		show(m_inputSpeakers, current.inputs, *m_input);
		show(m_outputSpeakers, current.outputs, *m_output);
	}

	void FormatConverterPanel::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr || !m_root || !m_root->Contains(target))
			return;
		switch (event.GetId())
		{
		case Rml::EventId::Change:
			if (target->HasAttribute("param"))
				changeControl(*target, event);
			break;
		case Rml::EventId::Click:
			if (target->HasAttribute("disabled"))
				break;
			if (target->IsClassSet("converter-section-toggle"))
			{
				toggleSection(attribute(*target, "section"));
			}
			else if (target->HasAttribute("speaker"))
			{
				clickSpeaker(*target, event);
			}
			else if (attribute(*target, "id") == "converter-reset")
			{
				// Reset Parameters (p. 835): Alt/Opt-click puts every setting back to its default.
				if (event.GetParameter("alt_key", false))
					resetSettings();
			}
			break;
		default:
			break;
		}
	}

	void FormatConverterPanel::changeControl(Rml::Element& control, const Rml::Event& event)
	{
		if (m_channel == 0 || !shows() || event.GetParameters().count("value") == 0)
			return;
		const std::string param = attribute(control, "param");
		if (param.rfind("converter.", 0) != 0)
			return;
		const std::string key = param.substr(10);
		if (levelOf(key) != nullptr)
		{
			sendLevel({{key, event.GetParameter("value", 0.0)}}, event.GetParameter("gesture", 0));
			return;
		}
		if (key == "soloFront" || key == "soloSurround" || key == "soloSide" || key == "soloTop" || key == "soloLfe" ||
			key == "listenToCenter" || key == "listenSurroundFront" || key == "lfeLowPass" || key == "ltRt" ||
			key == "ltRtPhaseShift")
			send({{key, event.GetParameter("value", false)}});
	}

	void FormatConverterPanel::clickSpeaker(Rml::Element& button, const Rml::Event& event)
	{
		if (m_channel == 0 || !shows())
			return;
		const bool output =
			std::find(m_outputSpeakers.begin(), m_outputSpeakers.end(), &button) != m_outputSpeakers.end();
		const std::string section = output ? "outputs" : "inputs";
		const std::optional<engine::Speaker> speaker = engine::speakerFromName(attribute(button, "speaker"));
		if (!speaker.has_value())
			return;
		const engine::FormatConverter current = settings();
		engine::SpeakerStates states = section == "outputs" ? current.outputs : current.inputs;
		const uint8_t flags = states.at(*speaker);
		const bool ctrl = event.GetParameter("ctrl_key", false) || event.GetParameter("meta_key", false);
		const bool shift = event.GetParameter("shift_key", false);
		// Soloing a channel lets it through alone while any channel is soloed; Ctrl/Cmd solos this one alone, and
		// Shift mutes it (p. 836).
		if (shift)
		{
			states.at(*speaker) ^= engine::SpeakerStates::Mute;
		}
		else
		{
			const bool soloed = (flags & engine::SpeakerStates::Solo) != 0;
			if (ctrl)
			{
				bool alone = soloed;
				if (soloed)
					for (size_t s = 0; s < engine::g_speakerCount && alone; ++s)
						alone =
							s == static_cast<size_t>(*speaker) || (states.flags[s] & engine::SpeakerStates::Solo) == 0;
				if (alone)
					for (size_t s = 0; s < engine::g_speakerCount; ++s)
						states.flags[s] &= static_cast<uint8_t>(~engine::SpeakerStates::Solo);
				else
					for (size_t s = 0; s < engine::g_speakerCount; ++s)
					{
						if (s == static_cast<size_t>(*speaker))
							states.flags[s] |= engine::SpeakerStates::Solo;
						else
							states.flags[s] &= static_cast<uint8_t>(~engine::SpeakerStates::Solo);
					}
			}
			else
			{
				states.at(*speaker) ^= engine::SpeakerStates::Solo;
			}
		}
		// The change goes into the panel's channel before it goes out: a second click, before the engine
		// answered, builds on it, where the states of the last read of the project would take the first one
		// back.
		Json changed = {{"solo", namesOf(states, engine::SpeakerStates::Solo)},
			{"mute", namesOf(states, engine::SpeakerStates::Mute)}};
		m_channelData["converter"][section] = changed;
		send({{section, std::move(changed)}});
	}

	void FormatConverterPanel::toggleSection(const std::string& section)
	{
		if (!m_root || (section != "inputs" && section != "outputs"))
			return;
		m_root->SetClass("show-" + section, !m_root->IsClassSet("show-" + section));
		// The buttons show whether their section is out (p. 833).
		Rml::ElementList toggles;
		m_root->QuerySelectorAll(toggles, ".converter-section-toggle");
		for (Rml::Element* toggle : toggles)
			setFlag(*toggle, "checked", m_root->IsClassSet("show-" + attribute(*toggle, "section")));
	}

	void FormatConverterPanel::resetSettings()
	{
		if (m_channel == 0 || !shows())
			return;
		send(engine::formatConverterToJson(engine::FormatConverter{}));
	}

	std::string FormatConverterPanel::stepKey() const
	{
		return m_stepOwner + " channel " + std::to_string(m_channel);
	}

	void FormatConverterPanel::takeDestination(const engine::Json& project)
	{
		if (m_channel == 0)
			return;
		if (const auto channels = project.find("channels"); channels != project.end() && channels->is_array())
			for (const Json& each : *channels)
				if (each.at("id") == m_channel)
				{
					m_output = destinationFormatOf(project, each);
					m_name = nameOf(project, m_channel);
					return;
				}
	}

	void FormatConverterPanel::send(Json converter)
	{
		m_binding.send("channel.set", {{"channel", m_channel}, {"converter", std::move(converter)}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || !result.value.is_object())
					return;
				takeChanged(result.value.value("channel", Json()));
				fill();
			});
	}

	// A knob's drag sends its values step by step, and the engine takes them as one undo step.
	void FormatConverterPanel::sendLevel(Json converter, int gesture)
	{
		Json parameters = {{"channel", m_channel}, {"converter", std::move(converter)}};
		m_binding.sendStep(gesture, stepKey(), m_strings.text("undo.changeFormatConverter"),
			Json::array({Json{{"command", "channel.set"}, {"parameters", std::move(parameters)}}}),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || !result.value.is_object())
					return;
				takeChanged(result.value.value("channel", Json()));
				fill();
			});
	}
}
