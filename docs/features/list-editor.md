# List editor

The list editor (#130, reference manual pp. 1243-1258): the MIDI editors' second content
([midi-editors.md](midi-editors.md)), beside the key editor ([key-editor.md](key-editor.md)). It lists every event of
the editor's parts in playback order and edits their values as numbers, SysEx messages in the MIDI SysEx Editor, with
the filters bar, the event display and the value display.

## In the engine

An editor view's `content` says what shows its parts: `key`, the key editor, or `list`, the list editor. `editor.open`
takes it (an open editor keeps its content unless it is given, a closed one opens with the key editor, also when
`editor.set` gave it another content while it was closed) and so does `editor.set`; `editor.close` puts it back to
`key`. The list editor selects notes and controller events: notes in the view's `selection`, as the key editor does, and
controller events in `controllerSelection`, each `{part, controller}` of the editable parts. Removed events leave it,
and closing the editor clears it. Its window layout is the view's `showFilters` and `showValueDisplay`, both true
at first, and `showStatusLine`, false at first, which closing the editor keeps. Like the rest of a view it is view
state: no undo steps, not saved.

Edits are the existing commands: `note.add`, `note.set`, `note.remove`, `controller.add`, `controller.set` and
`controller.remove` (SysEx with its whole message as `data`). A MIDI file's text, lyrics and other meta events (#719,
pp. 1251-1253) are controller events of the types `text` and `lyrics`, with their `text`, and `smf`, with the meta type
as `number` (0-127, not 47, the end of track) and its bytes as `data`. They have no channel and play nothing;
`midiFile.export` writes them as meta events, and `midiFile.import` reads them all back: every meta event below 128,
except the track name, the end of track, the tempo, the time signature and the marker, becomes an `smf` event; a type 1
file's first track, the conductor track, makes no track of nothing but such events and text
([midi-files.md](midi-files.md)). The MIDI SysEx Editor's files are `midiFile.readSysex`, which returns the first
message of a .syx file at `path` (from its first F0 to the F7 that ends it), and `midiFile.writeSysex`, which writes a
message as `data` into one (p. 1258).

## In the UI

`ui::ListEditor` (`src/ui/listeditor.h`) fills the editor of a `ui::MidiEditor` while its view's content is `list`;
`MidiEditor` swaps it with the key editor when the content changes. Since #719 the list editor has a window of its
own (`resources/ui/list-editor.rml`, view `listWindow`), which shows beside the editor window: Open in Separate
Window sends a list editor of the lower zone to it, and its own Open in Lower Zone puts it back, so that the key
editor and the list editor show at once (pp. 1243, 1196). MIDI > Open List Editor still lists the selected parts in
the editor window, which is open then, and whether the list editor always gets a window of its own is a later
change. It shows the project and the editor view as
`MidiEditor` hands them on and sends `note.*`, `controller.*` and `editor.set`; the edits of several parts go in one
`history.transaction`.

