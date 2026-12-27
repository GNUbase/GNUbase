// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/mediarack.h"

#include "platform/text.h"
#include "ui/collectionmenu.h"
#include "ui/widgets.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iterator>
#include <locale>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr std::array<Rml::EventId, 7> g_events = {Rml::EventId::Click, Rml::EventId::Dblclick,
			Rml::EventId::Change, Rml::EventId::Mousedown, Rml::EventId::Dragstart, Rml::EventId::Dragend,
			Rml::EventId::Keydown};

		constexpr int g_shownFiles = 500;                 // rows; the message line says how many more there are
		constexpr int64_t g_wholeFile = int64_t{1} << 48; // audition.start stops at the file's end
		constexpr const char* g_previewSetting = "ui.mediaPreview";
		constexpr const char* g_localPreviewSetting = "transport.playbackToggleLocalPreview";
		constexpr std::array<const char*, 3> g_filterAttributes = {"category", "style", "key"};

		// The Home page's tiles and the pages they open.
		struct Tile
		{
			const char* id;
			const char* text; // in the string table
			const char* help;
		};

		constexpr std::array<Tile, 6> g_tiles = {{
			{"instruments", "mediaRack.instruments", "mediaRack.instrumentsHelp"},
			{"effects", "mediaRack.effects", "mediaRack.effectsHelp"},
			{"library", "mediaRack.library", "mediaRack.libraryHelp"},
			{"trackPresets", "mediaRack.trackPresets", "mediaRack.trackPresetsHelp"},
			{"favorites", "mediaRack.favorites", "mediaRack.favoritesHelp"},
			{"browser", "mediaRack.browser", "mediaRack.browserHelp"},
		}};

		// The class of the rack's root for a page (page-library and so on), which the style sheet shows the page's
		// controls by; the names of the pages after Home are the tiles' ids, in their order.
		std::string pageName(size_t page)
		{
			return page == 0 ? "home" : g_tiles.at(page - 1).id;
		}

		std::string encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}

		std::string number(double value, int decimals)
		{
			std::ostringstream text;
			text.imbue(std::locale::classic());
			text << std::fixed << std::setprecision(decimals) << value;
			std::string result = text.str();
			if (decimals > 0)
				result.erase(result.find_last_not_of('0') + 1);
			if (!result.empty() && result.back() == '.')
				result.pop_back();
			return result;
		}

		// E.g. "1.5 s, 120 BPM".
		std::string detail(const Json& file)
		{
			std::string text;
			if (const auto length = file.find("length"); length != file.end())
				text = number(length->get<double>(), 2) + " s";
			if (const auto tempo = file.at("attributes").find("tempo"); tempo != file.at("attributes").end())
				text += (text.empty() ? "" : ", ") + number(tempo->get<double>(), 2) + " BPM";
			return text;
		}

		MediaItem fileItem(const Json& file)
		{
			MediaItem item;
			item.id = file.at("path").get<std::string>();
			item.name = file.at("name").get<std::string>();
			item.detail = detail(file);
			item.type = file.at("type").get<std::string>();
			item.inLibrary = file.at("inLibrary").get<bool>();
			item.attributes = file.at("attributes");
			return item;
		}

		const char* className(const MediaItem& item)
		{
			switch (item.kind)
			{
			case MediaItem::Kind::File:
				return item.type == "midi" ? "midi" : "audio";
			case MediaItem::Kind::Instrument:
				return "instrument";
			case MediaItem::Kind::Effect:
				return "effect";
			case MediaItem::Kind::TrackPreset:
				return "preset";
			default:
				return "folder";
			}
		}

		void setAttribute(Rml::Element* element, const char* attribute, bool on)
		{
			if (element == nullptr || element->HasAttribute(attribute) == on)
				return;
			if (on)
				element->SetAttribute(attribute, "");
			else
				element->RemoveAttribute(attribute);
		}

		// The row's index in the list, or none.
		std::optional<size_t> rowOf(const Rml::Element* element)
		{
			for (; element != nullptr && element->GetId() != "media-list"; element = element->GetParentNode())
				if (element->GetTagName() == "listitem")
					return static_cast<size_t>(element->GetAttribute<int>("value", 0));
			return std::nullopt;
		}

		// The button that was clicked, whose icon may be the target.
		const Rml::Element* buttonOf(const Rml::Element* element)
		{
			while (element != nullptr && element->GetTagName() != "button" && element->GetTagName() != "menuitem")
				element = element->GetParentNode();
			return element;
		}
	}

	MediaRack::MediaRack(EngineBinding& binding, const StringTable& strings, Rml::Element& element, Actions actions)
		: m_binding(binding), m_strings(strings), m_actions(std::move(actions))
	{
		const auto text = [this](const char* id) { return encode(m_strings.text(id)); };
		const auto button = [&text](const char* id, const char* label, const char* attributes = "")
		{ return std::string(R"(<button id=")") + id + R"(" )" + attributes + ">" + text(label) + "</button>"; };
		const auto icon = [&text](const char* id, const char* title, const char* file, const char* attributes)
		{
			return std::string(R"(<button id=")") + id + R"(" class="icon-only" )" + attributes + R"( title=")" +
				text(title) + R"("><svg class="icon" src="../icons/)" + file + R"("/></button>)";
		};
		std::string rml =
			R"(<div id="media-rack" class="media-rack" focuszone="media" help-link="media-rack.md" help=")" +
			text("mediaRack.help") + R"("><div class="toolbar">)" + button("media-back", "mediaRack.back") +
			button("media-up", "mediaRack.up") + button("media-home", "mediaRack.home") +
			R"(<span id="media-place" class="media-place" data-i18n-user=""/></div>)"
			R"(<div class="toolbar"><input type="text" id="media-search" placeholder=")" +
			text("mediaRack.search") + R"(" title=")" + text("mediaRack.searchTip") + R"("/>)" +
			icon("media-search-reset", "mediaRack.resetSearch", "general-close.svg", "") +
			button("media-results", "mediaRack.showAll") +
			R"(</div><div class="toolbar media-filters">)"
			R"(<select id="media-type" title=")" +
			text("mediaRack.types") + R"("/>)";
		for (const char* attribute : g_filterAttributes)
			rml += std::string(R"(<select class="media-filter" id="media-filter-)") + attribute + R"(" attribute=")" +
				attribute + R"(" title=")" + text((std::string("mediaRack.") + attribute).c_str()) + R"("/>)";
		rml += button("media-filter-reset", "mediaRack.resetFilter") + R"(</div><div class="toolbar media-folders">)" +
			button("media-add-favorite", "mediaRack.addFavorite") +
			button("media-scan", "mediaRack.scan", R"(type="toggle")") + button("media-rescan", "mediaRack.rescan") +
			R"(</div><div id="media-message" class="media-message"/><div id="media-tiles" class="media-tiles"/>)"
			R"(<listview id="media-list" class="media-list" multiple contextmenu="media-list-menu"/>)"
			R"(<div class="toolbar media-previewer">)" +
			icon("media-play", "mediaRack.preview", "transport-play.svg", "") +
			icon("media-loop", "mediaRack.loop", "transport-loop.svg", R"(type="toggle")") +
			R"(<slider id="media-level" min="0" max="1" default="1" value="1" title=")" + text("mediaRack.level") +
			R"("/>)" + button("media-auto-play", "mediaRack.autoPlay", R"(type="toggle")") + "</div></div>";
		element.SetInnerRML(rml);
		Rml::Element* root = element.GetFirstChild();
		m_root = root->GetObserverPtr();
		for (const Rml::EventId id : g_events)
			root->AddEventListener(id, this);
		// The menus go into the document's body, as menus must (docs/features/widgets.md).
		if (Rml::ElementDocument* document = element.GetOwnerDocument())
		{
			const auto menu = [this, document](const std::string& items)
			{
				const Rml::ElementPtr holder = document->CreateElement("div");
				holder->SetInnerRML(items);
				Rml::Element* added = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
				added->AddEventListener(Rml::EventId::Click, this);
				return added->GetObserverPtr();
			};
			m_menu = menu(R"(<menu id="media-list-menu"><menuitem id="media-insert">)" + text("mediaRack.insert") +
				R"(</menuitem><menuitem id="media-edit-attributes">)" + text("mediaRack.editAttributes") +
				"</menuitem></menu>");
			m_tileMenu = menu(R"(<menu id="media-favorite-menu"><menuitem id="media-remove-favorite">)" +
				text("mediaRack.removeFavorite") + "</menuitem></menu>");
		}

		m_subscriptions.push_back(binding.on("mediaLibrary.changed",
			[this](const engine::Event&)
			{
				if (m_place.page == Page::Library || m_place.page == Page::Favorites || m_place.page == Page::Browser)
					refresh();
			}));
		m_subscriptions.push_back(binding.on("plugins.changed",
			[this](const engine::Event&)
			{
				if (m_place.page == Page::Instruments || m_place.page == Page::Effects)
					refresh();
			}));
		m_subscriptions.push_back(binding.on("audition.changed",
			[this](const engine::Event& event)
			{
				m_previewing =
					event.data.at("mode") == "play" ? event.data.value("file", std::string()) : std::string();
				showPreview();
			}));
		m_subscriptions.push_back(binding.on("job.finished",
			[this](const engine::Event& event)
			{
				const Json& job = event.data.at("job");
				if (job.at("kind") != "mediaLibrary.scan")
					return;
				if (job.at("state") == "failed")
					showMessage(job.at("error").get<std::string>(), true);
				else if (m_place.page != Page::Library)
					showMessage("", false);
				if (job.at("state") == "cancelled")
					refresh(); // no mediaLibrary.changed comes to replace the message
			}));
		m_subscriptions.push_back(binding.on("job.started",
			[this](const engine::Event& event)
			{
				if (event.data.at("job").at("kind") == "mediaLibrary.scan")
					showMessage(m_strings.text("mediaRack.scanning"), false);
			}));
		const auto takePreview = [this](const Json& value)
		{
			// Older than the previewer's own changes on their way: it would set them back until their events come.
			if (m_savesSent != 0)
				return;
			m_loop = value.value("loop", false);
			m_autoPlay = value.value("autoPlay", false);
			m_level = value.value("level", 1.0);
			showPreview();
		};
		m_subscriptions.push_back(binding.on("settings.changed",
			[this, takePreview](const engine::Event& event)
			{
				const Json& values = event.data.at("values");
				if (const auto preview = values.find(g_previewSetting); preview != values.end())
					takePreview(*preview);
				if (const auto local = values.find(g_localPreviewSetting); local != values.end())
					m_localPreview = local->get<bool>();
			}));
		m_binding.send("settings.get", {{"key", g_localPreviewSetting}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					m_localPreview = result.value.at("value").get<bool>();
			});
		m_binding.send("settings.get", {{"key", g_previewSetting}},
			[takePreview, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					takePreview(result.value.at("value"));
			});
		showPreview();
		go(Place(), false);
	}

	MediaRack::~MediaRack()
	{
		if (!m_previewing.empty())
			m_binding.send("audition.stop");
		for (const auto& menu : {m_menu, m_tileMenu})
			if (menu)
			{
				menu->RemoveEventListener(Rml::EventId::Click, this);
				if (Rml::Element* parent = menu->GetParentNode())
					parent->RemoveChild(menu.get());
			}
		if (!m_root)
			return;
		for (const Rml::EventId id : g_events)
			m_root->RemoveEventListener(id, this);
	}

	void MediaRack::ProcessEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		if (target == nullptr || !m_root)
			return;
		const std::optional<size_t> row = rowOf(target);
		if (event == Rml::EventId::Click)
		{
			if (const Rml::Element* button = buttonOf(target); button != nullptr && !button->HasAttribute("disabled"))
				clicked(*button, button->GetId());
			else if (row && *row < m_items.size() && m_items[*row].kind == MediaItem::Kind::Folder)
				showPreview(); // its scan button is for the folder selected
		}
		else if (event == Rml::EventId::Change)
		{
			changed(event, *target);
		}
		else if (event == Rml::EventId::Dblclick)
		{
			if (row && *row < m_items.size())
				open(MediaItem(m_items[*row]));
		}
		else if (event == Rml::EventId::Keydown)
		{
			const auto key = static_cast<Rml::Input::KeyIdentifier>(event.GetParameter<int>("key_identifier", 0));
			const bool modified = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0 ||
				event.GetParameter("alt_key", 0) != 0 || event.GetParameter("shift_key", 0) != 0;
			const std::string tag = target->GetTagName();
			if (modified || tag == "input" || tag == "select" || tag == "button")
				return;
			const std::vector<MediaItem> items = selected();
			if (items.empty())
				return;
			if (key == Rml::Input::KI_SPACE && m_localPreview && items.front().type == "audio")
			{
				event.StopPropagation();
				if (m_previewing == items.front().id)
					stopPreview();
				else
					preview();
			}
			else if (key == Rml::Input::KI_RETURN)
			{
				event.StopPropagation();
				if (std::all_of(items.begin(), items.end(),
						[](const MediaItem& item) { return item.kind == MediaItem::Kind::Folder; }))
					open(items.front());
				else
					m_actions.insert(items);
			}
		}
		else if (event == Rml::EventId::Mousedown)
		{
			m_dragged.clear();
			for (const Rml::Element* tile = target; tile != nullptr && tile != m_root.get();
				tile = tile->GetParentNode())
				if (tile->HasAttribute("folder"))
					m_menuFolder = tile->GetAttribute<Rml::String>("folder", "");
			if (!row || *row >= m_items.size())
				return;
			// The selected rows if the mouse went down on one of them.
			const std::vector<MediaItem> chosen = selected();
			const MediaItem& pressed = m_items[*row];
			if (std::any_of(
					chosen.begin(), chosen.end(), [&pressed](const MediaItem& item) { return item.id == pressed.id; }))
			{
				m_dragged = chosen;
			}
			else
			{
				m_dragged = {pressed};
				// The context menu works on the selection, and the list selects on a left click only: a right click
				// on a row that isn't selected selects it alone.
				if (event.GetParameter<int>("button", 0) == 1)
				{
					if (Rml::Element* list = m_root->GetElementById("media-list"))
						list->SetAttribute("value", std::to_string(*row));
					showPreview();
				}
			}
			m_dragged.erase(std::remove_if(m_dragged.begin(), m_dragged.end(),
								[](const MediaItem& item) { return item.kind == MediaItem::Kind::Folder; }),
				m_dragged.end());
		}
		else if (event == Rml::EventId::Dragstart)
		{
			m_dragStarted = row && !m_dragged.empty();
		}
		else if (event == Rml::EventId::Dragend && m_dragStarted)
		{
			m_dragStarted = false;
			m_actions.drop(
				m_dragged, event.GetParameter<float>("mouse_x", 0.0F), event.GetParameter<float>("mouse_y", 0.0F));
		}
	}

	void MediaRack::clicked(const Rml::Element& target, const std::string& id)
	{
		if (target.HasAttribute("page"))
		{
			const auto page = target.GetAttribute<int>("page", 0);
			go({static_cast<Page>(page), {}, m_strings.text(g_tiles.at(static_cast<size_t>(page) - 1).text)});
		}
		else if (target.HasAttribute("folder"))
		{
			const auto folder = target.GetAttribute<Rml::String>("folder", "");
			for (const MediaItem& favorite : m_favorites)
				if (favorite.id == folder)
				{
					go({Page::Library, folder, favorite.name});
					break;
				}
		}
		else if (id == "media-back")
		{
			back();
		}
		else if (id == "media-home")
		{
			go(Place());
		}
		else if (id == "media-up")
		{
			// The folder around the one shown is the engine's to know: mediaLibrary.browse named it.
			const auto parent = m_root->GetAttribute<Rml::String>("parent", "");
			go({Page::Browser, parent, parent.empty() ? m_strings.text("mediaRack.browser") : parent});
		}
		else if (id == "media-results")
		{
			go({Page::Library, {}, m_strings.text("mediaRack.library")});
		}
		else if (id == "media-search-reset")
		{
			m_search.clear();
			if (Rml::Element* field = m_root->GetElementById("media-search"))
				field->SetAttribute("value", "");
			refresh();
		}
		else if (id == "media-filter-reset")
		{
			m_filters.clear();
			m_type.clear();
			refresh();
		}
		else if (id == "media-add-favorite")
		{
			const std::string folder = browsedFolder().id;
			if (!folder.empty())
				send("mediaLibrary.addFavorite", {{"folder", folder}});
			else
				m_actions.chooseFolder(
					[this, alive = std::weak_ptr<bool>(m_alive)](const std::string& chosen)
					{
						if (!alive.expired())
							send("mediaLibrary.addFavorite", {{"folder", chosen}});
					});
		}
		else if (id == "media-rescan")
		{
			send("mediaLibrary.scan", Json::object());
		}
		else if (id == "media-play")
		{
			if (m_previewing.empty())
				preview();
			else
				stopPreview();
		}
		else if (id == "media-insert")
		{
			if (const std::vector<MediaItem> items = selected(); !items.empty())
				m_actions.insert(items);
		}
		else if (id == "media-edit-attributes")
		{
			std::vector<MediaItem> items = selected();
			items.erase(
				std::remove_if(items.begin(), items.end(), [](const MediaItem& item) { return !item.inLibrary; }),
				items.end());
			if (items.empty())
				showMessage(m_strings.text("mediaRack.notInLibrary"), false);
			else
				m_actions.editAttributes(items);
		}
		else if (id == "media-remove-favorite")
		{
			send("mediaLibrary.removeFavorite", {{"folder", m_menuFolder}});
		}
	}

	void MediaRack::changed(Rml::Event& event, const Rml::Element& target)
	{
		const std::string& id = target.GetId();
		if (id == "media-search")
		{
			m_search = event.GetParameter<Rml::String>("value", "");
			// From the pages without rows of their own, the search is for the library's files.
			if (!m_search.empty() && (m_place.page == Page::Home || m_place.page == Page::Favorites))
				go({Page::Library, {}, m_strings.text("mediaRack.library")});
			else
				refresh();
		}
		else if (id == "media-type")
		{
			if (const auto value = event.GetParameter<Rml::String>("value", ""); value != m_type)
			{
				m_type = value;
				refresh();
			}
		}
		else if (target.HasAttribute("attribute"))
		{
			const auto attribute = target.GetAttribute<Rml::String>("attribute", "");
			const auto value = event.GetParameter<Rml::String>("value", "");
			const auto old = m_filters.find(attribute);
			if (value == (old == m_filters.end() ? std::string() : old->second))
				return;
			if (value.empty())
				m_filters.erase(attribute);
			else
				m_filters[attribute] = value;
			refresh();
		}
		else if (id == "media-scan")
		{
			if (const std::string folder = browsedFolder().id; !folder.empty())
				send(event.GetParameter("value", false) ? "mediaLibrary.scan" : "mediaLibrary.removeFolder",
					{{"folder", folder}});
		}
		else if (id == "media-loop")
		{
			m_loop = event.GetParameter("value", false);
			savePreview();
			if (!m_previewing.empty())
				play(m_previewing);
		}
		else if (id == "media-auto-play")
		{
			m_autoPlay = event.GetParameter("value", false);
			savePreview();
		}
		else if (id == "media-level")
		{
			m_level = std::clamp(static_cast<double>(event.GetParameter<float>("value", 1.0F)), 0.0, 1.0);
			savePreview();
		}
		else if (id == "media-list")
		{
			showPreview();
			const std::vector<MediaItem> items = selected();
			if (m_autoPlay && items.size() == 1 && items.front().type == "audio" && items.front().id != m_previewing)
				preview();
		}
	}

	void MediaRack::go(Place place, bool remember)
	{
		if (remember)
			m_back.push_back(m_place);
		// A search and filters stay for the results; they'd hide most of another page.
		if (place.page != Page::Library)
		{
			m_search.clear();
			m_filters.clear();
			m_type.clear();
			if (Rml::Element* field = m_root ? m_root->GetElementById("media-search") : nullptr)
				field->SetAttribute("value", "");
		}
		m_place = std::move(place);
		showPlace();
		refresh();
	}

	void MediaRack::back()
	{
		if (m_back.empty())
			return;
		Place place = std::move(m_back.back());
		m_back.pop_back();
		go(std::move(place), false);
	}

	void MediaRack::ask(const std::string& command, const Json& parameters, std::function<void(const Json& value)> show)
	{
		m_binding.send(command, parameters,
			[this, alive = std::weak_ptr<bool>(m_alive), asked = ++m_asked, show = std::move(show)](
				const engine::Result& result)
			{
				if (alive.expired() || asked != m_asked)
					return;
				if (result.ok())
				{
					show(result.value);
					return;
				}
				showItems({}, 0);
				showMessage(result.error, true);
			});
	}

	void MediaRack::refresh()
	{
		switch (m_place.page)
		{
		case Page::Home:
			++m_asked; // an answer still on its way isn't for this page
			showTiles();
			break;
		case Page::Instruments:
		case Page::Effects:
			ask("plugins.get", Json::object(), [this](const Json& plugins) { showPlugins(plugins); });
			break;
		case Page::TrackPresets:
			ask("track.presets", Json::object(),
				[this](const Json& result)
				{
					std::vector<MediaItem> items;
					for (const Json& preset : result.at("presets"))
					{
						MediaItem item;
						item.kind = MediaItem::Kind::TrackPreset;
						item.id = item.name = preset.at("name").get<std::string>();
						items.push_back(std::move(item));
					}
					items = named(std::move(items));
					const size_t total = items.size();
					showItems(std::move(items), total);
				});
			break;
		case Page::Favorites:
			ask("mediaLibrary.get", Json::object(), [this](const Json& library) { showFavorites(library); });
			break;
		case Page::Browser:
		{
			Json parameters = {{"text", m_search}, {"limit", g_shownFiles}};
			if (!m_place.folder.empty())
				parameters["folder"] = m_place.folder;
			ask("mediaLibrary.browse", parameters, [this](const Json& folder) { showFolder(folder); });
			break;
		}
		case Page::Library:
		{
			Json parameters = {
				{"text", m_search}, {"limit", g_shownFiles}, {"count", g_filterAttributes}, {"filters", Json::array()}};
			if (!m_place.folder.empty())
				parameters["folder"] = m_place.folder;
			if (!m_type.empty())
				parameters["types"] = Json::array({m_type});
			for (const auto& [attribute, value] : m_filters)
				parameters["filters"].push_back({{"attribute", attribute}, {"values", Json::array({value})}});
			ask("mediaLibrary.search", parameters, [this](const Json& found) { showSearch(found); });
			break;
		}
		}
	}

	void MediaRack::showSearch(const Json& found)
	{
		if (!m_root)
			return;
		if (Rml::Element* types = m_root->GetElementById("media-type"))
			widgets::fill(*types,
				{{"", m_strings.text("mediaRack.allTypes")}, {"audio", m_strings.text("mediaRack.audioFiles")},
					{"midi", m_strings.text("mediaRack.midiFiles")}},
				m_type);
		for (const char* attribute : g_filterAttributes)
		{
			Rml::Element* list = m_root->GetElementById(std::string("media-filter-") + attribute);
			if (list == nullptr)
				continue;
			const auto chosen = m_filters.find(attribute);
			const std::string value = chosen == m_filters.end() ? std::string() : chosen->second;
			widgets::Options options = {{"", m_strings.text(std::string("mediaRack.") + attribute)}};
			for (const Json& each : found.at("counts").at(attribute))
			{
				const auto text = each.at("value").get<std::string>();
				options.emplace_back(text, text + " (" + std::to_string(each.at("count").get<int>()) + ")");
			}
			// A value that no file has any more stays chosen, so that the list shows why nothing does.
			if (std::none_of(
					options.begin(), options.end(), [&value](const auto& each) { return each.first == value; }))
				options.emplace_back(value, value);
			widgets::fill(*list, options, value);
			widgets::markUserOptions(*list);
		}
		std::vector<MediaItem> items;
		for (const Json& file : found.at("files"))
			items.push_back(fileItem(file));
		showItems(std::move(items), found.at("total").get<size_t>());
	}

	void MediaRack::showFolder(const Json& folder)
	{
		if (!m_root)
			return;
		m_root->SetAttribute("parent", folder.at("parent").is_null() ? "" : folder.at("parent").get<std::string>());
		std::vector<MediaItem> items;
		for (const Json& each : folder.at("folders"))
		{
			MediaItem item;
			item.kind = MediaItem::Kind::Folder;
			item.id = each.at("path").get<std::string>();
			item.name = each.at("name").get<std::string>();
			item.scanned = each.at("scanned").get<bool>();
			item.within = each.at("within").get<bool>();
			items.push_back(std::move(item));
		}
		for (const Json& file : folder.at("files"))
			items.push_back(fileItem(file));
		m_shownFolder.scanned = folder.at("scanned").get<bool>();
		m_shownFolder.within = folder.at("within").get<bool>();
		const size_t total = folder.at("folders").size() + folder.at("total").get<size_t>();
		showItems(std::move(items), total);
	}

	void MediaRack::showPlugins(const Json& plugins)
	{
		// What the plugin selectors offer: the active collection's plugins that aren't hidden or on the blocklist
		// (docs/features/plugin-manager.md).
		const bool instruments = m_place.page == Page::Instruments;
		const char* kind = instruments ? "instrument" : "effect";
		const Json& active = plugins.at("collections").at(kind).at("activeCollection");
		const std::string builtin = "builtin:";
		std::vector<MediaItem> items;
		for (const Json& plugin : plugins.at("plugins"))
		{
			const Json& in = plugin.at("collections");
			if (plugin.at("kind") != kind || plugin.at("hidden") == true || plugin.at("blocklisted") == true ||
				std::find(in.begin(), in.end(), active) == in.end())
				continue;
			MediaItem item;
			item.kind = instruments ? MediaItem::Kind::Instrument : MediaItem::Kind::Effect;
			item.id = plugin.at("id").get<std::string>();
			if (instruments && item.id.rfind(builtin, 0) == 0)
				item.id.erase(0, builtin.size());
			item.name = plugin.at("name").get<std::string>();
			// The format before the vendor: a plugin installed in several formats is in the list once for each (#3165).
			const auto vendor = plugin.value("vendor", std::string());
			item.detail = pluginFormatName(m_strings, plugin.value("format", std::string()));
			item.detail += (item.detail.empty() || vendor.empty() ? "" : ", ") + vendor;
			items.push_back(std::move(item));
		}
		std::sort(items.begin(), items.end(),
			[](const MediaItem& a, const MediaItem& b) { return text::asciiLower(a.name) < text::asciiLower(b.name); });
		items = named(std::move(items));
		const size_t total = items.size();
		showItems(std::move(items), total);
	}

	void MediaRack::showFavorites(const Json& library)
	{
		m_favorites.clear();
		for (const Json& favorite : library.at("favorites"))
		{
			MediaItem item;
			item.kind = MediaItem::Kind::Folder;
			item.id = favorite.at("folder").get<std::string>();
			item.name = favorite.at("name").get<std::string>();
			m_favorites.push_back(std::move(item));
		}
		showTiles();
	}

	std::vector<MediaItem> MediaRack::named(std::vector<MediaItem> items) const
	{
		const std::string search = text::asciiLower(m_search);
		items.erase(std::remove_if(items.begin(), items.end(), [&search](const MediaItem& item)
						{ return text::asciiLower(item.name).find(search) == std::string::npos; }),
			items.end());
		return items;
	}

	void MediaRack::showTiles()
	{
		Rml::Element* tiles = m_root ? m_root->GetElementById("media-tiles") : nullptr;
		if (tiles == nullptr)
			return;
		std::string rml;
		if (m_place.page == Page::Home)
			for (size_t i = 0; i < g_tiles.size(); ++i)
				rml += R"(<button class="media-tile" id="media-tile-)" + std::string(g_tiles.at(i).id) + R"(" page=")" +
					std::to_string(i + 1) + R"(" help=")" + encode(m_strings.text(g_tiles.at(i).help)) + R"(">)" +
					encode(m_strings.text(g_tiles.at(i).text)) + "</button>";
		else if (m_place.page == Page::Favorites)
			for (const MediaItem& favorite : m_favorites)
				rml += R"(<button class="media-tile favorite" contextmenu="media-favorite-menu" folder=")" +
					encode(favorite.id) + R"(" title=")" + encode(favorite.id) + R"(" data-i18n-user="">)" +
					encode(favorite.name) + "</button>";
		tiles->SetInnerRML(rml);
		if (Rml::Context* context = m_root->GetContext())
			context->RequestNextUpdate(0);
	}

	void MediaRack::showPlace()
	{
		if (!m_root)
			return;
		for (size_t page = 0; page <= g_tiles.size(); ++page)
			m_root->SetClass("page-" + pageName(page), page == static_cast<size_t>(m_place.page));
		if (Rml::Element* place = m_root->GetElementById("media-place"))
			place->SetInnerRML(encode(m_place.name));
		setAttribute(m_root->GetElementById("media-back"), "disabled", m_back.empty());
		setAttribute(m_root->GetElementById("media-home"), "disabled", m_place.page == Page::Home);
		setAttribute(m_root->GetElementById("media-up"), "disabled", m_place.folder.empty());
		// The tiles and rows stay until the engine's answer brings others: one of them may be handling the click that
		// brought the rack here.
		showMessage("", false);
	}

	void MediaRack::showItems(std::vector<MediaItem> items, size_t total)
	{
		Rml::Element* list = m_root ? m_root->GetElementById("media-list") : nullptr;
		if (list == nullptr)
			return;
		std::set<std::string> chosen;
		for (const MediaItem& item : selected())
			chosen.insert(item.id);
		m_items = std::move(items);
		std::string rml;
		std::string value;
		for (size_t i = 0; i < m_items.size(); ++i)
		{
			const MediaItem& item = m_items[i];
			rml += R"(<listitem value=")" + std::to_string(i) + R"(" class="media-item )" + className(item) +
				(item.scanned ? " scanned" : "") + R"(" data-i18n-user=""><span class="name">)" + encode(item.name) +
				R"(</span><span class="detail">)" + encode(item.detail) + "</span></listitem>";
			if (chosen.count(item.id) != 0)
				value += (value.empty() ? "" : ",") + std::to_string(i);
		}
		list->SetInnerRML(rml);
		list->SetAttribute("value", value);
		if (total > m_items.size())
			showMessage(m_strings.text("mediaRack.more",
							{{"shown", std::to_string(m_items.size())}, {"total", std::to_string(total)}}),
				false);
		else if (m_place.page == Page::Library)
			showMessage(m_strings.plural("mediaRack.count", total), false);
		showPreview();
		// Answers arrive outside input handling: ask the window to update and draw.
		if (Rml::Context* context = m_root->GetContext())
			context->RequestNextUpdate(0);
	}

	void MediaRack::showPreview()
	{
		if (!m_root)
			return;
		const std::vector<MediaItem> items = selected();
		const bool playable = !items.empty() && items.front().type == "audio";
		Rml::Element* play = m_root->GetElementById("media-play");
		setAttribute(play, "disabled", !playable && m_previewing.empty());
		if (play != nullptr)
			play->SetClass("checked", !m_previewing.empty());
		setAttribute(m_root->GetElementById("media-loop"), "checked", m_loop);
		setAttribute(m_root->GetElementById("media-auto-play"), "checked", m_autoPlay);
		if (Rml::Element* level = m_root->GetElementById("media-level");
			level != nullptr && std::abs(level->GetAttribute<double>("value", 1.0) - m_level) > 1e-6)
			level->SetAttribute("value", m_level);
		// The File Browser's buttons are for the folder selected, or the one shown.
		// One that is scanned with a folder around it can't be taken out alone.
		const MediaItem folder = browsedFolder();
		setAttribute(m_root->GetElementById("media-scan"), "disabled", folder.id.empty() || folder.within);
		setAttribute(m_root->GetElementById("media-scan"), "checked", !folder.id.empty() && folder.scanned);
	}

	void MediaRack::showMessage(const std::string& text, bool error)
	{
		Rml::Element* line = m_root ? m_root->GetElementById("media-message") : nullptr;
		if (line == nullptr)
			return;
		line->SetClass("error", error);
		line->SetInnerRML(encode(text));
		if (Rml::Context* context = m_root->GetContext())
			context->RequestNextUpdate(0);
	}

	void MediaRack::send(const std::string& command, const Json& parameters)
	{
		m_binding.send(command, parameters,
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || result.ok())
					return;
				showMessage(result.error, true);
				showPreview();
			});
	}

	void MediaRack::open(const MediaItem& item)
	{
		if (item.kind == MediaItem::Kind::Folder)
			go({Page::Browser, item.id, item.id});
		else
			m_actions.insert({item});
	}

	std::vector<MediaItem> MediaRack::selected() const
	{
		std::vector<MediaItem> items;
		const Rml::Element* list = m_root ? m_root->GetElementById("media-list") : nullptr;
		if (list == nullptr)
			return items;
		std::istringstream values(list->GetAttribute<Rml::String>("value", ""));
		for (std::string value; std::getline(values, value, ',');)
			if (const size_t row = std::stoul(value); row < m_items.size())
				items.push_back(m_items[row]);
		return items;
	}

	MediaItem MediaRack::browsedFolder() const
	{
		if (m_place.page != Page::Browser)
			return {};
		if (const std::vector<MediaItem> items = selected();
			!items.empty() && items.front().kind == MediaItem::Kind::Folder)
			return items.front();
		MediaItem shown = m_shownFolder;
		shown.id = m_place.folder;
		return shown;
	}

	void MediaRack::preview()
	{
		if (const std::vector<MediaItem> items = selected(); !items.empty() && items.front().type == "audio")
			play(items.front().id);
	}

	void MediaRack::play(const std::string& file)
	{
		send("audition.start",
			{{"file", file}, {"position", 0}, {"end", g_wholeFile}, {"loop", m_loop}, {"level", m_level}});
	}

	void MediaRack::stopPreview()
	{
		send("audition.stop", Json::object());
	}

	void MediaRack::savePreview()
	{
		++m_savesSent;
		m_binding.send("settings.set",
			{{"key", g_previewSetting}, {"value", {{"loop", m_loop}, {"autoPlay", m_autoPlay}, {"level", m_level}}}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& /*result*/)
			{
				if (!alive.expired())
					--m_savesSent;
			});
	}
}
