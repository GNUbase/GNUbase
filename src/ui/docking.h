// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/shell.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace Rml
{
	class Context;
	class ElementDocument;
}

// The docking system (#56): windows built from zones, tab groups, splitters and strips, and panels that dock in a zone
// or open in a window of their own. docs/features/docking.md describes it.
namespace gnubase::ui
{
	class KeyCommands;
	class StringTable;

	// Asks the docking system to arrange element's sections (Docking::arrangeSections) through the event
	// g_sectionsAddedEvent, which bubbles to the document: for code that builds containers of sections or setup panes
	// without a Docking at hand, such as the key editor's toolbar. Nothing happens outside a docking window.
	inline constexpr const char* g_sectionsAddedEvent = "sectionsadded";
	void sectionsAdded(Rml::Element& element);

	// The markup of a setup pane, a menu with this id, of the set's sections, for code that builds one (see setup=
	// below): Save Preset with the presets, Show All, Reset All and the sections.
	std::string setupPaneRml(const std::string& id, const std::string& set);

	// What a docking window can show in a zone's tab group or in a window of its own, e.g. the mixer.
	struct Panel
	{
		std::string id;     // e.g. "mixer"
		std::string title;  // the string-table id of its tab's and its window's title, e.g. "panel.mixer"
		std::string window; // the docking window it docks in, e.g. "project"
		std::string zone;   // its zone there, e.g. "lower"
		// Fills the element the panel shows in, wherever it is shown; what it returns lives as long as the panel shows
		// there. Optional.
		std::function<std::shared_ptr<void>(Rml::Element& element)> create;
		// Its tab starts hidden, until setTabHidden or open shows it: the layout remembers that it did.
		bool hidden = false;
	};

	// A strip of a docking window that can dock at the window's top or bottom, or float in a window of its own (#1322),
	// such as the project window's transport bar. create fills the strip's element in that window; the strip's element
	// in the docking window keeps what it shows while the strip floats.
	struct Strip
	{
		std::string id;     // the strip attribute's value, e.g. "transportBar"
		std::string window; // the docking window it belongs to, e.g. "project"
		std::string title;  // the string-table id of the floating window's title, e.g. "windowLayout.statusLine"
		// Fills the strip's element in its window of its own; what it returns lives as long as the strip floats there.
		// Optional: without it the strip can dock but not float.
		std::function<std::shared_ptr<void>(Rml::Element& element)> create;
	};

