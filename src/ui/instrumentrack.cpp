// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/instrumentrack.h"

#include "engine/audio/externalinstruments.h"
#include "platform/text.h"
#include "ui/collectionmenu.h"
#include "ui/instrumentchoices.h"
#include "ui/localization.h"
#include "ui/midipatches.h"
#include "ui/stringtable.h"
#include "ui/widgets.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Box.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		std::string quickRows()
		{
			std::string rml;
			for (int slot = 0; slot < 8; ++slot)
				rml += R"(<div class="instrument-quick-control" slot=")" + std::to_string(slot) + R"("/>)";
			return rml;
		}

		std::string globalRows()
		{
			std::string rml;
			for (int slot = 0; slot < 8; ++slot)
				rml += R"(<div class="instrument-global-control" slot=")" + std::to_string(slot) + R"("/>)";
			return rml;
		}

		void setChecked(Rml::Element& element, bool checked)
		{
			if (checked == element.HasAttribute("checked"))
				return;
			if (checked)
				element.SetAttribute("checked", "");
			else
				element.RemoveAttribute("checked");
		}

		void setEnabled(Rml::Element& element, bool enabled)
		{
			if (enabled)
				element.RemoveAttribute("disabled");
			else if (!element.HasAttribute("disabled"))
				element.SetAttribute("disabled", "");
		}

		std::string localizedText(const StringTable& strings, const char* id)
		{
			return Rml::StringUtilities::EncodeRml(strings.text(id));
		}

		std::string programOf(const Json& processor, const Json& channel)
		{
			std::map<uint32_t, double> defaults;
			for (const Json& parameter : processor.at("parameters"))
				defaults[parameter.at("id").get<uint32_t>()] = parameter.at("default").get<double>();
			auto current = defaults;
			for (const Json& parameter : channel.at("instrumentParameters"))
				current[parameter.at("parameter").get<uint32_t>()] = parameter.at("value").get<double>();
			std::string selected;
			for (const Json& program : processor.at("programs"))
			{
				auto expected = defaults;
				for (const Json& parameter : program.at("values"))
					expected[parameter.at("parameter").get<uint32_t>()] = parameter.at("value").get<double>();
				if (std::all_of(defaults.begin(), defaults.end(), [&](const auto& parameter)
						{ return std::abs(current.at(parameter.first) - expected.at(parameter.first)) < 1e-8; }))
					selected = program.at("name").get<std::string>();
			}
			return selected;
		}

	}

	InstrumentRack::InstrumentRack(EngineBinding& binding, MeterReader& meters, ProjectReads& reads,
		const StringTable& strings, Rml::Element& element, std::function<void()> addTrack,
		std::function<void()> addRack, std::function<void(uint64_t, bool)> editInstrument,
		std::function<void(uint64_t)> selectTrack, std::function<void(Rml::Element&, uint64_t)> freezeInstrument,
		std::function<void(Rml::Element&, uint64_t)> presetInstrument)
		: m_binding(binding), m_reads(reads), m_strings(strings), m_addTrack(std::move(addTrack)),
		  m_addRack(std::move(addRack)), m_editInstrument(std::move(editInstrument)),
		  m_selectTrack(std::move(selectTrack)), m_freezeInstrument(std::move(freezeInstrument)),
		  m_presetInstrument(std::move(presetInstrument)), m_stepOwner(binding.stepOwner("instrument rack")),
		  m_problems(binding, strings, [this] { show(); }),
		  m_choices(binding,
			  [this]
			  {
				  fillSelector();
				  updatePrograms(); // an external instrument's patches
			  })
	{
		const auto text = [this](const char* id) { return localizedText(m_strings, id); };
		element.SetInnerRML(R"(<div id="instrument-rack" class="instrument-rack" contextmenu="instrument-rack-menu">)"
							R"(<div class="toolbar">)"
							R"(<button id="instrument-add-track">)" +
			text("instrumentRack.addTrack") + R"(</button><button id="instrument-add-rack">)" +
			text("instrumentRack.addRack") + R"(</button><button id="instrument-quick-all">)" +
			text("instrumentRack.quickAllShow") + R"(</button><select id="instrument-find" title=")" +
			text("instrumentRack.find") + R"("/><button id="instrument-global-all">)" +
			text("quickControls.globalAllShow") + "</button>" +
			R"(<button id="instrument-focus-prev" class="icon-only" title=")" +
			text("quickControls.globalFocusPrevious") + R"(">&lt;</button>)" +
			R"(<button id="instrument-focus-next" class="icon-only" title=")" + text("quickControls.globalFocusNext") +
			R"(">&gt;</button>)" +
			R"(<button id="instrument-global-settings" menu="instrument-global-settings-menu" )" + R"(title=")" +
			text("quickControls.settings") + R"(">)" + text("quickControls.settings") + "</button></div>" +
			R"(<div id="instrument-rack-list"/><div id="instrument-rack-message"/></div>)");
		m_view = element.GetFirstChild()->GetObserverPtr();
		m_view->AddEventListener(Rml::EventId::Click, this);
		m_view->AddEventListener(Rml::EventId::Change, this);
		m_view->AddEventListener(Rml::EventId::Mousedown, this);
		if (Rml::ElementDocument* document = element.GetOwnerDocument())
		{
			const Rml::ElementPtr holder = document->CreateElement("div");
			holder->SetInnerRML(R"(<menu id="instrument-rack-menu"><menuitem id="instrument-menu-add-rack">)" +
				text("instrumentRack.addRack") + "</menuitem></menu>");
			Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
			menu->AddEventListener(Rml::EventId::Click, this);
			m_menu = menu->GetObserverPtr();
			holder->SetInnerRML(R"(<menu id="instrument-editor-menu"><menuitem id="instrument-generic-editor">)" +
				text("instrumentRack.genericEditor") + "</menuitem></menu>");
			Rml::Element* editor = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
			editor->AddEventListener(Rml::EventId::Click, this);
			m_editorMenu = editor->GetObserverPtr();
			const Rml::ElementPtr inputs = document->CreateElement("div");
			inputs->SetInnerRML(R"(<menu id="instrument-input-menu"/>)");
			Rml::Element* inputMenu = document->AppendChild(inputs->RemoveChild(inputs->GetFirstChild()));
			inputMenu->AddEventListener(Rml::EventId::Click, this);
			m_inputsMenu = inputMenu->GetObserverPtr();
			const Rml::ElementPtr selector = document->CreateElement("div");
			selector->SetInnerRML(R"(<menu id="instrument-selector-menu"/>)");
			Rml::Element* selectorMenu = document->AppendChild(selector->RemoveChild(selector->GetFirstChild()));
			selectorMenu->AddEventListener(Rml::EventId::Click, this);
			selectorMenu->AddEventListener(Rml::EventId::Change, this);
			m_selectorMenu = selectorMenu->GetObserverPtr();
			const Rml::ElementPtr settings = document->CreateElement("div");
			settings->SetInnerRML(std::string(R"(<menu id="instrument-global-settings-menu">)") +
				R"(<menuitem id="instrument-global-one">)" + text("quickControls.globalOneSlot") + "</menuitem>" +
				R"(<menuitem id="instrument-focus-follow">)" + text("quickControls.globalFocusFollows") +
				"</menuitem></menu>");
			Rml::Element* settingsMenu = document->AppendChild(settings->RemoveChild(settings->GetFirstChild()));
			settingsMenu->AddEventListener(Rml::EventId::Click, this);
			settingsMenu->AddEventListener(Rml::EventId::Change, this);
			m_globalSettingsMenu = settingsMenu->GetObserverPtr();
		}
		m_lights.emplace(meters, binding,
			[this]
			{
				Rml::ElementList lights;
				if (m_view)
					m_view->QuerySelectorAll(lights, ".instrument-received");
				return lights;
			});

		for (const char* name : {"history.changed", "project.reset"})
			m_changed.push_back(binding.on(name,
				[this](const engine::Event& changed)
				{
					const std::vector<engine::Event> steps = m_channelSteps.settle(
						changed, {"channel.changed", "bus.volume.changed", "bus.sections.changed"});
					if (changedOnly(changed, {"channel.changed", "bus.volume.changed", "bus.sections.changed"}))
					{
						bool instruments = false;
						bool programs = false;
						for (const engine::Event& step : steps)
						{
							Json before;
							const Json* channel = takeChannel(m_project, step, &before);
							programs = programs || channel == nullptr ||
								before.at("instrumentParameters") != channel->at("instrumentParameters") ||
								before.at("program") != channel->at("program") ||
								before.at("bank") != channel->at("bank"); // an external instrument's patch
							instruments = instruments || channel == nullptr ||
								before.at("instrument") != channel->at("instrument") ||
								before.at("instrumentActive") != channel->at("instrumentActive") ||
								before.at("settingsB") != channel->at("settingsB");
						}
						if (!instruments)
						{
							if (programs)
								updatePrograms();
							updateInputs();
							quickControls(); // assigned values may change, without a full project read
							globalQuickControls();
							return;
						}
					}
					if (changed.name == "project.reset")
					{
						m_project = Json::object(); // the next project may reuse the channels' ids
						m_expanded.clear();
						m_globalExpanded.clear();
						m_globalControls.clear();
						m_quickControls.clear();
						m_listCurrent = false;
						m_globalFocus = 0;
						notifyGlobalFocus();
						m_selection.clear();
						m_located = 0;
						m_inputsFor = 0;
						m_editorFor = 0;
						m_compareJobs.clear();
						m_outputs = Json::array();
						m_inputsShown.clear();
						if (m_inputsMenu)
							m_inputsMenu->SetInnerRML("");
						++m_quickGeneration;
						++m_globalGeneration;
					}
					request();
				}));
		m_changed.push_back(
			binding.on("channel.changed", [this](const engine::Event& changed) { m_channelSteps.keep(changed); }));
		m_changed.push_back(binding.on("plugins.changed", [this](const engine::Event&) { processors(); }));
		m_changed.push_back(binding.on("automation.values", [this](const engine::Event&) { showPlaying(); }));
		m_changed.push_back(
			binding.on("job.finished", [this](const engine::Event& event) { compareJobEnded(event.data.at("job")); }));
		processors();
		request();
	}

	InstrumentRack::~InstrumentRack()
	{
		if (m_view)
		{
			m_view->RemoveEventListener(Rml::EventId::Click, this);
			m_view->RemoveEventListener(Rml::EventId::Change, this);
			m_view->RemoveEventListener(Rml::EventId::Mousedown, this);
		}
		for (const auto& menu : {m_menu, m_editorMenu, m_inputsMenu, m_selectorMenu, m_globalSettingsMenu})
			if (menu)
			{
				menu->RemoveEventListener(Rml::EventId::Click, this);
				menu->RemoveEventListener(Rml::EventId::Change, this);
				if (Rml::Element* parent = menu->GetParentNode())
					parent->RemoveChild(menu.get());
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
				m_processorInfo.clear();
				for (const Json& processor : result.value.at("processors"))
				{
					m_processorInfo[processor.at("id").get<std::string>()] = processor;
					m_names[processor.at("id").get<std::string>()] = processor.at("name").get<std::string>();
				}
				show();
				fillSelector();
			});
		m_binding.send("plugins.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_plugins = result.value;
				fillSelector();
				show();
			});
	}

	std::string InstrumentRack::displayName(const std::string& id) const
	{
		// An external instrument is neither a processor that processor.list lists nor a plugin of plugins.get: its
		// name is the part of its id after the prefix, also while it isn't set up any more (#1867).
		if (const std::optional<std::string> external = engine::externalInstrumentName(id))
			return *external;
		if (const auto found = m_names.find(id); found != m_names.end())
			return found->second;
		if (m_plugins.is_object())
			for (const Json& plugin : m_plugins.value("plugins", Json::array()))
				if (plugin.value("id", std::string()) == id)
					return plugin.value("name", id);
		return id;
	}

	void InstrumentRack::fillSelector()
	{
		if (!m_selectorMenu || !m_plugins.is_object() || m_processorInfo.empty())
			return;
		const Json& state = m_plugins.at("collections").at("instrument");
		const auto active = state.at("activeCollection").get<std::string>();
		std::string loaded;
		for (const Json& entry : m_entries)
			if (entry.at("channel") == m_selectorFor)
				loaded = entry.at("instrument").get<std::string>();
		std::map<std::string, const Json*> plugins;
		for (const Json& plugin : m_plugins.at("plugins"))
			plugins[plugin.at("id").get<std::string>()] = &plugin;
		const auto category = [](const Json& plugin) { return plugin.at("category").get<std::string>(); };
		// An offered instrument's item, which channel.set can load, or empty for any other plugin. The entries come
		// from the active collection, so all are in it. The search matches its name, category and features, as
		// text rather than RML, where & < > are entities.
		const auto item = [this, &plugins, &category, &loaded](const std::string& id)
		{
			const std::string prefix = "builtin:";
			const auto plugin = plugins.find(id);
			const auto info = m_processorInfo.find(id.rfind(prefix, 0) == 0 ? id.substr(prefix.size()) : id);
			const auto offered = offeredInstrument(id, plugin != plugins.end() ? plugin->second : nullptr,
				info != m_processorInfo.end() ? &info->second : nullptr);
			if (!offered)
				return std::string();
			std::string match = offered->name + "\n" + category(*plugin->second);
			for (const Json& feature : plugin->second->at("features"))
				match += "\n" + feature.get<std::string>();
			return R"(<menuitem class="instrument-choice" instrument=")" +
				Rml::StringUtilities::EncodeRml(offered->id) + R"(" match=")" +
				Rml::StringUtilities::EncodeRml(text::asciiLower(match)) + R"(")" +
				(offered->id == loaded ? " checked" : "") + R"( data-i18n-user="">)" +
				Rml::StringUtilities::EncodeRml(offered->name) +
				widgets::tagRml(pluginFormatName(m_strings, plugin->second->value("format", std::string()))) +
				"</menuitem>";
		};
		std::string rml = R"(<input type="text" class="insert-search" placeholder=")" +
			localizedText(m_strings, "inserts.search") + R"("/><menuitem class="instrument-none">)" +
			localizedText(m_strings, "instrumentRack.noInstrument") + "</menuitem>";
		std::string offered; // the active collection's instruments and the external ones
		const Json* collection = activeCollection(m_plugins, "instrument");
		const bool isDefault = collection != nullptr && collection->at("default") == true;
		if (collection != nullptr && isDefault && !m_sort.empty())
		{
			// Sort By Category or Vendor: the Default collection's instruments under a header per group.
			std::map<std::string, std::string> groups;
			const auto add = [&](const std::string& id)
			{
				const auto plugin = plugins.find(id);
				if (plugin != plugins.end())
					groups[m_sort == "vendor" ? plugin->second->at("vendor").get<std::string>()
											  : category(*plugin->second)] += item(id);
			};
			for (const Json& entry : collection->at("entries"))
				if (entry.at("type") == "plugin")
					add(entry.at("id").get<std::string>());
				else if (entry.at("type") == "folder")
					for (const Json& id : entry.at("plugins"))
						add(id.get<std::string>());
			for (const auto& [group, items] : groups)
				if (!items.empty())
					offered += collectionHeaderRml("instrument", group) + items;
		}
		else if (collection != nullptr)
		{
			offered = collectionRml(*collection, "instrument", item);
		}
		// The hardware instruments this computer has set up follow the collection's, tagged External (reference manual
		// p. 49); the search matches their name.
		for (const OfferedInstrument& external : m_choices.externals())
			offered += R"(<menuitem class="instrument-choice" instrument=")" +
				Rml::StringUtilities::EncodeRml(external.id) + R"(" match=")" +
				Rml::StringUtilities::EncodeRml(text::asciiLower(external.name)) + R"(")" +
				(external.id == loaded ? " checked" : "") + R"( data-i18n-user="">)" +
				Rml::StringUtilities::EncodeRml(external.name) + widgets::tagRml(m_strings.text("plugin.external")) +
				"</menuitem>";
		if (!offered.empty())
			rml += "<menuseparator/>" + offered;
		rml += R"(<menuseparator/><menuitem submenu="collections"><span>)" +
			localizedText(m_strings, "instrumentRack.collections") + "</span><menu>";
		for (const Json& each : state.at("collections"))
			rml += R"(<menuitem class="instrument-collection" collection=")" +
				Rml::StringUtilities::EncodeRml(each.at("name").get<std::string>()) + R"(")" +
				(each.at("name") == active ? " checked" : "") + R"( data-i18n-user="">)" +
				Rml::StringUtilities::EncodeRml(each.at("name").get<std::string>()) + "</menuitem>";
		for (const auto& [sort, label] : {std::pair{"category", "instrumentRack.sortByCategory"},
				 std::pair{"vendor", "instrumentRack.sortByVendor"}})
			rml += std::string(R"(<menuitem class="instrument-sort-)") + sort + R"(")" +
				(m_sort == sort ? " checked" : "") + (isDefault ? "" : " disabled") + ">" +
				localizedText(m_strings, label) + "</menuitem>";
		fillSearchMenu(*m_selectorMenu.get(), rml + "</menu></menuitem>");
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
			// A return that plays a further output of another instrument is a mixer channel, not an instrument.
			if (channel == channels.end() || channel->second->contains("instrumentOutput"))
				continue;
			const auto instrument = channel->second->at("instrument").get<std::string>();
			if (!instrument.empty() || track.at("type") == "rackInstrument")
				m_entries.push_back({{"track", track.at("id")}, {"channel", channel->first}, {"name", track.at("name")},
					{"instrument", instrument}, {"active", channel->second->at("instrumentActive")},
					{"settingsB", channel->second->at("settingsB")}, {"frozen", !track.at("frozen").is_null()},
					{"kind", track.at("type") == "rackInstrument" ? "rack" : "track"}});
		}
		if (std::none_of(m_entries.begin(), m_entries.end(), [this](const Json& entry)
				{ return entry.at("track") == m_located && !entry.at("instrument").get<std::string>().empty(); }))
			m_located = 0;
		const uint64_t previousFocus = m_globalFocus;
		if (m_globalFocus != 0 &&
			!std::any_of(m_entries.begin(), m_entries.end(), [this](const Json& entry)
				{ return entry.at("track") == m_globalFocus && !entry.at("instrument").get<std::string>().empty(); }))
			m_globalFocus = 0;
		if (m_globalFocus == 0)
		{
			const std::vector<uint64_t> loaded = loadedTracks();
			if (!loaded.empty())
				m_globalFocus = loaded.front();
		}
		if (m_globalFocus != previousFocus)
			notifyGlobalFocus();
		updateInputs();
		show();
	}

	std::string InstrumentRack::listRml() const
	{
		std::string rml;
		if (m_entries.empty())
			rml = R"(<p id="instrument-rack-empty">)" + localizedText(m_strings, "instrumentRack.empty") + "</p>";
		for (const auto& [kind, title] :
			{std::pair{"track", "instrumentRack.trackSection"}, std::pair{"rack", "instrumentRack.rackSection"}})
		{
			rml += std::string(R"(<div class="instrument-section" kind=")") + kind +
				R"("><div class="instrument-section-title">)" + localizedText(m_strings, title) + "</div>";
			for (const Json& entry : m_entries)
			{
				if (entry.at("kind") != kind)
					continue;
				const auto instrument = entry.at("instrument").get<std::string>();
				const bool hosted = instrument.find(':') != std::string::npos && m_processorInfo.count(instrument) == 0;
				const Json* problem = m_problems.find(entry.at("channel").get<uint64_t>(), instrument);
				const std::string instrumentName =
					problem != nullptr ? problem->at("name").get<std::string>() : displayName(instrument);
				rml += R"(<div class="instrument-entry)" +
					std::string(entry.at("track") == m_located ? " located" : "") +
					(problem != nullptr ? " not-loaded" : "") + R"(" id="instrument-)" +
					std::to_string(entry.at("track").get<uint64_t>()) + R"(" kind=")" +
					entry.at("kind").get<std::string>() + R"("><textdisplay class="display instrument-name" track=")" +
					std::to_string(entry.at("track").get<uint64_t>()) + R"(" value=")" +
					Rml::StringUtilities::EncodeRml(entry.at("name").get<std::string>()) +
					R"(" data-i18n-user=""/><div class="instrument-type")" +
					(problem != nullptr
							? R"( title=")" + Rml::StringUtilities::EncodeRml(m_problems.tip(*problem)) + "\""
							: std::string()) +
					(instrument.empty() ? ">" + localizedText(m_strings, "instrumentRack.noInstrument")
										: R"( data-i18n-user="">)" + Rml::StringUtilities::EncodeRml(instrumentName)) +
					R"(</div><button class="instrument-selector" channel=")" + entry.at("channel").dump() + R"(">)" +
					localizedText(m_strings, "instrumentRack.select") +
					R"(</button><select class="instrument-program" channel=")" + entry.at("channel").dump() +
					R"(" title=")" + localizedText(m_strings, "instrumentRack.programTip") +
					R"("/><button class="instrument-active")" +
					std::string(entry.at("active").get<bool>() ? " checked" : "") +
					std::string(instrument.empty() ? " disabled" : "") + R"( channel=")" + entry.at("channel").dump() +
					R"(">)" + localizedText(m_strings, "instrumentPanel.active") +
					R"(</button><button class="instrument-ab")" + std::string(instrument.empty() ? " disabled" : "") +
					(hosted ? " hosted" : "") + R"( channel=")" + entry.at("channel").dump() + R"(" title=")" +
					localizedText(m_strings, "instrumentPanel.abTip") + R"(">)" +
					localizedText(m_strings,
						entry.at("settingsB").get<bool>() ? "instrumentPanel.settingsB" : "instrumentPanel.settingsA") +
					R"(</button><button class="instrument-edit")" + std::string(instrument.empty() ? " disabled" : "") +
					(hosted ? R"( contextmenu="instrument-editor-menu")" : "") + R"( channel=")" +
					std::to_string(entry.at("channel").get<uint64_t>()) + R"(">)" +
					localizedText(m_strings, "instrumentRack.edit") + R"(</button><button class="instrument-presets")" +
					std::string(instrument.empty() ? " disabled" : "") + R"( channel=")" + entry.at("channel").dump() +
					R"(">)" + localizedText(m_strings, "instrumentPanel.presets") +
					R"(</button><button class="instrument-freeze" track=")" + entry.at("track").dump() + R"(")" +
					std::string(entry.at("frozen").get<bool>() ? " checked" : "") +
					std::string(instrument.empty() && !entry.at("frozen").get<bool>() ? " disabled" : "") +
					R"( title=")" + localizedText(m_strings, "instrumentRack.freezeTip") + R"(">)" +
					localizedText(m_strings, "instrumentRack.freeze") +
					R"(</button><button class="instrument-inputs" channel=")" + entry.at("channel").dump() +
					R"("><span class="event-indicator instrument-received" channel=")" + entry.at("channel").dump() +
					R"("/>)" + localizedText(m_strings, "instrumentRack.inputOptions") +
					R"(</button><button class="instrument-add-midi" channel=")" +
					std::to_string(entry.at("channel").get<uint64_t>()) + R"(">)" +
					localizedText(m_strings, "instrumentRack.addMidiTrack") + "</button>";
				const auto track = entry.at("track").get<uint64_t>();
				rml += R"(<button class="instrument-quick-toggle" track=")" + std::to_string(track) +
					(m_expanded.count(track) != 0 ? R"(" checked>)" : R"(">)") +
					localizedText(m_strings, "instrumentRack.trackQuickControls") + "</button>";
				rml += R"(<div class="instrument-quick-controls">)";
				if (m_expanded.count(track) != 0)
					rml += quickRows();
				rml += "</div>";
				const bool loaded = !instrument.empty();
				const bool globalShows = loaded && globalControlShows(track);
				const bool focus = loaded && m_globalFocus == track;
				rml += R"(<button class="instrument-global-focus toggle text" track=")" + std::to_string(track) +
					R"(" title=")" + localizedText(m_strings, "quickControls.globalFocus") + R"(")" +
					(focus ? " checked" : "") + (loaded ? "" : " disabled") + ">" +
					localizedText(m_strings, "quickControls.focus") + "</button>";
				rml += R"(<button class="instrument-global-toggle" track=")" + std::to_string(track) + R"(")" +
					(globalShows ? " checked" : "") + (loaded ? "" : " disabled") + ">" +
					localizedText(m_strings, "quickControls.globalShow") + "</button>";
				rml += R"(<div class="instrument-global-controls">)";
				if (globalShows)
					rml += globalRows();
				rml += "</div></div>";
			}
			rml += "</div>";
		}
		return rml;
	}

	void InstrumentRack::keepShown()
	{
		if (m_listCurrent)
			m_shown = listRml();
	}

	void InstrumentRack::show()
	{
		if (!m_view)
			return;
		std::string rml = listRml();
		// Keep the buttons (and their focus) while edits elsewhere leave the rack as it was. What changes the elements
		// in place calls keepShown, so that the next read doesn't end a drag by making its row again (#2985).
		if (m_listCurrent && rml == m_shown)
		{
			updateTools();
			updatePrograms();
			quickControls();
			globalQuickControls();
			return;
		}
		m_shown = std::move(rml);
		m_listCurrent = true;
		m_showing = true;
		m_view->QuerySelector("#instrument-rack-list")->SetInnerRML(m_shown);
		m_showing = false;
		m_view->GetContext()->RequestNextUpdate(0);
		updateTools();
		updatePrograms();
		quickControls();
		globalQuickControls();
	}

	void InstrumentRack::updateTools()
	{
		if (!m_view)
			return;
		m_showing = true;
		widgets::Options choices = {{"", m_strings.text("instrumentRack.find")}};
		for (const auto& [kind, title] :
			{std::pair{"track", "instrumentRack.findTrack"}, std::pair{"rack", "instrumentRack.findRack"}})
			for (const Json& entry : m_entries)
				if (entry.at("kind") == kind && !entry.at("instrument").get<std::string>().empty())
					choices.emplace_back(entry.at("track").dump(),
						m_strings.text(title, {{"name", entry.at("name").get<std::string>()}}));
		Rml::Element* find = m_view->QuerySelector("#instrument-find");
		widgets::fill(*find, choices, m_located == 0 ? "" : std::to_string(m_located));
		widgets::markUserOptions(*find);
		Rml::Element* all = m_view->QuerySelector("#instrument-quick-all");
		const bool expanded = !m_entries.empty() &&
			std::all_of(m_entries.begin(), m_entries.end(),
				[this](const Json& entry) { return m_expanded.count(entry.at("track").get<uint64_t>()) != 0; });
		if (expanded)
			all->SetAttribute("checked", "");
		else
			all->RemoveAttribute("checked");
		all->SetInnerRML(
			localizedText(m_strings, expanded ? "instrumentRack.quickAllHide" : "instrumentRack.quickAllShow"));
		if (choices.size() == 1)
			find->SetAttribute("disabled", "");
		else
			find->RemoveAttribute("disabled");
		if (m_entries.empty())
			all->SetAttribute("disabled", "");
		else
			all->RemoveAttribute("disabled");
		const std::vector<uint64_t> loaded = loadedTracks();
		Rml::Element* globalAll = m_view->QuerySelector("#instrument-global-all");
		const bool globalExpanded = !loaded.empty() &&
			std::all_of(
				loaded.begin(), loaded.end(), [this](uint64_t track) { return m_globalExpanded.count(track) != 0; });
		setChecked(*globalAll, globalExpanded);
		globalAll->SetInnerRML(Rml::StringUtilities::EncodeRml(
			m_strings.text(globalExpanded ? "quickControls.globalAllHide" : "quickControls.globalAllShow")));
		setEnabled(*globalAll, !loaded.empty());
		Rml::Element* previous = m_view->QuerySelector("#instrument-focus-prev");
		Rml::Element* next = m_view->QuerySelector("#instrument-focus-next");
		setEnabled(*previous, loaded.size() > 1);
		setEnabled(*next, loaded.size() > 1);
		if (m_globalSettingsMenu)
		{
			if (Rml::Element* one = m_globalSettingsMenu->QuerySelector("#instrument-global-one"))
				setChecked(*one, m_globalOneSlot);
			if (Rml::Element* follow = m_globalSettingsMenu->QuerySelector("#instrument-focus-follow"))
				setChecked(*follow, m_globalFocusFollows);
		}
		m_showing = false;
	}

	void InstrumentRack::locate(uint64_t track)
	{
		if (!m_view)
			return;
		if (Rml::Element* previous = m_view->QuerySelector(".instrument-entry.located"))
			previous->SetClass("located", false);
		m_located = track;
		if (Rml::Element* entry = m_view->QuerySelector("#instrument-" + std::to_string(track)))
		{
			entry->SetClass("located", true);
			entry->GetOwnerDocument()->UpdateDocument();
			Rml::Element* name = entry->QuerySelector(".instrument-name");
			if (name == nullptr)
				name = entry;
			keepShown();
			name->ScrollIntoView({Rml::ScrollAlignment::Nearest, Rml::ScrollAlignment::Nearest,
				Rml::ScrollBehavior::Instant, Rml::ScrollParentage::Closest});
		}
	}

	void InstrumentRack::expand(uint64_t track, bool expanded)
	{
		if (expanded)
			m_expanded.insert(track);
		else
			m_expanded.erase(track);
		if (!m_view)
			return;
		if (Rml::Element* entry = m_view->QuerySelector("#instrument-" + std::to_string(track)))
		{
			Rml::Element* button = entry->QuerySelector(".instrument-quick-toggle");
			if (expanded)
				button->SetAttribute("checked", "");
			else
				button->RemoveAttribute("checked");
			// Update the child container, keeping the event's button alive through its default action.
			entry->QuerySelector(".instrument-quick-controls")->SetInnerRML(expanded ? quickRows() : "");
			keepShown();
		}
	}

	void InstrumentRack::updatePrograms()
	{
		if (!m_view || !m_project.contains("channels"))
			return;
		std::map<uint64_t, const Json*> channels;
		for (const Json& channel : m_project.at("channels"))
			channels[channel.at("id").get<uint64_t>()] = &channel;
		m_showing = true;
		for (const Json& entry : m_entries)
		{
			Rml::Element* control =
				m_view->QuerySelector("#instrument-" + entry.at("track").dump() + " .instrument-program");
			if (control == nullptr)
				continue;
			const auto channel = channels.find(entry.at("channel").get<uint64_t>());
			if (channel != channels.end() && InstrumentChoices::external(*channel->second))
			{
				setEnabled(*control,
					m_choices.showPatches(*control, *channel->second, m_strings) && !entry.at("frozen").get<bool>());
				continue;
			}
			widgets::Options choices = {{"", m_strings.text("instrumentPanel.noProgram")}};
			std::string selected;
			const auto processor = m_processorInfo.find(entry.at("instrument").get<std::string>());
			if (processor != m_processorInfo.end() && channel != channels.end())
			{
				for (const Json& program : processor->second.at("programs"))
					choices.emplace_back(program.at("name").get<std::string>(), program.at("name").get<std::string>());
				selected = programOf(processor->second, *channel->second);
			}
			widgets::fill(*control, choices, selected);
			widgets::markUserOptions(*control);
			if (choices.size() == 1)
				control->SetAttribute("disabled", "");
			else
				control->RemoveAttribute("disabled");
		}
		m_showing = false;
	}

	std::string InstrumentRack::quickControlKey(uint64_t track, int slot) const
	{
		return m_stepOwner + std::to_string(track) + " quick control " + std::to_string(slot);
	}

	void InstrumentRack::quickControls()
	{
		const uint64_t generation = ++m_quickGeneration;
		for (const Json& entry : m_entries)
		{
			const auto track = entry.at("track").get<uint64_t>();
			if (m_expanded.count(track) == 0)
				continue;
			m_binding.sendQuietly("quickControl.list", {{"track", track}},
				[this, alive = std::weak_ptr<bool>(m_alive), generation, track](const engine::Result& result)
				{
					if (alive.expired() || generation != m_quickGeneration || !result.ok())
						return;
					m_quickControls[track] = result.value.at("quickControls");
					showQuickControls(track, m_quickControls.at(track));
				});
		}
	}

	void InstrumentRack::showQuickControls(uint64_t track, const Json& slots)
	{
		if (!m_view || m_expanded.count(track) == 0)
			return;
		m_showing = true;
		for (const Json& listed : slots)
		{
			const Json item = m_binding.playingSlot(listed);
			const int slot = item.at("slot").get<int>();
			Rml::Element* row = m_view->QuerySelector("#instrument-" + std::to_string(track) +
				" .instrument-quick-control[slot=" + std::to_string(slot) + "]");
			if (row == nullptr)
				continue;
			std::string rml = "<span>" + std::to_string(slot + 1) + ". " +
				(item.contains("name") ? R"(<span data-i18n-user="">)" +
							Rml::StringUtilities::EncodeRml(item.at("name").get<std::string>())
									   : "<span>" + localizedText(m_strings, "quickControls.noParameter")) +
				"</span></span>";
			const bool assigned = item.contains("value");
			const bool options = assigned && !item.at("options").empty();
			if (assigned)
			{
				const std::string attributes = R"( class="instrument-quick-value" track=")" + std::to_string(track) +
					R"(" slot=")" + std::to_string(slot) + R"(" data-i18n-user="")";
				if (options)
				{
					rml += "<select" + attributes + "></select>";
				}
				else
				{
					const float minimum = item.at("minimum").get<float>();
					const float maximum = item.at("maximum").get<float>();
					rml += "<valuefield" + attributes + R"( min=")" + widgets::format(minimum) + R"(" max=")" +
						widgets::format(maximum) + R"(" default=")" + widgets::format(item.at("default").get<float>()) +
						R"(" step=")" +
						widgets::format(
							item.at("stepped") == true ? 1.0F : std::max((maximum - minimum) / 100.0F, 0.01F)) +
						R"(" unit=")" + Rml::StringUtilities::EncodeRml(item.at("unit").get<std::string>()) + R"("/>)";
				}
			}
			// Update values in place so replies cannot replace a field during a gesture.
			if (row->GetAttribute<Rml::String>("control-rml", "") != rml)
			{
				row->SetAttribute("control-rml", rml);
				row->SetInnerRML(rml);
			}
			if (!assigned)
				continue;
			Rml::Element* value = row->QuerySelector(".instrument-quick-value");
			if (value == nullptr)
				continue;
			std::string shown =
				options ? item.at("text").get<std::string>() : widgets::format(item.at("value").get<float>());
			if (const Json* pending = m_binding.shown(quickControlKey(track, slot), m_binding.handed()))
				shown = pending->get<std::string>();
			if (options)
			{
				widgets::Options choices;
				for (const Json& option : item.at("options"))
					choices.emplace_back(option.get<std::string>(), option.get<std::string>());
				widgets::fill(*value, choices, shown);
			}
			else
			{
				value->SetAttribute("value", shown);
			}
		}
		m_showing = false;
		m_view->GetContext()->RequestNextUpdate(0);
	}

	const Json* InstrumentRack::entryFor(uint64_t track) const
	{
		const auto found = std::find_if(
			m_entries.begin(), m_entries.end(), [track](const Json& entry) { return entry.at("track") == track; });
		return found != m_entries.end() ? &*found : nullptr;
	}

	std::vector<uint64_t> InstrumentRack::loadedTracks() const
	{
		std::vector<uint64_t> tracks;
		for (const Json& entry : m_entries)
			if (!entry.at("instrument").get<std::string>().empty())
				tracks.push_back(entry.at("track").get<uint64_t>());
		return tracks;
	}

	bool InstrumentRack::globalControlShows(uint64_t track) const
	{
		const Json* entry = entryFor(track);
		if (entry == nullptr || entry->at("instrument").get<std::string>().empty())
			return false;
		if (m_globalOneSlot && track != m_globalFocus)
			return false;
		return m_globalExpanded.count(track) != 0;
	}

	std::string InstrumentRack::globalQuickControlKey(uint64_t track, int slot) const
	{
		return m_stepOwner + std::to_string(track) + " global quick control " + std::to_string(slot);
	}

	void InstrumentRack::globalQuickControls()
	{
		const uint64_t generation = ++m_globalGeneration;
		for (const Json& entry : m_entries)
		{
			if (entry.at("instrument").get<std::string>().empty())
				continue;
			const auto track = entry.at("track").get<uint64_t>();
			if (!globalControlShows(track))
				continue;
			m_binding.sendQuietly("quickControl.globalList", {{"track", track}},
				[this, alive = std::weak_ptr<bool>(m_alive), generation, track](const engine::Result& result)
				{
					if (alive.expired() || generation != m_globalGeneration || !result.ok())
						return;
					const Json slots = result.value.at("quickControls");
					m_globalControls[track] = slots;
					showGlobalQuickControls(track, slots);
				});
		}
	}

	void InstrumentRack::showGlobalQuickControls(uint64_t track, const Json& slots)
	{
		if (!m_view || !globalControlShows(track))
			return;
		m_showing = true;
		for (const Json& listed : slots)
		{
			const Json item = m_binding.playingSlot(listed);
			const int slot = item.at("slot").get<int>();
			Rml::Element* row = m_view->QuerySelector("#instrument-" + std::to_string(track) +
				" .instrument-global-control[slot=" + std::to_string(slot) + "]");
			if (row == nullptr)
				continue;
			std::string rml = "<span>" + std::to_string(slot + 1) + ". ";
			if (item.contains("name"))
				rml += "<span data-i18n-user=\"\">" +
					Rml::StringUtilities::EncodeRml(item.at("name").get<std::string>()) + "</span>";
			else
				rml += "<span>" + localizedText(m_strings, "quickControls.noParameter") + "</span>";
			rml += "</span>";
			const bool assigned = item.contains("value");
			const bool options = assigned && !item.at("options").empty();
			if (assigned)
			{
				const std::string attributes = R"( class="instrument-global-value" track=")" + std::to_string(track) +
					R"(" slot=")" + std::to_string(slot) + R"(" data-i18n-user="")";
				if (options)
				{
					rml += "<select" + attributes + "></select>";
				}
				else
				{
					const float minimum = item.at("minimum").get<float>();
					const float maximum = item.at("maximum").get<float>();
					rml += "<valuefield" + attributes + R"( min=")" + widgets::format(minimum) + R"(" max=")" +
						widgets::format(maximum) + R"(" default=")" + widgets::format(item.at("default").get<float>()) +
						R"(" step=")" +
						widgets::format(
							item.at("stepped") == true ? 1.0F : std::max((maximum - minimum) / 100.0F, 0.01F)) +
						R"(" unit=")" + Rml::StringUtilities::EncodeRml(item.at("unit").get<std::string>()) + R"("/>)";
				}
			}
			if (row->GetAttribute<Rml::String>("control-rml", "") != rml)
			{
				row->SetAttribute("control-rml", rml);
				row->SetInnerRML(rml);
			}
			if (!assigned)
				continue;
			Rml::Element* value = row->QuerySelector(".instrument-global-value");
			if (value == nullptr)
				continue;
			std::string shown =
				options ? item.at("text").get<std::string>() : widgets::format(item.at("value").get<float>());
			if (const Json* pending = m_binding.shown(globalQuickControlKey(track, slot), m_binding.handed()))
				shown = pending->get<std::string>();
			if (options)
			{
				widgets::Options choices;
				for (const Json& option : item.at("options"))
					choices.emplace_back(option.get<std::string>(), option.get<std::string>());
				widgets::fill(*value, choices, shown);
			}
			else
			{
				value->SetAttribute("value", shown);
			}
		}
		m_showing = false;
		m_view->GetContext()->RequestNextUpdate(0);
	}

	void InstrumentRack::showPlaying()
	{
		for (const auto& [track, slots] : m_quickControls)
			if (m_binding.movedSlots(slots))
				showQuickControls(track, slots);
		for (const auto& [track, slots] : m_globalControls)
			if (m_binding.movedSlots(slots))
				showGlobalQuickControls(track, slots);
	}

	void InstrumentRack::refreshGlobalControls()
	{
		if (!m_view)
			return;
		m_showing = true;
		for (const Json& entry : m_entries)
		{
			const auto track = entry.at("track").get<uint64_t>();
			const bool loaded = !entry.at("instrument").get<std::string>().empty();
			Rml::Element* element = m_view->QuerySelector("#instrument-" + std::to_string(track));
			if (element == nullptr)
				continue;
			if (Rml::Element* focus = element->QuerySelector(".instrument-global-focus"))
			{
				setChecked(*focus, loaded && m_globalFocus == track);
				setEnabled(*focus, loaded);
			}
			if (Rml::Element* toggle = element->QuerySelector(".instrument-global-toggle"))
			{
				const bool shows = loaded && globalControlShows(track);
				setChecked(*toggle, shows);
				setEnabled(*toggle, loaded && (!m_globalOneSlot || track == m_globalFocus));
			}
			if (Rml::Element* container = element->QuerySelector(".instrument-global-controls"))
			{
				const bool shows = loaded && globalControlShows(track);
				const bool rows = container->QuerySelector(".instrument-global-control") != nullptr;
				if (shows && !rows)
					container->SetInnerRML(globalRows());
				else if (!shows && rows)
					container->SetInnerRML("");
			}
		}
		m_showing = false;
		keepShown();
		updateTools();
		globalQuickControls();
		if (Rml::Context* context = m_view->GetContext())
			context->RequestNextUpdate(0);
	}

	void InstrumentRack::setGlobalFocus(uint64_t track)
	{
		if (m_globalFocus == track)
		{
			refreshGlobalControls();
			return;
		}
		m_globalFocus = track;
		if (m_globalOneSlot && track != 0)
			m_globalExpanded.insert(track);
		refreshGlobalControls();
		notifyGlobalFocus();
	}

	void InstrumentRack::notifyGlobalFocus()
	{
		// The engine's global quick controls remote control drives the focused instrument (reference manual p. 1090).
		m_binding.send(
			"quickControl.globalRemoteFocus", {{"track", m_globalFocus == 0 ? Json(nullptr) : Json(m_globalFocus)}});
	}

	uint64_t InstrumentRack::focusedFromSelection(const std::vector<uint64_t>& selection) const
	{
		if (!m_project.contains("tracks"))
			return 0;
		for (const uint64_t id : selection)
		{
			const auto found = std::find_if(m_project.at("tracks").begin(), m_project.at("tracks").end(),
				[id](const Json& track) { return track.at("id") == id; });
			if (found == m_project.at("tracks").end())
				continue;
			if (const Json* entry = entryFor(id);
				entry != nullptr && !entry->at("instrument").get<std::string>().empty())
				return id;
			if (found->at("type") != "midi" || found->at("channel") == 0)
				continue;
			const Json channel = found->at("channel");
			const auto playing = std::find_if(m_project.at("channels").begin(), m_project.at("channels").end(),
				[&channel](const Json& each) { return each.at("id") == channel; });
			if (playing == m_project.at("channels").end())
				continue;
			const Json output = playing->value("output", Json(0));
			for (const Json& entry : m_entries)
				if (entry.at("channel") == output && !entry.at("instrument").get<std::string>().empty())
					return entry.at("track").get<uint64_t>();
		}
		return 0;
	}

	void InstrumentRack::selectionChanged(const std::vector<uint64_t>& selection)
	{
		if (selection == m_selection)
			return;
		m_selection = selection;
		if (!m_globalFocusFollows)
			return;
		const uint64_t focus = focusedFromSelection(selection);
		if (focus != 0 && focus != m_globalFocus)
			setGlobalFocus(focus);
	}

	void InstrumentRack::updateInputs()
	{
		if (!m_inputsMenu || m_inputsFor == 0 || !m_project.contains("channels"))
			return;
		std::map<uint64_t, const Json*> channels;
		for (const Json& channel : m_project.at("channels"))
			channels[channel.at("id").get<uint64_t>()] = &channel;
		std::string rml;
		for (const Json& track : m_project.at("tracks"))
		{
			const auto found = channels.find(track.at("channel").get<uint64_t>());
			if (found == channels.end())
				continue;
			const Json& channel = *found->second;
			const Json& sends = channel.at("midiSends");
			const bool direct = track.at("type") == "midi" && channel.at("output") == m_inputsFor;
			const bool send = sends.at("bypass") == false &&
				std::any_of(sends.at("slots").begin(), sends.at("slots").end(),
					[this](const Json& slot)
					{
						return slot.at("on") == true && !slot.at("effect").get<std::string>().empty() &&
							slot.at("output") == m_inputsFor;
					});
			if (!direct && !send)
				continue;
			const StringTable::Arguments name = {{"name", track.at("name").get<std::string>()}};
			rml += R"(<menuitem class="instrument-input-select" track=")" + track.at("id").dump() + R"(">)" +
				localizedRml(m_strings, "instrumentRack.inputSelect", name) + "</menuitem>";
			for (const auto& [flag, label] :
				{std::pair{"mute", "instrumentRack.inputMute"}, std::pair{"solo", "instrumentRack.inputSolo"}})
				rml += std::string(R"(<menuitem class="instrument-input-)") + flag + R"(" channel=")" +
					channel.at("id").dump() + R"(")" + (channel.at(flag).get<bool>() ? " checked" : "") + ">" +
					localizedRml(m_strings, label, name) + "</menuitem>";
		}
		if (rml.empty())
			rml = R"(<menuitem class="instrument-input-empty" disabled>)" +
				localizedText(m_strings, "instrumentRack.noInputs") + "</menuitem>";
		if (!m_outputs.empty())
			rml += R"(<menuseparator/><menuitem class="instrument-group" disabled>)" +
				localizedText(m_strings, "instrumentRack.activateOutputs") + "</menuitem>";
		for (const Json& output : m_outputs)
			rml += R"(<menuitem class="instrument-output" output=")" + output.at("output").dump() + R"(")" +
				(output.at("return") != 0 ? " checked" : "") + R"( data-i18n-user="">)" +
				Rml::StringUtilities::EncodeRml(output.at("name").get<std::string>()) + "</menuitem>";
		if (rml != m_inputsShown)
		{
			m_inputsShown = std::move(rml);
			m_inputsMenu->SetInnerRML(m_inputsShown);
		}
	}

	void InstrumentRack::message(const std::string& text)
	{
		if (m_view)
		{
			m_view->QuerySelector("#instrument-rack-message")->SetInnerRML(Rml::StringUtilities::EncodeRml(text));
			m_view->GetContext()->RequestNextUpdate(0);
		}
	}

	void InstrumentRack::compareJobEnded(const Json& job)
	{
		if (job.at("state") != "running" && m_compareJobs.erase(job.at("id").get<uint64_t>()) != 0 &&
			job.at("state") == "failed")
			message(job.value("error", std::string()));
	}

	void InstrumentRack::ProcessEvent(Rml::Event& event)
	{
		if (m_showing)
			return;
		if (event.GetId() == Rml::EventId::Change)
		{
			if (const Rml::Element* search = event.GetTargetElement(); search != nullptr &&
				search->IsClassSet("insert-search") && m_selectorMenu &&
				search->GetParentNode() == m_selectorMenu.get())
			{
				// The search keeps the instruments whose name or category has the text.
				filterCollectionMenu(
					*m_selectorMenu.get(), "instrument", search->GetAttribute<Rml::String>("value", ""));
				return;
			}
			if (const Rml::Element* control = event.GetTargetElement(); control != nullptr &&
				(control->IsClassSet("instrument-global-value") || control->IsClassSet("instrument-quick-value")))
			{
				const bool global = control->IsClassSet("instrument-global-value");
				const auto track = control->GetAttribute<uint64_t>("track", 0);
				const int slot = control->GetAttribute<int>("slot", 0);
				const std::map<uint64_t, Json>& controls = global ? m_globalControls : m_quickControls;
				const auto listed = controls.find(track);
				if (listed == controls.end() || static_cast<size_t>(slot) >= listed->second.size())
					return;
				const bool options = control->GetTagName() == "select";
				const std::string shown = options ? event.GetParameter<Rml::String>("value", "")
												  : widgets::format(event.GetParameter<float>("value", 0.0F));
				Json steps = quickControlStep(listed->second.at(static_cast<size_t>(slot)),
					options ? Json(shown) : Json(event.GetParameter<float>("value", 0.0F)));
				if (steps.empty())
					return;
				m_binding.sendStep(
					event.GetParameter<int>("gesture", 0),
					global ? globalQuickControlKey(track, slot) : quickControlKey(track, slot),
					m_strings.text(global ? "undo.changeGlobalQuickControl" : "undo.changeInstrumentQuickControl"),
					std::move(steps),
					[this, alive = std::weak_ptr<bool>(m_alive), global](const engine::Result& result)
					{
						if (alive.expired())
							return;
						message(result.error);
						if (global)
							globalQuickControls();
						else
							quickControls();
					},
					shown);
				return;
			}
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
			if (select != nullptr && select->GetId() == "instrument-find")
			{
				const auto entry = std::find_if(m_entries.begin(), m_entries.end(),
					[select](const Json& item) { return item.at("track").dump() == select->GetValue(); });
				locate(entry == m_entries.end() ? 0 : entry->at("track").get<uint64_t>());
				return;
			}
			if (select != nullptr && select->IsClassSet("instrument-program"))
			{
				const auto id = select->GetAttribute<uint64_t>("channel", 0);
				std::string command = "instrument.loadProgram";
				Json parameters = select->GetValue().empty() ? Json() : Json{{"program", select->GetValue()}};
				for (const Json& channel : m_project.at("channels"))
					if (channel.at("id") == id && InstrumentChoices::external(channel))
					{
						command = "channel.set";
						parameters = midipatches::choose(channel, select->GetValue());
					}
				if (!parameters.is_null())
				{
					parameters["channel"] = id;
					m_binding.send(command, parameters,
						[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
						{
							if (!alive.expired())
								message(result.error);
						});
				}
				return;
			}
			return;
		}
		Rml::Element* button = event.GetTargetElement();
		while (button != nullptr && button != m_view.get() && button->GetTagName() != "button" &&
			button->GetTagName() != "menuitem")
			button = button->GetParentNode();
		if (button == nullptr)
			return;
		if (event.GetId() == Rml::EventId::Mousedown)
		{
			if (event.GetParameter("button", 0) == 1 && button->IsClassSet("instrument-edit"))
				m_editorFor = button->GetAttribute<uint64_t>("channel", 0);
			return;
		}
		if (button->GetId() == "instrument-generic-editor" && m_editorFor != 0)
		{
			m_editInstrument(m_editorFor, true);
			return;
		}
		if (button->IsClassSet("instrument-selector"))
		{
			m_selectorFor = button->GetAttribute<uint64_t>("channel", 0);
			fillSelector();
			if (m_selectorMenu)
			{
				Rml::Vector2f position = button->GetAbsoluteOffset(Rml::BoxArea::Border);
				position.y += button->GetBox().GetSize(Rml::BoxArea::Border).y;
				openMenu(*m_selectorMenu.get(), position);
			}
			return;
		}
		if (button->IsClassSet("instrument-choice") || button->IsClassSet("instrument-none"))
		{
			m_binding.send("channel.set",
				{{"channel", m_selectorFor}, {"instrument", button->GetAttribute<Rml::String>("instrument", "")}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired())
						message(result.error);
				});
			return;
		}
		if (button->IsClassSet("instrument-collection"))
		{
			m_binding.send("plugins.collectionActivate",
				{{"kind", "instrument"}, {"name", button->GetAttribute<Rml::String>("collection", "")}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired())
						message(result.error);
				});
			return;
		}
		if ((button->IsClassSet("instrument-sort-category") || button->IsClassSet("instrument-sort-vendor")) &&
			!button->HasAttribute("disabled"))
		{
			const std::string sort = button->IsClassSet("instrument-sort-vendor") ? "vendor" : "category";
			m_sort = m_sort == sort ? "" : sort; // the click closes the menu: it is filled again when it opens
			return;
		}
		if (button->IsClassSet("instrument-presets"))
		{
			m_presetInstrument(*button, button->GetAttribute<uint64_t>("channel", 0));
			return;
		}
		if (button->IsClassSet("instrument-inputs"))
		{
			m_inputsFor = button->GetAttribute<uint64_t>("channel", 0);
			m_outputs = Json::array();
			updateInputs();
			Rml::Vector2f position = button->GetAbsoluteOffset(Rml::BoxArea::Border);
			position.y += button->GetBox().GetSize(Rml::BoxArea::Border).y;
			if (m_inputsMenu)
				openMenu(*m_inputsMenu.get(), position);
			// A plugin instrument with further outputs lists them below, to activate them (reference manual p. 987);
			// the longer menu is placed again.
			m_binding.send("instrument.outputs", {{"channel", m_inputsFor}},
				[this, position, channel = m_inputsFor, alive = std::weak_ptr<bool>(m_alive)](
					const engine::Result& result)
				{
					// A built-in instrument has no further outputs, and the menu may be closed by now.
					if (alive.expired() || !result.ok() || channel != m_inputsFor || !m_inputsMenu ||
						!m_inputsMenu->IsClassSet("open"))
						return;
					m_outputs = Json::array();
					for (const Json& output : result.value.at("outputs"))
						if (output.at("main") == false)
							m_outputs.push_back(output);
					if (m_outputs.empty())
						return;
					updateInputs();
					openMenu(*m_inputsMenu.get(), position);
				});
			return;
		}
		if (button->IsClassSet("instrument-output"))
		{
			m_binding.send("instrument.setOutputActive",
				{{"channel", m_inputsFor}, {"output", button->GetAttribute<uint32_t>("output", 0)},
					{"active", !button->HasAttribute("checked")}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired())
						message(result.error);
				});
			return;
		}
		if (button->IsClassSet("instrument-input-select"))
		{
			m_selectTrack(button->GetAttribute<uint64_t>("track", 0));
			return;
		}
		if (button->IsClassSet("instrument-input-mute") || button->IsClassSet("instrument-input-solo"))
		{
			const char* flag = button->IsClassSet("instrument-input-mute") ? "mute" : "solo";
			m_binding.send("channel.set",
				{{"channel", button->GetAttribute<uint64_t>("channel", 0)}, {flag, !button->HasAttribute("checked")}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired())
						message(result.error);
				});
			return;
		}
		if (button->IsClassSet("instrument-freeze"))
		{
			if (m_view)
				m_freezeInstrument(*m_view.get(), button->GetAttribute<uint64_t>("track", 0));
			return;
		}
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
		if (button->GetId() == "instrument-quick-all")
		{
			const bool expanded = !button->HasAttribute("checked");
			for (const Json& entry : m_entries)
				expand(entry.at("track").get<uint64_t>(), expanded);
			updateTools();
			quickControls();
			return;
		}
		if (button->GetId() == "instrument-global-all")
		{
			const bool expanded = !button->HasAttribute("checked");
			for (const uint64_t track : loadedTracks())
				if (expanded)
					m_globalExpanded.insert(track);
				else
					m_globalExpanded.erase(track);
			refreshGlobalControls();
			return;
		}
		if (button->IsClassSet("instrument-global-toggle"))
		{
			if (!button->HasAttribute("disabled"))
			{
				const auto track = button->GetAttribute<uint64_t>("track", 0);
				if (globalControlShows(track))
					m_globalExpanded.erase(track);
				else
					m_globalExpanded.insert(track);
				refreshGlobalControls();
			}
			return;
		}
		if (button->IsClassSet("instrument-global-focus"))
		{
			if (!button->HasAttribute("disabled"))
				setGlobalFocus(button->GetAttribute<uint64_t>("track", 0));
			return;
		}
		if (button->GetId() == "instrument-focus-prev" || button->GetId() == "instrument-focus-next")
		{
			const std::vector<uint64_t> loaded = loadedTracks();
			if (loaded.size() < 2)
				return;
			const auto current = std::find(loaded.begin(), loaded.end(), m_globalFocus);
			const bool next = button->GetId() == "instrument-focus-next";
			int index = 0;
			if (current == loaded.end())
				index = next ? -1 : 0;
			else
				index = static_cast<int>(current - loaded.begin());
			if (next)
				++index;
			else
				--index;
			index = (index + static_cast<int>(loaded.size())) % static_cast<int>(loaded.size());
			setGlobalFocus(loaded.at(static_cast<size_t>(index)));
			return;
		}
		if (button->GetId() == "instrument-global-one")
		{
			m_globalOneSlot = !m_globalOneSlot;
			if (m_globalOneSlot && m_globalFocus != 0)
				m_globalExpanded.insert(m_globalFocus);
			refreshGlobalControls();
			return;
		}
		if (button->GetId() == "instrument-focus-follow")
		{
			m_globalFocusFollows = !m_globalFocusFollows;
			const uint64_t focus = focusedFromSelection(m_selection);
			if (m_globalFocusFollows && focus != 0 && focus != m_globalFocus)
				setGlobalFocus(focus);
			else
				refreshGlobalControls();
			return;
		}
		if (button->IsClassSet("instrument-quick-toggle"))
		{
			const auto track = button->GetAttribute<uint64_t>("track", 0);
			expand(track, m_expanded.count(track) == 0);
			updateTools();
			quickControls();
			return;
		}
		if (button->IsClassSet("instrument-active") || button->IsClassSet("instrument-ab"))
		{
			const bool active = button->IsClassSet("instrument-active");
			const auto channel = button->GetAttribute<uint64_t>("channel", 0);
			const bool compare = !active && button->HasAttribute("hosted");
			Json parameters = {{compare ? "slot" : "channel", channel}};
			const char* command = compare ? "plugin.compare" : "instrument.switchSettings";
			if (active)
			{
				parameters["active"] = !button->HasAttribute("checked");
				command = "instrument.setActive";
			}
			m_binding.send(command, parameters,
				[this, alive = std::weak_ptr<bool>(m_alive), compare](const engine::Result& result)
				{
					if (alive.expired())
						return;
					message(result.error);
					if (compare && result.ok())
					{
						const auto id = result.value.at("job").at("id").get<uint64_t>();
						m_compareJobs.insert(id);
						m_binding.send("job.get", {{"job", id}},
							[this, alive](const engine::Result& state)
							{
								if (!alive.expired() && state.ok())
									compareJobEnded(state.value.at("job"));
							});
					}
				});
			return;
		}
		if (button->IsClassSet("instrument-edit"))
		{
			m_editInstrument(button->GetAttribute<uint64_t>("channel", 0), false);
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
				if (alive.expired())
					return;
				message(result.error);
				if (result.ok())
					m_selectTrack(result.value.at("track").at("id").get<uint64_t>());
			});
	}
}
