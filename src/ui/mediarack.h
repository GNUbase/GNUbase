// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace gnubase::ui
{
	// What the media rack lists: a media file, an instrument, an effect, a track preset or a folder.
	struct MediaItem
	{
		enum class Kind : uint8_t
		{
			File,
			Instrument, // id: as channel.set takes it
			Effect,     // id: as plugin.insert takes it
			TrackPreset,
			Folder,
		};
		Kind kind = Kind::File;
		std::string id; // a file's or folder's path, a preset's name
		std::string name;
		std::string detail;                               // a file's length and tempo, a plugin's vendor
		std::string type;                                 // a file's: "audio" or "midi"
		bool inLibrary = false;                           // a file the media library knows, whose attributes can be set
		bool scanned = false;                             // a folder the media library scans
		bool within = false;                              // a folder scanned with one around it
		engine::Json attributes = engine::Json::object(); // a file's
	};

	// The media rack (#196, docs/features/media-rack.md, reference manual pp. 95-97, 761-772): the right zone's Media
	// tab. Its Home page has a tile for each of the others: Instruments, Effects, Loops & Samples (the media library's
	// files, mediaLibrary.search), Track Presets, Favorites and the File Browser (mediaLibrary.browse). Above them are
	// Back, Home, where it is, and a search field, which on the Home and Favorites pages searches the library; below
	// them the previewer, which plays the selected audio file with audition.start. What the user inserts with a double
	// click or its menu, or drags out, goes to the app, which owns the project window. Use it on the UI thread; the
	// binding and the strings must outlive it.
	class MediaRack final : private Rml::EventListener
	{
	public:
		struct Actions
		{
			std::function<void(const std::vector<MediaItem>&)> insert;
			// Items dragged out of the rack, with the release in the pixels of the rack's window.
			std::function<void(const std::vector<MediaItem>&, float x, float y)> drop;
			std::function<void(std::function<void(const std::string& folder)>)> chooseFolder;
			// Edit Attributes for files that the library knows.
			std::function<void(const std::vector<MediaItem>&)> editAttributes;
		};

		MediaRack(EngineBinding& binding, const StringTable& strings, Rml::Element& element, Actions actions);
		~MediaRack() override;
		MediaRack(const MediaRack&) = delete;
		MediaRack& operator=(const MediaRack&) = delete;
		MediaRack(MediaRack&&) = delete;
		MediaRack& operator=(MediaRack&&) = delete;

		// Whether items are being dragged.
		bool dragging() const { return m_dragStarted; }

	private:
		enum class Page : uint8_t
		{
			Home,
			Instruments,
			Effects,
			Library,
			TrackPresets,
			Favorites,
			Browser,
		};
		// Where the rack is: a page, and the folder the Library or Browser page shows (empty for all of the library or
		// the folders to start from), with the name the user knows it by.
		struct Place
		{
			Page page = Page::Home;
			std::string folder;
			std::string name;
		};

		void ProcessEvent(Rml::Event& event) override;
		void clicked(const Rml::Element& target, const std::string& id);
		void changed(Rml::Event& event, const Rml::Element& target);
		void go(Place place, bool remember = true);
		void back();
		// Asks the engine for what the place shows.
		void refresh();
		// Sends a query whose answer show takes, unless the rack asked for something else meanwhile.
		void ask(const std::string& command, const engine::Json& parameters,
			std::function<void(const engine::Json& value)> show);
		void showSearch(const engine::Json& found);
		void showFolder(const engine::Json& folder);
		void showPlugins(const engine::Json& plugins);
		void showFavorites(const engine::Json& library);
		void showItems(std::vector<MediaItem> items, size_t total);
		// The rows whose names have the search field's text, for the pages that aren't the library's.
		std::vector<MediaItem> named(std::vector<MediaItem> items) const;
		void showTiles();
		void showPlace();
		void showPreview();
		void showMessage(const std::string& text, bool error);
		// Sends a command of the rack's own; a failure shows in the message line.
		void send(const std::string& command, const engine::Json& parameters);
		void open(const MediaItem& item);
		std::vector<MediaItem> selected() const;
		// The folder the File Browser's buttons work on: the one selected, or else the one it shows. Its id is empty
		// where there is none.
		MediaItem browsedFolder() const;
		// Previews the selected file, or the one given.
		void preview();
		void play(const std::string& file);
		void stopPreview();
		void savePreview();

		EngineBinding& m_binding;
		const StringTable& m_strings;
		Actions m_actions;
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_menu;     // the rows' menu, in the document's body
		Rml::ObserverPtr<Rml::Element> m_tileMenu; // the favorites' menu, too
		Place m_place;
		std::vector<Place> m_back;
		std::string m_search;
		std::string m_type;                           // the media type shown, empty for all
		std::map<std::string, std::string> m_filters; // the attribute filter: values by attribute
		std::vector<MediaItem> m_items;               // the rows
		std::vector<MediaItem> m_favorites;           // the tiles of the Favorites page
		MediaItem m_shownFolder;                      // whether the folder that the File Browser shows is scanned
		std::string m_menuFolder;                     // the favorite whose menu is open
		uint64_t m_asked = 0;                         // counts the queries, so that only the last one's answer shows
		std::string m_previewing;                     // the file that plays
		bool m_localPreview = true;                   // Space previews (transport.playbackToggleLocalPreview)
		bool m_loop = false;
		bool m_autoPlay = false;
		double m_level = 1.0;
		int m_savesSent = 0;              // the previewer's settings.set that aren't answered yet
		std::vector<MediaItem> m_dragged; // what a mouse button went down on
		bool m_dragStarted = false;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
		std::vector<Subscription> m_subscriptions;
	};
}