	// The layout of every docking window and panel, kept in the user setting ui.layout: the UI changes it with
	// settings.set through the binding and follows settings.changed, so MCP and Lua change the layout the same way.
	// A document becomes a docking window with attach; its elements say what they are by attributes:
	//
	//   zone="main|channel|left|..."  a zone; every zone but main gets a <tabset> with its panels. size="240" and
	//                                 hidden give its default size in dp and visibility. Its size is its width, or
	//                                 its height in a flex column. tabbar="bottom" puts its tabs at its bottom.
	//   splitter for="left"           the splitter that sizes that zone or resizable element (resize="next" for one
	//                                 after it); hidden with the zone, and a double click hides the zone
	//   resizable="trackList"         an element inside a zone that a splitter sizes, such as the track list; size
	//                                 gives its default size in dp, its width, or its height in a flex column
	//   strip="infoLine"              a strip, such as the info line; hidden gives its default. The body has the
	//                                 class no-<strip> while it is hidden, for strips that are part of other elements
	//                                 such as the event display's overview line. A strip registered with addStrip can
	//                                 also dock at the window's top or bottom, or float in a window of its own if it
	//                                 has a create (#1322): ui.layout keeps that as its entry's place, and the strip's
	//                                 element moves above or below the zones as it says. Such a strip gets the state
	//                                 class .movable and a grip (.strip-grip) at its start that a drag moves it by,
	//                                 with a drop indicator (.strip-drop, .top or .bottom) at the window's edge
	//   strip-place="top|bottom|floating"  a menu item, in a strip's context menu, that docks the strip there or floats
	//                                 it; checked follows where the strip is. A registered strip's context menu gets
	//                                 them from the docking system if it has none
	//   zone-panel="channelOverview"  a panel inside a zone, such as the mixer window's Channel Overview, with hidden
	//                                 as its default. It stays where it is, a toggle shows and hides it as a strip's
	//                                 does, and ui.layout keeps it with the window's strips
	//   toggle="left|infoLine"        a button or menu item that shows or hides the zone, strip or panel; checked
	//                                 follows it
	//   hide="lower"                  a button that hides the zone or strip, such as Close Lower Zone
	//   sections="channel"            a container of sections of that set, such as each of the mixer's channels; its
	//                                 children with section="eq" (label="EQ", default="hidden") are the sections, in
	//                                 the user's order and hidden with the class .hidden. The first container says
	//                                 which sections a set has and their default order, and later ones add those it
	//                                 lacks; containers added later go through arrangeSections
	//   fit="room"                    a container of sections that shows only those it has room for: the shown
	//                                 sections before its .spacer that don't fit in its width get the state class
	//                                 .no-room, the last first, and show again once it has room for them. Its style
	//                                 must keep the widths they need, so they stay laid out, out of the flow
	//   divider="left|right"          a section of a fit="room" container that, while shown, keeps the sections
	//                                 before it (left) or after it (right) shown, as the reference's dividers
	//   fit="spare"                   an element in a section of a fit="room" container that goes before any
	//                                 section does, the last one first: it gets .no-room while the sections fit only
	//                                 without it, and its style keeps its width the same way
	//   setup="channel"               a setup pane's list of the set's sections, which the docking system fills with a
	//                                 toggle button per section (setup-section="eq"); a button dragged onto another
	//                                 moves its section there, and Alt+Up and Alt+Down move the focused one, and its
	//                                 section, one place
	//   setup-all="channel"           a button that shows every section of the set (Show All)
	//   setup-reset="channel"         a button that gives the set its default order and hidden sections (Reset All)
	//   setup-presets="channel"       the set's presets from the user setting ui.setupPresets, which the docking system
	//                                 fills with a button per preset (setup-preset="name") that recalls it
	//   setup-preset-save="channel"   a button that names the set's order and hidden sections as a preset in a dialog
	//                                 (setup-preset.rml next to the panel window's document) and saves it
	//
	// Zones get the state class .hidden when hidden and .focused while the keyboard focus is in them; strips get
	// .hidden. A tab is dragged onto another to move it there; a right click on the tabs opens the zone's tab menu,
	// with Open in Separate Window and an item to show or hide each tab. A panel in a window of its own has a Dock
	// button (#dock), and closing the window docks it too; a panel of an app window that addWindow opens and closes
	// shows in a window of its own only while that one is open. A docking window's or a panel window's document that
	// live reload loads again (ui/livereload.h) is attached in its place: what the panels' create returned for the old
	// one goes first, then they fill the new one. Use it on the UI thread; the engine, the binding and the shell must
	// outlive it.
	class Docking final : private Rml::EventListener
	{
	public:
		// panelWindow is the document for panels in windows of their own, with an element #panel-content; hiddenWindows
		// opens those windows hidden, for tests.
		Docking(engine::Engine& engine, EngineBinding& binding, Shell& shell, const StringTable& strings,
			std::filesystem::path panelWindow, bool hiddenWindows = false);
		~Docking() override;
		Docking(const Docking&) = delete;
		Docking& operator=(const Docking&) = delete;
		Docking(Docking&&) = delete;
		Docking& operator=(Docking&&) = delete;

		// Adds a panel, after those of its zone that are there already. Throws std::invalid_argument if a panel has
		// its id.
		void add(Panel panel);

		// Adds a movable strip of a docking window, such as the project window's transport bar. Throws
		// std::invalid_argument if a strip has its id.
		void addStrip(Strip strip);

		// Makes the document the docking window of that name and lays it out.
		void attach(const std::string& name, Rml::ElementDocument& document);

		// The UI commands that show and hide zones and strips and go through tabs, with the reference's keys.
		void addKeyCommands(KeyCommands& keys);

		// Hides the menu bars of all docking windows, and of those opened later, with the toggles that show them, as
		// the OS's menu bar has the menus (macOS, reference manual p. 55).
		void hideMenuBars();

		// Gives the keyboard focus to the zone of the docking window as Tab does: to the control that had it last in
		// the zone, or else its main control. False if the zone isn't shown.
		bool focus(const std::string& window, const std::string& name);

