// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/mixersnapshots.h"

#include "engine/document/document.h"
#include "ui/localization.h"
#include "ui/widgets.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>

#include <filesystem>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		// What the recall settings dialog's check boxes recall (p. 454), as mixer.recallSnapshot names it.
		constexpr const char* g_recalled[] = {"pre", "inserts", "eq", "strip", "sends", "pan", "volume"};

		std::string text(const Rml::Element& element, const char* name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		std::string encode(const std::string& value)
		{
			return Rml::StringUtilities::EncodeRml(value);
		}

		int number(const Rml::Element& element, const char* name)
		{
			const std::string value = text(element, name);
			return value.empty() ? 0 : std::stoi(value);
		}

		void setText(Rml::Element& element, const std::string& value)
		{
			const std::string rml = Rml::StringUtilities::EncodeRml(value);
			if (element.GetInnerRML() != rml)
				element.SetInnerRML(rml);
		}

		void setDisabled(Rml::Element& element, bool disabled)
		{
			if (disabled)
				element.SetAttribute("disabled", "");
			else
				element.RemoveAttribute("disabled");
		}

		bool focused(const Rml::Element& element)
		{
			Rml::Context* context = element.GetContext();
			return context != nullptr && context->GetFocusElement() == &element;
		}

		// The Snapshot Functions menu, into the document's body, so that no zone clips it.
		Rml::ObserverPtr<Rml::Element> addMenu(Rml::ElementDocument& document, Rml::EventListener& listener)
		{
			const Rml::ElementPtr holder = document.CreateElement("div");
			holder->SetInnerRML(R"(<menu id="mixer-snapshot-menu"></menu>)");
			Rml::Element* menu = document.AppendChild(holder->RemoveChild(holder->GetFirstChild()));
			menu->AddEventListener(Rml::EventId::Click, &listener);
			return menu->GetObserverPtr();
		}

		void removeMenu(Rml::ObserverPtr<Rml::Element>& observer, Rml::EventListener& listener)
		{
			if (Rml::Element* menu = observer.get())
			{
				menu->RemoveEventListener(Rml::EventId::Click, &listener);
				if (Rml::Element* parent = menu->GetParentNode())
					parent->RemoveChild(menu);
			}
			observer.reset();
		}

		// The number of the snapshot whose row the element is in, or 0.
		int rowOf(const Rml::Element* element, const Rml::Element* tab)
		{
			for (; element != nullptr && element != tab; element = element->GetParentNode())
				if (element->GetTagName() == "listitem")
					return number(*element, "value");
			return 0;
		}
	}

	MixerSnapshots::MixerSnapshots(EngineBinding& binding, const StringTable& strings, Rml::Element& toolbar,
		std::function<std::vector<uint64_t>()> selected, std::shared_ptr<Json> recall, RecallSnapshot recallSnapshot)
		: m_binding(binding), m_strings(strings), m_channels(std::move(selected)),
		  m_recall(recall ? std::move(recall) : std::make_shared<Json>(Json::object())),
		  m_recallSnapshot(std::move(recallSnapshot)), m_toolbar(toolbar.GetObserverPtr())
	{
		m_menu = addMenu(*toolbar.GetOwnerDocument(), *this);
		toolbar.AddEventListener(Rml::EventId::Click, this);
		m_subscriptions.push_back(m_binding.on("mixer.snapshots.changed",
			[this](const engine::Event& event)
			{
				m_snapshots = event.data.at("snapshots");
				show();
			}));
		m_subscriptions.push_back(m_binding.on("project.reset",
			[this](const engine::Event&)
			{
				finishRename(false);
				m_selected = 0;
				request();
			}));
		m_subscriptions.push_back(m_binding.on("mixer.snapshotRecalled",
			[this](const engine::Event& event)
			{
				// A message informs that the snapshot is recalled (pp. 452-453).
				notify(m_strings.text("snapshot.recalled", {{"name", event.data.at("name").get<std::string>()}}));
			}));
		request();
	}

	MixerSnapshots::~MixerSnapshots()
	{
		leaveNotes();
		if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_dialog.get()))
		{
			dialog->RemoveEventListener(g_dialogCloseEvent, this);
			closeDialog(*dialog, "cancel");
		}
		if (Rml::Element* toolbar = m_toolbar.get())
			toolbar->RemoveEventListener(Rml::EventId::Click, this);
		if (Rml::Element* tab = m_tab.get())
			for (const Rml::EventId id : {Rml::EventId::Click, Rml::EventId::Change, Rml::EventId::Dblclick,
					 Rml::EventId::Mousedown, Rml::EventId::Keydown, Rml::EventId::Blur})
				tab->RemoveEventListener(id, this, id == Rml::EventId::Blur || id == Rml::EventId::Keydown);
		removeMenu(m_menu, *this);
		removeMenu(m_tabMenu, *this);
		if (Rml::Element* message = m_message.get())
			if (Rml::Element* parent = message->GetParentNode())
				parent->RemoveChild(message);
		m_message.reset();
	}

	std::string MixerSnapshots::toolbarRml(const StringTable& strings)
	{
		return R"(<button id="mixer-save-snapshot" class="icon-only" title=")" +
			encode(strings.text("snapshot.saveTip")) +
			R"("><svg class="icon" src="../icons/general-save.svg"/></button>)" +
			R"(<button id="mixer-snapshot-functions" menu="mixer-snapshot-menu" title=")" +
			encode(strings.text("snapshot.functionsTip")) + R"(">)" + encode(strings.text("snapshot.functions")) +
			"</button>";
	}

	void MixerSnapshots::showTab(Rml::Element& element)
	{
		m_tab = element.GetObserverPtr();
		// The list's context menu: in a window of its own, the tab's document has a copy of the toolbar's.
		removeMenu(m_tabMenu, *this);
		if (Rml::ElementDocument* document = element.GetOwnerDocument();
			document != nullptr && (!m_toolbar || m_toolbar->GetOwnerDocument() != document))
			m_tabMenu = addMenu(*document, *this);
		element.SetInnerRML(R"(<div class="toolbar mixer-snapshots-toolbar">)"
							R"(<button id="mixer-snapshot-recall" disabled="">)" +
			encode(m_strings.text("snapshot.recallButton")) +
			R"(</button></div><listview class="mixer-snapshots" contextmenu="mixer-snapshot-menu"/>)"
			R"(<div class="mixer-snapshot-notes-label">)" +
			encode(m_strings.text("snapshot.notes")) +
			R"(</div><textarea class="mixer-snapshot-notes" data-i18n-user="" disabled=""></textarea>)");
		element.AddEventListener(Rml::EventId::Click, this);
		element.AddEventListener(Rml::EventId::Change, this);
		element.AddEventListener(Rml::EventId::Dblclick, this);
		element.AddEventListener(Rml::EventId::Mousedown, this);
		element.AddEventListener(Rml::EventId::Keydown, this, true); // before the field takes Escape
		element.AddEventListener(Rml::EventId::Blur, this, true);    // which doesn't bubble
		show();
	}

	void MixerSnapshots::request()
	{
		m_binding.send("mixer.snapshots", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
				{
					m_snapshots = result.value.at("snapshots");
					show();
				}
			});
	}

	void MixerSnapshots::show()
	{
		if (m_selected > static_cast<int>(m_snapshots.size()))
			m_selected = 0;
		const auto name = [this](int number) { return m_snapshots.at(number - 1).at("name").get<std::string>(); };
		// Save Mixer Snapshot: up to ten, then Update Selected Snapshot (p. 451).
		if (Rml::Element* save = m_toolbar ? m_toolbar->QuerySelector("#mixer-save-snapshot") : nullptr)
			setDisabled(*save, m_snapshots.size() >= engine::g_maxMixerSnapshots);
		std::string menuRml = m_selected != 0 ? R"(<menuitem snapshot-function="update">)" +
				localizedRml(m_strings, "snapshot.updateNamed", {{"name", name(m_selected)}}) + "</menuitem>"
											  : std::string(R"(<menuitem snapshot-function="update" disabled="">)") +
				encode(m_strings.text("snapshot.update")) + "</menuitem>";
		menuRml += "<menuseparator/>";
		for (int i = 1; i <= static_cast<int>(m_snapshots.size()); ++i)
			menuRml += R"(<menuitem snapshot-recall=")" + std::to_string(i) + R"(" data-i18n-user="">)" +
				encode(name(i)) + "</menuitem>";
		if (!m_snapshots.empty())
			menuRml += "<menuseparator/>";
		menuRml += R"(<menuitem snapshot-function="settings">)" +
			encode(m_strings.text("snapshot.recallSettingsItem")) + "</menuitem>";
		for (Rml::Element* menu : {m_menu.get(), m_tabMenu.get()})
			if (menu != nullptr)
				menu->SetInnerRML(menuRml);
		Rml::Element* tab = m_tab.get();
		if (tab == nullptr)
			return;
		if (Rml::Element* list = tab->QuerySelector(".mixer-snapshots"))
		{
			// Rows are made again only when there are more or fewer, so that a name being typed stays.
			if (list->GetNumChildren() != static_cast<int>(m_snapshots.size()))
			{
				finishRename(false);
				std::string rml;
				for (int i = 1; i <= static_cast<int>(m_snapshots.size()); ++i)
					rml += R"(<listitem value=")" + std::to_string(i) +
						R"("><span class="mixer-snapshot-name" data-i18n-user=""/>)"
						R"(<input type="text" class="mixer-snapshot-field"/></listitem>)";
				list->SetInnerRML(rml);
			}
			for (int i = 1; i <= static_cast<int>(m_snapshots.size()); ++i)
				setText(*list->GetChild(i - 1)->GetFirstChild(), name(i));
			if (m_selected != 0)
				list->SetAttribute("value", std::to_string(m_selected));
			else
				list->RemoveAttribute("value");
		}
		if (Rml::Element* button = tab->QuerySelector("#mixer-snapshot-recall"))
		{
			setText(*button,
				m_selected != 0 ? m_strings.text("snapshot.recallNumbered", {{"number", std::to_string(m_selected)}})
								: m_strings.text("snapshot.recallButton"));
			setDisabled(*button, m_selected == 0);
		}
		if (auto* notes = dynamic_cast<Rml::ElementFormControl*>(tab->QuerySelector(".mixer-snapshot-notes")))
		{
			setDisabled(*notes, m_selected == 0);
			if (!focused(*notes))
				notes->SetValue(
					m_selected != 0 ? m_snapshots.at(m_selected - 1).value("notes", std::string()) : std::string());
		}
	}

	void MixerSnapshots::select(int number)
	{
		m_selected = number;
		show();
	}

	Json MixerSnapshots::recallParameters(const Json& settings, int number, const std::vector<uint64_t>& selected)
	{
		Json parameters = {{"snapshot", number}};
		for (const char* what : g_recalled)
			parameters[what] = settings.value(what, true);
		if (settings.value("selectedOnly", false))
			parameters["channels"] = selected;
		return parameters;
	}

	void MixerSnapshots::recall(int number, const Rml::Element* from)
	{
		Json parameters = recallParameters(*m_recall, number, m_channels ? m_channels() : std::vector<uint64_t>());
		if (from == nullptr)
			from = m_toolbar.get();
		if (m_recallSnapshot && from != nullptr)
			m_recallSnapshot(*from, std::move(parameters));
		else
			m_binding.send("mixer.recallSnapshot", std::move(parameters));
	}

	void MixerSnapshots::openRecallSettings(const Rml::Element& from)
	{
		Rml::Context* context = from.GetContext();
		if (m_dialog || context == nullptr)
			return;
		const std::string path = std::filesystem::u8path(from.GetOwnerDocument()->GetSourceURL())
									 .replace_filename("mixer-snapshot-recall.rml")
									 .generic_u8string();
		Rml::ElementDocument* dialog = context->LoadDocument(path);
		if (dialog == nullptr)
			return;
		m_dialog = dialog->GetObserverPtr();
		Rml::ElementList boxes;
		dialog->QuerySelectorAll(boxes, "[recall]");
		for (Rml::Element* box : boxes)
		{
			const std::string what = text(*box, "recall");
			if (m_recall->value(what, what != "selectedOnly"))
				box->SetAttribute("checked", "");
			else
				box->RemoveAttribute("checked");
		}
		dialog->AddEventListener(g_dialogCloseEvent, this);
		dialog->Show(Rml::ModalFlag::Modal);
	}

	void MixerSnapshots::closeRecallSettings(const Rml::Event& event)
	{
		Rml::Element* dialog = m_dialog.get();
		dialog->RemoveEventListener(g_dialogCloseEvent, this);
		m_dialog.reset();
		if (event.GetParameter<Rml::String>("result", "") != "ok")
			return;
		Rml::ElementList boxes;
		dialog->QuerySelectorAll(boxes, "[recall]");
		Json value = Json::object();
		for (const Rml::Element* box : boxes)
			value[text(*box, "recall")] = box->HasAttribute("checked");
		*m_recall = value;
		// The recall settings are the user setting mixer.snapshotRecall (pp. 453-454), which every mixer shares, so
		// they last across projects and restarts.
		m_binding.send("settings.set", {{"key", "mixer.snapshotRecall"}, {"value", value}});
	}

	void MixerSnapshots::notify(const std::string& text)
	{
		const Rml::Element* toolbar = m_toolbar.get();
		Rml::Element* parent = toolbar != nullptr ? toolbar->GetParentNode() : nullptr;
		if (parent == nullptr)
			return;
		if (m_message == nullptr)
		{
			// The notification goes next to the toolbar, over the mixer's top right corner.
			const Rml::ElementPtr holder = parent->GetOwnerDocument()->CreateElement("div");
			holder->SetInnerRML(R"(<notification class="mixer-message tooltip" duration="3"></notification>)");
			m_message = parent->AppendChild(holder->RemoveChild(holder->GetFirstChild()))->GetObserverPtr();
		}
		if (Rml::Element* message = m_message.get())
			message->SetAttribute("text", text);
	}

	void MixerSnapshots::rename(int number)
	{
		finishRename(true);
		const Rml::Element* list = m_tab ? m_tab->QuerySelector(".mixer-snapshots") : nullptr;
		if (list == nullptr || number < 1 || number > list->GetNumChildren())
			return;
		Rml::Element* row = list->GetChild(number - 1);
		auto* field = dynamic_cast<Rml::ElementFormControlInput*>(row->QuerySelector(".mixer-snapshot-field"));
		if (field == nullptr)
			return;
		m_renaming = number;
		row->SetClass("renaming", true); // the field shows instead of the name
		field->SetValue(m_snapshots.at(number - 1).at("name").get<std::string>());
		field->Focus();
		field->Select(); // typing replaces the name
	}

	void MixerSnapshots::finishRename(bool keep)
	{
		const int number = std::exchange(m_renaming, 0);
		const Rml::Element* list = m_tab ? m_tab->QuerySelector(".mixer-snapshots") : nullptr;
		if (number == 0 || list == nullptr || number > list->GetNumChildren())
			return;
		Rml::Element* row = list->GetChild(number - 1);
		row->SetClass("renaming", false);
		const auto* field = dynamic_cast<Rml::ElementFormControl*>(row->QuerySelector(".mixer-snapshot-field"));
		if (keep && field != nullptr && number <= static_cast<int>(m_snapshots.size()) && !field->GetValue().empty() &&
			field->GetValue() != m_snapshots.at(number - 1).at("name"))
			m_binding.send("mixer.setSnapshot", {{"snapshot", number}, {"name", field->GetValue()}});
	}

	void MixerSnapshots::endRename(bool keep)
	{
		finishRename(keep);
		if (Rml::Element* list = m_tab ? m_tab->QuerySelector(".mixer-snapshots") : nullptr)
			list->Focus(); // the keys go on selecting snapshots
	}

	void MixerSnapshots::leaveNotes()
	{
		if (Rml::Element* notes = m_tab ? m_tab->QuerySelector(".mixer-snapshot-notes") : nullptr;
			notes != nullptr && focused(*notes))
			notes->Blur();
	}

	void MixerSnapshots::ProcessEvent(Rml::Event& event)
	{
		if (m_dialog && event.GetCurrentElement() == m_dialog.get())
		{
			if (event.GetType() == g_dialogCloseEvent)
				closeRecallSettings(event);
			return;
		}
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		if (event.GetId() == Rml::EventId::Click && target->GetTagName() != "button" &&
			target->GetTagName() != "menuitem")
			if (Rml::Element* button = target->Closest("button, menuitem"))
				target = button;
		switch (event.GetId())
		{
		case Rml::EventId::Click:
			if (Rml::Element* parent = target->GetParentNode();
				parent != nullptr && parent->GetId() == "mixer-save-snapshot")
				target = parent; // from its icon
			if (target->HasAttribute("disabled"))
				break;
			if (target->GetId() == "mixer-save-snapshot")
				// Save Mixer Snapshot (p. 451): the new snapshot is the selected one.
				m_binding.send("mixer.saveSnapshot", Json::object(),
					[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
					{
						if (!alive.expired() && result.ok())
							select(result.value.at("snapshot").get<int>());
					});
			else if (target->GetId() == "mixer-snapshot-recall")
				recall(m_selected, target);
			else if (target->HasAttribute("snapshot-recall"))
				recall(number(*target, "snapshot-recall"), target);
			else if (text(*target, "snapshot-function") == "update" && m_selected != 0)
				m_binding.send("mixer.updateSnapshot", {{"snapshot", m_selected}});
			else if (text(*target, "snapshot-function") == "settings")
				openRecallSettings(*target);
			break;
		case Rml::EventId::Change:
			if (target->GetTagName() == "listview")
			{
				const auto value = event.GetParameter<Rml::String>("value", "");
				select(value.empty() ? 0 : std::stoi(value));
			}
			else if (target->IsClassSet("mixer-snapshot-field") && event.GetParameter<bool>("linebreak", false))
			{
				endRename(true);
			}
			break;
		case Rml::EventId::Dblclick:
			if (const int row = rowOf(target, m_tab.get()); row != 0)
				rename(row);
			break;
		case Rml::EventId::Mousedown:
			// A right click selects the snapshot under it, for the context menu's Update Selected Snapshot (p. 451).
			if (const int row = rowOf(target, m_tab.get()); row != 0 && event.GetParameter<int>("button", 0) == 1)
				select(row);
			break;
		case Rml::EventId::Keydown:
			if (target->IsClassSet("mixer-snapshot-field") &&
				event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN) == Rml::Input::KI_ESCAPE)
			{
				endRename(false);
				event.StopPropagation();
			}
			break;
		case Rml::EventId::Blur:
			if (target->IsClassSet("mixer-snapshot-field") && m_renaming != 0)
				finishRename(true);
			else if (const auto* notes = dynamic_cast<Rml::ElementFormControl*>(target); notes != nullptr &&
				target->IsClassSet("mixer-snapshot-notes") && m_selected != 0 &&
				notes->GetValue() != m_snapshots.at(m_selected - 1).value("notes", std::string()))
				m_binding.send("mixer.setSnapshot", {{"snapshot", m_selected}, {"notes", notes->GetValue()}});
			break;
		default:
			break;
		}
	}
}
