// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/projectfiles.h"

#include "platform/log.h"
#include "platform/text.h"
#include "ui/localization.h"
#include "ui/meterpanel.h"
#include "ui/rmlui.h"
#include "ui/widgets.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>
#include <RmlUi/Core/SystemInterface.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <iomanip>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		// The result of a dialog that closed to make way for another one.
		constexpr const char* g_replaced = "replaced";
		// The document that shows an error or a notice (showError, showNotice).
		constexpr const char* g_errorDialog = "project-error.rml";
		constexpr const char* g_startScreen = "start-screen.rml";
		constexpr const char* g_replaceFileDialog = "replace-file.rml";
		// The result with which a backup's progress dialog closes once the backup ended.
		constexpr const char* g_backupDone = "done";

		// Leaves the text fields being typed in, in every window, so that what they send as they lose the focus, such
		// as a mixer channel's notes (#542), goes before a save.
		void endTyping(Shell& shell)
		{
			for (const Window* window : shell.windows())
				if (Rml::Element* focus = window->context().GetFocusElement();
					dynamic_cast<Rml::ElementFormControl*>(focus) != nullptr)
					focus->Blur();
		}

		// The project files that the OS's dialogs show, the first one selected.
		std::vector<FileFilter> projectFilters(const StringTable& strings)
		{
			return {{strings.text("fileDialog.projectFileFilter"), "dawproject"},
				{strings.text("fileDialog.allFiles"), "*"}};
		}

		// A file chosen to save a project as, with the DAWproject extension unless it has it already, in any case:
		// "Song.DAWPROJECT" stays as it is and "Song v1.2" becomes "Song v1.2.dawproject". The dots and spaces at the
		// end of the name, which Windows drops and the dialogs of Linux return as typed, go first, so that "Song." and
		// "Song.dawproject." are "Song.dawproject" rather than "Song..dawproject" and "Song.dawproject.dawproject"
		// (#706). A name of nothing else is "Untitled".
		std::filesystem::path withProjectExtension(const std::filesystem::path& file)
		{
			std::string name = file.filename().u8string();
			while (!name.empty() && (name.back() == '.' || name.back() == ' '))
				name.pop_back();
			if (name.empty())
				name = "Untitled";
			if (Rml::StringUtilities::ToLower(std::filesystem::u8path(name).extension().u8string()) != ".dawproject")
				name += ".dawproject";
			return file.parent_path() / std::filesystem::u8path(name);
		}

		// The rows of the Hub Settings' list: value is the row's index in the list, text what it shows, and key the
		// list's key. A row whose text is user data is marked so for the pseudo-mode audit.
		std::string listItems(const std::vector<std::string>& texts, const std::vector<std::string>& keys,
			const std::vector<bool>& userData)
		{
			std::string rml;
			for (size_t i = 0; i < texts.size(); ++i)
				rml += "<listitem value=\"" + std::to_string(i) + "\" key=\"" +
					Rml::StringUtilities::EncodeRml(keys[i]) + "\"" + (userData[i] ? R"( data-i18n-user="")" : "") +
					">" + Rml::StringUtilities::EncodeRml(texts[i]) + "</listitem>";
			return rml;
		}

		// The hub's fields in the Hub Settings dialog and the start screen, by id, with their user settings.
		struct HubField
		{
			const char* id;
			const char* key;
			bool checkbox;
		};
		constexpr std::array<HubField, 6> g_hubFields = {{{"hub-use-default", "hub.useDefaultLocation", true},
			{"hub-default-location", "hub.defaultLocation", false}, {"hub-folder-name", "hub.projectFolderName", false},
			{"hub-show-paths", "hub.showFilePaths", true}, {"hub-show-location", "hub.showProjectLocation", true},
			{"hub-open-when-closing", "hub.openWhenClosingProjects", true}}};

		// The hub.* settings of a settings.list result, by key.
		Json hubSettings(const Json& list)
		{
			Json hub = Json::object();
			for (const Json& setting : list.at("settings"))
				if (const std::string key = setting.at("key").get<std::string>(); key.rfind("hub.", 0) == 0)
					hub[key] = setting.at("value");
			return hub;
		}

		// Shows the settings in the fields that the dialog has.
		void showHubFields(Rml::ElementDocument& dialog, const Json& hub)
		{
			for (const HubField& field : g_hubFields)
			{
				auto* control = dynamic_cast<Rml::ElementFormControl*>(dialog.GetElementById(field.id));
				if (control == nullptr || !hub.contains(field.key))
					continue;
				if (!field.checkbox)
					control->SetValue(hub.at(field.key).get<std::string>());
				else if (hub.at(field.key).get<bool>())
					control->SetAttribute("checked", "");
				else
					control->RemoveAttribute("checked");
			}
		}

		// The settings that the dialog's fields hold, by key.
		Json hubFields(Rml::ElementDocument& dialog)
		{
			Json hub = Json::object();
			for (const HubField& field : g_hubFields)
				if (auto* control = dynamic_cast<Rml::ElementFormControl*>(dialog.GetElementById(field.id)))
					hub[field.key] =
						field.checkbox ? Json(control->HasAttribute("checked")) : Json(control->GetValue());
			return hub;
		}

		// The folder that a new project goes into without asking: with Use Default Location, the Project Folder Name,
		// or Untitled, in the Default Location (reference manual p. 122). Empty when creating asks for it.
		std::filesystem::path defaultProjectFolder(const Json& hub)
		{
			const std::string location = hub.value("hub.defaultLocation", std::string());
			if (!hub.value("hub.useDefaultLocation", false) || location.empty())
				return {};
			const std::string name = hub.value("hub.projectFolderName", std::string());
			return std::filesystem::u8path(location) / std::filesystem::u8path(name.empty() ? "Untitled" : name);
		}

		// What the start screen's list selects: one of the items, or nothing.
		std::string selected(Rml::ElementDocument& dialog, const char* list, const std::vector<std::string>& items)
		{
			const Rml::Element* view = dialog.GetElementById(list);
			const std::string value = view != nullptr ? view->GetAttribute<Rml::String>("value", "") : std::string();
			for (size_t i = 0; i < items.size(); ++i)
				if (value == std::to_string(i))
					return items[i];
			return {};
		}

		bool inside(const Rml::Element* element, const char* id)
		{
			for (; element != nullptr; element = element->GetParentNode())
				if (element->GetId() == id)
					return true;
			return false;
		}

		// The file of the row that a list of the start screen or the Hub Settings selects, which is its title: a
		// template's, a project's or a user location; empty for none.
		std::string selectedFile(Rml::ElementDocument& dialog, const std::string& list)
		{
			const Rml::Element* view = dialog.GetElementById(list);
			const std::string value = view != nullptr ? view->GetAttribute<Rml::String>("value", "") : std::string();
			Rml::ElementList rows;
			dialog.QuerySelectorAll(rows, "#" + list + " listitem");
			for (const Rml::Element* row : rows)
				if (!value.empty() && row->GetAttribute<Rml::String>("value", "") == value)
					return row->GetAttribute<Rml::String>("title", "");
			return {};
		}

		// The Show in File Explorer items of the start screen's menus, with the list they act on: the templates', the
		// recent projects' or, empty, any of the user location lists' (the class start-location).
		constexpr std::array<std::pair<const char*, const char*>, 3> g_revealItems = {
			{{"reveal-template", "start-templates"}, {"reveal-recent", "start-recent"}, {"reveal-location", ""}}};
#ifdef __APPLE__
		constexpr const char* g_revealText = "start.revealMac";
#elif defined(_WIN32)
		constexpr const char* g_revealText = "start.revealWindows";
#else
		constexpr const char* g_revealText = "start.revealLinux";
