# Event display

The project window's timeline (#84, reference manual pp. 67–73, 101–104, 110, 316–317): the events of every track
under a ruler, with an overview line above, the project cursor and a cross-hair cursor, zoom and scrolling, and the
menus for the ruler's time format, zoom presets and auto-scroll. The code is `ui::EventDisplay`
(`src/ui/eventdisplay.h`, its menus in `src/ui/eventdisplaymenus.cpp`), with the time formats in
`src/ui/timeformat.h`; it draws with the canvas elements ([canvas.md](canvas.md)) and uses the widget library's
buttons, menus and dialogs ([widgets.md](widgets.md)).

## Structure

`EventDisplay` fills an element of a document and follows the project through the engine binding
([ui-engine-binding.md](ui-engine-binding.md)): it is one more client of the engine API, and shows what any client
changed. The app shows it in the main zone of the project window (`resources/ui/project.rml`, `AppUi::showProject`,
[docking.md](docking.md)), under the toolbar with the auto-scroll and zoom presets buttons, right of the track list
([track-list.md](track-list.md)), which shows a row beside each lane. Hiding the overview line, a strip of the window, hides the display's `.overview`.

```
.event-display                  the element the document gives it
  .overview                     the overview line
    event-lanes                 every event of the project in one row
    .overview-view              the part the view shows
  .timeline
    ruler.timeline-ruler        the ruler, in the chosen time format
      .locator-range            the locator range, in the upper half
      .locator-handle           two, .left-locator and .right-locator
    .event-area
      .locator-area             the locator range, behind everything
      event-lanes.grid-lines    the grid's lines, behind everything (snap.md)
      event-lanes.grid-accents  four, .accent-1 to .accent-4: the grid lines on metronome clicks (snap.md)
      event-lanes.events        a lane per track
      event-lanes.muted-events  muted events again, over them (parts-and-events.md)
      event-lanes.selected-events  selected events again, over those
      .waveforms                a waveform per audio event near the view (peaks.md)
      event-lanes.snap-points   a line at each audio event's snap point (snap.md)
      .hitpoints                the selected audio event's hitpoints: a line with a handle at the top of its lane at
                                each that counts, while the zoom is high enough (hitpoints.md)
      part-contents.part-contents  MIDI parts' notes and controllers
      event-names.event-names   the names of events and parts
      fade-lines.fades          fade and volume lines, the selected audio events' handles (fades.md, volume-curves.md)
      .cross-hair-vertical, .cross-hair-horizontal
    .project-cursor             across the ruler and the lanes
```

Selecting and editing events, with the mouse and with the edit commands, is in [parts-and-events.md](parts-and-events.md);
snapping them, with the toolbar's snap controls, in [snap.md](snap.md).

`resources/styles/base.rcss` lays it out; the themes color it ([themes.md](themes.md)). Code sets only what comes from
data: the canvas elements' attributes `start` (seconds at the left edge), `scale` (seconds per dp) and `scroll-top`,
where the cursors are, and the overview's rectangle. The cross-hair cursor shows by style sheet while the mouse is over
the lanes and the display has the class `cross-hair` (`setCrossHair`), with the tools that use it ([tools.md](tools.md)). The
attributes show the view to MCP's `ui_dom`.