		// The layout as ui.layout has it: what the user changed, without the defaults.
		const engine::Json& layout() const { return m_layout; }

		// Changes to the layout, applied at once and saved in ui.layout.
		// name is a zone, or a strip.
		void setVisible(const std::string& window, const std::string& name, bool visible);
		bool visible(const std::string& window, const std::string& name) const;
		// Where a strip is: "top" or "bottom" of its window, or "floating" in a window of its own; its place in the
		// document when ui.layout says nothing. Only a strip registered with addStrip with a create floats.
		std::string stripPlace(const std::string& window, const std::string& name) const;
		// Docks the strip at the window's top or bottom, or floats it in a window of its own: "top", "bottom" or
		// "floating"; anything else does nothing.
		void setStripPlace(const std::string& window, const std::string& name, const std::string& place);
		// name is a zone, or a resizable element. Before a window is attached, only names seen when it was attached
		// before are known; other names are refused and logged.
		void setSize(const std::string& window, const std::string& name, double dp);
		void showTab(const std::string& id);
		void stepTab(const std::string& window, const std::string& name, int step); // +1 the next, -1 the previous
		void moveTab(const std::string& id, const std::string& before);             // to that panel's place
		void setTabHidden(const std::string& id, bool hidden);
		void setFloating(const std::string& id, bool floating);
		// set is a set of sections, such as "channel"; before is the section whose place it takes.
		void moveSection(
			const std::string& window, const std::string& set, const std::string& id, const std::string& before);
		void setSectionHidden(const std::string& window, const std::string& set, const std::string& id, bool hidden);
		// Show All: every section of the set, saving the layout once.
		void showAllSections(const std::string& window, const std::string& set);
		std::vector<std::string> sections(const std::string& window, const std::string& set) const; // in order
		// Reset All: the set's default order and hidden sections. reset hears of every Reset All, also of a set that
		// had them already, e.g. to fit the window to its sections again (#1612).
		void resetSections(const std::string& window, const std::string& set);
		void onReset(std::function<void(const std::string& window, const std::string& set)> reset)
		{
			m_reset = std::move(reset);
		}
		// The set's presets in ui.setupPresets, which all windows share: saving one replaces that of the same name;
		// recalling one that isn't there does nothing. Sections a preset lacks keep their defaults' order after its.
		void savePreset(const std::string& window, const std::string& set, const std::string& name);
		void recallPreset(const std::string& window, const std::string& set, const std::string& name);
		// Arranges containers of sections added or rebuilt after attach, such as a new mixer channel: element, and the
		// containers and setup panes in it, get the user's order and hidden sections. A set the window doesn't know yet
		// is learned from its first container there, which fills the set's setup panes, and a section it doesn't know
		// yet from the first container that has it. Call it once element is in a docking window's document or in a
		// panel or strip document of one; anything else is left alone. A docked panel's content is arranged when its
		// tab group is built, so what create makes then needn't call this; what the panel adds later, such as a new
		// channel in the lower-zone mixer, and what it fills only once it starts to show, must.
		void arrangeSections(Rml::Element& element);
		// Shows the panel as its zone's active tab, with the zone shown; a panel in a window of its own stays there,
		// and its window comes to the front with the keyboard focus, restored if it is minimized.
		void open(const std::string& id);

		// The window a panel shows in on its own, or null while it is docked.
		Window* windowOf(const std::string& panel);

		// The window a floating strip shows in on its own, or null while it is docked.
		Window* stripWindow(const std::string& id);