```
.list-editor[tool=objectSelection|draw|erase|trim|mute|zoom]   .no-filters, .no-status-line, .no-value-display: hidden
  .toolbar.list-editor-toolbar
    #list-solo                      Solo Editor, .checked while on; #list-solo-mode, its menu #list-solo-menu
                                    (menuitem[solo-mode=allParts|editingMode])
    button.list-tool[list-tool]     the tools; .checked for the current one
    #list-insert-type               Insert Event Type, menu #list-insert-type-menu (menuitem[insert-type])
    #list-length-quantize           Length Quantize, menu #list-length-menu, the view's lengthQuantize
    valuefield#list-insert-velocity Note Insert Velocity, the view's insertVelocity
    #list-nudge-settings            Nudge Settings, menu #list-nudge-settings-menu (menuitem[nudge-link=grid|
                                    primaryTimeFormat], menuitem[nudge-format], menuitem[nudge-grid], [checked]
                                    for the link, the own format and the step in use)
    #list-nudge-show                the points that show the Nudge section's buttons; .checked while they show
    #list-nudge-commands            the six nudges, button[list-nudge=startLeft|startRight|left|right|endLeft|
                                    endRight]; .hidden until #list-nudge-show shows them
    #list-snap                      Snap On/Off, .checked while the project's snap is on
    #list-snap-type                 Snap Type, menu #list-snap-type-menu (menuitem[snap-type], [checked] for the
                                    current one); the button shows its text
    #list-quantize                  the Quantize section, which ui::QuantizePanel fills (docs/features/quantize.md):
                                    #list-quantize-apply, #list-quantize-presets with menu
                                    #list-quantize-presets-menu (menuitem[toolbar-preset]), #list-quantize-soft,
                                    #list-quantize-panel; #list-quantize-warp stays .hidden, no audio events here
    #list-event-colors              Event Colors, the view's eventColors, menu #list-event-colors-menu
                                    (menuitem[event-colors], [checked] for the current one; menuitem[event-colors-setup])
    #list-value-display             Show/Hide Value Display, .checked while it shows
    #list-layout                    Set up Window Layout, menu #list-layout-menu
                                    (menuitem[layout=showFilters|showStatusLine|showValueDisplay], [checked]
                                    while it shows)
  .status-line.list-editor-status   the status line: span.status-field[status=mouse|chord|loopStart|loopEnd]
  .toolbar.list-editor-filters
    #list-focus                     the Focus menu #list-focus-menu (menuitem[focus=none|type|subtype|channel], the
                                    User Presets submenu #list-focus-presets-menu (menuitem[focus-preset], [checked]
                                    for the applied one) and menuitem[focus-setup])
    button.list-filter[event-type]  the event type options; .checked while the type is hidden
  .list-row.list-editor-header      the columns' names, and over the event display ruler.list-ruler, its start and
                                    end the stretch the event display shows, in quarter notes, its format the view's
                                    timeFormat; button.list-ruler-format at its right end, menu
                                    #list-ruler-format-menu (menuitem[list-format], [checked] for the current one),
                                    which a right click in the ruler (its contextmenu) opens too; with Show Part
                                    Borders the part's flags in the ruler's upper half (midi-editors.md)
  .list-editor-events               holds the body and the cursor row over it
    .list-editor-body                 scrolls vertically
      .list-editor-rows               a .list-row[part][note|controller][type] per event shown (.selected, .inactive
                                      outside the part editing mode, .muted for a muted note or direction, .at-cursor
                                      for the auditioning column's arrow):
                                      span.list-audition with svg.list-audition-arrow, span.list-type,
                                      textdisplay.list-cell[field=start|
                                      end|length|subtype|value|secondary|channel|attributes] (disabled where the type
                                      has no such value), .list-event-lane with the .list-event (.list-event[color]
                                      in the event colors' color), .list-value-lane with the .list-value bar; and
                                      .tool-rectangle (.shown while it is dragged), the selection rectangle, and
                                      .list-editor-trim-line (.shown while it is dragged), the trim tool's line
      .list-row.list-filler           the empty rest of the event display, where drawing can start
    .list-row.list-cursor-row         over the body: in its event display div.project-cursor, the project cursor
```

Code places the events in percent of the event display, which fits the stretch it shows into its width, and sets the
value bars' width; `listeditor.rcss` lays the columns out and the themes color the states.

