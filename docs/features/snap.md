# Snap and grid

Where editing in the project window puts positions (#87, reference manual pp. 105-109): snap types, grid types, snap
points, shuffle and snap to zero crossing, and the nudge grid of its own that the nudge commands use (#2206, pp. 62,
258, 267). The engine's part is `src/engine/document/snap.h` with the `snap.*` commands and
`src/engine/document/nudge.h` with the `nudge.*` ones, plus `event.setSnapPoint`, `event.shuffle` and the
`zeroCrossing` flag of `event.split` and `event.resize` in `eventedits.cpp`; the event display's is in
`src/ui/eventediting.cpp` and `eventdisplaymenus.cpp`. The sample editor draws the grid and snaps its range, region edges and snap point to it
([sample-editor.md](sample-editor.md)).

## Settings

The project keeps its snap settings (`Project::snap`): on or off, the snap type, the time format the grid follows, a
grid type for each time format, snap to zero crossing and grid line emphasis from the click pattern. Like the quantize
settings they are not undo steps; they are saved in the DAWproject extension entry, and `project.get` has them as
`snap`. Snap starts off, with the grid on bars. `snap.get` reads them, `snap.set` changes what it is given and emits
`snap.changed`. A set that gives them the settings the project has changes nothing: no event, and the project's revision
stays (#1258).

The grid types depend on the time format (#413, pp. 105, 107-109): `format` is the project window's ruler format
(`barsBeats`, `seconds`, `timecode`, `samples`, `userFrames`), `grids` keeps the grid type chosen for each, by default
`bar`, `100ms`, `frame`, `100samples` and `frame`, and `grid` is the one in use, the format's. Switching the format
switches the grid to that format's, so the grid always matches the grid type menu that is shown, and switching back
finds the one chosen there before. `snap.set` with a grid type that isn't the format's refuses it when it is given a
format too; without one (as before #413) it switches to the grid type's format, the frames to `timecode` unless
`userFrames` is in use. Settings saved before #413 have only `grid`, and load with its format; older builds read
`grid`, the grid in use. A project from a newer build with a snap type, time format or grid type this build doesn't
know loads with what it knows; those are left out. Its `grids` entries with a time format or a grid type this build
doesn't know are kept, though (`SnapSettings::newerGrids`, #565): `snap.get` doesn't show them, but saving writes them
back for the newer build, until another grid type is chosen here for that format. Loading reads a format's grid
type from `grids`, and `grid` only when `grids` has none it can use (settings from before #413). Damaged values
(`on` that isn't true or false, a number for a name) are left out, not the rest of the project's extension entry. The
grid follows the project window's ruler, which the project keeps. Two things set `format`: the ruler's time format menu
(`snap.set`), and a new time format in the project setup (`project.set {timeFormat}`, #78, p. 69), which the engine
makes the snap format in the same command, and again on undo and redo of it, emitting `snap.changed`; the ruler follows.
So the project setup's time format sets the ruler, the ruler can choose its own afterwards (pp. 69, 317), and the grid
types are always the ruler's format's (pp. 105, 109); snapping is the same with and without a UI, and a
`snap.set {format}` right after it stays. The transport's primary time display shows the project setup's time format
(p. 317), so the ruler and the primary time display can differ; picking a format in the ruler's menu with Ctrl
(Cmd on macOS) held sets both (`project.setTimeFormat`, p. 69).

The frame grids have the project's frame rate (project setup, `project.set {frameRate}`, #78), with its pull-down;
`userFrames` has the user's, the user setting `transport.userFramesPerSecond` (30 fps by default, 1 to 1000, reference
manual pp. 69-70, 1616), in the event display, the editors, info lines, markers window, transport's time displays and
`snap.position` alike. The seconds and frame grids count from the project's start time (`project.set {startTime}`), as
the ruler's seconds and timecode marks do (`SnapGrid::startTime`, #537): with a start time that isn't a whole frame, the
frame lines stay on the ruler's frames, and the first line is the first one after the project start. The sample grids
count from the project start, as the samples ruler does.

## Nudge grid

The nudge buttons and the nudge key commands move and resize events by a step of the nudge grid, which is a snap grid of
its own (#2206, reference manual pp. 62, 258, 267); the mouse keeps the snap grid, so a project can snap to bars with
the mouse while the nudges move to a time position (pp. 258-259). The project keeps the nudge grid beside its snap
settings (`Project::nudge`, `src/engine/document/nudge.h`): like them it isn't an undo step, it is saved in the
DAWproject extension entry, and `project.get` has it as `nudge`. `nudge.get` reads it, `nudge.set` changes what it is
given and emits `nudge.changed`. A set that gives it the settings the project has changes nothing: no event, and the
project's revision stays (#1258). It starts linked to the snap grid.

`linkToGrid`, on by default, makes the nudge grid the snap grid's: its time format and, with it, its step. With
`linkToPrimaryTimeFormat`, the nudge grid follows the primary time format, the project setup's (`project.set
{timeFormat}`, p. 317), at the step width that format keeps. At most one of the two links is on, and turning one on
turns the other off; deactivating the one in use leaves the nudge grid a time format and a value of its own, which is
what the two off mean. `format` is that time format (`barsBeats`, `seconds`, `timecode`, `samples` or `userFrames`),
and `grids` keeps the step of each, by default `bar`, `100ms`, `frame`, `100samples` and `frame`, the snap grid's own
defaults; naming a `format` chooses which of its own without touching the links, and a `grid` sets the step of the
format named beside it, or of its own. The step is that format's grid type, so the frames of a user frames format are
the timecode's, as in the snap grid. `adaptToZoom` isn't a nudge grid, since the view chooses it (p. 107): `nudge.set`
refuses it, and settings loaded with one keep the step they have. `nudgeFormat` and `nudgeGrid` resolve the format and
the step in use from the settings, the snap settings and the primary time format, and the event display takes
`engine::gridStep` at them, at the selection's start.

| Snap type | A position goes to | Reference |
|---|---|---|
| `grid` | the nearest grid line | p. 105 |
| `gridRelative` | grid steps from where it was, keeping its distance to the grid: from 3.4.1 a bar on is 4.4.1; from a musical line's own sample, whose tick can lie less than a sample off the line, the other line's tick (#2005); without where it was (new events), like `grid` | p. 106 |
| `events` | the start or end of another event, an audio event's snap point or a marker, when near | p. 106 |
| `shuffle` | nowhere: moved events trade places with their neighbours (`event.shuffle`) | p. 106 |
| `cursor` | the project cursor, when near | p. 106 |
| `gridCursor`, `eventsCursor`, `eventsGridCursor` | the nearest of what is near; otherwise the grid line, if the type has the grid | p. 106 |

| Grid type | Lines | Reference |
|---|---|---|
| `bar`, `beat` | bars, and beats of the signature's denominator, from the signature map, in ticks | p. 107 |
| `quantize` | the project's quantize grid (`quantize.set`), with tuplets and swing | p. 107 |
| `adaptToZoom` | a note value the view chooses, from each bar's start; none, or one as long as the bar, is bars | p. 107 |
| `1ms`, `10ms`, `100ms`, `1000ms` | seconds | p. 107 |
| `subframe` (an 80th), `quarterFrame`, `halfFrame`, `frame`, `twoFrames`, `second` | frames | pp. 107-108 |
| `1sample`, `10samples`, `100samples`, `44100samples` | samples | p. 108 |

- **One function snaps.** `engine::snap` takes the settings, the grid (`SnapGrid`: tempo and signature maps, sample
  rate, quantize settings, the zoom's note value and the frame rate) and the target (the position, where it was, the
  magnets, the cursor and how near they attract). The musical grids answer in ticks, so a part snapped to a bar starts
  exactly on it across tempo changes; the others in samples. `snap.position` runs it on the project, with every other
  event's edges and snap points as magnets, and the event display runs it on what it shows while the mouse drags, so
  that the preview and the result agree. Both take events and parts only from the tracks the project window shows:
  events on tracks hidden by `trackVisibility.set`, and on tracks inside folded folders (`trackLayout.set`), don't
  attract in either. `EventDisplay::snapped` takes more magnets: the arranger track's lane adds the other arranger
  events' edges, so that arranger events snap to each other with `events` (p. 404, [arranger.md](arranger.md)).
- **Markers attract from every marker track** (#415, p. 106: markers are events on the marker tracks, and other
  tracks' events attract too), the active one's or not: a marker's position, and a cycle marker's end too. Both
  `snap.position` and the event display take them from the project, the display from the same `project.get` answer as
  its events: `project.get` gives each marker its `positionSamples` and `endSamples` (`marker.list` does too), so
  neither converts them and a script or MCP client snapping a position gets what a drag does. Which marker track is
  active doesn't matter to snapping, nor whether the event display draws marker lines for it (`ui.markerLines`).
- **Snap points** (p. 105) are points in an audio event's clip (`AudioEvent::snapPoint`, clip frames), so they stay with
  the audio when the event is resized or split; a snap point outside the event counts as none. `event.setSnapPoint`
  sets them at a position, by default the project cursor (Snap Point to Cursor). Moving an audio event snaps its snap
  point instead of its start, and snap points attract with `events`.
- **Shuffle** (`event.shuffle`, p. 106): adjoining events on one track go where the position puts them among the events
  that adjoin them, after each one whose middle the position is past; the others close up and make room, so the row
  keeps its start and has no gaps. Locked events end the row. Each event goes after the one before at its length where
  it goes: audio events keep their length in samples, so on a musical track their length in ticks is worked out at their
  new start, and the row has no gaps or overlaps across tempo changes (#414). The middle the position is compared with
  is measured at that length where the event goes, not at the length at its old position. A row keeps its start, and it
  keeps its end when its events all keep their length in the same unit: audio events alone (samples) or parts alone
  (ticks). A row of both can end somewhere else after a shuffle across a tempo change, and can then overlap a locked
  event behind it; that overlap is the row's new layout, not an error (#873).
- **Snap to zero crossing** (p. 105): `event.split` and normal sizing in `event.resize` with `zeroCrossing` move an
  audio event's cut to the nearest frame within 50 ms where the sum of its channels changes sign, the one of the two
  nearer to zero. A split only looks inside the event, and only at events the position cuts. The file is read on the
  command thread; a file that can't be read leaves the position as it is. `snap.zeroCrossings` moves positions on
  tracks the same way, inside the audio event that plays there on the first of the tracks where one plays: the event
  display's selection range edges (p. 285, [tools.md](tools.md)). The event that plays is within its audio part,
  which isn't muted, and where events overlap (takes on lanes, the stack of #99) the one in front; of two at the same
  place in the stack (pieces of a split from projects before #1189) the one with the higher id, as in playback. A
  muted event plays nothing; as in playback, it hides nothing with `editing.treatMutedAudioLikeDeleted` on (the
  default), and with it off keeps its place in the stack, where nothing plays on its track ([comping.md](comping.md)). A
  position moves only to where that event plays (`zeroCrossingBetween`): strictly inside it and its part, and not under
  an event in front of it, so that a range's edge never lands on audio that doesn't play there (#1086); a frame of a
  file at another sample rate that rounds back onto such a bound goes a sample inside it (#1179).
- **What is heard** (#1179). The crossing is always one of the file of the event that plays in front. In a warped or
  stretched event it is found in the file and mapped through the warp: the stretched audio is near zero there but
  needn't cross it exactly, as finding it there would mean running the stretcher on the command thread. Where a
  crossfade joins two events, the one in front plays from its start on and the search follows it, although the one
  behind still fades out under it: the edge goes to a crossing of the event in front, not of the sum, which the fades
  keep quiet anyway.

## The event display

- **Toolbar** (`resources/ui/project.rml`): the snap toggle `#snap`, the snap type menu `#snap-type-menu` behind
  `#snap-type`, the grid type menu `#grid-type-menu` behind `#grid-type` (its section shows where the toolbar has
  room for it, [docking.md](docking.md)), and the toggle `#snap-zero-crossing`. The
  buttons show the settings (`.checked`, and the chosen type's name); the grid type menu has the grid types of the
  ruler's time format (bars and beats, seconds, timecode and fps (User), samples), filled in by the display from the
  engine's table (`engine::gridTypes`), the chosen one checked. Every change goes to the engine with `snap.set`; the
  display follows `snap.changed` and `project.get`. A grid type picked from the menu goes with the format the menu
  shows, so it is that format's even when the engine has switched to another one meanwhile.
- **The nudge grid's menu** (`#nudge-settings-menu`, opened by `#nudge-settings`): Link to Grid and Link to Primary
  Time Format, which the display checks, a separator, the time formats, and after a last separator the steps of the
  format the nudge grid follows, which the display fills from `engine::gridTypes` as the grid type menu has the
  ruler's, adapt to zoom left out. A format picks it as the nudge grid's own, which deactivates both links (p. 258);
  a step goes to the engine with the format it belongs to. Every change goes with `nudge.set`, and the display
  follows `nudge.changed` and `project.get`, which has the settings as `nudge`. The points beside the Nudge Settings
  (`#nudge-show-buttons`) show the section's buttons (`#nudge-commands`, [parts-and-events.md](parts-and-events.md)).
- **Ruler format.** Choosing the ruler's time format sends it to the engine as the snap settings' `format`, and the
  display snaps with that format's grid at once; the ruler shows the format of the project's snap settings, so a
  project opens with the ruler format it was saved with. Until the engine has answered a `snap.set` with a format
  (from the ruler or the grid type menu), settings it sent before, in a `snap.changed` or a `project.get` answer,
  keep the display's format, so the ruler, the grid type menu and the snap grid never switch back for a moment.
- **Gestures.** Dragging events snaps the pressed event's snap point or start, and the selection keeps its distance to
  it; the preview shows the snapped place. Resizing snaps the pressed event's edge, Alt and a click splits at the
  snapped position. Events, markers and the cursor attract from 8 dp; the selection doesn't. Moves of events that are
  all on musical tracks go to the engine in ticks when a musical grid line placed them. With shuffle, a drag on one
  lane runs `event.shuffle`. Splits and resizes carry `zeroCrossing` when it is on.
- **Adapt to zoom** chooses the finest note value from a half note down to a 64th that is at least 12 dp wide at the
  tempo at the view's left edge; zoomed out further, bars.
- **Nudging** (`edit.nudge*`) moves and resizes by a step of the nudge grid at the selection's start, snap on or off
  (p. 258): the snap grid's step, the primary time format's, or its own ([Nudge grid](#nudge-grid)).
- **Commands:** `edit.snap` switches snap on or off (J, the reference's key), `edit.snapPointToCursor` sets the snap
  point of the selected audio events that the cursor is in.

- **Grid lines** (#412, p. 109): `event-lanes.grid-lines`, the first child of the event area so behind everything,
  draws a line at each line of the grid in use, snap on or off: bars and beats where the tempo and signature maps put
  them, the quantize grid, adapt to zoom's note value, and the linear grids. `EventDisplay::showGrid` steps from line
  to line with `engine::nearestGridLine` and `engine::gridStep`, over the view and a view's width each side, in blocks
  of the view's width so that scrolling builds them again once a block. Where two lines would be less than 4 dp apart,
  as with the sample grids zoomed out, it draws none. The themes color them; the reference's Grid Overlay Intensity
  comes with the preferences.
- **Grid line emphasis** (p. 320): with the snap setting `clickPatternEmphasis` (the ruler context menus' Use Metronome
  Click Pattern Level for Grid Line Emphasis, in the project window, the key editor and the drum editor,
  [event-display.md](event-display.md), [key-editor.md](key-editor.md)), the lines that fall on a metronome click move
  to the accent canvas of its level, `.event-lanes.grid-accents.accent-1` to `accent-4` in the project window and
  `.editor-grid .grid-accents.accent-1` to `accent-4` in the key and drum editors' note display and controller lanes,
  right over the plain ones, by the click's accent: the signature event's own pattern, else the project's pattern for
  the signature, else the default one (`engine::metronome::clicksIn`, [metronome.md](metronome.md)). Lines between
  clicks and on muted clicks stay plain, and lines that aren't drawn aren't emphasized either: a 6-click pattern in 4/4
  shows on a triplet quantize grid. The themes make the stronger accents brighter. The event display and the editors
  read the patterns from `project.get` and follow `metronome.changed`; the editors follow `snap.changed` too.
- **Snap point lines** (p. 105): `event-lanes.snap-points`, over the waveforms, a line at each audio event's snap point
  on its lane while the snap point is inside the event. A drag doesn't move it with the event yet.

The tools snap too: selection ranges, drawn parts and the split tool ([tools.md](tools.md)).

The key and drum editors draw a grid of their own ([key-editor.md](key-editor.md)). Not yet: the list and audio part
editors' grids.

## Checks

- `tests/nudge_tests.cpp`: the nudge grid's settings at their defaults, Link to Grid; Link to Primary Time Format taking
  Link to Grid's place and back, the link in use deactivated leaving it its own, and the one that isn't in use staying
  as it is; its own format, the step of each format and a format with its step in one command, a command that fails
  changing nothing; a set given the settings it has changing nothing, leaving the revision, the history and the events
  alone; the format and the step the settings resolve to with each of the three sources; the settings saved with the
  project, loaded again and not undone, and the ones a file may hold that this build can't nudge by, left out.
- `tests/snap_tests.cpp`: bar and beat lines across tempo and signature changes, the quantize grid with triplets across
  a tempo change, adapt to zoom, every linear grid and the user's frame rate, grid steps; every snap type and their
  combinations, magnets and the cursor only within range, grid relative in bars across a tempo change, in beats and on a
  linear grid, and from a bar's own sample at a tempo whose bars lie between samples; `snap.get` and `snap.set` saved
  with the project and not undone, and a set given the settings it has changing nothing, leaving the revision, the
  history and the events alone; `snap.position` with event edges, markers (also of a marker track that isn't active),
  snap points, the cursor, the zoom's note value, the frame rate and grid relative; a grid type per time format,
  switching formats, grid types of another format refused or choosing their format, and settings from before #413; each
  format's grid types (`gridTypes`) exactly those `hasGrid` accepts; a newer build's grids entries kept, written back
  when saved and replaced by another grid type chosen here, not by `snap.set` with what `snap.get` returned, and a
  `grid` read when the format's entry is unusable; damaged entries left out; the frame grids at the project's frame
  rate, with pull-down, and user frames at the user frame rate setting; a new project time format switching the snap
  format, also on undo and redo, and a format set after it staying; snap points set and refused; shuffling forwards,
  backwards, to the end and to the front, its errors and a locked neighbour, audio events on a musical track across a
  tempo change, the middle decision at the length where an event goes, and a row of an audio part and audio events whose
  end moves across a tempo change, overlapping a locked event; splitting and resizing at zero crossings of a real file,
  not when sizing moves the contents or the file is missing; a split near an event's start still splits it, and one just
  outside an event leaves it alone; `snap.zeroCrossings` inside an event, outside it and on tracks without audio, and
  following the event in front, not a muted one, nor one outside its part or in a muted part; with
  `editing.treatMutedAudioLikeDeleted` off, a muted event in front keeps the event behind it from moving a position,
  which goes to the next track's event, and bounds where that event plays; a position moving only to where that event
  plays, not past its part's end, under an event in front of it, nor between two such events; of the two overlapping
  pieces of a split event the one playback plays in front, in the overlap and just before it; a position kept strictly
  inside a part whose start a file at another sample rate rounds a crossing onto.
- `tests/eventediting_tests.cpp` (fake window system, real engine): with snap on, a drag, a resize and an Alt click land
  on bars, shuffle swaps two parts, events, a position marker and the cursor attract, a position marker and a cycle
  marker's end on a linear marker track that isn't active attract a drag where `snap.position` puts it, a musical
  marker after a tempo change attracts a drag where `snap.position` puts it, an event on a track in a folded folder
  attracts neither a drag nor `snap.position`, a snap point set at the cursor snaps to a bar, grid relative moves a
  beat, nudges move a beat and a bar, and with snap off a drag doesn't snap; with the ruler in seconds a drag snaps to
  100 ms, back in bars and beats to a bar, and the ruler follows the format of `snap.set`; fps (User) at the user frame
  rate setting; a new ruler format kept at every step while a `snap.changed` or a `project.get` answer from before it
  comes in, and after several switches in a row; grid lines for bars, beats across a tempo change, 100 ms and none for
  single samples zoomed out, behind the events, and a snap point line that goes when a resize puts the snap point
  outside the event.
- `tests/uiapp_tests.cpp`: the toolbar's snap and zero crossing buttons and J, the snap type menu checked and shown on
  its button, the grid type menu with the grid types of each ruler format, and back in a format the grid type chosen
  there shown and checked; the menu's items the engine's `gridTypes` for every format, and a grid type picked while
  the engine switches to another format going to the format shown; the project window's golden image shows the
  toolbar; the golden images `event-grid-beats` and `event-grid-seconds` show the beat and 100 ms grid lines behind
  an audio event and its snap point line.
- `tests/dawproject_tests.cpp`: an extension entry with the snap settings as #87 saved them loads with the grid
  type's format; a newer build's grid types saved again; damaged snap settings loading with the rest of the entry.
