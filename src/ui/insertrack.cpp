// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/insertrack.h"

#include "engine/audio/externaleffects.h"
#include "engine/document/document.h"
#include "platform/log.h"
#include "platform/text.h"
#include "ui/collectionmenu.h"
#include "ui/localization.h"
#include "ui/mixer.h"
#include "ui/stringtable.h"
#include "ui/widgets.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		void setClass(Rml::Element& element, const char* name, bool set)
		{
			if (element.IsClassSet(name) != set)
				element.SetClass(name, set);
		}

		void checked(Rml::Element& button, bool on)
		{
			if (on)
				button.SetAttribute("checked", "");
			else
				button.RemoveAttribute("checked");
		}

		void setAttribute(Rml::Element& element, const char* name, const std::string& value)
		{
			if (element.GetAttribute<Rml::String>(name, "") != value)
				element.SetAttribute(name, value);
		}

		const Json* findIn(const Json* project, const char* list, const Json& id)
		{
			if (project == nullptr || !project->is_object())
				return nullptr;
			for (const Json& object : project->at(list))
				if (object.at("id") == id)
					return &object;
			return nullptr;
		}

		const Json* builtinEffect(const Json& processors, const std::string& plugin)
		{
			const std::string prefix = "builtin:";
			if (plugin.compare(0, prefix.size(), prefix) != 0)
				return nullptr;
			const auto found = std::find_if(processors.begin(), processors.end(), [&](const Json& each)
				{ return each.at("id") == plugin.substr(prefix.size()) && each.at("instrument") == false; });
			return found != processors.end() ? &*found : nullptr;
		}

		// One parameter's row in a built-in effect's control panel: its name as user data and the control that shows
		// and sets it (a drop-down list for a choice, a value field otherwise). extra goes into the row's tag, e.g.
		// the module and module type that a multi-effect editor shows or hides it for.
		std::string parameterRowRml(
			const Json& parameter, uint32_t parameterId, const std::string& slot, const std::string& extra = {})
		{
			const std::string id = std::to_string(parameterId);
			const std::string label = Rml::StringUtilities::EncodeRml(parameter.at("name").get<std::string>());
			std::string control = slot;
			control += "-parameter-";
			control += id;
			std::string field;
			if (!parameter.at("options").empty())
			{
				field = R"(<select control=")";
				field += control;
				field += R"(" title=")";
				field += label;
				field += R"("/>)";
			}
			else
			{
				const bool stepped = parameter.at("stepped").get<bool>();
				field = R"(<valuefield control=")";
				field += control;
				field += R"(" min=")";
				field += widgets::format(parameter.at("minimum").get<float>());
				field += R"(" max=")";
				field += widgets::format(parameter.at("maximum").get<float>());
				field += R"(" default=")";
				field += widgets::format(parameter.at("default").get<float>());
				field += stepped ? R"(" step="1" decimals="0)" : R"(" step="0.5" decimals="1)";
				field += R"(" unit=")";
				field += Rml::StringUtilities::EncodeRml(parameter.at("unit").get<std::string>());
				field += R"(" title=")";
				field += label;
				field += R"("/>)";
			}
			return R"(<div class="inspector-row" row=")" + id + R"(")" + extra +
				R"( data-i18n-user=""><span class="inspector-label">)" + label + "</span>" + field + "</div>";
		}

		// One cell of the step filter's grid editor.
		std::string stepCellRml(const Json& parameter, uint32_t parameterId, const std::string& slot)
		{
			std::string control = slot;
			control += "-parameter-";
			control += std::to_string(parameterId);
			return R"(<valuefield class="effect-grid-cell" data-i18n-user="" control=")" + control + R"(" min=")" +
				widgets::format(parameter.at("minimum").get<float>()) + R"(" max=")" +
				widgets::format(parameter.at("maximum").get<float>()) + R"(" default=")" +
				widgets::format(parameter.at("default").get<float>()) + R"(" step="1" decimals="0" unit=")" +
				Rml::StringUtilities::EncodeRml(parameter.at("unit").get<std::string>()) + R"(" title=")" +
				Rml::StringUtilities::EncodeRml(parameter.at("name").get<std::string>()) + R"("/>)";
		}

		// The whole number that text has from position from on, or -1 if it doesn't start with one.
		int numberOfName(const std::string& text, size_t from)
		{
			if (from >= text.size() || text[from] < '0' || text[from] > '9')
				return -1;
			int value = 0;
			while (from < text.size() && text[from] >= '0' && text[from] <= '9')
				value = (value * 10) + (text[from++] - '0');
			return value;
		}

		// The pattern, kind (cutoff or resonance) and step of a step filter step parameter, from its name
		// ("Pattern 1 cutoff step 2"). False for any other parameter.
		bool stepParameterOf(const std::string& name, bool& cutoff, int& pattern, int& step)
		{
			const std::string prefix = "Pattern ";
			if (name.rfind(prefix, 0) != 0)
				return false;
			pattern = numberOfName(name, prefix.size()) - 1;
			const size_t afterPattern = name.find(' ', prefix.size());
			if (afterPattern == std::string::npos || pattern < 0 || pattern >= 8)
				return false;
			const std::string rest = name.substr(afterPattern + 1);
			const std::string cut = "cutoff step ";
			const std::string res = "resonance step ";
			size_t from = 0;
			if (rest.rfind(cut, 0) == 0)
			{
				cutoff = true;
				from = cut.size();
			}
			else if (rest.rfind(res, 0) == 0)
			{
				cutoff = false;
				from = res.size();
			}
			else
			{
				return false;
			}
			step = numberOfName(rest, from) - 1;
			return step >= 0 && step < 16;
		}

		// The slot and key of a multi-effect module parameter, from its name ("Module 1 curve point 2"). -1 for a
		// global parameter.
		int moduleOfName(const std::string& name, std::string& key)
		{
			const std::string prefix = "Module ";
			if (name.rfind(prefix, 0) != 0)
				return -1;
			const int slot = numberOfName(name, prefix.size()) - 1;
			const size_t afterSlot = name.find(' ', prefix.size());
			if (slot < 0 || slot >= 6 || afterSlot == std::string::npos)
				return -1;
			key = name.substr(afterSlot + 1);
			return slot;
		}

		// GNUbase's own processors and external effects have no editor but the control panel.
		bool panelOnly(const std::string& plugin)
		{
			return plugin.rfind("builtin:", 0) == 0 || engine::externalEffectName(plugin).has_value();
		}

		struct EffectItem
		{
			std::string id;
			std::string name;
			std::string format; // as plugins.get names it; empty for an external effect
		};

		// The effects the selector offers: built-in ones processor.list marks offered, and third-party ones
		// plugins.get lists as effects that are not hidden and in the active effect collection.
		std::vector<EffectItem> offeredEffects(const Json& processors, const Json& plugins)
		{
			std::vector<EffectItem> effects;
			for (const Json& effect : processors)
			{
				if (effect.at("instrument") == true || !effect.value("offered", true))
					continue;
				effects.push_back(
					{"builtin:" + effect.at("id").get<std::string>(), effect.at("name").get<std::string>(), "builtin"});
			}
			if (!plugins.is_object())
				return effects;
			const auto collections = plugins.find("collections");
			if (collections == plugins.end() || !collections->is_object())
				return effects;
			const auto kind = collections->find("effect");
			if (kind == collections->end() || !kind->is_object())
				return effects;
			const std::string active = kind->value("activeCollection", std::string());
			if (active.empty())
				return effects;
			for (const Json& plugin : plugins.value("plugins", Json::array()))
			{
				if (plugin.value("format", std::string()) == "builtin" || plugin.at("kind") != "effect" ||
					plugin.value("hidden", false) || plugin.value("blocklisted", false))
					continue;
				const auto in = plugin.find("collections");
				if (in == plugin.end() || !in->is_array() || std::find(in->begin(), in->end(), active) == in->end())
					continue;
				effects.push_back({plugin.at("id").get<std::string>(), plugin.at("name").get<std::string>(),
					plugin.value("format", std::string())});
			}
			return effects;
		}

		widgets::Options splitDestinations(const Json& project, uint64_t own)
		{
			widgets::Options options;
			const auto channels = project.find("channels"); // not a copy: every strip's insert rack asks
			if (channels == project.end())
				return options;
			for (const Json& track : project.at("tracks"))
			{
				if (track.at("channel") == 0)
					continue;
				const uint64_t id = track.at("channel").get<uint64_t>();
				if (id == own)
					continue;
				const auto channel = std::find_if(
					channels->begin(), channels->end(), [id](const Json& each) { return each.at("id") == id; });
				if (channel == channels->end() || channel->at("format") != "mono")
					continue;
				if (!routesTo(project, id, own))
					options.emplace_back(std::to_string(id), track.at("name").get<std::string>());
			}
			return options;
		}

		// The menu item a click on target chooses, or null if it or a submenu it is in is disabled.
		const Rml::Element* chosenItem(const Rml::Element& target, const Rml::Element* menu)
		{
			const Rml::Element* item = target.GetTagName() == "menuitem" ? &target : target.Closest("menuitem");
			for (const Rml::Element* up = item; up != nullptr && up != menu; up = up->GetParentNode())
				if (up->GetTagName() == "menuitem" && up->HasAttribute("disabled"))
					return nullptr;
			return item;
		}

		std::vector<std::string> controlPath(const std::string& control)
		{
			std::vector<std::string> path;
			size_t from = 0;
			while (from <= control.size() && path.size() < 3)
			{
				const size_t dash = std::min(control.find('-', from), control.size());
				path.push_back(control.substr(from, dash - from));
				from = dash + 1;
			}
			if (from <= control.size())
				path.push_back(control.substr(from));
			return path;
		}
	}

	InsertRack::InsertRack(EngineBinding& binding, const StringTable& strings, Rml::Element& root,
		const std::string& idPrefix, std::string stepOwner, std::function<void()> showAgain)
		: m_binding(binding), m_strings(strings), m_stepOwner(std::move(stepOwner)),
		  m_effectMenuId(idPrefix + "-effect-menu"), m_insertMenuId(idPrefix + "-insert-menu"),
		  m_presetMenuId(idPrefix + "-preset-menu"), m_chainMenuId(idPrefix + "-chain-menu"),
		  m_root(root.GetObserverPtr()), m_showAgain(std::move(showAgain)),
		  m_problems(binding, strings, [this] { this->showAgain(); }), m_reset(binding.on("project.reset",
																		   [this](const engine::Event&)
																		   {
																			   m_openPanels.clear();
																			   m_modulation.clear();
																			   m_openEditors.clear();
																			   m_editorJobs.clear();
																			   m_effectMenuChannel = 0;
																			   m_effectMenuSlot = -1;
																			   m_presetSlot = 0;
																			   m_presetPlugin.clear();
																			   m_presets = Json::array();
																			   m_presetRequest = 0;
																			   m_presetNames.clear();
																			   m_chainPresets = Json::array();
																			   m_chainChannel = 0;
																			   m_menuChannel = 0;
																			   m_menuSlot = -1;
																			   m_dragDivider = -1;
																			   m_dragChannel = 0;
																			   m_dragContainer = nullptr;
																			   m_dragSlot = 0;
																			   m_parametersKey.clear();
																			   m_parameters.clear();
																			   m_slotStatuses.clear();
																		   })),
		  m_settingsChanged(binding.on("settings.changed",
			  [this](const engine::Event& event)
			  {
				  const Json& values = event.data.at("values");
				  if (const auto external = values.find("audio.externalEffects"); external != values.end())
					  showExternalEffects(*external);
				  if (const auto favorites = values.find("ui.effectFavorites"); favorites != values.end())
				  {
					  if (m_effectFavoritesSent && *favorites != *m_effectFavoritesSent)
						  return;
					  m_effectFavoritesSent.reset();
					  m_effectFavorites = *favorites;
					  m_favoritesKnown = true;
					  if (m_effectMenu && m_effectMenu->IsClassSet("open"))
						  fillEffectMenu();
				  }
			  })),
		  m_pluginsChanged(binding.on("plugins.changed",
			  [this](const engine::Event&)
			  {
				  readProcessors();
				  readPlugins();
			  })),
		  m_presetsChanged(
			  binding.on("plugin.presetsChanged", [this](const engine::Event& event) { presetsChanged(event); })),
		  m_pluginChanged(binding.on("plugin.changed", [this](const engine::Event& event) { pluginChanged(event); })),
		  m_historyChanged(
			  binding.on("history.changed", [this](const engine::Event& event) { historyChanged(event); })),
		  m_automationPlays(binding.on("automation.values", [this](const engine::Event&) { showPlaying(); })),
		  m_editorOpened(binding.on("plugin.editorOpened",
			  [this](const engine::Event& event) { m_openEditors.insert(event.data.at("slot").get<uint64_t>()); })),
		  m_editorClosed(binding.on("plugin.editorClosed",
			  [this](const engine::Event& event) { m_openEditors.erase(event.data.at("slot").get<uint64_t>()); })),
		  m_jobFinished(binding.on("job.finished",
			  [this](const engine::Event& event)
			  {
				  const Json& job = event.data.at("job");
				  editorJobEnded(job);
				  if (const auto measured = m_measureJobs.find(job.at("id").get<uint64_t>());
					  measured != m_measureJobs.end())
				  {
					  const Json& error = job.at("error"); // null if it succeeded
					  setMeasureMessage(measured->second, error.is_string() ? error.get<std::string>() : "");
					  m_measureJobs.erase(measured);
				  }
			  }))
	{
		Rml::ElementDocument* document = root.GetOwnerDocument();
		if (document != nullptr)
		{
			const Rml::ElementPtr holder = document->CreateElement("div");
			holder->SetInnerRML("<menu id=\"" + m_effectMenuId +
				R"("><input type="text" class="insert-search" placeholder=")" +
				Rml::StringUtilities::EncodeRml(m_strings.text("inserts.search")) + R"("/></menu><menu id=")" +
				m_insertMenuId + R"("><menuitem class="insert-menu-select">)" +
				Rml::StringUtilities::EncodeRml(m_strings.text("inserts.selectEffect")) +
				R"(</menuitem><menuitem class="insert-menu-last-pre">)" +
				Rml::StringUtilities::EncodeRml(m_strings.text("inserts.lastPreFader")) +
				R"(</menuitem><menuitem class="insert-menu-remove">)" +
				Rml::StringUtilities::EncodeRml(m_strings.text("inserts.removeInsert")) +
				R"(</menuitem><menuitem class="insert-menu-generic-editor">)" +
				Rml::StringUtilities::EncodeRml(m_strings.text("pluginHeader.genericEditor")) +
				R"(</menuitem><menuitem class="insert-menu-remote-editor">)" +
				Rml::StringUtilities::EncodeRml(m_strings.text("inserts.remoteControlEditor")) + "</menuitem>" +
				R"(<menuitem class="insert-menu-copy"><span class="qc-label"/></menuitem>)"
				R"(<menuitem class="insert-menu-paste"><span class="qc-label"/></menuitem>)" +
				quickSlotsMenuRml() + R"(</menu><menu id=")" + m_presetMenuId + R"("></menu><menu id=")" +
				m_chainMenuId + "\"></menu>");
			while (holder->GetNumChildren() > 0)
			{
				Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
				menu->AddEventListener(Rml::EventId::Click, this);
				menu->AddEventListener(Rml::EventId::Change, this);
				if (menu->GetId() == m_effectMenuId)
					m_effectMenu = menu->GetObserverPtr();
				else if (menu->GetId() == m_insertMenuId)
					m_insertMenu = menu->GetObserverPtr();
				else if (menu->GetId() == m_presetMenuId)
					m_presetMenu = menu->GetObserverPtr();
				else if (menu->GetId() == m_chainMenuId)
					m_chainMenu = menu->GetObserverPtr();
			}
			if (m_insertMenu)
				m_modulatorMenu = std::make_unique<ModulatorMenu>(m_binding, m_strings, *m_insertMenu.get());
		}
		root.AddEventListener(Rml::EventId::Click, this);
		root.AddEventListener(Rml::EventId::Mousedown, this);
		root.AddEventListener(Rml::EventId::Change, this);
		for (const Rml::EventId id : {Rml::EventId::Dragstart, Rml::EventId::Drag, Rml::EventId::Dragend})
			root.AddEventListener(id, this);

		readProcessors();
		readPlugins();
		m_binding.send("settings.get", {{"key", "ui.effectFavorites"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_favoritesKnown)
					return;
				m_effectFavorites = result.value.at("value");
				if (m_effectMenu && m_effectMenu->IsClassSet("open"))
					fillEffectMenu();
			});
		m_binding.send("settings.get", {{"key", "audio.externalEffects"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					showExternalEffects(result.value.at("value"));
			});
	}

	void InsertRack::showExternalEffects(const Json& effects)
	{
		m_externalEffects = effects;
		if (m_effectMenu && m_effectMenu->IsClassSet("open"))
			fillEffectMenu();
		showExternalPanels();
	}

	std::string InsertRack::externalPanelRml(const std::string& slot) const
	{
		const auto text = [this](const std::string& id) { return Rml::StringUtilities::EncodeRml(m_strings.text(id)); };
		std::string rml = R"(<div class="insert-panel-controls"><button class="insert-measure">)" +
			text("externalEffect.measureDelay") + "</button></div>";
		const auto row = [&](const char* field, const std::string& label, const char* range)
		{
			rml += R"(<div class="inspector-row"><span class="inspector-label">)" + label +
				R"(</span><valuefield data-i18n-user="" control=")" + slot + "-external-" + field +
				R"(" default="0" )" + range + R"( title=")" + label + R"("/></div>)";
		};
		const char* gain = R"(min="-144" max="24" step="0.5" decimals="1" unit="dB")";
		row("delay", text("externalEffect.delay"), R"(min="-1000" max="1000" step="0.1" decimals="2" unit="ms")");
		row("sendGain", text("externalEffect.sendGain"), gain);
		row("returnGain", text("externalEffect.returnGain"), gain);
		return rml + R"(<div class="insert-external-message"/>)";
	}

	void InsertRack::showExternalPanel(Rml::Element& panel, const std::string& name)
	{
		const auto effect = m_externalEffects.find(name);
		const bool known = effect != m_externalEffects.end();
		const auto enable = [known](Rml::Element& control)
		{
			if (known)
				control.RemoveAttribute("disabled");
			else
				control.SetAttribute("disabled", "");
		};
		if (Rml::Element* measure = panel.QuerySelector(".insert-measure"))
			enable(*measure);
		for (const char* field : {"delay", "sendGain", "returnGain"})
			if (Rml::Element* control =
					panel.QuerySelector(std::string("valuefield[control$=-external-") + field + "]"))
			{
				enable(*control);
				if (!known)
					continue;
				// The newest value the user gave it, which the engine may not have yet, so that the next step goes on
				// from there.
				float value = effect->at(field).get<float>();
				for (const Json* changes : {&m_externalSent, &m_externalChanges})
					if (const auto changed = changes->find(name); changed != changes->end())
						value = changed->value(field, value);
				setAttribute(*control, "value", widgets::format(value));
			}
		if (Rml::Element* message = panel.QuerySelector(".insert-external-message"))
		{
			const auto measured = m_measureMessage.find(name);
			std::string shown;
			if (!known)
				shown = Rml::StringUtilities::EncodeRml(m_strings.text("externalEffect.notSetUp"));
			else if (measured != m_measureMessage.end())
				shown = R"(<span data-i18n-user="">)" + Rml::StringUtilities::EncodeRml(measured->second) + "</span>";
			if (message->GetInnerRML() != shown)
				message->SetInnerRML(shown);
		}
	}

	void InsertRack::showExternalPanels()
	{
		if (!m_root)
			return;
		Rml::ElementList panels;
		m_root->QuerySelectorAll(panels, ".insert-panel[plugin^=external]");
		m_showing = true;
		for (Rml::Element* panel : panels)
			if (const Json* slot = slotOf(*panel); slot != nullptr)
				if (const auto name = engine::externalEffectName(slot->at("plugin").get<std::string>()))
					showExternalPanel(*panel, *name);
		m_showing = false;
		if (Rml::Context* context = m_root->GetContext())
			context->RequestNextUpdate(0);
	}

	void InsertRack::setExternalEffect(const std::string& name, const std::string& field, double value)
	{
		m_externalChanges[name][field] = value;
		if (m_externalSent.empty())
			sendExternalEffects();
	}

	void InsertRack::sendExternalEffects()
	{
		if (m_externalChanges.empty())
			return;
		const std::string name = m_externalChanges.begin().key();
		Json parameters = m_externalChanges.begin().value();
		m_externalSent[name] = parameters;
		parameters["name"] = name;
		m_externalChanges.erase(m_externalChanges.begin());
		m_binding.send("externalEffect.set", std::move(parameters),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_externalSent = Json::object();
				if (!result.ok())
					showExternalPanels();
				sendExternalEffects();
			});
	}

	void InsertRack::measureDelay(const std::string& name)
	{
		m_binding.send("externalEffect.measureDelay", {{"name", name}},
			[this, name, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (result.ok())
					m_measureJobs[result.value.at("job").at("id").get<uint64_t>()] = name;
				setMeasureMessage(
					name, result.ok() ? m_strings.text("externalEffect.measuring", {{"name", name}}) : result.error);
			});
	}

	void InsertRack::setMeasureMessage(const std::string& name, const std::string& message)
	{
		m_measureMessage[name] = message;
		showExternalPanels();
	}

	InsertRack::~InsertRack()
	{
		m_modulatorMenu.reset(); // before the menu it is in
		if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_presetDialog.get()))
		{
			dialog->RemoveEventListener(g_dialogCloseEvent, this);
			closeDialog(*dialog, "cancel");
		}
		if (auto* browser = dynamic_cast<Rml::ElementDocument*>(m_presetBrowser.get()))
			closeDialog(*browser, "cancel");
		for (Rml::Element* menu : {m_effectMenu.get(), m_insertMenu.get(), m_presetMenu.get(), m_chainMenu.get()})
			if (menu != nullptr)
			{
				menu->RemoveEventListener(Rml::EventId::Click, this);
				menu->RemoveEventListener(Rml::EventId::Change, this);
				if (Rml::Element* parent = menu->GetParentNode())
					parent->RemoveChild(menu);
			}
		if (Rml::Element* root = m_root.get())
		{
			root->RemoveEventListener(Rml::EventId::Click, this);
			root->RemoveEventListener(Rml::EventId::Mousedown, this);
			root->RemoveEventListener(Rml::EventId::Change, this);
			for (const Rml::EventId id : {Rml::EventId::Dragstart, Rml::EventId::Drag, Rml::EventId::Dragend})
				root->RemoveEventListener(id, this);
		}
	}

	std::string InsertRack::quickSlotsMenuRml() const
	{
		std::string rml = R"(<menuitem class="insert-menu-add-qc"><span class="qc-label"/></menuitem>)"
						  R"(<menuitem class="insert-menu-qc-slot" submenu="qc-slot"><span class="qc-label"/><menu>)";
		for (size_t slot = 0; slot < engine::g_maxQuickControls; ++slot)
		{
			rml += R"(<menuitem qc-insert-slot=")";
			rml += std::to_string(slot);
			rml += R"(">)";
			rml += localizedRml(m_strings, "inserts.quickControlSlot", {{"number", std::to_string(slot + 1)}});
			rml += "</menuitem>";
		}
		rml += "</menu></menuitem>";
		return rml;
	}

	std::string InsertRack::rowsRml() const
	{
		const auto text = [this](const char* id) { return Rml::StringUtilities::EncodeRml(m_strings.text(id)); };
		const std::string menu = Rml::StringUtilities::EncodeRml(m_insertMenuId);
		std::string rml;
		for (size_t slot = 0; slot < engine::g_maxSlots; ++slot)
		{
			const std::string name = "inserts-" + std::to_string(slot);
			rml += R"(<div class="insert-divider" gap=")" + std::to_string(slot) + R"(" title=")" +
				text("inserts.dividerTip") + R"("><div class="insert-divider-line"/></div>)";
			rml += R"(<div class="insert" slot=")";
			rml += std::to_string(slot);
			rml += R"(" contextmenu=")";
			rml += menu;
			rml += R"("><div class="inspector-row"><button type="toggle" class="toggle insert-bypass" control=")";
			rml += name;
			rml += R"(-bypass" title=")";
			rml += text("inserts.bypass");
			rml += R"(">)";
			rml += text("inserts.bypassShort");
			rml += R"(</button><button class="insert-name" title=")";
			rml += text("inserts.nameTip");
			rml += R"("/><button type="toggle" class="toggle insert-active" control=")";
			rml += name;
			rml += R"(-active" title=")";
			rml += text("inserts.activate");
			rml += R"(">)";
			rml += text("inserts.activateShort");
			rml += R"(</button><button class="insert-edit" title=")";
			rml += text("inserts.editTip");
			rml += R"(">)";
			rml += text("inserts.editShort");
			rml += R"(</button></div><div class="insert-split"><div class="inspector-row">)"
				   R"(<button type="toggle" class="toggle text insert-split-on" control=")";
			rml += name;
			rml += R"(-split" title=")";
			rml += text("inserts.splitTip");
			rml += R"(">)";
			rml += text("inserts.splitOn");
			rml += R"(</button><span class="inspector-label">)";
			rml += text("inserts.leftShort");
			rml += R"(</span><select control=")";
			rml += name;
			rml += R"(-split-left" title=")";
			rml += text("inserts.splitLeftTip");
			rml += R"(" data-i18n-user=""/><span class="inspector-label">)";
			rml += text("inserts.rightShort");
			rml += R"(</span><select control=")";
			rml += name;
			rml += R"(-split-right" title=")";
			rml += text("inserts.splitRightTip");
			rml += R"(" data-i18n-user=""/></div></div><div class="insert-panel"/></div>)";
		}
		rml += R"(<div class="insert-divider" gap=")" + std::to_string(engine::g_maxSlots) + R"(" title=")" +
			text("inserts.dividerTip") + R"("><div class="insert-divider-line"/></div>)";
		return rml;
	}

	std::string InsertRack::sectionRml() const
	{
		std::string rml = R"(<button class="section-header">)";
		rml += Rml::StringUtilities::EncodeRml(m_strings.text("inserts.title"));
		rml += R"(</button><div class="section-body">)";
		rml += rowsRml();
		rml += "</div>";
		return rml;
	}

	std::string InsertRack::panelRml(const std::string& slot, const std::vector<const Json*>& parameters, bool hosted,
		bool settingsB, const std::string& pluginId)
	{
		const auto text = [this](const char* id) { return Rml::StringUtilities::EncodeRml(m_strings.text(id)); };
		std::string rml = R"(<button class="insert-preset-field" title=")" + text("inserts.presetBrowser") +
			R"("></button><div class="insert-panel-controls"><button class="insert-presets" title=")" +
			text("inserts.presetsTip") + R"(">)" + text("inserts.presetsLabel") +
			R"(</button><button class="insert-step" step="-1" title=")" + text("inserts.previousProgram") +
			R"(">&lt;</button><button class="insert-step" step="1" title=")" + text("inserts.nextProgram") +
			R"(">&gt;</button><button class="insert-ab" title=")" + text("inserts.switchSettings") + R"(">)" +
			text(settingsB ? "inserts.settingsB" : "inserts.settingsA") +
			R"(</button><button class="insert-ab-apply" title=")" + text("inserts.applySettings") + R"(">)" +
			text(settingsB ? "inserts.applyToA" : "inserts.applyToB") + "</button></div>" +
			R"(<div class="insert-panel-controls insert-sidechain hidden"><button type="toggle" class="toggle text insert-sidechain-enabled" title=")" +
			text("sideChain.toggleTip") + R"(">)" + text("sideChain.toggle") +
			R"(</button><button class="insert-sidechain-routing" title=")" + text("sideChain.routing") + R"(">)" +
			text("sideChain.routing") + "</button></div>";
		const std::string builtin = pluginId.rfind("builtin:", 0) == 0 ? pluginId.substr(8) : std::string();
		if (builtin == "stepFilter")
		{
			std::array<std::array<const Json*, 16>, 8> cutoff{};
			std::array<std::array<const Json*, 16>, 8> resonance{};
			for (const Json* parameterPtr : parameters)
			{
				const Json& parameter = *parameterPtr;
				bool cut = false;
				int pattern = 0;
				int step = 0;
				if (stepParameterOf(parameter.at("name").get<std::string>(), cut, pattern, step))
					(cut ? cutoff : resonance)[static_cast<size_t>(pattern)][static_cast<size_t>(step)] = parameterPtr;
			}
			for (const Json* parameterPtr : parameters)
			{
				const Json& parameter = *parameterPtr;
				bool cut = false;
				int pattern = 0;
				int step = 0;
				if (stepParameterOf(parameter.at("name").get<std::string>(), cut, pattern, step))
					continue;
				const uint32_t parameterId = hosted ? parameter.at("target").at("parameter").get<uint32_t>()
													: parameter.at("id").get<uint32_t>();
				rml += parameterRowRml(parameter, parameterId, slot);
			}
			const auto grid = [&](const char* title, const std::array<std::array<const Json*, 16>, 8>& cells)
			{
				rml += R"(<div class="effect-grid"><div class="effect-grid-title">)" +
					Rml::StringUtilities::EncodeRml(m_strings.text(title)) + "</div>";
				for (int pattern = 0; pattern < 8; ++pattern)
				{
					rml += R"(<div class="effect-grid-row"><span class="effect-grid-label">)" +
						Rml::StringUtilities::EncodeRml(
							m_strings.text("inserts.stepPattern", {{"number", std::to_string(pattern + 1)}})) +
						"</span>";
					for (int step = 0; step < 16; ++step)
					{
						const Json* cell = cells[static_cast<size_t>(pattern)][static_cast<size_t>(step)];
						if (cell == nullptr)
							continue;
						const uint32_t parameterId = cell->at("id").get<uint32_t>();
						rml += stepCellRml(*cell, parameterId, slot);
					}
					rml += "</div>";
				}
				rml += "</div>";
			};
			grid("inserts.stepCutoff", cutoff);
			grid("inserts.stepResonance", resonance);
			return rml + R"(<div class="insert-modulation"></div>)";
		}
		if (builtin == "multiEffect")
		{
			using Modules = std::array<std::vector<std::pair<const Json*, std::string>>, 6>;
			Modules modules;
			std::vector<const Json*> globals;
			for (const Json* parameterPtr : parameters)
			{
				const Json& parameter = *parameterPtr;
				std::string key;
				const int module = moduleOfName(parameter.at("name").get<std::string>(), key);
				if (module < 0)
					globals.push_back(parameterPtr);
				else
					modules[static_cast<size_t>(module)].emplace_back(parameterPtr, key);
			}
			for (const Json* parameterPtr : globals)
			{
				const Json& parameter = *parameterPtr;
				const uint32_t parameterId = hosted ? parameter.at("target").at("parameter").get<uint32_t>()
													: parameter.at("id").get<uint32_t>();
				rml += parameterRowRml(parameter, parameterId, slot);
			}
			rml += R"(<div class="effect-module-header">)" +
				Rml::StringUtilities::EncodeRml(m_strings.text("inserts.multiEffectModules")) + "</div>";
			const auto typeOfKey = [](const std::string& key) -> const char*
			{
				if (key == "filter type")
					return "3";
				if (key == "feedback")
					return "5";
				if (key == "threshold" || key == "ratio" || key == "attack" || key == "release" || key == "makeup")
					return "6";
				if (key == "predelay" || key == "decay" || key == "size" || key == "damping")
					return "7";
				return nullptr;
			};
			for (int slotIndex = 0; slotIndex < 6; ++slotIndex)
			{
				const auto& entries = modules[static_cast<size_t>(slotIndex)];
				if (entries.empty())
					continue;
				const std::string slotText = std::to_string(slotIndex);
				rml += R"(<div class="effect-module" module=")" + slotText + R"("><div class="effect-module-header">)" +
					Rml::StringUtilities::EncodeRml(
						m_strings.text("inserts.multiEffectModule", {{"number", std::to_string(slotIndex + 1)}})) +
					"</div>";
				std::vector<const Json*> points;
				for (const auto& [parameterPtr, key] : entries)
				{
					const Json& parameter = *parameterPtr;
					const uint32_t parameterId = parameter.at("id").get<uint32_t>();
					if (key.rfind("curve point ", 0) == 0)
					{
						points.push_back(parameterPtr);
						continue;
					}
					std::string extra = R"( module=")" + slotText + R"(")";
					if (const char* type = typeOfKey(key); type != nullptr)
						extra += R"( module-type=")" + std::string(type) + R"(")";
					rml += parameterRowRml(parameter, parameterId, slot, extra);
				}
				if (!points.empty())
				{
					rml += R"(<div class="effect-curve-row" module=")" + slotText +
						R"("><span class="effect-grid-label">)" +
						Rml::StringUtilities::EncodeRml(m_strings.text("inserts.multiEffectCurve")) +
						R"(</span><div class="effect-curve">)";
					for (const Json* point : points)
					{
						const Json& parameter = *point;
						const uint32_t parameterId = parameter.at("id").get<uint32_t>();
						std::string control = slot;
						control += "-parameter-";
						control += std::to_string(parameterId);
						rml += R"(<fader class="effect-curve-fader" data-i18n-user="" control=")" + control +
							R"(" min=")" + widgets::format(parameter.at("minimum").get<float>()) + R"(" max=")" +
							widgets::format(parameter.at("maximum").get<float>()) + R"(" default=")" +
							widgets::format(parameter.at("default").get<float>()) + R"(" value=")" +
							widgets::format(parameter.at("default").get<float>()) +
							R"(" step="1" decimals="0" unit=")" +
							Rml::StringUtilities::EncodeRml(parameter.at("unit").get<std::string>()) + R"(" title=")" +
							Rml::StringUtilities::EncodeRml(parameter.at("name").get<std::string>()) + R"("/>)";
					}
					rml += "</div></div>";
				}
				rml += "</div>";
			}
			return rml + R"(<div class="insert-modulation"></div>)";
		}
		for (const Json* parameterPtr : parameters)
		{
			const Json& parameter = *parameterPtr;
			const uint32_t parameterId =
				hosted ? parameter.at("target").at("parameter").get<uint32_t>() : parameter.at("id").get<uint32_t>();
			rml += parameterRowRml(parameter, parameterId, slot);
		}
		return rml + R"(<div class="insert-modulation"></div>)";
	}

	void InsertRack::showModulation(Rml::Element& panel, uint64_t channel, uint64_t slot)
	{
		const uint64_t track = m_openPanels.count(slot) == 0 ? 0 : trackOfChannel(channel);
		Rml::Element* place = panel.QuerySelector(".insert-modulation");
		if (track == 0 || place == nullptr) // a bus has no track, so no modulators
		{
			m_modulation.erase(slot);
			return;
		}
		// The rack may show another slot's effect in the same panel now: one view per element.
		for (auto other = m_modulation.begin(); other != m_modulation.end();)
			other = other->first != slot && (other->second->element() == nullptr || other->second->element() == place)
				? m_modulation.erase(other)
				: std::next(other);
		std::unique_ptr<ModulationConnections>& shown = m_modulation[slot];
		if (shown == nullptr || shown->element() != place)
			shown = std::make_unique<ModulationConnections>(m_binding, m_strings, *place, m_modulatorActions, track,
				channel, Json{{"type", "plugin"}, {"slot", slot}}, shown != nullptr && shown->isOpen());
	}

	std::string InsertRack::panelKey(
		const std::string& pluginId, const Json* builtinPlugin, bool hosted, const std::vector<const Json*>& parameters)
	{
		if (builtinPlugin != nullptr)
			return pluginId + "|builtin";
		if (!hosted)
			return pluginId;
		std::string key = pluginId + "|hosted";
		for (const Json* parameter : parameters)
		{
			const Json& each = *parameter;
			key += "|" + each.at("target").at("parameter").dump() + "," + each.at("name").dump() + "," +
				each.at("unit").dump() + "," + each.at("minimum").dump() + "," + each.at("maximum").dump() + "," +
				each.at("default").dump() + "," + each.at("stepped").dump() + "," + each.at("options").dump();
		}
		return key;
	}

	std::string InsertRack::hostedSlotsKey(const Json& channel) const
	{
		std::string key;
		for (const Json& slotId : channel.value("slots", Json::array()))
		{
			const Json* slot = findIn(m_project, "slots", slotId);
			if (slot == nullptr)
				continue;
			const std::string plugin = slot->at("plugin").get<std::string>();
			if (plugin.rfind("builtin:", 0) == 0)
				continue;
			key += slot->at("id").dump() + ":" + plugin + ";";
		}
		return key;
	}

	std::vector<const Json*> InsertRack::parametersOf(uint64_t channel, uint64_t slot, const Json* builtinPlugin) const
	{
		std::vector<const Json*> parameters;
		if (builtinPlugin != nullptr)
		{
			for (const Json& parameter : builtinPlugin->at("parameters"))
				parameters.push_back(&parameter);
			return parameters;
		}
		const auto listed = m_parameters.find(channel);
		if (listed == m_parameters.end() || !listed->second.is_array())
			return parameters;
		for (const Json& parameter : listed->second)
		{
			const auto target = parameter.find("target");
			if (target == parameter.end() || !target->is_object() || target->value("type", std::string()) != "plugin" ||
				target->value("slot", uint64_t{0}) != slot)
				continue;
			if (parameter.value("file", false))
				continue; // no control for a file yet: the panel would show the hash as a number
			parameters.push_back(&parameter);
		}
		return parameters;
	}

	void InsertRack::requestParameters(uint64_t channel, const std::string& key)
	{
		m_parametersKey[channel] = key;
		m_binding.send("parameter.list", {{"channel", channel}},
			[this, alive = std::weak_ptr<bool>(m_alive), channel, key](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				const auto pending = m_parametersKey.find(channel);
				if (pending == m_parametersKey.end() || pending->second != key)
					return;
				Json parameters = result.value.value("parameters", Json::array());
				const auto current = m_parameters.find(channel);
				const bool changed = current == m_parameters.end() || current->second != parameters;
				m_parameters[channel] = std::move(parameters);
				if (!changed)
					return;
				for (const auto& shown : m_modulation)
					shown.second->parametersChanged();
				showAgain();
			});
	}

	void InsertRack::requestSideChainRouting(const Json& slot)
	{
		const uint64_t id = slot.at("id").get<uint64_t>();
		const std::string plugin = slot.at("plugin").get<std::string>();
		m_binding.send("plugin.sideChainRouting", {{"slot", id}},
			[this, alive = std::weak_ptr<bool>(m_alive), id, plugin](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				const Json* found = findIn(m_project, "slots", id);
				if (found == nullptr || found->at("plugin") != plugin)
					return;
				Json& cached = m_sideChainRouting[id];
				if (cached == result.value)
					return;
				cached = result.value;
				showAgain();
			});
	}

	const Json* InsertRack::projectChannel(uint64_t id) const
	{
		const Json* channel = findIn(m_project, "channels", id);
		return channel != nullptr ? channel : findIn(m_project, "busses", id);
	}

	const Json* InsertRack::slotAt(const Json& channel, int index) const
	{
		const Json slots = channel.value("slots", Json::array());
		if (index < 0 || static_cast<size_t>(index) >= slots.size())
			return nullptr;
		return findIn(m_project, "slots", slots.at(static_cast<size_t>(index)));
	}

	uint64_t InsertRack::trackOfChannel(uint64_t channel) const
	{
		if (m_project == nullptr || !m_project->is_object())
			return 0;
		// By reference: value would copy the whole list.
		if (const auto tracks = m_project->find("tracks"); tracks != m_project->end())
			for (const Json& track : *tracks)
				if (track.value("channel", Json()) == channel)
					return track.at("id").get<uint64_t>();
		return 0;
	}

	std::string InsertRack::stepKey(uint64_t channel, const std::string& name) const
	{
		return m_stepOwner + "channel " + std::to_string(channel) + " " + name;
	}

	std::string InsertRack::fieldValue(const std::string& key, const std::string& value, uint64_t read) const
	{
		const Json* shown = m_binding.shown(key, read);
		if (shown != nullptr)
			return shown->get<std::string>();
		return value;
	}

	std::function<void(const engine::Result&)> InsertRack::whenRefused()
	{
		return [this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
		{
			if (!alive.expired() && !result.ok())
				showAgain();
		};
	}

	void InsertRack::showAgain()
	{
		if (m_showAgain)
			m_showAgain();
	}

	void InsertRack::readProcessors()
	{
		m_binding.send("processor.list", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_processors = result.value.at("processors");
				if (m_effectMenu && m_effectMenu->IsClassSet("open"))
					fillEffectMenu();
				showAgain();
			});
	}

	void InsertRack::readPlugins()
	{
		m_binding.send("plugins.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_plugins = result.value;
				if (m_effectMenu && m_effectMenu->IsClassSet("open"))
					fillEffectMenu();
			});
	}

	void InsertRack::show(const Json& project, const Json& channel, Rml::Element& container, uint64_t read)
	{
		m_project = &project;
		if (!channel.is_object())
			return;
		m_showing = true;
		const uint64_t channelId = channel.at("id").get<uint64_t>();
		const bool bus = channel.contains("direction"); // a bus can't split a slot's output
		const int preFaderSlots =
			static_cast<int>(channel.value("preFaderSlots", static_cast<int64_t>(engine::g_maxSlots)));
		const widgets::Options destinations = bus ? widgets::Options() : splitDestinations(project, channelId);
		const std::string channelText = std::to_string(channelId);
		const std::string hostedKey = hostedSlotsKey(channel);
		if (hostedKey.empty())
		{
			m_parametersKey.erase(channelId);
			m_parameters.erase(channelId);
		}
		else if (const auto fetched = m_parametersKey.find(channelId);
			fetched == m_parametersKey.end() || fetched->second != hostedKey)
		{
			requestParameters(channelId, hostedKey);
		}
		for (size_t index = 0; index < engine::g_maxSlots; ++index)
		{
			const std::string name = "inserts-" + std::to_string(index);
			Rml::Element* box = container.QuerySelector(".insert[slot=" + std::to_string(index) + "]");
			if (box == nullptr)
				continue;
			if (box->GetAttribute<Rml::String>("channel", "") != channelText)
				box->SetAttribute("channel", channelText);
			const Json* slot = slotAt(channel, static_cast<int>(index));
			const bool loaded = slot != nullptr;
			setClass(*box, "empty", !loaded);
			setClass(*box, "pre-fader", static_cast<int>(index) < preFaderSlots);
			setClass(*box, "post-fader", static_cast<int>(index) >= preFaderSlots);
			setClass(*box, "bypassed", loaded && slot->at("bypass") == true);
			setClass(*box, "inactive", loaded && slot->at("active") == false);
			setClass(*box, "open", loaded && m_openPanels.count(slot->at("id").get<uint64_t>()) != 0);
			const bool split = loaded && slot->contains("split");
			setClass(*box, "split", split);
			const Json* problem = loaded
				? m_problems.find(slot->at("id").get<uint64_t>(), slot->at("plugin").get<std::string>())
				: nullptr;
			setClass(*box, "not-loaded", problem != nullptr);
			if (Rml::Element* nameButton = box->QuerySelector(".insert-name"))
			{
				setAttribute(*nameButton, "title",
					problem != nullptr ? m_problems.tip(*problem) : m_strings.text("inserts.nameTip"));
				const std::string shown = loaded ? R"(<span data-i18n-user="">)" +
						Rml::StringUtilities::EncodeRml(slot->at("name").get<std::string>()) + "</span>"
												 : std::to_string(index + 1);
				if (nameButton->GetInnerRML() != shown)
					nameButton->SetInnerRML(shown);
			}
			if (Rml::Element* bypass = box->QuerySelector("button[control=" + name + "-bypass]"))
				checked(*bypass, loaded && slot->at("bypass") == true);
			if (Rml::Element* active = box->QuerySelector("button[control=" + name + "-active]"))
				checked(*active, !loaded || slot->at("active") != false);
			if (Rml::Element* edit = box->QuerySelector(".insert-edit"))
				setClass(*edit, "unavailable", !loaded);
			if (Rml::Element* splitRow = box->QuerySelector(".insert-split"))
			{
				setClass(*splitRow, "unavailable", !loaded || bus);
				if (Rml::Element* on = box->QuerySelector("button[control=" + name + "-split]"))
					checked(*on, split);
				if (loaded && !bus)
				{
					std::string leftValue;
					std::string rightValue;
					if (split)
					{
						leftValue = slot->at("split").at("left").dump();
						rightValue = slot->at("split").at("right").dump();
					}
					else if (!destinations.empty())
					{
						leftValue = destinations.front().first;
						rightValue = destinations.size() > 1 ? destinations.at(1).first : destinations.front().first;
					}
					for (const bool left : {true, false})
					{
						const std::string side = left ? "left" : "right";
						std::string splitControl = name + "-split-";
						splitControl += side;
						if (Rml::Element* select = box->QuerySelector("select[control=" + splitControl + "]"))
						{
							widgets::fill(*select, destinations, left ? leftValue : rightValue);
							if (split)
								select->RemoveAttribute("disabled");
							else
								select->SetAttribute("disabled", "");
						}
					}
				}
			}
			Rml::Element* panel = box->QuerySelector(".insert-panel");
			if (panel == nullptr)
				continue;
			const std::string pluginId = loaded ? slot->at("plugin").get<std::string>() : std::string();
			const Json* plugin = loaded ? builtinEffect(m_processors, pluginId) : nullptr;
			const bool hosted = loaded && plugin == nullptr && pluginId.rfind("builtin:", 0) != 0;
			const std::vector<const Json*> parameters = loaded && (plugin != nullptr || hosted)
				? parametersOf(channelId, slot->at("id").get<uint64_t>(), plugin)
				: std::vector<const Json*>();
			const bool settingsB = loaded && slot->value("settingsB", false);
			const std::string shownKey = loaded ? panelKey(pluginId, plugin, hosted, parameters) : std::string();
			const std::optional<std::string> external = engine::externalEffectName(pluginId);
			if (panel->GetAttribute<Rml::String>("plugin", "") != shownKey)
			{
				if (external)
					panel->SetInnerRML(externalPanelRml(name));
				else
					panel->SetInnerRML(
						loaded ? panelRml(name, parameters, hosted, settingsB, pluginId) : std::string());
				panel->SetAttribute("plugin", shownKey);
				Rml::ElementList controls;
				panel->QuerySelectorAll(controls, "[control]");
				for (Rml::Element* control : controls)
					control->SetAttribute("contextmenu", m_insertMenuId);
			}
			if (Rml::Element* field = loaded ? panel->QuerySelector(".insert-preset-field") : nullptr)
			{
				const uint64_t id = slot->at("id").get<uint64_t>();
				wantPresetName(id);
				const auto known = m_presetNames.find(id);
				const bool named = known != m_presetNames.end() && !known->second.empty();
				const std::string shown = named
					? R"(<span data-i18n-user="">)" + Rml::StringUtilities::EncodeRml(known->second) + "</span>"
					: Rml::StringUtilities::EncodeRml(m_strings.text("inserts.noPreset"));
				if (field->GetInnerRML() != shown)
					field->SetInnerRML(shown);
			}
			if (loaded)
			{
				const std::pair<const char*, const char*> labels[] = {
					{".insert-ab", settingsB ? "inserts.settingsB" : "inserts.settingsA"},
					{".insert-ab-apply", settingsB ? "inserts.applyToA" : "inserts.applyToB"}};
				for (const auto& [selector, id] : labels)
					if (Rml::Element* button = panel->QuerySelector(selector))
					{
						const std::string label = Rml::StringUtilities::EncodeRml(m_strings.text(id));
						if (button->GetInnerRML() != label)
							button->SetInnerRML(label);
					}
			}
			if (loaded && !external)
			{
				if (Rml::Element* sideChain = panel->QuerySelector(".insert-sidechain"))
				{
					const auto found = m_sideChainRouting.find(slot->at("id").get<uint64_t>());
					const bool available = found != m_sideChainRouting.end() && !found->second.at("inputs").empty();
					setClass(*sideChain, "hidden", !available);
					if (Rml::Element* toggle = sideChain->QuerySelector(".insert-sidechain-enabled"))
						checked(*toggle, available && found->second.at("enabled") == true);
				}
				if (m_openPanels.count(slot->at("id").get<uint64_t>()) != 0)
					requestSideChainRouting(*slot);
			}
			if (external)
				showExternalPanel(*panel, *external);
			else if (loaded)
				showParameters(*panel, name, channelId, *slot, parameters, read);
			if (loaded)
				showModulation(*panel, channelId, slot->at("id").get<uint64_t>());
		}
		showDivider(container, preFaderSlots);
		// The Inserts section header's menu (pp. 478, 570-571), in the inspector and in a mixer strip.
		if (Rml::Element* header = container.QuerySelector(".section-header, .mixer-inserts-header"))
		{
			setAttribute(*header, "contextmenu", m_chainMenuId);
			setAttribute(*header, "inserts-channel", channelText);
		}
		m_showing = false;
	}

	void InsertRack::showParameters(Rml::Element& panel, const std::string& name, uint64_t channelId, const Json& slot,
		const std::vector<const Json*>& parameters, uint64_t read)
	{
		std::map<uint32_t, double> current;
		for (const Json* parameterPtr : parameters)
		{
			const Json& parameter = *parameterPtr;
			const uint32_t parameterId = parameter.contains("target")
				? parameter.at("target").at("parameter").get<uint32_t>()
				: parameter.at("id").get<uint32_t>();
			const std::string id = std::to_string(parameterId);
			std::string control = name;
			control += "-parameter-";
			control += id;
			double value = parameter.value("value", parameter.at("default").get<double>());
			for (const Json& set : slot.at("parameters"))
				if (set.at("parameter").get<uint32_t>() == parameterId)
					value = set.at("value").get<double>();
			value =
				m_binding.playing(channelId, {{"type", "plugin"}, {"slot", slot.at("id")}, {"parameter", parameterId}})
					.value_or(value);
			if (Rml::Element* select = panel.QuerySelector("select[control=" + control + "]"))
			{
				widgets::Options options;
				const Json& names = parameter.at("options");
				for (size_t option = 0; option < names.size(); ++option)
					options.emplace_back(std::to_string(option), names[option].get<std::string>());
				widgets::fill(*select, options, std::to_string(std::lround(value)));
				widgets::markUserOptions(*select);
				current[parameterId] = value;
			}
			else if (Rml::Element* field = panel.QuerySelector("valuefield[control=" + control + "]"))
			{
				setAttribute(*field, "value",
					fieldValue(stepKey(channelId, control), widgets::format(static_cast<float>(value)), read));
				current[parameterId] = value;
			}
			else if (Rml::Element* fader = panel.QuerySelector("fader[control=" + control + "]"))
			{
				setAttribute(*fader, "value", widgets::format(static_cast<float>(value)));
				current[parameterId] = value;
			}
		}
		// The multi-effect shows the controls of each module's chosen type only.
		for (int slotIndex = 0; slotIndex < 6; ++slotIndex)
		{
			const std::string prefix = "Module " + std::to_string(slotIndex + 1) + " type";
			const auto found = std::find_if(parameters.begin(), parameters.end(),
				[&prefix](const Json* parameter) { return parameter->at("name").get<std::string>() == prefix; });
			if (found == parameters.end())
				continue;
			const uint32_t typeId = (*found)->at("id").get<uint32_t>();
			const double type = current.count(typeId) != 0 ? current.at(typeId) : (*found)->at("default").get<double>();
			const std::string selector = ".effect-module[module=\"" + std::to_string(slotIndex) + "\"] [module-type]";
			Rml::ElementList rows;
			panel.QuerySelectorAll(rows, selector);
			for (Rml::Element* row : rows)
				setClass(*row, "effect-hidden",
					row->GetAttribute<Rml::String>("module-type", "") != std::to_string(std::lround(type)));
		}
	}

	void InsertRack::showPlaying()
	{
		if (!m_root || m_openPanels.empty())
			return;
		Rml::ElementList boxes;
		m_root->QuerySelectorAll(boxes, ".insert.open[channel]");
		for (Rml::Element* box : boxes)
		{
			const auto channelId = std::stoull(box->GetAttribute<Rml::String>("channel", "0"));
			const int index = box->GetAttribute<int>("slot", -1);
			const Json* channel = m_binding.moved(channelId).count("values") != 0 ? projectChannel(channelId) : nullptr;
			const Json* slot = channel != nullptr ? slotAt(*channel, index) : nullptr;
			Rml::Element* panel = box->QuerySelector(".insert-panel");
			if (slot == nullptr || panel == nullptr)
				continue;
			m_showing = true;
			showParameters(*panel, "inserts-" + std::to_string(index), channelId, *slot,
				parametersOf(channelId, slot->at("id").get<uint64_t>(),
					builtinEffect(m_processors, slot->at("plugin").get<std::string>())),
				m_binding.handed());
			m_showing = false;
			if (Rml::Context* context = m_root->GetContext())
				context->RequestNextUpdate(0);
		}
	}

	void InsertRack::showDivider(Rml::Element& container, int gap)
	{
		Rml::ElementList dividers;
		container.QuerySelectorAll(dividers, ".insert-divider");
		const Rml::Element* row = container.QuerySelector(".insert[channel]");
		const std::string channel = row != nullptr ? row->GetAttribute<Rml::String>("channel", "") : std::string();
		for (Rml::Element* each : dividers)
		{
			if (!channel.empty() && each->GetAttribute<Rml::String>("channel", "") != channel)
				each->SetAttribute("channel", channel);
			setClass(*each, "at", each->GetAttribute<int>("gap", -1) == gap);
		}
	}

	void InsertRack::changeInsert(Rml::Element& control, const Rml::Event& event)
	{
		Rml::Element* box = control.Closest(".insert");
		if (box == nullptr)
			return;
		const auto channelText = box->GetAttribute<Rml::String>("channel", "");
		if (channelText.empty())
			return;
		const uint64_t channelId = std::strtoull(channelText.c_str(), nullptr, 10);
		const Json* channel = projectChannel(channelId);
		if (channel == nullptr)
			return;
		const std::vector<std::string> path = controlPath(control.GetAttribute<Rml::String>("control", ""));
		if (path.size() < 3 || path[0] != "inserts")
			return;
		const size_t index = std::strtoul(path[1].c_str(), nullptr, 10);
		const Json& slotIds = channel->value("slots", Json::array());
		if (index >= slotIds.size())
			return;
		const Json slot = slotIds.at(index);
		const std::string& field = path[2];
		if (field == "bypass" || field == "active")
		{
			const bool on = event.GetParameter<bool>("value", false);
			const Json* current = slotAt(*channel, static_cast<int>(index));
			if (current == nullptr || (current->at(field) == on))
				return;
			// Alt/Opt-click on Bypass activates or deactivates the effect instead (reference manual p. 547).
			if (field == "bypass" && std::exchange(m_altClick, false))
			{
				checked(control, !on);
				m_binding.send(
					"plugin.set", {{"slot", slot}, {"active", current->at("active") == false}}, whenRefused());
				return;
			}
			m_binding.send("plugin.set", {{"slot", slot}, {field, on}}, whenRefused());
			return;
		}
		if (field == "split")
		{
			const std::string base = path[0] + "-" + path[1];
			const auto selectValue = [box, &base](const char* side) -> std::string
			{
				std::string splitControl = base + "-split-";
				splitControl += side;
				if (Rml::Element* select = box->QuerySelector("select[control=" + splitControl + "]"))
					if (const auto* form = rmlui_dynamic_cast<const Rml::ElementFormControlSelect*>(select))
						return form->GetValue();
				return {};
			};
			if (path.size() == 3)
			{
				if (!event.GetParameter<bool>("value", false))
				{
					m_binding.send("plugin.set", {{"slot", slot}, {"split", nullptr}}, whenRefused());
					return;
				}
				std::string left = selectValue("left");
				std::string right = selectValue("right");
				if (left.empty() || right.empty())
				{
					const widgets::Options destinations =
						m_project != nullptr ? splitDestinations(*m_project, channelId) : widgets::Options();
					if (destinations.empty())
					{
						showAgain();
						return;
					}
					if (left.empty())
						left = destinations.front().first;
					if (right.empty())
						right = destinations.size() > 1 ? destinations.at(1).first : destinations.front().first;
				}
				m_binding.send("plugin.set",
					{{"slot", slot}, {"split", {{"left", std::stoull(left)}, {"right", std::stoull(right)}}}},
					whenRefused());
				return;
			}
			if (path.size() == 4 && (path[3] == "left" || path[3] == "right"))
			{
				// This side only: the other list may still show an older choice, and sending it would undo the newer.
				Json split = Json::object();
				split[path[3]] = std::stoull(event.GetParameter<Rml::String>("value", "0"));
				m_binding.send("plugin.set", {{"slot", slot}, {"split", std::move(split)}}, whenRefused());
			}
			return;
		}
		if (field == "external" && path.size() == 4)
		{
			const Json* current = slotAt(*channel, static_cast<int>(index));
			if (current == nullptr)
				return;
			if (const auto name = engine::externalEffectName(current->at("plugin").get<std::string>()))
				setExternalEffect(*name, path[3], static_cast<double>(event.GetParameter<float>("value", 0.0F)));
			return;
		}
		if (field != "parameter" || path.size() != 4)
			return;
		const auto parameter = static_cast<uint32_t>(std::strtoul(path[3].c_str(), nullptr, 10));
		const bool select = event.GetTargetElement() != nullptr && event.GetTargetElement()->GetTagName() == "select";
		const double value = select ? std::strtod(event.GetParameter<Rml::String>("value", "0").c_str(), nullptr)
									: static_cast<double>(event.GetParameter<float>("value", 0.0F));
		const Json* current = slotAt(*channel, static_cast<int>(index));
		if (current == nullptr)
			return;
		// A choice of what the control shows: what its automation plays, else the static value.
		std::optional<double> shows =
			m_binding.playing(channelId, {{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}});
		for (const Json& set : current->at("parameters"))
			if (!shows && set.at("parameter") == parameter)
				shows = set.at("value").get<double>();
		if (shows && std::abs(*shows - value) < 1e-6 && event.GetParameter<int>("gesture", 0) == 0)
			return;
		const Json channelJson = channel->at("id");
		const Json step = {{"command", "parameter.set"},
			{"parameters",
				{{"channel", channelJson}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}}},
					{"value", value}}}};
		const auto controlName = control.GetAttribute<Rml::String>("control", "");
		const std::string key = stepKey(channelId, controlName);
		m_binding.sendStep(
			event.GetParameter<int>("gesture", 0), key, m_strings.text("undo.changeEffectParameter"),
			Json::array({step}),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && !result.ok())
					showAgain();
			},
			widgets::format(static_cast<float>(value)));
	}

	void InsertRack::openEffectMenu(Rml::Element& name, uint64_t channel, int slot)
	{
		if (m_effectMenu == nullptr)
			return;
		m_effectMenuChannel = channel;
		m_effectMenuSlot = slot;
		fillEffectMenu();
		openMenu(*m_effectMenu.get(), {name.GetAbsoluteLeft(), name.GetAbsoluteTop() + name.GetOffsetHeight()});
	}

	void InsertRack::fillEffectMenu()
	{
		if (m_effectMenu == nullptr)
			return;
		const auto encode = [](const std::string& value) { return Rml::StringUtilities::EncodeRml(value); };
		std::string rml = R"(<input type="text" class="insert-search" placeholder=")" +
			Rml::StringUtilities::EncodeRml(m_strings.text("inserts.search")) + R"("/>)";
		// The parts that have something to show, with a separator between two.
		bool first = true;
		const auto add = [&rml, &first](const std::string& part)
		{
			if (part.empty())
				return;
			rml += (first ? "" : "<menuseparator/>") + part;
			first = false;
		};
		const Json* channel = projectChannel(m_effectMenuChannel);
		if (channel != nullptr)
		{
			const Json& slotIds = channel->value("slots", Json::array());
			if (m_effectMenuSlot >= 0 && static_cast<size_t>(m_effectMenuSlot) < slotIds.size())
				add(R"(<menuitem class="no-effect">)" +
					Rml::StringUtilities::EncodeRml(m_strings.text("inserts.noEffect")) + "</menuitem>");
		}
		std::vector<EffectItem> effects = offeredEffects(m_processors, m_plugins);
		const size_t plugins = effects.size(); // then the external effects (#1867)
		for (const auto& external : m_externalEffects.items())
			effects.push_back({"external:" + external.key(), external.key(), ""});
		std::vector<const EffectItem*> favorites;
		for (const Json& plugin : m_effectFavorites)
		{
			const auto id = plugin.get<std::string>();
			const auto found = std::find_if(
				effects.begin(), effects.end(), [&id](const EffectItem& effect) { return effect.id == id; });
			if (found != effects.end())
				favorites.push_back(&*found);
		}
		const auto item = [this, &encode](const EffectItem& effect, const char* extra)
		{
			return R"(<menuitem )" + std::string(extra) + R"(effect=")" + encode(effect.id) + R"(" match=")" +
				encode(text::asciiLower(effect.name)) + R"("><span data-i18n-user="">)" + encode(effect.name) +
				"</span>" + widgets::tagRml(pluginFormatName(m_strings, effect.format)) +
				R"(<svg class="icon effect-favorite" src="../icons/effect-favorite.svg"/></menuitem>)";
		};
		if (!favorites.empty())
		{
			std::string part = R"(<menuitem class="effect-header" disabled>)" +
				Rml::StringUtilities::EncodeRml(m_strings.text("inserts.favorites")) + "</menuitem>";
			for (const EffectItem* effect : favorites)
				part += item(*effect, R"(class="favorite" )");
			add(part);
		}
		// The items of the active collection's effects, where it has them, and of the external effects (#3089).
		std::map<std::string, std::string> items;
		std::string external;
		for (size_t i = 0; i < effects.size(); ++i)
		{
			const EffectItem& effect = effects[i];
			if (std::any_of(favorites.begin(), favorites.end(),
					[&effect](const EffectItem* each) { return each->id == effect.id; }))
				continue;
			if (i < plugins)
				items[effect.id] = item(effect, "");
			else
				external += item(effect, "");
		}
		if (const Json* collection = activeCollection(m_plugins, "effect"); collection != nullptr)
			add(collectionRml(*collection, "effect",
				[&items](const std::string& id)
				{
					const auto found = items.find(id);
					return found != items.end() ? found->second : std::string();
				}));
		if (!external.empty())
			add(R"(<menuitem class="effect-header" disabled>)" +
				Rml::StringUtilities::EncodeRml(m_strings.text("inserts.external")) + "</menuitem>" + external);
		fillSearchMenu(*m_effectMenu.get(), rml);
	}

	void InsertRack::effectMenuClick(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		if (target == nullptr || m_effectMenu == nullptr)
			return;
		if (const Rml::Element* star =
				target->IsClassSet("effect-favorite") ? target : target->Closest(".effect-favorite");
			star != nullptr)
		{
			const Rml::Element* item = star->Closest("menuitem");
			if (item == nullptr)
				return;
			const auto plugin = item->GetAttribute<Rml::String>("effect", "");
			Json favorites = m_effectFavorites;
			const auto found = std::find(favorites.begin(), favorites.end(), plugin);
			if (found != favorites.end())
				favorites.erase(found);
			else
				favorites.push_back(plugin);
			m_effectFavorites = favorites;
			m_effectFavoritesSent = favorites;
			m_binding.send("settings.set", {{"key", "ui.effectFavorites"}, {"value", std::move(favorites)}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result&)
				{
					if (alive.expired())
						return;
					m_effectFavoritesSent.reset();
					if (m_effectMenu && m_effectMenu->IsClassSet("open"))
						fillEffectMenu();
				});
			// The press on the star took the focus from the search field: typing goes on there.
			if (Rml::Element* field = m_effectMenu->GetFirstChild(); field != nullptr)
				field->Focus();
			event.StopPropagation();
			return;
		}
		if (const Rml::Element* none = target->IsClassSet("no-effect") ? target : target->Closest("menuitem.no-effect");
			none != nullptr)
		{
			const Json* channel = projectChannel(m_effectMenuChannel);
			if (channel == nullptr || m_effectMenuSlot < 0)
				return;
			const Json& slotIds = channel->value("slots", Json::array());
			if (static_cast<size_t>(m_effectMenuSlot) >= slotIds.size())
				return;
			m_binding.send(
				"plugin.remove", {{"slot", slotIds.at(static_cast<size_t>(m_effectMenuSlot))}}, whenRefused());
			return;
		}
		const Rml::Element* item = target->HasAttribute("effect") ? target : target->Closest("menuitem[effect]");
		const Json* channel = projectChannel(m_effectMenuChannel);
		if (item == nullptr || channel == nullptr || m_effectMenuSlot < 0)
			return;
		const Json& slotIds = channel->value("slots", Json::array());
		const auto plugin = item->GetAttribute<Rml::String>("effect", "");
		const Json channelId = channel->at("id");
		if (static_cast<size_t>(m_effectMenuSlot) < slotIds.size())
		{
			const Json commands = Json::array(
				{Json{{"command", "plugin.remove"}, {"parameters", {{"slot", slotIds.at(m_effectMenuSlot)}}}},
					Json{{"command", "plugin.insert"},
						{"parameters", {{"channel", channelId}, {"plugin", plugin}, {"index", m_effectMenuSlot}}}}});
			m_binding.send("history.transaction",
				{{"description", m_strings.text("undo.replaceInsertEffect")}, {"commands", commands}},
				[this, alive = std::weak_ptr<bool>(m_alive), plugin](const engine::Result& result)
				{
					if (alive.expired())
						return;
					if (!result.ok())
					{
						showAgain();
						return;
					}
					const uint64_t added = result.value.at("results").at(1).at("slot").at("id").get<uint64_t>();
					openInserted(added, plugin);
				});
			return;
		}
		m_binding.send("plugin.insert", {{"channel", channelId}, {"plugin", plugin}},
			[this, alive = std::weak_ptr<bool>(m_alive), plugin](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (!result.ok())
				{
					showAgain();
					return;
				}
				const uint64_t added = result.value.at("slot").at("id").get<uint64_t>();
				openInserted(added, plugin);
			});
	}

	std::string InsertRack::presetPlugin(uint64_t slot) const
	{
		if (const Json* found = findIn(m_project, "slots", Json(slot)); found != nullptr)
			return found->value("plugin", std::string());
		return {};
	}

	void InsertRack::wantPresetName(uint64_t slot)
	{
		if (engine::externalEffectName(presetPlugin(slot))) // it has none
			return;
		if (m_openPanels.count(slot) == 0 || !m_presetNames.emplace(slot, std::string()).second)
			return;
		m_binding.send("plugin.presets", {{"slot", slot}},
			[this, alive = std::weak_ptr<bool>(m_alive), slot](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				for (const Json& preset : result.value.at("presets"))
					if (preset.value("current", false))
					{
						m_presetNames[slot] = preset.at("name").get<std::string>();
						showAgain();
					}
			});
	}

	void InsertRack::presetsChanged(const engine::Event& event)
	{
		// A renamed or removed preset, or the plugin's own ones found: the fields ask again.
		m_presetNames.clear();
		showAgain();
		if (m_presetSlot == 0 || !m_presetMenu || !m_presetMenu->IsClassSet("open"))
			return;
		if (const auto slot = event.data.find("slot"); slot != event.data.end())
		{
			if (*slot == Json(m_presetSlot))
				requestPresets(m_presetSlot, presetPlugin(m_presetSlot));
			return;
		}
		if (const auto plugin = event.data.find("plugin");
			plugin != event.data.end() && plugin->is_string() && plugin->get<std::string>() == m_presetPlugin)
		{
			const std::string current = presetPlugin(m_presetSlot);
			requestPresets(m_presetSlot, current.empty() ? m_presetPlugin : current);
		}
	}

	void InsertRack::pluginChanged(const engine::Event& event)
	{
		const auto slot = event.data.find("slot");
		if (slot == event.data.end() || !slot->is_object())
			return;
		const uint64_t id = slot->value("id", uint64_t{0});
		if (id == 0)
			return;
		m_presetNames.erase(id); // it may have loaded a preset: its field asks as the project is read again
		const std::string status = slot->value("status", std::string());
		const auto known = m_slotStatuses.find(id);
		if (known != m_slotStatuses.end() && known->second == status)
			return;
		m_slotStatuses[id] = status;
		const Json* described = findIn(m_project, "slots", Json(id));
		if (described == nullptr || described->at("plugin").get<std::string>().rfind("builtin:", 0) == 0)
			return;
		const uint64_t channel = described->value("channel", uint64_t{0});
		if (channel != 0 && m_parametersKey.erase(channel) != 0)
			showAgain();
	}

	// A preset loaded or an A/B settings bank switched replaces the parameters a hosted effect reports, so its
	// parameter list is read again; the next project read shows it.
	void InsertRack::historyChanged(const engine::Event& event)
	{
		const auto presetAction = [&event](const char* key)
		{
			const auto action = event.data.find(key);
			return action != event.data.end() && action->is_string() &&
				(*action == "Load plugin preset" || *action == "Switch plugin A/B settings");
		};
		if (!presetAction("undo") && !presetAction("redo"))
			return;
		m_parametersKey.clear();
	}

	void InsertRack::requestPresets(uint64_t slot, const std::string& plugin)
	{
		if (slot != m_presetSlot)
			return;
		if (!plugin.empty())
			m_presetPlugin = plugin;
		const uint64_t request = ++m_presetRequest;
		m_binding.send("plugin.presets", {{"slot", slot}},
			[this, alive = std::weak_ptr<bool>(m_alive), slot, request](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_presetSlot != slot || m_presetRequest != request)
					return;
				m_presets = result.value.value("presets", Json::array());
				if (m_presetMenu && m_presetMenu->IsClassSet("open"))
					fillPresetMenu();
			});
	}

	void InsertRack::openPresetMenu(Rml::Element& anchor, uint64_t slot, const std::string& plugin)
	{
		if (m_presetMenu == nullptr)
			return;
		m_presetSlot = slot;
		m_presetPlugin = plugin;
		m_presets = Json::array();
		requestPresets(slot, plugin);
		fillPresetMenu();
		openMenu(*m_presetMenu.get(), {anchor.GetAbsoluteLeft(), anchor.GetAbsoluteTop() + anchor.GetOffsetHeight()});
	}

	void InsertRack::fillPresetMenu()
	{
		if (m_presetMenu == nullptr)
			return;
		const auto encode = [](const std::string& value) { return Rml::StringUtilities::EncodeRml(value); };
		std::string rml;
		std::string removes;
		bool hasUser = false;
		for (const Json& preset : m_presets)
		{
			const std::string name = preset.value("name", std::string());
			const std::string source = preset.value("source", std::string("plugin"));
			rml += R"(<menuitem class="insert-preset" preset-name=")" + encode(name) + R"(" preset-source=")" +
				encode(source) + R"(")";
			if (source == "plugin")
				rml += R"( preset-location=")" + encode(preset.value("location", std::string())) + R"(" preset-key=")" +
					encode(preset.value("key", std::string())) + R"(" preset-category=")" +
					encode(preset.value("category", std::string())) + R"(")";
			rml += R"(><span data-i18n-user="">)" + encode(name) + "</span></menuitem>";
			if (source == "user")
			{
				hasUser = true;
				removes += R"(<menuitem class="insert-preset-remove" preset-name=")" + encode(name) +
					R"("><span data-i18n-user="">)" + encode(name) + "</span></menuitem>";
			}
		}
		if (!m_presets.empty())
			rml += "<menuseparator/>";
		rml += R"(<menuitem class="insert-preset-save">)" + encode(m_strings.text("inserts.presetSaveItem")) +
			R"(</menuitem><menuitem class="insert-preset-default">)" +
			encode(m_strings.text("inserts.presetDefaultItem")) + "</menuitem>";
		rml += R"(<menuitem class="insert-preset-delete" submenu="delete")";
		if (!hasUser)
			rml += R"( disabled="")";
		rml += ">" + encode(m_strings.text("inserts.presetDeleteItem")) + "<menu>" + removes + "</menu></menuitem>";
		m_presetMenu->SetInnerRML(rml);
	}

	void InsertRack::presetMenuClick(Rml::Element& target)
	{
		const Rml::Element* item = chosenItem(target, m_presetMenu.get());
		if (item == nullptr || m_presetSlot == 0)
			return;
		if (item->IsClassSet("insert-preset"))
		{
			const auto source = item->GetAttribute<Rml::String>("preset-source", "");
			Json parameters = {{"slot", m_presetSlot}, {"name", item->GetAttribute<Rml::String>("preset-name", "")},
				{"source", source}};
			if (source == "plugin")
			{
				parameters["location"] = item->GetAttribute<Rml::String>("preset-location", "");
				parameters["key"] = item->GetAttribute<Rml::String>("preset-key", "");
				parameters["category"] = item->GetAttribute<Rml::String>("preset-category", "");
			}
			m_binding.send("plugin.loadPreset", std::move(parameters), whenRefused());
		}
		else if (item->IsClassSet("insert-preset-save") || item->IsClassSet("insert-preset-default"))
		{
			openPresetDialog(m_presetSlot, 0, item->IsClassSet("insert-preset-default"));
		}
		else if (item->IsClassSet("insert-preset-remove"))
		{
			m_binding.send("plugin.removePreset",
				{{"slot", m_presetSlot}, {"name", item->GetAttribute<Rml::String>("preset-name", "")}}, whenRefused());
		}
	}

	void InsertRack::setStripPresets(Rml::Element& header, uint64_t channel)
	{
		setAttribute(header, "contextmenu", m_chainMenuId);
		setAttribute(header, "strip-channel", std::to_string(channel));
	}

	void InsertRack::setEqPresets(Rml::Element& header, uint64_t channel)
	{
		setAttribute(header, "contextmenu", m_chainMenuId);
		setAttribute(header, "eq-channel", std::to_string(channel));
	}

	// What the chain menu and its dialog say and send for each kind of presets.
	struct InsertRack::PresetTexts
	{
		const char* saveItem;
		const char* loadItem;
		const char* deleteItem;
		const char* dialogTitle;
		const char* dialogHelp;
		const char* list; // commands
		const char* save;
		const char* load;
		const char* remove;
	};

	const InsertRack::PresetTexts& InsertRack::textsOf(Presets kind)
	{
		static constexpr std::array<PresetTexts, 3> texts = {{
			{"inserts.chainSaveItem", "inserts.chainLoadItem", "inserts.chainDeleteItem", "inserts.chainSaveTitle",
				"help.dialog.insertFxChainPreset", "channel.fxChainPresets", "channel.saveFxChainPreset",
				"channel.loadFxChainPreset", "channel.removeFxChainPreset"},
			{"channelStrip.savePresetItem", "channelStrip.loadPresetItem", "channelStrip.deletePresetItem",
				"channelStrip.savePresetTitle", "help.dialog.stripPreset", "channel.stripPresets",
				"channel.saveStripPreset", "channel.loadStripPreset", "channel.removeStripPreset"},
			{"eqPresets.saveItem", "eqPresets.loadItem", "eqPresets.deleteItem", "eqPresets.saveTitle",
				"help.dialog.eqPreset", "channel.eqPresets", "channel.saveEqPreset", "channel.loadEqPreset",
				"channel.removeEqPreset"},
		}};
		return texts.at(static_cast<size_t>(kind));
	}

	void InsertRack::openChainMenu(uint64_t channel, Presets kind)
	{
		m_chainChannel = channel;
		if (kind != m_chainKind)
			m_chainPresets = Json::array();
		m_chainKind = kind;
		fillChainMenu();
		m_binding.send(textsOf(kind).list, Json::object(),
			[this, kind, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || kind != m_chainKind)
					return;
				m_chainPresets = result.value.value("presets", Json::array());
				fillChainMenu();
			});
	}

	void InsertRack::setSections(uint64_t channel, Json sections)
	{
		const bool bus = findIn(m_project, "busses", channel) != nullptr;
		sections[bus ? "bus" : "channel"] = channel;
		m_binding.send(bus ? "bus.set" : "channel.set", std::move(sections), whenRefused());
	}

	void InsertRack::invertEqualizer(uint64_t channel)
	{
		const Json* json = projectChannel(channel);
		if (json == nullptr || !json->contains("eq"))
			return;
		Json bands = Json::array();
		for (const Json& band : json->at("eq").at("bands"))
			bands.push_back({{"band", band.at("band")}, {"gain", -band.at("gain").get<double>()}});
		setSections(channel, {{"eq", {{"bands", std::move(bands)}}}});
	}

	void InsertRack::fillChainMenu()
	{
		if (m_chainMenu == nullptr)
			return;
		const auto text = [this](const char* id) { return Rml::StringUtilities::EncodeRml(m_strings.text(id)); };
		std::string loads;
		std::string removes;
		for (const Json& preset : m_chainPresets)
		{
			const std::string name = Rml::StringUtilities::EncodeRml(preset.value("name", std::string()));
			std::string label = R"(" preset-name=")";
			label += name;
			label += R"("><span data-i18n-user="">)";
			label += name;
			label += "</span></menuitem>";
			loads += R"(<menuitem class="insert-chain-load)";
			loads += label;
			removes += R"(<menuitem class="insert-chain-remove)";
			removes += label;
		}
		const std::string disabled = m_chainPresets.empty() ? R"( disabled="")" : "";
		const PresetTexts& texts = textsOf(m_chainKind);
		const std::string save = text(texts.saveItem);
		const std::string load = text(texts.loadItem);
		const std::string remove = text(texts.deleteItem);
		const Json* channel = projectChannel(m_chainChannel);
		std::string more;
		if (m_chainKind == Presets::Strip)
			more = R"(</menuitem><menuitem class="strip-sidechain-routing">)" + text("sideChain.routing");
		if (m_chainKind == Presets::Eq)
			more = R"(</menuitem><menuitem class="eq-invert">)" + text("eqPresets.invert");
		// Move Channel Strip to Pre/Post-Inserts Position (p. 503), for a strip with inserts.
		else if (channel != nullptr && channel->contains("slots") && channel->contains("strip"))
			more += R"(</menuitem><menuitem class="strip-position">)" +
				text(channel->at("strip").value("preInserts", false) ? "channelStrip.moveAfterInserts"
																	 : "channelStrip.moveBeforeInserts");
		m_chainMenu->SetInnerRML(R"(<menuitem class="insert-chain-save">)" + save + more +
			R"(</menuitem><menuitem class="insert-chain-loads" submenu="load")" + disabled + ">" + load + "<menu>" +
			loads + R"(</menu></menuitem><menuitem class="insert-chain-removes" submenu="delete")" + disabled + ">" +
			remove + "<menu>" + removes + "</menu></menuitem>");
	}

	void InsertRack::chainMenuClick(Rml::Element& target)
	{
		const Rml::Element* item = chosenItem(target, m_chainMenu.get());
		if (item == nullptr || m_chainChannel == 0)
			return;
		const auto name = item->GetAttribute<Rml::String>("preset-name", "");
		if (item->IsClassSet("insert-chain-save"))
			openPresetDialog(0, m_chainChannel);
		else if (item->IsClassSet("strip-sidechain-routing"))
			openSideChainRouting(m_chainChannel, true);
		else if (item->IsClassSet("insert-chain-load"))
			m_binding.send(textsOf(m_chainKind).load, {{"channel", m_chainChannel}, {"name", name}}, whenRefused());
		else if (item->IsClassSet("insert-chain-remove"))
			m_binding.send(textsOf(m_chainKind).remove, {{"name", name}}, whenRefused());
		else if (item->IsClassSet("eq-invert"))
			invertEqualizer(m_chainChannel);
		else if (item->IsClassSet("strip-position"))
			if (const Json* channel = projectChannel(m_chainChannel); channel != nullptr && channel->contains("strip"))
				setSections(
					m_chainChannel, {{"strip", {{"preInserts", !channel->at("strip").value("preInserts", false)}}}});
	}

	const Json* InsertRack::slotOf(const Rml::Element& element) const
	{
		const Rml::Element* box = element.Closest(".insert");
		if (box == nullptr)
			return nullptr;
		const uint64_t channelId = std::strtoull(box->GetAttribute<Rml::String>("channel", "").c_str(), nullptr, 10);
		const Json* channel = projectChannel(channelId);
		return channel != nullptr ? slotAt(*channel, box->GetAttribute<int>("slot", -1)) : nullptr;
	}

	Rml::ElementDocument* InsertRack::loadDialog(const char* file, const char* title)
	{
		if (!m_root || m_root->GetContext() == nullptr)
			return nullptr;
		const Rml::ElementDocument* owner = m_root->GetOwnerDocument();
		if (owner == nullptr)
			return nullptr;
		const std::string path =
			std::filesystem::u8path(owner->GetSourceURL()).replace_filename(file).generic_u8string();
		Rml::ElementDocument* dialog = m_root->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
		{
			logging::warning("The insert rack can't open the dialog {}", path);
			return nullptr;
		}
		if (title != nullptr)
		{
			const Rml::String text = m_strings.text(title);
			dialog->SetTitle(text);
			if (Rml::Element* bar = dialog->QuerySelector(".dialog-titlebar"))
			{
				bar->SetAttribute("data-i18n", title);
				bar->SetInnerRML(Rml::StringUtilities::EncodeRml(text));
			}
		}
		return dialog;
	}

	void InsertRack::openSideChainRouting(uint64_t slot, bool strip)
	{
		if (auto* open = dynamic_cast<Rml::ElementDocument*>(m_sideChainPanel.get());
			open != nullptr && open->GetParentNode() != nullptr)
		{
			open->PullToFront();
			return;
		}
		Rml::ElementDocument* dialog = loadDialog("sidechain-routing.rml", "sideChain.title");
		if (dialog == nullptr)
			return;
		m_sideChainPanel = dialog->GetObserverPtr();
		dialog->SetAttribute("slot", std::to_string(slot));
		dialog->SetAttribute("instrument", "false");
		dialog->SetAttribute("strip", strip ? "true" : "false");
		dialog->Show(Rml::ModalFlag::Modal);
	}

	void InsertRack::openPresetBrowser(uint64_t slot)
	{
		if (m_presetBrowser)
			return;
		Rml::ElementDocument* browser = loadDialog("instrument-presets.rml", "inserts.presetBrowserTitle");
		if (browser == nullptr)
			return;
		m_presetBrowser = browser->GetObserverPtr();
		browser->SetAttribute("slot", std::to_string(slot));
		browser->Show(Rml::ModalFlag::Modal);
	}

	void InsertRack::openPresetDialog(uint64_t slot, uint64_t chainChannel, bool asDefault)
	{
		if (m_presetDialog)
			return;
		const char* title = asDefault ? "inserts.presetDefaultTitle" : nullptr;
		if (chainChannel != 0)
			title = textsOf(m_chainKind).dialogTitle;
		Rml::ElementDocument* dialog = loadDialog("insert-preset.rml", title);
		if (dialog == nullptr)
			return;
		const char* help = nullptr;
		if (chainChannel != 0)
			help = textsOf(m_chainKind).dialogHelp;
		else if (asDefault)
			help = "help.dialog.insertDefaultPreset";
		if (help != nullptr)
		{
			const std::string prefix(help);
			dialog->SetAttribute("help", m_strings.text(prefix));
			if (Rml::Element* ok = dialog->GetElementById("insert-preset-ok"))
				ok->SetAttribute("help", m_strings.text(prefix + ".ok"));
		}
		m_presetDialogSlot = slot;
		m_presetDialogDefault = asDefault;
		m_chainDialogChannel = chainChannel;
		m_chainDialogKind = m_chainKind;
		m_presetDialog = dialog->GetObserverPtr();
		dialog->AddEventListener(g_dialogCloseEvent, this);
		if (auto* field = dynamic_cast<Rml::ElementFormControlInput*>(dialog->GetElementById("insert-preset-name")))
		{
			if (asDefault)
			{
				field->SetValue("Default"); // a file's name, so not translated
				if (Rml::Element* ok = dialog->GetElementById("insert-preset-ok"))
					ok->RemoveAttribute("disabled");
			}
			field->Focus();
			field->Select();
		}
		dialog->Show(Rml::ModalFlag::Modal);
	}

	void InsertRack::closedPresetDialog(Rml::Event& event)
	{
		if (event.GetType() != g_dialogCloseEvent)
			return;
		Rml::Element* dialog = m_presetDialog.get();
		if (dialog == nullptr)
			return;
		dialog->RemoveEventListener(g_dialogCloseEvent, this);
		m_presetDialog.reset();
		const uint64_t slot = m_presetDialogSlot;
		const uint64_t channel = m_chainDialogChannel;
		m_presetDialogSlot = 0;
		m_chainDialogChannel = 0;
		const auto* field = dynamic_cast<Rml::ElementFormControl*>(dialog->GetElementById("insert-preset-name"));
		if (event.GetParameter<Rml::String>("result", "") != "ok" || field == nullptr)
			return;
		const Rml::String name = field->GetValue();
		if (name.empty())
			return;
		if (channel != 0)
			m_binding.send(textsOf(m_chainDialogKind).save, {{"channel", channel}, {"name", name}}, whenRefused());
		else if (slot != 0)
			m_binding.send("plugin.savePreset", {{"slot", slot}, {"name", name}, {"default", m_presetDialogDefault}},
				whenRefused());
	}

	void InsertRack::setMenuLabels(bool select, bool remove, bool lastPre)
	{
		if (m_insertMenu == nullptr)
			return;
		const auto enable = [this](const char* selector, bool on)
		{
			if (Rml::Element* item = m_insertMenu->QuerySelector(selector))
			{
				if (on)
					item->RemoveAttribute("disabled");
				else
					item->SetAttribute("disabled", "");
			}
		};
		enable(".insert-menu-select", select);
		enable(".insert-menu-last-pre", lastPre);
		enable(".insert-menu-remove", remove);
		enable(".insert-menu-remote-editor", remove); // a loaded slot, as Remove has
		const bool has = !m_menuParameter.is_null();
		const std::string argument = has && !m_menuName.empty() ? "\"" + m_menuName + "\"" : std::string();
		const auto label = [&](const char* selector, const char* id)
		{
			if (Rml::Element* item = m_insertMenu->QuerySelector(selector))
			{
				if (Rml::Element* text = item->QuerySelector(".qc-label"))
					text->SetInnerRML(has ? localizedRml(m_strings, id, {{"name", argument}}) : std::string());
				if (has)
					item->RemoveAttribute("disabled");
				else
					item->SetAttribute("disabled", "");
			}
		};
		// Copy and Paste <plug-in name> Setting (p. 570), only on a loaded slot.
		const Json* channel = remove ? projectChannel(m_menuChannel) : nullptr;
		const Json* slot = channel != nullptr ? slotAt(*channel, m_menuSlot) : nullptr;
		// What a click on the slot of GNUbase's own effects opens anyway.
		if (Rml::Element* item = m_insertMenu->QuerySelector(".insert-menu-generic-editor"))
			setClass(*item, "hidden", slot == nullptr || panelOnly(slot->at("plugin").get<std::string>()));
		const std::pair<const char*, const char*> settings[] = {
			{".insert-menu-copy", "inserts.copySettings"}, {".insert-menu-paste", "inserts.pasteSettings"}};
		for (const auto& [selector, id] : settings)
			if (Rml::Element* item = m_insertMenu->QuerySelector(selector))
			{
				setClass(*item, "hidden", slot == nullptr);
				if (Rml::Element* text = item->QuerySelector(".qc-label"); text != nullptr && slot != nullptr)
					text->SetInnerRML(localizedRml(m_strings, id, {{"name", slot->at("name").get<std::string>()}}));
			}
		label(".insert-menu-add-qc", "inserts.addQuickControl");
		label(".insert-menu-qc-slot", "inserts.addQuickControlSlot");
		if (m_modulatorMenu != nullptr)
		{
			const Json* track = findIn(m_project, "tracks", m_menuTrack);
			m_modulatorMenu->show(track != nullptr ? m_menuTrack : 0,
				track != nullptr ? track->at("name").get<std::string>() : std::string(), m_menuParameter);
		}
	}

	void InsertRack::setParameterMenu(uint64_t track, const Json& target, const std::string& name)
	{
		m_menuTrack = track;
		m_menuParameter = target;
		m_menuName = name;
		setMenuLabels(false, false, false);
	}

	void InsertRack::assignQuickControl(int slot)
	{
		if (m_menuParameter.is_null() || m_menuTrack == 0)
			return;
		const uint64_t track = m_menuTrack;
		const Json target = m_menuParameter;
		if (slot >= 0)
		{
			if (slot < static_cast<int>(engine::g_maxQuickControls))
				m_binding.send(
					"quickControl.assign", {{"track", track}, {"slot", slot}, {"target", target}}, whenRefused());
			return;
		}
		m_binding.send("quickControl.list", {{"track", track}},
			[this, alive = std::weak_ptr<bool>(m_alive), track, target](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				const Json& slots = result.value.at("quickControls");
				for (size_t each = 0; each < slots.size() && each < engine::g_maxQuickControls; ++each)
					if (slots.at(each).value("target", Json()).is_null())
					{
						m_binding.send("quickControl.assign",
							{{"track", track}, {"slot", static_cast<int>(each)}, {"target", target}}, whenRefused());
						return;
					}
			});
	}

	void InsertRack::insertMenuClick(Rml::Element& target)
	{
		if (target.IsClassSet("insert-menu-remote-editor") || target.Closest(".insert-menu-remote-editor") != nullptr)
		{
			// Remote Control Editor (reference manual p. 1083): the window edits the plug-in's layouts.
			const Json* channel = projectChannel(m_menuChannel);
			const Json* slot = channel != nullptr ? slotAt(*channel, m_menuSlot) : nullptr;
			if (slot != nullptr && m_openRemoteControlEditor)
				m_openRemoteControlEditor(slot->at("id").get<uint64_t>());
			return;
		}
		if (target.IsClassSet("insert-menu-generic-editor"))
		{
			const Json* channel = projectChannel(m_menuChannel);
			if (const Json* slot = channel != nullptr ? slotAt(*channel, m_menuSlot) : nullptr; slot != nullptr)
			{
				const uint64_t id = slot->at("id").get<uint64_t>();
				m_openEditors.erase(id);
				// Also one that opened before this rack was there. Without an open editor it does nothing.
				m_binding.send("plugin.closeEditor", {{"slot", id}}, whenRefused());
				openPanel(id);
				requestSideChainRouting(*slot);
			}
			return;
		}
		if (target.IsClassSet("insert-menu-add-qc") || target.Closest(".insert-menu-add-qc") != nullptr)
		{
			assignQuickControl(-1);
			return;
		}
		if (const Rml::Element* slotItem =
				target.HasAttribute("qc-insert-slot") ? &target : target.Closest("[qc-insert-slot]");
			slotItem != nullptr)
		{
			if (!slotItem->HasAttribute("disabled"))
				assignQuickControl(slotItem->GetAttribute<int>("qc-insert-slot", -1));
			return;
		}
		if (m_insertMenu == nullptr)
			return;
		const bool copy = target.IsClassSet("insert-menu-copy");
		if (copy || target.IsClassSet("insert-menu-paste"))
		{
			const Json* channel = projectChannel(m_menuChannel);
			if (const Json* slot = channel != nullptr ? slotAt(*channel, m_menuSlot) : nullptr; slot != nullptr)
				m_binding.send(
					copy ? "plugin.copySettings" : "plugin.pasteSettings", {{"slot", slot->at("id")}}, whenRefused());
			return;
		}
		if (target.IsClassSet("insert-menu-last-pre") || target.Closest(".insert-menu-last-pre") != nullptr)
		{
			const Json* channel = projectChannel(m_menuChannel);
			if (channel == nullptr || m_menuSlot < 0)
				return;
			const auto to = static_cast<int>(engine::g_maxSlots) < m_menuSlot + 1 ? static_cast<int>(engine::g_maxSlots)
																				  : m_menuSlot + 1;
			const int current =
				static_cast<int>(channel->value("preFaderSlots", static_cast<int64_t>(engine::g_maxSlots)));
			if (to == current)
				return;
			setPreFaderSlots(m_menuChannel, to);
			return;
		}
		if (target.IsClassSet("insert-menu-select"))
		{
			if (m_menuSlot < 0 || m_menuChannel == 0)
				return;
			const std::string selector = "[section=inserts] .insert[channel=" + std::to_string(m_menuChannel) +
				"][slot=" + std::to_string(m_menuSlot) + "] .insert-name";
			Rml::ElementDocument* document = m_insertMenu->GetOwnerDocument();
			if (Rml::Element* name = document != nullptr ? document->QuerySelector(selector) : nullptr)
				openEffectMenu(*name, m_menuChannel, m_menuSlot);
			return;
		}
		if (!target.IsClassSet("insert-menu-remove"))
			return;
		const Json* channel = projectChannel(m_menuChannel);
		if (channel == nullptr || m_menuSlot < 0)
			return;
		const Json& slotIds = channel->value("slots", Json::array());
		if (static_cast<size_t>(m_menuSlot) >= slotIds.size())
			return;
		m_binding.send("plugin.remove", {{"slot", slotIds.at(static_cast<size_t>(m_menuSlot))}}, whenRefused());
	}

	void InsertRack::ProcessEvent(Rml::Event& event)
	{
		if (event.GetPhase() == Rml::EventPhase::Capture)
			return;
		if (event.GetType() == g_dialogCloseEvent)
		{
			closedPresetDialog(event);
			return;
		}
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		switch (event.GetId())
		{
		case Rml::EventId::Mousedown:
		{
			m_dragSlot = 0; // of a drag whose element went before it ended
			if (event.GetParameter<int>("button", 0) != 1 || m_insertMenu == nullptr)
				break;
			if (const Rml::Element* header =
					target->HasAttribute("contextmenu") ? target : target->Closest("[contextmenu]");
				header != nullptr)
			{
				const char* attribute = nullptr;
				Presets kind = Presets::FxChain;
				for (const auto& [name, presets] : {std::pair{"inserts-channel", Presets::FxChain},
						 {"strip-channel", Presets::Strip}, {"eq-channel", Presets::Eq}})
					if (header->HasAttribute(name))
					{
						attribute = name;
						kind = presets;
					}
				if (attribute != nullptr)
				{
					const auto channel = header->GetAttribute<Rml::String>(attribute, "");
					openChainMenu(std::strtoull(channel.c_str(), nullptr, 10), kind);
					break;
				}
			}
			const Rml::Element* box = target->IsClassSet("insert") ? target : target->Closest(".insert");
			if (box == nullptr)
				break;
			const auto channelText = box->GetAttribute<Rml::String>("channel", "");
			if (channelText.empty())
				break;
			m_menuChannel = std::strtoull(channelText.c_str(), nullptr, 10);
			m_menuSlot = box->GetAttribute<int>("slot", -1);
			m_menuParameter = Json();
			m_menuName.clear();
			m_menuTrack = trackOfChannel(m_menuChannel);
			const Json* channel = projectChannel(m_menuChannel);
			const Json* slot = channel != nullptr ? slotAt(*channel, m_menuSlot) : nullptr;
			const bool loaded = slot != nullptr;
			if (loaded)
			{
				const Rml::Element* control = target->HasAttribute("control") ? target : target->Closest("[control]");
				const std::vector<std::string> path = control != nullptr
					? controlPath(control->GetAttribute<Rml::String>("control", ""))
					: std::vector<std::string>();
				// A bus has no track, whose quick controls the items assign.
				if (m_menuTrack != 0 && path.size() == 4 && path[0] == "inserts" && path[2] == "parameter")
				{
					const auto id = static_cast<uint32_t>(std::strtoul(path[3].c_str(), nullptr, 10));
					const Json* builtin = builtinEffect(m_processors, slot->at("plugin").get<std::string>());
					for (const Json* parameter : parametersOf(m_menuChannel, slot->at("id").get<uint64_t>(), builtin))
					{
						const uint32_t parameterId = builtin != nullptr
							? parameter->at("id").get<uint32_t>()
							: parameter->at("target").at("parameter").get<uint32_t>();
						if (parameterId == id)
						{
							m_menuName = parameter->at("name").get<std::string>();
							m_menuParameter = {{"type", "plugin"}, {"slot", slot->at("id")}, {"parameter", id}};
							break;
						}
					}
				}
			}
			const int preFaderSlots = channel != nullptr
				? static_cast<int>(channel->value("preFaderSlots", static_cast<int64_t>(engine::g_maxSlots)))
				: static_cast<int>(engine::g_maxSlots);
			const bool lastPre =
				loaded && m_menuSlot >= 0 && m_menuSlot < preFaderSlots && m_menuSlot + 1 != preFaderSlots;
			setMenuLabels(true, loaded, lastPre);
			break;
		}
		case Rml::EventId::Click:
			m_altClick = event.GetParameter("alt_key", 0) != 0; // the switch changes after this
			if (m_presetMenu && inside(target, m_presetMenu.get()))
			{
				presetMenuClick(*target);
				break;
			}
			if (m_effectMenu && inside(target, m_effectMenu.get()))
			{
				effectMenuClick(event);
				break;
			}
			if (m_insertMenu && inside(target, m_insertMenu.get()))
			{
				Rml::Element* item = target->GetTagName() == "menuitem" ? target : target->Closest("menuitem");
				if (item == nullptr)
					item = target;
				if (!item->HasAttribute("disabled"))
					insertMenuClick(*item);
				break;
			}
			if (m_chainMenu && inside(target, m_chainMenu.get()))
			{
				chainMenuClick(*target);
				break;
			}
			if (const Rml::Element* button = target->IsClassSet("insert-ab") || target->IsClassSet("insert-ab-apply") ||
						target->IsClassSet("insert-step")
					? target
					: target->Closest(".insert-ab, .insert-ab-apply, .insert-step");
				button != nullptr)
			{
				const Json* slot = slotOf(*button);
				if (slot == nullptr)
					break;
				if (button->IsClassSet("insert-step"))
					m_binding.send("plugin.stepPreset",
						{{"slot", slot->at("id")}, {"direction", button->GetAttribute<int>("step", 1)}}, whenRefused());
				else
					m_binding.send(button->IsClassSet("insert-ab") ? "plugin.compare" : "plugin.applyCompare",
						{{"slot", slot->at("id")}}, whenRefused());
				break;
			}
			if (const Rml::Element* button = target->IsClassSet("insert-sidechain-routing")
					? target
					: target->Closest(".insert-sidechain-routing");
				button != nullptr)
			{
				if (const Json* slot = slotOf(*button); slot != nullptr)
					openSideChainRouting(slot->at("id").get<uint64_t>());
				break;
			}
			if (const Rml::Element* button =
					target->IsClassSet("insert-measure") ? target : target->Closest(".insert-measure");
				button != nullptr)
			{
				if (const Json* slot = slotOf(*button); slot != nullptr && !button->HasAttribute("disabled"))
					if (const auto name = engine::externalEffectName(slot->at("plugin").get<std::string>()))
						measureDelay(*name);
				break;
			}
			if (const Rml::Element* field =
					target->IsClassSet("insert-preset-field") ? target : target->Closest(".insert-preset-field");
				field != nullptr)
			{
				if (const Json* slot = slotOf(*field); slot != nullptr)
					openPresetBrowser(slot->at("id").get<uint64_t>());
				break;
			}
			if (Rml::Element* presetButton =
					target->IsClassSet("insert-presets") ? target : target->Closest(".insert-presets");
				presetButton != nullptr)
			{
				if (const Json* slot = slotOf(*presetButton); slot != nullptr)
					openPresetMenu(
						*presetButton, slot->at("id").get<uint64_t>(), slot->at("plugin").get<std::string>());
				break;
			}
			{
				Rml::Element* nameButton = target->IsClassSet("insert-name") || target->IsClassSet("insert-edit")
					? target
					: target->Closest(".insert-name, .insert-edit");
				// The release of a drag that ends on the slot it started from is no click.
				if (nameButton == nullptr || m_dragSlot != 0)
					break;
				Rml::Element* box = nameButton->IsClassSet("insert") ? nameButton : nameButton->Closest(".insert");
				if (box == nullptr)
					break;
				const auto channelText = box->GetAttribute<Rml::String>("channel", "");
				const uint64_t channelId = std::strtoull(channelText.c_str(), nullptr, 10);
				const Json* channel = projectChannel(channelId);
				if (channel == nullptr)
					break;
				const int slotIndex = box->GetAttribute<int>("slot", -1);
				const Json* slot = slotAt(*channel, slotIndex);
				if (slot == nullptr)
				{
					if (nameButton->IsClassSet("insert-name") && m_effectMenu.get() != nullptr)
						openEffectMenu(*nameButton, channelId, slotIndex);
				}
				else
				{
					const uint64_t id = slot->at("id").get<uint64_t>();
					if (!panelOnly(slot->at("plugin").get<std::string>()))
					{
						// Both open the plugin's own editor (reference manual p. 563). The edit button closes it again,
						// and the name closes the control panel that shows instead.
						if (nameButton->IsClassSet("insert-edit"))
						{
							toggleEditor(id);
							break;
						}
						if (m_openPanels.count(id) == 0)
						{
							openEditor(id, false);
							break;
						}
					}
					togglePanel(id);
					setClass(*box, "open", m_openPanels.count(id) != 0);
					if (Rml::Element* panel = box->QuerySelector(".insert-panel"))
						showModulation(*panel, channelId, id);
					if (m_openPanels.count(id) != 0)
						requestSideChainRouting(*slot);
				}
				break;
			}
		case Rml::EventId::Change:
			if (m_effectMenu && inside(target, m_effectMenu.get()))
			{
				if (target->IsClassSet("insert-search"))
				{
					filterCollectionMenu(*m_effectMenu.get(), "effect", target->GetAttribute<Rml::String>("value", ""));
				}
				break;
			}
			if (!m_showing &&
				(target->IsClassSet("insert-sidechain-enabled") ||
					target->Closest(".insert-sidechain-enabled") != nullptr))
			{
				const Rml::Element* button = target->IsClassSet("insert-sidechain-enabled")
					? target
					: target->Closest(".insert-sidechain-enabled");
				if (const Json* slot = slotOf(*button); slot != nullptr)
					m_binding.send("plugin.set",
						{{"slot", slot->at("id")}, {"sideChainEnabled", event.GetParameter<bool>("value", false)}},
						whenRefused());
				break;
			}
			if (!m_showing && target->HasAttribute("control") &&
				target->GetAttribute<Rml::String>("control", "").rfind("inserts-", 0) == 0)
				changeInsert(*target, event);
			break;
		case Rml::EventId::Dragstart:
		case Rml::EventId::Drag:
		case Rml::EventId::Dragend:
			dragInsert(*target, event);
			dragDivider(*target, event);
			dragModule(*target, event);
			break;
		default:
			break;
		}
	}

	void InsertRack::openPanel(uint64_t slot)
	{
		if (m_openPanels.count(slot) == 0)
			togglePanel(slot);
		showAgain();
	}

	void InsertRack::openInserted(uint64_t slot, const std::string& plugin)
	{
		if (!panelOnly(plugin))
		{
			toggleEditor(slot);
			return;
		}
		m_openPanels.insert(slot);
	}

	void InsertRack::togglePanel(uint64_t slot)
	{
		if (m_openPanels.erase(slot) == 0)
			m_openPanels.insert(slot);
		wantPresetName(slot);
	}

	void InsertRack::toggleEditor(uint64_t slot)
	{
		if (m_openEditors.erase(slot) != 0)
			m_binding.send("plugin.closeEditor", {{"slot", slot}}, whenRefused());
		else
			openEditor(slot, true);
	}

	void InsertRack::openEditor(uint64_t slot, bool toggles)
	{
		m_binding.send("plugin.openEditor", {{"slot", slot}},
			[this, slot, toggles, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				// The job may have ended before this came: job.get tells.
				const Json id = result.value.at("job").at("id");
				m_editorJobs[id.get<uint64_t>()] = {slot, toggles};
				m_binding.send("job.get", {{"job", id}},
					[this, alive](const engine::Result& state)
					{
						if (!alive.expired() && state.ok() && state.value.at("job").at("state") != "running")
							editorJobEnded(state.value.at("job"));
					});
			});
	}

	void InsertRack::editorJobEnded(const Json& job)
	{
		const auto found = m_editorJobs.find(job.at("id").get<uint64_t>());
		if (found == m_editorJobs.end())
			return;
		const auto [slot, toggles] = found->second;
		m_editorJobs.erase(found);
		if (job.at("state") == "done")
		{
			// plugin.editorOpened comes before the job's end. Without it, the editor was open before this rack was
			// there, so a click on the edit button was to close it.
			if (toggles && m_openEditors.count(slot) == 0)
				m_binding.send("plugin.closeEditor", {{"slot", slot}}, whenRefused());
			// One that was open already may be hidden (Window > Hide Plug-in Windows).
			else if (const Json& editor = job.at("result"); editor.is_object() && !editor.value("shown", true))
				m_binding.send("plugin.setEditorShown", {{"slot", slot}, {"shown", true}}, whenRefused());
			return;
		}
		// The plugin has no editor, or it can't open: the control panel has its parameters.
		togglePanel(slot);
		showAgain();
	}

	void InsertRack::dragDivider(Rml::Element& target, const Rml::Event& event)
	{
		const Rml::Element* grip = nullptr;
		for (const Rml::Element* up = &target; up != nullptr; up = up->GetParentNode())
			if (up->IsClassSet("insert-divider"))
			{
				grip = up;
				break;
			}
		if (grip == nullptr)
			return;
		if (event.GetId() == Rml::EventId::Dragstart)
		{
			const auto channelText = grip->GetAttribute<Rml::String>("channel", "");
			if (channelText.empty())
				return;
			m_dragChannel = std::strtoull(channelText.c_str(), nullptr, 10);
			m_dragDivider = grip->GetAttribute<int>("gap", -1);
			Rml::Element* container = grip->GetParentNode();
			m_dragContainer = container != nullptr ? container->GetObserverPtr() : nullptr;
			return;
		}
		if (m_dragChannel == 0 || m_dragDivider < 0 || m_dragContainer == nullptr)
			return;
		Rml::Element* container = m_dragContainer.get();
		if (container == nullptr)
			return;
		Rml::ElementList rows;
		container->QuerySelectorAll(rows, ".insert[channel=" + std::to_string(m_dragChannel) + "]");
		if (rows.empty())
			return;
		const auto top = [](Rml::Element* row) { return row->GetAbsoluteOffset(Rml::BoxArea::Border).y; };
		const auto bottom = [&top](Rml::Element* row)
		{ return top(row) + row->GetBox().GetSize(Rml::BoxArea::Border).y; };
		const float mouse = event.GetParameter("mouse_y", 0.0F);
		int nearestGap = m_dragDivider;
		float nearest = std::numeric_limits<float>::max();
		for (size_t gap = 0; gap <= rows.size(); ++gap)
		{
			float y = 0.0F;
			if (gap == 0)
				y = top(rows[0]);
			else if (gap == rows.size())
				y = bottom(rows.back());
			else
				y = (bottom(rows[gap - 1]) + top(rows[gap])) / 2.0F;
			const float distance = std::abs(y - mouse);
			if (distance < nearest)
			{
				nearest = distance;
				nearestGap = static_cast<int>(gap);
			}
		}
		m_dragDivider = nearestGap;
		showDivider(*container, m_dragDivider);
		if (event.GetId() != Rml::EventId::Dragend)
			return;
		const int to = m_dragDivider;
		const uint64_t channelId = m_dragChannel;
		m_dragDivider = -1;
		m_dragChannel = 0;
		m_dragContainer = nullptr;
		const Json* channel = projectChannel(channelId);
		if (channel == nullptr)
			return;
		const int current = static_cast<int>(channel->value("preFaderSlots", static_cast<int64_t>(engine::g_maxSlots)));
		if (current != to)
			setPreFaderSlots(channelId, to);
	}

	void InsertRack::setPreFaderSlots(uint64_t channel, int count)
	{
		const bool bus = findIn(m_project, "busses", channel) != nullptr;
		m_binding.send(bus ? "bus.set" : "channel.set", {{bus ? "bus" : "channel", channel}, {"preFaderSlots", count}},
			whenRefused());
	}

	std::optional<InsertRack::Drop> InsertRack::dropAt(const Rml::Event& event) const
	{
		const Rml::Context* context = m_root ? m_root->GetContext() : nullptr;
		const Json* dragged = findIn(m_project, "slots", m_dragSlot);
		if (context == nullptr || dragged == nullptr)
			return std::nullopt;
		Rml::Element* over =
			context->GetElementAtPoint({event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)});
		// A row, or a gap between two, which counts as the row below it.
		while (over != nullptr && !over->IsClassSet("insert") && !over->IsClassSet("insert-divider"))
			over = over->GetParentNode();
		if (over == nullptr || !m_root->Contains(over))
			return std::nullopt;
		const int row = over->GetAttribute<int>(over->IsClassSet("insert") ? "slot" : "gap", 0);
		Drop drop;
		drop.channel = std::strtoull(over->GetAttribute<Rml::String>("channel", "").c_str(), nullptr, 10);
		drop.copy = event.GetParameter("alt_key", 0) != 0;
		drop.rack = over->GetParentNode();
		const Json* channel = projectChannel(drop.channel);
		if (channel == nullptr)
			return std::nullopt;
		const Json slots = channel->value("slots", Json::array());
		const int count = static_cast<int>(slots.size());
		if (dragged->at("channel") == drop.channel && !drop.copy)
		{
			// The index counts the slots without the moved one, which is where it ends up.
			const int from = static_cast<int>(
				std::distance(slots.begin(), std::find(slots.begin(), slots.end(), dragged->at("id"))));
			drop.index = std::min(row, count - 1);
			drop.gap = drop.index > from ? drop.index + 1 : drop.index;
			return drop.index != from ? std::optional(drop) : std::nullopt;
		}
		if (count >= static_cast<int>(engine::g_maxSlots))
			return std::nullopt;
		drop.index = drop.gap = std::min(row, count);
		return drop;
	}

	void InsertRack::showDrop(const std::optional<Drop>& drop)
	{
		Rml::Element* line = drop && drop->rack != nullptr
			? drop->rack->QuerySelector(".insert-divider[gap=" + std::to_string(drop->gap) + "]")
			: nullptr;
		Rml::ElementList shown;
		if (m_root)
			m_root->QuerySelectorAll(shown, ".insert-divider.drop");
		for (Rml::Element* each : shown)
			if (each != line)
				each->SetClass("drop", false);
		if (line != nullptr)
			setClass(*line, "drop", true);
	}

	void InsertRack::dragInsert(const Rml::Element& target, const Rml::Event& event)
	{
		if (event.GetId() == Rml::EventId::Dragstart)
		{
			const Json* slot = target.IsClassSet("insert-name") ? slotOf(target) : nullptr;
			m_dragSlot = slot != nullptr ? slot->at("id").get<uint64_t>() : 0;
			return;
		}
		if (m_dragSlot == 0)
			return;
		const std::optional<Drop> drop = dropAt(event);
		if (event.GetId() == Rml::EventId::Drag)
		{
			showDrop(drop);
			return;
		}
		showDrop(std::nullopt);
		const uint64_t slot = std::exchange(m_dragSlot, 0);
		if (drop)
			m_binding.send(drop->copy ? "plugin.copy" : "plugin.move",
				{{"slot", slot}, {"channel", drop->channel}, {"index", drop->index}}, whenRefused());
	}

	void InsertRack::dragModule(const Rml::Element& target, const Rml::Event& event)
	{
		if (event.GetId() == Rml::EventId::Dragstart)
		{
			Rml::Element* module = target.IsClassSet("strip-module-grip") ? target.GetParentNode() : nullptr;
			m_dragModule = module != nullptr ? module->GetObserverPtr() : nullptr;
			return;
		}
		const Rml::Element* dragged = m_dragModule.get();
		Rml::Element* parent = dragged != nullptr ? dragged->GetParentNode() : nullptr;
		if (parent == nullptr)
			return;
		// The module lands before the first one whose middle is below the mouse, or after the last.
		Rml::ElementList modules;
		parent->QuerySelectorAll(modules, ".strip-module");
		const float y = event.GetParameter("mouse_y", 0.0F);
		const auto before = std::find_if(modules.begin(), modules.end(), [y](Rml::Element* module)
			{ return y < module->GetAbsoluteOffset(Rml::BoxArea::Border).y + (module->GetOffsetHeight() / 2.0F); });
		const bool ended = event.GetId() == Rml::EventId::Dragend;
		for (auto module = modules.begin(); module != modules.end(); ++module)
		{
			setClass(**module, "drop-above", !ended && module == before);
			setClass(**module, "drop-below", !ended && before == modules.end() && module + 1 == before);
		}
		if (!ended)
			return;
		const auto nameOf = [](const Rml::Element& module) { return module.GetAttribute<Rml::String>("module", ""); };
		const std::string moved = nameOf(*dragged);
		const std::string next = before != modules.end() ? nameOf(**before) : std::string();
		m_dragModule.reset();
		Json order = Json::array();
		Json now = Json::array();
		for (const Rml::Element* module : modules)
		{
			const std::string name = nameOf(*module);
			now.push_back(name);
			if (name == next)
				order.push_back(moved);
			if (name != moved)
				order.push_back(name);
		}
		if (next == moved)
			return;
		if (next.empty())
			order.push_back(moved);
		const Rml::Element* header =
			parent->GetParentNode() != nullptr ? parent->GetParentNode()->QuerySelector("[strip-channel]") : nullptr;
		if (order != now && header != nullptr)
			setSections(std::strtoull(header->GetAttribute<Rml::String>("strip-channel", "").c_str(), nullptr, 10),
				{{"strip", {{"order", std::move(order)}}}});
	}
}
