// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/extensionpanel.h"

#include "platform/log.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <exception>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr int g_offDesktop = -32000; // left of and above every monitor

		Json areaJson(const EditorPlace& place)
		{
			const Rect& area = place.area;
			Json json = {{"x", area.x}, {"y", area.y}, {"width", area.width}, {"height", area.height}};
			if (place.window != 0)
				json["window"] = place.window;
			return json;
		}
	}

	ExtensionPanel::ExtensionPanel(EngineBinding& binding, const StringTable& strings, Rml::Element& root,
		std::function<std::optional<EditorPlace>(Rml::Element& element)> area)
		: m_binding(binding), m_strings(strings), m_root(root.GetObserverPtr()), m_area(std::move(area))
	{
		root.SetClass("extension-panel", true);
		const auto text = [this](const char* id) { return Rml::StringUtilities::EncodeRml(m_strings.text(id)); };
		std::string scales;
		for (const int percent : {75, 100, 125, 150, 175, 200})
			scales += R"(<menuitem class="extension-scale" percent=")" + std::to_string(percent) + "\">" +
				std::to_string(percent) + "%</menuitem>";
		root.SetInnerRML(
			R"(<div class="extension-toolbar" data-i18n-help="help.extensionPanel" help-link="extensions.md">)"
			R"(<span class="extension-name" data-i18n-user=""/>)"
			R"(<button type="toggle" control="addEvent">)" +
			text("extension.addEvent") + R"(</button><button type="toggle" control="removeEvent">)" +
			text("extension.removeEvent") +
			R"(</button><button control="separateWindow"/><button control="functions" menu="extension-functions-menu">)" +
			text("pluginHeader.functions") +
			R"(</button></div><div class="extension-area"><div class="extension-message"/></div>)"
			R"(<menu id="extension-functions-menu"><menuitem class="extension-scaling">)" +
			text("pluginHeader.scaling") + "<menu>" + scales +
			R"(</menu></menuitem><menuitem class="extension-allow-resize">)" + text("pluginHeader.allowResize") +
			"</menuitem></menu>");
		root.AddEventListener(Rml::EventId::Click, this);
		root.AddEventListener(Rml::EventId::Change, this);
		m_subscriptions.push_back(m_binding.on("extension.editorOpened",
			[this](const engine::Event& event)
			{
				if (!m_open || !isShown(event))
					return;
				if (!m_separate)
					m_docks = event.data.at("docked").get<bool>();
				render();
			}));
		m_subscriptions.push_back(m_binding.on("extension.editorClosed",
			[this](const engine::Event& event)
			{
				if (m_open && isShown(event))
					failed();
			}));
		const auto keep = [this](const Json& values)
		{
			m_scales = values.value("plugins.editorScale", m_scales);
			m_resizeAllowed = values.value("plugins.allowWindowResize", m_resizeAllowed);
			showSettings();
		};
		m_subscriptions.push_back(
			m_binding.on("settings.changed", [keep](const engine::Event& event) { keep(event.data.at("values")); }));
		for (const char* key : {"plugins.editorScale", "plugins.allowWindowResize"})
			m_binding.send("settings.get", {{"key", key}},
				[keep, key, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok())
						keep({{key, result.value.at("value")}});
				});
		m_subscriptions.push_back(
			m_binding.on("job.finished", [this](const engine::Event& event) { jobEnded(event.data.at("job")); }));
		render();
	}

	ExtensionPanel::~ExtensionPanel()
	{
		if (m_open)
		{
			try
			{
				m_binding.send("extension.closeEditor", {{"clip", m_shown.clip}});
			}
			catch (const std::exception& error)
			{
				logging::warning("Closing the extension's editor failed: {}", error.what());
			}
		}
		if (Rml::Element* root = m_root.get())
		{
			root->RemoveEventListener(Rml::EventId::Click, this);
			root->RemoveEventListener(Rml::EventId::Change, this);
		}
	}

	bool ExtensionPanel::isShown(const engine::Event& event) const
	{
		const auto clips = event.data.at("clips").get<std::vector<uint64_t>>();
		return std::is_permutation(clips.begin(), clips.end(), m_shown.clips.begin(), m_shown.clips.end());
	}

	Rml::Element* ExtensionPanel::element(const char* selector) const
	{
		Rml::Element* root = m_root.get();
		return root != nullptr ? root->QuerySelector(selector) : nullptr;
	}

	void ExtensionPanel::update(const SelectedExtension& selected)
	{
		Rml::Element* place = element(".extension-area");
		if (place == nullptr)
			return;
		if (selected.clip == 0)
			m_dismissed = false;
		const std::optional<EditorPlace> area = m_area(*place);
		const bool same = selected.clips == m_shown.clips && selected.plugin == m_shown.plugin;
		const bool moved = same && (selected.event != m_shown.event || selected.events != m_shown.events);
		if (selected.clip != 0 && area && (!same || (moved && m_open) || (!m_open && !m_dismissed)))
			open(selected, *area);
		place->SetClass("covered", docked() && !area);
		if (!docked())
			return;
		// Something shows in front of the panel, or the panel is hidden: the editor waits off the desktop, since
		// hiding it would make some plugins build their view anew.
		std::optional<EditorPlace> wanted = area;
		if (!wanted && m_placed)
			wanted = EditorPlace{
				{g_offDesktop, g_offDesktop, m_placed->area.width, m_placed->area.height}, m_placed->window};
		if (!wanted || wanted == m_placed)
			return;
		m_placed = wanted;
		m_binding.send("extension.placeEditor", {{"clip", m_shown.clip}, {"area", areaJson(*wanted)}});
	}

	void ExtensionPanel::open(const SelectedExtension& selected, const EditorPlace& place)
	{
		if (m_open && selected.clips != m_shown.clips)
			m_binding.send("extension.closeEditor", {{"clip", m_shown.clip}});
		m_shown = selected;
		m_open = true;
		m_dismissed = false;
		m_job = 0;
		m_placed.reset(); // an editor that was open already isn't there yet
		Json parameters = m_shown.event != 0 ? Json{{"event", m_shown.event}} : Json{{"clip", m_shown.clip}};
		if (!m_shown.events.empty())
			parameters["events"] = m_shown.events;
		if (!m_separate)
			parameters["area"] = areaJson(place);
		m_binding.send("extension.openEditor", std::move(parameters),
			[this, opening = ++m_openings, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || opening != m_openings)
					return;
				if (!result.ok())
				{
					failed();
					return;
				}
				m_job = result.value.at("job").at("id").get<uint64_t>();
				// The job may have ended before its command's result came.
				m_binding.send("job.get", {{"job", m_job}},
					[this, alive](const engine::Result& state)
					{
						if (!alive.expired() && state.ok())
							jobEnded(state.value.at("job"));
					});
			});
		render();
	}

	void ExtensionPanel::jobEnded(const Json& job)
	{
		if (m_job == 0 || job.at("id") != m_job || job.at("state") == "running")
			return;
		m_job = 0;
		// An editor can close before it opened, as when the extension is removed: no event tells of that.
		if (job.at("state") != "done" || job.at("result").at("open") != true)
			failed();
	}

	void ExtensionPanel::failed()
	{
		m_open = false;
		m_dismissed = true;
		m_separate = false; // the next one is in the panel again
		render();
	}

	void ExtensionPanel::render()
	{
		const bool window = m_separate || !m_docks;
		if (Rml::Element* name = element(".extension-name"))
			name->SetInnerRML(Rml::StringUtilities::EncodeRml(m_shown.name));
		const auto flag = [](Rml::Element* button, const char* attribute, bool on)
		{
			if (button == nullptr || button->HasAttribute(attribute) == on)
				return;
			if (on)
				button->SetAttribute(attribute, "");
			else
				button->RemoveAttribute(attribute);
		};
		flag(element("button[control=addEvent]"), "checked", m_mode == Mode::Add);
		flag(element("button[control=addEvent]"), "disabled", m_shown.plugin.empty());
		flag(element("button[control=removeEvent]"), "checked", m_mode == Mode::Remove);
		if (Rml::Element* button = element("button[control=separateWindow]"))
		{
			button->SetInnerRML(Rml::StringUtilities::EncodeRml(
				m_strings.text(window ? "extension.openInLowerZone" : "extension.openInSeparateWindow")));
			flag(button, "disabled", !m_open || !m_docks);
		}
		flag(element("button[control=functions]"), "disabled", m_shown.plugin.empty());
		showSettings();
		if (Rml::Element* message = element(".extension-message"))
			message->SetInnerRML(docked() ? Rml::String()
										  : Rml::StringUtilities::EncodeRml(m_strings.text(
												m_open ? "extension.inWindow" : "extension.selectEvent")));
	}

	void ExtensionPanel::showSettings()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		const double scale = m_scales.is_object() ? m_scales.value(m_shown.plugin, 1.0) : 1.0;
		Rml::ElementList items;
		root->QuerySelectorAll(items, ".extension-scale");
		for (Rml::Element* item : items)
			item->SetClass("checked", item->GetAttribute<double>("percent", 0.0) == scale * 100.0);
		if (Rml::Element* item = element(".extension-allow-resize"))
			item->SetClass("checked", m_resizeAllowed.is_object() && m_resizeAllowed.value(m_shown.plugin, false));
	}

	void ExtensionPanel::ProcessEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		if (event == Rml::EventId::Click && !m_shown.plugin.empty() && target->IsClassSet("extension-scale"))
		{
			m_binding.send("plugin.setEditorScale",
				{{"plugin", m_shown.plugin}, {"scale", target->GetAttribute<double>("percent", 100.0) / 100.0}});
			return;
		}
		if (event == Rml::EventId::Click && !m_shown.plugin.empty() && target->IsClassSet("extension-allow-resize"))
		{
			m_binding.send(
				"plugin.setAllowWindowResize", {{"plugin", m_shown.plugin}, {"allow", !target->IsClassSet("checked")}});
			return;
		}
		if (event == Rml::EventId::Click)
		{
			const Rml::Element* button = target->GetTagName() == "button" ? target : target->Closest("button");
			if (button == nullptr || button->GetAttribute<Rml::String>("control", "") != "separateWindow" || !m_open ||
				!m_docks)
				return;
			m_separate = !m_separate;
			m_placed.reset(); // the next step puts it back into the panel
			if (m_separate)
				m_binding.send("extension.placeEditor", {{"clip", m_shown.clip}});
			render();
			return;
		}
		const auto control = target->GetAttribute<Rml::String>("control", "");
		if (control != "addEvent" && control != "removeEvent")
			return;
		const Mode mode = control == "addEvent" ? Mode::Add : Mode::Remove;
		if (event.GetParameter<bool>("value", false))
			m_mode = mode;
		else if (m_mode == mode)
			m_mode = Mode::None;
		render();
	}
}
