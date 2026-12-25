// SPDX-License-Identifier: GPL-3.0-or-later
// The settings window (#1868, docs/features/settings-window.md): app::AppUi's part of it, next to
// resources/ui/settings.rml.
#include "app/appui.h"
#include "platform/log.h"
#include "ui/elementinfo.h"
#include "ui/textcase.h"
#include "ui/widgets.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/EventListener.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gnubase::app
{
	namespace
	{
		constexpr const char* g_windowName = "settings"; // in ui.layout

		// A category of the window: a dialog's document, shown beside the categories without its title and its OK and
		// Cancel. pages is the list in it that chooses one of its pages, whose rows' values are the ids of the pages
		// (.page, "page-" and the value), if it has one; found are the elements whose text the search looks at.
		struct Category
		{
			const char* id;
			const char* file;
			const char* pages;
			const char* found;
		};

		constexpr std::array<Category, 5> g_categories = {{
			{"preferences", "preferences.rml", "#preferences-pages",
				"#preferences-pages listitem, .label, .section, .modifiers td:nth-child(2)"},
			{"keyCommands", "key-commands.rml", "", "#keycommands-list listitem.command .name"},
			{"projectSetup", "project-setup.rml", "", ".label, .section"},
			{"audioConnections", "audio-connections.rml", "",
				"#connections-inputs, #connections-outputs, #connections-groups, #connections-cues, .bus-name, "
				".group-name"},
			{"studioSetup", "studio-setup.rml", "#studio-devices",
				"#studio-devices listitem, .label, .section, .ports td:nth-child(2)"},
		}};

		// Its position in g_categories, the first category's for a name there is no category of.
		size_t categoryIndex(const std::string& id)
		{
			for (size_t index = 0; index < g_categories.size(); ++index)
				if (id == g_categories.at(index).id)
					return index;
			return 0;
		}

		bool isTextField(const Rml::Element* element)
		{
			return element != nullptr &&
				(element->GetTagName() == "textarea" ||
					(element->GetTagName() == "input" && element->GetAttribute<Rml::String>("type", "text") == "text"));
		}

		// The text an element shows, or a text field's.
		std::string shownText(Rml::Element& element)
		{
			return isTextField(&element) ? element.GetAttribute<Rml::String>("value", "") : ui::ownText(element);
		}

		// The value of the row of the category's page list for the page that the element is on, empty if it is on none.
		std::string pageOf(const Rml::Element& element)
		{
			for (const Rml::Element* parent = &element; parent != nullptr; parent = parent->GetParentNode())
				if (parent->IsClassSet("page"))
					return parent->GetId().substr(std::string_view("page-").size());
			return {};
		}

		// Chooses a row of a list as the user does.
		void choose(Rml::Element& list, const std::string& value)
		{
			list.SetAttribute("value", value);
			Rml::Dictionary parameters;
			parameters["value"] = value;
			list.DispatchEvent(Rml::EventId::Change, parameters);
		}

		// What the window's entry in ui.layout has as its page: the category's id, and after a slash the value of the
		// row chosen in its page list, if it has one.
		std::string layoutPage(size_t category, Rml::Element& document)
		{
			const Category& shown = g_categories.at(category);
			const Rml::Element* list = *shown.pages != '\0' ? document.QuerySelector(shown.pages) : nullptr;
			return list != nullptr ? shown.id + ("/" + list->GetAttribute<Rml::String>("value", "")) : shown.id;
		}

		// Tells when what a category's document shows may have changed: a control was changed, clicked or left. Text
		// being typed waits for Return or for its field to lose the focus.
		class Changes final : public Rml::EventListener
		{
		public:
			Changes(Rml::ElementDocument& document, std::function<void(Rml::ObserverPtr<Rml::Element>)> changed,
				std::function<void()> left)
				: m_document(document.GetObserverPtr()), m_changed(std::move(changed)), m_left(std::move(left))
			{
				// In the capture phase, as a control may keep a key for itself, and the loss of the focus doesn't
				// bubble.
				for (const Rml::EventId id : g_events)
					document.AddEventListener(id, this, true);
				document.AddEventListener(ui::g_dialogLeaveEvent, this);
			}
			~Changes() override
			{
				Rml::Element* document = m_document.get();
				if (document == nullptr)
					return;
				for (const Rml::EventId id : g_events)
					document->RemoveEventListener(id, this, true);
				document->RemoveEventListener(ui::g_dialogLeaveEvent, this);
			}
			Changes(const Changes&) = delete;
			Changes& operator=(const Changes&) = delete;
			Changes(Changes&&) = delete;
			Changes& operator=(Changes&&) = delete;

			void ProcessEvent(Rml::Event& event) override
			{
				if (event.GetType() == ui::g_dialogLeaveEvent)
				{
					m_left();
					return;
				}
				const bool typing = isTextField(event.GetTargetElement());
				if (event == Rml::EventId::Change ? typing && !event.GetParameter("linebreak", false)
												  : typing != (event == Rml::EventId::Blur))
					return;
				m_changed(m_document);
			}

		private:
			static constexpr std::array<Rml::EventId, 4> g_events = {
				Rml::EventId::Change, Rml::EventId::Click, Rml::EventId::Keydown, Rml::EventId::Blur};

			Rml::ObserverPtr<Rml::Element> m_document;
			std::function<void(Rml::ObserverPtr<Rml::Element>)> m_changed;
			std::function<void()> m_left;
		};

		// Has the document send what its controls show: its own onapplychanges does.
		void applyChanges(Rml::Element& document)
		{
			document.DispatchEvent("applychanges", Rml::Dictionary());
		}
	}

	void AppUi::addSettingsWindow()
	{
		m_keys.add({"window.settings",
			"Opens the settings window on the category it showed last: preferences, key commands, project setup, audio "
			"connections and studio setup, with a search over all of them.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { openSettings(); }});
		struct Dialog
		{
			const char* command;
			const char* description;
			const char* category;
		};
		// The categories as the reference has them, which close with OK or Cancel.
		for (const auto& [command, description, category] : std::array<Dialog, 5>{{
				 {"dialog.preferences", "Opens the preferences as a dialog with Apply, OK and Cancel.", "preferences"},
				 {"dialog.keyCommands", "Opens the key commands as a dialog with Apply, OK and Cancel.", "keyCommands"},
				 {"dialog.projectSetup", "Opens the project setup as a dialog with OK and Cancel.", "projectSetup"},
				 {"dialog.audioConnections", "Opens the audio connections as a dialog.", "audioConnections"},
				 {"dialog.studioSetup", "Opens the studio setup as a dialog with Apply, OK and Cancel.", "studioSetup"},
			 }})
			m_keys.add({command, description,
				[this, id = category](ui::Window& window, Rml::Element* /*zone*/) { openSettingsDialog(window, id); }});

		// For resources/ui/settings.rml: shows a category, focus puts the keyboard focus into it.
		m_lua.addFunction("ui.showSettings",
			[this](const engine::Json& parameters)
			{
				const size_t index = categoryIndex(parameters.at("category").get<std::string>());
				if (Rml::ElementDocument* document = showSettings(index);
					document != nullptr && parameters.value("focus", false))
					document->Focus(true);
				return engine::Json::object();
			});
		// The settings whose text contains text, in every category, highlighted; the first one shows.
		m_lua.addFunction("ui.searchSettings",
			[this](const engine::Json& parameters)
			{
				m_settingsSearch = parameters.at("text").get<std::string>();
				findSettings();
				if (!m_settingsFound.empty())
					showSetting(0);
				engine::Json results = engine::Json::array();
				for (const FoundSetting& found : m_settingsFound)
					results.push_back(
						{{"category", g_categories.at(found.category).id}, {"page", found.page}, {"text", found.text}});
				return engine::Json{{"results", std::move(results)}};
			});
		// Shows a result of the last search, from 1.
		m_lua.addFunction("ui.showSetting",
			[this](const engine::Json& parameters)
			{
				if (const auto index = parameters.at("index").get<size_t>(); index > 0)
					showSetting(index - 1);
				return engine::Json::object();
			});
	}

	Rml::ObserverPtr<Rml::Element>& AppUi::settingsDocument(size_t category)
	{
		const std::array<Rml::ObserverPtr<Rml::Element>*, g_categories.size()> documents = {
			&m_preferences, &m_keyDialog, &m_projectSetup, &m_audioConnections, &m_studioSetup};
		return *documents.at(category);
	}

	Rml::ElementDocument& AppUi::openSettingsDialog(ui::Window& window, const std::string& id)
	{
		const size_t category = categoryIndex(id);
		Rml::ObserverPtr<Rml::Element>& open = settingsDocument(category);
		const ui::Window* settings = m_shell.find(m_settingsWindow);
		if (settings != nullptr && open && open->GetParentNode() != nullptr &&
			open->GetContext() == &settings->context())
			showSettings(category); // there is one of each, so openOnce brings the settings window to the front
		return openOnce(window, g_categories.at(category).file, open);
	}

	void AppUi::openSettings(const std::string& category)
	{
		// Later in the step: a menu's click or a button in the window itself may ask for it.
		m_shell.post(
			[this, category]
			{
				const std::string last = m_docking.windowPage(g_windowName);
				const size_t slash = std::min(last.find('/'), last.size());
				const size_t index = categoryIndex(category.empty() ? last.substr(0, slash) : category);
				const ui::Window* window = m_shell.find(m_settingsWindow);
				// Open as a dialog, it comes to the front instead: there is one of each.
				if (const Rml::Element* open = settingsDocument(index).get(); open != nullptr &&
					open->GetParentNode() != nullptr && (window == nullptr || open->GetContext() != &window->context()))
				{
					openOnce(m_main, g_categories.at(index).file, settingsDocument(index));
					return;
				}
				if (window != nullptr)
				{
					m_shell.raise(m_settingsWindow);
				}
				else
				{
					ui::WindowSpec spec;
					spec.title = m_strings.text("settings.title");
					spec.size = {1180, 660};
					spec.bounds = m_docking.bounds(g_windowName);
					spec.hidden = m_hidden;
					const ui::Window& opened = m_shell.open(spec);
					m_settingsWindow = opened.id();
					const std::filesystem::path file = m_resources / "ui" / "settings.rml";
					Rml::ElementDocument* document = opened.context().LoadDocument(file.generic_u8string());
					if (document == nullptr)
					{
						m_shell.close(m_settingsWindow);
						logging::error("Cannot load {}", file.u8string());
						return;
					}
					m_settingsDocument = document->GetObserverPtr();
					m_settingsFound.clear();
					m_settingsSearch.clear();
					document->Show();
				}
				// On the page that ui.layout has, which the window showed last or a workspace brought.
				const Category& opened = g_categories.at(index);
				Rml::ElementDocument* document = loadSettings(index);
				Rml::Element* pages = document != nullptr && *opened.pages != '\0' && slash < last.size() &&
						last.substr(0, slash) == opened.id
					? document->QuerySelector(opened.pages)
					: nullptr;
				if (pages != nullptr)
				{
					const std::string page = last.substr(slash + 1);
					if (pages->QuerySelector("listitem[value='" + page + "']") != nullptr)
						choose(*pages, page);
				}
				showSettings(index);
				m_docking.saveWindows();
			});
	}

	void AppUi::toggleSettings()
	{
		if (m_shell.find(m_settingsWindow) == nullptr)
		{
			openSettings();
			return;
		}
		m_shell.close(m_settingsWindow);
		m_docking.saveWindows();
	}

	Rml::ElementDocument* AppUi::loadSettings(size_t category)
	{
		const ui::Window* window = m_shell.find(m_settingsWindow);
		if (window == nullptr)
			return nullptr;
		Rml::ObserverPtr<Rml::Element>& open = settingsDocument(category);
		if (auto* document = dynamic_cast<Rml::ElementDocument*>(open.get());
			document != nullptr && document->GetParentNode() != nullptr)
			return document->GetContext() == &window->context() ? document : nullptr; // else a dialog has it
		const std::filesystem::path file = m_resources / "ui" / g_categories.at(category).file;
		Rml::ElementDocument* document = window->context().LoadDocument(file.generic_u8string());
		if (document == nullptr)
		{
			logging::error("Cannot load {}", file.u8string());
			return nullptr;
		}
		document->SetClass(ui::g_embeddedDialogClass, true);
		open = document->GetObserverPtr();
		m_settingsChanges.at(category) = std::make_unique<Changes>(
			*document,
			// Later in the step: sending a change can make the document build its controls again.
			[this, category](const Rml::ObserverPtr<Rml::Element>& changed)
			{
				m_shell.post(
					[this, category, changed]
					{
						if (Rml::Element* shown = changed.get(); shown != nullptr && shown->GetParentNode() != nullptr)
						{
							applyChanges(*shown);
							keepSettingsPage(category);
						}
					});
			},
			[this]
			{
				if (Rml::Element* search =
						m_settingsDocument ? m_settingsDocument->QuerySelector("#settings-search") : nullptr)
					search->Focus(true);
			});
		return document;
	}

	Rml::ElementDocument* AppUi::showSettings(size_t category)
	{
		Rml::ElementDocument* document = loadSettings(category);
		if (document == nullptr)
			return nullptr;
		if (!document->IsVisible())
		{
			for (size_t other = 0; other < g_categories.size(); ++other)
				if (auto* shown = dynamic_cast<Rml::ElementDocument*>(settingsDocument(other).get());
					shown != nullptr && shown != document && shown->GetContext() == document->GetContext() &&
					shown->IsVisible())
				{
					applyChanges(*shown);
					shown->DispatchEvent("categoryleft", Rml::Dictionary());
					shown->Hide();
				}
			document->DispatchEvent("categoryshown", Rml::Dictionary());
			document->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
		}
		if (Rml::Element* list =
				m_settingsDocument ? m_settingsDocument->QuerySelector("#settings-categories") : nullptr)
			list->SetAttribute("value", g_categories.at(category).id);
		keepSettingsPage(category);
		return document;
	}

	void AppUi::keepSettingsPage(size_t category)
	{
		auto* document = dynamic_cast<Rml::ElementDocument*>(settingsDocument(category).get());
		if (document == nullptr || !document->IsVisible())
			return;
		const std::string page = layoutPage(category, *document);
		if (m_docking.windowPage(g_windowName) == page)
			return;
		m_docking.setWindowPage(g_windowName, page);
		m_docking.saveWindows();
	}

	void AppUi::findSettings()
	{
		m_settingsFound.clear();
		const std::u32string wanted = ui::lowerCase(m_settingsSearch);
		for (size_t category = 0; category < g_categories.size(); ++category)
		{
			Rml::ElementDocument* document = wanted.empty()
				? dynamic_cast<Rml::ElementDocument*>(settingsDocument(category).get())
				: loadSettings(category);
			if (document == nullptr)
				continue;
			Rml::ElementList elements;
			document->QuerySelectorAll(elements, ".search-match");
			for (Rml::Element* element : elements)
				element->SetClass("search-match", false);
			if (wanted.empty())
				continue;
			const Category& searched = g_categories.at(category);
			Rml::Element* pages = *searched.pages != '\0' ? document->QuerySelector(searched.pages) : nullptr;
			elements.clear();
			document->QuerySelectorAll(elements, searched.found);
			for (Rml::Element* element : elements)
			{
				std::string text = shownText(*element);
				if (ui::lowerCase(text).find(wanted) == std::u32string::npos)
					continue;
				element->SetClass("search-match", true);
				const std::string value = pageOf(*element);
				Rml::Element* page = pages != nullptr && !value.empty()
					? pages->QuerySelector("listitem[value='" + value + "']")
					: nullptr;
				m_settingsFound.push_back({element->GetObserverPtr(), category, std::move(text),
					page != nullptr ? shownText(*page) : std::string()});
			}
		}
	}

	void AppUi::showSetting(size_t index)
	{
		if (index >= m_settingsFound.size())
			return;
		Rml::ElementDocument* document = showSettings(m_settingsFound[index].category);
		if (document == nullptr)
			return;
		// The document may have built its controls again since the search, as the studio setup does when it shows.
		if (!m_settingsFound[index].element)
			findSettings();
		if (index >= m_settingsFound.size() || !m_settingsFound[index].element)
			return;
		const size_t category = m_settingsFound[index].category;
		Rml::Element* element = m_settingsFound[index].element.get();
		Rml::Element* row = element->GetTagName() == "listitem" ? element : element->Closest("listitem");
		if (element->GetTagName() == "button") // one that shows a page
		{
			element->Click();
		}
		else if (const char* pages = g_categories.at(category).pages; *pages != '\0')
		{
			const std::string page = row != nullptr ? row->GetAttribute<Rml::String>("value", "") : pageOf(*element);
			if (Rml::Element* list = document->QuerySelector(pages); list != nullptr && !page.empty())
				choose(*list, page);
		}
		else if (Rml::Element* list = row != nullptr ? row->Closest("#keycommands-list") : nullptr)
		{
			// A command: its category of commands opens.
			for (Rml::Element* above = row; above != nullptr; above = above->GetPreviousSibling())
				if (above->GetAttribute("level", 0) == 0)
				{
					above->SetAttribute("expanded", "");
					break;
				}
			choose(*list, row->GetAttribute<Rml::String>("value", ""));
		}
		document->UpdateDocument(); // the page's layout, for where the setting is
		if (m_settingsFound[index].element)
			m_settingsFound[index].element->ScrollIntoView(false);
	}
}
