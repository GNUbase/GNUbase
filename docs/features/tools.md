# Project window tools

The tools of the project window's toolbar (#86, reference manual pp. 57-65): what a press in the event display does,
the toolbox, the mouse pointers and the notification when a key chooses a tool (#469, pp. 65, 1602).
The code is in `src/ui/eventtools.cpp` (the gestures, the selection range, the tool modifiers) and
`src/ui/eventdisplaymenus.cpp` (the buttons and menus), on top of the object selection tool in `eventediting.cpp`
([parts-and-events.md](parts-and-events.md)). Every edit goes to the engine as the `event.*`, `midiPart.add` and
`transport.*` commands that MCP and Lua have too; the tool itself, like the selection, is the display's and not in the
project or undo.

## Tools

`EventDisplay::setTool` chooses one, `tool()` reads it; the display's root names it in its attribute `tool`, for MCP's
`ui_dom`. Snapping ([snap.md](snap.md)) applies wherever a tool places something.

| Tool (`tool`) | Click | Drag | Double click | Reference |
|---|---|---|---|---|
| Object Selection (`objectSelection`) | Selects ([parts-and-events.md](parts-and-events.md)) | Moves, copies, resizes; from an empty spot a rectangle that selects what it touches (Ctrl or Shift: adds it) | Adds a part on an empty MIDI lane | pp. 253, 256-270 |
| Range Selection (`rangeSelection`) | A range of no length there; with the Audio Segment Editing modifier, the audio segment there | A range from where it started, across the lanes it passes; in the range on its tracks it moves the range's contents, and Alt copies them; with the Audio Segment Editing modifier the range encompasses whole audio segments ([volume-curves.md](volume-curves.md)); with the modifier, dragging a range's start or end moves it to a segment's start or end ([range-editing.md](range-editing.md)) | The range of the event, or of the gap between two events; with Shift added to the range | pp. 285-288 |
| Comp (`comp`) | Brings the take to the front, or on a lane back again; with Shift selects it, with Alt splits all takes there, with Ctrl auditions | On a lane of a track whose lanes show: comps the range; on the track's own lane: moves or sizes the takes of all lanes that start and end together ([comping.md](comping.md)) | | p. 228 |
| Draw (`draw`) | The bar there as an empty part | An empty part from where it started, shown while dragging | | p. 250 |
| Erase (`erase`) | Deletes the event | | | p. 255 |
| Split (`split`) | Splits the event there | | | p. 268 |
| Glue (`glue`) | Glues the event to the next one on its track | | | p. 269 |
| Mute (`mute`) | Mutes or unmutes the event | A rectangle that mutes what it touches | | p. 277 |
| Zoom (`zoom`) | Zooms in by 2 around the click; Alt zooms out | A rectangle whose stretch of time it zooms to | Undoes the zoom before it; with Alt redoes the zoom undone last | pp. 101-104 |
| Line (`line`) | | | | p. 873 |
| Play (`play`) | Auditions the audio track from there until the mouse is released | Scrub mode: scrubs the track along | | pp. 252-253 |
| Time Warp (`timeWarp`) | Free Warp: a warp marker on the audio event there | Warp Grid: the musical position pressed plays where it is released; Free Warp: a warp marker moved there ([time-warp.md](time-warp.md)) | | pp. 1465-1467 |
| Color (`color`) | Gives the event the tool's color, or the selection if the event is in it; Alt takes the event's color; Ctrl/Cmd opens the Choose Event Color pane for it ([colors.md](colors.md)) | | | pp. 114-115 |

- **Modes.** The object selection tool sizes normally, with sizing moves contents or with sizing applies time stretch
  (`setSizing`, [parts-and-events.md](parts-and-events.md)). The line tool has the modes line, parabola, sine,
  triangle and square (`setLineMode`, the root's attribute `line-mode`); it draws on automation tracks
  ([automation-tracks.md](automation-tracks.md)), as do the object selection, draw and erase tools there, and does
  nothing on parts and events. The range selection tool selects a range of one automation track there. The play tool
  has the modes play and scrub (`setPlayMode`, the root's attribute `play-mode`). The time warp tool has the modes
  Warp Grid, Warp Grid (musical events follow) and Free Warp (`setWarpMode`, the root's attribute `warp-mode`:
  `warpGrid`, `warpGridFollow`, `freeWarp`).
- **Draw** makes MIDI parts on MIDI and instrument tracks and audio parts on audio tracks
  ([audio-parts.md](audio-parts.md)). A drag's ends snap.
- **Play** auditions the pressed audio track from where it presses until the mouse is released, past its channel and
  without the transport (`audition.start`, `audition.stop`, [audition.md](audition.md)). In scrub mode the press and
  every move of the drag scrub the track to the mouse's position (`audition.scrub`), forwards or backwards at the
  mouse's speed, and move the project cursor along. At an audio event's lower left or right corner, the lower half of
  its edge, a drag in scrub mode resizes the event as the object selection tool does (`event.resize`, the resize
  pointer there) and scrubs what the event plays at the edge the release gives it, snapped: its clip at that clip
  frame (`audition.scrub` with `clip`, from the drag's `event.previewResize`), also over audio the event hides yet,
  and without moving the cursor (p. 268); the upper half of the edge scrubs the track, as the rest of the event does.
  An event too narrow for edges, as for the object selection tool, scrubs the track everywhere. A click there
  without a drag does nothing more: no tool modifier of the object selection tool's clicks. What the play tool
  auditions or scrubs ends with the event display too, as when the project window closes by a key command during
  the press. On other tracks it does nothing yet.
- **Cross-hair cursor.** It shows with the tools that use it (object selection, range selection, draw, split, line),
  not with the others (p. 110).
- **Selection range.** `range()` is the range: start and end in project samples and the tracks it covers by id, also
  in the root's attributes `range` (`"start end"`) and `range-tracks`, and drawn as `.range-selection` (`.shown` while
  there is one). Its edges snap. With Snap to Zero Crossing on, a range that a drag, a click or a double click made
  then moves its edges to zero crossings of the audio on its tracks (`snap.zeroCrossings`, [snap.md](snap.md), p. 285),
  unless it changed meanwhile. Until `snap.zeroCrossings` has answered, the display's actions wait, and engine key
  commands with them (`EngineBinding::sendAwaited` and `afterAwaited`), so that an edit right after the release, such
  as Delete, edits the range where its edges went, and an undo after it comes after it. A press while actions wait,
  which may start another range, first lets them run on the range they waited for (`runWaitingActions`: the binding
  settles, at most two seconds). A script that draws a range and edits it through the UI has the edit in its undo
  step ([scripts.md](scripts.md), #1086). Choosing the range tool selects no events; choosing another tool selects
  the events in the range instead and ends
  it (p. 286). The edit commands edit the range ([range-editing.md](range-editing.md)). While the range crosses audio
  on its tracks, a `.range-volume` handle shows at the top edge's middle of the `.range-selection`; dragging it
  changes the volume of the audio in the range ([volume-curves.md](volume-curves.md), p. 402).
- **Combine selection tools** (`setCombineSelectionTools`, p. 253): the object selection tool selects ranges in the
  upper half of a lane at least two rows high and events in its lower half; on lower lanes it selects events only. A
  row is the least height of a track, `g_trackRow` (20 dp), and the lane's height counts with vertical zoom.
- **The rectangle** that the object selection, mute and zoom tools drag, and the part that the draw tool drags, show
  as `.tool-rectangle` (`.shown` while dragging). The zoom tool's rectangle zooms across only while the user setting
  `ui.zoomToolHorizontalOnly` is on (Zoom Tool Standard Mode: Horizontal Zooming Only, pp. 101, 1602; default on, on
  the Preferences dialog's Editing - Zoom page). Off, it zooms the track heights too, so that the tracks it spans fill
  the lanes' height, scrolled to its top, in one step of the zoom history. The display follows `settings.changed`.
  The audio part editor's Zoom tool follows the same setting for its lanes
  ([audio-part-editor.md](audio-part-editor.md)).

## Tool modifiers

The modifier keys that change what a tool does (p. 1601) are the user setting `ui.toolModifiers`, by action, each
`ctrl` (Cmd on macOS), `alt` and `shift` joined with `+`, or empty for none; what the setting leaves out has its
default. A modifier applies when exactly its keys are held. The display reads the setting when it starts and follows
`settings.changed`, so a change from MCP or Lua applies at once.

| Action | Default | Does |
|---|---|---|
| `dragDrop.constraintDirection` | Ctrl | A drag of events goes only across or only up and down, whichever way the mouse went further |
| `dragDrop.copy` | Alt | A drag of events copies them |
| `dragDrop.sharedCopy` | Alt+Shift | A drag of MIDI parts makes shared copies |
| `select.slipContent` | Ctrl+Alt | A drag of events slips their content under their borders ([parts-and-events.md](parts-and-events.md), p. 273) |
| `select.splitEvent` | Alt | A click with the object selection tool splits the event |
| `select.setCursorPosition` | Alt+Shift | A click with the object selection tool moves the project cursor there |
| `sizeObjects.disableSnapping` | Ctrl | Resizing at an event's lower corner doesn't snap |
| `split.splitRepeated` | Alt | The split tool cuts the event into pieces as long as from its start to the click |
| `glue.glueAllFollowing` | Alt | The glue tool glues every following event on the track |
| `erase.deleteLaterEvents` | Alt | The erase tool deletes every later event on the track too |
| `range.selectFullVertical` | Alt+Shift | A range takes every track |
| `range.audioSegmentEditing` | Ctrl+Shift | With the range tool, a click or drag encompasses whole audio segments, and dragging a range's start or end moves it to a segment's start or end |

The reference's other modifiers belong to features that come later (slipping a selection range's content, time warp,
trim, the info line).

## Toolbar and keys

`resources/ui/project.rml` has a button per tool, `button[tool=<name>]`, checked for the tool chosen, and the toggle
`#combine-selection-tools` with an icon of its own (`tool-combine-selection.svg`). A button with `tool-menu` gets that menu as its `menu` once its tool is chosen, so the
first click chooses the tool and the next opens its modes (p. 265): `#object-selection-menu` with the sizing modes and
`#line-menu` with the line modes, `#play-menu` with the play modes and `#time-warp-toolbar-menu` with the time warp modes,
each with the mode checked. The toolbox and the context menu's Tools choose the time warp tool too, and the
Tools' Time Warp Mode chooses it with a mode. The toolbar hides sections that do not fit in a narrow window: with the
color tool's button, a 1024-pixel window at a dp ratio of 1 has no room for the Quantize section and those after it
with the default labels, until the zoom presets are hidden, and a 1000-pixel window shows fewer sections once the
snap and grid types show their longest names.

The commands are in `EventDisplay::actions()`, and `app::AppUi` binds the reference's keys (p. 1569) in the project
window: `tool.objectSelection` 1, `tool.rangeSelection` 2, `tool.split` 3, `tool.glue` 4, `tool.erase` 5, `tool.zoom`
6, `tool.mute` 7, `tool.draw` 8, `tool.play` 9, `tool.line`, `tool.comp`, `tool.timeWarp` and `tool.color` (no key), `tool.previous` F9, `tool.next` F10 (along the
toolbar, around at the ends) and `tool.combineSelectionTools` Alt+Shift+1.

A tool chosen with one of these commands, by its key or from Lua's `gnubase.ui.command`, shows its name for a
moment over the event display (p. 1602): `#tool-notification`, a `<notification>` ([widgets.md](widgets.md)), also
"Combine Selection Tools On" or "Off". The user setting `ui.toolSwitchNotification` (default on) switches it off.
The toolbar's buttons and the toolbox show none. The audio part editor's zone binds the same tool keys, F9 and F10
and Alt+Shift+1 for its own tools ([audio-part-editor.md](audio-part-editor.md)).

## Toolbox and context menu

A right click in the event lanes opens the context menu `#event-display-menu` or the toolbox `#toolbox` (p. 65), at
the mouse. With the user setting `ui.toolboxOnRightClick` (Show Toolbox on Right-Click, p. 1602; default off) a right
click opens the toolbox and a right click with any modifier key (Ctrl, Alt, Shift, Cmd) the context menu; while it is
off, the other way round. The display sets the event area's `contextmenu` and `modifiercontextmenu` attributes from the
setting, and the widget library opens the one the keys ask for ([widgets.md](widgets.md)); it follows
`settings.changed`, so MCP's and Lua's `settings.set` apply at once.

- The **toolbox** has the toolbar's tools as icons, `menuitem[tool=<name>]` with the tool chosen checked; a click
  chooses the tool and closes it.
- The **context menu** has a Tools submenu with the same items, then the edit commands that act on the selection or
  the selection range, as the Edit menu runs them ([main-menu.md](main-menu.md)): Cut, Copy, Paste, Delete, Split at
  Cursor, Split Range, Crop Range, Glue, Duplicate, Repeat, Select All, Select None, Mute, Unmute, Lock and Unlock.
  A right click that opens it on an event that isn't selected selects that event first, so that they act on it; on a
  selected event, or on nothing, the selection stays. On an event it also ends a range, as a press there does with
  the selection tools combined, so the commands act on the event. Where a press selects a range (the range selection
  tool, and a lane's upper half with the selection tools combined) the right click leaves the events alone, and the
  commands act on the range. Split Range and Crop Range only edit the selection range, so they are shown disabled
  while there is none (Crop Range also while it has no length), here and in the Edit menu; so are Cut Time, Delete
  Time and Insert Silence (`EventDisplay::canRun`). Without a range Cut and Copy take the selected events, disabled
  while none is selected ([range-editing.md](range-editing.md)). Their keys still run them, and without a range
  they do nothing. The toolbox leaves the selection as it is.

The key editor (and with it the drum editor), the audio part editor and the sample editor have toolboxes of their own,
`#key-editor-toolbox`, `#ape-toolbox` and `#se-toolbox`, with their toolbars' tools; a right click in each display opens
the toolbox by the same setting, and the key editor's other right click its note context menu
([key-editor.md](key-editor.md)). `ui::Toolbox` (`src/ui/toolbox.h`) builds the menu and follows the setting for all of
them ([key-editor.md](key-editor.md), [audio-part-editor.md](audio-part-editor.md),
[sample-editor.md](sample-editor.md)).

## Mouse pointers

Over the event lanes, the pointer shows what a press there does. The display names it in the event area's attribute
`pointer`, by the tool and where the mouse is, and `resources/styles/base.rcss` gives each name its pointer with
RmlUi's `cursor` property; the pointers are SVG files in `resources/cursors` ([svg.md](svg.md)).

| `pointer` | Where | Pointer |
|---|---|---|
| `objectSelection`, `comp`, `color` | The object selection, comp and color tools | The OS's arrow |
| `resize` | The object selection tool at an event's lower left or right corner (the lower half of its lane), where a drag resizes it (6 dp, on events wider than 18 dp), except the repeat handle, and except with Ctrl or Shift held unless they are a tool modifier (they add to the selection then); the rest of the edge acts on the event's middle. Also elsewhere on an event with the tool modifier Slip Event Content held, where a drag moves its content across | `resize` |
| `repeat` | The object selection tool over the repeat handle in the middle of an event's right border, on lanes at least 80 dp high, or with Alt at the last selected event's lower right corner, where a drag repeats the selection ([parts-and-events.md](parts-and-events.md), p. 271) | The OS's pointing hand |
| `toFront` | The object selection tool on a take's handle in the middle of its lower border ([comping.md](comping.md)) | The OS's pointing hand |
| `resize`, `split`, `play` | The comp tool at a take's start or end on its track's own lane, or with Alt and Shift; with Alt; with Ctrl | Those of these names |
| `copy` | The object selection tool on an event with the copy tool modifier (Alt) held, where a press drags it and the drag copies it (p. 270); where Alt is also Split Event's, the copy pointer wins over the split one, as a press drags. Also inside a selection range on one of its tracks with Alt, where a press drags its contents and the drag copies them (p. 291) | `copy`, an arrow with a plus |
| `split` | The object selection tool on an event with the tool modifier Split Event held and the copy modifier not, e.g. remapped, where a click splits it (p. 268) | `tool-split` |
| `draw` | The object selection tool on an empty spot of an audio, MIDI or instrument lane with Split Event held, where a drag draws a part (p. 250) | `tool-draw` |
| `resize`, `resizeVertical` | The range selection tool just inside the selection range's start or end, or its top or bottom, where a drag moves that edge, without Shift ([range-editing.md](range-editing.md)) | `resize`, the OS's `ns-resize` |
| `rangeSelection` | The range selection tool, and with the selection tools combined the upper half of a lane two rows high (p. 253) | `tool-range` |
| `draw`, `erase`, `split`, `glue`, `mute`, `zoom`, `line`, `play` | That tool | `tool-<name>`, the play tool's `tool-play` |
| `timeWarp` | The time warp tool ([time-warp.md](time-warp.md)) | `tool-timewarp`, a clock with arrows (p. 1466) |

On an automation track the pointer is the chosen tool's, also with the selection tools combined, as a press there
edits points with that tool ([automation-tracks.md](automation-tracks.md)).

The pointer is the one for a press with the modifier keys held, by the user setting `ui.toolModifiers`. It changes as
the mouse moves, and at once when a tool is chosen, the view scrolls or zooms, or a modifier key goes down or up while
the mouse rests over the lanes; a modifier stays held while another key of it is down (the other Shift key, or Cmd for
Ctrl). Once the mouse has left the lanes, also for a menu opened over them, it no longer follows; it follows again
when the mouse is back, also without moving, as when a tool chosen in the toolbox closes it. A drag keeps the one it started
with, also where it leaves the lanes: the event area has RCSS `drag: drag`, and RmlUi shows a drag's element's pointer
until the button is up. MCP's `ui_windows` reports the pointer shown, as `cursor`: empty for the OS's arrow, also where
a pointer's picture didn't load or RmlUi names one the OS doesn't have, such as its autoscroll pointers.

Not yet: the drumstick tool, and pointers of their own for the sizing modes and the color tool; the rest of the
reference's context menu, with the Audio and MIDI menus' functions, follows with those menus. On X11, SDL shows only a
pointer's scale-1 picture. The Preferences dialog's Editing - Tools page shows the two settings
([preferences.md](preferences.md)), which `settings.get` and `settings.set` reach too.

## Checks

- `tests/eventediting_tests.cpp` (fake window system, real engine), a test per tool: the tool commands, next and
  previous around the ends, the root's attribute and the cross-hair cursor; the object selection tool's rectangle, with
  Ctrl, setting the cursor, and resizing at the lower corners, not the middle of the right edge; splitting, snapped,
  into equal pieces, and with a tool modifier changed through `settings.set`; gluing to the next and to all following
  events; erasing one and all later events; muting and unmuting with clicks and a rectangle; coloring an event and the
  selection with the color tool, taking an event's or a track's color with Alt, the wheel's steps around the color set
  and Ctrl asking for the pane; zooming in, out, to a rectangle, back with a double click and forward again with Alt,
  neither leaving the double click's first click to redo; the rectangle zooming the track heights with
  `ui.zoomToolHorizontalOnly` off; drawing parts, snapped, by dragging and with a click, and MIDI parts with the object
  selection tool and Alt, none on audio tracks or with the line tool; auditioning the audio lane's track on the dummy
  device while the mouse is pressed, nothing on a MIDI lane, scrubbing with a drag, and resizing an audio event at its
  lower corners in scrub mode, with its pointer there, while the upper part of the edge scrubs, the dummy device playing
  the clip's hidden audio that an edge dragged outwards reveals, the start edge scrubbing the clip at the event's
  offset, an event of 18 dp scrubbing the track at its corners, and Alt and Alt+Shift clicks there neither splitting nor
  locating; an event display that goes away during a press of the play tool, in either mode and during a resize, ending
  the audition; ranges by dragging, clicking and double clicking on events and gaps, with Shift, snapped and on every
  track, and the events they select when another tool takes over; range edges at zero crossings with Snap to Zero
  Crossing, for a drag, a click and a double click on an event and on a gap, and an edit right after the release waiting
  for them, also when a press starts another range before the answer (it edits the first range); ranges that encompass
  whole audio segments with the Audio Segment Editing modifier, by a click on each segment and by a drag across them,
  and a range's start or end dragged with the modifier to a segment's start or end; the volume handle at the top of a
  range over audio, dragged to the volume of the audio in it, with its readout, and hidden on a range over no audio; the
  combined selection tools, and a lane less than two rows high selecting events only, with the object selection tool's
  pointer; the pointer per tool, at events' lower corners, the middle of the right edge and in a combined lane's upper
  half, also when a tool is chosen while the mouse rests; the pointer with tool modifiers held, also when Alt goes down
  and up while the mouse rests, with both Alt keys and with Cmd and Ctrl, with Set Cursor Position and Shared Copy over
  an event, and with the modifiers changed through `settings.set`; a drag's pointer over the ruler, and the pointer not
  following changes once the mouse has left the lanes; a right click selecting events only where a press selects them,
  and ending a range.
- `tests/uiapp_tests.cpp`: the toolbar's tool buttons, the keys 1 to 9, F9, F10 and Alt+Shift+1 in the app's project
  window, the object selection tool's, the line tool's and the play tool's mode menus on a second click; scrubbing an
  audio track with the mouse, and the dummy device playing it while the button is held; the split tool and the range
  tool driven with the mouse as MCP's UI tools drive it; the toolbox and the context menu on right clicks with and
  without modifiers, with the setting on and off, a tool chosen from each, a modifier held while a tool is chosen in the
  toolbox staying on the pointer, a right click selecting the event for the context menu; the context menu's range
  commands disabled without a range, Cut and Copy not with a selected part, and cutting with one, after a right click
  that leaves the event unselected; the Edit menu's Cut Time, Delete Time and Insert Silence disabled without a range
  with a length and running with one; the notification after a key, not after a button or with the setting off, on
  RmlUi's frozen clock; the pointer as `ui_windows` reports it, also right after a tool is chosen in the toolbox.
  `tests/automationtracks_tests.cpp`: an automation track's pointer with the selection tools combined.
  `tests/keyeditor_ui_tests.cpp`: the key editor's toolbox by the setting and modifiers, its checked tool moving on a
  choice in the toolbox or the toolbar. `tests/pointers_ui_tests.cpp`: the time warp tool's pointer. The project
  window's golden image shows the toolbar.
- `tests/audioparteditor_ui_tests.cpp`, `tests/sampleeditor_ui_tests.cpp` and `tests/drumeditor_ui_tests.cpp`: the audio
  part, sample and drum editors' toolboxes by the setting and modifiers.
- `tests/widgets_tests.cpp`: `modifiercontextmenu` with each modifier key, and notifications.
  `tests/svg_tests.cpp`: every pointer rasterizes at each scale with its hotspot inside it, and broken ones fall back
  to the OS's arrow, which RmlUi's system interface then reports as no pointer, as it does names the OS doesn't have.
