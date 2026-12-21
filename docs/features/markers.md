# Markers

Marker tracks and markers, locating with them, and the markers in the UI (#91, reference manual pp. 155–156,
422–433).

- **Markers** (#91) sit on marker tracks: tracks without a channel that stay at the top level, at most 10 per project. One marker track is active (`activeMarkerTrack`): marker commands without a track use it, a new marker track becomes it, and removing it activates the topmost one. A position marker marks a position, a cycle marker a range (position and end). Positions are in the marker track's time base; position and cycle markers are numbered separately on each track from 1 (the first free number), and the numbers are what key commands like "locate to marker 3" use. `marker.add`, `marker.put` (position marker N at the cursor: moved there, or added with that number), `marker.set` (move, rename, renumber, move to another marker track), `marker.remove`, `marker.renumber` and `marker.activateTrack` are undo steps with `marker.added`, `marker.changed`, `marker.removed` and `marker.trackActivated` events; `marker.add` and `marker.put` without a marker track add one in the same step. `marker.list` and `marker.range` (the range between the markers around a position, which a range selection by markers spans) are queries.
- Locating with markers moves the transport, which is not in the document: `marker.locateNext`, `marker.locatePrevious`, `marker.locate` (marker N, or by id) and `marker.setLocators` (to a cycle marker) compute sample positions from the document and run `transport.locate` or `transport.set` inside the command (`CommandContext::call`), so clients see `transport.changed` and no undo step. Marker commands that default to the cursor or the locators read them with `transport.get` the same way.
- **Cycle Follows When Locating to Markers** (p. 428), the user setting `transport.cycleFollowsMarkers` (off by default): `marker.locate`, `marker.locateNext` and `marker.locatePrevious` also set the locators to the marker they locate to: a cycle marker's range (also when they reach its end), or from a position marker to the next marker position or cycle marker end after it on its track. After the last marker, the locators stay.
- `project.get` lists each marker with its `positionSamples` and `endSamples` (`null` for position markers), in the
  project's samples, as `marker.list` does.

## Marker files

Markers are imported and exported with MIDI files and CSV files (#171, pp. 432–433):

- **MIDI files** ([midi-files.md](midi-files.md)) have the start of every position and cycle marker and their marker
  tracks: in a type 1 file the tempo track has the active marker track's markers, where other applications look for
  them, and each other marker track with markers a file track of its own after the others, named after it and with
  nothing but its markers. `midiFile.import` puts the tempo track's markers, and those of any track with other events,
  on the active marker track and makes each marker-only track a new marker track at the top, while the project has
  room for one (at most 10); otherwise its markers go on the active one too. So a file from another application has
  all its markers on one marker track, as in the reference. A type 0 file has every marker in its one track. The
  marker track that takes the tempo track's markers is active afterwards; its name and the cycle markers' ends and the
  marker ids are not in the file.
- **CSV files**: `marker.export` writes marker tracks (default all) as a header row with the columns Track
  Number, Track, Time Base, Type, ID, Position, End, Description and Color, then a row per marker, tracks in track
  order and markers in timeline order. Track Number numbers the tracks in the file from 1, so marker tracks with the
  same name stay apart; rows with the same number are one track, rows without one those with the same Track name.
  Positions and ends are beats (quarter notes) on musical tracks and seconds on linear ones, as the shortest decimals
  that read back exactly, so `marker.import` gives back every marker track with its name and time base and every
  marker with its type, id, position, end, description and color, and exporting them again gives the same file. The
  import makes each track of the file a new marker track at the top, keeps the active marker track (or activates the
  first new one) and is one undo step. It reads files from spreadsheets too: RFC 4180 quoting, CRLF or LF line ends
  and a UTF-8 byte order mark; columns are found by their header in any order and others are left out, and only
  Position is needed (without Track one marker track, without Time Base musical, without Type position markers,
  without ID the first free number). A row it can't read, an id that's taken, a row whose Track name or Time Base
  differs from the earlier rows of its track (also an empty one), or too many marker tracks change nothing, and the
  error names the row. **File > Export > Markers...** (`file.exportMarkers`) and **File > Import > Markers...**
  (`file.importMarkers`) choose the file in the OS's file dialog; an exported file without an extension gets `.csv`.
  The reference's track archives, which also hold marker tracks, come with track import and export.

## Key commands

The reference's defaults (`ui::defaultKeyMap`, [key-commands.md](key-commands.md)), everywhere:

| Keys | Command | Reference |
|---|---|---|
| Shift+N, Shift+B | `marker.locateNext`, `marker.locatePrevious` | Locate Next/Previous Marker |
| Shift+1 to Shift+9, Num3 to Num9 | `marker.locate` with the number | To Marker 1 to 9 |
| Mod+1 to Mod+9, Mod+Num3 to Mod+Num9 | `marker.put` with the number | Set Marker 1 to 9 |
| Shift+Num1 to Shift+Num9 | `marker.setLocators` with the number | Recall Cycle Marker 1 to 9 |
| Insert | `marker.add` | Insert Marker |
| Mod+M | the UI command `window.markers` | Open Markers |

## Event display

`ui::MarkerLines` (`src/ui/markers.h`) draws the markers into the project window's event display
([event-display.md](event-display.md)) and follows the project like it, reading the whole project after every change
through the app's shared reads (`ui::ProjectReads`, #378), so that the views that read it (the event display, the
marker lines, the markers window, the MIDI editors) share one `project.get` per change:

- **Marker lines** across every track, behind the events and folder data: an `<event-lanes class="marker-lines">` with
  one lane as tall as any display, a line of no length per position marker and at the start and end of each cycle
  marker. Which markers: the user setting `ui.markerLines`, `active` (the active marker track's, the default), `all` or
  `off`, as the reference's Show Marker Lines menu and preferences (p. 425). Marker tracks that the project window's
  Visibility tab hides (`trackVisibility.set`, or a hidden folder around them) have no lines (pp. 422, 426, #2752;
  `ProjectMarkers::Track::hidden`, `markerLineTimes`); `trackVisibility.changed`, which is no undo step, makes the lines
  follow. Changes from MCP or Lua apply at once.
- **Marker events** on the marker tracks' lanes, over the events: an `<event-lanes class="marker-events">` with a lane
  per track, position markers as lines and cycle markers as spans, and a `.marker-label` per marker with its number,
  in brackets for cycle markers, and its name; labels of the active marker track's markers have `.active`. The themes
  color them; code places the labels. The user setting `ui.markerIds` (Show Marker IDs on Marker Track, on by
  default) leaves out the numbers when it is off.
- **Mouse** on a marker track's lane (pp. 424-425): a click selects the marker under the mouse (its label, a position
  marker's line within 4 dp, a cycle marker's start or end within 4 dp, or the cycle marker it is in) and Ctrl-click
  adds or removes it, its label getting `.selected`, and the info line shows and edits the selected markers
  ([inspector.md](inspector.md), p. 430); selecting a marker deselects the events and selecting an event the markers,
  also when the markers are selected in the markers window with Sync Selection. This differs from the reference
  (pp. 424-425, 430), where markers are selected in the project window like other events: here the project window
  selects events or markers, so that Delete and the other edits act on one kind, and a Ctrl-click on a marker
  deselects the events as one on an event deselects the markers.
  With the object selection tool:
  - **Moving.** A drag of a selected position marker, or of a cycle marker by its label or upper border (the top 8 dp
    of the lane, away from its handles), moves the selected markers, shown where they go while dragging; dropped on
    another marker track's lane, they go onto that track (`marker.set` `track`, where a marker whose number is taken
    gets the first free one), also dragged straight there to keep their position.
    One undo step, a `history.transaction` of `marker.set`s.
  - **Resizing.** A drag at a cycle marker's start or end handle, within 4 dp of it at any height of the lane, its
    upper border too, moves that edge.
  - **Adding.** Alt-click adds a position marker there (but not on a cycle marker); Ctrl and a drag on an empty spot
    adds a cycle marker over the stretch dragged. With Shift (Shift+Alt-click, Shift+Ctrl and a drag) the new marker's
    name opens in `.marker-name-field` over its label: Enter renames it (`marker.set`); leaving the field keeps the
    name.
  - Moving, resizing and adding snap as the event display's drags do ([snap.md](snap.md), `EventDisplay::snapped`); a
    new cycle marker ends where the mouse is, measured from the press itself, not from its snapped time.
  - A double click on a cycle marker sets the locators to it (`marker.setLocators`), with Alt it zooms to it (p. 424).
    The event display stops mouse downs, so RmlUi sends no `dblclick`: two clicks within half a second on RmlUi's
    clock and 3 dp make one.

  - A drag whose mouseup never comes, as when the button goes up outside the window, where RmlUi has no element to
    send it to, ends without its effect at the next left press anywhere in the document, before the press does what it
    does: the markers stay where they were.

  The **erase tool** removes the marker clicked, with the tool modifier Delete Later Events (`erase.deleteLaterEvents`
  in `ui.toolModifiers`, Alt by default, [tools.md](tools.md)) every marker on its track from it on (or from the click,
  off a marker). With the **range selection tool** a double click selects the range between the markers around it
  (`marker.range`) on every track (p. 431); a drag on the marker track inside the selection range moves the range's
  contents there as on any track (`range.move`, [range-editing.md](range-editing.md), p. 432), snapped, and with the
  tool modifier Copy (`dragDrop.copy`, Alt by default) copies them; the selection range follows the mouse and stays
  where it went, and the markers stay where they are. A click there without a drag, and Shift and a drag, select a range
  as on any lane (a range of no length at the click, over the lanes between press and release after a drag up or down,
  a new range with Shift, p. 288), and so do its other clicks and drags (Shift and a drag outside the range adds to it). **Delete** (and
  Backspace) removes the selected markers (`marker.remove`), which the project window selects instead of events; a
  range selected deselects the markers, so that Delete deletes what was selected last.