		// A top-level window of the app that ui.layout keeps under windows, by name (#163): whether it is open (open,
		// closed by default), its bounds and its monitor's name. current gives its window, 0 or one that is gone while
		// it is closed; setOpen opens or closes it, and is empty for the main window, which is always open and takes
		// its bounds from ui.layout at once. ui.layout gets a window's bounds once it opens, moves or resizes, and
		// whether it is open when that changes. Another client's ui.layout, such as a workspace's
		// (workspace.activate), opens, closes and places the windows as it says; placed then runs for an open window
		// it gave the bounds of that ui.layout, e.g. to scale them to the UI scale now (#2143).
		void addWindow(const std::string& name, std::function<WindowId()> current,
			std::function<void(bool open)> setOpen = {}, std::function<void()> placed = {});
		// Where the window should open: its bounds in ui.layout, on a connected monitor (restore in ui/displays.h);
		// none if ui.layout has none.
		std::optional<Rect> bounds(const std::string& name) const;
		// Puts into ui.layout now, rather than at the next check twice a second, which windows are open and where they
		// and the panels in windows of their own are, e.g. right after a window opened or closed.
		void saveWindows();
		// The width the app fitted the window to, kept in its ui.layout entry as fittedWidth: a window whose bounds
		// still have that width wasn't sized by the user since, e.g. a transport panel that follows its sections
		// (#1527). None if ui.layout has none. A width set goes to the engine with the next save, such as saveWindows,
		// which saves it also when no window moved.
		std::optional<int> fittedWidth(const std::string& name) const;
		void setFittedWidth(const std::string& name, int width);
		// The page the window shows, kept in its ui.layout entry as page, so with workspaces too; empty if ui.layout
		// has none. It goes to the engine as fittedWidth does.
		std::string windowPage(const std::string& name) const;
		void setWindowPage(const std::string& name, const std::string& page);
		// The UI scale the window's bounds in ui.layout were saved at, kept in its entry as uiScale, for a window whose
		// size follows the UI scale, such as the time display window (#2143). None if ui.layout has none. Like a
		// fitted width, a scale set goes to the engine with the next save.
		std::optional<float> boundsScale(const std::string& name) const;
		void setBoundsScale(const std::string& name, float scale);

		// Whether a panel shows: in a window of its own, or as its zone's active tab while the zone shows. What create
		// returned stays while the panel's tab is hidden behind another one or its zone is, e.g. to refresh it only
		// once it shows again.
		bool showing(const std::string& id) const;

	private:
		// Where a panel shows: a tab of its zone, or a window of its own.
		struct Shown
		{
			Rml::Element* element = nullptr;         // what create filled
			Rml::ElementPtr parked;                  // the element while its tab group is rebuilt
			std::shared_ptr<void> content;           // what create returned
			WindowId window = 0;                     // its window, if it has one
			Rml::ObserverPtr<Rml::Element> document; // that window's document
		};

		struct Section
		{
			std::string id;
			std::string label;
			bool hidden = false; // by default
		};

		// The zone and resizable names a docking window's last attached document had, so that a size set before it
		// is attached again knows where it goes.
		struct SizeNames
		{
			std::set<std::string> zones;
			std::set<std::string> resizables;
		};

		struct Attached
		{
			Rml::ObserverPtr<Rml::Element> document;
			std::map<std::string, std::vector<std::string>> tabs; // the tabs each zone's tab group shows, in order
			std::map<std::string, std::vector<Section>> sections; // each set's, in the document's order
			std::map<std::string, std::string> stripDefaults;   // each strip's place in the document, "top" or "bottom"
			std::vector<Rml::ObserverPtr<Rml::Element>> fits;   // its containers with fit="room"
			std::vector<Rml::ObserverPtr<Rml::Element>> strips; // its elements with a strip attribute
			Rml::ObserverPtr<Rml::Element> stripDrop;           // the drop indicator of its movable strips (#1322)
		};

		// Where a strip shows while it floats: a window of its own.
		struct StripShown
		{
			std::shared_ptr<void> content;                    // what create returned
			WindowId window = 0;                              // its window, if it has one
			Rml::ObserverPtr<Rml::Element> document;          // that window's document
			std::vector<Rml::ObserverPtr<Rml::Element>> fits; // its containers with fit="room"
			std::optional<Rect> normal; // its bounds while a menu that opened in it has it grown (#2443)
		};

		void ProcessEvent(Rml::Event& event) override;
		// Gives the keyboard focus to the zone step zones on from the one from is in, among the shown zones of its
		// document, around the ends: to the control that had it last in the zone, if that is still shown, or else to
		// the zone's main control (its maincontrol attribute), or else to the zone. False if the document has none.
		bool focusZone(Rml::Element& from, int step);
		bool focusIn(Rml::Element& zone); // the focus into the zone, as focusZone does
		// Runs the command that Tab, with the modifiers the keydown event has, is bound to, before the document moves
		// the focus between its controls; false if there is none.
		bool pressTab(Rml::Element& target, const Rml::Event& event);
		void listen(Rml::Element& document, bool on);
		void makeMenus(const std::string& name, Attached& attached);
		static std::vector<Rml::Element*> elements(Rml::Element& root, const std::string& selector);

