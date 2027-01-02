// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/mediarack.h"

#include "platform/text.h"
#include "ui/collectionmenu.h"
#include "ui/widgets.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iterator>
#include <locale>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr std::array<Rml::EventId, 9> g_events = {Rml::EventId::Click, Rml::EventId::Dblclick,
			Rml::EventId::Change, Rml::EventId::Mousedown, Rml::EventId::Mouseup, Rml::EventId::Dragstart,
			Rml::EventId::Drag, Rml::EventId::Dragend, Rml::EventId::Keydown};

		constexpr int g_shownFiles = 500;                 // rows; the message line says how many more there are
		constexpr int64_t g_wholeFile = int64_t{1} << 48; // audition.start stops at the file's end
		constexpr const char* g_previewSetting = "ui.mediaPreview";
		constexpr const char* g_columnsSetting = "ui.mediaColumns"; // the results' columns, by media type (p. 778)
		constexpr const char* g_viewSetting = "ui.mediaSettings";   // how the media browser shows its files (p. 807)
		constexpr const char* g_localPreviewSetting = "transport.playbackToggleLocalPreview";
		constexpr std::array<const char*, 3> g_filterAttributes = {"category", "style", "key"};
		// The logical filter's operators (reference manual pp. 791-793) and their names in the string table.
		constexpr std::array<std::pair<const char*, const char*>, 9> g_operators = {{
			{"contains", "mediaRack.opContains"},
			{"matchesWords", "mediaRack.opMatchesWords"},
			{"omits", "mediaRack.opOmits"},
			{"equals", "mediaRack.opEquals"},
			{"atLeast", "mediaRack.opAtLeast"},
			{"atMost", "mediaRack.opAtMost"},
			{"inRange", "mediaRack.opInRange"},
			{"isEmpty", "mediaRack.opIsEmpty"},
			{"matches", "mediaRack.opMatches"},
		}};
		constexpr size_t g_maxConditions = 7; // filter lines (p. 792)

		// The names of the attributes a filter line shows, in the string table; one the user defined shows its own.
		constexpr std::array<std::pair<const char*, const char*>, 16> g_attributeNames = {{
			{"name", "mediaAttribute.name"},
			{"type", "mediaAttribute.type"},
			{"length", "mediaAttribute.length"},
			{"size", "mediaAttribute.size"},
			{"sampleRate", "mediaAttribute.sampleRate"},
			{"channels", "mediaAttribute.channels"},
			{"category", "mediaAttribute.category"},
			{"subCategory", "mediaAttribute.subCategory"},
			{"style", "mediaAttribute.style"},
			{"subStyle", "mediaAttribute.subStyle"},
			{"character", "mediaAttribute.character"},
			{"key", "mediaAttribute.key"},
			{"rating", "mediaAttribute.rating"},
			{"tempo", "mediaAttribute.tempo"},
			{"author", "mediaAttribute.author"},
			{"comment", "mediaAttribute.comment"},
		}};

		// The media types of the Show Media Types selector (p. 781) and their names in the string table.
		constexpr std::array<std::pair<const char*, const char*>, 10> g_typeNames = {{
			{"audio", "mediaRack.audioFiles"},
			{"midi", "mediaRack.midiFiles"},
			{"midiloop", "mediaRack.midiLoops"},
			{"pattern", "mediaRack.patterns"},
			{"trackpreset", "mediaRack.trackPresets"},
			{"pluginpreset", "mediaRack.pluginPresets"},
			{"strippreset", "mediaRack.stripPresets"},
			{"fxchainpreset", "mediaRack.fxChainPresets"},
			{"video", "mediaRack.videoFiles"},
			{"project", "mediaRack.projects"},
		}};

		// The columns of the results that show until the user sets them up (p. 778): the name first, then the length
		// and the tempo, as the rows showed them before they had columns.
		constexpr std::array<const char*, 2> g_defaultColumns = {"length", "tempo"};

		// The attributes that Allow Editing in Results List lets the user type in place (p. 807): those of the library
		// that mediaLibrary.setAttributes takes, as the attributes dialog offers them, and the ones the user defined.
		constexpr std::array<const char*, 10> g_editableAttributes = {
			"category", "subCategory", "style", "subStyle", "character", "key", "rating", "tempo", "author", "comment"};

		// How the media browser shows its files (p. 807): a setting of ui.mediaSettings, its name in the string table
		// and whether it is on until the user turns it off.
		struct ViewSetting
		{
			const char* name;
			const char* text;
			const char* help;
			bool on;
		};

		constexpr std::array<ViewSetting, 4> g_viewSettings = {{
			{"allowEditing", "mediaRack.allowEditing", "mediaRack.allowEditingHelp", false},
			{"showExtensions", "mediaRack.showExtensions", "mediaRack.showExtensionsHelp", true},
			{"hideUnscannedFolders", "mediaRack.hideUnscannedFolders", "mediaRack.hideUnscannedFoldersHelp", false},
			{"scanUnknownTypes", "mediaRack.scanUnknownTypes", "mediaRack.scanUnknownTypesHelp", false},
		}};

		// Whether a setting of the media browser is on: what the user saved, or else its default.
		bool viewSettingOn(const Json& settings, const std::string& name)
		{
			for (const ViewSetting& each : g_viewSettings)
				if (name == each.name)
					return settings.value(name, each.on);
			return false;
		}

		// The setting that lets the user type a value in the results list (p. 807).
		constexpr const char* g_editSetting = "allowEditing";

		// The settings that the File Browser's folders and a scan go by (p. 807).
		constexpr const char* g_hideUnscannedSetting = "hideUnscannedFolders";
		constexpr const char* g_unknownTypesSetting = "scanUnknownTypes";

		// Show in File Explorer, Reveal in Finder or Show in File Manager: the name the platform's file manager has.
#ifdef __APPLE__
		constexpr const char* g_revealText = "mediaRack.revealMac";
#elif defined(_WIN32)
		constexpr const char* g_revealText = "mediaRack.revealWindows";
#else
		constexpr const char* g_revealText = "mediaRack.revealLinux";