| Type | Subtype | Main Value | Secondary Value | Value display | Attributes |
|---|---|---|---|---|---|
| Note | pitch (C3) | velocity | release velocity | velocity | |
| Controller | controller number | value 0-127 | | value | |
| Registered | parameter number 0-16383 | data entry 0-16383 | | value | |
| Assignable | parameter number 0-16383 | data entry 0-16383 | | value | |
| Program Change | program number | bank 0-16383, empty for none (#719) | | program number | |
| Aftertouch | pressure 0-127 | | | pressure | |
| Poly Pressure | pitch | pressure | | pressure | |
| Pitchbend | bend -8192 to 8191 | | | bend | |
| SysEx | | | | | the bytes in hexadecimal; a click opens the MIDI SysEx Editor |
| Articulation | | | | | the direction's name, with (Reset) for a reset |
| Text, Lyrics | | | | | the text |
| SMF | meta type 0-127 | | | | the bytes in hexadecimal |
| Dynamics | | | | | the symbol, `pppp` to `ffff` ([controller-lanes.md](controller-lanes.md)) |

Start, end and length are in the ruler's time format (below), and are typed in it; end and length only for notes. The
channel is 1-16, SysEx, directions (Articulation, [articulation-maps.md](articulation-maps.md)) and the meta events have
none. Text typed into a text or lyrics event's Attributes is its text, bytes typed into an SMF event's, two hexadecimal
digits each separated by spaces, are its bytes (p. 1252). A program change's bank select, which the reference manual's
list leaves out (p. 1253), is in its Main Value: typed for a selected one, every selected program change takes it, by as
much where both have a bank, with Ctrl (Cmd) the same, at most 16383; typed empty, the banks go. A note's Attributes are
its attributes of the track's articulation map, names separated by commas; typed, they replace them, and typed empty,
they go (p. 1291). A direction's name can be typed there too; the Insert Event Type menu has no Articulation, as a
direction needs a name: the Articulations lane draws them. A click on the column opens the pop-up menu of the map's
attributes or directions under it (#1658, p. 1291), a right click at the mouse, and a warning sign shows names the map
doesn't have (#1580).

- **Event list** (pp. 1251-1252, 1254). A click on a row selects its event, Ctrl (Cmd) or Shift and a click adds or
  removes it, a click in the empty rest deselects; a click also activates the event's part, as `MidiEditor` handles
  clicks on `[part]`. While a selection the list sent is unanswered, a view older than it (such as the `editor.changed`
  of the click before a Shift-click) leaves the selection as clicked, as in the key editor (#1817), so that a move right
  after it takes every event the clicks selected. A double click on a value edits it. A value typed for a selected event
  changes every selected event that has it by as much (the subtype and the values only those of the event's type); with
  Ctrl (Cmd) held with Enter, they all take the value. A pitch can be typed as a name, in either case, and spaces around
  a typed value don't count; a typed velocity is at least 1, as the value display sets it. A changed start moves the
  event, and the list sorts it again. Of a SysEx message only the start is typed in the list (p. 1255).
- **MIDI SysEx Editor** (p. 1258, `resources/ui/sysex-editor.rml`). A click on a SysEx event's Attributes column opens
  it, modal, on a copy of the message: eight bytes in hexadecimal a line, after the line's address, with the selected
  byte in hexadecimal, ASCII, decimal and binary fields beside them, where a value typed for it, 0-127, changes it as it
  is typed, and two hexadecimal digits typed in the message replace the selected byte too (a half-typed byte, a key that
  isn't hexadecimal, the F0 and F7 and a value above 127 change nothing, and a click in the message clears a half byte);
  the binary field shows all eight bits of the F7, the ASCII field a space as the byte 20. The F0 and the F7 stay: the
  F0 can't be selected, the F7 only so that Insert adds a byte (00) before it; Insert adds one before the selected byte,
  Delete removes the selected byte. Import reads the first message of a .syx file into the editor, or, from a file
  without one, keeps the bytes and shows why; Export writes the editor's message into one (`ui.chooseSysexFile` shows
  the file dialog, then `app::AppUi` gives the editor's document the file in its attribute `file` and the event
  `sysexopen` or `sysexsave`). OK sets the event's data (`controller.set`, one undo step), Cancel drops the changes. A
  new or opened project closes it (`project.reset`), as it holds the old project's ids.
- **Auditioning column** (p. 1251, #719). Its arrow points at the last event shown that starts at the project cursor or
  before it, also while playing: the list editor follows `transport.changed` and, while playing, the playback position
  (`Engine::playbackPosition`, which `app::AppUi` hands the editors), and moves the arrow only when it points at
  another row. A click there moves the cursor to the event's start (`transport.locate`), a double click also starts or
  stops playback (`transport.toggle`); neither selects, draws or erases.
- **Project cursor** (p. 1245, #2833). A line over the event display at the project cursor, on the ruler's time axis,
  also while playing: the list editor places it as it moves the arrow, and as a zoom or scroll changes the stretch
  shown, outside which it is away. It lies over the body in the rows' columns (div.list-row.list-cursor-row with
  div.project-cursor, .off outside the stretch), and the mouse passes through it. It is view state: no engine state.
- **Filters bar** (pp. 1250, 1254). A click on a type hides or shows it; with Ctrl (Cmd) it shows that type alone, and
  a second time all of them. The Focus menu shows only events of the first selected event's type (Event Types), also of
  its pitch, controller or parameter number (Event Types and Subtype), or of its channel (Event Channels); SysEx and
  directions have no channel, so with one of them first Event Channels hides nothing. Its User Presets submenu lists the
  user's rule editor presets (midiRules.presets, the ones midiRules.savePreset saved in the settings folder); applying
  one shows only the events its filters find, which the editor asks again with midi.findByRules as the events change,
  and the Focus button then names the preset; a preset removed or renamed while it is applied clears the filter, as
  No Focus does. Its Setup runs MIDI > Rule Editor (`midi.ruleEditor`) for the editor's
  selected notes, or without any the parts it edits, to create and save those presets (pp. 1250-1251).
- **Event display** (pp. 1252, 1254-1255). Object Selection: a click selects as in the list, a drag moves the selected
  events by as far as the event dragged went, snapped to the quantize grid; with Alt (Opt) held at the press it copies
  them there instead, each with all its values, in one undo step; a drag at a note's end (its last 6 dp) gives the
  selected notes as much more or less length, snapped, but at least a tick. A click without a drag only selects, also on
  an event or a note's end off the grid. A drag from off the events draws the selection rectangle (`.tool-rectangle`,
  `.shown` while it goes on) and selects the events it encloses, those of the editable parts whose rows it spans and
  whose place in the event display it covers, a note with any part of its bar; Shift held at the press adds them to the
  selection, Ctrl (Cmd) toggles them within it (p. 1255). A click without a drag in the empty rest of the display
  deselects, one on a row's empty lane selects its event. Draw: a click draws an event of the Insert Event Type at the
  snapped position into the editable part there, the active one first: a note on C3 of the length quantize's length (a
  drag a multiple of it) with the insert velocity, a controller event 1 (modulation) or poly pressure on C3 at 64,
  aftertouch at 64, pitch bend in the middle, program 0, an empty SysEx message, text and lyrics without text, a
  mezzo forte, an SMF event of meta type 127 (sequencer-specific) without bytes. Erase: a click deletes the event, also
  on its row. Mute (p. 1255, #719): a click on an event mutes it, or unmutes a muted one, as does a click on a row's
  empty lane, and a drag from off the events draws the rectangle that toggles the mute of each event it encloses (as the
  object selection tool's selects them), the events of several parts in one undo step; it selects nothing. Notes have
  `note.set`'s `mute`, controller events of every type `controller.set`'s `muted`: a muted event plays nothing, and
  Merge MIDI in Loop leaves it behind, except a muted direction, which it copies muted. A muted event's row is `.muted`,
  and its event is dimmed, without its event color. Trim (pp. 1245, 1215, as the key editor's trim tool): a click on a
  note's bar cuts off its end from the mouse on, with Alt (Opt) its start up to it, which moves the note in the list
  when another event begins earlier (p. 1255); a drag shows a line from the press to the mouse
  (`.list-editor-trim-line`, `.shown` while it goes on), with Ctrl (Cmd) a vertical one at the press, and at the release
  cuts each note whose row the line spans where the line passes the row's middle, within one row at the release, the
  notes of several parts in one undo step. A click on an event without a length, or without a drag off the events,
  changes nothing; it selects nothing.
- **Delete and Backspace** (pp. 1255, 1258) delete the selected events, those of several parts in one undo step, while
  anything in the list editor has the keyboard focus, also a button of its toolbar after a click: the list editor takes
  them before the key commands. While a value is typed they edit its text. Edit > Delete of the menu bars deletes them
  too (#3004).
- **Key commands** (pp. 1137-1138, 1141, #2896, #2897). The list editor's element is the focus zone `listEditor`: Edit >
  Select's commands and Mod+A, Mod+Shift+A and Mod+Alt+I select the events of the editable parts that the list shows,
  Left and Right the previous or next one, scrolled to and with Acoustic Feedback on (the view's `acousticFeedback`)
  played while the key is held, with Shift added to the selection; Mod+D (Duplicate) and Mod+K (Repeat) put copies of
  the selected events behind them, and the six nudge keys nudge them as the toolbar's buttons do.
  [key-commands.md](key-commands.md) lists them.
- **Solo Editor** (p. 1191, #2901): `#list-solo` and its mode menu `#list-solo-menu` at the toolbar's start
  ([midi-editors.md](midi-editors.md)).
- **Ruler, zoom and scrolling** (pp. 101, 1243, #719). The ruler over the event display shows its stretch in the view's
  ruler time format (#2345, pp. 1132, 69): `editor.set timeFormat`, `project` to follow the project's primary time
  format, else one of bars and beats, seconds, timecode, samples or user frames, in the project's signatures, bar
  offset, frame rate and sample rate; user frames use `transport.userFramesPerSecond` and follow changes to the setting,
  in the ruler, the columns and the status line. The arrow button at its right end (button.list-ruler-format) and a
  right click in it open its time format menu (#list-ruler-format-menu); an item chosen with Ctrl (Cmd) also sets the
  project's primary time format for all windows (p. 69). The ruler lies in quarter notes, as the event display's time
  axis is linear in ticks (a `<ruler>` with `start` and `end`, [canvas.md](canvas.md)); its marks in a time format are
  the real times at their positions, so that they follow the project's tempo (p. 70). The event display shows the
  editor's parts' whole range at first, and zooms and scrolls as the project window does
  ([event-display.md](event-display.md)): the zoom tool zooms in by 2 around a click in it, with Alt (Opt) out, and
  zooms onto the stretch that a drag across the event display draws, from the press to the mouse; Ctrl (Cmd) and the
  wheel over it or the ruler zoom around the mouse, 1.25 per line, and Shift and the wheel scroll a tenth of what shows
  per line; a drag down in the ruler's lower half zooms in, up out, 2 per 40 dp, around where it started, which stays
  under the mouse as it goes across, so that a drag sideways scrolls. H and G (`zoom.in`, `zoom.out`) zoom by 2 around
  the project cursor, or around the middle of what shows while the cursor is outside it, and Shift+F (`zoom.full`) shows
  the whole range of the parts, as in the other MIDI editors; the editor window's Edit > Zoom menu has them too
  (pp. 102-104, 1133, [midi-editors.md](midi-editors.md)). Each of these zooms is one step of the editor's own zoom
  history, which `zoom.undo` and `zoom.redo` go back and forward through, a drag in the ruler and the zoom tool's
  rectangle as one step each however far they went; scrolling is none. A double click with the zoom tool undoes the last
  zoom before it, and with Alt (Opt) redoes the last one undone, and neither leaves a step of its own (p. 104). It shows
  at least a sixteenth note and at most the parts' range, and stays within it as the parts change. A zoom or scroll step
  only moves the events and sets the ruler; the rows stay. The zoom and its history are the editor's own, like the
  project window's: no engine state, and the MCP UI tools reach them with the mouse and the keys. The body always shows
  its vertical scrollbar, and the header keeps the scrollbar's room without showing one, so that the ruler lies exactly
  over the rows' event display.
- **Value display** (pp. 1252, 1255): a press and a drag set the value of every event they cross from the mouse's
  place in the bar, in one undo step; a velocity is at least 1. While the drag goes on only the bars change, and the
  rows are built once per project and view the editor is given, with the project's time context read once for them.
- **Undo names** (#2138): an edit's undo step is named as the engine names its command, "Change notes" or "Change
  controllers" for typed values, a value display drag, a move and a resize, "Add notes" or "Add controllers" for a copy,
  "Remove notes" or "Remove controllers" for Delete and Backspace, and "Change events", "Add events" or "Remove events"
  when notes and controller events go together. A lone command still goes on its own, so that an edit that changes
  nothing counts as no change; several, for events of several parts or notes and controller events together, go in one
  `history.transaction` of that name, so a gesture keeps its name however many commands it sends.
- **Gestures** (#722, #835). A move, a draw or a value display drag ends where the left button goes up, also outside the
  list editor: the editor hears the mouseup in every document of the window while the gesture goes on (on the context's
  root element, #864), so it ends also over a floating panel. Past the window's edge RmlUi has no element to send the
  mouseup to, but while a gesture goes on the editor's body is an RmlUi drag element (`drag: drag`, the class
  `in-gesture`), and a drag's end comes wherever the button goes up: a gesture dragged out of the window ends there,
  with its effect. Only then, since RmlUi doesn't scroll on a touch move during a drag: a finger pan from where a press
  starts no gesture, such as the type column, scrolls the list, also when that press ends a gesture whose end never came
  or follows a mouseup within the same frame (#1012). A draw released outside the event display draws where it was
  pressed. A gesture whose drag never started, as when the window loses the focus before the mouse moved, gets no
  dragend: it ends without its effect as the mouse leaves the window (the document's mouseout), so a value display drag
  doesn't follow the mouse back (#1756). One whose end never comes at all ends without its effect at the next left press
  anywhere in the window, also in another document of the window, which the editor hears in the capture phase, before
  anything else; the value display shows the events' values again at once. Other buttons don't end a gesture.
- **Nudge** (pp. 1246, 62, 258, 267, #719). The Nudge Settings menu changes the project's nudge grid (`nudge.set`): the
  links Link to Grid (the snap grid's) and Link to Primary Time Format, at most one of them on, the nudge grid's own
  time format when both are off, and the step of the format the nudge grid follows, which under Link to Grid is the
  snap grid's own step (`snap.set`). The points beside it show the six buttons, which nudge the selected events by a
  step of the nudge grid, in one undo step as `note.set` and `controller.set` move and resize them: Move Left and
  Move Right move every selected event, Nudge Start Left and Right move a note's start but keep its end, so that the
  length follows and the start stays within the part and a tick before the end, and Nudge End Left and Right move
  its end; a controller event has no start or end to nudge, so only the moves reach it. A nudge goes on from where
  the ones before it put the events, also before the rows show them, so that quick clicks in a row lose none. The
  settings come with `nudge.changed` and `snap.changed`, so a change from anywhere shows in the menu; a project read
  before the last of them, which a later view can come with, doesn't take them back.
- **Snap** (p. 1247, #719). Snap On/Off and the Snap Type menu change the project's snap settings (`snap.set`), which
  the project window's toolbar shows too. While snap is on, the event display's mouse snaps as the project window's
  does (`engine::snap`): to the grid of the snap format in use, or to the other events' edges and the project cursor
  when the type has them; while it is off, the mouse keeps snapping to the quantize grid.
- **Quantize** (p. 1247, #719, docs/features/quantize.md). The section is a `ui::QuantizePanel` of its own ids in the
  editor's document: Apply Quantize runs `edit.quantize` in the editor's window, so that it quantizes the selected
  notes of the editor's view, or every note of its editable parts when none is selected, through `quantize.apply`;
  the Quantize Presets menu and Soft Quantize On/Off change the project's quantize settings (`quantize.set`); Open
  Quantize Panel opens the panel. Warp Quantize On/Off stays hidden, as the list editor has no audio events.
- **Set up Window Layout** (pp. 1243-1244, 1249-1250, 1252, #719). Its menu at the toolbar's right end shows or hides
  the filters bar (Filters), the status line (Status Line) and the value display (Value Display), and Show/Hide Value
  Display beside it the value display alone; each sends `editor.set` with `showFilters`, `showStatusLine` or
  `showValueDisplay`, so the editor window's and the lower zone's list editors have their own. A hidden filters bar
  keeps its filters; without the value display the event display takes its room, under the ruler too, whose columns
  are as wide as the rows'.
- **Status line** (p. 1250, #719), under the toolbar: Mouse Time Position, where the mouse is over the event display or
  the ruler, unsnapped, in the ruler's time format; and Current Chord Display, the chord that the notes of
  the editor's parts sounding at the project cursor make (`engine::midi::recognizeChord`, as the inspector's Chord
  Type), empty where they make none, also while playing. It works only while it shows.
- **Open List Editor** (`editor.openList`, MIDI > Open List Editor, p. 1243) opens the
  selected MIDI parts in the editor window's list editor. Open in Lower Zone and Open in Separate Window keep the
  content.

## Not yet

The setup panes of the toolbar and the info line (p. 1575), which the project window and the other editors have
([docking.md](docking.md)); windows of their own for the drum, pattern and audio part editors, which share the editor
window (the list editor has one, below).

## Checks

- `tests/editors_tests.cpp`: the list editor's window of its own, the view `listWindow`, which closed and open reports
  the list editor as its content, opens and closes beside the editor window, takes no other content when it opens or
  with `editor.set`, and keeps its settings when it closes; `tests/listeditor_ui_tests.cpp`: the list editor of the
  lower zone opening in that window with Open in Separate Window, beside the editor window's key editor, with its rows,
  and its Open in Lower Zone putting its parts back into the lower zone.
- `tests/listeditor_tests.cpp`: the ruler time format as view state of each editor, `project` at first, set by
  `editor.set` to each format and refused when unknown, kept on closing, no undo step; an editor's content, given to
  `editor.open` and `editor.set`, kept when an open editor opens other parts, back to the key editor once closed, also
  after `editor.set` gave the closed editor one, and refused when unknown; the selected controller events as view state
  of the editable parts, each once, refused for events that don't exist or parts that aren't editable, leaving with
  removed events, a change of the editing mode and closing; `midiFile.readSysex` reading a .syx file's first message,
  past bytes before it, and refusing a file without one, `midiFile.writeSysex` writing a message that it reads back, and
  refusing one without its F0 and F7; controller events of every type muted by `controller.add` and `controller.set`, a
  muted one playing nothing, keeping its mute as its type changes, and left behind by Merge MIDI in Loop; text, lyrics
  and SMF events with their text or bytes and no channel, playing nothing, refused without their text or meta type, as
  the end of track or with bytes above 255, changed by `controller.set` and kept by a saved project;
  `tests/midifile_tests.cpp`: `midiFile.export` writing them as meta events and `midiFile.import` reading text and
  lyrics back, text that isn't UTF-8 as Windows-1252, and no track of nothing but text;
  `tests/logical_tests.cpp`: `midi.findByRules` with a user preset saved by `midiRules.savePreset` finding what its
  filters find and changing nothing, and refusing a removed preset, as the Focus menu's User Presets apply one.
- `tests/listeditor_ui_tests.cpp` drives the app with `ui::Automation`: the ruler time format menu's arrow button and a
  right click in the ruler opening it, an item setting the view's `timeFormat` (with Ctrl (Cmd) the project's primary
  time format too), the ruler's `format`, the columns and the status line's Mouse Time Position showing it and a typed
  start taking it, and `editor.set` back to `project` following `project.setTimeFormat`; Open List Editor (its key and
  menu item) lists a note and a controller event of each type in playback order, with their columns, the events at their
  time and the velocity as a bar, and once closed Open/Close Editor opens the key editor; registered and assignable
  events listed with their parameter number and data entry, hidden by the filters bar, drawn from the Insert Event Type
  menu and their subtype and value typed; text and SMF events listed with their text, meta type and bytes, without
  channel and value bar, their text, bytes and meta type typed, and a lyrics event drawn and hidden by the filters bar;
  typing values for two selected notes keeps their distance, with Ctrl sets the same value, a pitch typed as a name, a
  start that sorts the list again and a pitch bend; the filters hiding a type, Ctrl showing one type and all again, and
  the Focus menu's subtype and channel; the Focus menu's User Presets listing a preset saved with
  `midiRules.savePreset`, applying it so that only the events its filters find show, a new event it finds showing as the
  project changes, a removed preset clearing the filter so that all events show and the Focus button reads No Focus, No
  Focus showing all again, the Focus button naming the preset and its item checked, and its Setup opening the rule
  editor for the editor's parts; the draw tool drawing a controller event and a note, the erase tool, moving a note in
  the event display and a drag in the value display; a move, a draw and a value display drag released outside the list
  editor and past the window's edge, each with its effect, a value drag released over another document of the window,
  also a move with a Focus filter on, and ones whose mouseup never comes, ended by the next press without it, also a
  press over another document of the window, and a value display drag whose release was lost ended as the mouse leaves
  the window; a touch pan over the type column scrolling the list; a draw dragged in the event display being a multiple
  of the length quantize's length; a typed end, length, channel and release velocity, a value with spaces around it, a
  pitch name in lower case and a velocity of 0 that stays 1; the Insert Velocity and Length Quantize controls and the
  note the draw tool then draws; a typed value for notes of two parts in one undo step; a value display drag across two
  rows in one undo step that builds no time context while it goes on; a Shift-click's selection staying while the view
  of the click before it comes in, and a press whose selection the engine refuses showing the view's selection again; a
  move of two selected events that would take one before its part's start moving nothing, and one that moves both; the
  erase tool erasing in the event display; Focus on Event Channels with a SysEx event selected; the selection rectangle
  in the event display selecting the events it encloses, a second one replacing the selection, Shift adding to it and
  Ctrl (Cmd) toggling within it, one released past the window's edge selecting there too, and a click without one
  deselecting in the empty rest of the display and selecting on a row's empty lane; the mute tool's pointer, a click
  muting and unmuting a note and muting a direction and a controller event in one undo step each, its rectangle toggling
  the notes and the direction it encloses in one undo step without selecting, leaving the muted controller event outside
  it, a click on a row's empty lane unmuting its note and one in the empty rest of the display changing nothing; the
  trim tool's pointer, a click cutting off a note's end and with Alt (Opt) its start, a drag across rows cutting each
  note where its line passes the row and with Ctrl (Cmd) a vertical one, the notes in one undo step, and clicks on a
  controller event and off the events changing nothing; Delete deleting a selected note and controller event in one undo
  step, and Backspace a SysEx message, but not while a value is typed; the MIDI SysEx Editor showing a message's bytes
  and the selected byte in its four fields, a value typed into each, two hexadecimal digits typed in the message
  replacing the selected byte and half a byte, a key that isn't hexadecimal, the F7 and a value above 127 changing
  nothing, and a click in the message clearing a half byte, a space into the ASCII field, one it refuses, the F7's eight
  bits, Insert, Delete, the F0 and the F7 kept, Export and Import of a .syx file, an Import of a file without a message
  keeping the bytes, OK setting the message in one undo step and Cancel changing nothing, the list's Attributes cell of
  a SysEx event taking no typing, and a new project closing the editor opened in the lower zone; Alt and a drag copying
  a selected note and controller event in one undo step; a drag at a note's end resizing both selected notes in one undo
  step; typed values, a value display drag, a move, a copy and Delete keeping their undo names over notes, controller
  events and both, of one part and of two, and a resize over notes; a program change's bank typed where it has none, for
  two selected ones keeping their distance, held at 16383, and typed empty taking both away in one undo step; a click
  without a drag at the end of a note off the grid, and an Alt-click and a click on the SysEx message off it, changing
  nothing; the auditioning column's arrow at the event at or before the cursor, a click there locating to an event, a
  double click starting and stopping playback, and the arrow following the playback position; the project cursor over
  the event display on the ruler's axis, moving with `transport.locate`, a zoom, a scroll and playback; the ruler over
  the event display showing its stretch, the zoom tool zooming in around a click and with Alt out, no further than the
  parts' range, Ctrl and the wheel zooming around the mouse, Shift and the wheel scrolling as far as the parts' end, a
  drag in the ruler's lower half zooming in and out around where it started and one in its upper half not, zooming in at
  the least stretch keeping it in place, the stretch keeping its length inside the parts' range as a part shortens and
  the whole range following a part that grows, and the draw tool drawing in the stretch shown; H, G and Shift+F zooming
  the focused list editor around the project cursor or the middle of what shows and onto the whole range, each zoom a
  step of its zoom history that Undo Zoom and Redo Zoom go through and a new zoom dropping what could be redone,
  scrolling no step, and the editor window's Edit > Zoom menu reaching them; the zoom tool's rectangle zooming onto
  the stretch it spans, and a double click with the tool undoing the zoom before it and with Alt redoing the last one
  undone, neither leaving a step of its own; the toolbar's Nudge
  Settings menu setting the links, the own time format and the step of the format the nudge grid follows through
  `nudge.set`, showing an engine change again, the points beside it showing the six buttons, and the buttons moving and
  resizing the selected note and moving the selected controller event by a step of the nudge grid; the toolbar's Snap
  On/Off and Snap Type menu setting `snap.set`, the button showing the type and the menu checking it, and an engine
  change showing again; and the toolbar's Quantize section applying `quantize.apply` to the selected note, its Quantize
  Presets menu choosing a preset and Soft Quantize On/Off setting `soft`; Nudge Start at the part's start keeping the
  note's end; and while snap is on, a move drag and a resize drag in the event display landing on a bar of the snap grid
  and, with Snap Type Events, on another event's start.
- `tests/listeditor_ui_tests.cpp` also checks the ruler and columns showing user frames at
  `transport.userFramesPerSecond`, both the default 30 and 24 fps, and audits the editor's toolbar, filters bar, status
  line, columns and every menu in pseudo mode (docs/features/localization.md).