#endif

		// The keys of the Projects page's two fixed lists (the start screen's columns): the templates and the recent
		// projects. A user location's key is its path.
		constexpr const char* g_templatesList = "templates";
		constexpr const char* g_recentList = "recent";

		// The template categories of project.saveTemplate (reference manual p. 127): the value, the string id of the
		// name that the start screen's filter and Save as Template show, and the icon its rows show for it (p. 123).
		// Both lists are built from here.
		struct TemplateCategory
		{
			const char* value;
			const char* id;
			const char* icon;
		};
		constexpr std::array<TemplateCategory, 5> g_templateCategories = {
			{{"recording", "files.categoryRecording", "template-recording"},
				{"production", "files.categoryProduction", "template-production"},
				{"scoring", "files.categoryScoring", "template-scoring"},
				{"mastering", "files.categoryMastering", "template-mastering"},
				{"more", "files.categoryMore", "general-more"}}};

		// The options of a select: each value with its text, the one of value current selected.
		std::string selectOptions(
			const std::vector<std::pair<std::string, std::string>>& options, const std::string& current)
		{
			std::string rml;
			for (const auto& [value, text] : options)
				rml.append(R"(<option value=")")
					.append(value)
					.append(value == current ? R"(" selected="selected">)" : R"(">)")
					.append(text)
					.append("</option>");
			return rml;
		}

		// The start screen's filter: All, then g_templateCategories in their order.
		std::vector<std::pair<std::string, std::string>> categoryOptions(const StringTable& strings)
		{
			std::vector<std::pair<std::string, std::string>> options{
				{"", Rml::StringUtilities::EncodeRml(strings.text("start.allCategories"))}};
			for (const TemplateCategory& category : g_templateCategories)
				options.emplace_back(category.value, Rml::StringUtilities::EncodeRml(strings.text(category.id)));
			return options;
		}

		// Save as Template's Category options in the dialog's words: None, then g_templateCategories in their order.
		std::vector<std::pair<std::string, std::string>> templateCategoryOptions(const StringTable& strings)
		{
			std::vector<std::pair<std::string, std::string>> options{
				{"", Rml::StringUtilities::EncodeRml(strings.text("files.categoryNone"))}};
			for (const TemplateCategory& category : g_templateCategories)
				options.emplace_back(category.value, Rml::StringUtilities::EncodeRml(strings.text(category.id)));
			return options;
		}

		// How the hub's Sorting Options (the user setting hub.sorting) sort the Projects page's list key: by "name",
		// or by "date", the newest first, which is the recent projects' own order.
		std::string sortingOf(const Json& hub, const std::string& key)
		{
			return hub.value("hub.sorting", Json::object())
				.value(key, std::string(key == g_recentList ? "date" : "name"));
		}

		// The Sorting Options select of the list key.
		std::string sortingSelect(
			const StringTable& strings, const Json& hub, const std::string& key, const std::string& id)
		{
			return R"(<select class="sorting" id=")" + id + R"(" sorting=")" + Rml::StringUtilities::EncodeRml(key) +
				R"(">)" +
				selectOptions({{"name", Rml::StringUtilities::EncodeRml(strings.text("common.name"))},
								  {"date",
									  Rml::StringUtilities::EncodeRml(strings.text(
										  key == g_recentList ? "start.lastOpened" : "start.dateModified"))}},
					sortingOf(hub, key)) +
				"</select>";
		}

		void sortItems(std::vector<Json>& items, const std::string& by)
		{
			if (by == "name")
				std::stable_sort(items.begin(), items.end(),
					[](const Json& a, const Json& b)
					{
						return Rml::StringUtilities::ToLower(a.at("name").get<std::string>()) <
							Rml::StringUtilities::ToLower(b.at("name").get<std::string>());
					});
			else
				std::stable_sort(items.begin(), items.end(), [](const Json& a, const Json& b)
					{ return a.value("modified", std::int64_t{0}) > b.value("modified", std::int64_t{0}); });
		}

		// The rows of one of the start screen's lists, from items of project.templates, project.recent or
		// project.inLocations: value is the row's index, title its file, and the text its name, after a template's
		// category's icon; with details (the hub's Display File Paths and Template Descriptions) a template's
		// description or a project's file under it.
		std::string startListItems(const std::vector<Json>& items, bool details)
		{
			std::string rml;
			for (size_t i = 0; i < items.size(); ++i)
			{
				const std::string file = items[i].at("file").get<std::string>();
				const std::string category = items[i].value("category", std::string());
				const std::string below = items[i].value("description", file);
				rml += R"(<listitem data-i18n-user="" value=")" + std::to_string(i) + "\" title=\"" +
					Rml::StringUtilities::EncodeRml(file) + "\"" +
					(items[i].value("preview", false) ? " preview=\"1\"" : "") + ">";
				for (const TemplateCategory& known : g_templateCategories)
					if (category == known.value)
						rml += std::string(R"(<svg class="icon template-category" category=")") + known.value +
							R"(" src="../icons/)" + known.icon + R"(.svg"/>)";
				rml += Rml::StringUtilities::EncodeRml(items[i].at("name").get<std::string>());
				if (details && !below.empty())
					rml += "<br/>" + Rml::StringUtilities::EncodeRml(below);
				rml += "</listitem>";
			}
			return rml;
		}

		// The Projects page's lists in the order the user setting hub.projectsPageOrder gives, with the lists that
		// aren't in it after them: the templates and the recent projects first, then the user locations in
		// hub.userLocations.
		std::vector<std::string> projectsPageOrder(const Json& hub)
		{
			// The user locations, which a path in the setting counts for only while it is one of them: a location
			// removed from hub.userLocations (through MCP or Lua, say) gets no list, whichever setting names it.
			std::vector<std::string> locations;
			for (const Json& location : hub.value("hub.userLocations", Json::array()))
				if (location.is_string())
					locations.push_back(location.get<std::string>());
			std::vector<std::string> order;
			const auto add = [&order](const std::string& key)
			{
				if (std::find(order.begin(), order.end(), key) == order.end())
					order.push_back(key);
			};
			for (const Json& item : hub.value("hub.projectsPageOrder", Json::array()))
				if (item.is_string())
				{
					const std::string key = item.get<std::string>();
					if (key == g_templatesList || key == g_recentList ||
						std::find(locations.begin(), locations.end(), key) != locations.end())
						add(key);
				}
			add(g_templatesList);
			add(g_recentList);
			for (const std::string& location : locations)
				add(location);
			return order;
		}

		// The keys of the rows of a Hub Settings list, in their order: the Projects page's lists' keys ("recent",
		// "templates" or a user location's path).
		std::vector<std::string> hubList(Rml::ElementDocument& dialog, const std::string& list)
		{
			Rml::ElementList rows;
			dialog.QuerySelectorAll(rows, "#" + list + " listitem");
			std::vector<std::string> keys;
			for (const Rml::Element* row : rows)
				keys.push_back(row->GetAttribute<Rml::String>("key", ""));
			return keys;
		}

		// What a row of the Hub Settings' list of the Projects page's lists shows for its key.
		std::string hubListText(const StringTable& strings, const std::string& key)
		{
			if (key == g_recentList)
				return strings.text("hub.recentProjects");
			if (key == g_templatesList)
				return strings.text("hub.projectTemplates");
			return key;
		}

		// Shows the Projects page's lists in the Hub Settings dialog, in the order the rows hold, with the row key
		// selected when given.
		void showHubLists(Rml::ElementDocument& dialog, const StringTable& strings,
			const std::vector<std::string>& rows, const std::string& selected = {})
		{
			if (Rml::Element* list = dialog.GetElementById("hub-lists"))
			{
				std::vector<std::string> texts;
				std::vector<bool> userData;
				texts.reserve(rows.size());
				userData.reserve(rows.size());
				for (const std::string& row : rows)
				{
					texts.push_back(hubListText(strings, row));
					userData.push_back(row != g_recentList && row != g_templatesList);
				}
				list->SetInnerRML(listItems(texts, rows, userData));
				size_t row = 0;
				for (; row < rows.size(); ++row)
					if (rows[row] == selected)
						break;
				list->SetAttribute("value", row < rows.size() ? std::to_string(row) : std::string());
			}
		}

		// The user locations among the Hub Settings' rows of the Projects page's lists, in their order.
		std::vector<std::string> hubLocations(const std::vector<std::string>& rows)
		{
			std::vector<std::string> locations;
			for (const std::string& row : rows)
				if (row != g_recentList && row != g_templatesList)
					locations.push_back(row);
			return locations;
		}

		// Remove User Location for the selected user location, and Move Up and Move Down (the button's id) for the
		// selected row of the Hub Settings' list of the Projects page's lists, which reorders the lists on the
		// Projects page (reference manual pp. 124-125). The rows keep their elements and are numbered again.
		void editHubLists(Rml::ElementDocument& dialog, const std::string& button)
		{
			Rml::Element* view = dialog.GetElementById("hub-lists");
			const std::string value = view != nullptr ? view->GetAttribute<Rml::String>("value", "") : std::string();
			Rml::ElementList rows;
			dialog.QuerySelectorAll(rows, "#hub-lists listitem");
			const auto found = std::find_if(rows.begin(), rows.end(), [&value](const Rml::Element* row)
				{ return !value.empty() && row->GetAttribute<Rml::String>("value", "") == value; });
			if (view == nullptr || found == rows.end())
				return;
			Rml::Element* parent = (*found)->GetParentNode();
			const auto row = static_cast<size_t>(found - rows.begin());
			const auto key = (*found)->GetAttribute<Rml::String>("key", "");
			std::optional<size_t> selected = row;
			if (button == "hub-remove-location" && key != g_recentList && key != g_templatesList)
			{
				parent->RemoveChild(*found);
				rows.erase(found);
				selected.reset();
			}
			else if (button == "hub-move-up" && row > 0)
			{
				parent->InsertBefore(parent->RemoveChild(rows[row]), rows[row - 1]);
				std::swap(rows[row], rows[row - 1]);
				selected = row - 1;
			}
			else if (button == "hub-move-down" && row + 1 < rows.size())
			{
				parent->InsertBefore(parent->RemoveChild(rows[row + 1]), rows[row]);
				std::swap(rows[row], rows[row + 1]);
				selected = row + 1;
			}
			for (size_t i = 0; i < rows.size(); ++i)
				rows[i]->SetAttribute("value", std::to_string(i));
			view->SetAttribute("value", selected ? std::to_string(*selected) : std::string());
		}

		// The start screen's user location lists, one column per user location, in column order.
		void locationLists(Rml::ElementDocument& dialog, Rml::ElementList& lists)
		{
			dialog.QuerySelectorAll(lists, "listview.start-location");
		}

		// Leaves the start screen's other user location lists without a selected row, so that Open, a double click
		// and the menu's items act on the list whose row was selected, not on another list's.
		void deselectOtherLocationLists(Rml::ElementDocument& dialog, const Rml::String& list)
		{
			Rml::ElementList views;
			locationLists(dialog, views);
			for (Rml::Element* view : views)
				if (view->GetId() != list)
					view->SetAttribute("value", std::string());
		}

		// The file of the row that one of the start screen's user location lists selects, which is its title; empty
		// for none. Without list, whichever of them has a selected row.
		std::string selectedLocationFile(Rml::ElementDocument& dialog, Rml::Element* list = nullptr)
		{
			Rml::ElementList views;
			if (list != nullptr)
				views.push_back(list);
			else
				locationLists(dialog, views);
			for (Rml::Element* view : views)
			{
				const auto value = view->GetAttribute<Rml::String>("value", "");
				Rml::ElementList rows;
				view->QuerySelectorAll(rows, "listitem");
				for (const Rml::Element* row : rows)
					if (!value.empty() && row->GetAttribute<Rml::String>("value", "") == value)
						return row->GetAttribute<Rml::String>("title", "");
			}
			return {};
		}

		// The window whose context the document is in, or 0.
		WindowId windowOf(Shell& shell, Rml::ElementDocument& document)
		{
			for (const Window* window : shell.windows())
				if (&window->context() == document.GetContext())
					return window->id();
			return 0;
		}

		// A right click in one of the start screen's lists selects the row under the mouse, or none, as the list's
		// context menu opens: its items for a row act on that row and are disabled without one.
		void selectForMenu(Rml::ElementDocument& dialog, const Rml::Element* target)
		{
			const Rml::Element* row = target;
			while (row != nullptr && row->GetTagName() != "listitem")
				row = row->GetParentNode();
			const std::string value = row != nullptr ? row->GetAttribute<Rml::String>("value", "") : std::string();
			const auto menu = [&dialog, target, &value](const char* list, std::initializer_list<const char*> items)
			{
				Rml::Element* view = dialog.GetElementById(list);
				if (view == nullptr || !inside(target, list))
					return;
				view->SetAttribute("value", value);
				for (const char* id : items)
				{
					Rml::Element* item = dialog.GetElementById(id);
					if (item != nullptr && value.empty())
						item->SetAttribute("disabled", "");
					else if (item != nullptr)
						item->RemoveAttribute("disabled");
				}
			};
			menu("start-templates", {"rename-template", "delete-template", "reveal-template"});
			menu("start-recent", {"play-preview", "forget-recent", "reveal-recent", "rename-recent", "delete-recent"});
			// Play Project Preview is only available for a project that has a preview (reference manual p. 122).
			if (Rml::Element* play = dialog.GetElementById("play-preview"); play != nullptr && !value.empty())
			{
				bool preview = false;
				Rml::ElementList entries;
				dialog.QuerySelectorAll(entries, "#start-recent listitem");
				for (const Rml::Element* entry : entries)
					if (entry->GetAttribute<Rml::String>("value", "") == value)
						preview = entry->HasAttribute("preview");
				if (!preview)
					play->SetAttribute("disabled", "");
			}
			Rml::ElementList views;
			locationLists(dialog, views);
			for (const Rml::Element* view : views)
			{
				if (!inside(target, view->GetId().c_str()))
					continue;
				menu(view->GetId().c_str(), {"reveal-location", "rename-location", "delete-location"});
				// The menu's items act on the right-clicked row, so no other location list keeps a selected row.
				if (!value.empty())
					deselectOtherLocationLists(dialog, view->GetId());
			}
		}

		// Whether a modal document other than own is open in the context, such as the fade editor.
		bool otherModalOpen(Rml::Context& context, const Rml::Element* own)
		{
			for (int i = 0; i < context.GetNumDocuments(); ++i)
			{
				const Rml::ElementDocument* document = context.GetDocument(i);
				if (document != own && document->IsModal())
					return true;
			}
			return false;
		}
	}

	// The media and freeze files the project refers to that are missing, which a save or an export left out.
	std::string missingMedia(const StringTable& strings, const Json& result)
	{
		const auto found = result.find("missing");
		if (found == result.end() || !found->is_array() || found->empty())
			return {};
		std::string files;
		for (const Json& path : *found)
			files += (files.empty() ? "" : ", ") + path.get<std::string>();
		return localizedRml(strings, "notices.missingMediaFiles", {{"files", files}});
	}

	ProjectFiles::ProjectFiles(KeyCommands& keys, EngineBinding& binding, MeterReader& meters, Shell& shell,
		const StringTable& strings, std::filesystem::path folder)
		: m_binding(binding), m_meters(meters), m_shell(shell), m_strings(strings), m_folder(std::move(folder)),
		  m_saved(binding.on("project.saved",
			  [this](const engine::Event& event)
			  {
				  m_file = event.data.at("file").get<std::string>();
				  m_newProjectFolder.clear();
				  autoSaveWorks();
			  })),
		  m_reset(binding.on("project.reset",
			  [this](const engine::Event& event)
			  {
				  autoSaveWorks();
				  // From the reset itself, not from a project.location sent now: until that answered, Save would go by
				  // the file of the project before, e.g. send project.save without a path for a new project.
				  takeLocation(event.data);
				  m_binding.send("project.preview", Json::object(),
					  [this](const engine::Result& result)
					  {
						  if (result.ok())
							  m_previewAvailable = result.value.at("available").get<bool>();
					  });
			  })),
		  m_jobStarted(binding.on("job.started",
			  [this](const engine::Event& event)
			  {
				  const Json job = event.data.at("job");
				  const std::string kind = job.at("kind").get<std::string>();
				  if (kind != "track.freeze" && kind != "track.renderInPlace" && kind != "mixdown.export" &&
					  kind != "mixdown.quickExport" && kind != "mixdown.queueExport" && kind != "adm.export" &&
					  kind != "project.createPreview")
					  return;
				  if (const Window* main = mainWindow())
					  backupStarted(main->id(), engine::Result{0, {{"job", job}}, {}});
			  })),
		  m_sliceStarted(binding.onResult("event.closeGaps",
			  [this](const engine::Result& result)
			  {
				  if (result.ok() && result.value.contains("job"))
					  if (const Window* main = mainWindow())
						  backupStarted(main->id(), result);
			  })),
		  m_bounceStarted(binding.onResult("event.bounce",
			  [this](const engine::Result& result)
			  {
				  if (const Window* main = mainWindow(); main != nullptr && result.ok())
					  backupStarted(main->id(), result);
			  })),
		  m_jobProgress(binding.on("job.progress",
			  [this](const engine::Event& event)
			  {
				  backupProgress(event.data.at("job").get<uint64_t>(), event.data.at("progress").get<double>(),
					  event.data.at("detail").get<std::string>());
			  })),
		  m_jobFinished(
			  binding.on("job.finished", [this](const engine::Event& event) { backupEnded(event.data.at("job")); })),
		  m_titleChanged(binding.on("project.titleChanged",
			  [this](const engine::Event& event)
			  {
				  m_titleKnown = true;
				  showTitle(event.data.at("name").get<std::string>(), event.data.at("modified").get<bool>());
			  })),
		  m_autoSaveFailed(
			  binding.on("project.autoSaveFailed", [this](const engine::Event& event) { autoSaveFailed(event.data); })),
		  m_autoSaved(binding.on("project.autoSaved", [this](const engine::Event&) { autoSaveWorks(); })),
		  m_recordingFailed(binding.on("recording.failed",
			  [this](const engine::Event& event) { recordingProblem(event.data.at("reason").get<std::string>()); })),
		  m_recordingLost(binding.on("recording.inputLost",
			  [this](const engine::Event& event)
			  {
				  if (event.data.at("frames").get<uint64_t>() > 0)
				  {
					  std::ostringstream seconds;
					  seconds << std::fixed << std::setprecision(3) << event.data.at("seconds").get<double>();
					  recordingProblem(m_strings.text("files.audioInputLost", {{"seconds", seconds.str()}}));
				  }
				  if (const auto events = event.data.at("midiEvents").get<uint64_t>(); events > 0)
					  recordingProblem(m_strings.plural("files.midiInputLost", events));
			  })),
		  m_previewChanged(binding.on("project.previewChanged",
			  [this](const engine::Event& event)
			  {
				  m_previewPlaying = event.data.value("playing", false);
				  if (const auto available = event.data.find("available"); available != event.data.end())
					  m_previewAvailable = available->get<bool>();
			  })),
		  m_settingsChanged(binding.on("settings.changed",
			  [this](const engine::Event& event)
			  {
				  const Json& values = event.data.at("values");
				  if (const auto value = values.find("project.createPreviewWhenClosing"); value != values.end())
				  {
					  m_createPreviewWhenClosing = value->get<bool>();
					  m_createPreviewWhenClosingKnown = true;
				  }
				  if (const auto value = values.find("project.embedMedia"); value != values.end())
				  {
					  m_embedMedia = value->get<bool>();
					  m_embedMediaKnown = true;
				  }
				  if (const auto value = values.find("project.runSetupOnCreateNewProject"); value != values.end())
				  {
					  m_runSetupOnCreateNewProject = value->get<bool>();
					  m_runSetupOnCreateNewProjectKnown = true;
				  }
			  }))
	{
		readLocation();
		m_binding.send("project.revision", Json::object(),
			[this](const engine::Result& revision)
			{
				m_binding.send("project.location", Json::object(),
					[this, modified = revision.ok() && revision.value.at("modified").get<bool>()](
						const engine::Result& location)
					{
						// A project.titleChanged that came first is newer than these answers.
						if (location.ok() && !m_titleKnown)
							showTitle(location.value.at("name").get<std::string>(), modified);
					});
			});
		m_binding.send("settings.get", {{"key", "project.createPreviewWhenClosing"}},
			[this](const engine::Result& result)
			{
				// A settings.changed that came first is newer than this answer.
				if (result.ok() && !m_createPreviewWhenClosingKnown)
					m_createPreviewWhenClosing = result.value.at("value").get<bool>();
			});
		m_binding.send("settings.get", {{"key", "project.embedMedia"}},
			[this](const engine::Result& result)
			{
				// A settings.changed that came first is newer than this answer.
				if (result.ok() && !m_embedMediaKnown)
					m_embedMedia = result.value.at("value").get<bool>();
			});
		m_binding.send("settings.get", {{"key", "project.runSetupOnCreateNewProject"}},
			[this](const engine::Result& result)
			{
				// A settings.changed that came first is newer than this answer.
				if (result.ok() && !m_runSetupOnCreateNewProjectKnown)
					m_runSetupOnCreateNewProject = result.value.at("value").get<bool>();
			});
		m_binding.send("project.preview", Json::object(),
			[this](const engine::Result& result)
			{
				if (result.ok())
					m_previewAvailable = result.value.at("available").get<bool>();
			});
		// The project GNUbase started with, which stands for no project open while it has no file or changes.
		m_binding.send("project.revision", Json::object(),
			[this](const engine::Result& result)
			{
				if (result.ok())
					m_startProject = result.value.at("project");
			});

		keys.add({"file.new", "Opens the start screen, where new projects are created and recent ones opened.",
			[this](Window& window, Rml::Element*) { openStartScreen(window); }});
		keys.add({"file.open", "Opens a project file, chosen in a file dialog.",
			[this](Window& window, Rml::Element*) { open(window); }});
		keys.add({"file.save", "Saves the project to its file, or asks for one if it has none.",
			[this](Window& window, Rml::Element*)
			{
				endTyping(m_shell);
				if (m_file.empty())
					saveAs(window);
				else
					m_binding.send("project.save", {{"embedMedia", m_embedMedia}}, reportFailure(window));
			}});
		keys.add({"file.saveAs", "Saves the project as a file chosen in a file dialog.",
			[this](Window& window, Rml::Element*) { saveAs(window); }});
		keys.add({"file.saveNewVersion", "Saves the project as the next numbered version of its file.",
			[this](Window& window, Rml::Element*)
			{
				endTyping(m_shell);
				if (m_file.empty())
					saveAs(window);
				else
					m_binding.send("project.saveNewVersion", {{"embedMedia", m_embedMedia}}, reportFailure(window));
			}});
		keys.add({"file.saveTemplate", "Saves the project as a template, named in a dialog.",
			[this](Window& window, Rml::Element*)
			{
				openDialog(
					window.id(), "save-template.rml",
					[this](Rml::ElementDocument* dialog)
					{
						if (Rml::Element* category =
								dialog != nullptr ? dialog->GetElementById("template-category") : nullptr)
							category->SetInnerRML(selectOptions(templateCategoryOptions(m_strings), ""));
					},
					[this, done = reportFailure(window)](Rml::ElementDocument& dialog, const std::string& result)
					{
						const auto value = [&dialog](const char* id)
						{
							auto* field = dynamic_cast<Rml::ElementFormControl*>(dialog.GetElementById(id));
							return field != nullptr ? field->GetValue() : std::string();
						};
						if (result == "ok" && !value("template-name").empty())
							m_binding.send("project.saveTemplate",
								{{"name", value("template-name")}, {"description", value("template-description")},
									{"category", value("template-category")}},
								done);
					});
			}});
		keys.add({"file.backup",
			"Backs the project up into a folder chosen in a file dialog, with the options of a dialog that follows.",
			[this](Window& window, Rml::Element*)
			{
				FileDialog dialog;
				dialog.kind = FileDialogKind::Folder;
				dialog.title = m_strings.text("fileDialog.backUpProject");
				dialog.parent = window.id();
				m_shell.showFileDialog(dialog,
					[this, id = window.id()](const FileDialogResult& chosen)
					{
						if (Window* asked = m_shell.find(id); asked != nullptr && !chosen.files.empty())
							backup(*asked, chosen.files.front().u8string());
					});
			}});
		keys.add({"file.revert",
			"Goes back to the project as it was last saved, asking whether to delete or keep the audio files recorded "
			"or created since.",
			[this](Window& window, Rml::Element*)
			{ unlessUnsaved(window, [this, id = window.id()] { revert(id); }); }});
		keys.enableWhen("file.revert", [this](Window&, Rml::Element*) { return !m_file.empty(); });
		keys.add({"file.close",
			"Closes the project and opens the start screen, unless Open Hub When Closing Projects is off in the Hub "
			"Settings.",
			[this](Window& window, Rml::Element*)
			{ unlessUnsaved(window, [this, id = window.id()] { closeProject(id); }); }});
		// The Project menu's Project Preview items (reference manual pp. 132-133): Create, Set Preview Start to Cursor,
		// Remove, and Create when Closing Projects, which is the user setting of that name.
		keys.add({"project.preview.create",
			"Creates a five-second preview of the project's main mix, which Save writes into the project file.",
			[this](Window& window, Rml::Element*)
			{ m_binding.send("project.createPreview", Json::object(), reportFailure(window)); }});
		keys.add({"project.preview.setStart", "Sets the project preview's start to the project cursor.",
			[this](Window& window, Rml::Element*)
			{ m_binding.send("project.setPreviewStart", Json::object(), reportFailure(window)); }});
		keys.add({"project.preview.remove", "Removes the project's preview, which the hub plays.",
			[this](Window& window, Rml::Element*)
			{ m_binding.send("project.removePreview", Json::object(), reportFailure(window)); }});
		keys.enableWhen("project.preview.remove", [this](Window&, Rml::Element*) { return m_previewAvailable; });
		keys.add({"project.preview.createWhenClosing",
			"Creates a project preview each time a project closes, and saves it with the project file.",
			[this](Window& window, Rml::Element*)
			{
				m_binding.send("settings.set",
					{{"key", "project.createPreviewWhenClosing"}, {"value", !m_createPreviewWhenClosing}},
					reportFailure(window));
			}});
		keys.checkWhen("project.preview.createWhenClosing", [this](const Json&) { return m_createPreviewWhenClosing; });
		keys.add({"file.quit", "Quits GNUbase.", [this](Window& window, Rml::Element*) { quit(window); }});
		m_shell.onQuitRequest([this](Window& main) { quit(main); });
		m_shell.onSignalQuit([this](Window&) { quitOnSignal(); });

		// The reference's keys (manual pp. 1564-1565).
		keys.bind({"Mod+N", "file.new"});
		keys.bind({"Mod+O", "file.open"});
		keys.bind({"Mod+S", "file.save"});
		keys.bind({"Mod+Shift+S", "file.saveAs"});
		keys.bind({"Mod+Alt+S", "file.saveNewVersion"});
		keys.bind({"Mod+W", "file.close"});
		keys.bind({"Mod+Q", "file.quit"});
	}

	ProjectFiles::~ProjectFiles()
	{
		m_shell.onQuitRequest({});
		m_shell.onSignalQuit({});
		if (const Window* main = mainWindow())
			main->context().RemoveEventListener(g_fileDropEvent, this, true);
		dropWaitingError();
		if (Rml::Element* dialog = m_dialog.get())
		{
			dialog->RemoveEventListener(Rml::EventId::Dblclick, this);
			dialog->RemoveEventListener(Rml::EventId::Keydown, this);
			dialog->RemoveEventListener(Rml::EventId::Mousedown, this);
			dialog->RemoveEventListener(Rml::EventId::Click, this);
			dialog->RemoveEventListener(Rml::EventId::Change, this);
			dialog->RemoveEventListener(g_dialogCloseEvent, this);
			dialog->RemoveEventListener(Rml::EventId::Unload, this);
		}
		for (const auto& backup : m_backups)
			if (Rml::Element* progress = backup.second.progress.get())
			{
				progress->RemoveEventListener(g_dialogCloseEvent, this);
				progress->RemoveEventListener(Rml::EventId::Unload, this);
			}
	}

	void ProjectFiles::openStartup(Window& window)
	{
		const WindowId id = window.id();
		m_binding.send("settings.get", {{"key", "project.openLastProjectOnStartup"}},
			[this, id](const engine::Result& setting)
			{
				Window* window = m_shell.find(id);
				if (window == nullptr)
					return;
				if (!setting.ok() || !setting.value.at("value").get<bool>())
				{
					openStartScreen(*window);
					return;
				}
				m_binding.send("project.recent", Json::object(),
					[this, id](const engine::Result& recent)
					{
						Window* window = m_shell.find(id);
						if (window == nullptr)
							return;
						std::string file;
						if (recent.ok() && !recent.value.at("projects").empty())
						{
							const Json& project = recent.value.at("projects").front();
							if (project.at("exists").get<bool>())
								file = project.at("file").get<std::string>();
						}
						if (file.empty())
						{
							openStartScreen(*window);
							return;
						}
						m_binding.send("project.load", {{"path", file}}, reportFailure(*window));
					});
			});
	}

	void ProjectFiles::openStartScreen(Window& window)
	{
		openDialog(
			window.id(), g_startScreen,
			[this](Rml::ElementDocument* dialog)
			{
				if (dialog == nullptr)
					return;
				dialog->AddEventListener(Rml::EventId::Dblclick, this);
				dialog->AddEventListener(Rml::EventId::Keydown, this);
				dialog->AddEventListener(Rml::EventId::Mousedown, this);
				dialog->AddEventListener(Rml::EventId::Click, this);
				dialog->AddEventListener(Rml::EventId::Change, this);
				Rml::ElementList reveals;
				dialog->QuerySelectorAll(reveals, ".reveal");
				for (Rml::Element* item : reveals)
					item->SetInnerRML(Rml::StringUtilities::EncodeRml(m_strings.text(g_revealText)));
				m_templates.clear();
				m_recent.clear();
				const Rml::ObserverPtr<Rml::Element> shown = dialog->GetObserverPtr();
				m_binding.send("project.templates", Json::object(),
					[this, shown](const engine::Result& templates)
					{
						m_binding.send("project.recent", Json::object(),
							[this, shown, templates](const engine::Result& recent)
							{
								m_binding.send("settings.list", Json::object(),
									[this, shown, templates, recent](const engine::Result& settings)
									{
										m_binding.send("project.inLocations", Json::object(),
											[this, shown, templates, recent, settings](
												const engine::Result& inLocations)
											{
												auto* document = dynamic_cast<Rml::ElementDocument*>(shown.get());
												if (document == nullptr || !templates.ok() || !recent.ok() ||
													!settings.ok() || !inLocations.ok())
													return;
												m_hub = hubSettings(settings.value);
												showStartScreen(*document, templates.value.at("templates"),
													recent.value.at("projects"), inLocations.value.at("projects"));
											});
									});
							});
					});
				// The audio settings section: the Audio Driver select from audio.devices, with the current device of
				// audio.get selected.
				m_binding.send("audio.devices", Json::object(),
					[this, shown](const engine::Result& devices)
					{
						m_binding.send("audio.get", Json::object(),
							[this, shown, devices](const engine::Result& current)
							{
								if (auto* document = dynamic_cast<Rml::ElementDocument*>(shown.get());
									document != nullptr && devices.ok() && current.ok())
									showAudioDriver(*document, devices.value, current.value);
							});
					});
			},
			[this, &window](Rml::ElementDocument& closed, const std::string& result)
			{
				stopTestSignal();
				// A preview that the start screen played stops with it, as the test signal does.
				if (m_previewPlaying || m_previewRequested)
					m_binding.send("project.stopPreview", Json::object());
				m_previewPlaying = m_previewRequested = false;
				// The Project Location fields, while they show, are the settings from now on.
				if (const Rml::Element* location = closed.GetElementById("start-location");
					location != nullptr && !location->IsClassSet("hidden"))
				{
					const Json fields = hubFields(closed);
					for (const auto& [key, value] : fields.items())
						if (m_hub.value(key, Json()) != value)
						{
							m_hub[key] = value;
							m_binding.send("settings.set", {{"key", key}, {"value", value}}, reportFailure(window));
						}
				}
				if (result == "empty")
				{
					createProject(window, Json::object());
				}
				else if (result == "template")
				{
					if (const std::string name = selected(closed, "start-templates", m_templates); !name.empty())
						createProject(window, {{"template", name}});
				}
				else if (result == "hub-settings")
				{
					openHubSettings(window);
				}
				else if (result == "recent" || result == "location")
				{
					if (const std::string file =
							result == "recent" ? selectedFile(closed, "start-recent") : selectedLocationFile(closed);
						!file.empty())
						unlessUnsaved(window, [this, file, done = reportFailure(window)]
							{ m_binding.send("project.load", {{"path", file}}, done); });
				}
				else if (result == "open")
				{
					open(window);
				}
				else if (result == "forget-recent" || result == "clear-recent")
				{
					const std::string file = selected(closed, "start-recent", m_recent);
					if (result == "clear-recent")
						m_binding.send("project.forgetRecent", Json::object(), thenStartScreen(window));
					else if (!file.empty())
						m_binding.send("project.forgetRecent", {{"file", file}}, thenStartScreen(window));
				}
				else if (result == "rename-template" || result == "delete-template")
				{
					const std::string name = selected(closed, "start-templates", m_templates);
					if (!name.empty() && result == "rename-template")
						askRename(window, m_strings.text("files.renameTemplate"), m_strings.text("files.templateName"),
							name, "project.renameTemplate", {{"name", name}}, "newName");
					else if (!name.empty())
						askDelete(window, m_strings.text("files.deleteTemplate"),
							localizedRml(m_strings, "files.deleteTemplateNamed", {{"name", name}}),
							"project.deleteTemplate", {{"name", name}});
				}
				else if (result == "rename-recent" || result == "rename-location" || result == "delete-recent" ||
					result == "delete-location")
				{
					const bool recent = result == "rename-recent" || result == "delete-recent";
					const std::string file =
						recent ? selectedFile(closed, "start-recent") : selectedLocationFile(closed);
					const std::string name = std::filesystem::u8path(file).stem().u8string();
					if (!file.empty() && result.rfind("rename", 0) == 0)
						askRename(window, m_strings.text("files.renameProject"), m_strings.text("files.projectName"),
							name, "project.renameFile", {{"file", file}}, "name");
					else if (!file.empty())
						askDelete(window, m_strings.text("files.deleteProject"),
							localizedRml(m_strings, "files.deleteProjectNamed", {{"file", file}}), "project.deleteFile",
							{{"file", file}});
				}
				else if (result == "cancel" && !m_quitting)
				{
					projectKept();
				}
			});
	}

	void ProjectFiles::projectKept()
	{
		if (m_startScreenLeft)
			m_startScreenLeft();
	}

	bool ProjectFiles::startScreenComing() const
	{
		return m_startScreenComing ||
			std::any_of(m_waitingDialogs.begin(), m_waitingDialogs.end(),
				[](const WaitingDialog& waiting) { return std::string_view(waiting.file) == g_startScreen; });
	}

	void ProjectFiles::leadsToStartScreen(const Rml::ElementDocument* dialog)
	{
		m_leadsToStartScreen = dialog != nullptr;
		if (dialog != nullptr || m_quitting)
			return;
		m_startScreenComing = false;
		projectKept();
	}

	std::function<void(const engine::Result&)> ProjectFiles::thenStartScreen(Window& window)
	{
		m_startScreenComing = true;
		return [this, done = reportFailure(window), id = window.id()](const engine::Result& result)
		{
			done(result);
			// Posted after done's error, which is posted too: the error opens first and the start screen waits for it.
			m_shell.post([this, id] { reopenStartScreen(id); });
		};
	}

	void ProjectFiles::reopenStartScreen(WindowId id)
	{
		m_startScreenComing = false;
		if (m_quitting)
			return;
		if (Window* window = m_shell.find(id))
			openStartScreen(*window);
		else
			projectKept();
	}

	void ProjectFiles::askRename(Window& window, const std::string& title, const std::string& label,
		const std::string& name, const char* command, Json parameters, const char* nameKey)
	{
		openDialog(
			window.id(), "save-template.rml",
			[this, name, title, label](Rml::ElementDocument* dialog)
			{
				leadsToStartScreen(dialog);
				if (dialog == nullptr)
					return;
				dialog->SetTitle(title);
				if (Rml::Element* titlebar = dialog->QuerySelector(".dialog-titlebar"))
					titlebar->SetInnerRML(Rml::StringUtilities::EncodeRml(title));
				if (Rml::Element* caption = dialog->GetElementById("template-name-label"))
					caption->SetInnerRML(Rml::StringUtilities::EncodeRml(label));
				if (Rml::Element* attributes = dialog->GetElementById("template-attributes"))
					attributes->SetClass("hidden", true); // only Save as Template has them
				const auto setHelp = [this, dialog](const char* id, const char* key)
				{
					if (Rml::Element* element = dialog->GetElementById(id))
						element->SetAttribute("help", m_strings.text(key));
				};
				dialog->SetAttribute("help", m_strings.text("help.dialog.rename"));
				setHelp("save-template-cancel", "help.dialog.rename.cancel");
				setHelp("save-template-ok", "help.dialog.rename.ok");
				if (auto* field = dynamic_cast<Rml::ElementFormControlInput*>(dialog->GetElementById("template-name")))
				{
					field->SetAttribute("title", label);
					field->SetAttribute("help", m_strings.text("help.dialog.rename.name"));
					field->SetValue(name);
					field->Focus();
					field->Select(); // typing replaces the name
				}
			},
			[this, name, command, parameters = std::move(parameters), nameKey, then = thenStartScreen(window),
				id = window.id()](Rml::ElementDocument& dialog, const std::string& result)
			{
				const auto* field = dynamic_cast<Rml::ElementFormControl*>(dialog.GetElementById("template-name"));
				const std::string newName = field != nullptr ? field->GetValue() : std::string();
				if (result == "ok" && !newName.empty() && newName != name)
				{
					Json request = parameters;
					request[nameKey] = newName;
					m_binding.send(command, request, then);
				}
				else
				{
					reopenStartScreen(id);
				}
			});
	}

	void ProjectFiles::askDelete(
		Window& window, const std::string& title, const std::string& message, const char* command, Json parameters)
	{
		openDialog(
			window.id(), "delete-template.rml",
			[this, title, message](Rml::ElementDocument* dialog)
			{
				leadsToStartScreen(dialog);
				if (dialog == nullptr)
					return;
				dialog->SetTitle(title);
				if (Rml::Element* titlebar = dialog->QuerySelector(".dialog-titlebar"))
					titlebar->SetInnerRML(Rml::StringUtilities::EncodeRml(title));
				if (Rml::Element* text = dialog->GetElementById("delete-template-message"))
					text->SetInnerRML(message);
			},
			[this, command, parameters = std::move(parameters), then = thenStartScreen(window), id = window.id()](
				Rml::ElementDocument&, const std::string& result)
			{
				if (result == "ok")
					m_binding.send(command, parameters, then);
				else
					reopenStartScreen(id);
			});
	}

	void ProjectFiles::newProject(Window& window, std::function<void()> then)
	{
		unlessUnsaved(window,
			[this, done = reportFailure(window), then = std::move(then)]
			{
				m_binding.send("project.new", Json::object(),
					[done, then](const engine::Result& result)
					{
						done(result);
						if (result.ok())
							then();
					});
			});
	}

	// The start screen's columns in the order of the user setting hub.projectsPageOrder (the Hub Settings' Move Up
	// and Move Down): the templates, the recent projects and one per user location, headed by its path, each list
	// sorted by its Sorting Options at the column's foot, after the buttons, so that Tab still goes from a list to its
	// buttons (fillStartLists).
	void ProjectFiles::showStartScreen(
		Rml::ElementDocument& dialog, const Json& templates, const Json& recent, const Json& inLocations)
	{
		const auto text = [this](const char* id) { return Rml::StringUtilities::EncodeRml(m_strings.text(id)); };
		std::string columns;
		size_t locations = 0;
		for (const std::string& key : projectsPageOrder(m_hub))
		{
			if (key == g_templatesList)
			{
				columns += "<div class=\"column\"><h2>" + text("start.templates") +
					"</h2><listview id=\"start-templates\" "
					"contextmenu=\"start-templates-menu\"/><button id=\"create-template\" "
					"result=\"template\">" +
					text("common.create") + R"(</button><button id="create-empty" result="empty">)" +
					text("start.createEmpty") + "</button><div class=\"sorting-options\">" +
					sortingSelect(m_strings, m_hub, key, "start-templates-sorting") +
					"<select id=\"start-template-category\">" +
					selectOptions(categoryOptions(m_strings), m_hub.value("hub.templateCategory", std::string())) +
					"</select></div></div>";
			}
			else if (key == g_recentList)
			{
				columns += "<div class=\"column\"><h2>" + text("start.recent") +
					"</h2><listview id=\"start-recent\" "
					"contextmenu=\"start-recent-menu\"/><button id=\"open-recent\" "
					"result=\"recent\">" +
					text("start.open") + R"(</button><button id="open-other" result="open">)" +
					text("start.openOther") + "</button><div class=\"sorting-options\">" +
					sortingSelect(m_strings, m_hub, key, "start-recent-sorting") + "</div></div>";
			}
			else
			{
				const std::string id = "start-location-" + std::to_string(locations++);
				columns += R"(<div class="column"><h2 data-i18n-user="">)" + Rml::StringUtilities::EncodeRml(key) +
					"</h2><listview id=\"" + id + "\" location=\"" + Rml::StringUtilities::EncodeRml(key) +
					"\" class=\"start-location\" "
					"contextmenu=\"start-locations-menu\"/><button class=\"open-location\" "
					"result=\"location\">" +
					text("start.open") + "</button><div class=\"sorting-options\">" +
					sortingSelect(m_strings, m_hub, key, id + "-sorting") + "</div></div>";
			}
		}
		m_startLists = {{"templates", templates}, {"recent", recent}, {"inLocations", inLocations}};
		if (Rml::Element* container = dialog.GetElementById("start-columns"))
			container->SetInnerRML(columns);
		fillStartLists(dialog);
		showHubFields(dialog, m_hub);
		if (Rml::Element* location = dialog.GetElementById("start-location"))
			location->SetClass("hidden", !m_hub.value("hub.showProjectLocation", false));
	}

	// The start screen's lists, sorted as the hub's Sorting Options say, the templates of the category that it filters
	// for (hub.templateCategory) only, and the recent projects that are still there.
	void ProjectFiles::fillStartLists(Rml::ElementDocument& dialog)
	{
		const bool details = m_hub.value("hub.showFilePaths", false);
		// The list's rows become the items, and the row it selected stays selected by its file (its title): the
		// selection doesn't move to whatever item now sits at the selected index. None when the file is gone.
		const auto fill = [details](Rml::Element* list, const std::vector<Json>& items)
		{
			if (list == nullptr)
				return;
			const auto value = list->GetAttribute<Rml::String>("value", "");
			std::string file;
			Rml::ElementList rows;
			list->QuerySelectorAll(rows, "listitem");
			for (const Rml::Element* row : rows)
				if (!value.empty() && row->GetAttribute<Rml::String>("value", "") == value)
					file = row->GetAttribute<Rml::String>("title", "");
			list->SetInnerRML(startListItems(items, details));
			std::string selected;
			for (size_t i = 0; i < items.size() && !file.empty(); ++i)
				if (items[i].at("file") == file)
					selected = std::to_string(i);
			list->SetAttribute("value", selected);
		};
		const std::string category = m_hub.value("hub.templateCategory", std::string());
		std::vector<Json> items;
		for (const Json& item : m_startLists.at("templates"))
			if (category.empty() || item.at("category") == category)
				items.push_back(item);
		sortItems(items, sortingOf(m_hub, g_templatesList));
		m_templates.clear();
		for (const Json& item : items)
			m_templates.push_back(item.at("name").get<std::string>());
		fill(dialog.GetElementById("start-templates"), items);
		items.clear();
		for (const Json& item : m_startLists.at("recent"))
			if (item.at("exists").get<bool>())
				items.push_back(item);
		sortItems(items, sortingOf(m_hub, g_recentList));
		m_recent.clear();
		for (const Json& item : items)
			m_recent.push_back(item.at("file").get<std::string>());
		fill(dialog.GetElementById("start-recent"), items);
		Rml::ElementList views;
		locationLists(dialog, views);
		for (Rml::Element* view : views)
		{
			const auto location = view->GetAttribute<Rml::String>("location", "");
			items.clear();
			for (const Json& item : m_startLists.at("inLocations"))
				if (item.at("location") == location)
					items.push_back(item);
			sortItems(items, sortingOf(m_hub, location));
			fill(view, items);
		}
	}

	// A Sorting Options select, or the templates' category filter, chose: the user setting becomes what it chose, and
	// the lists follow. Nothing when it chose what the setting has, as when the start screen builds it.
	void ProjectFiles::sortStartLists(Rml::ElementDocument& dialog, const Rml::Element& select)
	{
		const auto value = select.GetAttribute<Rml::String>("value", "");
		std::string key = "hub.templateCategory";
		if (select.GetId() == "start-template-category")
		{
			if (m_hub.value(key, std::string()) == value)
				return;
			m_hub[key] = value;
		}
		else
		{
			const auto list = select.GetAttribute<Rml::String>("sorting", "");
			if (value.empty() || sortingOf(m_hub, list) == value)
				return;
			key = "hub.sorting";
			Json sorting = m_hub.value(key, Json::object());
			sorting[list] = value;
			m_hub[key] = sorting;
		}
		m_binding.send("settings.set", {{"key", key}, {"value", m_hub.at(key)}},
			[this, id = windowOf(m_shell, dialog)](const engine::Result& result)
			{
				if (!result.ok())
					showError(id, result.error);
			});
		fillStartLists(dialog);
	}

	void ProjectFiles::showAudioDriver(Rml::ElementDocument& dialog, const Json& devices, const Json& current)
	{
		m_audioDevices.clear();
		int backends = 0;
		for (const Json& backend : devices.at("backends"))
			if (backend.contains("devices"))
				++backends;
		std::string options;
		for (const Json& backend : devices.at("backends"))
		{
			const std::string backendName = backend.at("name").get<std::string>();
			for (const Json& device : backend.value("devices", Json::array()))
			{
				const std::string name =
					device.at("name").get<std::string>() + (backends > 1 ? " (" + backendName + ")" : "");
				m_audioDevices.emplace_back(backendName, device.at("id").get<std::string>());
				options += R"(<option data-i18n-user="" value=")" + std::to_string(m_audioDevices.size() - 1) + "\">" +
					Rml::StringUtilities::EncodeRml(name) + "</option>";
			}
		}
		if (Rml::Element* select = dialog.GetElementById("hub-audio-driver"))
			select->SetInnerRML(options);
		selectAudioDriver(dialog, current);
	}

	void ProjectFiles::selectAudioDriver(Rml::ElementDocument& dialog, const Json& current)
	{
		// audio.get's device is the device's info, with its id, its backend and whether its driver has a control
		// panel; null without a device.
		const Json& device = current.at("device");
		m_audioDevice = device.is_object()
			? std::pair{device.value("backend", std::string()), device.value("id", std::string())}
			: std::pair<std::string, std::string>{};
		size_t index = m_audioDevices.size();
		for (size_t i = 0; i < m_audioDevices.size(); ++i)
			if (m_audioDevices[i] == m_audioDevice)
			{
				index = i;
				break;
			}
		if (Rml::Element* select = dialog.GetElementById("hub-audio-driver"))
		{
			if (index < m_audioDevices.size())
			{
				select->SetAttribute("value", std::to_string(index));
			}
			else
			{
				// The current device isn't listed, because none is open or the driver doesn't list it now: an
				// empty option stands for it and is selected, so that the drop-down doesn't choose the first
				// device on its own update. setAudioDriver ignores an empty value.
				if (auto* control = dynamic_cast<Rml::ElementFormControlSelect*>(select);
					control != nullptr && control->GetNumOptions() == static_cast<int>(m_audioDevices.size()))
				{
					const int added = control->Add("", "");
					if (Rml::Element* option = control->GetOption(added))
						option->SetAttribute("data-i18n-user", "");
				}
				select->SetAttribute("value", "");
			}
		}
		if (Rml::Element* panel = dialog.GetElementById("hub-control-panel"))
		{
			if (device.is_object() && device.value("controlPanel", false))
				panel->RemoveAttribute("disabled");
			else
				panel->SetAttribute("disabled", "");
		}
		showTestSignal(dialog, current);
		showStereoOutput(dialog, current);
	}

	void ProjectFiles::showStereoOutput(Rml::ElementDocument& dialog, const Json& current)
	{
		// Only with a stereo output as the main mix, as Play Test Signal (p. 122).
		const bool available = current.value("testSignal", Json::object()).value("available", false);
		m_binding.send("audio.ports", Json::object(),
			[this, available, shown = dialog.GetObserverPtr()](const engine::Result& result)
			{
				auto* document = dynamic_cast<Rml::ElementDocument*>(shown.get());
				auto* select = document != nullptr
					? dynamic_cast<Rml::ElementFormControlSelect*>(document->GetElementById("hub-stereo-output"))
					: nullptr;
				if (select == nullptr || !result.ok())
					return;
				m_mainMix = result.value.at("mainMix");
				m_mainMixPorts = nullptr;
				for (const Json& bus : result.value.at("busses"))
					if (bus.at("bus") == m_mainMix)
						m_mainMixPorts = bus.at("ports");
				// The outputs in pairs from the first, as the hardware bus presets pair them (bus.presets), without
				// the hidden ports that routing menus don't offer either.
				const Json& outputs = result.value.at("outputs");
				m_stereoOutputs = Json::array();
				std::string options;
				std::string selected;
				for (size_t p = 0; p + 1 < outputs.size(); p += 2)
				{
					const Json& left = outputs[p];
					const Json& right = outputs[p + 1];
					if (!left.at("visible").get<bool>() || !right.at("visible").get<bool>())
						continue;
					m_stereoOutputs.push_back(Json::array({left.at("name"), right.at("name")}));
					const std::string value = std::to_string(m_stereoOutputs.size() - 1);
					if (m_stereoOutputs.back() == m_mainMixPorts)
						selected = value;
					options += R"(<option data-i18n-user="" value=")" + value + "\">" +
						Rml::StringUtilities::EncodeRml(
							left.at("showAs").get<std::string>() + " - " + right.at("showAs").get<std::string>()) +
						"</option>";
				}
				select->SetInnerRML(options);
				// A main mix on no pair of the list has an empty option, as the Audio Driver select's unlisted device.
				if (selected.empty())
					select->Add("", "");
				select->SetAttribute("value", selected);
				if (available)
					select->RemoveAttribute("disabled");
				else
					select->SetAttribute("disabled", "");
			});
	}

	void ProjectFiles::setStereoOutput(Rml::ElementDocument& dialog, const Rml::Element* select)
	{
		const auto value = select->GetAttribute<Rml::String>("value", "");
		if (value.empty() || m_mainMix.is_null())
			return;
		const auto index = static_cast<size_t>(std::stoul(value));
		if (index >= m_stereoOutputs.size() || m_stereoOutputs.at(index) == m_mainMixPorts)
			return;
		const WindowId id = windowOf(m_shell, dialog);
		const auto failed = [this, id](const engine::Result& result)
		{
			if (!result.ok())
				showError(id, result.error);
		};
		// What the main mix has once that is done, or still has after a failure.
		const auto refresh = [this, shown = dialog.GetObserverPtr()]
		{
			m_binding.send("audio.get", Json::object(),
				[this, shown](const engine::Result& current)
				{
					if (auto* document = dynamic_cast<Rml::ElementDocument*>(shown.get());
						document != nullptr && current.ok())
						showStereoOutput(*document, current.value);
				});
		};
		m_binding.send("project.revision", Json::object(),
			[this, failed, refresh, bus = m_mainMix, ports = m_stereoOutputs.at(index)](const engine::Result& revision)
			{
				const bool noProject = revision.ok() && !revision.value.at("modified").get<bool>() && m_file.empty() &&
					revision.value.at("project") == m_startProject;
				m_binding.send("bus.set", {{"bus", bus}, {"ports", ports}},
					[this, noProject, failed, refresh](const engine::Result& result)
					{
						failed(result);
						if (!result.ok() || !noProject)
						{
							refresh();
							return;
						}
						m_binding.send("settings.get", {{"key", "audio.busPresets"}},
							[this, failed, refresh](const engine::Result& presets)
							{
								// The Default output preset wins over the last used busses for new empty projects.
								if (presets.ok() &&
									presets.value.at("value").value("output", Json::object()).contains("Default"))
									m_binding.send(
										"bus.savePreset", {{"direction", "output"}, {"name", "Default"}}, failed);
								m_binding.send("project.new", Json::object(), failed);
								m_binding.send("project.revision", Json::object(),
									[this](const engine::Result& started)
									{
										if (started.ok())
											m_startProject = started.value.at("project");
									});
								refresh();
							});
					});
			});
	}

	void ProjectFiles::showTestSignal(Rml::ElementDocument& dialog, const Json& current)
	{
		// While a click's answer is out, an audio.get answer may be from before the click: the click's answer shows.
		if (m_testSignalAsked)
			return;
		const Json testSignal = current.value("testSignal", Json::object());
		m_testSignal = testSignal.value("playing", false);
		if (Rml::Element* button = dialog.GetElementById("hub-test-signal"))
		{
			if (m_testSignal)
				button->SetAttribute("checked", "");
			else
				button->RemoveAttribute("checked");
			// Only with a stereo output as the main mix (p. 122); one that plays can always be switched off.
			if (m_testSignal || testSignal.value("available", false))
				button->RemoveAttribute("disabled");
			else
				button->SetAttribute("disabled", "");
		}
		Rml::Element* meter = dialog.GetElementById("hub-output-level");
		if (!m_testSignal || meter == nullptr)
		{
			m_outputLevel.reset();
			m_outputShows.reset();
			for (int c = 0; meter != nullptr && c < meter->GetNumChildren(); ++c)
				meter->GetChild(c)->SetAttribute("value", meterValue(0.0F)); // silent while nothing plays
			return;
		}
		if (m_outputLevel)
			return;
		// The main mix's peaks while the test signal plays, the only audio the start screen plays, so that the meter
		// reads nothing once a frame while it would show silence.
		m_outputShows = m_meters.show();
		m_outputLevel.emplace(m_binding.watch<std::vector<std::string>>(
			meter,
			[this]
			{
				const engine::LevelReading& main = m_meters.frame().main;
				return std::vector<std::string>{meterValue(main.channels > 0 ? main.peak.at(0) : 0.0F),
					meterValue(main.channels > 1 ? main.peak.at(1) : 0.0F)};
			},
			[shown = meter->GetObserverPtr()](const std::vector<std::string>& levels)
			{
				for (int c = 0; shown && c < shown->GetNumChildren() && static_cast<size_t>(c) < levels.size(); ++c)
					shown->GetChild(c)->SetAttribute("value", levels.at(static_cast<size_t>(c)));
			}));
	}

	void ProjectFiles::toggleTestSignal(Rml::ElementDocument& dialog)
	{
		// The button switched itself already, and the engine switches before the answer comes: the next click and the
		// start screen's close go from what this click asked for, and an answer that a later click or the close
		// overtook would set the button back.
		m_testSignal = !m_testSignal;
		m_testSignalAsked = true;
		m_binding.send("audio.testSignal", {{"enabled", m_testSignal}},
			[this, shown = dialog.GetObserverPtr(), id = windowOf(m_shell, dialog), request = ++m_testSignalRequests](
				const engine::Result& result)
			{
				auto* document = dynamic_cast<Rml::ElementDocument*>(shown.get());
				if (request == m_testSignalRequests)
					m_testSignalAsked = false; // the engine answers in order: the earlier clicks' answers came
				if (!result.ok())
					showError(id, result.error);
				else if (request == m_testSignalRequests && document != nullptr)
					showTestSignal(*document, result.value);
				else if (request == m_testSignalRequests && result.value.at("testSignal").at("playing").get<bool>())
					m_binding.send("audio.testSignal", {{"enabled", false}}); // the start screen went meanwhile
			});
	}

	void ProjectFiles::stopTestSignal()
	{
		m_outputLevel.reset();
		m_outputShows.reset();
		if (m_testSignal)
			m_binding.send("audio.testSignal", {{"enabled", false}});
		m_testSignal = false;
		m_testSignalAsked = false;
		++m_testSignalRequests; // a toggle's late answer doesn't show on the closing start screen
	}

	void ProjectFiles::setAudioDriver(Rml::ElementDocument& dialog, const Rml::Element* select)
	{
		const auto value = select->GetAttribute<Rml::String>("value", "");
		if (value.empty())
			return;
		const auto index = static_cast<size_t>(std::stoul(value));
		if (index >= m_audioDevices.size() || m_audioDevices[index] == m_audioDevice)
			return;
		const auto& [backend, device] = m_audioDevices[index];
		const WindowId id = windowOf(m_shell, dialog);
		m_binding.send("audio.setDevice", {{"backend", backend}, {"device", device}, {"remember", true}},
			[this, shown = dialog.GetObserverPtr(), id](const engine::Result& result)
			{
				if (!result.ok())
					showError(id, result.error);
				// The device that runs now, which audio.setDevice may have replaced by a fallback.
				m_binding.send("audio.get", Json::object(),
					[this, shown](const engine::Result& current)
					{
						if (auto* document = dynamic_cast<Rml::ElementDocument*>(shown.get());
							document != nullptr && current.ok())
							selectAudioDriver(*document, current.value);
					});
			});
	}

	void ProjectFiles::createProject(Window& window, const Json& parameters)
	{
		const auto create = [this, parameters](Window& window, const std::filesystem::path& folder)
		{
			unlessUnsaved(window,
				[this, parameters, folder, id = window.id(), done = reportFailure(window)]
				{
					Json created = parameters;
					created["folder"] = folder.u8string();
					m_binding.send("project.new", created,
						[this, id, done](const engine::Result& result)
						{
							done(result);
							if (!result.ok())
								return;
							if (m_runSetupOnCreateNewProject && m_openProjectSetup)
								if (Window* window = m_shell.find(id); window != nullptr)
									m_openProjectSetup(*window);
						});
				});
		};
		if (const std::filesystem::path folder = defaultProjectFolder(m_hub); !folder.empty())
		{
			create(window, folder);
			return;
		}
		// Asks for the project folder (reference manual p. 120); Cancel goes back to the start screen.
		FileDialog dialog;
		dialog.kind = FileDialogKind::Folder;
		dialog.title = m_strings.text("fileDialog.selectProjectFolder");
		dialog.parent = window.id();
		dialog.location = std::filesystem::u8path(m_hub.value("hub.defaultLocation", std::string()));
		m_shell.showFileDialog(dialog,
			[this, create, id = window.id()](const FileDialogResult& chosen)
			{
				Window* window = m_shell.find(id);
				if (window == nullptr)
					return;
				if (!chosen.error.empty())
					showError(id, chosen.error);
				if (chosen.files.empty())
					reopenStartScreen(id);
				else
					create(*window, chosen.files.front());
			});
	}

	void ProjectFiles::openHubSettings(Window& window)
	{
		m_startScreenComing = true;
		openDialog(
			window.id(), "hub-settings.rml",
			[this](Rml::ElementDocument* dialog)
			{
				leadsToStartScreen(dialog);
				if (dialog == nullptr)
					return;
				dialog->AddEventListener(Rml::EventId::Click, this);
				const Rml::ObserverPtr<Rml::Element> shown = dialog->GetObserverPtr();
				m_binding.send("settings.list", Json::object(),
					[shown, this](const engine::Result& settings)
					{
						if (auto* document = dynamic_cast<Rml::ElementDocument*>(shown.get());
							document != nullptr && settings.ok())
						{
							const Json hub = hubSettings(settings.value);
							showHubFields(*document, hub);
							showHubLists(*document, m_strings, projectsPageOrder(hub));
						}
					});
			},
			[this, id = window.id(), done = reportFailure(window)](
				Rml::ElementDocument& dialog, const std::string& result)
			{
				Json fields = Json::object();
				if (result == "ok")
				{
					fields = hubFields(dialog);
					const std::vector<std::string> rows = hubList(dialog, "hub-lists");
					fields["hub.projectsPageOrder"] = Json(rows);
					fields["hub.userLocations"] = Json(hubLocations(rows));
				}
				for (const auto& [key, value] : fields.items())
					m_binding.send("settings.set", {{"key", key}, {"value", value}}, done);
				reopenStartScreen(id);
			});
	}

	void ProjectFiles::browseDefaultLocation(Rml::ElementDocument& dialog)
	{
		auto* field = dynamic_cast<Rml::ElementFormControl*>(dialog.GetElementById("hub-default-location"));
		if (field == nullptr)
			return;
		FileDialog browse;
		browse.kind = FileDialogKind::Folder;
		browse.title = m_strings.text("start.defaultLocation");
		browse.location = std::filesystem::u8path(field->GetValue());
		browse.parent = windowOf(m_shell, dialog);
		m_shell.showFileDialog(browse,
			[shown = field->GetObserverPtr()](const FileDialogResult& chosen)
			{
				if (auto* field = dynamic_cast<Rml::ElementFormControl*>(shown.get());
					field != nullptr && !chosen.files.empty())
					field->SetValue(chosen.files.front().u8string());
			});
	}

	void ProjectFiles::addUserLocation(Rml::ElementDocument& dialog)
	{
		FileDialog add;
		add.kind = FileDialogKind::Folder;
		add.title = m_strings.text("hub.addUserLocationTitle");
		add.parent = windowOf(m_shell, dialog);
		m_shell.showFileDialog(add,
			[shown = dialog.GetObserverPtr(), this](const FileDialogResult& chosen)
			{
				auto* document = dynamic_cast<Rml::ElementDocument*>(shown.get());
				if (document == nullptr || chosen.files.empty())
					return;
				std::vector<std::string> rows = hubList(*document, "hub-lists");
				const std::string location = chosen.files.front().u8string();
				if (std::find(rows.begin(), rows.end(), location) == rows.end())
					rows.push_back(location);
				showHubLists(*document, m_strings, rows, location);
			});
	}

	void ProjectFiles::backup(Window& window, const std::string& folder)
	{
		// The name starts as the engine's default name for the backup (project.location); left as it is, or empty,
		// the engine names the backup on its own.
		m_binding.send("project.location", Json::object(),
			[this, id = window.id(), folder](const engine::Result& location)
			{
				if (Window* asked = m_shell.find(id); asked != nullptr && location.ok())
					askBackupOptions(*asked, folder, location.value.at("name").get<std::string>());
			});
	}

	void ProjectFiles::askBackupOptions(Window& window, const std::string& folder, const std::string& name)
	{
		openDialog(
			window.id(), "backup-project.rml",
			[name](Rml::ElementDocument* dialog)
			{
				if (auto* field = dialog != nullptr
						? dynamic_cast<Rml::ElementFormControl*>(dialog->GetElementById("backup-name"))
						: nullptr)
					field->SetValue(name);
			},
			[this, id = window.id(), folder, name](Rml::ElementDocument& options, const std::string& result)
			{
				if (result != "ok")
					return;
				const auto checked = [&options](const char* option)
				{
					const Rml::Element* element = options.GetElementById(option);
					return element != nullptr && element->HasAttribute("checked");
				};
				Json parameters = {{"folder", folder}, {"activate", !checked("backup-keep-active")},
					{"minimize", checked("backup-minimize")}, {"currentVersionsOnly", checked("backup-offline")},
					{"removeUnused", checked("backup-remove-unused")}, {"skipVideo", checked("backup-skip-video")},
					{"skipMixdown", checked("backup-skip-mixdown")}};
				if (auto* field = dynamic_cast<Rml::ElementFormControl*>(options.GetElementById("backup-name")))
					if (const Rml::String typed = field->GetValue(); !typed.empty() && typed != name)
						parameters["name"] = typed;
				m_binding.send("project.backup", parameters,
					[this, id](const engine::Result& started) { backupStarted(id, started); });
			});
	}

	void ProjectFiles::backupStarted(WindowId window, const engine::Result& result)
	{
		if (!result.ok())
		{
			showError(window, result.error);
			return;
		}
		// Its window may have gone since OK, such as a panel's own window: its progress shows in the main window
		// instead, so that it doesn't run unseen (#1372). The refusal above shows there too (openWaiting).
		if (const Window* main = mainWindow(); m_shell.find(window) == nullptr && main != nullptr)
			window = main->id();
		const Json& job = result.value.at("job");
		const auto id = job.at("id").get<uint64_t>();
		Backup& backup = m_backups[id];
		backup.window = window;
		backup.rendering = job.at("kind") != "project.backup";
		backup.started = Rml::GetSystemInterface()->GetElapsedTime();
		// The progress isn't one of the dialogs that take turns (openDialog): while the backup runs, the other project
		// dialogs still open, over it, and quitting closes them, not the backup (#1001). Each window shows one backup's
		// progress at a time, so that a backup asked for in another window meanwhile shows its own (#1109). Closed
		// before the backup ended, by Cancel or otherwise, or gone with its window, it stops it (ProcessEvent), so that
		// no backup runs on unseen with its outcome nowhere to show (#1206); the backup may end before job.cancel
		// comes.
		const bool showing = std::any_of(m_backups.begin(), m_backups.end(),
			[window](const auto& other) { return other.second.window == window && other.second.progress; });
		if (Rml::ElementDocument* dialog = showing && !backup.rendering
				? nullptr
				: loadDialog(window, backup.rendering ? "render-progress.rml" : "backup-progress.rml"))
		{
			backup.progress = dialog->GetObserverPtr();
			if (backup.rendering)
			{
				dialog->Show(Rml::ModalFlag::None);
				dialog->SetAttribute("job", id);
				if (job.at("kind") == "event.closeGaps")
				{
					if (Rml::Element* title = dialog->QuerySelector(".dialog-titlebar"))
						title->SetInnerRML(Rml::StringUtilities::EncodeRml(m_strings.text("render.closeGapsTitle")));
					if (Rml::Element* message = dialog->GetElementById("render-progress-message"))
						message->SetInnerRML(
							Rml::StringUtilities::EncodeRml(m_strings.text("render.closeGapsMessage")));
				}
			}
			dialog->AddEventListener(Rml::EventId::Unload, this);
			if (Rml::Element* bar = dialog->GetElementById(backup.rendering ? "render-progress" : "backup-progress"))
				bar->SetAttribute("value", job.at("progress").get<double>());
		}
		// The job may have ended before its command's result came: job.get tells. Its progress is older than that of a
		// job.progress that came meanwhile, which the engine may send before the answer (#2172).
		m_binding.send("job.get", {{"job", id}},
			[this, id](const engine::Result& state)
			{
				if (!state.ok())
					return;
				const Json& job = state.value.at("job");
				if (job.at("state") != "running")
					backupEnded(job);
				else if (const auto found = m_backups.find(id); found != m_backups.end() && !found->second.progressed)
					backupProgress(id, job.at("progress").get<double>(), job.at("detail").get<std::string>());
			});
	}

	void ProjectFiles::backupProgress(uint64_t job, double progress, const std::string& detail)
	{
		const auto backup = m_backups.find(job);
		if (backup == m_backups.end())
			return;
		backup->second.progressed = true;
		auto* dialog = dynamic_cast<Rml::ElementDocument*>(backup->second.progress.get());
		if (dialog == nullptr)
			return;
		if (Rml::Element* bar =
				dialog->GetElementById(backup->second.rendering ? "render-progress" : "backup-progress"))
			bar->SetAttribute("value", progress);
		if (Rml::Element* file =
				dialog->GetElementById(backup->second.rendering ? "render-progress-file" : "backup-progress-file"))
			file->SetInnerRML(Rml::StringUtilities::EncodeRml(detail));
		if (Rml::Element* time = dialog->GetElementById("render-progress-time"))
		{
			std::string text = m_strings.text("render.estimating");
			if (progress >= 1.0)
			{
				text = m_strings.text("render.finalizing");
			}
			else if (progress > 0.0)
			{
				const double elapsed =
					std::max(0.0, Rml::GetSystemInterface()->GetElapsedTime() - backup->second.started);
				const double seconds = std::ceil(elapsed * (1.0 - progress) / progress);
				text = m_strings.text(
					"render.estimatedRemaining", {{"seconds", std::to_string(static_cast<uint64_t>(seconds))}});
			}
			time->SetInnerRML(Rml::StringUtilities::EncodeRml(text));
		}
	}

	void ProjectFiles::backupEnded(const Json& job)
	{
		const auto id = job.at("id").get<uint64_t>();
		const auto found = m_backups.find(id);
		if (found == m_backups.end())
			return; // another client's, or reported already
		// Its window may have gone meanwhile, such as a panel's own window with a backup that ran without progress
		// there: its errors show in the main window then, as every error does (openWaiting, #1206).
		const WindowId window = found->second.window;
		auto* progress = dynamic_cast<Rml::ElementDocument*>(found->second.progress.get());
		m_backups.erase(found);
		if (progress != nullptr)
		{
			progress->RemoveEventListener(g_dialogCloseEvent, this);
			progress->RemoveEventListener(Rml::EventId::Unload, this);
			ui::closeDialog(*progress, g_backupDone);
		}
		// A backup runs as a job, so most of its failures come after project.backup returned. So do the files it
		// couldn't read, and the reason why a backup that was to be opened wasn't, such as an edit while the job ran.
		const Json& state = job.at("state");
		if (state == "failed")
		{
			// The event display reports Close Gaps and Bounce Selection failures in its edit-refused notification.
			if (job.at("kind") != "event.closeGaps" && job.at("kind") != "event.bounce")
				showError(window, job.at("error").get<std::string>());
			return;
		}
		if (state != "done")
			return; // cancelled: as the user asked
		const Json& result = job.at("result");
		if (job.at("kind") != "project.backup")
		{
			// A render goes on without the files that were missing before it, but not without a word (#3195).
			std::string list;
			for (const Json& path : result.value("missingFiles", Json::array()))
				list +=
					(list.empty() ? "" : ", ") + std::filesystem::u8path(path.get<std::string>()).filename().u8string();
			if (!list.empty())
				showError(window,
					"These audio files are missing, so the rendered audio has silence in their place: " + list + ".");
			return;
		}
		std::string problems;
		if (const Json& missing = result.at("missing"); !missing.empty())
		{
			// A freeze file that several tracks play is listed once for each: files count by path, so that two of the
			// same name in different folders are two (#1001), and show by name, as the Mixdown folder's folders that
			// couldn't be listed do, which count as folders (#1109).
			std::set<std::string> files;
			std::set<std::string> folders;
			for (const Json& entry : missing)
				(entry.value("folder", false) ? folders : files).insert(entry.at("path").get<std::string>());
			const auto counted = [](size_t count, const char* what)
			{ return count == 0 ? std::string() : std::to_string(count) + " " + what + (count == 1 ? "" : "s"); };
			const std::string fileCount = counted(files.size(), "file");
			const std::string folderCount = counted(folders.size(), "folder");
			std::string list;
			for (const std::set<std::string>* paths : {&files, &folders})
				for (const std::string& path : *paths)
					list += (list.empty() ? "" : ", ") + std::filesystem::u8path(path).filename().u8string();
			problems = "The project was backed up without " + fileCount +
				(fileCount.empty() || folderCount.empty() ? "" : " and ") + folderCount +
				" that couldn't be read: " + list + ".";
		}
		if (const Json& activation = result.value("activationError", Json()); activation.is_string())
			problems += (problems.empty() ? "" : " ") + activation.get<std::string>();
		if (!problems.empty())
			showError(window, problems);
	}

	bool ProjectFiles::cancelBackupOf(Rml::Element* progress)
	{
		if (progress == nullptr)
			return false; // a backup without progress has none to match (#1372)
		for (auto& backup : m_backups)
			if (backup.second.progress.get() == progress)
			{
				progress->RemoveEventListener(g_dialogCloseEvent, this);
				progress->RemoveEventListener(Rml::EventId::Unload, this);
				backup.second.progress.reset();
				m_binding.send("job.cancel", {{"job", backup.first}}, [](const engine::Result&) {});
				return true;
			}
		return false;
	}

	void ProjectFiles::openDialog(WindowId window, const char* file, Shown shown, Closed closed, bool wait)
	{
		// A failed auto save's error came on its own, not from what the user does: it makes way for the dialog of
		// something the user does, such as a failed save or the unsaved changes question, and shows again later.
		if (m_dialog && m_autoSaveErrorOpen)
			closeDialog(g_replaced);
		if (!wait && (m_dialog || !m_waitingDialogs.empty()))
		{
			if (shown)
				shown(nullptr);
			return;
		}
		// One at a time, and the others wait, so that nothing the user is to answer or learn is dropped (#485).
		const bool error = std::string_view(file) == g_errorDialog;
		m_waitingDialogs.push_back({window, file, error, error || std::string_view(file) == g_replaceFileDialog,
			std::move(shown), std::move(closed)});
		openWaiting();
	}

	void ProjectFiles::openWaiting()
	{
		while (!m_dialog && !m_waitingDialogs.empty())
		{
			WaitingDialog next = std::move(m_waitingDialogs.front());
			m_waitingDialogs.pop_front();
			Rml::ElementDocument* dialog = loadDialog(next.window, next.file);
			// An error or notice whose window went while it waited still shows, in the main window instead, so that
			// the failed save it reports isn't taken for done (#985), and so does the question before Save As replaces
			// a file, so that the save the user asked for isn't dropped without a word (#798).
			if (dialog == nullptr && next.mainIfGone)
				if (const Window* main = mainWindow(); main != nullptr)
					dialog = loadDialog(main->id(), next.file);
			if (dialog == nullptr)
			{
				if (next.shown)
					next.shown(nullptr);
				continue;
			}
			// Closed or gone with its window, it makes way for the next one.
			dialog->AddEventListener(Rml::EventId::Unload, this);
			m_dialog = dialog->GetObserverPtr();
			m_closed = std::move(next.closed);
			m_autoSaveErrorOpen = false;
			m_leadsToStartScreen = false;
			if (next.shown)
				next.shown(dialog);
		}
	}

	Rml::ElementDocument* ProjectFiles::loadDialog(WindowId window, const char* file)
	{
		const Window* shown = m_shell.find(window);
		const std::filesystem::path path = m_folder / file;
		Rml::ElementDocument* dialog =
			shown != nullptr ? shown->context().LoadDocument(path.generic_u8string()) : nullptr;
		if (dialog == nullptr)
		{
			if (shown != nullptr)
				logging::warning("Cannot open the dialog {}", path.u8string());
			return nullptr;
		}
		dialog->AddEventListener(g_dialogCloseEvent, this);
		dialog->Show(Rml::ModalFlag::Modal);
		return dialog;
	}

	// Double clicks in the start screen, which create from a template or open a recent project, every dialog's close
	// event and unloading, and the dialogs that keep a failed auto save's error away hiding or unloading.
	void ProjectFiles::ProcessEvent(Rml::Event& event)
	{
		if (event.GetType() == g_fileDropEvent)
		{
			dropped(event);
			return;
		}
		if (event.GetId() == Rml::EventId::Unload && cancelBackupOf(event.GetCurrentElement()))
			return;
		if (event.GetId() == Rml::EventId::Hide || event.GetId() == Rml::EventId::Unload)
		{
			// A document that unloads mustn't keep this as a listener: RmlUi releases the document at the context's
			// next update and calls OnDetach on its listeners then, which may be after the teardown (#985).
			if (event.GetId() == Rml::EventId::Unload)
				event.GetCurrentElement()->RemoveEventListener(Rml::EventId::Unload, this);
			// Still the open dialog, it goes with its window: closing it would have reset m_dialog, and called
			// m_closed, which opens the start screen again.
			const bool gone = event.GetId() == Rml::EventId::Unload && event.GetCurrentElement() == m_dialog.get();
			if (gone && m_leadsToStartScreen)
				m_startScreenComing = false;
			// The dialog is still in its context while it unloads.
			m_shell.post(
				[this, gone]
				{
					openWaiting();
					if (gone && !m_quitting)
						projectKept();
					showWaitingError();
				});
			return;
		}
		auto* dialog = dynamic_cast<Rml::ElementDocument*>(event.GetCurrentElement());
		if (dialog == nullptr)
			return;
		if (event.GetId() == Rml::EventId::Click)
		{
			const Rml::Element* target = event.GetTargetElement();
			if (inside(target, "hub-browse"))
			{
				browseDefaultLocation(*dialog);
			}
			else if (inside(target, "hub-add-location"))
			{
				addUserLocation(*dialog);
			}
			else if (inside(target, "hub-test-signal"))
			{
				toggleTestSignal(*dialog);
			}
			else if (inside(target, "play-preview"))
			{
				// Play Project Preview plays the project's preview without opening it; the start screen stays open, as
				// Show in File Explorer leaves it open (reference manual p. 122).
				const std::string file = selectedFile(*dialog, "start-recent");
				if (!file.empty())
				{
					m_previewRequested = true;
					m_binding.send("project.playPreview", {{"file", file}},
						[this, id = windowOf(m_shell, *dialog)](const engine::Result& result)
						{
							if (!result.ok())
								showError(id, result.error);
						});
				}
			}
			else if (inside(target, "hub-control-panel"))
			{
				m_binding.send("audio.controlPanel", Json::object(),
					[this, id = windowOf(m_shell, *dialog)](const engine::Result& result)
					{
						if (!result.ok())
							showError(id, result.error);
					});
			}
			for (const char* button : {"hub-remove-location", "hub-move-up", "hub-move-down"})
				if (inside(target, button))
					editHubLists(*dialog, button);
			// Show in File Explorer shows the row's file in its folder; the start screen stays open.
			for (const auto& [item, list] : g_revealItems)
				if (inside(target, item))
				{
					const std::string file =
						std::string_view(list).empty() ? selectedLocationFile(*dialog) : selectedFile(*dialog, list);
					if (!file.empty() && m_reveal)
						m_reveal(std::filesystem::u8path(file));
				}
			return;
		}
		// The start screen's Audio Driver select: audio.setDevice for the device it chose; its Select Stereo Output:
		// the main mix's ports. A row selected in one of the user location lists leaves the others without one.
		if (event.GetId() == Rml::EventId::Change)
		{
			const Rml::Element* target = event.GetTargetElement();
			if (target == nullptr)
				return;
			if (target->GetId() == "hub-audio-driver")
				setAudioDriver(*dialog, target);
			else if (target->GetId() == "hub-stereo-output")
				setStereoOutput(*dialog, target);
			else if (target->IsClassSet("sorting") || target->GetId() == "start-template-category")
				sortStartLists(*dialog, *target);
			else if (target->IsClassSet("start-location") && !event.GetParameter<Rml::String>("value", "").empty())
				deselectOtherLocationLists(*dialog, target->GetId());
			return;
		}
		if (event.GetId() == Rml::EventId::Mousedown)
		{
			if (event.GetParameter("button", 0) == 1)
				selectForMenu(*dialog, event.GetTargetElement());
			return;
		}
		// A double click on a row of the start screen's lists, or Enter while a list has the focus, does what the
		// list's button does; nothing while the list has no selected row, as the button would close the start screen
		// and do nothing.
		const auto key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
		if (event.GetId() == Rml::EventId::Dblclick ||
			(event.GetId() == Rml::EventId::Keydown &&
				(key == Rml::Input::KI_RETURN || key == Rml::Input::KI_NUMPADENTER)))
		{
			const Rml::Element* target = event.GetTargetElement();
			Rml::Element* button = nullptr;
			if (inside(target, "start-templates") && !selected(*dialog, "start-templates", m_templates).empty())
			{
				button = dialog->GetElementById("create-template");
			}
			else if (inside(target, "start-recent") && !selected(*dialog, "start-recent", m_recent).empty())
			{
				button = dialog->GetElementById("open-recent");
			}
			else
			{
				Rml::ElementList views;
				locationLists(*dialog, views);
				for (Rml::Element* view : views)
					if (inside(target, view->GetId().c_str()) && !selectedLocationFile(*dialog, view).empty())
						button = dialog->QuerySelector("button.open-location");
			}
			if (button != nullptr)
				button->Click();
			return;
		}
		if (event.GetType() != g_dialogCloseEvent)
			return;
		const auto result = event.GetParameter<Rml::String>("result", "");
		// A backup's progress that closes before the backup ended (backupEnded closes it unheard).
		if (cancelBackupOf(dialog))
			return;
		dialog->RemoveEventListener(Rml::EventId::Dblclick, this);
		dialog->RemoveEventListener(Rml::EventId::Keydown, this);
		dialog->RemoveEventListener(Rml::EventId::Mousedown, this);
		dialog->RemoveEventListener(Rml::EventId::Click, this);
		dialog->RemoveEventListener(Rml::EventId::Change, this);
		dialog->RemoveEventListener(g_dialogCloseEvent, this);
		m_dialog.reset();
		m_autoSaveErrorOpen = false;
		// Before the document closes, so that the callback can read its fields; m_dialog is free for another dialog.
		const Closed closed = std::move(m_closed);
		closed(*dialog, result);
	}

	void ProjectFiles::readLocation()
	{
		m_binding.send("project.location", Json::object(),
			[this](const engine::Result& result)
			{
				if (result.ok())
					takeLocation(result.value);
			});
	}

	void ProjectFiles::showTitle(const std::string& name, bool modified)
	{
		m_shell.setTitles(
			[this, project = modified ? name + "*" : name](const std::string& own, bool main)
			{
				return main ? m_strings.text("window.mainTitle", {{"project", project}})
							: m_strings.text("window.title", {{"window", own}, {"project", project}});
			});
	}

	void ProjectFiles::takeLocation(const Json& location)
	{
		const auto field = [&location](const char* key)
		{
			const Json& value = location.at(key);
			return value.is_string() ? value.get<std::string>() : std::string();
		};
		m_file = field("file");
		m_newProjectFolder = m_file.empty() ? std::filesystem::u8path(field("folder")) : std::filesystem::path();
		m_autoSaveOf = field("autoSaveOf");
		if (const Json& warnings = location.at("warnings"); !warnings.empty())
			showLoadWarnings(warnings);
	}

	void ProjectFiles::showLoadWarnings(const Json& warnings)
	{
		std::string lines;
		for (const Json& warning : warnings)
			lines +=
				"<div data-i18n-user=\"\">" + Rml::StringUtilities::EncodeRml(warning.get<std::string>()) + "</div>";
		// The dialog that opened the project may still be closing.
		m_shell.post(
			// NOLINTNEXTLINE(bugprone-exception-escape): only MSVC's std::string; out of memory only
			[this, lines]
			{
				if (const Window* main = mainWindow(); main != nullptr)
					openDialog(
						main->id(), "load-warnings.rml",
						[lines](Rml::ElementDocument* dialog)
						{
							if (Rml::Element* list =
									dialog != nullptr ? dialog->GetElementById("load-warnings-list") : nullptr)
								list->SetInnerRML(lines);
						},
						[](Rml::ElementDocument&, const std::string&) {});
			});
	}

	std::function<void(const engine::Result&)> ProjectFiles::reportFailure(Window& window)
	{
		return [this, id = window.id()](const engine::Result& result)
		{
			if (!result.ok())
				showError(id, result.error);
			else if (const std::string missing = missingMedia(m_strings, result.value); !missing.empty())
				showNotice(id, "notices.missingMedia", missing, true);
		};
	}

	void ProjectFiles::showError(WindowId window, const std::string& error, std::function<void()> then)
	{
		logging::warning("Project handling: {}", error);
		openError(window, error, false, 0, std::move(then));
	}

	void ProjectFiles::showNotice(WindowId window, const std::string& titleId, const std::string& message, bool markup)
	{
		// The dialog that asked may still be closing.
		m_shell.post(
			// NOLINTNEXTLINE(bugprone-exception-escape): only MSVC's std::string; out of memory only
			[this, window, title = m_strings.text(titleId), message, markup]
			{
				openDialog(
					window, g_errorDialog,
					// NOLINTNEXTLINE(bugprone-exception-escape): only MSVC's std::string; out of memory only
					[title, message, markup](Rml::ElementDocument* dialog)
					{
						if (dialog == nullptr)
							return;
						if (Rml::Element* heading = dialog->GetElementById("project-error-title"))
						{
							heading->SetInnerRML(Rml::StringUtilities::EncodeRml(title));
						}
						if (Rml::Element* text = dialog->GetElementById("project-error-message"))
							text->SetInnerRML(markup ? message : Rml::StringUtilities::EncodeRml(message));
					},
					[](Rml::ElementDocument&, const std::string&) {});
			});
	}

	void ProjectFiles::recordingProblem(const std::string& message)
	{
		const auto show = [this](Rml::Element* dialog)
		{
			if (Rml::Element* text = dialog != nullptr ? dialog->GetElementById("project-error-message") : nullptr)
				text->SetInnerRML(Rml::StringUtilities::EncodeRml(m_recordingProblems));
		};
		const Window* main = mainWindow();
		if (main == nullptr)
			return;
		const bool first = m_recordingProblems.empty();
		m_recordingProblems += (first ? "" : "\n") + message;
		if (!first)
		{
			show(m_recordingNotice.get()); // or it is still to open
			return;
		}
		const auto read = [this]
		{
			m_recordingProblems.clear();
			for (const std::function<void()>& next : std::exchange(m_afterRecordingNotice, {}))
				next();
		};
		// The dialog that asked may still be closing.
		m_shell.post(
			[this, window = main->id(), show, read]
			{
				openDialog(
					window, g_errorDialog,
					[this, show, read](Rml::ElementDocument* dialog)
					{
						if (dialog == nullptr)
						{
							read();
							return;
						}
						m_recordingNotice = dialog->GetObserverPtr();
						if (Rml::Element* heading = dialog->GetElementById("project-error-title"))
							heading->SetInnerRML(Rml::StringUtilities::EncodeRml(m_strings.text("notices.recording")));
						show(dialog);
					},
					[read](Rml::ElementDocument&, const std::string&) { read(); });
			});
	}

	void ProjectFiles::openError(
		WindowId window, const std::string& error, bool autoSave, uint64_t failure, std::function<void()> then)
	{
		// The dialog that asked may still be closing.
		m_shell.post(
			// NOLINTNEXTLINE(bugprone-exception-escape): only MSVC's std::string; out of memory only
			[this, window, error, autoSave, failure, then = std::move(then), worked = m_autoSaveWorked]
			{
				if (autoSave && worked != m_autoSaveWorked)
					return; // an auto save succeeded or the project was saved or opened since it failed
				// An error that waited for a dialog opens a step after the dialog closed, which may be after a newer
				// failure's error opened (#859).
				if (autoSave && failure != m_autoSaveFailures)
					return;
				const Window* showing = m_shell.find(window);
				// A failed auto save's error doesn't open over another modal dialog, such as the fade editor, which the
				// user works in: it waits until that closed. The project dialog that is open (m_dialog) is left to
				// openDialog, where an auto save's error makes way or else shows at the next failure.
				if (autoSave && showing != nullptr && otherModalOpen(showing->context(), m_dialog.get()))
				{
					waitForDialogs(showing->context(), window, error, failure);
					return;
				}
				// Any other error waits for the project dialog that is open.
				openDialog(
					window, g_errorDialog,
					[this, error, autoSave, then](Rml::ElementDocument* dialog)
					{
						if (dialog == nullptr) // an auto save's error shows at the next failure instead
						{
							if (then)
								then();
							return;
						}
						if (Rml::Element* message = dialog->GetElementById("project-error-message"))
							message->SetInnerRML(Rml::StringUtilities::EncodeRml(error));
						if (autoSave)
						{
							m_autoSaveFailureShown = true;
							m_autoSaveErrorOpen = true;
							dropWaitingError(); // an older one
						}
					},
					[this, autoSave, then](Rml::ElementDocument&, const std::string& result)
					{
						// Shown again at the next failure if another dialog took its place.
						if (autoSave && result == g_replaced)
							m_autoSaveFailureShown = false;
						if (then)
							then();
						else if (!autoSave)
							projectKept(); // the error may be that the start screen's project didn't open
					},
					!autoSave);
			});
	}

	void ProjectFiles::waitForDialogs(
		Rml::Context& context, WindowId window, const std::string& error, uint64_t failure)
	{
		dropWaitingError();
		m_waitingError = WaitingError{window, error, failure};
		for (int i = 0; i < context.GetNumDocuments(); ++i)
		{
			Rml::ElementDocument* document = context.GetDocument(i);
			if (document == m_dialog.get() || !document->IsModal())
				continue;
			document->AddEventListener(Rml::EventId::Hide, this);
			document->AddEventListener(Rml::EventId::Unload, this);
			m_keptAwayBy.push_back(document->GetObserverPtr());
		}
	}

	void ProjectFiles::showWaitingError()
	{
		if (!m_waitingError)
			return;
		const WaitingError waiting = std::move(*m_waitingError);
		dropWaitingError();
		openError(waiting.window, waiting.error, true, waiting.failure);
	}

	void ProjectFiles::autoSaveWorks()
	{
		++m_autoSaveWorked;
		dropWaitingError();
	}

	void ProjectFiles::dropWaitingError()
	{
		m_waitingError.reset();
		for (const Rml::ObserverPtr<Rml::Element>& dialog : m_keptAwayBy)
			if (Rml::Element* document = dialog.get())
			{
				document->RemoveEventListener(Rml::EventId::Hide, this);
				document->RemoveEventListener(Rml::EventId::Unload, this);
			}
		m_keptAwayBy.clear();
	}

	void ProjectFiles::closeDialog(const std::string& result)
	{
		// As its buttons close it, so that it closes once (ui::closeDialog).
		if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_dialog.get()))
			ui::closeDialog(*dialog, result);
	}

	Window* ProjectFiles::mainWindow()
	{
		for (Window* window : m_shell.windows())
			if (window->main())
				return window;
		return nullptr;
	}

	void ProjectFiles::autoSaveFailed(const Json& failure)
	{
		// The engine logged the failure already, if it was new.
		if (!failure.value("repeated", false))
			m_autoSaveFailureShown = false;
		if (m_autoSaveFailureShown)
			return;
		++m_autoSaveFailures;
		if (const Window* main = mainWindow(); main != nullptr)
			openError(main->id(), "The project can't be auto saved: " + failure.at("error").get<std::string>(), true,
				m_autoSaveFailures);
	}

	void ProjectFiles::unlessUnsaved(
		Window& window, std::function<void()> action, std::function<void(Rml::ElementDocument*)> asked)
	{
		endTyping(m_shell); // a note being typed is a change too
		m_binding.send("recording.finish", Json::object(),
			[this, question = ++m_questions, id = window.id(), action = std::move(action), asked = std::move(asked)](
				const engine::Result& recording)
			{
				if (!recording.ok())
				{
					// Lock Record: the user stops or unlocks it first. The project stays open.
					if (asked)
						asked(nullptr);
					m_shell.raise(id);
					showError(id,
						recording.error.find("locked") != std::string::npos ? m_strings.text("files.recordingLocked")
																			: recording.error);
					return;
				}
				if (!recording.value.at("finished").get<bool>())
					recordingProblem(m_strings.text("files.recordingUnfinished"));
				const auto ask = [this, question, id, action, asked] { askUnsaved(question, id, action, asked); };
				if (m_recordingProblems.empty())
					ask();
				else
					m_afterRecordingNotice.emplace_back(ask);
			});
	}

	void ProjectFiles::askUnsaved(
		uint64_t question, WindowId id, std::function<void()> action, std::function<void(Rml::ElementDocument*)> asked)
	{
		m_binding.send("project.revision", Json::object(),
			[this, question, id, action = std::move(action), asked = std::move(asked)](const engine::Result& result)
			{
				if (!result.ok() || !result.value.at("modified").get<bool>())
				{
					if (!m_recordingProblems.empty())
					{
						// recording.add, which ran after recording.finish, refused a take, such as a locked track's:
						// the user reads that before the action closes the project, which is asked about again then.
						m_afterRecordingNotice.emplace_back(
							[this, question, id, action, asked] { askUnsaved(question, id, action, asked); });
						return;
					}
					if (asked)
						asked(nullptr);
					action();
					return;
				}
				// The dialog that asked may still be closing. The question waits for a project dialog that is open.
				m_shell.post(
					[this, question, id, action, asked]
					{
						if (question != m_questions)
						{
							// A newer question came, such as a quit's while this one was still coming: this one
							// doesn't open, and its action doesn't run (#985).
							if (asked)
								asked(nullptr);
							return;
						}
						openDialog(
							id, "discard-changes.rml",
							[this, action, asked](Rml::ElementDocument* opened)
							{
								if (opened == nullptr)
								{
									if (asked)
										asked(nullptr);
									return;
								}
								// asked hears of the question as it shows, not once the engine answered the second
								// look below: the user can answer it meanwhile, and a quit request after that Cancel
								// asks again instead of finding the quit question still coming (#1454).
								if (asked)
									asked(opened);
								// The question may have waited: the project can have been saved meanwhile, so ask
								// the engine again now that it opens, and run the action at once if there is nothing
								// left to discard (#985).
								const Rml::ObserverPtr<Rml::Element> shown = opened->GetObserverPtr();
								m_binding.send("project.revision", Json::object(),
									[this, shown, action](const engine::Result& result)
									{
										auto* opened = dynamic_cast<Rml::ElementDocument*>(shown.get());
										// answered or gone with its window while the engine was asked
										if (opened == nullptr || opened != m_dialog.get())
											return;
										if (result.ok() && !result.value.at("modified").get<bool>())
										{
											ui::closeDialog(*opened, "cancel");
											action();
										}
									});
							},
							[this, id, action](Rml::ElementDocument&, const std::string& answer)
							{
								if (answer == "ok")
									discardProject(id, action);
								else
									projectKept();
							});
					});
			});
	}

	void ProjectFiles::commandUnlessUnsaved(Window& window, const std::string& command, engine::Json parameters)
	{
		unlessUnsaved(window, [this, command, parameters = std::move(parameters), done = reportFailure(window)]
			{ m_binding.send(command, parameters, done); });
	}

	void ProjectFiles::quit(Window& window)
	{
		// SDL follows the main window's close request with its own quit request when that is the last window, and
		// the user may ask again while the question is open: the question that is coming or open answers them all.
		// A question that was answered, or went with its window, is no longer the open dialog: the request asks again.
		if (m_quitting)
			return;
		if (m_quitQuestion.get() != nullptr && m_quitQuestion.get() == m_dialog.get())
		{
			// The request seems ignored when the question is in a window that is minimized, behind others or on
			// another monitor: bring it to the front (#615, #688).
			m_shell.raise(m_quitQuestionWindow);
			return;
		}
		// A dialog that is open, such as the start screen, would keep the question from opening: quitting cancels it,
		// and a dialog that the start screen's menu opened doesn't open the start screen again (reopenStartScreen).
		m_quitting = true;
		closeDialog("cancel");
		// The questions and start screens that wait for it go too, so that the quit question is next instead of one
		// of them: their asked hears that they won't open, and an error stays, as what it says may bear on the
		// answer (#985).
		for (auto waiting = m_waitingDialogs.begin(); waiting != m_waitingDialogs.end();)
		{
			if (waiting->error)
			{
				++waiting;
				continue;
			}
			if (waiting->shown)
				waiting->shown(nullptr);
			waiting = m_waitingDialogs.erase(waiting);
		}
		m_startScreenComing = false;
		m_quitting = true; // again: the asked of a question that went may have cleared it
		// Quitting closes every window, so it waits until the event that asked for it is done with them.
		unlessUnsaved(
			window, [this] { m_shell.post([this] { m_shell.quit(); }); },
			[this, id = window.id()](Rml::ElementDocument* question)
			{
				m_quitting = false;
				m_quitQuestion = question != nullptr ? question->GetObserverPtr() : Rml::ObserverPtr<Rml::Element>();
				m_quitQuestionWindow = id;
				// A quit request from the OS finds the window minimized or behind others: the user sees the question.
				if (question != nullptr)
					m_shell.raise(id);
			});
	}

	void ProjectFiles::quitOnSignal()
	{
		// SIGINT and SIGTERM don't wait for an answer: nobody may be there to give one (OS shutdown, a service
		// manager). A copy of unsaved changes goes into an auto save, never over the project file, and GNUbase quits.
		if (m_signalQuitting)
			return;
		m_signalQuitting = true;
		endTyping(m_shell);
		m_binding.send("recording.finish", {{"confirmed", true}},
			[this](const engine::Result&)
			{
				m_binding.send("project.autoSave", Json::object(),
					[this](const engine::Result&) { m_shell.post([this] { m_shell.quit(); }); });
			});
	}

	void ProjectFiles::open(Window& window)
	{
		FileDialog dialog;
		dialog.title = m_strings.text("fileDialog.openProject");
		dialog.filters = projectFilters(m_strings);
		dialog.parent = window.id();
		if (!m_file.empty())
			dialog.location = std::filesystem::u8path(m_file).parent_path();
		m_shell.showFileDialog(dialog,
			[this, id = window.id()](const FileDialogResult& chosen)
			{
				Window* window = m_shell.find(id);
				if (chosen.files.empty() || window == nullptr)
				{
					projectKept();
					return;
				}
				const std::string file = chosen.files.front().u8string();
				unlessUnsaved(*window, [this, file, done = reportFailure(*window)]
					{ m_binding.send("project.load", {{"path", file}}, done); });
			});
	}

	void ProjectFiles::openFile(Window& window, const std::string& file)
	{
		unlessUnsaved(window,
			[this, file, done = reportFailure(window)] { m_binding.send("project.load", {{"path", file}}, done); });
	}

	void ProjectFiles::takeDrops()
	{
		// Before the document under the mouse gets them.
		if (const Window* main = mainWindow())
			main->context().AddEventListener(g_fileDropEvent, this, true);
	}

	void ProjectFiles::dropped(Rml::Event& event)
	{
		std::istringstream files(event.GetParameter<Rml::String>("files", ""));
		std::string project;
		for (std::string file; project.empty() && std::getline(files, file);)
			if (text::asciiLower(std::filesystem::u8path(file).extension().u8string()) == ".dawproject")
				project = file;
		if (project.empty())
			return;
		event.StopImmediatePropagation();
		if (Rml::Element* dialog = m_dialog.get())
		{
			if (dialog->GetElementById("start-screen") == nullptr)
				return;
			closeDialog(g_replaced); // not left with the open project kept (projectKept): the dropped one opens
		}
		if (Window* main = mainWindow())
			openFile(*main, project);
	}

	void ProjectFiles::closeProject(WindowId window)
	{
		m_startScreenComing = true; // before the project.reset that project.close emits
		m_binding.send("project.close", Json::object(),
			[this, window](const engine::Result& result)
			{
				if (!result.ok())
				{
					m_startScreenComing = false;
					showError(window, result.error);
					return;
				}
				// The empty project stands for no project open, as the one GNUbase started with (showStereoOutput).
				m_binding.send("project.revision", Json::object(),
					[this](const engine::Result& revision)
					{
						m_startScreenComing = false;
						if (revision.ok())
							m_startProject = revision.value.at("project");
					});
				// Open Hub When Closing Projects (reference manual p. 125).
				m_binding.send("settings.get", {{"key", "hub.openWhenClosingProjects"}},
					[this](const engine::Result& setting)
					{
						if (setting.ok() && !setting.value.at("value").get<bool>())
							return;
						// In the main window, as the window that asked may go with the project, like an editor's.
						if (Window* main = mainWindow(); main != nullptr && !m_quitting)
						{
							m_shell.raise(main->id());
							openStartScreen(*main);
						}
					});
			});
	}

	void ProjectFiles::revert(WindowId window)
	{
		m_binding.send("project.newFiles", Json::object(),
			[this, window](const engine::Result& result)
			{
				if (!result.ok())
				{
					showError(window, result.error);
					return;
				}
				const Json files = result.value.at("files");
				if (files.empty())
				{
					sendRevert(window, false, files);
					return;
				}
				askNewFiles(window, files, false,
					// NOLINTNEXTLINE(bugprone-exception-escape): only MSVC's copy of the Json; out of memory only
					[this, window, files](bool deleteThem) { sendRevert(window, deleteThem, files); });
			});
	}

	void ProjectFiles::askNewFiles(
		WindowId window, const Json& files, bool ofUnsaved, std::function<void(bool deleteThem)> answered)
	{
		openDialog(
			window, "revert-files.rml",
			// NOLINTNEXTLINE(bugprone-exception-escape): only MSVC's copy of the Json; out of memory only
			[this, files, ofUnsaved](Rml::ElementDocument* dialog)
			{
				if (dialog == nullptr)
					return;
				const auto show = [dialog](const char* id, const std::string& rml)
				{
					if (Rml::Element* element = dialog->GetElementById(id))
						element->SetInnerRML(rml);
				};
				if (ofUnsaved)
				{
					show("revert-files-title", Rml::StringUtilities::EncodeRml(m_strings.text("files.unsavedTitle")));
					show("revert-files-question",
						Rml::StringUtilities::EncodeRml(m_strings.text("files.unsavedFilesQuestion")));
				}
				std::string names;
				for (const Json& file : files)
					names += "<div data-i18n-user=\"\">" +
						Rml::StringUtilities::EncodeRml(
							std::filesystem::u8path(file.get<std::string>()).filename().u8string()) +
						"</div>";
				show("revert-files-list", names);
			},
			[this, answered = std::move(answered)](Rml::ElementDocument&, const std::string& answer)
			{
				if (answer == "delete" || answer == "keep")
					answered(answer == "delete");
				else
					projectKept();
			});
	}

	namespace
	{
		// The files that project.close or project.revert couldn't delete; empty for none.
		std::string failedFiles(const Json& result)
		{
			std::string failed;
			for (const Json& file : result.at("failed"))
				failed += (failed.empty() ? "" : ", ") + file.get<std::string>();
			return failed;
		}
	}

	void ProjectFiles::discardProject(WindowId window, const std::function<void()>& action)
	{
		if (m_newProjectFolder.empty()) // it has a file, or its recordings stay in the user's folder
		{
			action();
			return;
		}
		m_binding.send("project.newFiles", Json::object(),
			[this, window, action](const engine::Result& result)
			{
				if (!result.ok() || result.value.at("files").empty())
				{
					action();
					return;
				}
				const Json files = result.value.at("files");
				askNewFiles(window, files, true,
					// NOLINTNEXTLINE(bugprone-exception-escape): only MSVC's copy of the Json; out of memory only
					[this, window, files, action](bool deleteThem)
					{
						if (!deleteThem)
						{
							action();
							return;
						}
						// Or what action opens: nothing asks about the empty project between.
						m_startScreenComing = true;
						m_binding.send("project.close", {{"deleteNewFiles", true}, {"files", files}},
							[this, window, action](const engine::Result& closed)
							{
								m_startScreenComing = false;
								if (!closed.ok())
									showError(window, closed.error);
								else if (const std::string failed = failedFiles(closed.value); !failed.empty())
									// The project is closed. What follows, such as quitting, waits until the user saw
									// it.
									showError(window,
										"The project is closed, but these files can't be deleted: " + failed, action);
								else
									action();
							});
					});
			});
	}

	void ProjectFiles::sendRevert(WindowId window, bool deleteNewFiles, const Json& files)
	{
		// Only the files that the dialog named: what became new while it was open stays.
		m_binding.send("project.revert", {{"deleteNewFiles", deleteNewFiles}, {"files", files}},
			[this, window](const engine::Result& result)
			{
				if (!result.ok())
					showError(window, result.error);
				else if (const std::string failed = failedFiles(result.value); !failed.empty())
					showError(window, "The project is reverted, but these files can't be deleted: " + failed);
			});
	}

	void ProjectFiles::saveAs(Window& window)
	{
		endTyping(m_shell);
		FileDialog dialog;
		dialog.kind = FileDialogKind::Save;
		dialog.title = m_strings.text("fileDialog.saveProjectAs");
		dialog.filters = projectFilters(m_strings);
		dialog.parent = window.id();
		// A project opened from an auto save proposes the project file it was made of, which the OS's dialog asks
		// before it replaces.
		if (!m_file.empty())
			dialog.location = std::filesystem::u8path(m_file);
		else if (!m_autoSaveOf.empty())
			dialog.location = std::filesystem::u8path(m_autoSaveOf);
		else if (!m_newProjectFolder.empty()) // named after its project folder
			dialog.location = withProjectExtension(m_newProjectFolder / m_newProjectFolder.filename());
		else
			dialog.location = "Untitled.dawproject";
		m_shell.showFileDialog(dialog,
			[this, id = window.id(), done = reportFailure(window)](const FileDialogResult& chosen)
			{
				if (chosen.files.empty())
					return;
				const std::filesystem::path& named = chosen.files.front();
				const std::filesystem::path file = withProjectExtension(named);
				const Json save = {{"path", file.u8string()}, {"embedMedia", m_embedMedia}};
				// The dialog asked before it replaces the file it named, but not about the file that GNUbase makes of
				// that name, such as Song.dawproject for "Song." or "Song", as the dialogs of Linux check the name as
				// typed (#798).
				std::error_code error;
				if (file == named || !std::filesystem::exists(file, error))
				{
					m_binding.send("project.save", save, done);
					return;
				}
				openDialog(
					id, g_replaceFileDialog,
					// NOLINTNEXTLINE(bugprone-exception-escape): only MSVC's std::filesystem::path; out of memory only
					[this, file](Rml::ElementDocument* dialog)
					{
						if (Rml::Element* message =
								dialog != nullptr ? dialog->GetElementById("replace-file-message") : nullptr)
							message->SetInnerRML(
								localizedRml(m_strings, "files.replaceNamed", {{"name", file.filename().u8string()}}));
					},
					// NOLINTNEXTLINE(bugprone-exception-escape): only MSVC's copy of the Json; out of memory only
					[this, save, done](Rml::ElementDocument&, const std::string& result)
					{
						if (result == "ok")
							m_binding.send("project.save", save, done);
					});
			});
	}
}