#endif

		// The yes and no of an attribute's value (p. 800), and the choice of none yet, as the dialog offers them.
		widgets::Options yesNoOptions(const StringTable& strings)
		{
			return {
				{"", ""}, {"true", strings.text("mediaAttributes.yes")}, {"false", strings.text("mediaAttributes.no")}};
		}

		// The choice among them that a value is, or none: a text that is neither true nor false has no place there.
		std::string yesNoChoice(const std::string& value)
		{
			return value == "true" || value == "false" ? value : std::string();
		}

		// The line of the logical filter that a control belongs to, by its id, or npos.
		size_t conditionOf(const std::string& id)
		{
			for (const char* prefix : {"media-logical-attribute-", "media-logical-operator-", "media-logical-value-",
					 "media-logical-bool-", "media-logical-to-"})
			{
				if (id.rfind(prefix, 0) != 0)
					continue;
				try
				{
					return std::stoul(id.substr(std::string(prefix).size()));
				}
				catch (const std::exception&) // not one of ours
				{
					return std::string::npos;
				}
			}
			return std::string::npos;
		}

		// The Home page's tiles and the pages they open (reference manual p. 762).
		struct Tile
		{
			const char* id;
			const char* text; // in the string table
			const char* help;
		};

		constexpr std::array<Tile, 7> g_tiles = {{
			{"instruments", "mediaRack.instruments", "mediaRack.instrumentsHelp"},
			{"effects", "mediaRack.effects", "mediaRack.effectsHelp"},
			{"library", "mediaRack.library", "mediaRack.libraryHelp"},
			{"presets", "mediaRack.presets", "mediaRack.presetsHelp"},
			{"userPresets", "mediaRack.userPresets", "mediaRack.userPresetsHelp"},
			{"favorites", "mediaRack.favorites", "mediaRack.favoritesHelp"},
			{"browser", "mediaRack.browser", "mediaRack.browserHelp"},
		}};

		// The Presets page's tiles and where they go (pp. 762, 802-804): a page, and for the library's files the
		// media type they show.
		struct PresetTile
		{
			const char* id;
			const char* text; // in the string table
			const char* help;
			const char* page; // a page name, as a tile's page attribute has it
			const char* type; // the media type, empty for a page of its own
		};

		constexpr std::array<PresetTile, 5> g_presetTiles = {{
			{"trackPresets", "mediaRack.trackPresets", "mediaRack.trackPresetsHelp", "trackPresets", ""},
			{"pluginPresets", "mediaRack.pluginPresets", "mediaRack.pluginPresetsHelp", "library", "pluginpreset"},
			{"stripPresets", "mediaRack.stripPresets", "mediaRack.stripPresetsHelp", "library", "strippreset"},
			{"fxChainPresets", "mediaRack.fxChainPresets", "mediaRack.fxChainPresetsHelp", "library", "fxchainpreset"},
			{"patterns", "mediaRack.patterns", "mediaRack.patternsHelp", "library", "pattern"},
		}};

		// The class of the rack's root for a page (page-library and so on), which the style sheet shows the page's
		// controls by.
		std::string pageName(size_t page)
		{
			constexpr std::array<const char*, 9> names = {"home", "instruments", "effects", "library", "presets",
				"trackPresets", "userPresets", "favorites", "browser"};
			return names.at(page);
		}

		// A page by the name a tile's page attribute has.
		MediaRack::Page pageOf(const std::string& name)
		{
			for (size_t i = 0; i < 9; ++i)
				if (name == pageName(i))
					return static_cast<MediaRack::Page>(i);
			return MediaRack::Page::Home;
		}

		std::string encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}

		// The field that a cell of the results shows while its value is typed (p. 807).
		std::string editField(const std::string& value)
		{
			return R"(<input type="text" class="media-cell-edit" value=")" + encode(value) + R"("/>)";
		}

		// Where a column's title and its value stand: the library's own attributes, whose names are known, get a class
		// of their own, which the style sheet sizes. A user's attribute is called any text but a line break, a quote
		// and a slash too, which a class of the style sheet can't hold, so its name goes into the column attribute,
		// encoded, where it is found again and no other class of the name column comes of it.
		std::string columnPlace(const std::string& attribute, bool user)
		{
			if (!user)
				return R"( class="col col-)" + attribute + R"(")";
			return R"( class="col" column=")" + encode(attribute) + R"(" data-i18n-user="")";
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

		// A number that the user typed, as the attributes dialog reads one (p. 798): a double, with nothing but spaces
		// after it, so that the value keeps the precision it was typed with and text after it isn't ignored.
		std::optional<double> parseNumber(const std::string& text)
		{
			const char* begin = text.c_str();
			char* end = nullptr;
			const double value = std::strtod(begin, &end);
			while (end != begin && *end == ' ')
				++end;
			if (end == begin || *end != '\0' || !std::isfinite(value))
				return std::nullopt;
			return value;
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
			// What a column of the results can show of it (p. 778): its attributes, and what the scan read of it. A
			// flag of a file is no attribute of the library, and a user's attribute of that name is the one that shows.
			item.values = item.attributes;
			item.values["name"] = item.name;
			item.values["type"] = item.type;
			for (const char* detail : {"length", "size", "sampleRate", "channels"})
				if (const auto found = file.find(detail); found != file.end())
					item.values[detail] = *found;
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
			case MediaItem::Kind::FxChainPreset:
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

		// The cell of a row of the results that shows a value the user can type there, or null: only such a cell has
		// the attribute that names the value (Allow Editing in Results List, p. 807).
		const Rml::Element* valueCell(const Rml::Element* element)
		{
			for (; element != nullptr && element->GetId() != "media-list"; element = element->GetParentNode())
				if (element->HasAttribute("media-attribute"))
					return element;
			return nullptr;
		}

		// Whether an item can be inserted into the project (p. 769).
		bool insertable(const MediaItem& item)
		{
			switch (item.kind)
			{
			case MediaItem::Kind::File:
				return item.type == "audio" || item.type == "midi" || item.type == "midiloop";
			case MediaItem::Kind::Folder:
				return false;
			default:
				return true;
			}
		}

		// Whether an item can be dragged out of the rack: also the presets of a channel's strip and equalizer, which go
		// onto those sections of the inspector and the mixers (p. 803).
		bool draggable(const MediaItem& item)
		{
			return insertable(item) ||
				(item.kind == MediaItem::Kind::File &&
					(item.type == "strippreset" ||
						text::asciiLower(std::filesystem::u8path(item.id).extension().u8string()) == ".eqpreset"));
		}

		// Whether a file is a loop of slices (.rx2, .rex, .rcy): it plays at its own tempo, so the previewer's
		// tempo options and selection ranges don't apply to it.
		bool isLoopFile(const std::string& path)
		{
			const std::string extension = text::asciiLower(std::filesystem::u8path(path).extension().u8string());
			return extension == ".rx2" || extension == ".rex" || extension == ".rcy";
		}

		// The button that was clicked, whose icon may be the target.
		const Rml::Element* buttonOf(const Rml::Element* element)
		{
			while (element != nullptr && element->GetTagName() != "button" && element->GetTagName() != "menuitem")
				element = element->GetParentNode();
			return element;
		}

		// Whether the event's target is the previewer's waveform.
		bool onWave(const Rml::Element* target, const Rml::Element* wave)
		{
			for (const Rml::Element* at = target; at != nullptr; at = at->GetParentNode())
				if (at == wave)
					return true;
			return false;
		}
	}

	MediaRack::MediaRack(EngineBinding& binding, const StringTable& strings, Rml::Element& element, Actions actions)
		: m_binding(binding), m_strings(strings), m_actions(std::move(actions)), m_shuffles(std::random_device{}())
	{
		const auto text = [this](const char* id) { return encode(m_strings.text(id)); };
		const auto button = [&text](const char* id, const char* label, const char* attributes = "")
		{ return std::string(R"(<button id=")") + id + R"(" )" + attributes + ">" + text(label) + "</button>"; };
		const auto icon = [&text](const char* id, const char* title, const char* file, const char* attributes)
		{
			return std::string(R"(<button id=")") + id + R"(" class="icon-only" )" + attributes + R"( title=")" +
				text(title) + R"("><svg class="icon" src="../icons/)" + file + R"("/></button>)";
		};
		// The controls above the results give way in a low rack, which keeps a row of the results, the whole waveform
		// and Play: they scroll in the room that the list and the previewer leave (media-rack.md).
		std::string rml =
			R"(<div id="media-rack" class="media-rack" focuszone="media" help-link="media-rack.md" help=")" +
			text("mediaRack.help") + R"("><div class="media-controls"><div class="toolbar">)" +
			button("media-back", "mediaRack.back") + button("media-forward", "mediaRack.forward") +
			button("media-up", "mediaRack.up") + button("media-home", "mediaRack.home") +
			R"(<span id="media-place" class="media-place" data-i18n-user=""/></div>)"
			R"(<div class="toolbar"><input type="text" id="media-search" placeholder=")" +
			text("mediaRack.search") + R"(" title=")" + text("mediaRack.searchTip") + R"("/>)" +
			icon("media-search-reset", "mediaRack.resetSearch", "general-close.svg", "") +
			button("media-results", "mediaRack.showAll") +
			// Set up Result Columns, Settings and Shuffle Results share the search's row: a row of their own takes the
			// height that the results and the waveform need when the rack is low.
			R"(<button id="media-columns" menu="media-columns-menu" title=")" + text("mediaRack.columnsTip") + R"(">)" +
			text("mediaRack.columns") + R"(</button><button id="media-settings" menu="media-settings-menu" title=")" +
			text("mediaRack.settingsTip") + R"(">)" + text("mediaRack.settings") + R"(</button>)" +
			icon("media-shuffle", "mediaRack.shuffle", "general-shuffle.svg",
				(std::string(R"(type="toggle" help=")") + text("mediaRack.shuffleHelp") + R"(")").c_str()) +
			R"(</div><div class="toolbar media-filters">)"
			R"(<select id="media-type" title=")" +
			text("mediaRack.types") + R"("/><select id="media-rating" title=")" + text("mediaRack.rating") + R"("/>)";
		for (const char* attribute : g_filterAttributes)
			rml += std::string(R"(<select class="media-filter" id="media-filter-)") + attribute + R"(" attribute=")" +
				attribute + R"(" title=")" + text((std::string("mediaRack.") + attribute).c_str()) + R"("/>)";
		rml += button("media-logical-toggle", "mediaRack.logical", R"(type="toggle")") +
			button("media-filter-reset", "mediaRack.resetFilter") +
			R"(</div><div id="media-logical" class="media-logical"/><div class="toolbar media-folders">)" +
			button("media-add-favorite", "mediaRack.addFavorite") +
			button("media-scan", "mediaRack.scan", R"(type="toggle")") + button("media-rescan", "mediaRack.rescan") +
			R"(</div><div id="media-message" class="media-message"/></div><div id="media-tiles" class="media-tiles"/>)"
			R"(<div id="media-columns-head" class="media-columns"/>)"
			R"(<listview id="media-list" class="media-list" multiple contextmenu="media-list-menu"/>)"
			R"(<div class="media-previewer"><div class="media-wave-row"><waveform id="media-wave" class="media-wave"/>)"
			R"(<div id="media-selection" class="media-selection"/></div><div class="toolbar">)" +
			icon("media-play", "mediaRack.preview", "transport-play.svg", "") +
			icon("media-loop", "mediaRack.loop", "transport-loop.svg", R"(type="toggle")") +
			R"(<slider id="media-level" min="0" max="1" default="1" value="1" title=")" + text("mediaRack.level") +
			R"("/>)" + button("media-auto-play", "mediaRack.autoPlay", R"(type="toggle")") +
			button("media-wait", "mediaRack.waitForPlay", R"(type="toggle")") +
			button("media-link-tempo", "mediaRack.linkTempo", R"(type="toggle")") +
			R"(<valuefield id="media-transpose" min="-24" max="24" step="1" decimals="0" value="0" title=")" +
			text("mediaRack.transpose") + R"(" unit=")" + text("mediaRack.semitones") + R"("/>)" +
			button("media-half", "mediaRack.halfSpeed", R"(type="toggle")") +
			button("media-double", "mediaRack.doubleSpeed", R"(type="toggle")") + "</div></div></div>";
		element.SetInnerRML(rml);
		Rml::Element* root = element.GetFirstChild();
		m_root = root->GetObserverPtr();
		if (Rml::Element* wave = root->GetElementById("media-wave"))
			m_wave = wave->GetObserverPtr();
		for (const Rml::EventId id : g_events)
			root->AddEventListener(id, this);
		// Escape takes back what is typed in a cell of the results before the field gets it (p. 807).
		root->AddEventListener(Rml::EventId::Keydown, this, true);
		// Blur doesn't bubble: leaving the field that edits a cell of the results sends what was typed (p. 807).
		root->AddEventListener(Rml::EventId::Blur, this, true);
		// The titles move with the rows when those scroll sideways to reach a column that the rack's width leaves out
		// (p. 778). A scroll doesn't bubble, so it is caught on its way down.
		root->AddEventListener(Rml::EventId::Scroll, this, true);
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
				R"(</menuitem><menuitem id="media-show-in-folder" help=")" + text("mediaRack.revealHelp") + R"(">)" +
				text(g_revealText) + R"(</menuitem><menuitem id="media-delete" help=")" + text("mediaRack.deleteHelp") +
				R"(">)" + text("mediaRack.delete") + R"(</menuitem><menuitem id="media-favorite-folder" help=")" +
				text("mediaRack.addFavoriteHelp") + R"(">)" + text("mediaRack.addFavorite") +
				R"(</menuitem><menuitem id="media-rescan-folder" help=")" + text("mediaRack.rescanFolderHelp") +
				R"(">)" + text("mediaRack.rescanFolder") + "</menuitem></menu>");
			m_tileMenu = menu(R"(<menu id="media-favorite-menu"><menuitem id="media-remove-favorite">)" +
				text("mediaRack.removeFavorite") + "</menuitem></menu>");
			// Set up Result Columns fills its items in once the library's attributes are known (p. 778).
			m_columnMenu = menu(R"(<menu id="media-columns-menu"/>)");

			// The media browser's settings (p. 807), each item a toggle that ui.mediaSettings keeps.
			std::string settings;
			for (const ViewSetting& each : g_viewSettings)
				settings += R"(<menuitem type="toggle" media-setting=")" + std::string(each.name) + R"(" help=")" +
					text(each.help) + R"(">)" + text(each.text) + "</menuitem>";
			m_settingsMenu = menu(R"(<menu id="media-settings-menu">)" + settings + "</menu>");
		}
		// A menu item's toggle reports its change, as a button's does (docs/features/widgets.md).
		for (const Rml::ObserverPtr<Rml::Element>& menu : {m_columnMenu, m_settingsMenu})
			if (menu)
				menu->AddEventListener(Rml::EventId::Change, this);
		loadView();

		m_subscriptions.push_back(binding.on("mediaLibrary.changed",
			[this](const engine::Event&)
			{
				loadAttributes(); // the user may have defined one of the attributes meanwhile
				if (m_place.page == Page::Library || m_place.page == Page::Favorites || m_place.page == Page::Browser)
					refresh();
			}));
		m_subscriptions.push_back(binding.on("plugins.changed",
			[this](const engine::Event&)
			{
				if (m_place.page == Page::Instruments || m_place.page == Page::Effects)
					refresh();
			}));
		m_subscriptions.push_back(binding.on("track.presetsChanged",
			[this](const engine::Event&)
			{
				if (m_place.page == Page::TrackPresets || m_place.page == Page::UserPresets)
					refresh();
			}));
		m_subscriptions.push_back(binding.on("audition.changed",
			[this](const engine::Event& event)
			{
				m_previewing =
					event.data.at("mode") == "play" ? event.data.value("file", std::string()) : std::string();
				showPreview();
			}));
		// Wait for Project Play (p. 784): the transport's play and stop go with the previewer's, when its playing
		// state changes, not for a locate or the cycle and punch buttons.
		m_subscriptions.push_back(binding.on("transport.changed",
			[this](const engine::Event& event)
			{
				const bool playing = event.data.value("playing", false);
				const bool changed = playing != m_transportPlaying;
				m_transportPlaying = playing;
				if (!m_waitForPlay || !changed)
					return;
				if (playing)
				{
					if (m_previewing.empty())
						preview();
				}
				else if (!m_previewing.empty())
				{
					stopPreview();
				}
			}));
		m_subscriptions.push_back(binding.on("job.finished",
			[this](const engine::Event& event)
			{
				const Json& job = event.data.at("job");
				if (job.at("kind") == "audioFile.peaks")
				{
					waveJobEnded(job);
					return;
				}
				if (job.at("kind") != "mediaLibrary.scan")
					return;
				m_scanWaiting = false;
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
				{
					m_scanWaiting = false;
					showMessage(m_strings.text("mediaRack.scanning"), false);
				}
			}));
		// A scan waits while the transport plays or records (p. 807), and the message line says so until it goes
		// on.
		m_subscriptions.push_back(binding.on("job.progress",
			[this](const engine::Event& event)
			{
				if (event.data.value("kind", std::string()) != "mediaLibrary.scan")
					return;
				const bool waiting = event.data.value("waiting", false);
				if (waiting == m_scanWaiting)
					return;
				m_scanWaiting = waiting;
				showMessage(m_strings.text(waiting ? "mediaRack.scanWaiting" : "mediaRack.scanning"), false);
			}));
		const auto takePreview = [this](const Json& value)
		{
			// Older than the previewer's own changes on their way: it would set them back until their events come.
			if (m_savesSent != 0)
				return;
			m_loop = value.value("loop", false);
			m_autoPlay = value.value("autoPlay", false);
			m_waitForPlay = value.value("waitForPlay", false);
			m_linkTempo = value.value("linkTempo", false);
			if (m_linkTempo)
				m_selection.reset(); // selection ranges don't apply to Link to Project Tempo (p. 785)
			m_speed = value.value("speed", 1.0);
			m_transpose = value.value("transpose", 0.0);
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
				// The results' columns and the browser's settings follow what another client saves (pp. 778, 807).
				// Our own settings.set comes back the way we saved it, and then no row is built a second time for it.
				if (const auto columns = values.find(g_columnsSetting);
					columns != values.end() && columns->is_object() && *columns != m_columns)
				{
					m_columns = *columns;
					checkColumns();
					renderItems();
				}
				if (const auto settings = values.find(g_viewSetting);
					settings != values.end() && settings->is_object() && *settings != m_viewSettings)
				{
					m_viewSettings = *settings;
					checkColumns();
					renderItems();
				}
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
		showLogical();
		loadAttributes();
		go(Place(), false);
	}

	MediaRack::~MediaRack()
	{
		if (!m_previewing.empty())
			m_binding.send("audition.stop");
		if (m_waveJob != 0)
		{
			try
			{
				m_binding.send("job.cancel", {{"job", m_waveJob}});
			}
			catch (const std::exception&) // NOLINT(bugprone-empty-catch): nothing to do about it while it goes
			{
			}
		}
		for (const auto& menu : {m_menu, m_tileMenu, m_columnMenu, m_settingsMenu})
			if (menu)
			{
				menu->RemoveEventListener(Rml::EventId::Click, this);
				menu->RemoveEventListener(Rml::EventId::Change, this);
				if (Rml::Element* parent = menu->GetParentNode())
					parent->RemoveChild(menu.get());
			}
		if (!m_root)
			return;
		for (const Rml::EventId id : g_events)
			m_root->RemoveEventListener(id, this);
		m_root->RemoveEventListener(Rml::EventId::Keydown, this, true);
		m_root->RemoveEventListener(Rml::EventId::Blur, this, true);
		m_root->RemoveEventListener(Rml::EventId::Scroll, this, true);
	}

	void MediaRack::ProcessEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		if (target == nullptr || !m_root)
			return;
		// The titles stand above their values, also when the rows scroll sideways to reach a column that the rack's
		// width leaves out (p. 778).
		if (event == Rml::EventId::Scroll)
		{
			Rml::Element* list = target->GetId() == "media-list" ? m_root->GetElementById("media-list") : nullptr;
			Rml::Element* titles = list != nullptr ? m_root->GetElementById("media-columns-head") : nullptr;
			if (titles != nullptr)
				titles->SetScrollLeft(list->GetScrollLeft());
			return;
		}
		// The waveform's selection range (p. 785): a drag on it selects, the handles at its edges adjust it, and a
		// range dragged away leaves none. RmlUi's drag events keep the mouse on the waveform when it leaves it.
		if (Rml::Element* wave = m_wave.get(); wave != nullptr && onWave(target, wave) &&
			(event == Rml::EventId::Mousedown || event == Rml::EventId::Mouseup || event == Rml::EventId::Drag ||
				event == Rml::EventId::Dragstart || event == Rml::EventId::Dragend))
		{
			const auto x = event.GetParameter<float>("mouse_x", 0.0F);
			const auto finish = [&]
			{
				m_waveDown = false;
				if (m_selection && m_selection->second - m_selection->first < 1)
					m_selection.reset(); // dragged both handles away: no range
				showSelection();
				showPreview();
				if (m_autoPlay && m_selection)
					preview();
			};
			const bool playable = [&]
			{
				const std::vector<MediaItem> items = selected();
				return !items.empty() && items.front().kind == MediaItem::Kind::File && items.front().type == "audio" &&
					!m_linkTempo && !isLoopFile(items.front().id);
			}();
			if (event == Rml::EventId::Mousedown)
			{
				if (event.GetParameter<int>("button", 0) != 0 || !playable)
					return;
				m_waveDown = true;
				m_waveX = (static_cast<double>(x) - wave->GetAbsoluteLeft()) / waveDpRatio();
				m_waveEdge = 0;
				const double width = wave->GetClientWidth() / waveDpRatio();
				if (m_selection && m_waveFrames > 0 && width > 0.0)
				{
					const double left =
						static_cast<double>(m_selection->first) * width / static_cast<double>(m_waveFrames);
					const double right =
						static_cast<double>(m_selection->second) * width / static_cast<double>(m_waveFrames);
					if (std::abs(m_waveX - left) <= 6.0 && std::abs(m_waveX - right) > 6.0)
						m_waveEdge = -1;
					else if (std::abs(m_waveX - right) <= 6.0 && std::abs(m_waveX - left) > 6.0)
						m_waveEdge = 1;
				}
				if (m_waveEdge == 0)
					m_selection = {waveFrameAt(x), waveFrameAt(x)};
			}
			else if (event == Rml::EventId::Drag && m_waveDown && m_selection)
			{
				const int64_t frame = waveFrameAt(x);
				if (m_waveEdge == 0)
				{
					const int64_t from =
						waveFrameAt(static_cast<float>((m_waveX * waveDpRatio()) + wave->GetAbsoluteLeft()));
					m_selection = {std::min(from, frame), std::max(from, frame)};
				}
				else if (m_waveEdge < 0)
				{
					m_selection->first = std::min(frame, m_selection->second - 1);
				}
				else
				{
					m_selection->second = std::max(frame, m_selection->first + 1);
				}
				showSelection();
			}
			else if ((event == Rml::EventId::Mouseup || event == Rml::EventId::Dragend) && m_waveDown)
			{
				finish();
			}
			return;
		}
		const std::optional<size_t> row = rowOf(target);
		if (event == Rml::EventId::Blur)
		{
			// Leaving the field that edits a cell of the results sends what was typed (p. 807), not what another
			// element loses as it does. What sends it and replaces the rows goes in the shell's next step, since the
			// event belongs to the element that the user went to, whose row or field the rows may take with them, and
			// the focus stays there, as the user gave it.
			const Rml::Element* cell = m_edit.cell.get();
			if (m_rebuilding || cell == nullptr || (target != cell && target->GetParentNode() != cell))
				return;
			commitEditLater();
			return;
		}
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
			// A double click in the field that is open selects a word of it, so it ends neither the edit nor the row.
			const Rml::Element* editing = m_edit.cell.get();
			if (editing != nullptr && (target == editing || target->GetParentNode() == editing))
				return;
			// A value of an attribute that Allow Editing in Results List lets the user type is edited in its cell, not
			// opened as the row's file (p. 807).
			if (const Rml::Element* cell = valueCell(target); cell != nullptr && row)
			{
				event.StopPropagation();
				startEdit(*cell, *row);
				return;
			}
			if (row && *row < m_items.size())
				open(MediaItem(m_items[*row]));
		}
		else if (event == Rml::EventId::Keydown)
		{
			const auto key = static_cast<Rml::Input::KeyIdentifier>(event.GetParameter<int>("key_identifier", 0));
			// Escape takes back what was typed in a cell of the results (p. 807). It is caught on its way down to the
			// field, which stops every key that it doesn't use, as Enter comes as the field's change for leaving it.
			if (event.GetPhase() == Rml::EventPhase::Capture)
			{
				if (m_edit.cell && key == Rml::Input::KI_ESCAPE)
				{
					event.StopPropagation();
					cancelEditLater();
				}
				return;
			}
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
					insertItems(items);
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
								[](const MediaItem& item) { return !draggable(item); }),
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
			const auto page = target.GetAttribute<Rml::String>("page", "home");
			const auto type = target.GetAttribute<Rml::String>("type", "");
			const Tile* tile = nullptr;
			for (const Tile& each : g_tiles)
				if (page == each.id)
					tile = &each;
			if (tile == nullptr)
				for (const PresetTile& each : g_presetTiles)
					if (page == each.page && (type.empty() || type == each.type))
					{
						goLater({pageOf(page), {}, m_strings.text(each.text), type});
						return;
					}
			if (tile != nullptr)
				goLater({pageOf(page), {}, m_strings.text(tile->text), type});
		}
		else if (target.HasAttribute("folder"))
		{
			const auto folder = target.GetAttribute<Rml::String>("folder", "");
			for (const MediaItem& favorite : m_favorites)
				if (favorite.id == folder)
				{
					goLater({Page::Library, folder, favorite.name, {}});
					break;
				}
		}
		else if (id == "media-back")
		{
			back();
		}
		else if (id == "media-forward")
		{
			forward();
		}
		else if (id == "media-home")
		{
			go(Place());
		}
		else if (id == "media-up")
		{
			// The folder around the one shown is the engine's to know: mediaLibrary.browse named it.
			const auto parent = m_root->GetAttribute<Rml::String>("parent", "");
			go({Page::Browser, parent, parent.empty() ? m_strings.text("mediaRack.browser") : parent, {}});
		}
		else if (id == "media-columns-none" || id == "media-columns-defaults" || id == "media-columns-all")
		{
			// Select None, Use Defaults and All Available set the columns of the media type shown (p. 778).
			setColumns(id == "media-columns-none" ? "" : id.substr(std::string("media-columns-").size()));
		}
		else if (id == "media-results")
		{
			go({Page::Library, {}, m_strings.text("mediaRack.library"), {}});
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
			m_rating = 0;
			m_logical.assign(1, LogicalCondition());
			m_logicalOn = false;
			if (m_root)
				m_root->SetClass("logical", false);
			// The button says that Logical is off again, as it does after a page change.
			setAttribute(m_root ? m_root->GetElementById("media-logical-toggle") : nullptr, "checked", false);
			showLogical();
			refresh();
		}
		else if (id.rfind("media-logical-add-", 0) == 0)
		{
			// Another filter line after this one, up to seven (p. 792).
			const size_t index = std::stoul(id.substr(std::string("media-logical-add-").size()));
			if (index < m_logical.size() && m_logical.size() < g_maxConditions)
			{
				m_logical.insert(m_logical.begin() + static_cast<std::ptrdiff_t>(index + 1), LogicalCondition());
				showLogical();
				refresh();
			}
		}
		else if (id.rfind("media-logical-remove-", 0) == 0)
		{
			const size_t index = std::stoul(id.substr(std::string("media-logical-remove-").size()));
			if (index < m_logical.size() && m_logical.size() > 1)
			{
				m_logical.erase(m_logical.begin() + static_cast<std::ptrdiff_t>(index));
				showLogical();
				refresh();
			}
		}
		else if (id == "media-add-favorite")
		{
			// Add Favorite names the folder that is selected, or else asks for one, and the name that the favorite
			// takes comes from the dialog of p. 771.
			const std::string folder = browsedFolder().id;
			const bool unknownTypes = viewSettingOn(m_viewSettings, g_unknownTypesSetting);
			if (!folder.empty())
			{
				if (m_actions.nameFavorite)
					m_actions.nameFavorite(folder, unknownTypes);
				else
					send("mediaLibrary.addFavorite", {{"folder", folder}, {"unknownTypes", unknownTypes}});
			}
			else
			{
				m_actions.chooseFolder(
					[this, alive = std::weak_ptr<bool>(m_alive)](const std::string& chosen)
					{
						if (alive.expired())
							return;
						const bool unknown = viewSettingOn(m_viewSettings, g_unknownTypesSetting);
						if (m_actions.nameFavorite)
							m_actions.nameFavorite(chosen, unknown);
						else
							send("mediaLibrary.addFavorite", {{"folder", chosen}, {"unknownTypes", unknown}});
					});
			}
		}
		else if (id == "media-rescan")
		{
			send("mediaLibrary.scan", {{"unknownTypes", viewSettingOn(m_viewSettings, g_unknownTypesSetting)}});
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
			insertItems(selected());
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
		else if (id == "media-favorite-folder" || id == "media-rescan-folder")
		{
			// A folder's row adds the folder to the favorites under the name the dialog gives it, or reads it again as
			// Refresh Views does (pp. 771, 777).
			const std::vector<MediaItem> items = selected();
			if (items.size() != 1 || items.front().kind != MediaItem::Kind::Folder)
				return;
			const std::string folder = items.front().id;
			const bool unknownTypes = viewSettingOn(m_viewSettings, g_unknownTypesSetting);
			if (id == "media-rescan-folder")
			{
				send("mediaLibrary.scan", {{"folder", folder}, {"unknownTypes", unknownTypes}});
				return;
			}
			if (m_actions.nameFavorite)
				m_actions.nameFavorite(folder, unknownTypes);
			else
				send("mediaLibrary.addFavorite", {{"folder", folder}, {"unknownTypes", unknownTypes}});
		}
		else if (id == "media-show-in-folder" || id == "media-delete")
		{
			// Show in File Explorer (p. 779) shows one file; Delete removes the selected files from the disk for good,
			// after the dialog that the app opens for it.
			const std::vector<MediaItem> items = selected();
			const auto files = [](const std::vector<MediaItem>& chosen)
			{
				return !chosen.empty() &&
					std::all_of(chosen.begin(), chosen.end(),
						[](const MediaItem& item) { return item.kind == MediaItem::Kind::File; });
			};
			if (!files(items))
				return;
			if (id == "media-show-in-folder")
			{
				if (items.size() == 1 && m_actions.reveal)
					m_actions.reveal(items.front().id);
			}
			else if (m_actions.deleteFiles)
			{
				m_actions.deleteFiles(items);
			}
		}
	}

	void MediaRack::changed(Rml::Event& event, const Rml::Element& target)
	{
		// The field that edits a cell of the results reports every keystroke, and only Enter sends what it holds, as
		// the history panel's field does (p. 807).
		if (const Rml::Element* cell = m_edit.cell.get(); cell != nullptr && target.GetParentNode() == cell)
		{
			if (event.GetParameter<bool>("linebreak", false))
				commitEditLater();
			return;
		}
		// Set up Result Columns and the media browser's settings are menus of toggles, which report their change by
		// the attribute that names what they show.
		if (target.HasAttribute("media-column"))
		{
			setColumn(target.GetAttribute<Rml::String>("media-column", ""), event.GetParameter("value", true));
			return;
		}
		if (target.HasAttribute("media-setting"))
		{
			setViewSetting(target.GetAttribute<Rml::String>("media-setting", ""), event.GetParameter("value", true));
			return;
		}
		const std::string& id = target.GetId();
		if (id == "media-search")
		{
			m_search = event.GetParameter<Rml::String>("value", "");
			// From the pages without rows of their own, the search is for the library's files.
			if (!m_search.empty() && (m_place.page == Page::Home || m_place.page == Page::Favorites))
				go({Page::Library, {}, m_strings.text("mediaRack.library"), {}});
			else
				refresh();
		}
		else if (id == "media-type")
		{
			if (const auto value = event.GetParameter<Rml::String>("value", ""); value != m_type)
			{
				m_type = value;
				m_place.type.clear(); // a preset page's type gives way to the one chosen
				refresh();
			}
		}
		else if (id == "media-rating")
		{
			// The fewest stars a file must have to show (p. 781). The list's values are "0" to "5".
			const auto value = event.GetParameter<Rml::String>("value", "0");
			const int rating =
				value.size() == 1 && value.front() >= '0' && value.front() <= '9' ? value.front() - '0' : 0;
			if (rating == m_rating)
				return;
			m_rating = rating;
			refresh();
		}
		else if (id == "media-logical-toggle")
		{
			const bool on = event.GetParameter("value", false);
			if (on == m_logicalOn)
				return; // the button shows what it is, as after Reset Filter turned Logical off
			m_logicalOn = on;
			if (m_root)
				m_root->SetClass("logical", m_logicalOn);
			refresh();
		}
		else if (const size_t index = conditionOf(id); index < m_logical.size())
		{
			// What a filter line looks at and compares: the value goes as it is typed, the lower and upper limits as
			// numbers when the attribute's are (the engine reads those that are). A list that is filled in shows its
			// value, which is the one the line has already.
			const auto value = event.GetParameter<Rml::String>("value", "");
			LogicalCondition& condition = m_logical[index];
			if (id.rfind("media-logical-attribute-", 0) == 0)
			{
				if (value == condition.attribute)
					return;
				condition.attribute = value;
				showLineValue(index);
			}
			else if (id.rfind("media-logical-operator-", 0) == 0)
			{
				if (value == condition.op)
					return;
				condition.op = value;
				if (Rml::Element* row =
						m_root ? m_root->GetElementById("media-logical-row-" + std::to_string(index)) : nullptr)
					row->SetClass("range", condition.op == "inRange");
			}
			else if (id.rfind("media-logical-to-", 0) == 0)
			{
				if (value == condition.to)
					return;
				condition.to = value;
			}
			else
			{
				// The value's field and a yes-and-no attribute's list both report a value: only the one that the
				// line's attribute shows counts.
				if ((id.rfind("media-logical-bool-", 0) == 0) != yesNoAttribute(condition.attribute))
					return;
				if (value == condition.value)
					return;
				condition.value = value;
			}
			refresh();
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
			{
				if (!event.GetParameter("value", false))
					send("mediaLibrary.removeFolder", {{"folder", folder}});
				else
					send("mediaLibrary.scan",
						{{"folder", folder}, {"unknownTypes", viewSettingOn(m_viewSettings, g_unknownTypesSetting)}});
			}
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
		else if (id == "media-wait")
		{
			m_waitForPlay = event.GetParameter("value", false);
			savePreview();
			// A transport that already plays starts the preview now.
			m_binding.send("transport.get", Json::object(),
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (alive.expired() || !result.ok())
						return;
					const bool playing = result.value.value("playing", false);
					m_transportPlaying = playing;
					if (m_waitForPlay && playing && m_previewing.empty())
						preview();
				});
		}
		else if (id == "media-link-tempo")
		{
			m_linkTempo = event.GetParameter("value", false);
			if (m_linkTempo)
				m_selection.reset(); // selection ranges can't be used with Link to Project Tempo (p. 785)
			savePreview();
			showSelection();
			if (!m_previewing.empty())
				play(m_previewing);
		}
		else if (id == "media-half" || id == "media-double")
		{
			const bool on = event.GetParameter("value", false);
			if (id == "media-half")
				m_speed = on ? 0.5 : 1.0;
			else
				m_speed = on ? 2.0 : 1.0;
			savePreview();
			showPreview();
			if (!m_previewing.empty())
				play(m_previewing);
		}
		else if (id == "media-transpose")
		{
			m_transpose = std::clamp(static_cast<double>(event.GetParameter<float>("value", 0.0F)), -24.0, 24.0);
			savePreview();
			if (!m_previewing.empty())
				play(m_previewing);
		}
		else if (id == "media-level")
		{
			m_level = std::clamp(static_cast<double>(event.GetParameter<float>("value", 1.0F)), 0.0, 1.0);
			savePreview();
			// The level changes what already plays, without restarting it (p. 784).
			if (!m_previewing.empty())
				send("audition.setLevel", {{"level", m_level}});
		}
		else if (id == "media-shuffle")
		{
			// Shuffle Results (p. 779): the rows in a random order, off again in the order the library keeps them.
			const bool on = event.GetParameter("value", false);
			if (on == m_shuffle)
				return; // the button shows what it is
			m_shuffle = on;
			if (m_shuffle)
			{
				// The selected rows keep what is selected of them, by what each is, as another order moves them to
				// other rows (p. 779).
				const std::set<std::string> chosen = chosenIds();
				++m_shuffles;
				shuffleItems();
				renderItems(chosen);
			}
			else
			{
				refresh();
			}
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
		// A search and filters stay for the results; they'd hide most of another page.
		if (place.page != Page::Library)
		{
			m_search.clear();
			m_filters.clear();
			m_type.clear();
			m_rating = 0;
			m_logical.assign(1, LogicalCondition());
			m_logicalOn = false;
			if (m_root)
				m_root->SetClass("logical", false);
			if (Rml::Element* field = m_root ? m_root->GetElementById("media-search") : nullptr)
				field->SetAttribute("value", "");
		}
		m_place = std::move(place);
		// The new place comes after the one the rack was at, and what Forward could have shown goes: the way on from
		// here is the new place (p. 765).
		if (remember)
		{
			m_history.resize(m_historyAt + 1);
			m_history.push_back(m_place);
			m_historyAt = m_history.size() - 1;
		}
		showPlace();
		refresh();
	}

	void MediaRack::goLater(Place place)
	{
		if (!m_actions.later)
		{
			go(std::move(place));
			return;
		}
		m_actions.later(
			[this, alive = std::weak_ptr<bool>(m_alive), place = std::move(place)]() mutable
			{
				if (!alive.expired())
					go(std::move(place));
			});
	}

	void MediaRack::back()
	{
		if (m_historyAt == 0)
			return;
		--m_historyAt;
		go(m_history[m_historyAt], false);
	}

	void MediaRack::forward()
	{
		if (m_historyAt + 1 >= m_history.size())
			return;
		++m_historyAt;
		go(m_history[m_historyAt], false);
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
		// The columns that show are those of the media type that the results show, which a page or the types'
		// selector changes (p. 778).
		checkColumns();
		switch (m_place.page)
		{
		case Page::Home:
		case Page::Presets:
			++m_asked; // an answer still on its way isn't for this page
			showTiles();
			break;
		case Page::Instruments:
		case Page::Effects:
			ask("plugins.get", Json::object(), [this](const Json& plugins) { showPlugins(plugins); });
			break;
		case Page::UserPresets:
			ask("track.presets", Json::object(),
				[this](const Json& result)
				{
					ask("channel.fxChainPresets", Json::object(),
						[this, presets = result](const Json& chains) { showUserPresets(presets, chains); });
				});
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
			// The Rating Filter's stars, or every rating (p. 781).
			if (m_rating > 0)
				parameters["rating"] = m_rating;
			const std::string shown = !m_place.type.empty() ? m_place.type : m_type;
			if (!shown.empty())
				parameters["types"] = Json::array({shown});
			else if (m_place.folder.empty())
				parameters["types"] = Json::array({"audio", "midi", "midiloop"});
			// The attribute lists don't filter while Logical is on (pp. 791-793): the lines do, and hidden lists
			// that still hid files would say nothing of why.
			if (!m_logicalOn)
				for (const auto& [attribute, value] : m_filters)
					parameters["filters"].push_back({{"attribute", attribute}, {"values", Json::array({value})}});
			if (m_logicalOn)
				if (Json logical = logicalFilter(); !logical.empty())
					parameters["logical"] = std::move(logical);
			ask("mediaLibrary.search", parameters, [this](const Json& found) { showSearch(found); });
			break;
		}
		}
	}

	void MediaRack::loadAttributes()
	{
		m_binding.send("mediaLibrary.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				const Json attributes = result.value.value("attributes", Json::array());
				// Only another set of attributes gives the rows theirs anew: the pages that don't list the library's
				// files keep them while a scan runs, which a drag or a double click there may be in the middle of (p.
				// 778).
				if (attributes != m_attributes)
				{
					m_attributes = attributes;
					showColumns();
					renderItems();
				}
				// A line whose attribute the library doesn't have any more takes Any Attribute and may fit other
				// files now. The other pages have no lines, and their rows follow their own events.
				if (fillLogical())
					refresh();
			});
	}

	void MediaRack::showLogical()
	{
		Rml::Element* lines = m_root ? m_root->GetElementById("media-logical") : nullptr;
		if (lines == nullptr)
			return;
		const auto text = [this](const char* id) { return encode(m_strings.text(id)); };
		std::string rml;
		for (size_t i = 0; i < m_logical.size(); ++i)
		{
			const std::string index = std::to_string(i);
			// What the line looks at and how, and below them the value with the line's own buttons.
			rml += R"(<div class="media-logical-line)";
			rml += m_logical[i].op == "inRange" ? " range" : "";
			rml += R"(" id="media-logical-row-)";
			rml += index;
			rml += R"("><div class="media-logical-head"><select id="media-logical-attribute-)";
			rml += index;
			rml += R"(" title=")";
			rml += text("mediaRack.lineAttribute");
			rml += R"("/><select id="media-logical-operator-)";
			rml += index;
			rml += R"(" title=")";
			rml += text("mediaRack.lineOperator");
			rml +=
				R"("/></div><div class="media-logical-values"><input type="text" class="media-logical-value" id="media-logical-value-)";
			rml += index;
			rml += R"(" title=")";
			rml += text("mediaRack.lineValue");
			rml += R"("/><select class="media-logical-bool" id="media-logical-bool-)";
			rml += index;
			rml += R"(" title=")";
			rml += text("mediaRack.lineValue");
			rml += R"("/><input type="text" id="media-logical-to-)";
			rml += index;
			rml += R"(" class="media-logical-to" title=")";
			rml += text("mediaRack.lineTo");
			rml += R"("/>)";
			// Another line after this one, up to seven, and taking this one away (p. 792).
			rml += R"(<button id="media-logical-add-)";
			rml += index;
			rml += R"(" class="icon-only" title=")";
			rml += text("mediaRack.addLine");
			rml += R"(">+</button>)";
			rml += R"(<button id="media-logical-remove-)";
			rml += index;
			rml += R"(" class="icon-only" title=")";
			rml += text("mediaRack.removeLine");
			rml += R"(">-</button></div></div>)";
		}
		lines->SetInnerRML(rml);
		fillLogical();
	}

	bool MediaRack::fillLogical()
	{
		if (!m_root)
			return false;
		bool tookBack = false;
		for (size_t i = 0; i < m_logical.size(); ++i)
		{
			const std::string index = std::to_string(i);
			LogicalCondition& condition = m_logical[i];
			// An attribute that the library doesn't have any more, as when the user takes one of theirs away, takes
			// its line back to Any Attribute.
			if (!condition.attribute.empty() &&
				std::none_of(m_attributes.begin(), m_attributes.end(),
					[&condition](const Json& attribute) { return attribute.at("name") == condition.attribute; }))
			{
				condition.attribute.clear();
				tookBack = true;
			}
			if (Rml::Element* list = m_root->GetElementById("media-logical-attribute-" + index))
			{
				// Any Attribute looks at the name and the attributes of the file (p. 792).
				widgets::Options options = {{"", m_strings.text("mediaRack.anyAttribute")}};
				for (const Json& attribute : m_attributes)
				{
					const std::string name = attribute.at("name").get<std::string>();
					std::string label = name;
					for (const auto& [known, id] : g_attributeNames)
						if (name == known)
							label = m_strings.text(id);
					options.emplace_back(name, label);
				}
				widgets::fill(*list, options, condition.attribute);
				// The names the user gave their own attributes are user data, which the audit leaves alone.
				widgets::markUserOptions(list,
					[this](const std::string& name)
					{
						return std::any_of(m_attributes.begin(), m_attributes.end(), [&name](const Json& attribute)
							{ return attribute.at("name") == name && attribute.at("group") == "user"; });
					});
			}
			if (Rml::Element* list = m_root->GetElementById("media-logical-operator-" + index))
			{
				widgets::Options options;
				for (const auto& [op, id] : g_operators)
					options.emplace_back(op, m_strings.text(id));
				widgets::fill(*list, options, condition.op);
			}
			// A yes-and-no attribute's value is a list of Yes and No, since a file's value is true or false, which
			// the user doesn't type; any other attribute's value is a field (p. 800).
			if (Rml::Element* row = m_root->GetElementById("media-logical-row-" + index))
				row->SetClass("boolean", yesNoAttribute(condition.attribute));
			if (Rml::Element* list = m_root->GetElementById("media-logical-bool-" + index))
				widgets::fill(*list, yesNoOptions(m_strings), yesNoChoice(condition.value));
			// A value is the user's own, not a text to translate.
			if (Rml::Element* field = m_root->GetElementById("media-logical-value-" + index);
				field != nullptr && field->GetAttribute<Rml::String>("value", "") != condition.value)
			{
				field->SetAttribute("value", condition.value);
				field->SetAttribute("data-i18n-user", "");
			}
			if (Rml::Element* field = m_root->GetElementById("media-logical-to-" + index))
			{
				if (Rml::Element* row = m_root->GetElementById("media-logical-row-" + index))
					row->SetClass("range", condition.op == "inRange");
				if (field->GetAttribute<Rml::String>("value", "") != condition.to)
				{
					field->SetAttribute("value", condition.to);
					field->SetAttribute("data-i18n-user", "");
				}
			}
			// Another line past seven, and - at one line, would do nothing (p. 792).
			setAttribute(
				m_root->GetElementById("media-logical-add-" + index), "disabled", m_logical.size() >= g_maxConditions);
			setAttribute(m_root->GetElementById("media-logical-remove-" + index), "disabled", m_logical.size() <= 1);
		}
		return tookBack;
	}

	bool MediaRack::yesNoAttribute(const std::string& name) const
	{
		return std::any_of(m_attributes.begin(), m_attributes.end(), [&name](const Json& attribute)
			{ return attribute.at("name") == name && attribute.at("type") == "boolean"; });
	}

	void MediaRack::showLineValue(size_t index)
	{
		LogicalCondition& condition = m_logical[index];
		const std::string at = std::to_string(index);
		const bool yesNo = yesNoAttribute(condition.attribute);
		if (Rml::Element* row = m_root ? m_root->GetElementById("media-logical-row-" + at) : nullptr)
			row->SetClass("boolean", yesNo);
		// A text that is neither true nor false has no place in the list, and the field before it goes too.
		if (yesNo && condition.value != "true" && condition.value != "false")
			condition.value.clear();
		// The field shows the value in both cases: a line that takes another attribute keeps the one the list left,
		// so a list that goes empty says why.
		if (Rml::Element* field = m_root ? m_root->GetElementById("media-logical-value-" + at) : nullptr;
			field != nullptr && field->GetAttribute<Rml::String>("value", "") != condition.value)
			field->SetAttribute("value", condition.value);
		if (!yesNo)
			return;
		if (Rml::Element* list = m_root ? m_root->GetElementById("media-logical-bool-" + at) : nullptr)
			widgets::fill(*list, yesNoOptions(m_strings), yesNoChoice(condition.value));
	}

	Json MediaRack::logicalFilter() const
	{
		Json lines = Json::array();
		for (const LogicalCondition& condition : m_logical)
		{
			// A line that has nothing typed in it yet doesn't count, and neither does a range without its limits.
			if (condition.op != "isEmpty" && condition.value.empty())
				continue;
			if (condition.op == "inRange" && condition.to.empty())
				continue;
			Json line = {{"operator", condition.op}};
			if (!condition.attribute.empty())
				line["attributes"] = Json::array({condition.attribute});
			if (condition.op != "isEmpty")
				line["value"] = condition.value;
			if (condition.op == "inRange")
				line["to"] = condition.to;
			lines.push_back(std::move(line));
		}
		return lines;
	}

	void MediaRack::showSearch(const Json& found)
	{
		if (!m_root)
			return;
		if (Rml::Element* types = m_root->GetElementById("media-type"))
		{
			widgets::Options options = {{"", m_strings.text("mediaRack.allTypes")}};
			for (const auto& [type, name] : g_typeNames)
				options.emplace_back(type, m_strings.text(name));
			widgets::fill(*types, options, !m_place.type.empty() ? m_place.type : m_type);
		}
		if (Rml::Element* rating = m_root->GetElementById("media-rating"))
		{
			widgets::Options options = {{"0", m_strings.text("mediaRack.ratingAll")}};
			for (int stars = 1; stars <= 5; ++stars)
				options.emplace_back(std::to_string(stars), m_strings.plural("mediaRack.ratingAtLeast", stars));
			widgets::fill(*rating, options, std::to_string(m_rating));
		}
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
		// Hide Folders That Are Not Scanned (p. 807): the folders that no scan covers stay out of the list, while those
		// that a scanned folder is in stay, since they are the way to it.
		const bool hideUnscanned = viewSettingOn(m_viewSettings, g_hideUnscannedSetting);
		size_t folderCount = 0;
		for (const Json& each : folder.at("folders"))
		{
			MediaItem item;
			item.kind = MediaItem::Kind::Folder;
			item.id = each.at("path").get<std::string>();
			item.name = each.at("name").get<std::string>();
			item.scanned = each.at("scanned").get<bool>();
			item.within = each.at("within").get<bool>();
			item.containsScanned = each.at("containsScanned").get<bool>();
			if (hideUnscanned && !item.scanned && !item.within && !item.containsScanned)
				continue;
			++folderCount;
			items.push_back(std::move(item));
		}
		for (const Json& file : folder.at("files"))
			items.push_back(fileItem(file));
		m_shownFolder.scanned = folder.at("scanned").get<bool>();
		m_shownFolder.within = folder.at("within").get<bool>();
		const size_t total = folderCount + folder.at("total").get<size_t>();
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

	void MediaRack::showUserPresets(const Json& trackPresets, const Json& fxChains)
	{
		// The user's own presets (p. 762): the track presets and the FX chain presets of the settings folder.
		std::vector<MediaItem> items;
		for (const Json& preset : trackPresets.at("presets"))
		{
			MediaItem item;
			item.kind = MediaItem::Kind::TrackPreset;
			item.id = item.name = preset.at("name").get<std::string>();
			items.push_back(std::move(item));
		}
		for (const Json& preset : fxChains.at("presets"))
		{
			MediaItem item;
			item.kind = MediaItem::Kind::FxChainPreset;
			item.id = item.name = preset.at("name").get<std::string>();
			items.push_back(std::move(item));
		}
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
			for (const Tile& tile : g_tiles)
				rml += R"(<button class="media-tile" id="media-tile-)" + std::string(tile.id) + R"(" page=")" +
					std::string(tile.id) + R"(" help=")" + encode(m_strings.text(tile.help)) + R"(">)" +
					encode(m_strings.text(tile.text)) + "</button>";
		else if (m_place.page == Page::Presets)
			for (const PresetTile& each : g_presetTiles)
				rml += R"(<button class="media-tile" id="media-tile-)" + std::string(each.id) + R"(" page=")" +
					std::string(each.page) + R"(" type=")" + std::string(each.type) + R"(" help=")" +
					encode(m_strings.text(each.help)) + R"(">)" + encode(m_strings.text(each.text)) + "</button>";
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
		for (size_t page = 0; page < 9; ++page)
			m_root->SetClass("page-" + pageName(page), page == static_cast<size_t>(m_place.page));
		if (Rml::Element* place = m_root->GetElementById("media-place"))
			place->SetInnerRML(encode(m_place.name));
		setAttribute(m_root->GetElementById("media-back"), "disabled", m_historyAt == 0);
		setAttribute(m_root->GetElementById("media-forward"), "disabled", m_historyAt + 1 >= m_history.size());
		setAttribute(m_root->GetElementById("media-home"), "disabled", m_place.page == Page::Home);
		setAttribute(m_root->GetElementById("media-up"), "disabled", m_place.folder.empty());
		setAttribute(m_root->GetElementById("media-logical-toggle"), "checked", m_logicalOn);
		// The tiles and rows stay until the engine's answer brings others: one of them may be handling the click that
		// brought the rack here.
		showMessage("", false);
	}

	void MediaRack::showItems(std::vector<MediaItem> items, size_t total)
	{
		if (m_root == nullptr)
			return;
		// The pages that list rows hide the tiles, so their stale ones go: a tile's click must not find one hidden.
		if (Rml::Element* tiles = m_root->GetElementById("media-tiles"))
			tiles->SetInnerRML("");
		// The rows keep what was selected of them, by what each is (p. 785: a previewer that goes on with it).
		const std::set<std::string> chosen = chosenIds();
		m_items = std::move(items);
		// Shuffle Results shows what comes in a random order too (p. 779).
		if (m_shuffle)
			shuffleItems();
		renderItems(chosen);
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

	bool MediaRack::listsFiles() const
	{
		return m_place.page == Page::Library || m_place.page == Page::Browser;
	}

	std::string MediaRack::columnKey() const
	{
		const std::string type = !m_place.type.empty() ? m_place.type : m_type;
		return type.empty() ? std::string("all") : type;
	}

	bool MediaRack::columnShown(const std::string& attribute) const
	{
		const auto columns = m_columns.find(columnKey());
		if (columns != m_columns.end() && columns->is_object())
			if (const auto shown = columns->find(attribute); shown != columns->end())
				return shown->get<bool>();
		// What the set leaves out has its default (p. 778).
		return std::any_of(g_defaultColumns.begin(), g_defaultColumns.end(),
			[&attribute](const char* name) { return attribute == name; });
	}

	std::vector<std::string> MediaRack::shownColumns() const
	{
		std::vector<std::string> columns;
		if (!listsFiles())
			return columns;
		for (const Json& attribute : m_attributes)
		{
			const std::string name = attribute.at("name").get<std::string>();
			// The name has a column of its own, which always shows (p. 778).
			if (name != "name" && columnShown(name))
				columns.push_back(name);
		}
		return columns;
	}

	std::string MediaRack::columnTitle(const std::string& attribute) const
	{
		for (const auto& [known, id] : g_attributeNames)
			if (attribute == known)
				return m_strings.text(id);
		return attribute; // the name the user gave their own attribute
	}

	std::string MediaRack::cellText(const MediaItem& item, const std::string& attribute) const
	{
		const auto found = item.values.find(attribute);
		if (found == item.values.end() || found->is_null())
			return {};
		const Json& value = *found;
		if (attribute == "type")
			for (const auto& [type, id] : g_typeNames)
				if (value == type)
					return m_strings.text(id);
		if (value.is_boolean())
			return m_strings.text(value.get<bool>() ? "mediaAttributes.yes" : "mediaAttributes.no");
		if (!value.is_number())
			return value.is_string() ? value.get<std::string>() : value.dump();
		// What the scan read of a file has its unit, as the rows showed it before they had columns.
		const double amount = value.get<double>();
		if (attribute == "length")
			return number(amount, 2) + " s";
		if (attribute == "tempo")
			return number(amount, 2) + " BPM";
		if (attribute == "sampleRate")
			return number(amount, 0) + " Hz";
		// A number without a unit may have decimals, as a user attribute's own can: they show as they are.
		return number(amount, 2);
	}

	std::string MediaRack::rowName(const MediaItem& item) const
	{
		if (item.kind != MediaItem::Kind::File || m_viewSettings.value("showExtensions", true))
			return item.name;
		// Without its extension (Show File Extensions in Results List, p. 807), which the name ends with.
		const size_t dot = item.name.find_last_of('.');
		return dot == std::string::npos || dot == 0 ? item.name : item.name.substr(0, dot);
	}

	std::set<std::string> MediaRack::chosenIds() const
	{
		std::set<std::string> ids;
		for (const MediaItem& item : selected())
			ids.insert(item.id);
		return ids;
	}

	void MediaRack::renderItems(const std::set<std::string>& selectedIds)
	{
		Rml::Element* list = m_root ? m_root->GetElementById("media-list") : nullptr;
		if (list == nullptr)
			return;
		// A field that is typed in belongs to a row that this replaces: it comes back on the row of its file, with what
		// it holds, and the rebuild sends nothing, as only Enter and leaving the field do (p. 807).
		const std::optional<Typing> typed = typing();
		const std::set<std::string> chosen = selectedIds.empty() ? chosenIds() : selectedIds;
		const std::vector<std::string> columns = shownColumns();
		// The columns' header shows above the rows of the pages that list files (p. 778).
		if (Rml::Element* head = m_root->GetElementById("media-columns-head"))
		{
			std::string header;
			// The name has its column always, also when the user turned every other one off (p. 778).
			if (listsFiles())
			{
				header = R"(<span class="name">)" + encode(m_strings.text("mediaAttribute.name")) + "</span>";
				for (const std::string& column : columns)
					header += R"(<span)" + columnPlace(column, userAttribute(column)) + ">" +
						encode(columnTitle(column)) + "</span>";
			}
			head->SetInnerRML(header);
		}
		std::string rml;
		std::string value;
		for (size_t i = 0; i < m_items.size(); ++i)
		{
			const MediaItem& item = m_items[i];
			rml += R"(<listitem value=")" + std::to_string(i) + R"(" class="media-item )" + className(item) +
				(item.scanned ? " scanned" : "") + (draggable(item) ? "" : " not-draggable") +
				R"(" data-i18n-user=""><span class="name">)" + encode(rowName(item)) + "</span>";
			if (!listsFiles())
			{
				// A page without file columns shows what the row is, such as a plugin's vendor and format.
				if (!item.detail.empty())
					rml += R"(<span class="detail">)" + encode(item.detail) + "</span>";
			}
			else
			{
				for (const std::string& column : columns)
					rml += R"(<span)" + columnPlace(column, userAttribute(column)) +
						(editableValue(item, column) ? R"( media-attribute=")" + column + R"(")" : "") + ">" +
						encode(cellText(item, column)) + "</span>";
			}
			rml += "</listitem>";
			if (chosen.count(item.id) != 0)
				value += (value.empty() ? "" : ",") + std::to_string(i);
		}
		// The rows go as they are built, and the field that is typed in comes back with them (p. 807).
		m_rebuilding = typed.has_value();
		list->SetInnerRML(rml);
		list->SetAttribute("value", value);
		m_rebuilding = false;
		if (typed)
			resumeEdit(*typed);
	}

	bool MediaRack::userAttribute(const std::string& name) const
	{
		return std::any_of(m_attributes.begin(), m_attributes.end(),
			[&name](const Json& attribute) { return attribute.at("name") == name && attribute.at("group") == "user"; });
	}

	std::string MediaRack::attributeType(const std::string& name) const
	{
		for (const Json& attribute : m_attributes)
			if (attribute.at("name") == name)
				return attribute.value("type", std::string("string"));
		return {};
	}

	bool MediaRack::editableValue(const MediaItem& item, const std::string& attribute) const
	{
		// Only a file that the library knows has attributes to change (p. 807), and only those that
		// mediaLibrary.setAttributes takes: the library's own that the attributes dialog offers, and the user's.
		if (!viewSettingOn(m_viewSettings, g_editSetting) || item.kind != MediaItem::Kind::File || !item.inLibrary)
			return false;
		if (userAttribute(attribute))
			return true;
		return std::any_of(g_editableAttributes.begin(), g_editableAttributes.end(),
			[&attribute](const char* name) { return attribute == name; });
	}

	std::string MediaRack::editText(const MediaItem& item, const std::string& attribute) const
	{
		// What the field shows: the value as the library keeps it, not as the column shows it with its unit.
		const auto found = item.attributes.find(attribute);
		if (found == item.attributes.end() || found->is_null())
			return {};
		if (found->is_boolean())
			return m_strings.text(found->get<bool>() ? "mediaAttributes.yes" : "mediaAttributes.no");
		return found->is_string() ? found->get<std::string>() : found->dump();
	}

	void MediaRack::startEdit(const Rml::Element& cell, size_t row)
	{
		if (row >= m_items.size())
			return;
		const MediaItem& item = m_items[row];
		const auto attribute = cell.GetAttribute<Rml::String>("media-attribute", "");
		if (!editableValue(item, attribute))
			return;
		if (m_edit.cell)
		{
			// One cell at a time: what another one shows goes first.
			commitEdit();
			if (m_edit.cell)
				return;
		}
		// The file and the value it has now, which the value that is typed goes to, rather than the row it is in: a
		// scan that ends, or another client's change, may move the rows meanwhile (p. 807).
		m_edit.path = item.id;
		m_edit.attribute = attribute;
		m_edit.before = editText(item, attribute);
		m_edit.number = ++m_edits;
		auto* editing = const_cast<Rml::Element*>(&cell);
		editing->SetInnerRML(editField(m_edit.before));
		m_edit.cell = editing->GetObserverPtr();
		auto* field = editing->GetFirstChild();
		if (field == nullptr)
			return;
		field->Focus();
		// The field starts with its text selected: typing replaces the value.
		if (auto* input = rmlui_dynamic_cast<Rml::ElementFormControlInput*>(field); input != nullptr)
			input->SetSelectionRange(0, static_cast<int>(m_edit.before.size()));
	}

	std::optional<MediaRack::Typing> MediaRack::typing() const
	{
		const Rml::Element* cell = m_edit.cell.get();
		const Rml::Element* field = cell != nullptr ? cell->GetFirstChild() : nullptr;
		if (field == nullptr)
			return std::nullopt;
		Typing typed;
		typed.text = field->GetAttribute<Rml::String>("value", "");
		if (const auto* input = rmlui_dynamic_cast<const Rml::ElementFormControlInput*>(field); input != nullptr)
			input->GetSelection(&typed.start, &typed.end, nullptr);
		return typed;
	}

	Rml::Element* MediaRack::editCellIn(size_t row) const
	{
		const Rml::Element* list = m_root ? m_root->GetElementById("media-list") : nullptr;
		for (int i = 0; list != nullptr && i < list->GetNumChildren(); ++i)
		{
			const Rml::Element* item = list->GetChild(i);
			if (item == nullptr || item->GetAttribute<int>("value", -1) != static_cast<int>(row))
				continue;
			for (int j = 0; j < item->GetNumChildren(); ++j)
				if (Rml::Element* cell = item->GetChild(j);
					cell != nullptr && cell->GetAttribute<Rml::String>("media-attribute", "") == m_edit.attribute)
					return cell;
		}
		return nullptr;
	}

	void MediaRack::resumeEdit(const Typing& typed)
	{
		// The file whose value is typed may be in another row now, so the field goes to the row that it has.
		const auto found = std::find_if(
			m_items.begin(), m_items.end(), [this](const MediaItem& item) { return item.id == m_edit.path; });
		Rml::Element* cell = found == m_items.end() || !editableValue(*found, m_edit.attribute)
			? nullptr
			: editCellIn(static_cast<size_t>(std::distance(m_items.begin(), found)));
		if (cell == nullptr)
		{
			m_edit = Edit(); // the file is gone from the results, and the value with it
			return;
		}
		cell->SetInnerRML(editField(typed.text));
		m_edit.cell = cell->GetObserverPtr();
		Rml::Element* field = cell->GetFirstChild();
		if (field == nullptr)
			return;
		field->Focus();
		if (auto* input = rmlui_dynamic_cast<Rml::ElementFormControlInput*>(field); input != nullptr)
			input->SetSelectionRange(typed.start, typed.end);
	}

	void MediaRack::editLater(std::function<void()> task)
	{
		if (!m_actions.later)
		{
			task();
			return;
		}
		m_actions.later(
			[alive = std::weak_ptr<bool>(m_alive), task = std::move(task)]()
			{
				if (!alive.expired())
					task();
			});
	}

	void MediaRack::cancelEditLater()
	{
		const uint64_t number = m_edit.number;
		editLater(
			[this, number]
			{
				if (m_edit.number == number)
					cancelEdit();
			});
	}

	void MediaRack::commitEditLater()
	{
		// The edit that is sent is the one that the user left, not one that a click of the same go began.
		const uint64_t number = m_edit.number;
		editLater(
			[this, number]
			{
				if (m_edit.number == number)
					commitEdit();
			});
	}

	void MediaRack::commitEdit()
	{
		const Rml::Element* cell = m_edit.cell.get();
		const Rml::Element* field = cell != nullptr ? cell->GetFirstChild() : nullptr;
		// The file and the value it had when the edit began, not its row, which a rebuild of the rows may have given to
		// another file by now.
		const Edit edit = m_edit;
		m_edit = Edit();
		// The focus goes back to the list from the field that goes, as the history panel's rows do, while that field
		// has it: a user who went to another element, such as the search field, keeps the focus there.
		if (Rml::Context* context = m_root ? m_root->GetContext() : nullptr;
			context != nullptr && (context->GetFocusElement() == cell || context->GetFocusElement() == field))
			if (Rml::Element* list = m_root->GetElementById("media-list"))
				list->Focus();
		if (field == nullptr || edit.path.empty() || edit.attribute.empty())
			return;
		const auto typed = field->GetAttribute<Rml::String>("value", "");
		if (typed == edit.before)
		{
			renderItems(); // nothing changed: the column shows the value again
			return;
		}
		// The value goes by the attribute's type: a number, a yes or no, or the text as it is. An empty field takes the
		// value away, as null does (p. 798).
		Json value = nullptr;
		const std::string type = attributeType(edit.attribute);
		if (typed.empty())
		{
			value = nullptr;
		}
		else if (type == "boolean")
		{
			// Yes and No, as the attributes dialog writes them (p. 800), in any case, and as true and false.
			const std::string answer = text::asciiLower(typed);
			const bool yes = answer == "true" || answer == "1" || answer == "yes" ||
				answer == text::asciiLower(m_strings.text("mediaAttributes.yes"));
			const bool no = answer == "false" || answer == "0" || answer == "no" ||
				answer == text::asciiLower(m_strings.text("mediaAttributes.no"));
			if (!yes && !no)
			{
				showMessage(m_strings.text("mediaRack.yesOrNo"), true);
				renderItems();
				return;
			}
			value = yes;
		}
		else if (type == "number" || type == "integer")
		{
			const std::optional<double> parsed = parseNumber(typed);
			if (!parsed)
			{
				showMessage(m_strings.text("mediaRack.numberExpected"), true);
				renderItems();
				return;
			}
			if (edit.attribute == "rating")
			{
				const auto stars = static_cast<int>(std::lround(*parsed));
				if (stars < 1 || stars > 5)
				{
					showMessage(m_strings.text("mediaRack.ratingRange"), true);
					renderItems();
					return;
				}
				value = stars;
			}
			else
			{
				value = *parsed;
			}
		}
		else
		{
			value = typed;
		}
		const bool mine = userAttribute(edit.attribute);
		m_binding.send("mediaLibrary.setAttributes",
			{{"files", Json::array({edit.path})}, {mine ? "user" : "attributes", Json{{edit.attribute, value}}}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || result.ok())
					return; // mediaLibrary.changed brings the value the library took
				showMessage(result.error, true);
				renderItems();
			});
		renderItems();
	}

	void MediaRack::cancelEdit()
	{
		m_edit = Edit();
		if (Rml::Element* list = m_root ? m_root->GetElementById("media-list") : nullptr)
			list->Focus();
		renderItems();
	}

	void MediaRack::shuffleItems()
	{
		if (m_items.size() < 2)
			return;
		// A permutation that the run can repeat, from the count of shuffles so far, which the rack starts at a random
		// number so that the first shuffle of a run isn't the same order as every other run's; it never shows the order
		// the rows had, as a shuffle that came out the same would look as if the button did nothing (p. 779).
		std::mt19937 random(static_cast<uint32_t>(m_shuffles));
		std::vector<size_t> order(m_items.size());
		std::iota(order.begin(), order.end(), size_t{0});
		std::shuffle(order.begin(), order.end(), random);
		if (std::is_sorted(order.begin(), order.end()))
			std::swap(order[0], order[1]);
		std::vector<MediaItem> items;
		items.reserve(m_items.size());
		for (const size_t index : order)
			items.push_back(m_items[index]);
		m_items = std::move(items);
	}

	void MediaRack::loadView()
	{
		// What the setting leaves out has its default, so a client that saved only what it changed keeps the rest.
		m_binding.send("settings.get", {{"key", g_columnsSetting}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_columns = result.value.value("value", Json::object());
				if (!m_columns.is_object())
					m_columns = Json::object();
				showColumns();
				renderItems();
			});
		m_binding.send("settings.get", {{"key", g_viewSetting}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_viewSettings = result.value.value("value", Json::object());
				if (!m_viewSettings.is_object())
					m_viewSettings = Json::object();
				checkColumns();
				renderItems();
			});
	}

	void MediaRack::showColumns()
	{
		if (m_columnMenu)
		{
			std::string items;
			for (const Json& attribute : m_attributes)
			{
				const std::string name = attribute.at("name").get<std::string>();
				// The name has its column always (p. 778).
				if (name == "name")
					continue;
				items += R"(<menuitem type="toggle" media-column=")" + encode(name) + R"(")" +
					(userAttribute(name) ? R"( data-i18n-user="")" : "") + ">" + encode(columnTitle(name)) +
					"</menuitem>";
			}
			items += R"(<menuitem id="media-columns-none">)" + encode(m_strings.text("mediaRack.columnsNone")) +
				R"(</menuitem><menuitem id="media-columns-defaults">)" +
				encode(m_strings.text("mediaRack.columnsDefaults")) +
				R"(</menuitem><menuitem id="media-columns-all">)" + encode(m_strings.text("mediaRack.columnsAll")) +
				"</menuitem>";
			m_columnMenu->SetInnerRML(items);
		}
		checkColumns();
	}

	void MediaRack::checkColumns()
	{
		const auto check =
			[](Rml::Element* menu, const char* attribute, const std::function<bool(const std::string&)>& shown)
		{
			if (menu == nullptr)
				return;
			for (Rml::Element* item = menu->GetFirstChild(); item != nullptr; item = item->GetNextSibling())
			{
				if (!item->HasAttribute(attribute))
					continue;
				const bool on = shown(item->GetAttribute<Rml::String>(attribute, ""));
				if (item->HasAttribute("checked") == on)
					continue;
				if (on)
					item->SetAttribute("checked", "");
				else
					item->RemoveAttribute("checked");
			}
		};
		check(m_columnMenu.get(), "media-column", [this](const std::string& name) { return columnShown(name); });
		check(m_settingsMenu.get(), "media-setting",
			[this](const std::string& name) { return viewSettingOn(m_viewSettings, name); });
	}

	void MediaRack::setColumn(const std::string& attribute, bool shown)
	{
		if (attribute.empty() || columnShown(attribute) == shown)
			return;
		Json columns = m_columns;
		Json set = columns.value(columnKey(), Json::object());
		if (!set.is_object())
			set = Json::object();
		set[attribute] = shown;
		columns[columnKey()] = std::move(set);
		m_columns = std::move(columns);
		checkColumns();
		renderItems();
		m_binding.send("settings.set", {{"key", g_columnsSetting}, {"value", m_columns}});
	}

	void MediaRack::setColumns(const std::string& what)
	{
		Json columns = m_columns;
		if (what == "defaults")
		{
			// Use Defaults takes the media type's set away, which leaves every attribute its default (p. 778).
			columns.erase(columnKey());
		}
		else
		{
			Json set = Json::object();
			for (const Json& attribute : m_attributes)
			{
				const std::string name = attribute.at("name").get<std::string>();
				if (name == "name")
					continue;
				// Select None leaves the name alone, and All Available shows the columns that the files on show
				// have a value of (p. 778).
				if (what == "all")
					set[name] = std::any_of(m_items.begin(), m_items.end(),
						[&name](const MediaItem& item)
						{
							const auto found = item.values.find(name);
							return found != item.values.end() && !found->is_null();
						});
				else
					set[name] = false;
			}
			columns[columnKey()] = std::move(set);
		}
		if (columns == m_columns)
		{
			checkColumns();
			return;
		}
		m_columns = std::move(columns);
		checkColumns();
		renderItems();
		m_binding.send("settings.set", {{"key", g_columnsSetting}, {"value", m_columns}});
	}

	void MediaRack::setViewSetting(const std::string& name, bool on)
	{
		if (name.empty() || viewSettingOn(m_viewSettings, name) == on)
			return;
		m_viewSettings[name] = on;
		checkColumns();
		renderItems();
		// The File Browser's folders show or stay out at once.
		if (name == g_hideUnscannedSetting && m_place.page == Page::Browser)
			refresh();
		m_binding.send("settings.set", {{"key", g_viewSetting}, {"value", m_viewSettings}});
	}

	void MediaRack::showPreview()
	{
		if (!m_root)
			return;
		const std::vector<MediaItem> items = selected();
		const bool playable =
			!items.empty() && items.front().kind == MediaItem::Kind::File && items.front().type == "audio";
		Rml::Element* play = m_root->GetElementById("media-play");
		setAttribute(play, "disabled", !playable && m_previewing.empty());
		if (play != nullptr)
			play->SetClass("checked", !m_previewing.empty());
		setAttribute(m_root->GetElementById("media-loop"), "checked", m_loop);
		setAttribute(m_root->GetElementById("media-auto-play"), "checked", m_autoPlay);
		setAttribute(m_root->GetElementById("media-wait"), "checked", m_waitForPlay);
		setAttribute(m_root->GetElementById("media-link-tempo"), "checked", m_linkTempo);
		setAttribute(m_root->GetElementById("media-half"), "checked", m_speed == 0.5);
		setAttribute(m_root->GetElementById("media-double"), "checked", m_speed == 2.0);
		if (Rml::Element* transpose = m_root->GetElementById("media-transpose");
			transpose != nullptr && std::abs(transpose->GetAttribute<double>("value", 0.0) - m_transpose) > 1e-6)
			transpose->SetAttribute("value", m_transpose);
		if (Rml::Element* level = m_root->GetElementById("media-level");
			level != nullptr && std::abs(level->GetAttribute<double>("value", 1.0) - m_level) > 1e-6)
			level->SetAttribute("value", m_level);
		showWave();
		// The File Browser's buttons are for the folder selected, or the one shown.
		// One that is scanned with a folder around it can't be taken out alone.
		const MediaItem folder = browsedFolder();
		setAttribute(m_root->GetElementById("media-scan"), "disabled", folder.id.empty() || folder.within);
		setAttribute(m_root->GetElementById("media-scan"), "checked", !folder.id.empty() && folder.scanned);
		if (Rml::Element* insert = m_menu ? m_menu->GetElementById("media-insert") : nullptr)
			setAttribute(insert, "disabled",
				items.empty() ||
					std::any_of(items.begin(), items.end(), [](const MediaItem& item) { return !insertable(item); }));
		// Show in File Explorer takes one file and Delete files, not the folders and the presets (p. 779).
		const bool files = !items.empty() &&
			std::all_of(
				items.begin(), items.end(), [](const MediaItem& item) { return item.kind == MediaItem::Kind::File; });
		if (Rml::Element* show = m_menu ? m_menu->GetElementById("media-show-in-folder") : nullptr)
			setAttribute(show, "disabled", items.size() != 1 || !files);
		setAttribute(m_menu ? m_menu->GetElementById("media-delete") : nullptr, "disabled", !files);
		// Add Favorite works on one folder row (p. 771), and so does Rescan Folder, which reads a folder again that
		// the library scanned before, as Refresh Views is for those folders (p. 777).
		const bool oneFolder = items.size() == 1 && items.front().kind == MediaItem::Kind::Folder;
		setAttribute(m_menu ? m_menu->GetElementById("media-favorite-folder") : nullptr, "disabled", !oneFolder);
		const bool scannedFolder = oneFolder && (items.front().scanned || items.front().within);
		setAttribute(m_menu ? m_menu->GetElementById("media-rescan-folder") : nullptr, "disabled", !scannedFolder);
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
			go({Page::Browser, item.id, item.id, {}});
		else if (!insertable(item))
			showMessage(m_strings.text("mediaRack.cannotInsert"), true);
		else
			m_actions.insert({item});
	}

	void MediaRack::insertItems(const std::vector<MediaItem>& items)
	{
		if (items.empty())
			return;
		if (std::any_of(items.begin(), items.end(), [](const MediaItem& item) { return !insertable(item); }))
		{
			showMessage(m_strings.text("mediaRack.cannotInsert"), true);
			return;
		}
		m_actions.insert(items);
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
		if (const std::vector<MediaItem> items = selected();
			!items.empty() && items.front().kind == MediaItem::Kind::File && items.front().type == "audio")
			play(items.front().id);
	}

	void MediaRack::play(const std::string& file)
	{
		// The transpose field's value as it is now, whether its change event came yet or not.
		if (const Rml::Element* transpose = m_root ? m_root->GetElementById("media-transpose") : nullptr)
			m_transpose = std::clamp(transpose->GetAttribute<double>("value", 0.0), -24.0, 24.0);
		// A loop of slices plays at its own tempo: the tempo options and selection ranges don't apply to it.
		const bool loop = isLoopFile(file);
		const bool selection = m_selection && !m_linkTempo && !loop;
		Json parameters = {{"file", file}, {"position", selection ? m_selection->first : int64_t{0}},
			{"end", selection ? m_selection->second : g_wholeFile}, {"loop", m_loop}, {"level", m_level}};
		if (!loop)
		{
			if (m_speed != 1.0)
			{
				parameters["speed"] = m_speed;
				parameters["keepPitch"] = true; // Half and Double Speed keep the pitch (p. 785)
			}
			if (m_transpose != 0.0)
				parameters["transpose"] = m_transpose;
			if (m_linkTempo)
			{
				// Link to Project Tempo (p. 785): the file plays stretched from its own tempo to the project's at
				// the cursor. Its own tempo is the one the library attributes to it; without one the engine uses
				// the project's at the cursor, which stretches nothing.
				parameters["linkTempo"] = true;
				double fileTempo = 0.0;
				if (const std::vector<MediaItem> items = selected(); !items.empty())
				{
					const auto playing = std::find_if(
						items.begin(), items.end(), [&file](const MediaItem& item) { return item.id == file; });
					if (playing != items.end())
						if (const auto tempo = playing->attributes.find("tempo");
							tempo != playing->attributes.end() && tempo->is_number())
							fileTempo = tempo->get<double>();
				}
				if (fileTempo > 0.0)
					parameters["fileTempo"] = fileTempo;
			}
		}
		send("audition.start", parameters);
	}

	void MediaRack::stopPreview()
	{
		send("audition.stop", Json::object());
	}

	void MediaRack::savePreview()
	{
		++m_savesSent;
		m_binding.send("settings.set",
			{{"key", g_previewSetting},
				{"value",
					{{"loop", m_loop}, {"autoPlay", m_autoPlay}, {"waitForPlay", m_waitForPlay},
						{"linkTempo", m_linkTempo}, {"speed", m_speed}, {"transpose", m_transpose},
						{"level", m_level}}}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& /*result*/)
			{
				if (!alive.expired())
					--m_savesSent;
			});
	}

	float MediaRack::waveDpRatio() const
	{
		const Rml::Context* context = m_root ? m_root->GetContext() : nullptr;
		return context == nullptr ? 1.0F : context->GetDensityIndependentPixelRatio();
	}

	int64_t MediaRack::waveFrameAt(float x) const
	{
		Rml::Element* wave = m_wave.get();
		if (wave == nullptr || m_waveFrames <= 0)
			return 0;
		const double width = wave->GetClientWidth() / waveDpRatio();
		if (width <= 0.0)
			return 0;
		const double at = (x - wave->GetAbsoluteLeft()) / waveDpRatio();
		return std::clamp<int64_t>(std::llround(at / width * static_cast<double>(m_waveFrames)), 0, m_waveFrames);
	}

	void MediaRack::showWave()
	{
		const std::vector<MediaItem> items = selected();
		const bool show =
			!items.empty() && items.front().kind == MediaItem::Kind::File && items.front().type == "audio";
		const std::string file = show ? items.front().id : std::string();
		if (file != m_waveFile)
		{
			m_waveFile = file;
			m_waveFrames = 0;
			// A request for the file before is no longer selected: drop it, and its answer drops itself.
			if (m_waveJob != 0)
			{
				m_binding.send("job.cancel", {{"job", m_waveJob}});
				m_waveJob = 0;
			}
			m_waveAsked = false;
			m_selection.reset();
			showSelection();
			if (Rml::Element* wave = m_wave.get())
			{
				wave->RemoveAttribute("peakframes");
				if (auto* waveform = dynamic_cast<Waveform*>(wave))
					waveform->setPeaks({0.0, 1.0}, {});
			}
		}
		Rml::Element* wave = m_wave.get();
		if (m_waveFile.empty() || m_waveAsked || m_waveFrames != 0 || wave == nullptr)
			return;
		const int64_t pixels = std::clamp<int64_t>(static_cast<int64_t>(wave->GetClientWidth()), 1, 4096);
		if (pixels < 8)
			return; // not laid out yet: the next selection change draws it
		m_waveAsked = true;
		m_binding.send("audioFile.peaks", {{"file", m_waveFile}, {"pixels", pixels}, {"channels", Json::array({0})}},
			[this, file = m_waveFile, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (!result.ok())
				{
					if (file == m_waveFile)
						m_waveAsked = false;
					return;
				}
				const uint64_t job = result.value.at("job").at("id").get<uint64_t>();
				if (file != m_waveFile)
				{
					m_binding.send("job.cancel", {{"job", job}}); // selected another file meanwhile
					return;
				}
				m_waveJob = job;
				// The job may have ended before its command's result came: job.get tells.
				m_binding.send("job.get", {{"job", job}},
					[this, alive, job](const engine::Result& state)
					{
						if (alive.expired() || !state.ok())
							return;
						const Json& finished = state.value.at("job");
						if (finished.at("state") != "running" && finished.at("id").get<uint64_t>() == job)
							waveJobEnded(finished);
					});
			});
	}

	void MediaRack::waveJobEnded(const Json& job)
	{
		if (job.at("id").get<uint64_t>() != m_waveJob)
			return;
		m_waveJob = 0;
		m_waveAsked = false;
		if (job.at("state") != "done")
			return;
		const Json& result = job.at("result");
		if (!result.is_object() || result.at("file") != m_waveFile)
			return;
		m_waveFrames = result.at("frames").get<int64_t>();
		if (Rml::Element* wave = m_wave.get())
			wave->SetAttribute("peakframes", m_waveFrames);
		if (auto* waveform = dynamic_cast<Waveform*>(m_wave.get()))
		{
			std::vector<PeakColumns> columns;
			for (const Json& channel : result.at("channels"))
				columns.push_back(
					{channel.at("min").get<std::vector<int16_t>>(), channel.at("max").get<std::vector<int16_t>>()});
			waveform->setPeaks({0.0, static_cast<double>(m_waveFrames)}, std::move(columns));
		}
		showSelection();
	}

	void MediaRack::showSelection()
	{
		Rml::Element* selection = m_root ? m_root->GetElementById("media-selection") : nullptr;
		Rml::Element* wave = m_wave.get();
		if (selection == nullptr || wave == nullptr)
			return;
		if (!m_selection || m_waveFrames <= 0)
		{
			selection->SetClass("shown", false);
			return;
		}
		const double width = wave->GetClientWidth() / waveDpRatio();
		if (width <= 0.0)
			return;
		const double left = static_cast<double>(m_selection->first) / static_cast<double>(m_waveFrames) * width;
		const double span =
			static_cast<double>(m_selection->second - m_selection->first) / static_cast<double>(m_waveFrames) * width;
		selection->SetProperty(Rml::PropertyId::Left, {static_cast<float>(left), Rml::Unit::DP});
		selection->SetProperty(Rml::PropertyId::Width, {static_cast<float>(span), Rml::Unit::DP});
		selection->SetClass("shown", true);
	}
}
