// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/instrumentrack.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <cstdint>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	InstrumentRack::InstrumentRack(EngineBinding& binding, ProjectReads& reads, Rml::Element& element,
		std::function<void()> addTrack, std::function<void()> addRack, std::function<void(uint64_t)> editInstrument)
		: m_binding(binding), m_reads(reads), m_addTrack(std::move(addTrack)), m_addRack(std::move(addRack)),
		  m_editInstrument(std::move(editInstrument))
	{
		element.SetInnerRML(R"(<div id="instrument-rack" class="instrument-rack" contextmenu="instrument-rack-menu">)"
							R"(<div class="toolbar">)"
							R"(<button id="instrument-add-track">Add Track Instrument</button>)"
							R"(<button id="instrument-add-rack">Add Rack Instrument</button></div>)"
							R"(<div id="instrument-rack-list"/><div id="instrument-rack-message"/></div>)");
		m_view = element.GetFirstChild()->GetObserverPtr();
		m_view->AddEventListener(Rml::EventId::Click, this);
		m_view->AddEventListener(Rml::EventId::Change, this);
		if (Rml::ElementDocument* document = element.GetOwnerDocument())
		{
			const Rml::ElementPtr holder = document->CreateElement("div");
			holder->SetInnerRML(R"(<menu id="instrument-rack-menu">)"
								R"(<menuitem id="instrument-menu-add-rack">Add Rack Instrument</menuitem></menu>)");
			Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
			menu->AddEventListener(Rml::EventId::Click, this);
			m_menu = menu->GetObserverPtr();
		}

		for (const char* name : {"history.changed", "project.reset"})
			m_changed.push_back(binding.on(name,
				[this](const engine::Event& changed)
				{
					const std::vector<engine::Event> steps = m_channelSteps.settle(
						changed, {"channel.changed", "bus.volume.changed", "bus.sections.changed"});
					if (changedOnly(changed, {"channel.changed", "bus.volume.changed", "bus.sections.changed"}))
					{
						bool instruments = false;
						for (const engine::Event& step : steps)
						{
							Json before;
							const Json* channel = takeChannel(m_project, step, &before);
							instruments = instruments || channel == nullptr ||
								before.at("instrument") != channel->at("instrument");
						}
						if (!instruments)
							return; // levels, routing and the other channel controls show nothing in this rack
					}
					if (changed.name == "project.reset")
						m_project = Json::object(); // the next project may reuse the channels' ids
					request();
				}));
		m_changed.push_back(
			binding.on("channel.changed", [this](const engine::Event& changed) { m_channelSteps.keep(changed); }));
		m_changed.push_back(binding.on("plugins.changed", [this](const engine::Event&) { processors(); }));
		processors();
		request();
	}

	InstrumentRack::~InstrumentRack()
	{
		if (m_view)
		{
			m_view->RemoveEventListener(Rml::EventId::Click, this);
			m_view->RemoveEventListener(Rml::EventId::Change, this);
		}
		if (m_menu)
		{
			m_menu->RemoveEventListener(Rml::EventId::Click, this);
			if (Rml::Element* parent = m_menu->GetParentNode())
				parent->RemoveChild(m_menu.get());
		}
	}

	void InstrumentRack::processors()
	{
		m_binding.send("processor.list", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_names.clear();
				m_instruments.clear();
				for (const Json& processor : result.value.at("processors"))
				{
					m_names[processor.at("id").get<std::string>()] = processor.at("name").get<std::string>();
					if (processor.at("instrument") == true && processor.at("offered") == true)
						m_instruments[processor.at("id").get<std::string>()] = processor.at("name").get<std::string>();
				}
				show();
			});
	}

	void InstrumentRack::request()
	{
		m_reads.read(
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (result.ok())
					read(result.value);
				else
					message(result.error);
			});
	}

	void InstrumentRack::read(const Json& project)
	{
		m_project = project; // also seed channels whose last change preceded opening the rack
		std::map<uint64_t, const Json*> channels;
		for (const Json& channel : project.at("channels"))
			channels.emplace(channel.at("id").get<uint64_t>(), &channel);
		m_entries = Json::array();
		for (const Json& track : project.at("tracks"))
		{
			if (track.at("type") != "instrument" && track.at("type") != "rackInstrument")
				continue;
			const auto channel = channels.find(track.at("channel").get<uint64_t>());
			if (channel == channels.end())
				continue;
			const auto instrument = channel->second->at("instrument").get<std::string>();
			if (!instrument.empty() || track.at("type") == "rackInstrument")
				m_entries.push_back({{"track", track.at("id")}, {"channel", channel->first}, {"name", track.at("name")},
					{"instrument", instrument}, {"kind", track.at("type") == "rackInstrument" ? "rack" : "track"}});
		}
		show();
	}

	void InstrumentRack::show()
	{
		if (!m_view)
			return;
		std::string rml;
		if (m_entries.empty())
			rml = R"(<p id="instrument-rack-empty">No instruments loaded.</p>)";
		for (const auto& [kind, title] : {std::pair{"track", "Track"}, std::pair{"rack", "Rack"}})
		{
			rml += std::string(R"(<div class="instrument-section" kind=")") + kind +
				R"("><div class="instrument-section-title">)" + title + "</div>";
			for (const Json& entry : m_entries)
			{
				if (entry.at("kind") != kind)
					continue;
				const auto instrument = entry.at("instrument").get<std::string>();
				const auto name = m_names.find(instrument);
				const std::string instrumentName = name == m_names.end() ? instrument : name->second;
				rml += R"(<div class="instrument-entry" id="instrument-)" +
					std::to_string(entry.at("track").get<uint64_t>()) + R"(" kind=")" +
					entry.at("kind").get<std::string>() + R"("><textdisplay class="display instrument-name" track=")" +
					std::to_string(entry.at("track").get<uint64_t>()) + R"(" value=")" +
					Rml::StringUtilities::EncodeRml(entry.at("name").get<std::string>()) +
					R"("/><div class="instrument-type">)" +
					Rml::StringUtilities::EncodeRml(instrument.empty() ? "No Instrument" : instrumentName) +
					R"(</div><select class="instrument-selector" channel=")" +
					std::to_string(entry.at("channel").get<uint64_t>()) +
					R"("><option value="">No Instrument</option>)";
				std::map<std::string, std::string> choices = m_instruments;
				if (!instrument.empty()) // retain a loaded processor even when it is hidden in the manager
					choices[instrument] = instrumentName;
				for (const auto& [id, label] : choices)
					rml += R"(<option value=")" + Rml::StringUtilities::EncodeRml(id) + R"(")" +
						(id == instrument ? " selected" : "") + ">" + Rml::StringUtilities::EncodeRml(label) +
						"</option>";
				rml += R"(</select><button class="instrument-edit")" +
					std::string(instrument.empty() ? " disabled" : "") + R"( channel=")" +
					std::to_string(entry.at("channel").get<uint64_t>()) + R"(">Edit Instrument</button>)" +
					R"(<button class="instrument-add-midi" channel=")" +
					std::to_string(entry.at("channel").get<uint64_t>()) + R"(">Add MIDI Track</button></div>)";
			}
			rml += "</div>";
		}
		// Keep the buttons (and their focus) while edits elsewhere leave the rack as it was.
		if (rml == m_shown)
			return;
		m_shown = std::move(rml);
		m_showing = true;
		m_view->QuerySelector("#instrument-rack-list")->SetInnerRML(m_shown);
		m_showing = false;
		m_view->GetContext()->RequestNextUpdate(0);
	}

	void InstrumentRack::message(const std::string& text)
	{
		if (m_view)
		{
			m_view->QuerySelector("#instrument-rack-message")->SetInnerRML(Rml::StringUtilities::EncodeRml(text));
			m_view->GetContext()->RequestNextUpdate(0);
		}
	}

	void InstrumentRack::ProcessEvent(Rml::Event& event)
	{
		if (m_showing)
			return;
		if (event.GetId() == Rml::EventId::Change)
		{
			if (const Rml::Element* name = event.GetTargetElement();
				name != nullptr && name->IsClassSet("instrument-name"))
			{
				m_binding.send("track.set",
					{{"track", name->GetAttribute<uint64_t>("track", 0)},
						{"name", event.GetParameter<Rml::String>("value", "")}},
					[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
					{
						if (!alive.expired())
							message(result.error);
					});
				return;
			}
			auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(event.GetTargetElement());
			if (select != nullptr && select->IsClassSet("instrument-selector"))
				m_binding.send("channel.set",
					{{"channel", select->GetAttribute<uint64_t>("channel", 0)}, {"instrument", select->GetValue()}},
					[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
					{
						if (!alive.expired())
							message(result.error);
					});
			return;
		}
		const Rml::Element* button = event.GetTargetElement();
		while (button != nullptr && button != m_view.get() && button->GetTagName() != "button" &&
			button->GetTagName() != "menuitem")
			button = button->GetParentNode();
		if (button == nullptr)
			return;
		if (button->GetId() == "instrument-add-track")
		{
			m_addTrack();
			return;
		}
		if (button->GetId() == "instrument-add-rack" || button->GetId() == "instrument-menu-add-rack")
		{
			m_addRack();
			return;
		}
		if (button->IsClassSet("instrument-edit"))
		{
			m_editInstrument(button->GetAttribute<uint64_t>("channel", 0));
			return;
		}
		if (!button->IsClassSet("instrument-add-midi"))
			return;
		const auto channel = button->GetAttribute<uint64_t>("channel", 0);
		const auto entry = std::find_if(
			m_entries.begin(), m_entries.end(), [channel](const Json& each) { return each.at("channel") == channel; });
		if (entry == m_entries.end())
			return;
		m_binding.send("track.add", {{"type", "midi"}, {"name", entry->at("name")}, {"output", channel}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired())
					message(result.error);
			});
	}
}
