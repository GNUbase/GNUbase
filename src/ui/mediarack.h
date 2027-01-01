// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/canvas.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	// What the media rack lists: a media file, an instrument, an effect, a preset or a folder.
	struct MediaItem
	{
		enum class Kind : uint8_t
		{
			File,
			Instrument,    // id: as channel.set takes it
			Effect,        // id: as plugin.insert takes it
			TrackPreset,   // id: as track.addFromPreset takes it
			FxChainPreset, // id: as channel.loadFxChainPreset takes it
			Folder,
		};
		Kind kind = Kind::File;
		std::string id; // a file's or folder's path, a preset's name
		std::string name;
		std::string detail;                               // a file's length and tempo, a plugin's vendor
		std::string type;                                 // a file's media type: "audio", "midi", ... (p. 781)
		bool inLibrary = false;                           // a file the media library knows, whose attributes can be set
		bool scanned = false;                             // a folder the media library scans
		bool within = false;                              // a folder scanned with one around it
		bool containsScanned = false;                     // a folder that a scanned folder of the library is in
		engine::Json attributes = engine::Json::object(); // a file's
		// The value of each attribute that a column of the results can show, by name, as mediaLibrary.get lists
		// them: the file's name, its media type, what the scan read of it and the attributes it was given (p. 778).
		engine::Json values = engine::Json::object();
	};

	// The media rack (#196, docs/features/media-rack.md, reference manual pp. 95-97, 761-807): the right zone's Media
	// tab. Its Home page has a tile for each of the others: Instruments, Effects, Loops & Samples (the media library's
	// files, mediaLibrary.search), Presets, User Presets, Favorites and the File Browser (mediaLibrary.browse). Above
	// them are Back, Forward, Up and Home, where it is, and a search field, which on the Home and Favorites pages
	// searches the library;
	// the files the results show have columns that the user sets up, the attributes that mediaLibrary.get lists, which
	// the user setting ui.mediaColumns keeps by media type, and a Rating Filter list (pp. 778, 781); Settings holds how
	// the browser shows its files, ui.mediaSettings (p. 807). Below them the previewer plays the selected audio file
	// with audition.start, with its waveform and selection ranges (pp. 783-785). What the user inserts with a double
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
			// Add Favorite (reference manual p. 771): the folder and whether its scan tries unknown file types, for
			// the dialog that names the favorite and adds it.
			std::function<void(const std::string& folder, bool unknownTypes)> nameFavorite;
			// Edit Attributes for files that the library knows.
			std::function<void(const std::vector<MediaItem>&)> editAttributes;
			// Show in File Explorer (reference manual p. 779): a file in the system's file manager.
			std::function<void(const std::string& file)> reveal;
			// Delete: deletes the files from the disk for good, after asking (reference manual p. 779).
			std::function<void(const std::vector<MediaItem>&)> deleteFiles;
			// Runs the task in the shell's next step (Shell::post): what an event handler changes that destroys the
			// element handling it, such as the tiles for the page a tile's click goes to.
			std::function<void(std::function<void()>)> later;
		};

		MediaRack(EngineBinding& binding, const StringTable& strings, Rml::Element& element, Actions actions);
		~MediaRack() override;
		MediaRack(const MediaRack&) = delete;
		MediaRack& operator=(const MediaRack&) = delete;
		MediaRack(MediaRack&&) = delete;
		MediaRack& operator=(MediaRack&&) = delete;

		// Whether items are being dragged.
		bool dragging() const { return m_dragStarted; }

		// The rack's pages; a page's name (pageName in mediarack.cpp) is its tile's id or its own.
		enum class Page : uint8_t
		{
			Home,
			Instruments,
			Effects,
			Library,
			Presets,
			TrackPresets,
			UserPresets,
			Favorites,
			Browser,
		};

	private:
		// A line of the logical filter (reference manual pp. 791-793): the attribute it looks at, or every one of them
		// for Any Attribute, one of the operators in mediarack.cpp, and the value with which it compares it, with a
		// second one for inRange.
		struct LogicalCondition
		{
			std::string attribute; // empty: any attribute
			std::string op = "contains";
			std::string value;
			std::string to;
		};

		// Where the rack is: a page, and the folder the Library or Browser page shows (empty for all of the library or
		// the folders to start from), with the name the user knows it by and the media type a preset page shows.
		struct Place
		{
			Page page = Page::Home;
			std::string folder;
			std::string name;
			std::string type;
		};

		// The value of the results list that is typed in (p. 807): its cell, and the file it belongs to by its path and
		// the value it had when the edit began, which a rebuild of the rows keeps it with, as the row it had may be
		// another one by then.
		struct Edit
		{
			Rml::ObserverPtr<Rml::Element> cell; // the cell, which has the field as its child
			std::string path;                    // the file's
			std::string attribute;               // the attribute it shows
			std::string before;                  // the value it had when the edit began
			uint64_t number = 0;                 // which edit it is, so that what an older one left to do does nothing
		};

		// What a field of the results holds, for the rebuild of the rows that replaces it.
		struct Typing
		{
			std::string text;
			int start = 0; // where the selection begins and ends, in characters
			int end = 0;
		};

		void ProcessEvent(Rml::Event& event) override;
		void clicked(const Rml::Element& target, const std::string& id);
		void changed(Rml::Event& event, const Rml::Element& target);
		void go(Place place, bool remember = true);
		// A tile's click: go, but in the shell's next step, as the page it goes to rebuilds the tiles the clicked one
		// is in.
		void goLater(Place place);
		// Back and Forward walk the places the rack was at, and going somewhere new drops those that Forward had
		// left (reference manual pp. 765, 773).
		void back();
		void forward();
		// Asks the engine for what the place shows.
		void refresh();
		// Sends a query whose answer show takes, unless the rack asked for something else meanwhile.
		void ask(const std::string& command, const engine::Json& parameters,
			std::function<void(const engine::Json& value)> show);
		void showSearch(const engine::Json& found);
		// The attributes a filter line can name, as mediaLibrary.get lists them (reference manual pp. 793-800).
		void loadAttributes();
		// Builds the logical filter's lines, and fills in what they show.
		void showLogical();
		// Fills in what the lines show, and returns whether one of them went back to Any Attribute, which the
		// files it finds may differ from those of the attribute it named.
		bool fillLogical();
		// Whether a filter line's attribute is one whose values are yes and no, which the line offers as Yes and No.
		bool yesNoAttribute(const std::string& name) const;
		// The value of the line at index in the control its attribute takes: a field, or for a yes-and-no
		// attribute a list of Yes and No.
		void showLineValue(size_t index);
		// The logical filter's lines as mediaLibrary.search takes them: those that the user filled in.
		engine::Json logicalFilter() const;
		void showFolder(const engine::Json& folder);
		void showPlugins(const engine::Json& plugins);
		void showFavorites(const engine::Json& library);
		void showUserPresets(const engine::Json& trackPresets, const engine::Json& fxChains);
		void showItems(std::vector<MediaItem> items, size_t total);
		// The rows whose names have the search field's text, for the pages that aren't the library's.
		std::vector<MediaItem> named(std::vector<MediaItem> items) const;
		// Whether the page lists the library's files, whose rows show the result columns (reference manual p. 778).
		bool listsFiles() const;
		// The media type whose columns show, or "all" for the files of every type.
		std::string columnKey() const;
		// The attributes that show as columns at the place the rack is at, after the name.
		std::vector<std::string> shownColumns() const;
		// Whether the attribute shows as a column there.
		bool columnShown(const std::string& attribute) const;
		// Reads the user settings ui.mediaColumns and ui.mediaSettings.
		void loadView();
		// Fills in the column menu with the attributes the library has, and checks the columns that show.
		void showColumns();
		// Checks the menu's items that show, from m_columns and m_viewSettings.
		void checkColumns();
		// A column of Set up Result Columns was turned on or off: ui.mediaColumns.
		void setColumn(const std::string& attribute, bool shown);
		// Select None, Use Defaults and All Available (p. 778): the columns of the media type shown.
		void setColumns(const std::string& what);
		// An item of the media browser's settings menu was turned on or off: ui.mediaSettings.
		void setViewSetting(const std::string& name, bool on);
		// The columns' header and the rows, from m_items, with the rows whose ids are chosen selected: those the
		// list has selected now unless it is given.
		void renderItems(const std::set<std::string>& selectedIds = {});
		// The ids of the rows that the list has selected.
		std::set<std::string> chosenIds() const;
		// A column's title in the string table, or the name the user gave their own attribute.
		std::string columnTitle(const std::string& attribute) const;
		// A file's text in a column.
		std::string cellText(const MediaItem& item, const std::string& attribute) const;
		// The type of an attribute's values, as mediaLibrary.get lists them.
		std::string attributeType(const std::string& name) const;
		// Whether the user can type the attribute's value in the results list (p. 807).
		bool editableValue(const MediaItem& item, const std::string& attribute) const;
		// The value that the field of a cell shows: the attribute's, without the unit the column adds.
		std::string editText(const MediaItem& item, const std::string& attribute) const;
		// Types a value in a cell of the results (p. 807): the cell becomes a field, with its value selected.
		void startEdit(const Rml::Element& cell, size_t row);
		// Sends what was typed in the cell that is edited, to the file that it belongs to, or puts the value back if it
		// isn't one the attribute takes.
		void commitEdit();
		// Puts the cell that is edited back as it was.
		void cancelEdit();
		// Runs the task in the shell's next step: sending a value and replacing the rows of the results goes after the
		// event that the field and its rows take part in.
		void editLater(std::function<void()> task);
		// Sends what the field that is typed in holds, unless another edit began meanwhile, in the shell's next step.
		void commitEditLater();
		// Puts the value that is typed in back, unless another edit began meanwhile, in the shell's next step.
		void cancelEditLater();
		// What the field that is typed in holds, and where its caret and selection are; none if no field is open.
		std::optional<Typing> typing() const;
		// Opens the field of the value that is typed in again, on the row that the file has now, with what was typed:
		// a rebuild of the rows sends nothing.
		void resumeEdit(const Typing& typed);
		// The cell that shows the attribute of the value that is typed in, in the row at index.
		Rml::Element* editCellIn(size_t row) const;
		// Shuffle Results: the rows in a random order (p. 779).
		void shuffleItems();
		// Whether the attribute is one the user defined, whose title and values are their own text.
		bool userAttribute(const std::string& name) const;
		// A row's name, with the file's extension unless Show File Extensions in Results List is off (p. 807).
		std::string rowName(const MediaItem& item) const;
		void showTiles();
		void showPlace();
		void showPreview();
		void showWave();
		void waveJobEnded(const engine::Json& job);
		void showSelection();
		void showMessage(const std::string& text, bool error);
		// Sends a command of the rack's own; a failure shows in the message line.
		void send(const std::string& command, const engine::Json& parameters);
		void open(const MediaItem& item);
		void insertItems(const std::vector<MediaItem>& items);
		std::vector<MediaItem> selected() const;
		// The folder the File Browser's buttons work on: the one selected, or else the one it shows. Its id is empty
		// where there is none.
		MediaItem browsedFolder() const;
		// Previews the selected file, or the one given.
		void preview();
		void play(const std::string& file);
		void stopPreview();
		void savePreview();
		// The selected file's frame at an x in the waveform, in device pixels from its left edge.
		int64_t waveFrameAt(float x) const;
		// The context's dp ratio, for the waveform's mouse positions.
		float waveDpRatio() const;

		EngineBinding& m_binding;
		const StringTable& m_strings;
		Actions m_actions;
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_menu;     // the rows' menu, in the document's body
		Rml::ObserverPtr<Rml::Element> m_tileMenu; // the favorites' menu, too
		Rml::ObserverPtr<Rml::Element> m_columnMenu;
		Rml::ObserverPtr<Rml::Element> m_settingsMenu;
		Rml::ObserverPtr<Rml::Element> m_wave; // the previewer's waveform, a Waveform
		Place m_place;
		std::vector<Place> m_history{m_place}; // where the rack was, and where it went back to
		size_t m_historyAt = 0;                // the place in it that the rack shows
		std::string m_search;
		std::string m_type;                                // the media type shown, empty for all
		std::map<std::string, std::string> m_filters;      // the attribute filter: values by attribute
		engine::Json m_attributes = engine::Json::array(); // what a filter line can name, from mediaLibrary.get
		std::vector<LogicalCondition> m_logical{{}};       // the logical filter's lines, at least one
		bool m_logicalOn = false;                          // Logical, where the attribute lists don't filter
		// The user setting ui.mediaColumns: by media type ("all" for every one), the attributes that show as
		// columns there and whether each does (p. 778).
		engine::Json m_columns = engine::Json::object();
		engine::Json m_viewSettings = engine::Json::object(); // ui.mediaSettings
		int m_rating = 0;                                     // the rating filter: the fewest stars (p. 781)
		std::vector<MediaItem> m_items;                       // the rows
		bool m_shuffle = false;                               // Shuffle Results (p. 779)
		uint64_t m_shuffles = 0;   // how many of its orders the rack made, from a random number of its own at the start
		Edit m_edit;               // the value of the results that is typed in (p. 807)
		uint64_t m_edits = 0;      // how many of its edits the rack began
		bool m_rebuilding = false; // the rows of the results are being replaced
		std::vector<MediaItem> m_favorites; // the tiles of the Favorites page
		MediaItem m_shownFolder;            // whether the folder that the File Browser shows is scanned
		std::string m_menuFolder;           // the favorite whose menu is open
		uint64_t m_asked = 0;               // counts the queries, so that only the last one's answer shows
		std::string m_previewing;           // the file that plays
		bool m_localPreview = true;         // Space previews (transport.playbackToggleLocalPreview)
		bool m_loop = false;
		bool m_autoPlay = false;
		bool m_waitForPlay = false; // Wait for Project Play (p. 784)
		bool m_transportPlaying = false;
		bool m_scanWaiting = false; // the scan waits for the transport to stop (p. 807)
		bool m_linkTempo = false;   // Link to Project Tempo (p. 785)
		double m_speed = 1.0;       // Half Speed 0.5, Double Speed 2 (p. 785)
		double m_transpose = 0.0;   // semitones (p. 784)
		double m_level = 1.0;
		std::optional<std::pair<int64_t, int64_t>> m_selection; // the selection range, in the file's frames
		std::string m_waveFile;                                 // the file whose waveform shows
		int64_t m_waveFrames = 0;                               // its frames
		bool m_waveAsked = false;                               // a peaks job is on its way
		uint64_t m_waveJob = 0;                                 // the audioFile.peaks job, 0 for none
		double m_waveX = 0.0;             // where the selection drag started, in dp from the wave's left
		int m_waveEdge = 0;               // the selection edge the drag holds: -1 left, 1 right, 0 none
		bool m_waveDown = false;          // the mouse is down on the waveform
		int m_savesSent = 0;              // the previewer's settings.set that aren't answered yet
		std::vector<MediaItem> m_dragged; // what a mouse button went down on
		bool m_dragStarted = false;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
		std::vector<Subscription> m_subscriptions;
	};
}