- - **Data.** On `history.changed` (every change to the project and every undo) and `project.reset` it asks for
  `project.get` again, through the app's shared project reads (`ui::ProjectReads`, #378), so that the views that read
  the whole project after a change (the marker lines, the markers window, the MIDI editors) share one read per change,
  but not after a step that changed only channels or a bus's volume, whose `channel.changed` and `bus.volume.changed` it
  takes into the project it read instead (#1881, [ui-engine-binding.md](ui-engine-binding.md)), and shows each track's
  audio events and MIDI parts in seconds: musical positions through the tempo map, linear ones by the sample rate, audio
  lengths by their media file's rate, and a warped event's by its `playedLength`, where its warp ends it, its waveform
  stretched evenly over it ([warp.md](warp.md)). The project cursor follows `transport.changed`, and while playing
  `Engine::playbackPosition` once a frame. Reading the whole project after each change is simple; reading only what the
  events name can come when projects get large. A video track's video events draw as blocks named after the media file
  ([video.md](video.md)) and are selected and edited as the other events are.
- **Recording takes.** While a recording runs (`recording.changed`, or `recording.get` when the display opens), the
  display draws each track's growing files as events over its lanes with their waveforms in the track's color, from the
  take positions and file frames the recorder reports, and each MIDI and instrument track's takes as parts with their
  notes and controller events, the one that goes on and its held notes up to the project cursor (#2884).
  `recording.added` or `recording.failed` ends them, and the project's events show in their place (#2709); a
  `recording.changed` without tracks ends them too, when a MIDI recording recorded nothing or Re-Record threw the
  recording away.
- **Time axis.** Seconds from the project start, so that the view keeps its time when the sample rate changes. Nothing
  scrolls before the project start.
- **Live reload** loads `project.rml` again without the display in it; reopen the app.
- **Markers** draw into the event area, with lanes of their own, through `onViewChanged` ([markers.md](markers.md)).
- **Hitpoints.** The selected audio event's hitpoints that count show as a line with a handle at the top of the
  event's lane at each one that plays inside the event, at least 4 dp apart, while the zoom is high enough
  ([hitpoints.md](hitpoints.md)).
- **Colors.** Events and parts show their own color, or else their track's ([colors.md](colors.md)).
- **Refused edits.** When the engine refuses an edit of events, such as a glue of MIDI parts that follow global
  transpose differently ([transpose.md](transpose.md)), the notification `#edit-refused` shows its reason for four
  seconds over the lanes, and the log has it too (#1367). The global tracks' lanes (`ui::GlobalEventLane`,
  [transpose.md](transpose.md), [arranger.md](arranger.md)) show the reasons of their refused edits there too
  (`EventDisplay::showRefusal`), and read the project from the display's answer instead of asking for it again.

## Names, part contents and preferences

The Event Display pages of the preferences (reference manual pp. 1603-1604, 1607; #1313; [preferences.md](
preferences.md)) are user settings, so `settings.set`, MCP and Lua change them as the dialog does, and the display
follows `settings.changed`:

| Setting | Default | Shows |
|---|---|---|
| `ui.showEventNames` | on | each event's and part's name at its top left (`<event-names>`); an audio event without a name of its own (`event.set` `name`) shows its clip's |
| `ui.hideTruncatedEventNames` | off | names too long for their event are left out instead of cut |
| `ui.highlightSelectedEventBorders` | off | the class `highlight-selected-borders` on `.event-display`: the themes outline selected events wider, in their signal color |
| `ui.eventOpacity` | 100 % | how opaque the events' bodies are (`body-opacity` of `event-lanes.events`) |
| `ui.smallestTrackHeightForData` | 20 dp | lanes lower than this, as high as they are now with vertical zoom, show no waveforms and no part contents |
| `ui.smallestTrackHeightForName` | 28 dp | lanes lower than this show no names |
| `ui.appendClipName` | off | Append Clip Name to Event Name (p. 1604): an audio event with a name of its own shows its clip's after it in brackets, "Lead (take)" |
| `ui.waveformBrightness` | 50 % | the waveforms' `brightness` |
| `ui.partDataMode` | Lines | MIDI parts show their notes as lines (`<part-contents>`), as notation on a staff with Scores, or nothing with Off |
| `ui.showControllers` | on | MIDI parts show their controllers, pitch bend and pressure as bars under the notes |
| `ui.noteBrightness` | 50 % | the notes' `brightness` |
| `ui.controllerBrightness` | 50 % | the controllers' `controller-brightness` |
| `editing.useDrumEditor` | on | MIDI parts on tracks with a drum map show their notes as drum symbols, diamonds at their starts, whatever Part Data Mode says (p. 1603), in rows in the drum map's order from the top, as the drum editor has them |

The display keeps the names and contents of each lane in seconds, read with the events from `project.get` (notes and
controllers at their ticks from the part's start, through the tempo map), and gives the canvases those of the lanes high
enough for them. Automation lanes show neither. A pattern event shows the notes of the pattern it plays
(`engine::midi::patternNotes`, #181), not those the part holds itself. An audio event partly behind another one shows
its name at the start of each piece of it that shows, as the lane shows those pieces. While events are dragged, their
names and notes follow the selection overlay, and a repeat drag shows them on each copy too. Muted events' names and
notes draw in `.muted-events` layers (`<event-names class="muted-events">` and `<part-contents class="muted-events">`),
which the themes dim. Event Opacity applies to the bodies of every event the display draws: selected and muted ones and
folders' data blocks too. With Part Data Mode Scores, `<part-contents>` draws the notes as notation on a five-line
staff in the theme's muted color, with ledger lines past the staff and the noteheads inside each part's box: the clef
is chosen from the part's range, whole and half notes have hollow noteheads, shorter notes have flags or beams grouped
by the time signature at the part's start, and notes are spelled by the key of the part's root key or else the
project's, with sharps, flats and double accidentals before the noteheads. Parts on a track with a drum map (while Use
Drum Editor when Drum Map is assigned is off) show percussion notation by the map's score settings
([drum-editor.md](drum-editor.md), #1838): a percussion clef, each note at its sound's display note with its notehead
and without accidentals, stems and beams by voice, a ring for the technique Open, a ring with a line for Half Open and a
plus for Closed and Mute, and nothing for sounds without an instrument type. The ticks the display gives the notes keep
their lengths through the tempo map. A display that opens starts with the preferences stored then.

## Ruler and time formats

The ruler shows bars and beats (the default), seconds, timecode at the project's frame rate, samples, or timecode at a
frame rate of the user's (`setRulerFormat`; its `format` attribute names it: `barsBeats`, `seconds`, `timecode`,
`samples`, `userFrames`). The format is the project's snap settings' `format`, so the snap grid follows it and the
project keeps it ([snap.md](snap.md)). `ui::rulerScale` puts labels at least their width and an em apart:

- **Bars and beats** where the tempo and signature maps put them: every few bars (powers of two), every beat, every
  sixteenth, or every 60, 30, 15, 5 or 1 display ticks (120 per sixteenth), the finest step that keeps labels apart
  where the tempo is fastest and the bars or beats shortest. Labels leave out what is zero: `5`, `5.2`, `5.2.3`,
  `5.2.3.60`. Minor ticks mark beats, sixteenths or parts of the step.
- **Seconds** in steps from 1 ms to an hour (`0:00:05`, `0:00:01.020`), **timecode** in steps of frames, then of
  seconds and minutes (`00:01:00:00`, `;` before the frames at drop-frame rates), **samples** in decimal steps.
- `ui::formatTime` writes a position the way position displays do (`0001.01.01.000`, `0:00:01.500`, `00:00:01:12`, `72000`),
  exactly as the engine converts it (`engine/time`).

**Time format menu** (`#ruler-format-menu`): the arrow button at the ruler's right end (`.ruler-format`, in the
document) and a right click anywhere in the ruler open it, with Bars+Beats, Seconds, Timecode, Samples and fps (User);
the ruler's format is checked, and below them Use Metronome Click Pattern Level for Grid Line Emphasis, checked while
the snap setting `clickPatternEmphasis` is on (p. 320, [snap.md](snap.md)). The ruler's time formats follow the
reference's (p. 69). The ruler's format is the snap settings' `format`, which the project keeps, so a project opens with
it ([snap.md](snap.md)); when the project setup's time format changes, the engine makes it the snap format and the ruler
follows, and the menu picks one of the ruler's own meanwhile. A format picked with Ctrl (Cmd on macOS) held is the
primary time format too (`project.setTimeFormat`), for the transport's primary display and the markers window as well
(p. 69). Timecode runs at the project's frame rate and fps (User) at `transport.userFramesPerSecond`, seconds and
timecode count from its start time and bars from its bar offset ([project-setup.md](project-setup.md)). The editors'
rulers and info lines, the markers window and ruler tracks show user frames at the same setting. Its mode "bars and
beats linear" (p. 70), which keeps bars evenly spaced across tempo changes, comes with the tempo track (#155).

## Locators in the ruler

The locator range (#2879, #2902, reference manual pp. 313-315) shows in the ruler's upper half, with a handle at each
locator, and behind the events. It follows `transport.changed`, whoever set the locators or cycle mode. The themes
color it by the state classes `.cycle` (cycle mode is on) and `.reversed` (the right locator is before the left one:
cycle mode skips the range) of `.locator-range`, `.locator-area` and `.locator-handle`. With both locators at one
position only the handles show.

| Mouse, in the ruler's upper half | Does |
|---|---|
| Drag, outside the range | a new range, from the earlier to the later end, whichever way it is dragged |
| Drag a handle | moves that locator, also past the other one |
| Drag inside the range, under a hand pointer | moves the range; its earlier end snaps and its length stays |
| Click inside the range | cycle mode on or off |
| Ctrl/Cmd-click, Alt/Opt-click | the left, the right locator there; with both keys both locators |

Positions snap as the event display's other drags do ([snap.md](snap.md)). Each gesture sends `transport.set`, which is
no undo step. A press becomes a drag after 3 dp, so that a click with a shaky hand still switches cycle mode. A drag
ends where the button goes up, also outside the window: the locators stay where it brought them. The lower half locates and zooms as before, and has the unlocked punch points' handles
([transport-bar.md](transport-bar.md)).

## Zoom and scrolling

| Action | Command (`actions()`) | Keys | Mouse |
|---|---|---|---|
| Zoom in, zoom out by 2, around the project cursor, or onto it when it's out of view | `zoom.in`, `zoom.out` | H, G | Ctrl (Cmd) and the wheel, around the mouse, 1.25 per line; drag down or up in the ruler's lower half, around where the drag started, 2 per 40 dp |
| Track heights by 1.25 | `zoom.inVertically`, `zoom.outVertically` | Shift+H, Shift+G | Ctrl and Shift and the wheel |
| The whole project: from its start to the end of the project setup's length, or of its last event if that is later | `zoom.full` | Shift+F | |
| Zoom to Selection: the selection range, or else the selected events, across and down | `zoom.toSelection` | Alt+S | |
| Zoom to Selection (Horiz.): only across | `zoom.toSelectionHorizontally` | | |
| Undo and redo zoom | `zoom.undo`, `zoom.redo` | | |
| Auto-scroll on or off | `view.autoScroll` | F | |
| Scroll | `scrollTo`, `scrollVertically` | | the wheel down, a wheel or trackpad turned across, or Shift and the wheel, across (a tenth of the view per line). macOS turns Shift and the wheel into a wheel across |

- Every zoom, and every drag that zooms, is one step in the zoom history; scrolling isn't. `zoomTo(from, to)` shows a
  stretch, such as a cycle marker's. Zoom stops at 10 µs and 60 s per dp, track heights at a quarter and eight times
  each track's height (40 dp, `g_trackHeight`, until the track list sets another, [track-list.md](track-list.md)).
  The tracks inside folded folders have no lane.
- **Commands.** `actions()` maps command ids to the display's functions. `AppUi` adds them as key commands
  ([key-commands.md](key-commands.md)) and binds the reference's keys (manual p. 1573) in the project window's focus
  zone, `project`, which the window has when it opens and wherever it is clicked. `KeyCommands::run` runs one as its
  key would; MCP clients press the keys with `ui_key`.
- **Zoom presets** are the user setting `ui.zoomPresets`, for every project: each a name and the seconds the view shows.
  `addZoomPreset`, `applyZoomPreset` (keeps the left edge), `removeZoomPreset` and `renameZoomPreset` change it one
  preset at a time with `zoom.savePreset`, `zoom.renamePreset` and `zoom.removePreset`; `zoom.applyPresets` applies a
  dialog's removals and renames together, all or nothing, so a swap or a chain works. The engine changes the setting
  from the settings file (`Engine::modifySetting`), so presets another GNUbase process added meanwhile stay. Changes
  from MCP or Lua apply at once.
- **Zoom presets menu** (`#zoom-presets-menu`, the toolbar's `#zoom-presets` button; reference pp. 103–104): the
  presets, which apply as above; Zoom Full; the cycle markers of the active marker track (`marker.list`, asked for again
  on every `history.changed`), each zooming to its range; Add..., which names the view's zoom in a dialog
  (`resources/ui/zoom-preset.rml`) and adds it; and Organize..., a dialog (`zoom-presets.rml`) with a row per preset,
  whose name can be edited and which a Delete button marks deleted. OK sends `zoom.applyPresets` with the removals and
  renames as shown; on a refusal it shows why in `#edit-refused` and reads the presets again. Cancel and Escape drop the
  changes. The dialogs load from the folder of the display's document.
- **Zoom to Selection** (#2907, p. 102) leaves a fiftieth of the view free at each side. Down, it shows the lanes from
  the first to the last one of the range's tracks or the selected events, as far as track heights zoom: one track alone
  doesn't fill a high window. A range of no length gives way to selected events. Without a selected event or a range with a length both commands are disabled, and Undo
  and Redo Zoom are without a step to go to (`EventDisplay::canRun`).
- **Edit > Zoom** (pp. 102-103) has Zoom In, Zoom Out, Zoom Full, the two above, Zoom In and Out Vertically, and Undo
  and Redo Zoom. Zoom In Tracks, Zoom Out Tracks and Zoom Selected Tracks aren't there yet, nor is the track height
  presets menu.

## Overview line, cursors and auto-scroll

- **Overview line.** Every event of the project in one row, from the start to the project's length (and further when
  the view is), with a rectangle for the view. Dragging the rectangle scrolls, dragging its edges zooms (one step in
  the history), a click outside it centres the view there.
- **Project cursor.** A line across the ruler and the lanes at the transport's position. A click in the lower half of
  the ruler moves it there (`transport.locate`). Before the view's start or after its end it isn't drawn: like the
  events, it is clipped to the timeline (`clip: always`, since RmlUi doesn't clip absolutely positioned children
  otherwise), never drawn over the track list or the zones beside the display.
- **Cross-hair cursor.** Two lines through the mouse while it is over the lanes; the lanes (`.event-area`) clip them.
- **Auto-scroll** (`setAutoScroll`, `setAutoScrollMode`) keeps the cursor in view while playing: *page* turns the
  view a page when the cursor leaves it, *stationary* keeps the cursor in the middle. With
  `setSuspendAutoScrollWhenEditing`, a click in the lanes while playing suspends it until playback stops or
  auto-scroll is switched on again.
- **Auto-scroll button and menu.** The toolbar's toggle button `#auto-scroll` switches it, and shows it: `.checked`
  while it's on, `.suspended` while editing suspends it (the themes draw it in the warning color, as the reference
  changes the button's color, p. 317). A click on a suspended button resumes auto-scroll rather than switching it
  off. The arrow beside it opens `#auto-scroll-menu`: Page Scroll and Stationary Cursor, the mode checked, and Suspend
  Auto-Scroll when Editing, checked while it's on.
- **Remembered.** The state, the mode and Suspend Auto-Scroll when Editing are the user setting `ui.autoScroll`
  (`ui::AutoScroll`, `src/ui/autoscroll.h`), so they are the same after GNUbase starts again. The key and drum editors
  have a setting of their own, `ui.editorAutoScroll` ([key-editor.md](key-editor.md)); in one of them F switches theirs.

## Checks

- `tests/timeformat_tests.cpp`: positions in every format read as the engine converts them, also at drop-frame and
  user frame rates; bars and beats on the ruler where tempo and signature changes put them, at every level of zoom;
  seconds, timecode and samples in round steps; labels never closer than asked, across a tempo ramp.
- `tests/eventdisplay_tests.cpp` (fake window system, real engine): events and the cursor where the engine has them,
  following changes and undo from another client; zoom around the cursor, its history, zoom full and zoom to a stretch;
  vertical zoom; scrolling and zooming with the wheel and modifiers; the ruler's click and drag; the overview line's
  drag, click and edge; auto-scroll in both modes, suspended and off, while the dummy device plays; zoom presets through
  the user settings; the cross-hair cursor; the time format; the command ids; the names of events and parts and MIDI
  parts' notes and controllers in seconds, as each event display preference and the lanes' heights say, the waveforms'
  brightness and smallest height, an audio event's own name with and without its clip's, drum symbols on a track with a
  drum map in the map's order, the Scores part data mode, also with the drum map's score settings, and the project and part root keys and the time signature
  reaching notation; names and notes following a drag, muted ones in the theme's muted layer, pattern events' pattern
  notes, names and contents on a track's lanes while shown, the name at the start of each piece of an audio event partly
  behind another, and a preference changed before the display's settings.get answers (#1313, #1830); a take being
  recorded with its growing waveform and its replacement by the project's events.
- `tests/locators_ui_tests.cpp`: every mouse gesture on the locators with snap on and off, a click switching cycle
  mode, also after moving less than 3 dp, a drag released outside the window, the lower half of the ruler, the range and handles following `transport.set`, zoom, scrolling and a tempo
  change, golden images of the range with cycle mode off and on and with the locators reversed
  (`tests/golden/ui/locators.png`, `locators-cycle.png`, `locators-reversed.png`); Zoom to Selection with events and a
  range, by key and from Edit > Zoom, as one step in the zoom history, and disabled without a selection.
- `tests/settings_tests.cpp`: `zoom.savePreset`, `zoom.renamePreset` and `zoom.removePreset` change one preset of
  `ui.zoomPresets` at a time and keep what another GNUbase process saved; `zoom.applyPresets` applies removals and
  renames together, including a swap, a chain and a refusal that changes nothing.
- `tests/canvas_tests.cpp`: `<event-names>` at their events' top left, cut to fit, also cutting multi-byte UTF-8 between
  characters, hidden when truncated and only near the view; `<part-contents>` over the part's pitch range, clipped to
  the part, with controllers as bars; a drum part's notes as diamonds, inside its box and part at a monitor scale of 2
  too; a scores part's noteheads, stems, staff and ledger lines, and with a drum map its noteheads, voices, techniques
  and display notes; brightness, controller brightness and body opacity;
  the default theme's Highlight Borders outline of selected events; `event-inset` on `<fade-lines>`' lines, handles
  and volume controls (#1830, #1332).
- `tests/preferences_tests.cpp`, `tests/lua/settings.lua`: the preferences' defaults and limits, on their pages.
- `tests/uiapp_tests.cpp` shows the project window in the app's own window through SDL_GPU: the cursor's box 150 dp from
  the lanes as MCP's `ui_dom` reports it, a golden image (`tests/golden/ui/event-display.png`), drum symbols on tracks
  with the GM map (`event-drum-symbols.png`), parts' notes as notation in Scores mode (`event-scores.png`), a drum beat's
  as percussion notation (`event-drum-scores.png`), and zooming
  with Ctrl and the wheel through the UI tools. It drives the
  menus with clicks, keys and text as MCP's UI tools do: the time format menu from its arrow and a right click in the
  ruler, every format, the checked one; zoom presets added through the dialog (and cancelled with Escape), listed and
  applied, Zoom Full, a cycle marker from the engine listed and zoomed to, presets renamed and deleted in the organize
  dialog with OK and dropped with Cancel, a swap applied together and a refused rename showing its reason; the
  auto-scroll button on and off, the modes and suspending from its menu, checked, and the button suspended by a click in
  the lanes while the dummy device plays, and resumed by a click on it. The keys zoom, vertically too, zoom full and
  switch auto-scroll when the window opens and after a click into it, and zoom undo runs as a command. At 1024 by 600,
  with the cursor scrolled left of the view's start or located right of its end, and with the vertical cross-hair cursor
  moved outside the lanes, the track list and the right zone look as they did with both inside.
