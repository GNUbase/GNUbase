# Docking

Windows built from zones, tab groups, splitters and strips, and panels that dock in a zone or open in a window of
their own (#56), setup panes that show, hide and reorder sections (#372), and the project window's Channel zone and
lower zone tab bar (#380) (reference manual pp. 54–100, 439–440, 1572, 1575–1578). The code is `ui::Docking`
(`src/ui/docking.h`); `app::AppUi` makes the project window and the mixer windows ([mixer-window.md](mixer-window.md))
docking windows, and the editor window too ([midi-editors.md](midi-editors.md)).

## Structure

A document becomes a docking window with `Docking::attach(name, document)`. Its elements say what they are by
attributes, and the shared style sheet (`resources/styles/base.rcss`, class `.docking` on the body) lays them out:
strips above and below a row of zones, where the main zone takes what the others leave.

| Attribute | What it is |
|---|---|
| `zone="main"`, `"channel"`, `"left"`, `"right"`, `"lower"` | A zone. Every zone but the main one gets a `<tabset>` with its panels' tabs. `size` is its default size in dp, `default="hidden"` hides it by default. Its size is its width, or its height in a flex column. `tabbar="bottom"` puts its tabs at its bottom. |
| `splitter for="left"` | The splitter that sizes that zone or resizable element; `resize="next"` for one after it. It hides with its zone. |
| `maincontrol=".track-list listview"` | On a zone: the selector of the control in it (the track list's list view in the project zone) that Tab focuses when the zone has no control that had the focus last. |
| `resizable="trackList"` | An element inside a zone that a splitter sizes, such as the track list; `size` is its default size in dp, its width, or its height in a flex column. |
| `strip="infoLine"` | A strip; `default="hidden"` hides it by default, `default="title-bar"` only where the title bar's context menu has Show Menu Bar to show it again, on Windows (#2092). A strip registered with `Docking::addStrip` is movable: it can dock at the window's top or bottom, by its grip or its context menu, and float in a window of its own if it has a `create` (#1322) |
| `strip-place="top|bottom|floating"` | A menu item, in a strip's context menu, that docks the strip at the window's top or bottom, or floats it in a window of its own; checked follows where the strip is. A movable strip's context menu that has none gets them from the docking system (#1322) |
| `zone-panel="channelOverview"` | A panel inside a zone, such as the mixer window's Channel Overview: hidden as its default, it stays where it is, and a toggle shows and hides it as a strip's does. `ui.layout` keeps its shown state with the window's strips. |
| `toggle="left"` | A toggle button or menu item that shows or hides that zone, strip or panel. |
| `hide="lower"` | A button that hides that zone or strip, such as Close Lower Zone. |
| `sections="channel"` | A container of the set of sections `channel`, such as each of the mixer's channels. Its children with `section="eq"` are the sections, with a `label` for the setup pane and `default="hidden"` to hide one by default. |
| `setup="channel"` | A setup pane's list of that set's sections, which the docking system fills. |
| `setup-all="channel"` | A button that shows every section of that set (Show All). |
| `setup-reset="channel"` | A button that gives that set its default order and hidden sections (Reset All). |
| `setup-presets="channel"` | A setup pane's list of that set's presets, which the docking system fills with a button per preset (`setup-preset="name"`). |
| `setup-preset-save="channel"` | A button that saves that set's order and hidden sections as a preset, under the name its dialog asks for. |

The project window (`resources/ui/project.rml`) has the menu bar ([main-menu.md](main-menu.md)), the toolbar, the info
line, the Channel zone, the left zone, the main zone with the track list and the event display, the lower and right
zones, the status line and the transport bar, which come in that order in the reference (pp. 54–56). The Channel zone
(p. 73) has the panel Channel, empty until the channel strip fills it with the selected track's channel (#107). The
lower zone has its tabs at its bottom, with a Close Lower Zone button to their left that hides it (p. 83); the other
zones have theirs at the top. The active tab of tabs at the bottom has its marker on its top edge, next to the panels
(`[tabbar=bottom]`, #521), the skin `tab-active-bottom`. The project window's toolbar has Show/Hide Channel, Show/Hide
Left, Lower and Right Zone and the Set up Window Layout menu, which shows or hides the menu bar (the reference's Show
Menu Bar, p. 55), the zones and the info line, overview line, status line and transport bar (p. 65). The overview line
is part of the event display: while a strip is hidden, the body has the class `no-<strip>`, which the style sheet uses
to hide it. The zones are panels with an edge of their own, 4 dp off the window's sides and off the strips below them,
on the window's background, where the strips and the toolbar lie, which sets them apart (#3163, #3365). Tabs that a
narrow zone has no room for go onto another line. The transport bar, shown by default (#3161), has the [transport
controls](transport-bar.md). The [status line](status-line.md) shows the record format and a lost audio device. The
[info line](inspector.md) shows the selected event or part.

States are classes for the themes: zones, their splitters and strips get `.hidden`, and the zone with the keyboard
focus gets `.focused`, whose `.zone-frame` (an element the docking system adds over each zone) the theme draws as a
frame (p. 99). Code only sets the zones' sizes, which come from data. A zone that hides with the focus in it, e.g. with
Close Lower Zone, gives the focus to the main zone, so that its keys no longer apply; so does one that a menu's item
hides with the focus in it before the menu opened (#3048). A tab that a menu's item puts behind another one leaves the
focus to the zone.

## Panels and tab groups

A panel (`ui::Panel`) has an id, a title, the docking window and the zone it docks in, and a function that fills the
element it shows in, wherever that is; what the function returns lives as long as the panel shows there. `add`
registers panels; the project window has the Inspector ([inspector.md](inspector.md)), Visibility and the Editor
inspector of the lower zone editor ([midi-editors.md](midi-editors.md)) on the left, Editor and Mixer in the lower zone,
and Media ([media-rack.md](media-rack.md)) and Meter on the right (pp. 75–98), the others empty until their tickets
fill them (the Meter panel is the meter display, [metering.md](metering.md); the Editor panel is the lower zone
editor's, [midi-editors.md](midi-editors.md), the Visibility panel has the track visibility and the lower zone editor's,
[track-visibility.md](track-visibility.md)), the Pool in the lower zone
([pool.md](pool.md), `window.pool`, Mod+P), the chord pads in the lower zone
([chord-pads.md](chord-pads.md), `window.chordPads`), the chord editor there
([chord-track.md](chord-track.md), `window.chordEditor`, its tab hidden at first), the sampler panel in the lower zone
([sampler-track.md](sampler-track.md), `window.sampler`), the drum machine in the lower zone
([drum-track.md](drum-track.md), `window.drumMachine`), the edit history on the right
([edit-history.md](edit-history.md)), the automation panel on the right
([automation-panel.md](automation-panel.md), `window.automation`, F6), the editor of an extension in the lower zone
([extensions.md](extensions.md), hidden until one opens) and the help panel on the left
([context-help.md](context-help.md), `window.help`).
`open` shows a panel as its zone's active tab, with the zone shown; a panel in a window of its own stays there, and
its window comes to the front with the keyboard focus, restored if it is minimized, so commands such as
`window.history` show it even when it is behind another window. The OS has the last word: it may refuse the focus to
an application that isn't active, and on Wayland the compositor decides whether a minimized window comes back.
`showing` says whether a panel shows: in a window of its own, or as its zone's active tab while the zone shows; what
its function returned stays while it doesn't, so a panel such as the pool can wait with refreshing until it shows
again.

- **Tabs.** A zone's tab group shows its panels' tabs in the user's order. A tab dragged onto another takes its place.
  A right click on the tabs opens the zone's tab menu: Open in Separate Window for the tab clicked (or the active one),
  then an item per panel to show or hide its tab (p. 84). The tab shown last is the active tab the next time.
  A panel added with `hidden` (the help panel) starts with its tab hidden, until `setTabHidden` or `open` shows it; the
  layout keeps that it was shown.
- **Windows of their own.** A panel in a window of its own leaves its zone; the window (`resources/ui/panel-window.rml`)
  has its title and a Dock button. Dock, or closing the window, puts it back. A window without saved bounds opens at
  800 by 500 dp, a floating strip's as wide as its docking window and as high as the strip was docked, in dp too, so
  that they fit their contents on a scaled display (#2959). The window opens where it was last,
  moved onto a connected monitor if its monitor is gone, and renders at its monitor's scale like every window
  (architecture.md, "UI shell"). Its bounds are read twice a second and kept when they changed. A panel of an app
  window that `addWindow` opens and closes, such as a mixer window's Visibility tab, shows in its window of its own
  only while that app window is open.
- **Contents.** Rebuilding a tab group, e.g. after a tab moved, keeps what the panels that stay in it show. A panel
  that moves to a window, or whose tab is hidden, gets its element made again where it shows next.
- **Live reload.** When live reload (Debug builds, `ui/livereload.h`) loads a docking window's or a panel window's
  document again, the document gets `ui::g_documentReloadEvent` with the new one just before it closes. The docking
  system then releases what the panels' functions returned for the old document, before its elements go, and attaches
  the new one in its place: tab groups, tab menus, listeners and the panels' contents made again, with the layout as
  it was. Only another document of the same window takes the old one's place, whatever else the event names.
  What the app fills outside the panels is made again the same way (`ui::ReloadHook`, `ui/livereload.h`): in the
  project window the transport bar and its sections and the track visibility, before the docking system attaches the
  new document, and then the main menu, the event display, the track list, the info and status lines, the global
  tracks' lanes and the in-place editors; in the mixer, editor and transport panel windows their controls (and the
  window's menu), and in the time display window its controls. The event display and the lanes start again from the
  project, not from what they showed (selection, range).

## Setup panes and sections

A floating panel's section setup belongs to its docking window, as a floating strip's does. Its first content and later
`sectionsadded` events teach the owner the sections there. Layout changes update the owner document and every floating
panel and strip of that window, including their setup panes. A section learned in one document is offered by the other
panes of its set too. Rebuilding or reloading a panel applies the saved order and hidden sections to its new content.
Only section setup uses this ownership: a floating panel's ordinary controls and Tab navigation keep their existing
context. The lower-zone mixer's Sends section and presets work in its floating panel this way
([routing.md](routing.md)).

A setup pane shows and hides the parts of a docking window and reorders its sections, as the mixer's Set up Window
Layout pane does (pp. 439–440: the channel overview, the meter bridge, the left and right zones, and the channel
sections such as routing, inserts, EQ, sends and the fader). The pane is a `<menu class="setup-pane">` that a button
opens; its items are toggle buttons, so it stays open while they are clicked. Toggle buttons with a `toggle` attribute
show and hide zones and strips as elsewhere, and an element with `setup="channel"` gets a toggle button per section of
the set `channel` (`setup-section="eq"`, with the section's label), in the user's order. A button with
`setup-all="channel"` shows them all (Show All), one with `setup-reset="channel"` gives the set its default order
and hidden sections (Reset All, p. 1576), and the presets (p. 1575) save and recall them. `Docking::onReset` hears of
every Reset All, also of a set that had its defaults, so the app can fit the window again, as the transport panel
([transport-bar.md](transport-bar.md)).

- **Presets.** A button with `setup-preset-save="channel"` opens the dialog Save Preset
  (`resources/ui/setup-preset.rml`, next to the panel window's document), and OK, disabled while the name is empty,
  saves the set's order and hidden sections under the name typed, replacing a preset of that name. Save Preset in
  another pane, also in another window, moves the dialog there. Save Preset is disabled while the window doesn't know
  the set's sections, such as a mixer window without channels, so that no preset has an empty order. An element with
  `setup-presets="channel"` gets a button per preset of the set (`setup-preset="name"`), which recalls it. The presets
  are the user setting `ui.setupPresets`, by set, each a name, the order and the hidden sections, so every window with
  that set has them, and profiles carry them ([profiles.md](profiles.md)). The transport bar and panel, the toolbars
  (the project window's set `toolbar` and the mixer window's `mixerToolbar`), the info line, the inspector and the mixer
  have them, Show All and Reset All in their setup panes.

- **Show and hide.** A section's button shows or hides that section in every container of its set; hidden sections
  get the state class `.hidden`.
- **Reorder.** A button dragged onto another moves its section to that one's place, in the pane and in every container.
  Children that aren't sections, such as a channel's name above them, keep their places between the sections, and the
  sections fill their own places in the new order. So a toolbar whose spacer stands before its last place has the
  last section of the order at its right end, whichever section that is, if it is shown. The gap after a toolbar
  section is the same for every section (`.toolbar-section` in `base.rcss`; the last one has none, the toolbar's
  padding follows it), so it doesn't depend on the order and no section's controls bring a gap of their own. A
  section hidden in the setup pane or by a narrow window takes no gap.
- **Keys.** The pane has no menu items, so Up and Down move the focus through its buttons, as Tab does: the zone and
  strip toggles, the presets, Save Preset once it is enabled, Show All, Reset All and the section buttons, round the
  ends. Space or Enter toggles the focused button, and the pane stays open. Alt+Up and Alt+Down move the focused section
  button, and with it the section, one place up or down, as a drag does, and the button keeps the focus. The reference
  reorders by dragging only (p. 1576); Alt with the arrow keys is GNUbase's, and the open pane keeps those keys, so no
  key command bound to them runs.
- **Room.** A toolbar with `fit="room"` shows the sections it has room for, as the reference's toolbar hides its items
  one after another in a narrower window and shows them again in a wider one (pp. 57, 65). Sections keep the width they
  need (`flex-shrink: 0`); whenever the shell lays a window out to draw it, the docking system gives the shown sections
  before the spacer that don't fit the state class `.no-room`, the last of the order first, so the user's order says
  what goes first and a section hidden in the setup pane makes room for the next one. The style takes a section with
  `.no-room` out of the flow and doesn't show it (`resources/styles/base.rcss`), but lays it out, so its width, with its
  labels as they are now, says when it fits again. The section after the spacer always shows, and so do the sections
  outside a shown divider (p. 65): a section with `divider="left"` keeps those before it, one with `divider="right"`
  those after it, such as the transport bar's ([transport-bar.md](transport-bar.md)). An element out of the flow that
  isn't a section, such as an open setup pane inside the container, takes no room. So the room, not a fixed width,
  decides: at another UI scale, with wider labels such as the snap type Events + Grid + Cursor, and after the setup pane
  hid sections. Parts of sections with `fit="spare"`, such as the quantize section's Warp Quantize On/Off
  ([audio-quantize.md](audio-quantize.md)) and the state buttons' R and W, go before any section does, the last one
  first: they get `.no-room` while the shown sections fit only without them, and the style keeps their width the same
  way. The room a part gives up counts only for its own section: when that section goes too, the sections before it
  don't get it. If the room changed the classes, the shell lays the window out again before drawing it, so it draws no
  frame with sections over each other, and fitting costs no layout of its own: it reads the widths of the layout the
  draw makes anyway, and windows that don't draw aren't fitted. The container itself gets the state class
  `.sections-no-room` while one of its sections has `.no-room`, so its style can let controls that aren't sections give
  way only then, as the mixer window's toolbar buttons do ([mixer-window.md](mixer-window.md)).
- **Defaults.** The set's first container in the document says which sections there are, their default order and which
  are hidden by default. Not every container has every section: only audio channels have the mixer's EQ section
  (p. 479), so on a project whose first track is a MIDI track the first channel has none. A section that a later
  container brings joins the set after the section before it in that container, with its default, and gets its button
  in the set's setup panes. While no container in the window has it, the set doesn't know it, but `ui.layout` keeps
  it: showing, hiding or moving another section keeps its place in the saved order and its entry in the hidden list,
  so it comes back as the user left it. While the saved entry has an order but no hidden list, as a drag alone leaves
  it, such a section still has its default visibility, which the window doesn't know: the entry's `default` list names
  it, so that it keeps its place and comes back with its default (#2051).
- **Containers that come later.** Containers added or rebuilt after `attach`, such as the mixer's channels as tracks
  come and go, go through `Docking::arrangeSections(element)` once they are in the document: the element and the
  containers and setup panes in it get the user's order and hidden sections at once. A set that has no container yet,
  such as on a project without channels, is learned from the first one that comes this way, which fills its setup
  panes too. Containers in a docked panel's content are arranged, and their set learned, when its tab group is built;
  what a panel adds later, such as a new channel in the lower-zone mixer, and what it fills only once it starts to
  show, goes through `arrangeSections` too. The code that adds containers asks for this, rather than the docking
  system looking for new ones: RmlUi reports no changes to the document, and searching every document in each frame
  would cost time on a large mixer.

The transport bar and the transport panel (a docking window `transportPanel` of its own) have the sections of the set
`transport`, with a setup pane as their context menu ([transport-bar.md](transport-bar.md)). The mixer window's toolbar
has the section Transport Controls as the set `mixerToolbar`, with `#mixer-toolbar-setup` as its context menu
([mixer-window.md](mixer-window.md)), apart from the project window's `toolbar`, so that its presets are its own. The
project window's toolbar has the sections of the set `toolbar` (`.toolbar-section`: Constrain Delay Compensation, Tool
Buttons, Automation Mode, Auto-Scroll, Zoom Presets, Snap, Grid Type, Quantize, Color Menu, Nudge, Track Visibility
Configurations, State Buttons, Project Root Key, MIDI Remote Mapping Assistant (hidden by default) and Window Zone
Controls, pp. 57–65) with the setup pane `#toolbar-setup` as its context menu (p. 57), and the info line has its fields
as the sections of the set `infoLine`, with `#info-line-setup` ([inspector.md](inspector.md)), whose buttons name the
fields as the info line does: Description and Position for its name and start with markers selected (p. 430), Name and
Start otherwise. The mixer's channels are such containers ([mixer-window.md](mixer-window.md)), and so are the MIDI
editors' toolbars and info lines ([key-editor.md](key-editor.md)): code that builds such containers without the
`Docking` at hand, as the key editor does each time it builds its toolbar, sends the event `sectionsadded`
(`ui::sectionsAdded`) from the container and from each of its setup panes, and the docking window's document hears it
and arranges them; `tests/data/ui/sections.rml` is a test window with sections, and `tests/data/ui/sections-later.rml`
one whose channels only come after `attach`.

## Splitters

Dragging a zone's splitter sizes the zone, between its `min-width` or `min-height` and what leaves the flexible
elements of its row or column, such as the column with the main zone, their minimums: zones have at least 120 by 80 dp,
the column with the main zone 200 dp wide (base.rcss). So the Channel zone takes its room from the main zone, not from
the left zone next to it, whether that shows or not. When the window is too narrow for every zone, the side zones shrink
toward those minimums before the window's content is pushed out. The size is saved when the drag ends. A double click on
a splitter collapses its zone; showing the zone again restores its size.

A splitter also sizes a resizable element inside a zone, which isn't a zone itself: the project window's track list,
whose divider sits between it and the event display in the main zone ([track-list.md](track-list.md)). Its size goes
into `sizes` in the layout, and a double click leaves it alone. Sizes from the layout are held at 100,000 dp, so that a
hand-edited or foreign value can't reach the layout as infinity. A size set through `Docking::setSize` before a window
is attached is refused and logged unless the window was attached before and had that name, since it can't be told from
the DOM then.

## Moving strips (#1322)

A strip registered with `Docking::addStrip` — the project window's toolbar, info line, status line and transport bar —
can dock at its window's top or bottom; one registered with a `create` that fills it, the toolbar, the info line, the
status line and the transport bar, can also float in a window of its own. `Docking::setStripPlace` moves it and `stripPlace` says where
it is; both go through `ui.layout`, so MCP and Lua move a strip and read where it is with `settings.set` and
`settings.get`, as they do the zones. Where a strip is in the document is its default place when `ui.layout` says
nothing: above the zones "top", below them "bottom".

- **Docked.** While it is docked, the strip's element sits before the zones (top) or after them (bottom) in the
document's flex column, in the document's order among the others there. Its context menu — the transport bar's is its
setup pane — has Dock at Top, Dock at Bottom and Float in Window (menu items with `strip-place`), checked at where the
strip is; the docking system puts them at the top of a movable strip's context menu that has none, without Float in
Window for a strip that can't float. The toolbar's, the info line's and the transport bar's setup panes have them too.
The status line has no context menu, so its grip moves it, and `ui.layout` floats it.
- **Grip.** A movable strip gets the state class `.movable` and a grip (`.strip-grip`) as its first child, which the
  style sheet puts in the strip's left padding, out of the flow, so the strip's content keeps its place. A drag on the
  grip shows the drop indicator (`.strip-drop`, an element the docking system adds to the window's body, hidden until
  then) at the window's top or bottom edge, whichever the pointer is nearer (classes `.top` and `.bottom`); dropping
  the grip docks the strip there. A strip whose content is made again, such as the info line's, gets its grip and its
  dock items back before the window draws next.
- **Floating.** A floating strip is a top-level window of its own (`resources/ui/strip-window.rml`): the docking system
  gives its document the strip's title, copies the strip element's attributes, classes and markup (without its grip)
  onto the document's `#strip` and fills it with the strip's `create`, as a panel's window does: the status line's
  `create` gives the copied fields a `ui::StatusLine` of their own, the info line's and the transport bar's make their
  content again. The project window makes the floating info line's `ui::InfoLine` again with its event display, and the
  floating toolbar's quantize panel (`ui::QuantizePanel`), color menu (`ui::ColorMenu`) and track visibility
  configurations (`ui::TrackVisibility`) in its window's document, which those look in; the event display finds the
  toolbar's controls there too (`EventDisplay::addToolbar`) and follows them with the project window's, so a click, a
  snap type or a zone toggle in either toolbar shows in both. The strip's element in the docking window hides while it
  floats and keeps what it shows, so that docking it again needs no refill. The window opens where `ui.layout` last kept
  it, on a connected monitor (moved onto one, as every window, architecture.md "UI shell"), renders at its monitor's
  scale and keeps its width, position and monitor there, checked twice a second and when it closes. Closing the window
  docks the strip where it was docked before. The strip keeps its own context menu when its content has one, such as the
  transport bar's setup pane, or a copy of it from the docking window's document, such as the info line's and the
  toolbar's setup panes, with the same three dock items at its top; the window's `#strip-menu` docks it otherwise, as
  for the status line. The dock items and the grip's tooltip take their text from the string table (`docking.*`), and
  the Save Preset dialog from `setup.savePreset` and `common.*` ([localization.md](localization.md)). The menus that the
  strip's controls open — a button's `menu` or `tool-menu` attribute — are copied from the docking window's document
  too, with the menus those open in turn, since a menu is looked for in its button's own document
  (`ui/popupwidgets.cpp`), which the toolbar's snap type, grid type, nudge, tool and zoom presets menus need. The
  toggles of a floating strip's window check what they toggle, as the docking window's do, so that the zone toggles show
  the zones' state wherever the toolbar is. Lua in a floating strip's window, such as the status line's record format
  opening the project setup, runs its commands in the project window (`AppUi::callingWindow`), whose dialogs don't fit
  the strip's window; a setup pane's Save Preset there opens its dialog in the docking window for the same reason.
  Sections that `ui.layout` changes later, and sections dropped for lack of room, reach the floating window too, as they
  reach the docking one.
- **Room for menus (#2443).** A strip's window is a row high, too low for the menus and setup panes its controls and
  its context menu open, such as the toolbar's snap type menu or the transport bar's time format menus. A menu sends
  `menuopen` (`ui::g_menuOpenEvent`) when it opens, with the height its window needs to show it whole where it opens;
  a floating strip's window grows to that height while the menu is open: down, as far as its monitor's usable area
  goes, and up for the rest, so that the strip moves up while the menu is open where its window sits at the bottom of
  its monitor. The menu opens where it would have, under its button or at the mouse, and scrolls only where the
  monitor is lower than it (#1933). Once no menu is open in it, the window gets its bounds back; `ui.layout` keeps
  those, not the grown ones. A submenu doesn't grow the window: it moves inside it, as everywhere.

## The layout and the engine

The whole layout is the user setting `ui.layout` ([settings.md](settings.md)), so it survives a restart and any client
changes it: MCP and Lua with `settings.set`, as the UI does through its engine binding. The UI changes its layout at
once and saves it; on `settings.changed` from another client it applies the new layout. While its own changes are on
their way to the engine it ignores the echoes, so a quick second change doesn't flicker back.

```json
{
  "windows": {
    "project": {
      "zones": {"lower": {"visible": true, "size": 280, "tabs": ["mixer", "editor"], "hidden": [], "active": "mixer"}},
      "strips": {"overviewLine": false, "infoLine": true,
      "transportBar": {"visible": true, "place": "floating", "bounds": {"x": 300, "y": 200, "width": 900, "height": 40}, "monitor": "DELL U2720Q"}},
      "sizes": {"trackList": 320}
    },
    "mixer1": {
      "sections": {"channel": {"order": ["fader", "routing", "inserts"], "hidden": ["inserts"]}}
    }
  },
  "panels": {"mixer": {"floating": true, "bounds": {"x": 200, "y": 150, "width": 800, "height": 500}},
    "help": {"tabShown": true}}
}
```

The setting has only what the user changed; what it leaves out has its default from the document's attributes and the
panels' order. A strip's entry is whether it is shown, or what it says and where a movable one is: `place` "top",
"bottom" or "floating", with the floating window's `bounds` and `monitor`. A panel's `tabShown` says whether its tab
shows when the panel itself starts with a hidden tab (the help panel): `setTabHidden` and `open` set it, and without it
the panel's default counts. A set's `order` has the sections it names in that order, and puts each one it doesn't name,
such as a section new since the set was saved, after the section before it in the document. Once a set has `hidden`, it
lists every hidden section the set knows, those its `order` or `hidden` names, so their defaults no longer count; a
section it doesn't know has its default, so an older set or preset keeps the transport bar's new dividers hidden.
Showing or hiding a section saves the `order` with `hidden`. Panels, zones and sections it names that don't exist are
ignored, so a layout from a newer GNUbase still loads. The app's top-level windows are in it too, with whether they are
open, their bounds and monitors, and workspaces keep copies of it by name ([workspaces.md](workspaces.md)).

## Key commands

The reference's defaults (p. 1572), bound everywhere; they act on the docking window the key went to:

| Keys | Command | Reference |
|---|---|---|
| Mod+Alt+C | `window.channelZone` | Show/Hide Channel |
| Mod+Alt+L, Alt+I | `window.leftZone` | Show/Hide Left Zone |
| Mod+Alt+R | `window.rightZone` | Show/Hide Right Zone |
| Mod+Alt+E, Mod+Alt+B | `window.lowerZone` | Show/Hide Lower Zone |
| Mod+Alt+T | `window.transportBar` | Show/Hide Transport Zone |
| Mod+I | `window.infoLine` | Show/Hide Info Line |
| Alt+O | `window.overviewLine` | Show/Hide Overview |
| Mod+Alt+Left, Mod+Alt+Right | `window.previousTab`, `window.nextTab` | Show Previous/Next Tab, in the zone with the focus |
| Shift+Tab, Tab | `focus.previous`, `focus.next` | Focus Previous/Next (p. 1565): the keyboard focus to the previous or next zone |

`window.menuBar`, `window.toolbar` and `window.statusLine` have no keys. Each zone is a focus zone (`focuszone` `channel`, `left`,
`right`, `lower`, and `project` for the main zone), so key commands can depend on it ([key-commands.md](key-commands.md)). The document
is the focus zone `project` too, so the project window's keys, such as zooming, work from the toolbar and from a side
zone that doesn't bind them itself.

**Moving the focus between zones** (#379, #515, p. 100). A click into a zone gives it the keyboard focus. Tab activates
the next shown zone of the docking window and Shift+Tab the previous one, around the ends, in the reference's order: the
project zone, the Channel zone, then the left, lower and right zones. From outside the zones, such as the toolbar, Tab
goes on as from the project zone. Tab and Shift+Tab are the key commands `focus.next` and `focus.previous`, which the
key commands dialog lists and the user can bind to other keys (F6, say, which then works as any key command does). Tab
itself has to take the key before RmlUi's document moves the focus between its controls, so the docking system looks up
what Tab is bound to in its keydown listener (`KeyCommands::press`) and runs that, whatever it is; a key that nothing is
bound to, such as Alt+Tab and Cmd+Tab, which belong to the window manager, and Ctrl+Tab, goes on to RmlUi. The zone gets
`.focused` and its keys ([key-commands.md](key-commands.md)) work there. The focus goes to the control that had it last
in the zone, if that is still shown and not disabled, so that a list view that was clicked takes its arrow keys again;
else to the zone's main control (its `maincontrol` attribute: the track list's list view in the project zone); else to
the zone's element. In a text field or a select box Tab moves between controls as RmlUi does (#60), an open menu keeps
it, and so do dialogs, which are modal documents of their own, and a panel in a window of its own, whose document has no
zones. `Docking::focus(window, zone)` does the same for a zone by name: showing the lower zone with its key command
(Mod+Alt+E) and opening the lower zone's editor with `window.lowerZoneEditor`, Return or a double click on a part give
the zone the keyboard focus, as the reference's editor in the lower zone gets it (p. 100); with the preference
Double-click opens Editor in a Window the last two open the editor window instead ([midi-editors.md](midi-editors.md)).

## Not yet

Removing and renaming setup pane presets; the setup panes of the list editor's toolbar and info line (p. 1575), which
have no sections yet; the toolbar's Left and Right Divider (p. 65), sections with `divider` as the
transport bar has. The Channel zone's contents (p. 73) with the channel strip (#107), shown as its zone's one tab until
then; dragging a tab out of its zone to open it in a window; and after live reload, the windows the app opens and fills
itself that aren't listed under Live reload (markers, on-screen keyboard, tempo track, sample editor, channel settings,
Max. Record Time) stay empty until they open again. Of the movable strips (#1322): dragging a strip out of its window to
float it; docking a strip inside a zone (left, right, lower).

## Checks

`tests/docking_tests.cpp` drives the project window in the app's UI (`test::UiApp`, [ui-tests.md](ui-tests.md)): every
zone and strip shown and hidden with the toolbar buttons, the key commands, the Set up Window Layout menu and
`ui.layout` from the engine, and reset to the defaults; the Channel zone left of the left zone, shown and hidden with
Show/Hide Channel, Mod+Alt+C, the menu and `ui.layout`, sized with its splitter and from `ui.layout`, and a focus zone;
the lower zone's tabs below its panels at its bottom, the right zone's at its top, and Close Lower Zone left of the
tabs, hiding the zone; splitters dragged in a row and a column, for zones before and after them, held at the zones'
minimums, and a double click that collapses a zone whose size comes back; tabs dragged into a new order, hidden through
the tab menu, stepped through with the keys in the zone with the focus, which gets the focus frame, and the active tab
remembered; whether a panel shows, behind another tab, in a hidden zone or in a window of its own; Tab and Shift+Tab
through the shown zones in the reference's order, the Channel zone right after the project zone, around the ends and
past hidden zones, with a zone's keys working in the zone they reach (and no longer after Tab leaves it), the control
last focused in a zone or the track list taking the focus back, Focus Next and Previous bound to other keys, and Tab in
a text field or a select box, Ctrl+Tab, Alt+Tab, Meta+Tab and Tab in an open menu left alone, and Tab and Shift+Tab
moving between the controls of a panel in a window of its own; the lower zone taking the focus when its key command
shows it or opens its editor; a panel moved into a window of its own through the tab menu, with its contents made there
and gone from the zone, docked with the Dock button and by closing its window, which reopens where it was; `open` on a
panel in a window of its own that is behind the project window, minimized, or both, which brings its window to the
front, restored and with the focus, and leaves the layout alone (on the fake window system, which knows the windows'
order, minimized state and focus); the project window's and a panel window's documents loaded again by live reload, from
a copy of the resources, with the panels' contents released before the old elements and made once in the new documents,
an event naming something other than a document of the window ignored without running the panels' creation, the layout
as it was kept across the reloads (a zone's size, a tab hidden through the tab menu, and the inspector's section order
and hidden sections), a panel window without `#panel-content` left empty until a later reload with one fills it again or
the window's Dock button makes the panel again in its zone, and the zone toggles, keys, splitters, tabs, tab menu and
Dock button working there; and the complete layout, with zone sizes, tab orders, hidden and active tabs, strips and a
panel's window, back exactly after a restart. `tests/tracklist_tests.cpp` drags the track list's divider, a resizable
element's splitter, and `tests/docking_tests.cpp` drags that of a resizable element in a flex column, which sizes
its height (`tests/data/ui/resizable-column.rml`): its default from `size`, its minimum and the least the rest of the
column keeps, a double click that leaves it alone, and `ui.layout` and `Docking::setSize`. On a test window with sections, the setup pane shows and hides sections in every channel and stays
open, reorders them by drag and drop between the channel's other elements, and shows and hides a strip and a zone;
`ui.layout` from the engine reorders and hides them too, ignores names that aren't sections, is refused in the wrong
shape and resets to the defaults; and the order and visibility come back after a restart. A channel added or rebuilt
after `attach` takes the user's order and hidden sections at once and follows later changes, and a window that starts
without channels fills its setup pane from the first one that comes, with the user's layout, or from a channel in a
docked panel's content; a setup pane added later gets its buttons in the user's order. `tests/docking_tests.cpp` also
moves a strip of a test window on the fake window system with two monitors (#1322): docked at the top and at the bottom
through `Docking::setStripPlace` and through `ui.layout` from the engine, floating in a window of its own with its
content made there and its docked element hidden, the window's bounds and monitor kept in `ui.layout` and restored by a
workspace, moved onto a connected monitor when its monitor is gone, docked back by closing its window, a strip that
isn't registered not floating, and a place the schema refuses; a movable strip's grip, `.movable`, its context menu's
dock items without Float in Window when it can't float, the drop indicator at the edge the pointer is nearer while its
grip is dragged, the strip docked there once dropped, and the grip back after its content is made again; and in the
app's project window, every strip but the menu bar with a grip, the status line dragged by it to the top with the
indicator there, the toolbar docked at the bottom from its setup pane, which offers Float in Window, and its buttons
working there, the toolbar floated in a window of its own, where a tool button, the snap type and a zone toggle work and
the quantize panel, the color menu and the track visibility configurations open, with both toolbars showing what they
chose, and docked back, and the transport bar docked at the top, floated in a window of its own and docked back through
its context menus, its sections centred in the strip, its Start, Stop and time display working wherever it is, and its
floating window back where it was after a restart. `tests/transportbar_tests.cpp` saves a setup pane preset through the
Save Preset dialog into `ui.setupPresets`, resets the pane with Reset All, also the order after a reorder, recalls the
preset and follows another client's presets; `tests/inspector_tests.cpp` and `tests/mixerwindow_tests.cpp` do the same
for the inspector's, the toolbar's, the info line's and the mixer's setup panes, with the dialog's OK disabled until a
name is typed. `tests/inspector_tests.cpp` also checks the toolbar's room in windows from 700 to 1024 pixels at dp
ratios of 1.25 and 1, and in the 1024 pixel window at 0.9316, 0.8 and 0.7 (about 560 to 1463 dp, with 1099.2 dp between
whole dp), in three orders: the shown sections come first and the next one wouldn't fit, no button covers the next, the
gaps stay the same, the last section ends as far from the right edge as the first button starts from the left one
(within 2 px of rounding), and a wider window shows the sections again; with the snap and grid types' longest names
fewer sections show, and sections hidden in the setup pane make room for the next one. As the window narrows, Warp
Quantize On/Off goes before any section, and it stays gone while the quantize section shows; narrowing on in steps
smaller than the toggle until the section before the quantize section goes too, the room checks hold at every step, so
the room the toggle frees goes to the quantize section only (#1382). `tests/shell_tests.cpp` checks that the shell lays
a window out again before drawing it when the fit changed it, and fits only windows it draws.

`tests/tracklist_tests.cpp` also checks that a size set before its window is attached is refused rather than stored as a
zone's.

`tests/docking_tests.cpp` checks that a menu opened in a floating strip's window of one row grows the window down,
or up at its monitor's bottom, shows whole where it opened, also on a window system that sizes windows later, and gives
the window its bounds back when it closes, with `ui.layout` keeping the row; and in the app, that the floating
toolbar's snap type menu and the floating transport bar's primary time format menu show every item, without scrolling,
in windows a row high, and that a click on an item works there (#2443).

`tests/docking_tests.cpp` checks a floating panel's initial section discovery, setup actions and external layout edits,
two floating panels sharing a set, a section added by a rebuilt component, redocking, and ordinary controls leaving the
owner's zones alone. `tests/mixerwindow_tests.cpp` checks the real floating mixer: Send menus, setup actions and
presets, new strips, live reload, redocking and the F3 window's independent layout. These mouse tests run at 1024x600
and 1024x684 in Debug and Release. The existing floating-panel Tab test checks ordinary focus navigation. Section
documents discover definitions once before applying the shared layout; the apply loop does not repeat discovery.

`tests/docking_tests.cpp` also checks a setup pane beside the arranged element and a setup pane added later getting
their buttons in the user's order and checked, a container or setup pane with an empty set name being ignored, a Close
button in a zone with tabs at the top sitting in its tab row, side zones shrinking toward their minimums in a narrow
window, and the app's panel commands and pool command results raising a floating panel's window; on a fake monitor at
200 %, in window coordinates that are pixels and ones that are points, the sizes a panel's and a strip's window open at.
`tests/shell_tests.cpp` checks on the fake window system that closing the focused window gives the focus to the
frontmost window that isn't minimized. In the app's UI, `tests/historypanel_tests.cpp`,
`tests/mixerwindow_tests.cpp` and `tests/poolpanel_tests.cpp` check that `window.history`, `window.lowerZoneMixer`,
`window.pool` and the results of `pool.removeUnused`, `media.removeMissing` and `media.conform` bring a floating
panel's window to the front, through `Shell::onRaise`.

`tests/docking_tests.cpp` checks a window's zone panel: hidden by default, shown and hidden by its setup pane toggle,
kept in `ui.layout` with the window's strips and left in the main zone, not moved like a strip, and following a
`ui.layout` change from another client. `tests/localizeddialogs_ui_tests.cpp` audits the docking strip items, grip
tooltip and setup preset dialog in pseudo mode.
