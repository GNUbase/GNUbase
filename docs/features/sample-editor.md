# Sample editor

The sample editor (#140, reference manual pp. 613-635): one audio event's clip in a window of its own, with the
toolbar's tools, the info line, the overview, the waveform display with the event's edges, the selection range and the
snap point, the inspector's Range and Process sections, and the regions list.

## In the engine

`src/engine/document/sampleeditor.cpp` keeps the editor's view on the command thread, like the MIDI editors' views
([midi-editors.md](midi-editors.md)): view state, so no undo steps, the project isn't modified, nothing is saved, and a
new or loaded project closes it.

| Command | What it does | Reference |
|---|---|---|
| `sampleEditor.get` | The view: `open`, `event` with its `clip`, `track` and `media` (0 while none, or while the event is gone: an undo brings it back), the clip's `length`, the event's `offset` and `eventLength`, `clipStart` and `ratio` (clip frame f plays at project sample `clipStart + f * ratio`), and the selection range `selectionStart` and `selectionEnd` in clip frames | |
| `sampleEditor.open` | Opens it with an audio event; another event drops the selection | p. 613 |
| `sampleEditor.set` | The selection range: `select` `all`, `none`, `event` or `loop` (between the locators, within the clip), or `selectionStart` and `selectionEnd`; `zeroCrossing` moves both ends to the nearest zero crossing within 50 ms | pp. 618, 635 |
| `sampleEditor.close` | Closes it | |

Each emits `sampleEditor.changed` with the view. Positions in the editor are clip frames, as the reference counts them
from the clip's start (p. 626).

**Regions** (pp. 624-626) are in the project: a clip's `regions`, each with an id, a name and its start and end in
clip frames, by start. They are saved in `gnubase.json`; DAWproject has no place for them, and loading leaves out
regions that aren't sections of the clip's media file. Each command is one undo step and emits `clip.changed`.

| Command | What it does | Reference |
|---|---|---|
| `clip.addRegion` | A region from `start` to `end`, named `name` or Region and a number no other region of the clip has | pp. 620, 624-625 |
| `clip.setRegion` | Renames it or moves its start or end | p. 625 |
| `clip.removeRegion` | Removes it | p. 626 |

Snap to zero crossing reads the file on the command thread with `zeroCrossingFrame` (`snap.h`), which `event.split` and
`event.resize` use too ([snap.md](snap.md)). The snap point is the event's (`event.setSnapPoint`, snap.md).

## Process commands

`sampleEditor.process` implements the Basic Commands on an audio event's clip range (reference manual pp. 619-620). It
takes `event`, `start` and `end` in clip frames and `operation`: `cut`, `copy`, `paste`, `delete`, `insertSilence` or
`draw`. Cut and Delete close the gap; Paste replaces the range with the copied samples; Insert Silence inserts the
range's length at its start without replacing any audio. Copy and Cut replace an engine audio clipboard, independent of
the system text clipboard and of undo. Paste converts the clipboard to the destination sample rate with the engine
resampler, then mixes its default speaker arrangement with the engine channel conversion gains. Mono duplicates at unity
into stereo; stereo folds to mono at -3.01 dB per channel. Uncommon channel counts map matching indices and leave extra
channels silent. The inserted length is rounded at the destination rate. Conversion streams on the job thread and leaves
the clipboard unchanged.

Every edit but Copy adds a process to the clip's offline processing stack
([offline-processing.md](offline-processing.md)): `cut` or `delete` removes its section, `insertSilence` inserts
silence, `paste` replaces its section with the clipboard's audio and `draw` replaces samples of one channel. The stack
renders from the clip's source file, so the original audio comes back bit for bit when the processes go. File reads and
writes run as cancellable jobs, streaming blocks to new float WAV files in the project's media folder (the recording
folder before saving). The result is `job`; its result contains `clip`, `media` and `length` for an edit, or `copied`
for Copy. Paste keeps the clipboard's audio in a new media file of the project, which is in the pool's files and in
saves, backups and archives. Original files stay intact, the clip's source stays in the pool, and saved projects and
backups leave out a rendering that the stack replaced ([project-files.md](project-files.md), #2831). Failed, cancelled
and stale jobs discard their files and leave the clipboard alone. An edit fails if the project's revision changed during
the job; selection changes and saving do not invalidate it. These asynchronous commands cannot be used in
`history.transaction`.

`sharedCopies` must be chosen when another event, sampler track or drum pad uses the clip. Without another user,
omitting it edits the clip in place and keeps the clip and region ids. The user setting On Processing Shared Clips
(`editing.onProcessingSharedClips`, reference manual pp. 1597-1598) answers the shared-copy question in advance:
createNewVersion gives the event a new version of the clip and processExistingClip edits the existing clip for all its
users, as `newVersion` and `all` do. `newVersion` makes an independent clip for this event; `all` edits the existing
clip and adjusts its other events, including inactive track versions. Locked events and locked audio parts refuse
edits. Each edit is one undo step, restoring the earlier stack, media and events. Clip
regions, hitpoints, event offsets, lengths, fades, volume points and snap points follow the changed range; empty regions
and events disappear. Warped clips and edited definition grids are supported by version 3. Musical mode, tempo and
surviving beat numbers stay. Grid anchors (`gridStart` and edited beats) are frames of what the warp plays, not of the
audio: in front of the edit they stay, behind it they move by the clip's change in length, and those inside replaced
audio are removed, the grid start collapsing to the splice within the new clip end; beat edits that collide with it
disappear. Warp markers in front of the edit stay; a marker goes at the splice, at the target where the edit's start is
heard (`clipWarpMap` in `warp.h`), when the stretch changes there. Markers behind move by the clip's change in length in
position and target, so every section from the next marker on keeps its stretch, and only the audio between the splice
and that marker takes up the difference; if that would leave the real-time range, that marker is dropped and the next
one, or the clip's end, is used, and if even the end would leave it the last section takes the difference. What plays
in front of an edit keeps its place. Paste plays the pasted audio between markers at the splice, spanning the replaced
audio's heard length plus the change in clip length, so every section outside the splice keeps its stretch; when that
span would leave the clip's real-time range, it is clamped to the range limit and the last section takes the difference.
Insert Silence adds a marker at its start, at the target where it plays now, and one at its end as many frames later in
both, so the silence plays its own length and everything behind it moves by exactly that; every section keeps its
stretch and an anchor at the insertion moves with the audio to its right. Warp anchors and beats inside the replaced
audio are removed, Paste also drops anchors whose target is inside the replaced audio's heard span, and warp anchors at
clip endpoints disappear. Event fades map their played-time boundaries back to source frames, through the edit, and into
the new warp, within the new fade room. Clip fades remain in source frames. Copy keeps the definition and warp intact
and copies the source samples. Draw preserves timing. The internal completion commands `sampleEditor.applyProcess` and
`sampleEditor.finishProcess` accept only engine-posted work; clients use `sampleEditor.process`.

Edits work on a clip that already has processes: the new process goes after the ones there, and the warp, grid, event
and fade rules below apply to the range in the clip as it plays now. A section inside inserted silence stays in that
silence, and one across its edge takes both the silence and the source audio there. An edit that takes all the clip's
audio away removes its events; the offline processing commands refuse a stack that leaves no audio. A clip with an
extension refuses the edits until `extension.remove`.

The Process section's Basic Commands menu and the sample editor's Cut, Copy, Paste, Delete and Insert Silence key
commands send these operations for the selected range. Without a selection they are disabled. The keys are Mod+X, Mod+C,
Mod+V, Delete or Backspace, and Mod+Shift+E; the project window keeps its own commands. Engine refusals and job errors
appear in the Process section. Process controls stay disabled while a command or its job is pending. These UI key
commands use `sampleEditor.cut`, `sampleEditor.copy`, `sampleEditor.paste`, `sampleEditor.delete` and
`sampleEditor.insertSilence`, so their assignments are separate from the project window's edit commands.

When the engine requires a shared-copy choice, a modal question offers New Version, Continue (all copies), and Cancel.
Copy never asks. The question keeps the event and range that requested it, and closes without editing if the project or
editor selection changes. Escape cancels too. The engine checks all users, including inactive versions and sampler
instruments, before asking for the choice.

The Draw tool uses `draw`, with a zero-based `channel` and `samples`: one value from -1 to 1 for each frame in the
range, at most 65536. It replaces only that channel, preserving clip timing, regions, fades and the other channels. It
uses the same shared-copy choice, cancellable job and undo as the other edits. Warped clips and edited definition grids
are supported: Draw preserves the definition and warp without moving frames.

## In the UI

`ui::SampleEditor` (`src/ui/sampleeditor.h`) fills the sample editor window (`resources/ui/sample-editor.rml`), which
`app::AppUi` opens and closes as the view does, whichever client opens it; closing the window closes the view. The
window opens with a double click on an audio event in the project window (outside a crossfade, which opens the
crossfade editor), and with Open/Close Editor (Mod+E, Return) when audio events but no MIDI parts are selected: the
first of them. Without either selected, Open/Close Editor closes it. A window that is open already comes to the front,
restored if it is minimized, when the user opens an event in it, also with a double click in the audio part editor
(`AppUi::openSampleEditor`, #2962).

```
.sample-editor[tool=range|draw|zoom|play|scrub]   .empty without an event; .no-info, .no-overview, .no-regions
  .toolbar.sample-editor-toolbar
    #se-auto-scroll               Auto-Scroll (this window's); .checked while on
    #se-audition                  Audition; .checked while the clip is auditioned
    #se-audition-loop             Audition Loop; .checked while on
    #se-audition-volume           Audition Volume, a slider in dB
    button.se-tool[se-tool]       the tools; .checked for the current one
    #se-zero-crossing             Snap to Zero Crossing (the project's snap setting); .checked while on
    #se-snap, #se-show-grid       Snap On/Off (the project's snap setting) and Show/Hide Grid (this window's);
                                  .checked while on
    #se-grid-type                 Grid Type: the button shows the project's grid type; menu#se-grid-type-menu has a
                                  menuitem[grid-type] for each grid type of the snap settings' time format (the project
                                  window's ruler, `snap.format`; [checked] for the one in use)
    #toolbar-quantize             the quantize functions (p. 367) on the event it edits: ui::QuantizePanel's toolbar
                                  section, as in the project window ([audio-quantize.md](audio-quantize.md))
    button.se-layout[layout]      Set up Window Layout: info, overview, regions; .checked while shown
  .info-line.se-info              [field=format|length|selectionStart|selectionEnd|selectionLength|zoom]
  .se-overview                    waveform.se-overview-wave of the whole clip, .se-overview-event,
                                  .se-overview-selection, .se-overview-snap, .se-overview-view (what the display shows)
                                  and .se-overview-cursor
  .se-body
    .se-inspector                 Range: button.se-select[select], #se-set-locators, #se-locate, #se-loop;
                                  Process: #se-basic-commands, #se-processes, #se-process-message, #se-range-region
    .se-main
      .se-canvas                  .se-timeline with #se-level-menu and ruler.se-ruler; .se-wave-area with .se-level
        .se-display               .se-grid with a .se-half-axis.se-grid-line per grid line, waveform.se-wave,
                                  .se-outside (.se-before, .se-after the event), .se-region-shown,
                                  .se-selection (.off without one), .se-snap-point, .se-cursor
      .se-regions                 #se-add-region, #se-remove-region, #se-select-region, #se-play-region and
                                  .se-region-list with a .se-region[region] per region (.selected): .se-region-name,
                                  -start and -end [field], and input.se-region-field while one is typed in
#se-toolbox                       menu.toolbox with a menuitem[se-tool] per tool, as icons with their titles
                                  (Scrub as text), [checked] for the current one; in the document, outside the editor
```

The display's time axis is the clip's frames: `start` and `scale` (frames per dp) on the waveform, as for every canvas
element ([canvas.md](canvas.md)). It first shows the whole clip, as Zoom Full does with clip-based zoom (p. 623).
Waveforms come from `media.peaks` ([peaks.md](peaks.md)), one question for each of the two in flight. At less than 256
frames per pixel they show the samples in each column, including when zoomed in past one pixel per sample.

| Tool | Gesture | Reference |
|---|---|---|
| Range Selection | A drag selects a range, on the grid with Snap On and at zero crossings with Snap to Zero Crossing; Shift and a click moves its nearer end; a click deselects | p. 635 |
| Draw | At coarse zoom, edits the event volume curve; at one sample per pixel or closer, draws replacement samples in the pressed channel, interpolating between pointer positions | pp. 399-400 (volume curves), 634-635 (samples) |
| Zoom | A click zooms in around the frame clicked, with Alt out, at most to the whole clip | p. 630 |
| Play | Auditions the clip with its fades from the frame pressed until the release, also outside the event and past its end (`audition.start` with the `clip`, [audition.md](audition.md)) | p. 630 |
| Scrub | A drag scrubs the clip (`audition.scrub` with the `clip`) and moves the project cursor to where the frame plays | p. 634 |

- **Toolbox** (p. 65). A right click in the waveform display opens `#se-toolbox`, the toolbar's tools at the mouse, by
  the user setting `ui.toolboxOnRightClick` as in the event display ([tools.md](tools.md)): with it on, a right click
  without a modifier key; off, a right click with one. A click on a tool chooses it. The other right click opens nothing
  yet, as the sample editor has no context menu: the display's `contextmenu` or `modifiercontextmenu` is empty. A right
  click doesn't change the selection range.

At coarse zoom, Draw (reference manual, pp. 399-400) adds a volume point with a click and moves a point pressed within 6
dp. Ctrl/Cmd and a drag draw several points, replacing the curve between the stroke's ends. Positions stay inside the
event in clip frames; release sends one `audioEvent.setVolumeCurve` edit. A `fade-lines.se-volume-curve` overlay shows
the event's volume and curve, including its bends and point handles, from silence at the bottom to +6 dB at the top. It
follows horizontal zoom and scroll, independently of waveform magnification. Undo/redo and edits from other clients
update the line. The fine-zoom sample drawing keeps its processing job and selection behavior.

While drawing, `curve.se-draw-stroke` overlays the collected samples in the pressed channel's waveform lane, following
horizontal scroll and zoom and vertical waveform zoom. It draws only between the stroke's endpoints, with a handle for
a single sample. The overlay remains while the shared-copy choice or processing job is pending and disappears when the
edit is refused, cancelled or finished, or the editor switches to another event. Its color and line width belong to the
themes.

- **Project cursor**: a line in the display and the overview, at the clip frame that the event's mapping puts at the
  project's cursor, and not shown where that lies outside the clip. While the project plays it follows
  `Engine::playbackPosition`, else `transport.changed`.
- **Auto-Scroll** (pp. 316, 629), off at first and not saved: while the project plays, a cursor that leaves the
  display goes on at its left edge (Page Scroll). Scrolling so isn't a step of the zoom history.
- **Audition** (p. 629) plays the clip with its fades in the selection range, or without one in the event, once, or
  with Audition Loop until it is switched off (`audition.start` with `loop`, [audition.md](audition.md)), without the
  transport. The button is on while the engine auditions the clip, whoever started it (`audition.changed`), and then
  ends it; a loop another client starts switches Audition Loop on. Audition Volume (`level`, -40 to 0 dB) and
  Audition Loop apply from the next audition on, the volume also to the Play tool, Play Region and slices. The
  audition ends when the editor closes or shows another clip. What the engine refuses, such as a loop of less than
  0.01 seconds, shows in the Process section.
- **Snap point** (pp. 626-628): a line at the event's snap point, at its start without one of its own; a drag with any
  tool sets it within the event (`event.setSnapPoint`).
- **Info line** (p. 614): the clip's sample rate and channels, its length, the selection range and the zoom in samples
  per pixel. Positions are sample frames from the clip's start.
- **Overview** (p. 615): a click or drag shows that part of the clip in the display.
- **Range section** (pp. 618-619): Select All, Select None, Select in Loop and Select Event; Set Locators to Selection
  Range, Locate Selection and Loop Selection, of the selection range or else of the event. Locate Selection goes to
  its start, and from there to its end; Loop Selection sets the locators to it, turns cycle on and plays from its
  start.
- **Process section** (pp. 619-620): Basic Commands (Cut, Copy, Paste, Delete, Insert Silence), Event or Range as
  Region. Processes applies the audio processes to the captured range, or the event without one, and has Remove
  Processing, Make Processing Permanent and the offline processing window
  ([offline-processing.md](offline-processing.md)). Detect Silence, Spectrum Analyzer and Statistics open separate
  windows on the captured range, or the event without one ([audio-functions.md](audio-functions.md)).
- **Layout and axes** (pp. 621-622): the ruler stays above the waveform and follows its horizontal zoom and scroll,
  using the project's time format, tempo, sample rate and the event's clip-to-project mapping; fps (User) uses
  `transport.userFramesPerSecond` and follows changes to it. The level scale beside each channel shows percentages or
  dB, chosen from its Level menu, and follows vertical waveform zoom. Its labels use the design system's `text-small`
  class, whose font size belongs to the theme. The regions list occupies the zone to the right of the waveform. Show
  Half Level Axis in the Level menu toggles guides halfway between each channel's center and its top and bottom. The
  bottom sliders scroll and zoom horizontally; the vertical slider zooms in when dragged down. The controls follow the
  zoom menu and overview.
- **Zoom menu** (p. 623): Zoom In/Out, Full, Selection, Selection (Horiz.), Event, vertical zoom and waveform vertical
  zoom, Undo/Redo Zoom. Zoom In and Out center the display on the project cursor, mapped to clip frames and clamped to
  the clip. Full and Selection show the whole clip, as clip-based zoom does without pitch analysis; Selection (Horiz.)
  fits the range and Event fits the event. Vertical zoom magnifies the waveform up to 64 times, independently of the
  overview. Zoom history belongs to the current editor event and adds no project undo steps.
- **Mouse wheel** (p. 101), over the display or the ruler: it scrolls by a tenth of what shows per line, down to the
  right, with or without Shift, and with Ctrl (Cmd) zooms by 1.25 per line around the frame under the mouse, as in
  the audio part editor ([audio-part-editor.md](audio-part-editor.md)). Scrolling isn't a step of the zoom history.
- **Zoom keys** (pp. 101, 623): in the sample editor's window (the focus zone `sampleEditor`) `zoom.in` and `zoom.out`
  (H, G), `zoom.full` (Shift+F), `zoom.undo` and `zoom.redo` do what the Zoom menu's items do, and leave the project
  window's zoom alone.
- **Hitpoints section** (pp. 636-647): detecting, filtering and editing hitpoints and making slices and more of them,
  in [hitpoints.md](hitpoints.md).
- **Warp section** (pp. 648-656): Musical Mode, the audio tempo, Auto Adjust, Free Warp and Reset, and Flatten
  in the Process section, in [warp.md](warp.md).
- **Pitch section** (pp. 659-689): Bypass Changes, Edit Pitch, the notes of monophonic audio as segments to move,
  straighten, tilt, rotate, warp, and give formant shifts and volumes or mute, their resets, Extract MIDI with its
  dialog, and the Scale Assistant with the editor scale shared with the key editor, its suggestions, the chord track as
  a scale, scale note guides, Quantize Pitches and Snap Pitch Editing, in [pitch-editing.md](pitch-editing.md).
- **Regions list** (pp. 624-626): Add Region makes one of the selection range or else of the event, Remove Region
  removes the one selected in the list, Select Region selects its section and zooms to it, Play Region auditions it
  (`audition.start` up to its end). A click on a region selects it in the list and shows it in the display, scrolled to
  it at the same zoom; the display marks it. The rows are built again only when other regions are listed or their order
  changes, so a double click stays one when its first press takes what was typed in another row. A double click on its
  name, start or end types a new one in a field: Enter or leaving the field takes it (`clip.setRegion`), Escape doesn't,
  and what isn't a whole number or a section of the clip changes nothing, nor does the number shown written another way.
  When the regions change meanwhile, such as by an undo, what was typed goes. The selected region has start and end
  handles in the waveform; dragging either sends one `clip.setRegion` edit on release, bounded by the clip and the other
  edge. A click without dragging leaves it unchanged.

Dragging a row out of the sample editor into an audio lane of the project window creates an event of that region
(reference manual p. 626), using the same clip and its region's start and length. The drop follows the destination's
snap setting, lane and time base. Captured coordinates are mapped between the windows' desktop bounds and client pixel
sizes (`Shell::windowPoint`, including different display scales); where the window system doesn't know where its
windows are on the desktop, as on native Wayland, its own drag-and-drop carries the region
([cross-window-drags.md](cross-window-drags.md)). One undo removes the new event; the original event and region stay
intact. Escape, a removed region, a release inside the editor, or a drop outside audio
lanes creates nothing.

`resources/styles/sampleeditor.rcss` lays it out; the themes color it (`tools/skin/generate.py`).

## Grid and snapping

The toolbar has Snap On/Off, Show/Hide Grid and a Grid Type menu (reference manual pp. 630-631). Snap On/Off and the grid
type are the project's snap settings (`snap.get`, `snap.set`, [snap.md](snap.md)), like the project window's toolbar; the
menu lists the grid types of the snap settings' time format (`snap.format`, the project window's ruler) and its button
shows the one in use. That can differ from the project setup's time format (`timeFormat`), which this editor's own
ruler shows. Show/Hide Grid is this window's own, on at first, and isn't saved.

The grid is a vertical line at every grid line of the grid type that lies in the clip, drawn behind the waveform at the
event's clip-to-project mapping (`clipStart + frame * ratio`, `sampleEditor.get`), so a clip at another sample rate than
the project's has the lines of the project's time. They are found as the project window's grid lines are, with
`engine::nearestGridLine` and `engine::gridStep`: the musical grids from the signature map, Use Quantize from the
project's quantize settings, Adapt to Zoom from the display's zoom, and none where the lines would be closer than 4 dp.
The lines take the color of the half level axes (`.se-half-axis`), which the themes give.

With Snap On, `engine::snap` puts these positions on the grid lines: the edges of a range selection (a drag, and Shift
and a click moving its nearer end), a region's edges dragged by their handles, and the snap point dragged. The other
events, the markers and the cursor don't attract here, and Grid Relative has no earlier position to keep a distance
from, so every snap type with a grid snaps to the nearest line. Snap to Zero Crossing still follows: the range's edges
are moved from the grid line to the nearest zero crossing. Typed region positions, hitpoints and warp markers are
exact. With Snap On, a press on the snap point without a drag leaves it where it is, and a click that doesn't drag a
region's handle changes nothing. With Snap Off the positions go where the mouse is.

## Not yet

The editor in the lower zone and its inspector in the left zone; Keep Editor Contents and following the project window's
selection; several events at once (Clip Editing Mode, Clip Display Mode, Activate Clip for Editing); Solo Editor,
the Auto-Scroll settings (Stationary Cursor, Suspend Auto-Scroll When Editing), the independent track loop, the
toolbar's context menu and the waveform display's context menu;
positions in the project's time format on the info line, and typing them; the clip's snap point when opened from the
pool. Hooks for other tickets: plug-ins as offline processes (#141) and making a sampler track of the range; what warping doesn't
have yet is in [warp.md](warp.md).

## Checks

`tests/sampleeditor_ui_tests.cpp` checks that a selection zoom below one sample per pixel shows the sample variation
within its visible range instead of repeating cached block peaks.

- `tests/sampleeditor_ui_tests.cpp`: region drags between native windows create bounded events on linear and musical
  tracks at the drop position, including beat-grid snapping and take lane 1, preserving the clip and region with
  undo/redo. MIDI lanes, releases outside the project lanes, Escape, a region removed during the drag, and a release
  while the window system neither knows window positions nor carries the drag create no events. A region also drops
  where the window system carries the drag (native Wayland).
- `tests/shell_tests.cpp`: window points map through desktop bounds between windows at different display scales while
  the window system reports known window positions, and not when it doesn't.

- `tests/sampleeditor_ui_tests.cpp`: coarse Draw adds and drags volume points, Ctrl draws several in one undo step,
  points stay inside the event, the overlay reflects the curve, undo/redo restore it and the audio file stays intact. An
  external curve replacement cancels a pending stroke; clicking a handle without moving it adds no undo step.

- `tests/sampleeditor_tests.cpp`: Process Cut, Copy, Paste, Delete and Insert Silence with definition edits and warp
  markers, musical mode on and off, surviving beat numbers, moved source and target anchors, insertion boundaries,
  anchors and definition grids in front of an edit staying where they play, a regular definition grid and the timing in
  front of musical edits staying put, definition beats staying on their audio behind a Delete, audio in front of a
  Delete staying where it plays, the last section of a Delete staying within the real-time range, Insert Silence's
  markers at the splice and the stretch every section keeps, long Paste and Paste clamped to the real-time range, Paste
  keeping the tempo when its section matches the audio, targets and grids moving by where the edit is heard, and empty
  clips; musical timing and event fades through an edited grid, source-frame clip fades, warped crossfades bounded by
  played fade room, zero fades across project/clip sample rates (musical and unwarped events), Draw preserving warped
  clips and edited grids, exact replacement samples and undo/redo.
- `tests/sampleeditor_tests.cpp`: Draw replacing one stereo channel with exact samples, unchanged clip regions and event
  timing, source preservation, undo/redo and invalid channel or sample count; Paste resampling and mono/stereo
  conversion in both directions, inserted lengths, unchanged surrounding audio and undo/redo.
- `tests/sampleeditor_ui_tests.cpp`: Draw refusing coarse zoom, drawing and selecting corrected samples with undo; half
  level guides toggled through the Level menu and both zoom sliders and horizontal scroll following the waveform;
  cancelling a held Draw job preserving the selection; a stroke visible during a held drag in the second stereo
  channel at vertical zoom, its frames and values, rendered pixels, and retention until a job succeeds, fails or is
  cancelled.

- `tests/uiapp_tests.cpp`: project and sample-editor Delete/Backspace assignments stay separate;
  `tests/theme_tests.cpp`: all shared style sheets leave new font sizes to the themes.

- `tests/sampleeditor_ui_tests.cpp`: each Basic Commands operation from its menu and keys, the clip's resulting length
  and undo/redo; Copy without undo, unshared edits preserving the clip, the shared-copy question's New Version and
  Continue choices, Cancel, Escape, closing the editor and project or selection changes while it is open, and the On
  Processing Shared Clips preference answering the question; ruler
  alignment and zoom mapping, percentage and dB levels, region start/end drags and undo, Zoom menu fits and zoom
  undo/redo, Zoom In and Out centering on the cursor with a different file sample rate and cursors outside both clip
  edges, vertical zoom changing the waveform's pixels and restoring them.

- `tests/sampleeditor_tests.cpp`: Process samples and lengths for Cut, Delete, Paste and Insert Silence, Copy and
  clipboard replacement, shared-copy choices, regions and fades following edits, stereo samples, undo/redo, errors,
  cancellation, stale jobs and file cleanup; an unshared Cut keeping clip and region ids and the clip count, and sampler
  tracks and drum pads requiring the shared-copy choice.
- `tests/offlineprocessing_tests.cpp`: sample editor Cut, Delete, Insert Silence, Paste and Draw as processes of the
  stack after other processes, bypassed, removed and restored bit for bit, saved and loaded, with the paste media kept
  in the pool.
- `tests/sampleeditor_tests.cpp`: saved projects leaving out the renderings that edits replaced, with a file no clip
  ever used kept, and undo and redo saving the rendering the clip plays again; the first save of a project without a
  file copying none that was replaced (#2831).
- `tests/sampleeditor_tests.cpp`: the view as view state with its event and selection, Select All, None, Event and in
  Loop, a range of its own and its errors, an event that goes and comes back with undo, opening and closing, another
  event dropping the selection, a new project closing it; zero crossings of a sine; regions added, sorted, changed
  and removed with undo, their errors, names that stay unique after a removal, saved with the project, and those of
  a hand-edited file that aren't sections of the clip left out on load.
- `tests/sampleeditor_ui_tests.cpp` drives the app with `ui::Automation`: Open/Close Editor opening the selected event,
  the info line, the event's edges in the display and the overview, both waveforms' columns, closing the window; the
  range tool's drag, Shift and a click, Snap to Zero Crossing, the Select menu, Set Locators to Selection Range and
  Locate Selection to the start and the end, Loop Selection; Event or Range as Region, Add Region, the list, Select
  Region and Remove Region with undo, a click on a region scrolling the display to it, typing a region's name, start
  and end, by Enter and by leaving the field, and Escape, wrong and unchanged values and regions changing meanwhile,
  a double click on another region right after typing; dragging the snap point, the zoom tool in and out, a click in
  the overview, the play and scrub tools auditioning the clip past the event's end, `audition.changed` naming the clip
  and its media file, the cursor following the scrub, Play Region and the window layout's switches; Open/Close
  Editor without a selection closing it.
- `tests/sampleeditor_ui_tests.cpp`: the grid's lines at their clip frames and at another sample rate than the
  project's, Show/Hide Grid, the Grid Type menu and Snap On/Off changing `snap.set`; with Snap On a range, a region's
  handles and the snap point landing on the grid lines, and on zero crossings with Snap to Zero Crossing, and off
  where the mouse is.
- `tests/sampleeditor_ui_tests.cpp`: the project cursor in the display and the overview at another sample rate than the
  project's, stopped and playing, and hidden outside the clip; Auto-Scroll following it past the right edge, up to the
  clip's end, and the view staying without it; Audition playing the event or the selection, once and looped, at its
  volume, its message for a loop that is too short, the buttons following other clients' auditions, another clip in the
  editor and the editor's close ending it, and the project, locators, cycle and cursor unchanged.
- `tests/sampleeditor_ui_tests.cpp`: the wheel scrolling and, with Ctrl, zooming around the frame under the mouse over
  the display and the ruler, within the clip; H, G and Shift+F zooming only the window they are pressed in.
- `tests/sampleeditor_ui_tests.cpp`: the toolbox on a right click in the waveform display, by the setting and modifiers,
  choosing a tool without changing the selection range.
- `tests/sampleeditor_ui_tests.cpp` audits the toolbar, the info line, the inspector's sections, a region's row and the
  process, level, zoom, beats, pitch snap and grid type menus in pseudo mode (docs/features/localization.md).
- `tests/playback_tests.cpp`: auditioning and scrubbing a media file and a clip with its fades
  ([audition.md](audition.md)).
- `tests/eventediting_tests.cpp`: a double click on an audio event opens it in the sample editor.