- **Cutting a range in a cycle marker** (p. 425, #1190): with a range selected in a cycle marker, Ctrl+X
  (`range.cut`) or Delete (`range.delete`) takes the range out of the markers on the marker tracks in the range, as
  they take it out of events: a cycle marker that reaches across one of its edges gets shorter, and one that the range
  lies inside is split in two. The piece after the range keeps the marker's id and number, the piece before it is a new
  cycle marker with the first free number, the same name and color. Markers in the range go, position markers and
  cycle markers that the range covers whole, as a double click in one selects it; a position marker at the range's end
  stays, as an event that starts there does. Delete Time and Cut Time (`time`) leave every marker where it is; markers
  don't go to the range clipboard.
- The event display tells it about every change of the view (`EventDisplay::onViewChanged`); the marker elements are
  its own, in its event area, so the display's code doesn't know about markers.

The marker lines and marker events ignore pointer events, so the event lanes beneath them remain the mouse targets.
`MarkerLines` handles marker input on their shared event area.

The key editor, the drum editor and the in-place editor draw marker lines too, from the same setting and the same
markers (`markerLineTimes`), behind their notes and across their controller lanes ([key-editor.md](key-editor.md),
#2727, pp. 422, 425-426); they have no marker events, labels or mouse input on markers.

## Marker track controls

The track list's controls for marker tracks (pp. 422-423, the user setting `ui.trackControls` for `marker`, all six
by default in a controls area of 140 dp, [track-list.md](track-list.md)): `button[control=addPositionMarker]` (Add
Position Marker, `marker.add` at the cursor), `button[control=addCycleMarker]` (Add Cycle Marker at the locators;
Shift-click opens its name to type, p. 425), `button[control=activateMarkerTrack]` (Activate Track,
`marker.activateTrack`, `.checked` on the active one) and the drop-down lists `select[control=markerLocate]` (Locate:
the track's markers; choosing one locates to it with `marker.locate` and selects it), `select[control=markerCycle]`
(Cycle: its cycle markers; `marker.setLocators`) and `select[control=markerZoom]` (Zoom: the active marker track's
cycle markers, on every marker track, p. 424; the event display zooms to it). Each list's first item is its name, which it shows again after a choice. `app::AppUi` hands the
track list's choices to `ui::MarkerLines` (`TrackList::onMarker`).

The track list's context menu has **Show Marker Lines** (`#marker-lines-submenu`, p. 425): Active Marker Track, All
Marker Tracks and Off set `ui.markerLines`.

## Markers window

`ui::MarkersWindow` fills `resources/ui/markers.rml`, which `app::AppUi::toggleMarkers` opens in a window of its own
(Mod+M opens and closes it, from any window), as the reference's Project > Markers (pp. 426–431). It follows the
project through the app's shared reads (`ui::ProjectReads`, #378) like the event display and the marker lines do:

- `#marker-track` picks the active marker track (Set Focus to Marker Track), `marker.activateTrack`.
- `#marker-list`, a table in a list view ([widgets.md](widgets.md)), has a row per marker of the active marker track:
  the locate column, whose arrow marks the marker at the project cursor or the last one before it (`.at-cursor`) and
  where a click locates to the marker; then the id number, the type, the position, the end and length (cycle markers)
  and the description. All but the type are text fields, which Enter or leaving the field changes (`marker.set`; a
  number that is taken, text that isn't a number or a time, or an end before the position shows the old value again).
  Times are in the primary time format, the project setup's (`project.set {timeFormat}`, p. 317), with fps (User) at
  `transport.userFramesPerSecond`, which the window follows as it changes; lengths are shown as lengths ("0.2.0.0" for
  two beats in bars and beats); a new position moves a cycle marker as a whole, a new length moves its end. Rows select
  with clicks, Ctrl, Shift, the arrow keys, Page Up and Page Down, Home and End (p. 428); Enter locates to the selected
  marker.
- **Several markers at once** (p. 430): with several rows selected, a value typed into a text field (id number,
  description, position, end or length) changes only the marker of its row, as the reference does for timecode values
  and text fields. The reference changes several selected markers together only through an attribute's checkbox, and
  none of the attributes in its list (p. 429) is a checkbox here yet, so for now no edit changes several markers. A
  field left without a change, or given the value it has, changes nothing.
- **Columns** (p. 429): a click on a header sorts by its column, a second one the other way round, the position always
  second (`.sorted` and `.descending` on the header, with a `.sort-arrow` in it that the themes draw: up for the
  ascending order); dragging a header moves its column, dragging the line between two headers resizes the column on
  its left, and a press on the first column within reach of its left edge sorts and drags that column (a press on the
  locate side of that line does nothing). The locate column stays first. The Columns menu (`#marker-columns-menu`, items `#column-<name>`) hides and
  shows every column but Position (p. 429: Locate and Position can't be hidden); the Locate column has no item. Their
  order, hidden columns, widths and sorting are the user setting `ui.markerColumns` (`order`, `hidden`, `widths`,
  `sort`, `descending`), whose changes from MCP or Lua apply at once. End and Length put the position markers, which
  have neither, after the cycle markers in both directions; descriptions sort without regard to case, also of Latin-1,
  Latin Extended-A, Greek and Cyrillic letters.
- **Auto-Scroll with Project Cursor** (`#marker-auto-scroll`, p. 427), the user setting `ui.markersAutoScroll` (on by
  default): when the arrow moves to another marker, the list scrolls as little as it takes to show its row.
- **Marker settings** (`#marker-settings`, p. 428): Show Marker IDs on Marker Track (`ui.markerIds`), Cycle Follows
  When Locating to Markers (`transport.cycleFollowsMarkers`) and Sync Selection (`ui.markersSyncSelection`, on by
  default), with which the markers window and the project window's marker events select the same markers
  (`app::AppUi` gives each one's selection to the other), except while recording. When it starts syncing (the window
  opens, recording stops, the setting is turned on) the window takes the project window's selection. Each toggle sends
  the state it turns to, so that two clicks before the engine answers end as the toggle shows, and goes back to the
  setting if the engine refuses the change. The window lists only the active marker track's markers, so its selection
  is of those: a click replaces the project window's selection of markers, also of other marker tracks, and so does
  switching the active marker track, which drops the selected markers it no longer lists.
- Add Marker (`#add-position-marker`) adds a position marker at the cursor, Add Cycle Marker one at the locators,
  Remove the selected markers. The Functions menu moves the selected markers to the cursor in one undo step
  (`history.transaction` of `marker.set`s; cycle markers keep their length) and reassigns the position or cycle
  marker ids in timeline order (`marker.renumber`).

Closing the markers window, with its native close button or Mod+M, releases its project subscriptions and playback
watch. It sends no project reads after it closes; opening it again reads the current markers.

## DAWproject

- DAWproject has one list of markers in the arrangement and no ranges: it gets the markers of every marker track in timeline order, cycle markers at their start; read from another application, they become position markers on one marker track.

## Checks

`tests/marker_tests.cpp` covers the engine's commands, `marker.put` among them, and `range.cut` and `range.delete`
taking a range out of the markers: a cycle marker split, the piece after the range keeping its id and number,
shortened when the range reaches across or ends at either of its ends, removed with the position markers when the
range covers it, left whole with `time`, on the range's tracks only, in one undo step that redo repeats; a position
marker at the range's end staying; two cycle markers around the range on one track both split, the pieces before it
numbered one after the other; and a cycle marker on a linear marker track split in samples. `tests/markers_ui_tests.cpp`: on the fake window system, marker lines for the active track,
every track and none as the setting changes, behind the events and on the display's timeline; marker events and labels
on the marker tracks' lanes, following vertical zoom; Alt-click adding a marker only on a marker track and off cycle
markers, a double click setting the locators and Alt zooming; and, with the event display, the marker lines and the
markers window all open, one undo step reading the whole project once, the one `project.get` shared by the three
views, and three changes arriving while a read is out loading each view once per answer, not once per change
(#378). In the app's UI (`test::UiApp`): Mod+M opening and closing
the markers window, its rows, locating from the locate column and with Enter, the arrow at the cursor, editing
descriptions and ids, the functions, adding and removing markers and picking the marker track; editing positions, ends
and lengths in the primary time format and refusing what isn't valid; sorting by a column with the position second,
moving and resizing columns and the setting's changes from MCP; Auto-Scroll on and off, Page Up and Page Down; a
description or length typed into one of several selected rows changing only that row; the marker settings: marker ids on
the marker track, cycle follows and sync selection both ways, paused while recording; and the marker key commands
locating, setting and recalling markers. `tests/marker_tests.cpp` covers `transport.cycleFollowsMarkers` for the three
locate commands.
`tests/marker_tests.cpp` also checks that `project.get` gives each marker its position and end in project samples,
also after a tempo change.

`tests/markertrack_ui_tests.cpp`: on the fake window system, dragging a position marker, moving a cycle marker by its
upper border, resizing it by its handles, a press inside it only selecting it, several selected markers moving in one
undo step, snapping to bars and dropping on another marker track, also straight down; Ctrl-drag adding a cycle marker,
also snapped from a press off the grid, Shift+Alt-click and Shift+Ctrl-drag adding and renaming; the erase tool with
and without Alt, and with another key as the tool modifier; a drag released outside the window ending at the next
press; the range tool's double click between markers, also injected with a first press whose frame takes longer than
the double click time, and on RmlUi's frozen clock its limits: presses 0.6 s or 4 dp apart are two clicks, 0.4 s or 2
dp apart one double click; an action right after the double click waiting for its range (`marker.range`) and finding
the range between the markers; its drag by the marker track moving and, with Alt, copying the range's contents, a click
in the range, a drag there straight up and Shift and a drag there selecting ranges as on another lane, and a range
drag released outside the window putting the range back at the next press without moving anything. In the app's UI:
the marker track's controls adding markers (Shift-click renaming), activating the track and locating, cycling and
zooming from the lists, the Zoom lists having the active marker track's cycle markers; Delete, also with a range
selected after a marker; a range dragged in a cycle marker on the marker track's lane and Mod+X leaving two cycle
markers (p. 425); and the context menu's Show Marker Lines. Marker files:
`tests/marker_tests.cpp` has the CSV round trip byte for byte with undo, also of marker tracks with the same name,
a spreadsheet's file and files that change nothing, among them rows of one Track Number with different names;
`tests/midifile_tests.cpp` the marker tracks in type 1 and type 0 files, the same file exported again and the limit
of 10 marker tracks; `tests/markers_ui_tests.cpp` the File menu's items through the file dialog.

`tests/markers_ui_tests.cpp` also closes the native markers window during playback and checks that its watch ends, later
edits send no project reads for it, and reopening lists the current markers. A mouse target test places both marker
overlays above ordinary event lanes and checks that mouse input reaches those lanes.

Not yet: locking marker tracks; importing markers from wave files.

CSV files preserve empty marker tracks with a Type Track row: Track Number, Track and Time Base identify the track, and all marker fields are empty. Such rows do not add to the returned marker count. The importer also detects semicolon-separated headers and accepts decimal commas for Position and End in those sheets; comma-separated files retain decimal points. Quoting, embedded separators, quotes and line ends keep their usual CSV meaning.

When a type 1 MIDI file has marker-only tracks but no merged markers, import into a project without marker tracks first creates an empty active marker track for the tempo track's empty role. Separate populated marker tracks stay separate on the next export. An existing active marker track is retained; type 0 files still merge all markers. Tests cover byte-identical re-export, undo and redo with a new or existing empty active marker track.