		const Panel* panel(const std::string& id) const;
		const Strip* strip(const std::string& id) const;
		bool floats(const std::string& id) const; // registered with a create, so that it can float
		// Gives the movable strips of the docking window the state class .movable, a grip (.strip-grip) at their start
		// and the dock items in their context menus, where they don't have them yet, e.g. after their content was made
		// again, and the window a drop indicator (.strip-drop); whether that changed the document.
		bool prepareStrips(const std::string& window, Attached& attached);
		// The strip's entry in ui.layout as an object, keeping what a boolean there said about its visibility.
		engine::Json& stripEntry(const std::string& window, const std::string& name);
		engine::Json& zone(const std::string& window, const std::string& zone);
		// Where ui.layout has the size of a zone or a resizable element, or null if the name is neither or can't be
		// told before the window is attached.
		engine::Json* size(const std::string& window, const std::string& name);
		Rml::Element* element(const std::string& window, const std::string& selector) const;
		std::string windowOf(const Rml::Element& element) const; // the docking window it is in
		// Section setup also belongs to the owner while a panel floats; other panel controls keep their own context.
		std::string sectionWindowOf(const Rml::Element& element) const;
		std::string windowIn(Window& window) const; // the docking window shown there
		std::vector<std::string> tabs(const std::string& window, const std::string& name) const; // in order
		std::vector<std::string> shownTabs(const std::string& window, const std::string& name) const;
		// Whether the panel's tab is hidden: the zone's list of hidden tabs says so, or it starts hidden and the user
		// has not shown it.
		bool tabHidden(const Panel& panel) const;
		// The index of the zone's active tab in shown, its shownTabs: the one ui.layout names, or the first.
		size_t activeTab(
			const std::vector<std::string>& shown, const std::string& window, const std::string& name) const;
		const Section* section(const std::string& window, const std::string& set, const std::string& id) const;
		bool sectionHidden(const std::string& window, const std::string& set, const std::string& id) const;
		engine::Json& sectionsJson(const std::string& window, const std::string& set);
		// Learns the sections that the containers in root, root too, have and the window doesn't know yet, and fills
		// their sets' setup panes. Whether it learned one. addedButtons says whether it added buttons to a setup pane.
		static bool learnSections(Attached& attached, Rml::Element& root, bool* addedButtons = nullptr);
		// The elements in root, root too, that have the attribute name, or that have it with the value.
		static std::vector<Rml::Element*> elementsWith(Rml::Element& root, const char* name);
		static std::vector<Rml::Element*> elementsWith(Rml::Element& root, const char* name, const std::string& value);

