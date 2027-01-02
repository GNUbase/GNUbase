# Key editor

The key editor (#127, reference manual pp. 1189-1220): the MIDI editors' content ([midi-editors.md](midi-editors.md))
in the editor window and the lower zone, with the note display, its tools, the transpose palette, the info line, step
and MIDI input, and the inspector's Chord Editing section.

## In the engine

The key editor's state lives in the engine's editor views (`src/engine/document/editors.cpp`), so MCP, Lua and the
UI share it and step and MIDI input work without the UI. Like the rest of a view it is view state: no undo steps, not
saved, and a new project closes the editors.

| View field | What it is | Reference |
|---|---|---|
| `selection` | The selected notes, each `{part, note}`, of the editable parts; removed notes and parts leave it, closing the editor clears it | p. 1199 |
| `range` | The Range Selection tool's selection range, `{start, end}` in project ticks from the project start, or null; closing the editor clears it | pp. 285-289 |
| `stepInput`, `midiInput` | What `editor.input` does with notes played | pp. 1219-1220 |
| `stepPosition` | The step input cursor, project ticks; turning step input on puts it at the active part's start | p. 1220 |
| `moveInsert`, `recordPitch`, `recordVelocity`, `recordReleaseVelocity`, `keepNotes` | The Step/MIDI Input section's switches | p. 1197 |
| `insertVelocity` | The velocity of drawn notes and of input that doesn't record it (0-1, default 100/127) | p. 1195 |
| `lengthQuantize` | The length of new notes: a note value (`1/16`, `1/8T`, `1/4.`) or `link`, the quantize grid's | p. 1196 |
| `acousticFeedback` | Acoustic Feedback: the editor plays a note while it is moved, at the pitch it is dragged to, a note while it is drawn, and a note whose velocity the velocity lane edits, at the velocity a value drag sets or the draw tool paints (controller-lanes.md), until the mouse is released, on the active track's instrument as a key of the keyboard does (off by default) | pp. 1192, 1259 |
| `snap` | Snap: gestures in the note display snap to its grid; the key and drum editor's own, on at first | p. 1141 |
| `indicateTranspositions`, `transpositions` | Indicate Transpositions: the note display shows each note at the pitch it plays, its part's own transpose, the root key's step and the transpose track's added as playback adds them (transpose.md). While it is on, `transpositions` gives each MIDI part the view shows as `{part, steps}`, each step `{position, semitones}` in project ticks from the part's start and where a transpose event changes it, and nothing while it is off. A note drawn gets the pitch that plays at the row under the mouse, a move changes a note's pitch by the rows dragged, and its preview and Acoustic Feedback show the transposition where it lands; the drum editor shows the notes' own pitches | pp. 419, 1260 |
| `showExpression`, `expressionDoubleClick`, `expressionType`, `expressionOneShot`, `expressionHorizontalSnap` | Show Note Expression Data, Double-Click Opens Note Expression Editor, the expression the expression editor edits, its One-Shot Mode and Horizontal Snap, the last two off by default ([note-expression.md](note-expression.md)) | pp. 1303, 1308-1309 |

`editor.set` changes them; `editor.get` and `editor.changed` report them.

| Command | What it does | Reference |
|---|---|---|
| `editor.input` | Notes played, such as a chord from a MIDI keyboard: with step input they go into the active part at the step input cursor as notes of the length quantize's length, and the cursor moves on by a step of the quantize grid; with MIDI input the first selected note takes the played pitch and velocities, and the next note is selected | pp. 1219-1220 |
| `editor.step` | Right and Left Arrow in step input: the step input cursor moves by steps of the quantize grid, not before the project's start (Right inserts a rest); while keys played on the MIDI inputs are held for the editor, their chord gets that many quantize steps longer or shorter instead (down to a step), and the cursor moves on by the steps it got longer too | p. 1220 |
| `editor.played` | MIDI input into the editors' step and MIDI input, which the engine runs with the notes the tracks get from all MIDI inputs and the chord pads while an editor's input is on: the keys pressed until all are up again go into `editor.input` as one chord | pp. 1219-1220 |
| `note.chord` | The chord notes of a part make (query) | p. 1216 |
| `note.voicing` | Fits notes to a chord type, or inverts them or drops notes | pp. 1215-1217 |
| `note.move` | Moves notes into another MIDI part, by `ticks` on the project's timeline and by `semitones` in pitch, keeping their ids and every other field, with the selected controller events (`controllers`) shifted in time: what a drag between in-place editors sends ([in-place-editor.md](in-place-editor.md)) | pp. 1188, 1261 |
| `note.cut` | Cuts notes of MIDI parts to the lane clipboard as `note.copy` copies them, then removes them: one undo step "Cut" however many parts | pp. 1189-1204 |
| `note.paste` | Pastes the notes on the lane clipboard into a MIDI part at `position`, ticks from its start, keeping their spacing and every field as new notes: one undo step "Paste" | pp. 1189-1204 |
| `note.clipboard` | What the lane clipboard holds: `notes` and `controllers` counts (query) | |

- **Step input.** Move Insert Mode first moves the part's notes from the cursor on by a step, or by the longest
  inserted note where that is longer, so that they don't overlap; without Keep Existing Notes the notes that start
  within the step are replaced. The cursor must be within the active part, and inserted notes end at its end at the
  latest. They take the MIDI channel of the part's last note before the cursor that stays, else of its first note
  after it; in an empty part channel 1, as drawn notes. The inserted notes become the selection. One undo step, "Note
  input", as for MIDI input.
- **MIDI input.** The first selected note (by time, then pitch) takes the lowest played note's pitch, velocity and
  release velocity, as far as Record Pitch, Record Note On Velocity and Record Note Off Velocity say; the other notes
  of a chord are added with its position and length. With Keep Existing Notes all played notes are added and the
  selected note stays. Then the next note of its part is selected, for a series of notes.
- **Live MIDI input** (#679). While an open editor has step or MIDI input on, the editors listen to the MIDI inputs
  (`midi.activityListen` with the listener `keyEditor` and `post` `editor.played`), and each run of `midi.activity`
  posts the notes the tracks got to `editor.played` (#2154): those of all MIDI inputs, so that a control surface's
  buttons outside them insert nothing, the on-screen keyboard's, and the chord pads', so that a pad's remote key puts in
  the pad's chord, not its own pitch: its chord as the players voice it, before Snap Playback to Musical Grid and the
  pattern player mode. The audio thread gives them a queue of their own, which an MPE controller's expression doesn't
  crowd out. The keys pressed until all of them are up again are one chord, which then goes into `editor.input` with
  each note's note-on velocity and note-off velocity (a note-on of velocity 0 counts as 64): one undo step per chord, in
  the editor whose step or MIDI input went on last, else the first one that has it on. Waiting for the release gives the
  chord all its keys and their release velocities. When notes were lost, the keys down are forgotten with their chord,
  since their note-offs may have gone, and the next key starts afresh: those down before the notes that came when a
  device started and dropped the input that waited (`cleared`), those still down after them when the queue was full
  (`dropped`). With no editor's input on any more, the editors stop listening, and the next start begins
  afresh, without what was held or played meanwhile.
  `midi.activity` runs only while an audio device runs, at most ten times a second; offline a test runs it.
- **Note clipboard** (#2813). `note.cut`, `note.copy`, `note.paste` and `note.clipboard`
  (`src/engine/midi/noteclipboard.cpp`) share the lane clipboard with `controller.paste`: copying or cutting notes in
  the note display and pasting them on a controller lane makes modulation of them
  ([controller-lanes.md](controller-lanes.md)), and pasting in a note display makes notes. `note.copy` and `note.cut`
  take `{part, notes}` each, by id and default all of the part's; `note.paste` takes `part` and `position`, ticks from
  its start, puts the earliest copied note there, and keeps the others' distance to it and every field but their ids and
  positions, refusing notes past the longest project's end. The clipboard keeps notes with their source parts'
  positions, so notes of several parts keep their places among each other; `note.clipboard` reports how many notes and
  controller events it holds, which MCP and Lua clients use as the menu does.
- **Chords** (`src/engine/midi/chords.h`). The types are the Chord Editing section's: the triads major, minor,
  diminished, augmented, sus2 and sus4, and the 4-note chords major7, minor7, dominant7, halfDiminished7,
  diminished7 and minorMajor7. Recognizing ignores octaves and order, so arpeggiated notes count; of several roots the
  lowest note's wins. Fitting keeps the root of the chord the notes make (or the lowest note's): from the lowest up,
  each note moves to the nearest chord tone no lower note took yet. Inversions move the lowest note up (or the highest
  down) by octaves; Drop 2, Drop 3 and Drop 2 + 4 move the second, third, or second and fourth highest note down an
  octave.

## In the UI

`ui::KeyEditor` (`src/ui/keyeditor.h`) fills the editor of a `ui::MidiEditor`, the editor window's and the lower
zone's. It shows the project and the editor view as `MidiEditor` hands them on and sends `note.*` and `editor.set`;
the edits of several parts go in one `history.transaction`.

```
.key-editor[tool=objectSelection|rangeSelection|draw|line|erase|trim|split|glue|mute|zoom|timeWarp][sizing=normal|timeStretch]
  .toolbar.key-editor-toolbar         its sections (.toolbar-section[section]) of the set keyEditorToolbar,
                                      drumEditorToolbar or inPlaceToolbar, context menu #key-toolbar-setup (below);
                                      its items wrap onto three rows at most; the rest is hidden, the last first
                                      (#2169) (the in-place editor's shows them all)
    button.key-tool[key-tool]         the tools, as icon-only buttons with their titles, as the project window's
                                      toolbar shows them (the drum editor's draw button keeps its Drumstick
                                      label); .checked for the current one; the chosen line tool opens
                                      #key-line-menu with its modes (controller-lanes.md), the chosen object
                                      selection tool #key-select-menu with Normal Sizing and Sizing Applies Time
                                      Stretch (menuitem[sizing])
    button.key-transpose[semitones]   Move Up, Move Down, Move Up More, Move Down More (+1, -1, +12, -12)
    button.key-input[setting]         Step Input, MIDI Input, Move Insert Mode, Record Pitch, Record Note On and
                                      Note Off Velocity, Keep Existing Notes, Auto Select Controllers, Acoustic
                                      Feedback; .checked while on
    button.key-input[setting=snap]    Snap On/Off; .checked while on (not in the in-place editor)
    button.key-input[setting=recordInEditor]
                                      Record in Editor (p. 1191, [midi-recording.md](midi-recording.md)); .checked
                                      while on (not in the in-place editor)
    button.key-retrospective          Insert MIDI Retrospective Recording in Editor (p. 355,
                                      [midi-recording.md](midi-recording.md)) (not in the in-place editor)
    button.key-input[setting=soloEditor], button.key-solo-mode
                                      Solo Editor (p. 1191, [midi-editors.md](midi-editors.md)) and its menu
                                      #key-solo-menu (menuitem[solo-mode=allParts|editingMode]) (not in the in-place
                                      editor); .checked while on
    button.key-input[setting=trackLoop], textdisplay.track-loop-time[loop-field]
                                      Independent Track Loop, Loop Start Time and Loop End Time (p. 1193,
                                      [midi-editors.md](midi-editors.md)), a section hidden until it is added
    #key-length-quantize              Length Quantize, menu #key-length-menu (Quantize Link, 1/1 to 1/64, triplets)
    valuefield#key-insert-velocity    Insert Velocity, 1-127
    button.key-auto-scroll            Auto-Scroll; .checked while on, .suspended while editing suspends it; the arrow
                                      beside it (.key-auto-scroll-settings) opens #key-auto-scroll-menu with
                                      menuitem[auto-scroll=page|stationary|suspend] (not in the in-place editor)
    button.key-link-cursors           Link Project and Lower Zone Editor Cursors; .checked while on, disabled while
                                      the independent track loop is on (lower zone only)
    button.key-input[setting=showExpression|expressionDoubleClick]
                                      Show Note Expression Data and Double-Click Opens Note Expression Editor
                                      (not in the drum editor); .checked while on
    button.key-input[setting=indicateTranspositions]
                                      Indicate Transpositions (not in the drum editor); .checked while on
  .status-line.key-editor-status      the independent track loop's Track Loop Start and Track Loop End
                                      (span.status-field[status=loopStart|loopEnd]) while it is on, below the toolbar
                                      (pp. 1142, 1230); .shown then, not in the in-place editor
  .info-line.key-editor-info          the first selected note: textdisplay[field=start|end|length|pitch|velocity|
                                      releaseVelocity|channel]; .empty without, .multiple with several selected;
                                      its fields are the sections of the set keyEditorInfoLine, drumEditorInfoLine
                                      or inPlaceInfoLine, context menu #key-info-setup
  .editor-parts                       an .editor-part-row[track] per track, its .editor-part[part] at their time
  .key-editor-ruler                   the ruler over the note display (not in the in-place editor): a <ruler> whose
                                      start and end are the quarters shown and format its time format;
                                      .ruler-locators over its upper half with .ruler-locator[edge=left|right] and the
                                      .ruler-locator-range between them, .cycle while cycle mode is on, .reversed
                                      while the right locator is before the left one, .off out of view and .track-loop
                                      while the independent track loop is on, which hides them; .ruler-track-loop, that
                                      loop's bar, .shown while it is on and in sight (midi-editors.md);
                                      button.ruler-format, menu #key-ruler-format-menu with
                                      menuitem[ruler-time-format]; and .part-border-flags with the active part's
                                      .part-border[edge=start|end] (midi-editors.md)
  .key-editor-body                    scrolls vertically
    .key-editor-keys                  the piano keyboard: 128 .key-editor-key[pitch], the 75 white keys first, then
                                      the 53 .black ones over them; C keys named, .selected for selected notes and
                                      .mouse-pitch for the pitch under the mouse in the note display. With
                                      the active track's drum sound names (the view's soundNames, drum-editor.md)
                                      the keys show them as their text and title, and the editor's root has
                                      .named-keys, which makes the keyboard, the parts' margin and the controller
                                      lanes' header 128dp wide
      .key-editor-keys-zoom           the keyboard's left part, where a drag zooms and scrolls (below); the pointer
                                      is the four-point arrow over it
    .key-editor-grid                  128 .key-editor-row (.black); .editor-grid with the canvases .grid-bars,
                                      .grid-beats and .grid-steps; .key-editor-locators, the locator range, .off
                                      out of view with the part borders shown or the loop on; .part-border-lines
                                      (midi-editors.md); .project-cursor (.off out of view);
                                      .key-editor-notes with a .key-note[part][note]
                                      per note (.selected, .inactive outside the part editing mode, .drawing,
                                      .muted, .other-part while Show Part Borders grays it out);
                                      .key-editor-step-cursor (.off while step input is off); .tool-rectangle, the
                                      object selection tool's selection rectangle, .key-editor-range, the range
                                      selection tool's range, and .key-editor-trim-line, the
                                      trim tool's line, .shown while dragged or, the range, while it exists
                                      with Show Note Expression Data a .key-expression-step per point in a .key-note
                                      (steps narrower than a pixel joined; the lines take no mouse events);
      .key-expression-editor          the expression editor (.off while closed): .key-expression-controls with
                                      button.key-expression-type (Parameter Selection, menu #key-expression-menu) and
                                      button.key-input[setting=expressionOneShot|expressionHorizontalSnap], then
                                      .key-expression-area with the selected notes' .key-expression-step (.selected
                                      for selected points), .tool-rectangle for its selection rectangle, which take no
                                      mouse events either (note-expression.md)
  .key-editor-hscroll               the horizontal scrollbar under the note display: scrollbarhorizontal with a
                                      .key-editor-hscroll-track (slidertrack) and a .key-editor-hscroll-thumb
                                      (sliderbar); start and end, the ticks shown; .off while the whole range shows or
                                      in the in-place editor
  .controller-lanes                   the controller lanes (controller-lanes.md)
#key-editor-toolbox                   menu.toolbox with a menuitem[key-tool] per tool, as icons with their titles, [checked] for the current one
.editor-chord-editing                 the inspector's Chord Editing section: .editor-chord-type (the chord's name),
                                      button.editor-chord[chord] and button.editor-voicing[voicing]; in the
                                      project window's left zone's Editor tab for the lower zone's editor, .empty
                                      while the lower zone shows no key editor (pp. 77, 1200; the drum editor's
                                      inspector has no Chord Editing, p. 1232)
```

The note display fits the shown parts' range into its width, or the stretch of it the horizontal zoom shows (the Zoom
tool below); each pitch is a row of the height `keyeditor.rcss` gives it, highest at the top, and it first scrolls to
the middle of the notes, after the first layout that gives the note display its size (`fitLines`, after its window's
update). Code places the notes, parts, cursor and range in percent of the grid. Positions snap to the project's
quantize grid, counted from the start of each bar as quantizing counts it, while the editor's Snap is on, the view's
`snap` (the toolbar's Snap On/Off or J, p. 1141, #2898); with it off, drawing, moving, resizing and splitting are free,
and a note drawn is as long as it was dragged. Ctrl (Cmd) switches Snap over for a gesture (p. 1213). The controller
lanes ([controller-lanes.md](controller-lanes.md)) and the part borders follow the same Snap. Each editor has its own, on at first. An in-place editor has none in its
toolbar (pp. 1259-1260): the project window's Snap ([snap.md](snap.md)), which J switches there too, controls whether it
snaps, still to the quantize grid (p. 1261).

H and G (`zoom.in`, `zoom.out`) zoom the time axis by 2 around the project cursor, or around the middle of what shows
while the cursor isn't in it, Shift+F (`zoom.full`) shows everything, and Ctrl (Cmd) with the wheel zooms around the
mouse, 1.25 per line (pp. 101, 1133, #2898). These, the Zoom tool's clicks and each drag in the ruler's lower half, as
one step, are the steps of the editor's own zoom history (`zoom.undo`, `zoom.redo`); scrolling is none.

The time axis has its furniture in `src/ui/keyeditortimeline.cpp`:

- **Lines** (#2895, pp. 1141, 1203; `ui/editorgrid.h`): vertical lines behind the notes at the bars, the beats and the
  steps of the grid that notes snap to, where the project's tempo and signatures put them, each kind in a color of its
  own from the themes. Lines closer than 6 dp are left out as the zoom goes out: a bar's grid steps, then its beats,
  then all bar lines but every second, fourth and so on, counted from the project's first bar as the ruler labels them,
  so that scrolling moves none to another bar. The controller lanes show the same lines. The in-place editor's lie on
  the project window's timeline. With snap's `clickPatternEmphasis` (the ruler context menu's Use Metronome Click
  Pattern Level for Grid Line Emphasis, p. 320, [snap.md](snap.md)), the lines on a metronome click move to
  `.grid-accents.accent-1` to `accent-4` by the click's accent, from the signature event's own pattern, the signature's
  or the default one; lines between clicks and on muted clicks stay plain, and lines that aren't drawn aren't emphasized
  either. With Use Snap from Drum Map each row shows the accented lines of its own grid. The editor reads the patterns
  from `project.get` and follows `metronome.changed` and `snap.changed`.
- **Ruler** (#2883, pp. 313-315, 1132-1133; `ui/editorruler.h`): over the note display, in the editor's time format
  (`timeFormat`), which its arrow button and a right click in it, also on a locator or a part border, pick; with Ctrl
  (Cmd) the format picked is the project's primary one too, and Use Metronome Click Pattern Level for Grid Line Emphasis
  sets snap's `clickPatternEmphasis`, checked while it is on (p. 320, [snap.md](snap.md)). A click in its lower half
  sets the project cursor and a drag from there down or up zooms in or out around the press. Its upper half shows the
  locator range with a handle for each locator: a drag beside the range defines it, a drag of a handle moves that
  locator, also past the other one, a drag inside the range moves it, and a click inside it switches cycle mode; Ctrl
  (Cmd) and a click sets the left locator, Alt (Opt) and a click the right one, and both keys and a click both. As in
  the project window's ruler, a press there is a drag once it moved 3 dp, and one with both ends at the same position
  defines no range. A drag sends its `transport.set` when it is released. While the project's Snap is on (`snap.set`),
  the cursor and the locators snap to the editor's grid. The locator range also shows across the note display while Show
  Part Borders is off (p. 313), and only while the loop is off: with the view's Independent Track Loop on, the ruler
  shows the loop's bar along its upper edge in a color of its own (`.ruler-track-loop`,
  [midi-editors.md](midi-editors.md)) and hides the project's locators, and the band across the notes goes with them
  (p. 1142): Ctrl (Cmd) and a click in the ruler set the loop's start and Alt (Opt) and a click its end, both in the
  lower half too, and a press in the upper half sets neither the loop nor, its locators hidden, the project's range.
  An editor too low for the ruler, a row of notes and the lanes' footer, such as the lower zone's at a dp ratio of 2 in
  a window 720 pixels high, hides the ruler, so that the footer stays inside it (`KeyEditor::fitRuler`). The ruler judges
  the room below the toolbar and the rows that stay there, the info line's 26 dp and the parts' row of 18 dp per track,
  less the status line's 20 dp where that one shows, so that the two of them never both take the note display's row of
  notes, also after the zone grows again from a size that hid them; parts of several tracks open take that many rows,
  so an editor with room for one track's parts gives the ruler up once more are open.
- **Status line** (#719, pp. 1221, 1230): below the toolbar, `.status-line.key-editor-status` shows the loop's Track
  Loop Start and Track Loop End (`.status-field[status=loopStart|loopEnd]`) while the view's Independent Track Loop is on,
  in the ruler's time format, and hides while it is off (`KeyEditor::showStatusLine`). The in-place editors have none.
  Like the ruler, it gives way to the note display and the lanes' footer in a lower zone too low for both: it hides
  where less than a row of notes and those would be left below the info line and the parts' rows
  (`KeyEditor::fitStatusLine`), which the drum editor's lower zone reaches sooner, its toolbar taking three rows. Its
  20 dp come out of the note display's and the lanes' room, not on top of it. Mouse Time Position and Mouse Value, and
  the Set up Window Layout item that shows and hides the line, follow.
- **Project cursor and Auto-Scroll** (#2880, pp. 316-317, 1192): a line over the note display and the controller lanes
  at the project cursor, or while playing at the playback position. While Auto-Scroll is on, it keeps the cursor in view
  during playback, as far as the shown range goes: Page Scroll turns the page to the cursor when it leaves the shown
  stretch, Stationary Cursor keeps it in the middle. With Suspend Auto-Scroll when Editing, a press in the note display
  or on a controller lane while playing suspends it until playback stops or a click on the button. `F`
  (`view.autoScroll`) switches it in the focused editor. The key, drum and audio part editors share their state, apart
  from the project window's, in the user setting `ui.editorAutoScroll`, so it is the same after GNUbase starts again.
- **Link Project and Lower Zone Editor Cursors** (p. 89): in the lower zone (not the editor window or the in-place
  editor), the key and drum editor's `.key-link-cursors` button and the Edit command `edit.linkProjectCursors`, without
  a default key, link the editor's zoom and visible stretch with the project window's event display. Turning it on shows
  the project window's stretch; a zoom or scroll in either view then moves the other's, as far as the editor's parts go.
  The project window's view stays where the user put it when the editor shows another part, or a part is moved or
  lengthened or gets border room: the editor takes the project window's stretch instead, as far as its parts allow. The
  ruler's time format stays the editor's own. With Independent Track Loop on the button is disabled and the link turns
  off (pp. 89, 1192). It adds no undo step.
- **Show Part Borders** (#2900, p. 1143): the active part's start and end, which a drag moves
  ([midi-editors.md](midi-editors.md)). While they show, the note display has room after the last part, a quarter of the
  parts' range and at least four quarters, and the notes of the other parts are grayed out (`.other-part`), without
  their event color; the selected ones keep the selection's look.

The in-place editor has only the lines: the rest is the project window's.

Once zoomed in, the wheel over the note display scrolls the shown stretch horizontally: Shift with the wheel or a
horizontal wheel scrolls a tenth of the shown stretch per line, and the plain wheel still scrolls the pitches
vertically. A trackpad's swipe sends both directions at once: the larger one counts (`ui/wheel.h`, #2967). The
horizontal scrollbar under the note display shows the stretch as its thumb's width and place, and a drag of its thumb
or a press on its track moves it, clamped to the parts' range; its `start` and `end` attributes are the ticks shown.
The shown stretch is the editor's view state like its zoom, no undo step and not saved, independent per editor; the
in-place editor has no horizontal scrollbar and keeps the project window's timeline (p. 1259). The parts row, notes,
step input cursor, selection range, expression lines and controller lanes stay on the scrolled axis.

The keyboard beside the grid is a piano keyboard (p. 1204), as high as the grid's rows. Each black key is exactly its
pitch's row and narrower than the white keys, drawn over them at the left. The 7 white keys of an octave span the
keyboard's width and share the octave's 12 rows equally, from the bottom of the C's row up, so that the right part of a
white key reaches into the rows of the black keys beside it; the top of the keyboard cuts G8, the highest key. Code
places the keys' tops and heights in percent of the keyboard; `keyeditor.rcss` gives the widths and the themes the look,
white keys light and black keys dark in every theme. A C key's name sits at its right, level with its own row. Over the
keyboard's left part the pointer is the four-point arrow (`.key-editor-keys-zoom`): a drag to the right zooms the
pitches vertically in and to the left out, doubling or halving the rows' height every 100 dp dragged, between a quarter
and four times the height the style sheet gives them, and a drag up or down scrolls the note display by as much as the
mouse went (p. 1261). The pitch row at the top of the view when the drag started stays there. The zoom is the editor's
own state, like its scroll. Only the style sheet gives the rows' height, and the keyboard stretches to the rows; the
zoom scales that height as the style sheet gives it at each press there, so a theme or style change reaches an editor at
zoom 1 at once and a zoomed one at its next press there, and a height that is no length (a percentage or auto) has
nothing to scale. Within 5 dp of zoom 1 a drag snaps to it, since a drag back rarely ends on exactly the dp it started
from. No theme gives the rows a height of its own yet; one that does would need the zoom applied again where the theme
is activated. A press there plays the pitch under it as the rest of the keyboard does, and a drag of a few dp turns the
press into the gesture. Pressing a key plays its pitch on the active part's track until the mouse is released, wherever
that is: `midi.inject` sends a note on (velocity 100) into the track's channel as if from its MIDI input, so its
instrument plays it, and then the note off, also whenever the key editor goes while the key is held: the editor window
closing or being closed, the editor showing the list, pattern or audio part editor instead, the lower zone's Editor
panel going (its tab hidden, the panel opened in a window of its own, or that window closed or docked again), an
in-place editor closing, or the switch to the drum editor, which builds a key editor of its own. A press on a key
selects and deselects no notes. While the mouse is in the note display, the key at the pitch under the mouse is
highlighted (`.mouse-pitch`), in the editor window and lower zone and in the in-place editor's row keyboard; moving over
the note display moves the highlight, the rows scrolling or moving under a resting mouse move it too, and leaving the
note display or the window clears it. Selected notes' keys keep their lit look.

A press in the note display gives the editor the keyboard focus. Its element is the focus zone `keyEditor`, where Up
and Down transpose the selected notes by a semitone, with Shift by an octave, and Delete and Backspace delete them
(p. 1214): the key commands `keyEditor.transposeUp`, `keyEditor.transposeDown`, `keyEditor.transposeOctaveUp`,
`keyEditor.transposeOctaveDown` and `keyEditor.delete` ([key-commands.md](key-commands.md), #679), which the Key
Commands dialog binds to other keys. Mod+C, Mod+X and Mod+V (`keyEditor.copy`, `keyEditor.cut` and `keyEditor.paste`,
pp. 1133, 1156, 1189, #2850) copy, cut and paste the selected notes to and from the lane clipboard, Paste inserting
them at the project cursor in the editable part there, each cut and paste one undo step ("Cut", "Paste"); in the lower
zone and the in-place editors they take the place of the project window's `edit.cut` and `edit.paste`, which would edit
the project window's selected events, and so do the Edit > Cut, Copy and Paste items of the editor window's and of the
project window's menu bars while the note display has the focus. While a controller lane has it, all of these act on that
lane's events ([controller-lanes.md](controller-lanes.md), #2866). Shift+M and Shift+U (`edit.mute` and `edit.unmute`,
pp. 1139, 1243, #2342) mute and unmute the selected notes, the notes of several parts in one undo step, dimmed as with
the mute tool, and so do the Edit > Mute and Edit > Unmute items of those menu bars, which run a menu bar item in the
zone of the element that had the focus ([main-menu.md](main-menu.md)). Edit > Delete of those menu bars does what Delete
does there, never touching the project window's selection, and is disabled with nothing selected in the editor (#3004).
Edit > Select, Duplicate, Repeat, the nudges, the zoom and tool keys and J act on the editor too:
[key-commands.md](key-commands.md) lists what each does here (#2896, #2897, #2898). Duplicate (Mod+D) and Repeat (Mod+K) put copies of the selected notes, with the selected controller events,
behind them as one unit, each with every field of the original but its quantize origin, in one undo step "Duplicate",
and select the copies (`ui::repeatsOf`, `ui::sendCopies` in `src/ui/midievents.h`). Holding Up or Down goes on
transposing on the OS's key repeats, each from the pitches the engine has, however fast they come (#2109). With step
input on, Right and Left (`keyEditor.stepRight`, `keyEditor.stepLeft`) send `editor.step` (p. 1220); with it off they
select the next or previous note in time (p. 1137, #2896), from the last or first selected one, scroll to it and with
Acoustic Feedback play it until the key goes up, and with Shift they add it to the selection. In the lower zone they
come before the project window's keys, so Delete deletes the notes, not the project window's selected events.

| Tool | Gesture | Reference |
|---|---|---|
| Object Selection | A click selects a note, Ctrl (Cmd) or Shift and a click adds or removes it, a click in the empty grid deselects (with step input on, it also moves the step input cursor), and a drag from there draws the selection rectangle, which selects the notes with any part of their box in it, with Shift held at the press adds them to the selection and with Ctrl (Cmd) toggles them within it; a drag on a note moves the selected notes in time and pitch, with Alt (Opt) held at the press it copies them there, with the selected controller events, in one undo step (p. 1141, #2897; also from one in-place editor onto another), the copies shown at the mouse while the notes stay, at a note's ends it resizes them; a double click inserts a note of the length quantize's length, on a note deletes it, or with Double-Click Opens Note Expression Editor opens the expression editor ([note-expression.md](note-expression.md)). With Sizing Applies Time Stretch (#1856) a resize stretches the selected notes as a whole instead: the span from the first selected note's start to the last one's end moves its end (or its start) as far as the pressed note's, and the notes' starts and lengths, their expression points and the selected controller events in the span scale with it, in one undo step (`midi.stretch`), shown while dragging, bent into an accelerando or a ritardando by the Stretch Curve setting (`editing.stretchCurve`, [midi-functions.md](midi-functions.md)); nothing else moves, nothing moves before its part, and each note ends where the stretch puts its end, so notes that touch still do. Only the object selection tool's resizes stretch: the drumstick resizes each note | pp. 266, 1211-1214, 1220, 1308 |
| Draw | A click draws a note of the length quantize's length, a drag to the right a multiple of it; up or down changes its velocity, from Insert Velocity by one per dp past the drag threshold, shown beside it while dragging, with Alt its pitch instead, and with Shift left or right moves it at its length, snapped (as the drumstick, [drum-editor.md](drum-editor.md)) | p. 1212 |
| Line | A drag draws a note of the length quantize's length every length quantize step from the snapped press to the mouse (to the left, from the mouse to the press), at the pitches the chosen line mode's shape has between the press's row and the mouse's: Line a straight line, Parabola a curve, Sine, Triangle and Square from the one to the other and back once every quantize grid (as on the controller lanes, `engine::midi::LineShape`, [controller-lanes.md](controller-lanes.md)); with Ctrl (Cmd) at the press's pitch; Paint a note at the row under the mouse at every step it goes over. The notes show while dragged (`.key-note.drawing`) and go into the pressed part at the release in one `note.add`, at Insert Velocity | p. 1213 |
| Erase | A click deletes the note | p. 1212 |
| Trim | A click cuts off the note's end from the mouse on, with Alt its start up to the mouse; a drag shows a line from the press to the mouse, with Ctrl (Cmd) a vertical one at the press, and at the release cuts each note on a row the line spans where the line passes the row's middle (within one row, at the release), the notes of several parts in one undo step | p. 1215 |
| Split | A click splits the note at the snapped position; on a selected note, every selected note there (`note.split`: the rests keep the notes' values and their expression from the cut on; as with the notes that `event.split` cuts with `splitNotes`, both pieces lose their quantize origin, so `quantize.reset` no longer moves them) | p. 1215 |
| Glue | A click glues the note to the next one of its pitch; the first one's values stay, the next one's expression joins its own (`note.glue`) | p. 1215 |
| Mute | A click mutes the note, or unmutes a muted one; a drag from the empty grid draws a rectangle, as the object selection tool's, and at the release toggles the mute of each note it touches, the notes of several parts in one undo step; it selects nothing. A muted note (the note field `mute`, which `note.add` and `note.set` take) doesn't play and is dimmed (`.key-note.muted`), without its event color. On the Articulations lane, a click mutes a direction or attribute, or unmutes it ([articulation-maps.md](articulation-maps.md), #1684) | pp. 1139, 1193, 1289 |
| Range Selection | A drag in the note display makes the selection range: a band across its whole height from the snapped press to the snapped mouse, which at the release goes to the view's `range` and selects every note intersecting it; a click defines the range's start, of length zero, and selects the notes at it. It selects nothing else, and another tool keeps the range | pp. 285-289, 1137 |
| Zoom | A click zooms the note display in by 2 around it, with Alt (Opt) out. The zoom shows a stretch of the parts' range (the in-place editor's given one) at least a sixteenth note long, from where, and keeps it as the parts change; the notes, parts, cursor, range and lanes are placed in it. Not in the in-place editor, which is the project window's timeline (p. 1259) and zooms only vertically from its keyboard (p. 1261): its time axis is always the given range itself | pp. 101, 1193 |
| Time Warp | A drag makes the musical position the press snapped to play at the time under the release, as `tempo.warp` in Warp Grid mode, one undo step "Time Warp"; a click warps nothing. Needs tempo track mode | pp. 1193, 1465-1466 |

- **Undo steps.** A gesture sends each part's `note.*` command, the commands of several parts in one
  `history.transaction` named as the engine names the lone command's step, so that the step has the same name either
  way (#2014): "Change notes" for a move or resize in the editor, transposing, trimming and the articulations, "Move
  notes" for a move onto another in-place editor, "Remove notes" for Delete, Backspace, the erase tool and the
  drumstick, "Split notes" and "Glue notes".
- **Gestures that leave the editor.** While a press in the note display or on the keyboard's left part goes on, the grid
  or the keyboard's left part is an RmlUi drag element (`.key-editor.in-gesture`): its drag events come wherever the
  mouse is, also outside the window, where the platform captures the mouse while the button is held and nothing is
  hovered, and its dragend comes where the button goes up, with the modifier keys held then. The draw tool's, the line
  tool's and the drumstick's drags, the selection rectangle, the trim tool's line, the expression editor's draw and erase and the drag
  on the keyboard's left part follow the mouse out there and end at the release as in the editor; the drumstick's delete drag deletes up to it. A move or resize
  released outside the editor ends without its effect, except onto another in-place editor's grid
  ([in-place-editor.md](in-place-editor.md)). A gesture whose drag never started, as when the window loses the focus
  before the mouse moved, gets no dragend: it ends without its effect as the mouse leaves the window (the document's
  mouseout; dragged out of the window, the drag events come first), so its notes don't follow the mouse back (#1756).
  One whose release never comes at all ends without its effect at the next press anywhere in the editor's window (the
  document's mousedown in the capture phase), before the press reaches its target. The class goes when the gesture ends,
  as RmlUi doesn't scroll on a touch move during a drag, and the document's computed values follow it both ways, as the
  list editor's do: the grid is a drag element only during a gesture. The display shown again while a move or resize
  goes on, as when the engine's answers to an earlier edit come in, keeps the notes where the mouse took them, also when
  the mouse holds still (#1789), and an in-place editor's range changing during it, as the project window scrolls or
  zooms, takes them to the time now under the mouse, where the release puts them (#1808). A click that selects shows its
  selection at once, and the views that come in before the engine answered it, which can be older, such as the
  editor.changed of the selection before, leave it as it is: a drag right after the click moves the notes it selected
  (#1817), and the controller lanes show that selection too, so that a lane edit acts on the same notes. Once the engine
  has answered them all, the view has the selection shown, unless the last one was refused, as when another client had
  just deleted the note: then the view's selection shows again (#1897).
- **Info line** (pp. 1181, 1199). With a note selected last, the first selected note's start, end and length in the
  editor's ruler time format (`editor.set timeFormat`, pp. 1132, 1199: `project` follows the project's primary time
  format, else one of the five formats), the pitch as a name such as C3 (typing a number works too), velocities 0-127,
  the channel 1-16 and the Articulations, the attributes of the track's articulation map that the note has, names
  separated by commas ([articulation-maps.md](articulation-maps.md)). A value typed moves every selected note by as much
  as the first one's changes; a start before a note's part's start moves them only as far as that. The channel and the
  attributes are set for all. The Lyric field (#1860, [lyrics.md](lyrics.md)) shows the first note's syllable, and
  the notes show theirs in their boxes: the text typed goes over the notes from the first selected one on, a syllable
  each (`lyrics.enter`), and the selection moves to the note after the last. Voice (p. 1342, #3372) is the voice that
  Assign Voices to Notes gave the first note ([chord-track.md](chord-track.md)), None without one; a voice chosen goes
  to all selected notes. With a controller event of a lane selected last, the info line shows that event's Type
  (the lane's name), Start position in the ruler's format, Value in the same units the list editor shows
  (`controllerValueMidi1`, `pitchBendValueMidi1` and `parameterValueMidi1` of ui/controllerlanes.h: MIDI 1.0's 0-127,
  -8192 to 8191, 14 bits, or a program change's program number), Channel 1-16 and Curve Type as a drop-down list of Step
  and Ramp (pp. 1159, 1181); changing it sets the selected controller events that can curve, several at once in one undo
  step, and the field is unavailable for a type that cannot curve. The other fields show only. Which was selected last
  decides which fields show: the line's class is `controllers` then. Fps (User) shows and reads at
  `transport.userFramesPerSecond`, following changes to the setting.
- **Chord Editing** (pp. 1215-1218) is in the editor window's inspector, under Global Tracks, and, for the editor in
  the lower zone, in the project window's left zone's Editor tab (pp. 77, 1200), where it is empty while the lower
  zone shows no key editor (the drum editor's inspector has no Chord Editing, p. 1232): the chord the selected notes
  make ("No Chord" for none), and buttons that send `note.voicing` for each part's selected notes.
- **Toolbox and context menu** (p. 65). A right click in the note display opens `#key-editor-toolbox`, the toolbar's
  tools at the mouse, or the note context menu `#key-note-menu` on the other right click, by the user setting
  `ui.toolboxOnRightClick` as in the event display ([tools.md](tools.md)): with it on, a right click without a modifier
  key opens the toolbox and one with a modifier key the context menu; off, the other way round. A click on a tool
  chooses it and closes the toolbox. A right click doesn't change the selection. The context menu acts on the note
  clicked, when it isn't selected, or else on the selection; a note that isn't editable leaves the note commands
  disabled. It has Tools, the toolbox's tools, then Cut, Copy, Paste, Delete, Mute, Unmute, Quantize, Transpose (Move
  Up, Move Down, Move Up More and Move Down More), Note Expression (Edit Note Expression, Convert to Note Expression;
  not in the drum editor) and Articulations (the track's map's attributes of the first target note, checked when it has
  them). Items that cannot run are disabled: an empty target for the note edits, nothing copied for Paste, no unmuted or
  muted note for Mute or Unmute, a pitch outside 0-127 for a transposition, or no editable part at the project cursor
  for Paste. Paste puts the copied notes at the project cursor, in the editable part there, as new notes keeping their
  spacing and every field. Cut and Delete act on the notes of every part in one undo step ("Cut", "Remove notes"); Copy
  changes nothing in the project; Mute and Unmute are one `note.set` step ("Change notes"); Quantize is `quantize.apply`
  on the target notes ("Quantize"); Transpose is `note.move` ("Change notes"); Edit Note Expression opens the expression
  editor on the clicked note or the selection without selecting it; Convert to Note Expression is
  `noteExpression.convert` on their parts; choosing an attribute toggles it with `note.set` ("Change notes"). Each item
  that has a key command shows its keys in a `.menu-keys` element, as the main menu's command items do: Cut, Copy,
  Paste, Delete, Mute, Unmute, Quantize and the four transpositions. The menu's text comes from the string table
  (`keyEditorMenu.*`, `menu.edit.*`, `menu.midi.*` and `toolbar.*`). The drum editor has the same context menu without
  Note Expression, finding its diamonds by time and row under the mouse when a scrolled one doesn't hit-test as its
  note.
- **Event Colors** (pp. 1133-1134, [colors.md](colors.md)): the toolbar's `#key-event-colors` opens
  `#key-event-colors-menu`, which sets the view's `eventColors`: Velocity (at first), Pitch, Channel, Part, Grid Match,
  Sound Slot, Voice or Scale/Chords, and Setup for the schemes with colors of their own but Part and Sound Slot. The
  drum editor and the in-place editor have it too.
- **Setup panes** (p. 1575, [docking.md](docking.md)): the toolbar's sections are Tool Buttons, Transpose Palette,
  Step Input (with MIDI Input and the recording options), Auto Select Controllers, Acoustic Feedback, Snap, Solo
  Editor, Record in Editor and Insert MIDI Retrospective Recording in Editor (not in the in-place editors), Length
  Quantize,
  Insert Velocity, Event Colors, then Note Expression and Indicate Transpositions in the key editor, and Drum Map,
  Pitch Visibility, Solo Instrument, Names, Show Note Length and Grid Type in the drum editor; the info line's are its
  fields. A right click on the toolbar or the info line opens its setup pane (`#key-toolbar-setup`, `#key-info-setup`,
  with the editor's menu id suffix), which shows, hides and orders them, with presets, Show All and Reset All. The key
  editor, the drum editor and the in-place editors each have sets of their own, so hiding a section in one hides it
  in the editors of that kind in the window, and the window's layout keeps it.
- **Marker lines** (#2727, pp. 422, 425-426, [markers.md](markers.md)): a line at each marker behind the notes of the
  note display and across the controller lanes: `.key-editor-marker-line` in the layer `.key-editor-marker-lines` of
  `.key-editor-grid`, and `.lane-marker-line` in the layer `.lane-marker-lines` of every lane's
  `.controller-lane-area`, after the grid's lines. Which markers follows the user setting `ui.markerLines` as the project window's lines do:
  `active` shows the active marker track's position markers and the start and end of its cycle markers, `all` every
  marker track's, `off` none; marker tracks hidden in the project window's Visibility tab show none (#2752), and
  `trackVisibility.changed` redraws the lines, since hiding is no undo step. The editor reads the markers from the
  project it shows (`ui::readMarkers`, so every history step that changes a marker, a marker track or the active one
  redraws them) and follows `settings.changed` at once, with no reopening; code puts each line in percent of the time
  axis like the notes, so that they follow the horizontal zoom (a line outside the time axis is `.off`), the in-place
  editor's project timeline and the drum editor, which has the same note display. The layers and lines take no pointer
  events, so the notes and the controller lanes get every press as before. The themes color the lines
  (`tools/skin/generate.py`) as the project window's.
- **Clicking a part** in the row of parts activates it, as `MidiEditor` handles clicks on `[part]` (p. 1152); a click
  on a note activates its part too.

## Not yet

The nudge buttons and the nudges of a note's start and end, pitch visibility, the Scale Assistant, the status line's
Mouse Time Position and Mouse Value and the Set up Window Layout that shows and hides it; the zoom sliders; drum map
names in the key editor and articulation names; Add to Chord Track, Match with Chord Track, Create Chord Events and the
chord insert tools; quantizing from the toolbar (#132) and the Length section's functions (#133); editing selection
ranges (moving, resizing and splitting the notes at their edges, pp. 287-288) and the info line's Range Start, Range End
and Range Length (p. 1199).

## Checks

- `tests/editortimeline_ui_tests.cpp`: which lines a stretch has, across a signature change, zoomed out and inside a
bar; the lines at the notes on bars, beats and grid steps in the note display and on the Velocity lane, zoomed,
scrolled, with another grid and signature, and per sound in the drum editor; the key and drum editors' ruler menu item
for grid line emphasis and the lines on metronome clicks taking their click's accent in the note display and the
controller lanes, from the default pattern, a pattern with a muted click, the signature's changes and another client's
setting, and the rows of their own snaps; the drumstick and the draw tool on the lanes in 7/8 with a grid of quarters;
the ruler on the notes' and the lanes' axis, its click, zoom drag, also as one step of the zoom history, bar numbers and
time format menu in both editors; each gesture on the locators, a click that slips by less than a drag, cycle mode, a
reversed range and following the transport; the independent track loop's bar in the key and drum editors' ruler, which
takes the active part's range at first and shows what of the loop lies in the stretch, the loop's start and end set by
Ctrl (Cmd) and Alt (Opt) clicks while the project's locators stay where they were, the locators and the band across the
notes hidden while the loop is on with a press in the ruler's upper half then setting nothing and its lower half still
locating, and both back once it is off, with the loop's start and end in the key and drum editors' status line, in the
ruler's time format and gone once it is off; the project cursor in both editors, after a tempo change, zoomed, scrolled
and during playback, Auto-Scroll off, in both modes, suspended by a press in the note display and on a lane, with
F and after a restart; the part borders dragged and undone, a note drawn in the added stretch, a locked part and track,
the other parts' notes grayed out, a flag at the left edge, and the list editor's; a golden image of all of it.
`tests/inplaceeditor_ui_tests.cpp` has the in-place editor's lines across a tempo change.
- `tests/midieditorkeys_ui_tests.cpp`: the project window's commands in the key, drum, in-place and list editor, in the
  editor window and the lower zone, leaving the project window's events, selection, zoom and tool alone (#2896, #2897,
  #2898): Select All, None, Invert, In Loop, From Start to Cursor and From Cursor to End by key and from both windows'
  Edit menus, Left and Right with and without Shift, also playing the note with Acoustic Feedback until the key goes up,
  Duplicate, Repeat with its dialog and the nudges with their undo steps, a drag with Alt copying notes with the copies
  shown while dragged and a click with Alt copying none, H, G, Shift+F, the zoom history, Ctrl and the wheel, the number
  keys, F9 and F10, H and G in an in-place editor zooming the project window, and J and the Snap button with notes
  drawn, moved and resized freely, J in an in-place editor with a note moved there; copies of a quantized controller
  event and of a step while new controller events are ramps; Delete and Backspace after a click on the list editor's
  toolbar; the Solo Editor button and mode menu of the three editors (#2901).
- `tests/keyeditormarkers_ui_tests.cpp`: the marker lines for the active marker track, every track and none by
  `ui.markerLines`, at the cycle markers' two ends, in the note display and on the Velocity lane; following a moved,
  removed and added marker, undo and the setting; alignment with the notes after the Zoom tool, lines outside the time
  axis `.off`; a click on a note and a drag on a velocity bar on the line's pixel; the drum editor and the in-place
  editor on the project window's timeline, and hiding and showing marker tracks (#2752) in the key editor, the drum
  editor and the in-place editor.
- `tests/midiedit_tests.cpp`: `note.cut` cutting notes to the lane clipboard, its `Cut` undo step and `note.removed` and
  `laneClipboard.changed` events; `note.paste` as new notes at a position keeping their spacing and fields, its `Paste`
  undo step and `note.added` event, `note.copy` leaving no undo step, `note.clipboard` and the refusals of an empty
  clipboard, an unknown part and a negative position.
- `tests/keyeditor_tests.cpp`: the selection as view state of the editable parts, refused for notes that don't exist
  or parts that aren't editable, leaving with removed notes and with closing; the selection range as view state, null
  and refused starts, cleared on closing; step input of notes and chords with
  the length quantize, the quantize grid's step, the insert velocity, a rest by moving the cursor, one undo step,
  replacing and keeping existing notes, Move Insert Mode (also by a note longer than a step) and a cursor outside the
  part, the channel of a note that stays and notes ending at the part's end; MIDI input with and without Record Pitch,
  a chord, Keep Existing Notes and no selection; the undo step's name; notes played on the MIDI inputs
  (`editor.played`) going in as chords once all their keys are up, with their velocities, one undo step each, nothing
  while input is off, a pitch down twice up once both keys are, and lost notes forgetting the keys down, after the notes
  for a full queue and before them for a device start; a dummy MIDI keyboard playing through `midi.activity` into the
  editor whose input went on last, then into the other one, nothing played while both were off or from a port outside
  all MIDI inputs, the on-screen keyboard's notes, a flood of expression crowding out no note, and a chord pad's remote
  key putting in the pad's chord; `editor.step` moving the cursor, not before the project's start, and lengthening and
  shortening a held chord, down to a step; chord recognition, fitting and voicings; `note.chord` and `note.voicing` with
  undo and their errors; Acoustic Feedback off at first and the event colors, set as view state without an undo step;
  Indicate Transpositions off at first, as view state, its steps from transpose events within the part (not before or
  after it) with the root key's step and the part's own transpose, muted transpose events and an Independent part.
- `tests/keyeditor_ui_tests.cpp` drives the app with `ui::Automation`: the keyboard and notes at their time and pitch,
  keys lit for selected notes; the info line showing a controller event of a lane selected last (its Type, Start,
  Value, Channel and Curve Type, in `tests/controllerlanes_ui_tests.cpp`), and the note's fields again when a note is
  selected last; the piano keyboard at 1024x600, at dp ratios of 1.5 and 1: white keys of equal height
  across the keyboard, black keys narrower on their rows, the mouse on the right part of a white key beside a black key
  over the white key, and a golden image of two octaves with a black and a white key lit
  (`tests/golden/ui/key-editor-keyboard.png`); pressing the right part of a white key beside a black key and the black
  key playing their pitches on the track's instrument until the mouse is released, also outside the editor, leaving the
  selected notes as they were, and a held key's pitch ending when the editor switches to the drum editor, closes through
  the engine API or has its window closed, when the lower zone's Editor panel in a window of its own has that window
  closed or is docked again, and when that panel's tab is hidden or it is opened in a window of its own; the object
  selection tool selecting, deselecting, moving, resizing, inserting and deleting, and a view older than a click that
  deselects leaving the notes and the controller lanes deselected, so a drag right after it moves one note, and a press
  whose selection the engine refuses showing the view's selection again; the selection rectangle shown while dragged,
  selecting the notes it touches in place of the selection, with Shift adding them, with Ctrl toggling them, and none
  when it holds none; the draw tool with Quantize Link and an eighth from the Length Quantize menu, and a drag down
  lowering and one up raising its velocity, with Alt changing its pitch and with Shift its time; the line tool drawing a
  note every step along its line, shown while dragged, in one undo step, with Ctrl at one pitch and to the left, in
  Square mode alternating every half grid, and in Paint mode at the pitches the mouse went over; a move released outside the editor ending without its effect, the note not following
  the mouse back and a later click moving nothing, and a draw released there drawing; a move and a draw whose release
  was lost ending as the mouse leaves the window, and a draw whose mouseup never came at the next press; a resize
  released there ending without its effect, its note keeping the length the mouse gives it while the display is shown
  again during it; a move's notes at the time under the mouse as the range changes during it; the erase, trim (and with
  Alt), split and glue tools, the trim tool dragged across a chord showing its line and trimming each note where the line
  crosses its row, and with Alt and Ctrl the notes' starts at one time, in one undo step, and the split tool splitting the selected notes of two parts at one position in one undo
  step; the mute tool muting and unmuting the note clicked and the notes a rectangle touches, dimmed, in one undo
  step; the range selection tool making a range on a drag and selecting the notes intersecting it, the band across
  the whole note display, a click's zero-length range selecting the note at it, and the range and selection kept over
  another tool; the zoom tool zooming in by 2 around the click and with Alt out, clamped at the whole range and at a
  sixteenth note, kept as an edit shows the project again; the wheel scrolling the zoomed note display horizontally
  with Shift and as a horizontal wheel and leaving it with the plain wheel, the horizontal scrollbar's thumb showing
  the stretch and its place and dragging to both ends, the parts row, notes, step input cursor, selection range,
  expression lines and controller lanes aligned with the scrolled axis, a draw at the moved position landing at its
  time, no undo step, the view independent per editor, and a horizontal scroll over the in-place editor keeping the
  project window's timeline; the time warp tool warping the pressed musical position to the release's time on a drag,
  in one undo step, and nothing on a click; Shift+M and Shift+U muting and unmuting the
  selected notes of two parts, dimmed, each in one undo step, and
  the same from the editor window's menu bar and from the project window's Edit > Mute with the lower zone's key
  editor focused, which mutes its notes, not the project window's selected part (#2342); Sizing Applies Time Stretch
  from the object selection tool's menu stretching the selected notes with their
  expression and selected controllers at the end, in one undo step, then with a Stretch Curve as a ritardando, and at the start over two parts, shown while
  dragging, notes that touch still touching, and nothing moving where a note would land before its part's start; each
  gesture's undo step named the same over notes of one part and of two, also the drumstick's delete drag
  (`tests/drumeditor_ui_tests.cpp`); the transpose palette, Up and Down (with Shift), Delete and Backspace, held Up
  and Down transposing once per key repeat (`tests/midifunctions_ui_tests.cpp`), and Transpose Up bound to another
  key, and typing a pitch and a start before the part's on the info line, the info line showing and taking the times
  in the editor's ruler time format (`editor.set timeFormat`, then the project's primary format while it is
  `project`); step input with
  its cursor, a click moving it, Right and Left moving it, and MIDI input selecting the next note; the Chord Editing
  section naming and changing a chord in the editor window's inspector, and in the project window's left zone's Editor
  tab for the lower zone's editor, empty while the lower zone shows no key editor (the drum editor's too, p. 1232) or
  none is open; the toolbox with the setting on and off, with and without a modifier key, choosing tools; drags on the
  keyboard's left part zooming the rows in and out between the limits, from the height a style sheet gives them, also
  after a style change at a zoom and back at 1, the keyboard as high as the rows of any height, nothing zoomed or
  scrolled without a row height to scale and no height left on the rows for a later style, the zoom snapping to 1 near
  it, and scrolling the note display, while a click there zooms nothing, and a click and a drag there leaving a note an
  earlier press selected and the history alone; the lower zone's key editor at its default size giving the note display
  more room than the controller lanes, at dp ratios 1, 1.5 and 2, with the toolbar at three rows at most, and the lanes
  whole in a lower zone of 400 dp; the editor
  window's lane keeping its 64 dp and the note display its 40%, and the in-place editor's lanes keeping their height
  with its toolbar shown; the Event Colors menu's Part, notes in their part's own color or else their track's, a
  selected note without it, and Velocity, Pitch, Channel and Grid Match, notes in their velocity range's, pitch
  class's, channel's or grid position's color, off the grid in the palette's last color, Voice notes in their assigned
  voice's color, a note without a voice uncolored, and Scale/Chords notes in whether they match the chord event playing
  at their start, its scale, both or neither; the menu in the drum editor and in the in-place editor, where with Active
  Part the other parts' notes keep the style sheets' look; Indicate Transpositions from the toolbar showing a note after a
  transpose event on the row it plays at, a note drawn there getting the pitch that plays at that row, a move changing
  the pitch by the rows dragged, and every note on its own row again once it is off; a note dragged across a transpose
  event shown and played by Acoustic Feedback at the pitch it lands on, before and after the release; the drum editor,
  which keeps the view's setting, without the toggle and with the notes on their own rows; the toolbar's sections of
  the key editor and the drum editor in the editor window.

- `tests/keyeditor_ui_tests.cpp` also checks the info line showing user frames at `transport.userFramesPerSecond`,
  both the default 30 and 24 fps.

- `tests/keyeditor_ui_tests.cpp` and `tests/inplaceeditor_ui_tests.cpp`: the key at the mouse's pitch in the note
  display has the `.mouse-pitch` class in the piano keyboard (white and black rows), moves to the next pitch, follows
  the rows scrolling under a resting mouse, and clears off the note display or out of the window; the in-place editor
  lights the key in the track row's keyboard.
- `tests/keyeditor_ui_tests.cpp` and `tests/drumeditor_ui_tests.cpp`: the note display's context menu on clicked and
  selected notes (Cut, Copy, Paste at the project cursor, Delete, Mute, Unmute, Quantize, Transpose, articulation and
  expression actions, Convert to Note Expression), its disabled states (Paste with the cursor outside the parts and
  after a new project), undo steps and unchanged selection; in the drum editor the menu without Note Expression, on its
  notes.
- `tests/keyeditor_ui_tests.cpp`: Mod+X and Mod+V in the editor window's and the lower zone's key editor cut and paste
  the selected notes at the project cursor, each in one undo step, leaving the project window's events alone; Edit >
  Cut and Copy act on the focused key editor's selected notes, and Edit > Paste pastes its lane clipboard at the
  project cursor; the note context menu's items show their keys; Edit > Cut, Copy and Paste are disabled for the
  focused key editor without selected notes or, for Paste, without notes to paste or an editable part at the project
  cursor.

- `tests/midieditorkeys_ui_tests.cpp`: Link Project and Lower Zone Editor Cursors in the lower zone's key and drum
  editors, linking the project window's and the editor's stretch through zoom and scroll in either, the Edit command,
  Independent Track Loop turning it off and disabling it, and no button in the editor window; and with the link on,
  selecting another part and moving and lengthening the shown part leave the project window's start and visible length
  alone while the editor shows the project window's stretch as far as its part allows.
