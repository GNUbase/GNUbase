// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/mappingassistant.h"

#include "platform/log.h"
#include "ui/keycommands.h"
#include "ui/stringtable.h"
#include "ui/surfaceview.h"
#include "ui/textcase.h"
#include "ui/widgets.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr std::array<Rml::EventId, 6> g_events = {Rml::EventId::Click, Rml::EventId::Dblclick,
			Rml::EventId::Change, Rml::EventId::Keydown, Rml::EventId::Mousedown, Rml::EventId::Resize};

		constexpr double g_zoomStep = 1.25;
		constexpr double g_minZoom = 0.25;
		constexpr double g_maxZoom = 8.0;
		// How far a value field's value, which shows a tenth of a percent, may be from the mapping's.
		constexpr double g_shareStep = 0.0005;

		// ponytail: a search lists at most this many functions, and a last row says that there are more; draw only the
		// rows in view if users need to scroll through more matches than that.
		constexpr size_t g_maxFound = 300;

		// The mapping list's columns and their headers' string ids.
		struct Column
		{
			const char* id;
			const char* stringId;
		};
		constexpr std::array<Column, 4> g_columns = {
			{{"control", "mappingAssistant.columnControl"}, {"function", "mappingAssistant.columnFunction"},
				{"type", "mappingAssistant.columnType"}, {"page", "mappingAssistant.columnPageType"}}};

		void setText(Rml::Element* element, const std::string& text)
		{
			if (element == nullptr)
				return;
			const std::string rml = encodeRml(text);
			if (element->GetInnerRML() != rml)
				element->SetInnerRML(rml);
		}

		void setAttribute(Rml::Element* element, const char* attribute, bool set)
		{
			if (element == nullptr || element->HasAttribute(attribute) == set)
				return;
			if (set)
				element->SetAttribute(attribute, "");
			else
				element->RemoveAttribute(attribute);
		}

		void setClass(Rml::Element* element, const char* name, bool set)
		{
			if (element != nullptr && element->IsClassSet(name) != set)
				element->SetClass(name, set);
		}

		// The number in a row's value, such as f12, or nothing.
		std::optional<size_t> indexOf(const std::string& value)
		{
			if (value.size() < 2)
				return std::nullopt;
			return static_cast<size_t>(std::strtoull(value.c_str() + 1, nullptr, 10));
		}

		// A command with its parameters as the key commands dialog writes it.
		std::string commandName(const Json& command)
		{
			std::string text;
			for (const auto& [name, value] : command.at("parameters").items())
			{
				if (!text.empty())
					text += ", ";
				text += name;
				text += ": ";
				text += value.is_string() ? value.get<std::string>() : value.dump();
			}
			const auto id = command.at("command").get<std::string>();
			return text.empty() ? id : id + " (" + text + ")";
		}

		std::string areaOf(const std::string& command)
		{
			return command.substr(0, command.find('.'));
		}

		const char* typeId(const std::string& target)
		{
			if (target == "parameter")
				return "mappingAssistant.typeParameter";
			return target == "page" ? "mappingAssistant.typeAction" : "mappingAssistant.typeCommand";
		}

		// What decides which parameters a channel has and changes with channel.changed alone: its instrument and the
		// MIDI effects in its slots.
		Json devicesOf(const Json& channel)
		{
			Json effects = Json::array();
			for (const char* section : {"midiInserts", "midiSends"})
				for (const Json& slot : channel.value(section, Json::object()).value("slots", Json::array()))
					effects.push_back(slot.value("effect", std::string()));
			return {channel.value("instrument", std::string()), std::move(effects)};
		}

		uint64_t trackOf(const Json& remote)
		{
			const Json track = remote.value("track", Json());
			return track.is_number_unsigned() ? track.get<uint64_t>() : 0;
		}
	}

	MappingAssistant::MappingAssistant(EngineBinding& binding, ProjectReads& reads, const StringTable& strings,
		const KeyCommands& keys, Rml::ElementDocument& document)
		: m_binding(binding), m_reads(reads), m_strings(strings), m_keys(keys), m_document(document.GetObserverPtr()),
		  m_commands(keys.commands())
	{
		for (const Rml::EventId id : g_events)
			document.AddEventListener(id, this);
		document.AddEventListener(g_treeToggleEvent, this);
		m_subscriptions.push_back(
			binding.on("controllerSurface.changed", [this](const engine::Event&) { requestList(); }));
		m_subscriptions.push_back(
			binding.on("controllerSurface.touched", [this](const engine::Event& event) { controlTouched(event); }));
		m_subscriptions.push_back(
			binding.on("automation.touched", [this](const engine::Event& event) { functionTouched(event); }));
		m_subscriptions.push_back(binding.on("genericRemote.changed",
			[this](const engine::Event& event)
			{
				if (const uint64_t track = trackOf(event.data); track != std::exchange(m_focusTrack, track))
					render();
			}));
		m_subscriptions.push_back(binding.on("history.changed",
			[this](const engine::Event& event)
			{
				if (!changedOnly(event, {"channel.changed", "bus.volume.changed", "bus.sections.changed"}))
					requestProject();
			}));
		m_subscriptions.push_back(
			binding.on("channel.changed", [this](const engine::Event& event) { channelChanged(event); }));
		m_subscriptions.push_back(binding.on("project.reset",
			[this](const engine::Event&)
			{
				m_parameters.clear(); // the ids start again
				pick(nullptr);        // a channel of the project that is gone
				requestProject();
			}));
		// A hosted instrument may tell its parameters only after it loaded.
		m_subscriptions.push_back(binding.on("instrument.parametersChanged",
			[this](const engine::Event& event)
			{
				if (!event.data.value("metadata", false) || !event.data.contains("channel"))
					return;
				m_parametersAsked.erase(event.data.at("channel").get<uint64_t>());
				render();
			}));
		message({});
		render();
		requestList();
		requestProject();
		m_binding.send("genericRemote.setup", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_focusTrack = trackOf(result.value);
				render();
			});
	}

	MappingAssistant::~MappingAssistant()
	{
		*m_alive = false;
		if (Rml::Element* dialog = m_nameDialog.get())
			dialog->RemoveEventListener(g_dialogCloseEvent, this);
		if (Rml::Element* document = m_document.get())
		{
			for (const Rml::EventId id : g_events)
				document->RemoveEventListener(id, this);
			document->RemoveEventListener(g_treeToggleEvent, this);
		}
	}

	void MappingAssistant::show(const std::string& surface, const std::string& control)
	{
		if (!surface.empty() && surface != m_surface)
		{
			m_surface = surface;
			m_control.clear();
			m_mapping.clear();
			m_zoom = 1.0;
		}
		if (!control.empty())
			chooseControl(control);
		render();
	}

	Rml::Element* MappingAssistant::find(const char* selector) const
	{
		Rml::Element* document = m_document.get();
		return document != nullptr ? document->QuerySelector(selector) : nullptr;
	}

	void MappingAssistant::message(const std::string& text)
	{
		setText(find("#mapping-message"), text.empty() ? m_strings.text("mappingAssistant.hint") : text);
	}

	// What the engine has

	void MappingAssistant::requestList()
	{
		m_binding.send("controllerSurface.list", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				// While a mapping's change is out, the list is older than what the window shows; the last one's answer
				// asks again.
				if (!alive.expired() && result.ok() && !m_mappingSent)
					takeList(result.value);
			});
	}

	void MappingAssistant::takeList(const Json& list)
	{
		m_list = list;
		Json& surfaces = m_list.at("surfaces");
		for (Json& each : surfaces)
			each.erase("touched"); // the surface marks the control that is chosen instead
		if (surface() == nullptr)
		{
			m_surface = surfaces.empty() ? std::string() : surfaces.at(0).at("surface").get<std::string>();
			m_control.clear();
			m_mapping.clear();
		}
		const Json* shown = surface();
		if (shown == nullptr ||
			std::none_of(shown->at("controls").begin(), shown->at("controls").end(),
				[this](const Json& control) { return control.at("name") == m_control; }))
			m_control.clear();
		// A control that was chosen before the list was here selects its mapping now, as chooseControl does.
		if (shown != nullptr && m_mapping.empty() && activeMapping(*shown, m_control) != nullptr)
			m_mapping = m_control;
		render();
	}

	void MappingAssistant::requestProject()
	{
		m_reads.read(
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				std::map<uint64_t, Json> devices;
				for (const Json& channel : result.value.value("channels", Json::array()))
					devices[channel.value("id", uint64_t{0})] = devicesOf(channel);
				m_channels.clear();
				for (const Json& track : result.value.value("tracks", Json::array()))
					if (const auto channel = track.value("channel", uint64_t{0}); channel != 0)
						m_channels.push_back(
							{channel, track.value("id", uint64_t{0}), track.value("name", std::string()),
								track.value("type", std::string()) == "midi", devices[channel]});
				m_parametersAsked.clear(); // an insert may have come or gone; the names shown stay until the answer
				render();
			});
	}

	void MappingAssistant::requestParameters(uint64_t channel)
	{
		if (!m_parametersAsked.insert(channel).second)
			return;
		m_binding.send("parameter.list", {{"channel", channel}},
			[this, alive = std::weak_ptr<bool>(m_alive), channel](const engine::Result& result)
			{
				if (alive.expired())
					return;
				Json names = Json::array(); // without the values, which change with every fader
				for (const Json& parameter :
					result.ok() ? result.value.value("parameters", Json::array()) : Json::array())
					names.push_back({{"name", parameter.at("name")}, {"target", parameter.at("target")}});
				const auto known = m_parameters.find(channel);
				if (known != m_parameters.end() && known->second == names)
					return;
				m_parameters[channel] = std::move(names);
				render();
			});
	}

	void MappingAssistant::channelChanged(const engine::Event& event)
	{
		const auto described = event.data.find("channel");
		if (described == event.data.end() || !described->is_object())
			return;
		const auto id = described->value("id", uint64_t{0});
		const auto found = std::find_if(
			m_channels.begin(), m_channels.end(), [id](const Channel& channel) { return channel.id == id; });
		Json devices = devicesOf(*described);
		if (found == m_channels.end() || found->devices == devices)
			return;
		found->devices = std::move(devices);
		// A parameter of the instrument or an effect that the user chose may mean another one now.
		if (m_function.is_object() && m_function.value("type", std::string()) == "parameter" &&
			channelAt(m_function.value("channel", Json())) == id)
			if (const auto type = m_function.at("target").value("type", std::string());
				type == "instrument" || type == "midiEffect")
				pick(nullptr);
		m_parametersAsked.erase(id);
		render();
	}

	const Json* MappingAssistant::surface() const
	{
		if (!m_list.is_object())
			return nullptr;
		for (const Json& each : m_list.at("surfaces"))
			if (each.at("surface") == m_surface)
				return &each;
		return nullptr;
	}

	const Json* MappingAssistant::selectedMapping() const
	{
		const Json* shown = surface();
		return shown != nullptr && !m_mapping.empty() ? activeMapping(*shown, m_mapping) : nullptr;
	}

	size_t MappingAssistant::focusedPosition() const
	{
		const auto found = std::find_if(m_channels.begin(), m_channels.end(),
			[this](const Channel& channel) { return channel.track == m_focusTrack; });
		return found != m_channels.end() ? static_cast<size_t>(found - m_channels.begin()) : 0;
	}

	uint64_t MappingAssistant::channelAt(const Json& position) const
	{
		const size_t index = position.is_number() ? position.get<size_t>() : focusedPosition();
		return index < m_channels.size() ? m_channels.at(index).id : 0;
	}

	std::string MappingAssistant::describe(const Json* mapping)
	{
		return describeMapping(
			m_strings, m_keys, mapping, [this](const Json& target) { return parameterName(target); });
	}

	std::string MappingAssistant::parameterName(const Json& target)
	{
		const Json& parameter = target.at("target");
		if (const uint64_t channel = channelAt(target.value("channel", Json())); channel != 0)
		{
			requestParameters(channel);
			if (const auto known = m_parameters.find(channel); known != m_parameters.end())
				for (const Json& each : known->second)
					if (each.at("target") == parameter)
						return each.at("name").get<std::string>();
		}
		return commonParameterName(m_strings, parameter.value("type", std::string()));
	}

	// Choosing a control and a function

	bool MappingAssistant::checked(const char* selector) const
	{
		const Rml::Element* button = find(selector);
		return button != nullptr && button->HasAttribute("checked");
	}

	void MappingAssistant::controlTouched(const engine::Event& event)
	{
		if (event.data.value("surface", std::string()) == m_surface && !checked("#mapping-bypass-control"))
			chooseControl(event.data.value("control", std::string()));
	}

	void MappingAssistant::functionTouched(const engine::Event& event)
	{
		const Json& touched = event.data.at("touched");
		// A MIDI control that moves its parameter chooses no function: it is itself what the user chooses.
		if (touched.empty() || !event.data.value("held", true) || checked("#mapping-bypass-function"))
			return;
		const Json& target = touched.at(0).at("target");
		const auto channel = touched.at(0).value("channel", uint64_t{0});
		const auto found = std::find_if(
			m_channels.begin(), m_channels.end(), [channel](const Channel& each) { return each.id == channel; });
		if (found == m_channels.end())
			return; // a bus, which no mapping can name
		if (const auto type = target.value("type", std::string()); found->midi && (type == "volume" || type == "pan"))
			return; // a MIDI channel's, which parameter.get doesn't know
		pick({{"type", "parameter"}, {"channel", static_cast<size_t>(found - m_channels.begin())}, {"target", target}});
	}

	void MappingAssistant::chooseControl(const std::string& control)
	{
		if (control == m_control)
			return;
		m_control = control;
		if (const Json* shown = surface(); shown != nullptr && activeMapping(*shown, control) != nullptr)
			m_mapping = control;
		message({});
		renderChoice();
		renderMappings();
		renderConfiguration();
	}

	void MappingAssistant::pick(const Json& target)
	{
		if (target == m_function)
			return;
		m_function = target;
		message({});
		renderChoice();
		selectFunction();
	}

	void MappingAssistant::send(const std::string& command, Json parameters)
	{
		message({});
		m_binding.send(command, std::move(parameters),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && !result.ok())
					message(result.error);
			});
	}

	void MappingAssistant::apply()
	{
		const Json* shown = surface();
		if (shown == nullptr || m_control.empty() || m_function.is_null())
			return;
		m_mapping = m_control;
		sendMapping(
			{{"surface", m_surface}, {"page", shown->at("page")}, {"control", m_control}, {"target", m_function}});
		m_control.clear();
		pick(nullptr);
	}

	void MappingAssistant::sendMapping(Json mapping)
	{
		if (m_mappingSent)
		{
			// A drag of a value sends its newest one once the engine took the one before.
			const auto control = mapping.at("control").get<std::string>();
			m_nextMappings[control] = std::move(mapping);
			return;
		}
		m_mappingSent = true;
		message({});
		m_binding.send("controllerSurface.map", std::move(mapping),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_mappingSent = false;
				if (!result.ok())
					message(result.error);
				if (m_nextMappings.empty())
				{
					requestList();
					return;
				}
				Json next = std::move(m_nextMappings.begin()->second);
				m_nextMappings.erase(m_nextMappings.begin());
				sendMapping(std::move(next));
			});
	}

	void MappingAssistant::configure(const Json& changes)
	{
		const Json* mapping = selectedMapping();
		if (mapping == nullptr)
			return;
		Json next = *mapping;
		next.update(changes);
		if (next == *mapping)
			return; // a widget that echoes what it shows
		next["user"] = true;
		// The mapping as it will be, which the next change builds on.
		for (Json& each : m_list.at("surfaces"))
			if (each.at("surface") == m_surface)
				for (Json& page : each.at("pages"))
					if (page.at("name") == each.at("page"))
						page.at("mappings")[m_mapping] = next;
		next.erase("user");
		next["surface"] = m_surface;
		next["page"] = surface()->at("page");
		next["control"] = m_mapping;
		sendMapping(std::move(next));
		renderMappings();
		renderConfiguration();
	}

	void MappingAssistant::setFocusMode(bool fixed)
	{
		const Json* mapping = selectedMapping();
		if (mapping == nullptr || mapping->at("target").value("type", std::string()) != "parameter")
			return;
		Json target = mapping->at("target");
		if (target.value("channel", Json()).is_null() != fixed)
			return;
		target["channel"] = nullptr;
		if (fixed)
			target["channel"] = focusedPosition(); // the track that has the focus now keeps it
		configure({{"target", target}});
	}

	// Mapping pages

	void MappingAssistant::askPageName(const std::string& renaming, const std::string& copyOf)
	{
		auto* document = dynamic_cast<Rml::ElementDocument*>(m_document.get());
		if (m_nameDialog || document == nullptr || document->GetContext() == nullptr || surface() == nullptr)
			return;
		const std::string path =
			std::filesystem::u8path(document->GetSourceURL()).replace_filename("mapping-page.rml").generic_u8string();
		Rml::ElementDocument* dialog = document->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
		{
			logging::warning("The mapping assistant can't open the dialog {}", path);
			return;
		}
		m_renaming = renaming;
		m_copyOf = copyOf;
		std::string title = m_strings.text("mappingAssistant.addPage");
		if (!renaming.empty())
			title = m_strings.text("mappingAssistant.renamePage");
		else if (!copyOf.empty())
			title = m_strings.text("mappingAssistant.duplicatePage");
		dialog->SetTitle(title);
		setText(dialog->QuerySelector(".dialog-titlebar"), title);
		if (auto* field = dynamic_cast<Rml::ElementFormControlInput*>(dialog->GetElementById("mapping-page-name")))
		{
			field->SetValue(renaming);
			field->Focus();
			field->Select();
		}
		m_nameDialog = dialog->GetObserverPtr();
		dialog->AddEventListener(g_dialogCloseEvent, this);
		dialog->Show(Rml::ModalFlag::Modal);
	}

	void MappingAssistant::pageNamed(const Rml::Event& event)
	{
		Rml::Element* dialog = m_nameDialog.get();
		if (dialog == nullptr)
			return;
		dialog->RemoveEventListener(g_dialogCloseEvent, this);
		m_nameDialog.reset();
		const auto* field = dynamic_cast<Rml::ElementFormControl*>(dialog->QuerySelector("#mapping-page-name"));
		if (event.GetParameter<Rml::String>("result", "") != "ok" || field == nullptr || field->GetValue().empty())
			return;
		const std::string name = field->GetValue();
		if (!m_renaming.empty())
		{
			send("controllerSurface.renamePage", {{"surface", m_surface}, {"page", m_renaming}, {"name", name}});
			return;
		}
		Json page = {{"surface", m_surface}, {"page", name}};
		if (!m_copyOf.empty())
			page["copyOf"] = m_copyOf;
		// The new page shows, as the next mappings are for it.
		m_binding.send("controllerSurface.addPage", std::move(page),
			[this, alive = std::weak_ptr<bool>(m_alive), surface = m_surface, name](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (result.ok())
					send("controllerSurface.set", {{"surface", surface}, {"page", name}});
				else
					message(result.error);
			});
	}

	// What shows

	void MappingAssistant::render()
	{
		if (!m_document)
			return;
		renderSurface();
		renderChoice();
		renderPages();
		renderMappings();
		renderConfiguration();
		renderFunctions();
	}

	void MappingAssistant::renderChoice()
	{
		setText(find("#mapping-control"), m_control.empty() ? m_strings.text("mappingAssistant.noControl") : m_control);
		const Json chosen = {{"target", m_function}};
		setText(find("#mapping-function"),
			m_function.is_null() ? m_strings.text("mappingAssistant.noFunction") : describe(&chosen));
		setAttribute(find("#mapping-apply"), "disabled", m_control.empty() || m_function.is_null());
		setAttribute(find("#mapping-reset"), "disabled", m_control.empty() && m_function.is_null());
		// Only the marks: with other elements in between, two clicks are no double click.
		Rml::ElementList controls;
		if (Rml::Element* canvas = find("#mapping-surface .midi-surface-canvas"))
			canvas->QuerySelectorAll(controls, ".midi-control");
		for (Rml::Element* control : controls)
			setClass(control, "touched", control->GetAttribute<Rml::String>("control", "") == m_control);
	}

	void MappingAssistant::renderSurface()
	{
		auto* document = dynamic_cast<Rml::ElementDocument*>(m_document.get());
		Rml::Element* area = find("#mapping-surface");
		Rml::Element* canvas = find("#mapping-surface .midi-surface-canvas");
		if (document == nullptr || area == nullptr || canvas == nullptr)
			return;
		const Json* shown = surface();
		setClass(canvas, "hidden", shown == nullptr);
		setClass(find("#mapping-empty"), "hidden", shown != nullptr);
		setText(find("#mapping-surface-name"), shown != nullptr ? m_surface : std::string());
		for (const char* control : {"#mapping-zoom-out", "#mapping-zoom-in", "#mapping-zoom-fit"})
			setAttribute(find(control), "disabled", shown == nullptr);
		if (shown == nullptr)
			return;
		document->UpdateDocument(); // the size that the surface has room in
		drawSurface(
			*canvas, *shown, surfaceRoom(*area), m_zoom, [this](const Json* mapping) { return describe(mapping); },
			[this](const std::string& control) { return std::string(control == m_control ? " touched" : ""); });
	}

	void MappingAssistant::renderPages()
	{
		const Json* shown = surface();
		const Json* page = shown != nullptr ? activePage(*shown) : nullptr;
		widgets::Options options;
		if (shown != nullptr)
			for (const Json& each : shown->at("pages"))
				options.emplace_back(each.at("name").get<std::string>(), each.at("name").get<std::string>());
		if (Rml::Element* pages = find("#mapping-page"))
		{
			m_showing = true;
			widgets::fill(*pages, options, shown != nullptr ? shown->at("page").get<std::string>() : std::string());
			widgets::markUserOptions(*pages);
			m_showing = false;
		}
		for (const char* control : {"#mapping-page", "#mapping-page-settings", "#mapping-page-add"})
			setAttribute(find(control), "disabled", page == nullptr);
		const bool factory = page == nullptr || page->at("factory").get<bool>(); // the script's pages stay
		setAttribute(find("#mapping-page-delete"), "disabled", factory);
		setAttribute(find("#mapping-page-rename"), "disabled", factory);
	}

	void MappingAssistant::renderMappings()
	{
		Rml::Element* head = find("#mapping-head");
		Rml::Element* body = find("#mapping-rows");
		Rml::Element* list = find("#mapping-list");
		if (head == nullptr || body == nullptr || list == nullptr)
			return;
		std::string header;
		size_t by = 0;
		for (size_t i = 0; i < g_columns.size(); ++i)
		{
			const Column& column = g_columns.at(i);
			std::string classes = std::string("column-") + column.id;
			if (m_sort == column.id)
			{
				by = i;
				classes += m_descending ? " sorted descending" : " sorted";
			}
			header += R"(<td column=")" + std::string(column.id) + R"(" class=")" + classes + R"(">)" +
				encodeRml(m_strings.text(column.stringId)) +
				(by == i && m_sort == column.id ? R"(<span class="sort-arrow"/>)" : "") + "</td>";
		}
		head->SetInnerRML(header);

		struct Row
		{
			size_t control = 0; // its index on the surface
			std::array<std::string, g_columns.size()> cells;
		};
		std::vector<Row> rows;
		std::string value;
		const Json* shown = surface();
		const Json controls = shown != nullptr ? shown->at("controls") : Json::array();
		for (size_t i = 0; i < controls.size(); ++i)
		{
			const auto name = controls.at(i).at("name").get<std::string>();
			const Json* mapping = activeMapping(*shown, name);
			if (mapping == nullptr)
				continue;
			const std::string type = mapping->at("target").value("type", std::string());
			const bool user = mapping->value("user", false);
			rows.push_back({i,
				{name, describe(mapping), m_strings.text(typeId(type)),
					m_strings.text(user ? "mappingAssistant.user" : "mappingAssistant.factory")}});
			if (name == m_mapping)
				value = "m" + std::to_string(i);
		}
		if (value.empty() && !m_mappingSent)
			m_mapping.clear();
		std::stable_sort(rows.begin(), rows.end(),
			[this, by](const Row& a, const Row& b)
			{
				const std::u32string left = lowerCase(a.cells.at(by));
				const std::u32string right = lowerCase(b.cells.at(by));
				return m_descending ? right < left : left < right;
			});
		std::string rml;
		for (const Row& row : rows)
		{
			rml += R"(<tr value="m)" + std::to_string(row.control) + R"(">)";
			for (size_t i = 0; i < g_columns.size(); ++i)
				rml += R"(<td class="column-)" + std::string(g_columns.at(i).id) + "\"" +
					(i < 2 ? R"( data-i18n-user="")" : "") + ">" + encodeRml(row.cells.at(i)) + "</td>";
			rml += "</tr>";
		}
		if (rml != m_mappingRows) // the row under a click keeps its element
			body->SetInnerRML(rml);
		m_mappingRows = rml;
		if (list->GetAttribute<Rml::String>("value", "") != value)
			list->SetAttribute("value", value);
	}

	void MappingAssistant::renderConfiguration()
	{
		Rml::Element* fields = find("#mapping-configuration");
		if (fields == nullptr)
			return;
		const Json* mapping = selectedMapping();
		const bool parameter = mapping != nullptr && mapping->at("target").value("type", std::string()) == "parameter";
		setClass(find("#mapping-configuration-none"), "hidden", mapping != nullptr);
		setClass(fields, "hidden", mapping == nullptr);
		setClass(find("#mapping-parameter-configuration"), "hidden", !parameter);
		if (mapping == nullptr)
			return;
		setText(find("#mapping-configured-control"), m_mapping);
		setText(find("#mapping-configured-function"), describe(mapping));
		setAttribute(find("#mapping-remove"), "disabled", !mapping->value("user", false));
		if (!parameter)
			return;
		m_showing = true;
		if (Rml::Element* mode = find("#mapping-mode"))
			widgets::fill(*mode,
				{{"jump", m_strings.text("mappingAssistant.modeJump")},
					{"pickup", m_strings.text("mappingAssistant.modePickup")},
					{"scaled", m_strings.text("mappingAssistant.modeScaled")},
					{"toggle", m_strings.text("mappingAssistant.modeToggle")}},
				mapping->at("mode").get<std::string>());
		if (Rml::Element* focus = find("#mapping-focus"))
			widgets::fill(*focus,
				{{"fixed", m_strings.text("mappingAssistant.focusFixed")},
					{"selection", m_strings.text("mappingAssistant.focusSelection")}},
				mapping->at("target").value("channel", Json()).is_null() ? "selection" : "fixed");
		// The configuration has what a field that is dragged shows, so nothing moves it back.
		for (const char* end : {"minimum", "maximum"})
			if (Rml::Element* field = find((std::string("#mapping-") + end).c_str()))
			{
				const double percent = mapping->at(end).get<double>() * 100.0;
				if (std::abs(field->GetAttribute<double>("value", -1.0) - percent) > g_shareStep * 100.0)
					field->SetAttribute("value", static_cast<float>(percent));
			}
		m_showing = false;
	}

	void MappingAssistant::addParameters(
		std::vector<FunctionRow>& rows, uint64_t channel, const Json& position, int level)
	{
		requestParameters(channel);
		const auto known = m_parameters.find(channel);
		if (known == m_parameters.end())
		{
			rows.push_back({"", level, m_strings.text("mappingAssistant.loading"), "", true, true, nullptr});
			return;
		}
		for (const Json& parameter : known->second)
		{
			const Json target = {{"type", "parameter"}, {"channel", position}, {"target", parameter.at("target")}};
			rows.push_back({"", level, parameter.at("name").get<std::string>(), "", false, false, target});
		}
	}

	std::vector<MappingAssistant::FunctionRow> MappingAssistant::functionRows()
	{
		std::vector<FunctionRow> rows;
		// Adds a category and returns whether it is open. A closed one has one row in it, so that the list shows that
		// it can be opened.
		const auto category = [this, &rows](const std::string& id, int level, const std::string& name, bool fixedText)
		{
			rows.push_back({id, level, name, "", fixedText, false, nullptr});
			if (!m_search.empty() || m_expanded.count(id) != 0)
				return true;
			rows.push_back({"", level + 1, "", "", true, true, nullptr});
			return false;
		};
		if (!m_channels.empty())
		{
			if (category("selected", 0, m_strings.text("mappingAssistant.selectedTrack"), true))
				addParameters(rows, channelAt(nullptr), nullptr, 1);
			if (category("mixer", 0, m_strings.text("mappingAssistant.mixer"), true))
				for (size_t i = 0; i < m_channels.size(); ++i)
				{
					const Channel& channel = m_channels.at(i);
					if (category("mixer/" + std::to_string(channel.id), 1, std::to_string(i + 1) + ": " + channel.name,
							false))
						addParameters(rows, channel.id, i, 2);
				}
		}
		if (category("commands", 0, m_strings.text("mappingAssistant.keyCommands"), true))
		{
			std::string area;
			bool open = false;
			for (const Json& command : m_commands)
			{
				const auto id = command.at("command").get<std::string>();
				if (const std::string in = areaOf(id); in != area)
				{
					area = in;
					open = category("commands/" + area, 1, area, false);
				}
				if (open)
					rows.push_back({"", 2, commandName(command), commandText(m_keys, id), false, false,
						{{"type", m_keys.isEngineCommand(id) ? "command" : "uiCommand"}, {"command", id},
							{"parameters", command.at("parameters")}}});
			}
		}
		if (category("pages", 0, m_strings.text("mappingAssistant.pages"), true))
		{
			rows.push_back({"", 1, m_strings.text("midiRemote.nextPageFunction"), "", true, false,
				{{"type", "page"}, {"step", 1}}});
			rows.push_back({"", 1, m_strings.text("midiRemote.previousPageFunction"), "", true, false,
				{{"type", "page"}, {"step", -1}}});
			if (const Json* shown = surface())
				for (const Json& page : shown->at("pages"))
					rows.push_back({"", 1, page.at("name").get<std::string>(), "", false, false,
						{{"type", "page"}, {"page", page.at("name")}}});
		}
		return rows;
	}

	std::vector<MappingAssistant::FunctionRow> MappingAssistant::found(const std::vector<FunctionRow>& rows) const
	{
		const std::u32string wanted = lowerCase(m_search);
		const auto matches = [&wanted](const std::string& text)
		{ return lowerCase(text).find(wanted) != std::u32string::npos; };
		std::vector<FunctionRow> result;
		// The categories around the row, each with whether the result has it already.
		std::vector<std::pair<const FunctionRow*, bool>> above;
		size_t functions = 0;
		for (const FunctionRow& row : rows)
		{
			while (!above.empty() && above.back().first->level >= row.level)
				above.pop_back();
			if (row.target.is_null())
			{
				if (!row.placeholder)
					above.emplace_back(&row, false);
				continue;
			}
			if (!matches(row.name) && !matches(row.title) &&
				std::none_of(
					above.begin(), above.end(), [&matches](const auto& each) { return matches(each.first->name); }))
				continue;
			if (++functions > g_maxFound)
			{
				result.push_back({"", 0, m_strings.text("mappingAssistant.moreFound"), "", true, true, nullptr});
				break;
			}
			for (auto& [category, listed] : above)
				if (!std::exchange(listed, true))
					result.push_back(*category);
			result.push_back(row);
		}
		return result;
	}

	void MappingAssistant::renderFunctions()
	{
		Rml::Element* list = find("#mapping-function-list");
		if (list == nullptr)
			return;
		m_rows = functionRows();
		if (!m_search.empty())
			m_rows = found(m_rows);
		std::string rml;
		for (size_t i = 0; i < m_rows.size(); ++i)
		{
			const FunctionRow& row = m_rows.at(i);
			const bool open = !row.id.empty() && (!m_search.empty() || m_expanded.count(row.id) != 0);
			rml += R"(<listitem value="f)" + std::to_string(i) + R"(" level=")" + std::to_string(row.level) + "\"" +
				(open ? " expanded" : "") + (row.fixedText ? "" : R"( data-i18n-user="")") +
				(row.target.is_null() ? "" : R"( class="function")") +
				(row.title.empty() ? std::string() : R"( title=")" + encodeRml(row.title) + "\"") + ">" +
				encodeRml(row.name) + "</listitem>";
		}
		if (rml != m_functionRows)
		{
			m_functionRows = rml;
			const float scrolled = list->GetScrollTop();
			list->SetInnerRML(rml);
			if (auto* document = dynamic_cast<Rml::ElementDocument*>(m_document.get()))
				document->UpdateDocument(); // the height that it can scroll in
			list->SetScrollTop(scrolled);
		}
		selectFunction();
	}

	void MappingAssistant::selectFunction()
	{
		std::string value;
		for (size_t i = 0; i < m_rows.size() && !m_function.is_null() && value.empty(); ++i)
			if (m_rows.at(i).target == m_function)
				value = "f" + std::to_string(i);
		if (Rml::Element* list = find("#mapping-function-list");
			list != nullptr && list->GetAttribute<Rml::String>("value", "") != value)
			list->SetAttribute("value", value);
	}

	void MappingAssistant::zoom(double factor)
	{
		m_zoom = std::clamp(m_zoom * factor, g_minZoom, g_maxZoom);
		renderSurface();
	}

	// What the user does

	void MappingAssistant::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		if (event.GetType() == g_dialogCloseEvent)
		{
			pageNamed(event);
			return;
		}
		if (event.GetType() == g_treeToggleEvent)
		{
			toggled(event);
			return;
		}
		switch (event.GetId())
		{
		case Rml::EventId::Resize:
			renderSurface();
			return;
		case Rml::EventId::Mousedown:
			m_doubleClicked = false;
			return;
		case Rml::EventId::Dblclick:
			doubleClick(*target);
			return;
		case Rml::EventId::Click:
			if (!m_doubleClicked)
				click(*target);
			return;
		case Rml::EventId::Change:
			if (!m_showing)
				change(*target, event);
			return;
		case Rml::EventId::Keydown:
			m_doubleClicked = false;
			key(event);
			return;
		default:
			return;
		}
	}

	void MappingAssistant::click(Rml::Element& target)
	{
		for (const Rml::Element* up = &target; up != nullptr; up = up->GetParentNode())
		{
			if (up->HasAttribute("disabled"))
				return;
			if (up->IsClassSet("midi-control"))
			{
				chooseControl(up->GetAttribute<Rml::String>("control", ""));
				return;
			}
			if (up->HasAttribute("column"))
			{
				const auto column = up->GetAttribute<Rml::String>("column", "");
				m_descending = m_sort == column && !m_descending;
				m_sort = column;
				renderMappings();
				return;
			}
			if (up->GetTagName() == "button" || up->GetTagName() == "menuitem")
			{
				run(up->GetId());
				return;
			}
		}
	}

	void MappingAssistant::run(const std::string& button)
	{
		const Json* shown = surface();
		const std::string page = shown != nullptr ? shown->at("page").get<std::string>() : std::string();
		if (button == "mapping-apply")
		{
			apply();
		}
		else if (button == "mapping-reset")
		{
			m_control.clear();
			pick(nullptr);
			renderChoice();
		}
		else if (button == "mapping-zoom-in" || button == "mapping-zoom-out")
		{
			zoom(button == "mapping-zoom-in" ? g_zoomStep : 1.0 / g_zoomStep);
		}
		else if (button == "mapping-zoom-fit")
		{
			zoom(1.0 / m_zoom);
		}
		else if (button == "mapping-page-add" || button == "mapping-page-duplicate")
		{
			askPageName({}, button == "mapping-page-add" ? std::string() : page);
		}
		else if (button == "mapping-page-rename")
		{
			askPageName(page, {});
		}
		else if (button == "mapping-page-delete")
		{
			send("controllerSurface.removePage", {{"surface", m_surface}, {"page", page}});
		}
		else if (button == "mapping-invert")
		{
			if (const Json* mapping = selectedMapping())
				configure({{"minimum", mapping->at("maximum")}, {"maximum", mapping->at("minimum")}});
		}
		else if (button == "mapping-remove")
		{
			m_nextMappings.erase(m_mapping);
			send("controllerSurface.unmap", {{"surface", m_surface}, {"page", page}, {"control", m_mapping}});
		}
		else if (button == "mapping-search-reset")
		{
			m_search.clear();
			if (Rml::Element* field = find("#mapping-search"))
				field->SetAttribute("value", "");
			renderFunctions();
		}
		else if (button == "mapping-expand")
		{
			m_expanded = {"selected", "mixer", "commands", "pages"};
			for (const Json& command : m_commands)
				m_expanded.insert("commands/" + areaOf(command.at("command").get<std::string>()));
			for (const Channel& channel : m_channels)
				m_expanded.insert("mixer/" + std::to_string(channel.id));
			renderFunctions();
		}
		else if (button == "mapping-collapse")
		{
			m_expanded.clear();
			renderFunctions();
		}
	}

	void MappingAssistant::doubleClick(const Rml::Element& target)
	{
		// The click before chose the control or the function already; the one after must not choose it again.
		for (const Rml::Element* up = &target; up != nullptr; up = up->GetParentNode())
			if (up->IsClassSet("midi-control") || up->IsClassSet("function"))
			{
				if (m_control.empty() || m_function.is_null())
					return;
				m_doubleClicked = true;
				apply();
				return;
			}
	}

	void MappingAssistant::change(Rml::Element& target, const Rml::Event& event)
	{
		const Rml::String& id = target.GetId();
		const auto value = event.GetParameter<Rml::String>("value", "");
		const Json* shown = surface();
		if (id == "mapping-page")
		{
			if (shown != nullptr && shown->at("page") != value)
				send("controllerSurface.set", {{"surface", m_surface}, {"page", value}});
		}
		else if (id == "mapping-list")
		{
			const std::optional<size_t> index = indexOf(value);
			m_mapping = index && shown != nullptr && *index < shown->at("controls").size()
				? shown->at("controls").at(*index).at("name").get<std::string>()
				: std::string();
			renderConfiguration();
		}
		else if (id == "mapping-function-list")
		{
			const std::optional<size_t> index = indexOf(value);
			if (m_doubleClicked)
				selectFunction();
			else if (index && *index < m_rows.size() && !m_rows.at(*index).target.is_null())
				pick(m_rows.at(*index).target);
		}
		else if (id == "mapping-search")
		{
			m_search = value;
			renderFunctions();
		}
		else if (id == "mapping-mode")
		{
			configure({{"mode", value}});
		}
		else if (id == "mapping-focus")
		{
			setFocusMode(value == "fixed");
		}
		else if (id == "mapping-minimum" || id == "mapping-maximum")
		{
			const char* end = id == "mapping-minimum" ? "minimum" : "maximum";
			const double share = std::clamp(event.GetParameter<double>("value", 0.0) / 100.0, 0.0, 1.0);
			const Json* mapping = selectedMapping();
			if (mapping != nullptr && std::abs(mapping->at(end).get<double>() - share) > g_shareStep)
				configure({{end, share}});
		}
		else if (id == "mapping-browser")
		{
			setClass(find("#mapping-functions"), "hidden", !target.HasAttribute("checked"));
			renderSurface();
		}
	}

	void MappingAssistant::toggled(const Rml::Event& event)
	{
		const std::optional<size_t> index = indexOf(event.GetParameter<Rml::String>("value", ""));
		if (!index || *index >= m_rows.size() || !m_search.empty())
			return;
		const std::string id = m_rows.at(*index).id;
		if (event.GetParameter<bool>("expanded", false))
			m_expanded.insert(id);
		else
			m_expanded.erase(id);
		renderFunctions();
	}

	void MappingAssistant::key(Rml::Event& event)
	{
		const Rml::String& tag = event.GetTargetElement()->GetTagName();
		if (tag == "input" || tag == "select" || tag == "valuefield")
			return;
		for (const char* modifier : {"ctrl_key", "shift_key", "alt_key", "meta_key"})
			if (event.GetParameter(modifier, 0) != 0)
				return;
		const int key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
		if (key != Rml::Input::KI_G && key != Rml::Input::KI_H)
			return;
		zoom(key == Rml::Input::KI_G ? g_zoomStep : 1.0 / g_zoomStep);
		event.StopPropagation();
	}
}