		void apply();
		void applyWindow(const std::string& window, Attached& attached);
		// Sections belong to the docking window, including in its floating panels and strips. Learn their sets
		// before applying the layout, so a section added in one document also appears in the other setup panes.
		void applySectionDocuments(const std::string& window, Attached& attached);
		void applyTabs(Attached& attached, Rml::Element& zone, const std::string& window, const std::string& zoneName);
		// Gives a zone or resizable element its size from ui.layout, or its default.
		static void applySize(Rml::Element& element, const engine::Json* saved);
		void applySections(const std::string& window, const Attached& attached, Rml::Element& root);
		// Gives the sections of the fit="room" containers in the context's shown documents the room they have, once
		// the context laid them out to draw them, and says whether that changed any; fit does one container.
		bool fitSections(Rml::Context& context);
		static bool fit(Rml::Element& container);
		// Runs change in the shell's next step, unless the docking system is gone by then.
		void later(std::function<void()> change);
		void applyFloating(bool open);
		// Closes the windows of strips that dock again, or opens those of strips that float.
		void applyStrips(bool open);
		// Makes the document the strip's window of its own: its title, its listeners, the strip's attributes on
		// #strip and the strip's content in it. False if it has no #strip, and then shows nothing.
		bool fillStripWindow(const Strip& strip, StripShown& shown, Rml::ElementDocument& document);
		// A menu opened in a floating strip's window, which needs the window bottom pixels tall (g_menuOpenEvent).
		void growStripWindow(const Rml::Element& menu, float bottom);
		// Where a floating strip's window is when no menu has it grown.
		Rect stripBounds(const StripShown& shown) const;
		// The strip's place in the document of its window, "top" or "bottom".
		std::string defaultStripPlace(const std::string& window, const std::string& name) const;
		// Makes the document the panel's window of its own: its title, its listeners and the panel's content in its
		// #panel-content. False if it has none, and then shows nothing.
		bool fillPanelWindow(const Panel& panel, Shown& shown, Rml::ElementDocument& document);
		// Puts loaded, a document that live reload loaded again, in the place of old, the docking window or panel
		// window it was.
		void reload(Rml::ElementDocument& old, Rml::ElementDocument& loaded);
		void save();
		// Hides or shows a section in the layout, without saving or applying it; false if the window has no such
		// section.
		bool changeSection(const std::string& window, const std::string& set, const std::string& id, bool hidden);
		// Opens, closes and places the app's windows as ui.layout says.
		void applyWindows();
		// Save Preset's dialog for the set, in the context of the setup pane's document; its close event saves it.
		void openPresetDialog(Rml::Context& context, const std::string& window, const std::string& set);
		void presetDialogClosed(Rml::Event& event);

		EngineBinding& m_binding;
		Shell& m_shell;
		const StringTable& m_strings;
		std::filesystem::path m_panelWindow;
		bool m_hiddenWindows = false;
		bool m_menuBarsHidden = false; // hideMenuBars
		// g_documentReloadEvent, made once: the destructor removes listeners without allocating
		Rml::String m_reloadEvent;
		Rml::String m_closeEvent;            // g_dialogCloseEvent, made once, as m_reloadEvent
		Rml::String m_sectionsEvent;         // g_sectionsAddedEvent, made once, as m_reloadEvent
		Rml::String m_menuOpenEvent;         // g_menuOpenEvent, made once, as m_reloadEvent
		std::set<engine::RequestId> m_saves; // layouts sent to the engine that it hasn't answered yet
		bool m_unsaved = false;              // a fitted width that no save has sent yet
		std::function<void(const std::string& window, const std::string& set)> m_reset;
		engine::Json m_layout = engine::Json::object();
		engine::Json m_presets = engine::Json::object(); // ui.setupPresets
		Rml::ObserverPtr<Rml::Element> m_presetDialog;   // Save Preset's, while it is open
		std::map<std::string, SizeNames> m_sizeNames;    // each window's zone and resizable names as last attached
		std::string m_presetWindow;                      // and the window and set it saves
		std::string m_presetSet;
		std::vector<Panel> m_panels;
		std::vector<Strip> m_strips; // the movable strips, by addStrip
		std::map<std::string, Attached> m_windows;
		std::map<std::string, Shown> m_shown;           // by panel
		std::map<std::string, StripShown> m_stripShown; // by strip
		// The place each floating strip was docked at before, by window/strip, for closing its window.
		std::map<std::string, std::string> m_stripDocked;
		// The height each docked strip last had, in dp, by window/strip, for a floating one's default window size.
		std::map<std::string, float> m_stripHeights;
		// The app's windows that ui.layout keeps, with whether each was open and where, as saveWindows last saw it.
		struct AppWindow
		{
			std::string name;
			std::function<WindowId()> current;
			std::function<void(bool open)> setOpen;
			std::function<void()> placed;
			bool open = false;
			Rect bounds; // its normal bounds, also while it is maximized
			bool maximized = false;
		};
		// Whether ui.layout has the app's window maximized.
		bool savedMaximized(const std::string& name) const;
		std::vector<AppWindow> m_appWindows;
		std::string m_contextTab;      // the tab last right-clicked
		KeyCommands* m_keys = nullptr; // addKeyCommands's
		// The control that had the focus last in each zone, by window and zone name, for focusZone.
		std::map<std::string, Rml::ObserverPtr<Rml::Element>> m_lastFocus;
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for the shell's tasks
	};
}
