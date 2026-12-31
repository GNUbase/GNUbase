# Controller lanes

The controller display under the key editor's note display (#128, reference manual pp. 1157-1188): lanes for the
notes' velocities, off velocities, play probabilities and velocity variances, and for controller events, which the
key editor's tools edit; lane presets, the line tool's modes and Auto Select Controllers.

## In the engine

**Notes** have two more fields (`src/engine/document/document.h`), which `note.add` and `note.set` take and
`project.get` lists unless they have their default; they are saved in the project's GNUbase entry.

| Field | What it is | Reference |
|---|---|---|
| `probability` | 0-1, the chance that the note plays; default 1 | pp. 1171-1172 |
| `velocityVariance` | -1 to 1: playback raises (positive) or lowers (negative) the velocity by up to this share of it; default 0 | pp. 1169-1170 |

- **Playback** (`src/engine/midi/controllerlanes.h`, `RenderNote::playsOn`): the render snapshot keeps each note that
  could play (muted notes and those of probability 0 are left out) with its play probability, velocity variance and the
  velocity modifiers it plays through; `note.velocity` is pass 0's velocity. A number from 0 to 1 that the part's, the
  note's, the purpose and the pass fix decides each pass, so the same pass draws the same notes and velocities on every
  playback and for any number of threads (rendering stays deterministic), and shared copies of a part choose apart.
  Playback draws anew on each cycle pass and starts at pass 0 when it starts or locates.
- **`note.apply`** (pp. 1171, 1173) makes pass 0's choice permanent: `what: probability` removes the notes that their
  probability doesn't play and gives the others a probability of 1, muted notes keeping their mute; `velocityVariance`
  writes the velocity they play with and a variance of 0. For the notes named, by default all of the part's. One undo
  step. Shared copies share their notes, so Apply in one copy applies that copy's choice to every copy: the others then
  play what it played, not their own choice from before.
- **The lane clipboard** (pp. 1160, 1180) holds what was copied last. `controller.copy` and `controller.cut` take
  `copies`, a list of `{part, controllers}` each, and put every part's named events on it, with their positions in
  project ticks as they are now, so that a paste doesn't depend on a source part still existing or staying where it was
  (`controller.cut` also removes them, one undo step "Cut"); `note.copy` takes `copies` of `{part, notes}` and puts the
  notes on it; `range.copy` and `range.cut` put the notes they copy on it. `controller.paste` pastes it on a controller
  lane of a part, at `position` in project ticks, default the project cursor, in the part there, default the one at the
  cursor that starts latest, or with `origin` where it was copied from: the copied events come as events of the lane's
  type and number, keeping their positions and values, so that data copies between different CC lanes, and the copied
  notes come as events at their positions with their velocities as the values, as modulation. The pasted events take the
  lane's `channel`, or keep the channel they were copied with, and the lane's events in the pasted span go. One undo
  step "Paste".

- **Ramps and curves** (pp. 1159, 1181-1182): a controller event's `curve` says how it changes from the event before it
  on its lane: `step` holds that value until the event, `ramp` goes gradually there. Control changes, pitch bend,
  channel pressure, poly pressure and registered and assignable controllers have one. `controller.add` and
  `controller.set` take it; a new event without one takes the user setting `midi.newControllerEvents` (Type of New
  Controller Events, `step` or `ramp`, default `step`), recorded control changes 0, 32, 64, 98 to 101 and 120 to 122
  stay steps, and MIDI file import gives steps. Playback adds the values between the two events every 64 frames
  (`g_automationInterval`) where the event's MIDI 1.0 value changes (0-127, a pitch bend's 0-16383, or a registered or
  assignable controller's 14-bit data entry), in the render snapshot, so the audio thread allocates nothing. MIDI file
  export writes a point every sixteenth note where the value changes, and Merge MIDI in Loop writes them too, without
  MIDI inserts. A poly pressure ramp sends values only while a note of its pitch plays, in playback, Merge MIDI in Loop
  and MIDI file export alike: nothing goes out in a gap between notes of its pitch (#2550). A muted event plays nothing
  and doesn't break the ramp: it goes from the last event that plays. `controller.line` still draws steps, so a curve
  drawn with the line tool stays as it was drawn. Changing a curve is an undo step.
  **Bending a ramp into a curve** (p. 1182): a controller event's `bend`, -1 to 1 (default 0, straight, left out of
  `project.get` and the project file), bends the ramp that comes to it: positive bulges toward higher values and
  negative toward lower ones, whichever way the ramp goes (the shape is automation lanes' exponential, `automationBend`:
  its middle is at `0.5 + tanh(1.5 * bend) / 2` of the travel, `midi::rampShare`). `controller.add` and `controller.set` take it for
  the types that can curve; it stays while the event is a step, where it plays nothing, and the three places that
  interpolate (playback, Merge MIDI in Loop and MIDI file export) use it. A MIDI file import brings none.

- **`controller.line`** (p. 1186) draws on a lane: `lane` is `{type, number, channel}`, `from` and `to` are positions
  in the part and values, `mode` is `line`, `parabola` (with `reverse` fast first), or `sine`, `triangle` and `square`,
  which go from the start value to the end value and back every `period` ticks. The line tool's modifier keys shape the
  curve: `exponent` (default 2) is the parabola's, `phase` a share of a period by which the periodic modes' start
  shifts, `offset` (-1 to 1) moves the whole curve's values and `pulse` (more than 0 and less than 1, default 0.5) is
  where the triangle peaks and the square's pulse ends, as a share of a period. Values clamp to the lane's range. On
  a note lane the notes starting in the range (or those of `notes`) take the value at their position; on a controller
  lane the lane's events of the channel in the range go and new ones come every `density` ticks and at the end, at
  most 65536 events. Period and density default to the quantize grid. `to` lies before the part's end, since playback
  leaves out events from there on. One undo step.

- **`controller.transform`** (p. 1187) applies one of the controller event editor's smart controls to controller
  events of a range of a part, as the handle the user dragged in the editor does: `controllers` names the events by
  id, and every one of them must lie between `from` and `to`, the range's start and end in ticks from the part's start,
  which may themselves lie outside the part, as the range only says where each event lies in it. `delta` is the drag,
  in value units for the modes that change values and as a share of the range's width for those that move events.
  `mode` is `tiltLeft` (adds delta * (1 - x) to each event's value, x its position in the range from 0 to 1, so the
  left part tilts most), `tiltRight` (delta * x), `moveVertical`, `scaleVertical` (every value times 1 + delta),
  `scaleAbsolute` (around 0.5), `scaleRelative` (around `center`, 0-1, given, or without it the named events' own
  center, their lowest and highest values' middle), or a position mode: `compressLeft` (the left part of the curve
  toward the range's end as the drag goes right), `compressRight` (the right part away from the range's start) and
  `stretch` (around the middle). Values clamp to 0-1, a program change's 0-1 is program 0-127. One undo step "Edit
  controller events". A SysEx or articulation event, a named event outside the range, and an event a position mode
  would move outside the part refuse the command.

**Editor views** (`src/engine/document/editors.cpp`) have the lanes, view state like the rest of a view:

| View field | What it is | Reference |
|---|---|---|
| `lanes` | From the top, each `{type, number}`: `velocity`, `offVelocity`, `probability`, `velocityVariance`, or controller events: `controller` (number: the controller), `pitchBend`, `channelPressure`, `polyPressure` (number: the pitch), `program`, `sysEx`, `dynamics` (below); or `articulations`, the Articulations lane ([articulation-maps.md](articulation-maps.md)). Default: a velocity lane | pp. 1157-1163 |
| `showLanes` | Whether the controller display shows the lanes (Show/Hide Controller Lanes) | p. 1162 |
| `lanesHeight` | The lane list's height in dp that a drag of the divider between the note display and the lanes set, 0-4000; 0, the default, for the stylesheet's | p. 1158 |
| `soundSlotsLane`, `collapsedGroups` | The Articulations lane's: whether it shows its sound slots lane, and the groups of its map, by index, collapsed into one row each ([articulation-maps.md](articulation-maps.md)) | pp. 1287-1288 |
| `autoSelectControllers` | Selecting notes selects the controller events from their start to their end | p. 1188 |
| `controllerSelection` | The selected controller events, each `{part, controller}`, of the editable parts; removed ones leave it, closing the editor clears it | p. 1188 |

**Lane presets** are the user setting `ui.controllerLanePresets`, each a name and its lanes (p. 1166). Organize
Presets (#737) renames and deletes them in the dialog the zoom presets have, `zoom-presets.rml`.

**The pitchbend lane's semitones grid** (#737, reference manual pp. 1173-1176) is the track's `pitchbendGrid`, which
`track.set` takes and `project.get` lists, saved with the project: `show` (Show Semitones Grid), `snap` (Snap
Pitchbend Events), `up` and `down` (Pitchbend Range: Up, 1-96, and Down, the bends down, -96 to -1 semitones,
default 2 and -2) and `link` (Link, which while on keeps the ranges symmetric: an up range given sets the down one to
its opposite, else a down range given sets the up one). Only MIDI and instrument tracks have one, and the grid settings
only affect their track. Activating `snap` also activates `show`, unless the same
command says otherwise. While a track has `snap` on, `controller.add`, `controller.set` and `controller.line` snap a
pitchbend event's new value to the nearest semitone line of its grid, in `controller.set` a value it gives or that of
an event it makes a pitchbend one, not one a change of position or channel keeps (`midi::pitchbendSemitones`,
`midi::pitchbendValueAtSemitone`, `midi::pitchbendSnap`); `controller.transform` doesn't, as Snap Pitchbend Events is
not effective in the controller event editor (p. 1174), and `controller.paste` keeps the values it copied.

**Dynamics** (#737, reference manual pp. 1177-1179) are controller events of the type `dynamics`, whose `dynamics` is
a symbol from `pppp` over `ppp`, `pp`, `p`, `mp`, `mf`, `f`, `ff` and `fff` to `ffff`; they have no channel and no
value. A symbol holds until the part's next one, and plays as the track's `dynamicsMapping` says, which `track.set` takes and
`project.get` lists, saved with the project: `active` (off by default: the symbols then play nothing),
`changeVelocities`, `sendVolume` (`off`, `cc11`, `cc7` or `noteVolume`), `sendController` (0-127, or -1 for none) and
`levels`, by symbol its `velocity` in percent (1-200), `volume` and `controller` (0-127). `midi::playedDynamics`
(`src/engine/midi/dynamics.h`) makes the part that plays: the notes from a symbol on with its share of their
velocities, control changes at the symbols' positions on the channels of the part's notes, and with `noteVolume`, which
only an instrument hears, the volume expression of the notes that have none of their own (127 is unity gain), also where
a symbol comes while a note sounds. The render snapshot, Merge MIDI in Loop, MIDI file export and splitting a layered
instrument into tracks use it, so all four have the same events; Freeze MIDI Modifiers leaves the dynamics in the part,
as its track goes on mapping them. A muted symbol plays nothing. Like directions, symbols hold within their part, not
into the track's next one. `dynamics.levels` gives the levels that Initialize Dynamic Mapping sets: even steps from
`pppp` to `ffff`, or with the range `pp-ff` from `pp` to `ff`, the extremes as `pp` and `ff`. `mf` is 100 %.

**The MIDI Controller Setup** (#737, p. 1165) hides controllers: the user setting `ui.hiddenControllers` lists the
controllers, 0 to 127, that the lane menus (named and in Continuous Controllers, a group of sixteen with none left is
left out) and the inspector's Note Expression controller rows and Input
([note-expression-setup.md](note-expression-setup.md)) don't list; none by default. Its dialog,
`midi-controller-setup.rml`, which the UI command `midi.controllerSetup` opens, lists the Hidden and the Visible
Controllers by name, Search shows those whose name has the text typed, Add >> shows the selected hidden one, << Remove
hides the selected visible one, and OK saves the setting. A Name field and Names for give controllers names of their
own, globally or per MIDI device, which the lanes show ([controller-names.md](controller-names.md), #1870). The dialog
takes its fixed text from the string table (`controllerSetup.*` and `common.*`, [localization.md](localization.md)),
keeping controller labels and MIDI device names as user data.

**Registered (RPN) and assignable (NRPN) controllers** (#177, p. 1165) are MIDI 2.0's 16384 controllers of each
kind, addressed by bank and index: controller events of the types `registered` and `assignable`, `number` 0-16383
(bank * 128 + index) and `value` 0-1, which `controller.add` and `controller.set` take and the lanes of those types
show, one number each. They play, and export to MIDI files, as MIDI 1.0's control changes: the parameter number (101
and 100, or 99 and 98), then the value's 14 bits as data entry (6 and 38), in that order
(`midi::parameterControls`), which the track's sequencer does as its events leave it: before that, the render snapshot
and the MIDI effects (the inserts and sends, and the rules' stage) have each as one event (`graph::ProcessEvent` of the
type `Controller` with a `controllerKind` of `Registered` or `Assignable`, the number in `parameter` and the value's 32
bits in `value`), which a MIDI effect's note port carries as one MIDI 2.0 packet of message type 4 and status 2 or 3
(`plugins::convertEffectEvent`). The rules see them as the `registered` and `assignable` types, so a rule that finds
one can change its number or value, or make it a control change; a control change that a rule would make one stays
(live input has none: recording stays plain control changes). MIDI file import reads them back: a data entry (6 or 38) for the parameter that the
channel's parameter number selected is an event of that number with the data entry's value then, an LSB at its MSB's
tick completing the MSB's event; a data entry without a parameter selected, and a parameter number that no data entry
took up, stay control changes. Chasing leaves out data entry and the parameter numbers, which mean something only in
their order. The user setting `ui.parameterControllers` lists those of each kind that the MIDI Controller Setup shows,
none by default: the lane menus list them in Registered Controllers and Assignable Controllers, by name ("Pitch Bend
Sensitivity (RPN 0/0)" for the ones MIDI defines, else "RPN 0/7" or "NRPN 3/12"). The dialog's lists are trees: the
control changes, and the registered and the assignable controllers in banks of 128. A search opens the kinds; Expand
All opens the kinds, not their 128 banks each, and Collapse All closes every folder. A closed bank holds only its
first row, so that the lists stay small; opening it adds the others.

## In the UI

`ui::ControllerLanes` (`src/ui/controllerlanes.h`) fills the key editor's `.controller-lanes`, below the note display
and on its time axis. It shows the project and the view as the key editor hands them on and sends `editor.set`,
`note.*` and `controller.*`; edits of several parts or commands go in one `history.transaction`. In a low editor, such
as the lower zone's at its default size, the lanes give way before the note display: the note display starts from 40% of
the editor, the lanes shrink down to their footer and their list scrolls (#1775). In the in-place editor, as high as its
track, the lanes keep their height.

```
.controller-lanes                     .lanes-hidden while showLanes is off
  .controller-lanes-divider           a drag sizes the lane list (lanesHeight); not in the in-place editor
  .controller-lane-list               scrolls, like the note display, so that their time axes line up
    .controller-lane[lane][lane-kind]
      .controller-lane-header         a right click below the name opens #controller-lane-context-menu: the lanes
                                      to add, and Remove This Lane of that one (p. 1261)
        button.controller-lane-type   the lane's name, opens #controller-lane-menu (the lane's type, Select All
                                      Events on Lane, Remove This Lane, Apply and Reset MIDI Play Probability and
                                      Velocity Variance); as wide as the header inside its frame (#1774)
        .controller-lane-value        the lane's value at the project cursor
        button.poly-pressure-pitch    on a poly pressure lane its pitch, opens #controller-pitch-menu: the pitches
                                      with poly pressure events and those of the lanes (p. 1180)
        .pitchbend-controls           on a pitchbend lane Snap and Grid, on the Dynamics lane Map (.on while the
                                      track's mapping is active) and Set (dynamics-mapping.rml)
      .controller-lane-area[lane]     .controller-bar[part][note] per note (note lanes), .controller-step[part]
                                      [controller] per event, as wide as until the next one; .selected, .inactive,
                                      .muted for an event the mute tool muted, which playback skips; .symbol on the
                                      SysEx and Dynamics lanes, a block as high as the lane with the bytes or the
                                      symbol, and in its corner .articulation-menu-arrow, which opens
                                      #controller-dynamics-menu or the MIDI SysEx Editor; behind them the
                                      note display's lines, .editor-grid (key-editor.md), and the marker lines
  .controller-lanes-cursor            over the lanes' areas, with the .project-cursor (not in the in-place editor)
  .controller-lanes-footer            in an in-place editor a double click on the strip, not on its buttons,
                                      closes the editor (p. 1261, in-place-editor.md); its buttons are as high
                                      as it, 22 dp (#1774)
    #controller-lane-create           Create Controller Lane, menu #controller-create-menu: the lane types,
                                      named controllers and in Continuous Controllers those not hidden; Show Used
                                      Controllers, Show Velocity Lane Only, Show/Hide Controller Lanes
    #controller-lane-setup            Controller Lane Setup, menu #controller-setup-menu: the presets, Add
                                      Preset... (controller-lane-preset.rml), Set up Available
                                      Controllers... (midi.controllerSetup), Set up Dynamic Mapping...,
                                      Organize Presets...,
                                      Remove Preset
```

Every text the lanes show is the string table's (#52): the types the menus list and the names beside each lane's
value, a pitch or a controller's name among them, the headings of the lanes' menus and their items, the footer's two
buttons and the controls on the pitchbend, Dynamics and Articulations lanes with their tooltips. A controller's name, an
articulation's, a group's, a preset's and the symbols of dynamics events stay as they are, which `data-i18n-user` marks
for the pseudo-localization audit.

Code places and sizes the bars and steps in percent of their area; `resources/styles/controllerlanes.rcss` lays the
lanes out and the themes color them (`tools/skin/generate.py`), play probability and velocity variance bars dashed
(`lane-kind`, pp. 1169, 1171). A lane's value goes from 0 at its bottom to 1 at its top; the velocity variance's 0 is
in the middle, a program change's 0-1 is program 0-127. A poly pressure lane takes the pitch of the first selected
note when it's added, and the topmost one again whenever the selection changes to a note of another pitch (p. 1179);
the pitch menu beside a poly pressure lane's name shows another pitch's events on it (p. 1180). A lane shows the events
of every MIDI channel: painting and the line tool replace those of every channel in their range, and the new events get
the channel of the lane's first event there, or else of its first event in the part, or else channel 0. A muted
controller event's step is `.muted` (#2454): playback skips it, so the event before it keeps its value on through it to
the next event that plays, while the muted one keeps its own span, as a muted direction on the Articulations lane does
(#1799). The lane's value at the project cursor is that one, too.

| Tool | On a lane | Reference |
|---|---|---|
| Object Selection | A click selects a controller event, Shift or Ctrl (Cmd) and a click adds or removes it, a click beside the events deselects them; a drag moves the value of the event or bar pressed, and of all selected ones with a selected one; a drag from beside the events draws the selection rectangle, which opens the controller event editor (p. 1187) | pp. 1166, 1181, 1187 |
| Draw | Paints: on a note lane the notes from the cell of the quantize grid where it started to where it ended take the value painted there, on a controller lane an event at every length quantize step, replacing those there (with Snap off only where the mouse went); on a poly pressure lane Ctrl+Alt (Cmd+Opt) edits the lane's events instead: those painted over take the value painted there, and none is added or removed | pp. 1166, 1179-1180 |
| Erase | A click removes the controller event | |
| Mute | A click mutes or unmutes the controller event; a drag from beside the events draws the rectangle that toggles the mute of each event it encloses, the events of several parts in one undo step, and selects nothing | p. 1255 |
| Line | `controller.line` in its mode from where the drag started to where it ended, snapped to the quantize grid with Snap on; the grid is the period, the length quantize the density; on a note lane for the selected notes of the part, or all; Paint paints like the draw tool. The modifier keys held while the drag goes on shape the curve (p. 1186): Ctrl (Cmd) reverses the parabola or shifts a periodic curve's phase, Alt (Opt) moves the whole curve, Shift the parabola's exponent or a periodic curve's period (a multiple of the grid with Snap on), Shift+Ctrl the triangle's maximum or the square's pulse. A move that shapes the curve doesn't move the line's end, which the last plain move set, so that Alt moves the whole curve instead of changing its shape. A second click on the tool's button opens `#key-line-menu` with the modes | p. 1186 |

- **Snap** (pp. 1186, 1213): while the editor's Snap is off ([key-editor.md](key-editor.md)), painting makes events only
  where the mouse went, and lines, periods and rectangles don't snap. Ctrl (Cmd) at the press switches Snap over for the
  gesture; in the selection it only adds and removes events (`ControllerLanes::setSnap`).
- **Ramps** (pp. 1181-1182): a ramp event's line (`.controller-ramp`) goes from the event before it to the event,
  rotated to the slope, in the steps' colors; muted events get none and don't break the ramp. The Controller Lane Setup
  menu's Type of New Controller Events submenu checks Step or Ramp and sets `midi.newControllerEvents`, which
  `controller.add` applies to the events the tools draw. Between two curve-capable events on a controller lane, a handle
  (`.controller-curve-handle`) sits halfway between them and shows while the mouse is over it; double-clicking it
  toggles the later event's curve type between Step and Ramp with `controller.set`, one undo step "Change controllers".
  Only the object selection tool takes the handle's presses, so the other tools paint, draw and mute through it. The
  handle of a ramp sits on its curve, and dragging it up or down bends the ramp (p. 1182): the line and the handle show
  the bend while the drag goes on, as view state only, and on release `controller.set` with the `bend` that puts the
  curve's middle as far from where it was as the mouse went since the press (`midi::rampBend`), one undo step "Change
  controllers", back to a straight line at the middle; a click or double click on the handle, also a few pixels off its
  center, bends nothing; a bent ramp's line (`.controller-ramp`) is 16 pieces along the curve, and a drag of a step's
  handle, or of a ramp between equal values, changes nothing. The key editor's info line shows the selected event's
  Curve Type as a drop-down list of Step and Ramp; changing it sets the selected controller events that can curve,
  several at once in one undo step "Change controllers", and the field is unavailable for a type that cannot curve.
- **The pitchbend lane's semitones grid** (pp. 1173-1176): while the shown parts' track has Show Semitones Grid on,
  the lane's area shows a line at each semitone of its range, labelled with its value, the middle one stronger; the
  grid is the active part's track's, else the first part's. Beside the lane's name are Snap Pitchbend Events, which
  toggles the track's `snap` with `track.set` (activating it also activates `show`), and Set up Grid, which opens the
  Grid Settings pane (`pitchbend-grid-settings.rml`) filled from the track: Show Semitones Grid, Pitchbend Range: Up
  and Down, and Link; its OK sends the fields with `track.set`, with Link on a changed Down without the Up, which
  follows it. The grid is a visual help: changing it doesn't change
  the events' values, and Snap Pitchbend Events makes the tools' edits snap to it, which the engine does in
  `controller.add`, `controller.set` and `controller.line`.
- **The lane menus' rhombus** (pp. 1161-1162): in the lane, Create Controller Lane and context menus, a controller
  that has events in the parts shown has a rhombus before its name (`menuitem.has-events > svg.lane-events`), and so
  do the submenus' items that hold one, such as Continuous Controllers and its group of sixteen. Poly Pressure has it
  for events of any pitch.
- **The value at the project cursor** (p. 1166) shows below each lane's menu: that of the last note or event of the
  lane at or before the cursor, in the part there, none outside the parts, in the info line's units: velocities and
  programs 0-127, play probability and velocity variance in percent, pitchbend -8192 to 8191, registered and
  assignable controllers 0-16383, the others 0-127. It follows the project cursor (`transport.changed`), and while
  playing the playback position, in the editor window, the lower zone and the in-place editor.
- **The divider** between the note display and the lanes (p. 1158) is a drag element: a drag up makes the lane list
  higher, down lower, and on release `editor.set` keeps the height as the view's `lanesHeight`, which the list then
  has. A list that the divider sized takes the room it asks for (the editor gets `.lanes-sized`): the note display
  shrinks first and only then the lanes give way, so the divider can give the lanes more than 60 % of the editor
  (#2459). A drag keeps `lanesHeight` within what the editor can give (the editor's height less its rows above the note
  display, the lanes' footer and a minimum of 80 dp for the note display). The minimum holds after the drag too, as long
  as the editor has room for it and the footer: when the editor, the window or the lower zone is made lower, the lane
  list gets less than `lanesHeight` (`KeyEditor::fitLines` calls `ControllerLanes::fit` after each update), and its
  height is back to `lanesHeight` once the editor has the room again (#2749). Only in an editor too low for both does
  the note display give way, with the lane list at 1 dp as in a drag there, and the lanes' footer stays whole inside
  the editor. The stylesheet's height, without a divider drag,
  still gives way before the note display in a low editor (#1775).
- **Auto Select Controllers** is a button of the key editor's toolbar (`.key-input[setting=autoSelectControllers]`).
  Selected controller events move with the notes that the object selection tool moves (p. 1188).
- **The selection rectangle and the controller event editor** (p. 1187): with the Object Selection tool, a drag from
  beside the events on a controller lane draws a rectangle whose edges snap to the quantize grid with Snap on. On
  release it selects the lane's editable events inside it, by position in its horizontal span and value in its vertical
  one, and with any of them selected opens the controller event editor over the rectangle: a frame with the nine smart
  controls as handles, the upper left corner tilting the left part of the curve or, with Alt (Opt), compressing it
  toward the range's end, the upper right corner the right part the same way, the middle of the upper border scaling the
  curve vertically, the rest of the upper border moving it vertically, the lower border stretching it horizontally, and
  the middle of the right border scaling it around the center, relatively with Alt (Opt). A drag of a handle sends
  `controller.transform` for the selected events of the editor's range, one command per part in one undo step
  "Edit controller events", every part with the editor's whole range in its own ticks and one center, so that the
  curve goes on over the parts' border; the position modes also move the editor's range with the drag, Compress Left
  its start, Compress Right its end and Stretch both, so that the events they move stay inside it. The editor closes
  when a press lands outside it or the tool changes.
- **A right click below a lane's name** (p. 1261) opens `#controller-lane-context-menu` at the mouse: the lane types,
  named controllers and the Continuous Controllers to add a lane, Remove This Lane of the lane it opened for, and Cut,
  Copy, Paste and Paste at Origin (p. 1160) for the selected controller events, which paste on that lane at the project
  cursor, in the editable part there, or where they were copied from, and nothing without such a part; whatever was
  copied last pastes, so notes copied in the note display with Mod+C (`keyEditor.copy`, p. 1180) paste as modulation
  of the lane's controller. Cut, Copy and Paste show their keys.
- **Cut, Copy and Paste keys** (pp. 1160, 1180, 1189, #2866): a press on a lane of controller events, its area, name or
  header, gives it the keyboard focus, which `.focused` and the frame over it show, as on the Articulations lane
  ([articulation-maps.md](articulation-maps.md)). Mod+X, Mod+C and Mod+V (`keyEditor.cut`, `keyEditor.copy`,
  `keyEditor.paste`) and Edit > Cut, Copy and Paste of the menu bars then act as the lane's context menu does: Cut and
  Copy on the selected controller events, not the selected notes, and Paste on that lane at the project cursor. The
  lanes' root is the focus zone `controllerLanes` in the editor's zone `keyEditor`, which tells the lanes from the note
  display (`KeyEditor::cutSelected`). The lane keeps the keys while a menu is open, when its type changes, except to a
  note lane's, and when other lanes come or go. On a note lane, whose values are the notes', and on the Articulations
  lane, on which nothing pastes, the keys stay the notes'.
- **Delete and Backspace** (pp. 1139, 1289, #3004): `keyEditor.delete` and Edit > Delete of the menu bars remove the
  selected controller events of every part while a lane of controller events has the keyboard focus, in one undo step
  ("Remove controllers"), and the selected notes stay (`KeyEditor::removeSelected`, `ControllerLanes::removeSelected`).
  On the Articulations lane they remove its selected directions and attributes
  ([articulation-maps.md](articulation-maps.md)), on a note lane the selected notes.
- **Bars are thin**: a press on a note lane that misses a bar takes the note starting nearest in the grid cell.
- **Acoustic Feedback** (p. 1259): while the key editor's `acousticFeedback` is on, a value drag on the velocity lane
  plays the pressed note at its own velocity, then at that velocity moved by as far as the mouse went, which the
  release sets, again whenever that changes, and the draw tool the note it paints nearest to the mouse at the value
  under the mouse, until the release (`ControllerLanes::setFeedback`, which the key editor plays through
  its own feedback, [key-editor.md](key-editor.md)).
- **Gestures**: while a drag goes on the lanes hear the mouseup in every document of the window (on its context's root
  element, #864), so a drag released outside the lanes, also over a floating panel, ends there, with its effect at that
  point. A left press anywhere in the window while a drag goes on means its mouseup never came (released outside the
  window): the drag ends without its effect. Only the left button ends or cancels a drag.
- **Undo names** (#2106): a value drag or painting on a note lane, and adding or deleting Articulations lane attributes,
  use "Change notes" for one part or several. A controller value drag uses "Change controllers", painting controllers
  "Add controllers", the mute tool's click or rectangle "Change controllers", and the line tool "Draw controller line",
  also when events are removed first. Deleting only Articulations lane directions uses "Remove controllers"; deleting
  attributes together with directions uses "Change notes". Apply in a play probability or velocity variance lane's
  menu uses "Apply note modifiers", Reset "Change notes". A lone command still goes on its own; several go in one
  `history.transaction` named as the lone command's undo step, so a gesture keeps its name however many commands it
  sends.
- **Rendering**: `show` keeps the view and the parts it shows, not the whole project, and indexes the parts and the
  selection once, so each lane's items take a pass over the parts' notes or events.
- **SysEx and Dynamics lanes** (#737, pp. 1158, 1177-1178): their events have no value, so they are blocks as high as
  the lane, a SysEx message's with its bytes in hexadecimal and a dynamics event's with its symbol. The draw tool adds one
  at the quantize grid's position, a `mf` or an empty message, also inside the block of the event before; the object
  selection tool selects without dragging a value, its rectangle selects what starts in it and opens no controller
  event editor (p. 1187); erase and mute work as on the other lanes, the line tool does nothing. The triangle in a
  block's upper left corner opens the menu of symbols, or the MIDI SysEx Editor ([list-editor.md](list-editor.md)).
  The symbol chosen, the mouse wheel over an event, and the Up and Down keys with the lane focused, move an event
  through the list of symbols, with a selected one all selected ones by as many steps, each from its own symbol
  (`ControllerLanes::moveDynamics`). They go to the engine as steps (`controller.set`'s `dynamicsSteps`), so that quick
  turns of the wheel and a held key, which come faster than the project read, all count. Paste on these lanes takes only events of their type. The lane's Map button
  switches the track's mapping on and off; Set and Controller Lane Setup's Set up Dynamic Mapping open the Dynamics
  Mapping Setup (`dynamics-mapping.rml`), whose OK sends `track.set` in one undo step. The buttons are for the track of
  the active part, as the pitchbend lane's are.

## Not yet

A channel per lane (the reference manual pp. 1157-1188 has none: its lanes show the events of every channel, as ours
do). Recording stays plain control changes (p. 1159). The drum editor ([drum-editor.md](drum-editor.md)) and the
in-place editor ([in-place-editor.md](in-place-editor.md)) have the key editor's lanes.

## Checks

- `tests/controllerlanes_tests.cpp`: a ramp's `bend` on `controller.add` and `controller.set` (range, the types that
  can't curve, undo, saved with the project, kept by a step), the values playback adds above the straight line for a
  positive bend and below for a negative one on rising and falling ramps, and `midi::rampShare` and `midi::rampBend`;
  Merge MIDI in Loop (`tests/midifunctions_tests.cpp`) and MIDI file export (`tests/midifile_tests.cpp`) writing a
  bent ramp's values along its curve;
  a controller event's curve, from the user setting, `controller.add` and
  `controller.set`, its undo and redo, saved with the project for control changes, poly pressure and registered and
  assignable controllers, and playback adding the values of a ramp between two events for control changes, poly pressure
  and registered and assignable controllers while a step event adds none; play probability and velocity variance on
  `note.add` and `note.set`, their ranges and undo, saved and loaded; muted notes (`mute` on `note.add` and `note.set`)
  left out of playback, with undo, saved and loaded, and `note.apply` keeping a muted note of probability 1, still
  muted; playback leaving out notes of probability 0, about half of those of 0.5 on each pass and the same ones for the
  same pass, velocities varied within the variance up and down; the draws anew on each cycle pass in playback, also the
  same passes after stopping and starting again; `note.apply` keeping pass 0's choices and writing the played
  velocities, for named notes, with undo; `controller.line`'s line, parabola (and reversed), sine, triangle and square
  on a controller lane, replacing only that lane's events in the range, a program change lane, its errors; its modifier
  keys' `exponent`, `phase`, `offset` and `pulse` shaping the parabola and the periodic curves, clamped to the lane's
  range, and their refusals; on note lanes for velocities, off velocities, probabilities and variances, named notes and
  undo; events it draws playing back through `midi.capture`; the lane clipboard: `controller.copy`, `controller.cut` and
  `controller.paste`'s paste at a position and at origin, between CC lanes, onto pitchbend and program lanes, with a
  channel of the lane's, replacing the lane's events in the pasted span, one undo step, and their refusals;
  `controller.paste` into the part at the project cursor; one `controller.cut` over two parts, and pasting at origin
  after the source part moved or was removed; `note.copy` and pasting the notes as modulation, also what `range.copy`
  copied; `controller.line` refusing positions at or past the part's end, also on a linear track, and lines of more than
  65536 events; `controller.transform`'s nine smart controls over a range's events, on a program change lane, one undo
  step, and their refusals; `controller.transform` over two adjacent parts with the whole range per part, one center
  given, and a named event outside the range refused; `note.apply` in a shared copy; the views' lanes, `showLanes`,
  `lanesHeight`, `controllerSelection` and Auto Select Controllers; `soundSlotsLane` and `collapsedGroups`; the track's
  `pitchbendGrid` through `track.set` (the defaults, Link mirroring a range given alone, activating `snap` also
  activating `show`, and the refusals, a Down of 0 or 1 too), saved and loaded with the project; Snap Pitchbend Events
  snapping `controller.add`, `controller.set` and `controller.line`'s pitchbend values to the grid's semitone lines, an
  event `controller.set` makes a pitchbend one, their asymmetric ranges, not a `controller.set` of the position alone,
  not `controller.transform` and not other controllers' events; a poly pressure ramp sending nothing in the gap between
  notes of its pitch (#2550).
- `tests/controllerlanes_ui_tests.cpp` drives the app with `ui::Automation`, and audits the lanes' names, their
  headers' controls, the footer's buttons and every lane menu in pseudo mode: the lane-type buttons inside their
  headers and the footer's buttons inside the footer in every theme, also with the keyboard focus' frame; Mod+X, Mod+C
  and Mod+V and the Edit menu's items on the lane with the keyboard focus, in the editor window and the lower zone, as
  modulation for notes, not on a note lane, after its type changed, also to a note lane's, and another lane went, and
  after a press on a button in a lane's header; Delete, Backspace and Edit > Delete there removing the selected events
  of two parts in one undo step, not the selected note or the project window's selected part, range or marker, and in
  the note display the note, the item disabled with nothing selected (#3004); velocity bars at their notes, dragged, painted and drawn with the line
  tool; a lane from the Create Controller Lane menu, events drawn, painted, selected, dragged and erased; a muted
  event's `.muted` step and the value before it drawn on through
  it to the next event that plays, and the mute tool's click and rectangle toggling the events of two parts in one undo
  step (#2454); the line tool's line, also with Quantize Link on the 1/4 grid (#832), square, parabola, sine, triangle
  and Paint modes from its menu, which shows only after the second click; the line tool's modifier keys held during its
  drag shaping the curve on the lane: Ctrl (Cmd) reversing the parabola or shifting a periodic curve's phase, Alt (Opt)
  moving the whole curve, Shift the parabola's exponent or a periodic curve's period, Shift+Ctrl the square's pulse; the
  key editor's info line showing the selected controller event's Type, Start, Value, Channel and Curve Type, and the
  note's fields again when a note is selected last; the Curve Type drop-down list setting the curve type of several
  selected controller events in one undo step, dragging the handle on a ramp up, down and back to the middle bending it
  into a curve drawn in pieces, its line and handle following the drag before the release without an undo step, and a
  step's handle refusing the drag, double-clicking the handle between two events toggling it on a modulation and a poly
  pressure lane, and the draw tool painting through the handle; the Controller Lane Setup menu's Type of New
  Controller Events setting and the line a ramp event draws; Ctrl painting only where the mouse went; poly pressure
  lanes taking the selected note's pitch (with two notes selected, a new lane and the topmost one taking the first
  selected note's pitch, in either order, #864) and program change lanes; the poly pressure pitch menu's pitches and
  choice, the topmost poly pressure lane following a newly selected note, and Ctrl+Alt with the draw tool editing that
  pitch's events; Show Used Controllers, a lane's type, Select All Events on Lane, Remove This Lane, play probability drawn,
  applied and reset, Apply and Reset MIDI Velocity Variance over two parts as one undo step, Show/Hide and Show Velocity
  Lane Only; a right click below a lane's name adding a lane and removing that one, and its Cut, Copy, Paste and Paste
  at Origin on the selected events of two parts, the keys it shows, pasting nothing where only another track has a part
  at the project cursor, and pasting notes copied with Mod+C in the note display as modulation; the line tool and
  painting on a lane whose events are on another channel; drags released outside the lanes and over another document
  of the window, and never released (#864); a right release and press during a value drag ending nothing; the line
  tool released left of the part and over the toolbar; a value drag over the selected notes of two
  parts as one undo step; a selection rectangle on a lane selecting the events inside it and opening the controller
  event editor, its smart controls' handle drags (also with Alt) editing the events as one undo step each, a control
  after a stretch still reaching the event the stretch moved, Shift and a click beside the events keeping the selection,
  and a click beside them deselecting them without an editor; the same undo names over one part and two for value drags
  and painting on all four note lanes, controller value drags, adding attributes and deleting attributes, directions or
  both on the Articulations lane, and controller painting and lines with and without events to replace; a poly pressure
  lane with two selected notes; with Acoustic Feedback, a velocity drag playing its note at the velocity pressed and
  then at the one it sets, the draw tool the note it paints, and nothing with it off; Auto Select Controllers with a
  note moved; a preset saved with Add Preset, loaded, removed with Remove Preset, renamed and deleted with Organize
  Presets; events drawn on a lane playing back; a step that another event now starts with losing its width (#1580);
  hidden controllers leaving the lane menus, also a group of sixteen and Continuous Controllers with all theirs hidden,
  and the MIDI Controller Setup dialog's Add >>, << Remove, Search, Cancel and OK; the pitchbend lane's semitone grid
  lines with their labels and heights, the lane's Snap Pitchbend Events and Set up Grid buttons, the Grid Settings pane
  filled from the track and its OK sending `track.set`, also a Down changed with Link on, and the draw tool's events on
  the lane snapping to the grid with Snap on and staying where painted with it off; the lane menus' rhombus for the
  controllers with events and their submenus, each lane's value at the project cursor as it moves, and a drag of the
  divider sizing the lanes, kept as `lanesHeight`; a press on a program change lane's top pixel row reaching the lane, not the
  note display above it, at seven UI scales (#864). `tests/settings_tests.cpp`: the range of `ui.hiddenControllers`.
  `tests/uithemes_tests.cpp`: every theme draws play probability and velocity variance bars dashed.
  `tests/theme_tests.cpp`: every theme draws the pitchbend lane's middle semitone line stronger than the others.
- `tests/parametercontrollers_tests.cpp`: registered and assignable controller events and their numbers, saved with the
  project, rendered as one event each (that they play as parameter number and data entry, through the MIDI effects, the
  sends and a chase, is tested in `tests/midieffects_tests.cpp`), exported as parameter number and data entry, shown and
  drawn on their lanes, copied and pasted, and `ui.parameterControllers`, also with Lua's empty tables. `tests/controllerlanes_ui_tests.cpp`: the MIDI Controller
  Setup's tree with registered and assignable controllers, Expand All and Collapse All, and their lanes.
  `tests/midi_tests.cpp`: a jump not chasing data entry and the parameter numbers. `tests/midifunctions_tests.cpp`:
  Merge MIDI in Loop chasing each registered and assignable controller by its number, writing a ramp's values from the
  last event that plays, not a muted one, writing the values of poly pressure and parameter controller ramps, and
  leaving poly pressure ramp values in the gap between notes of its pitch out (#2550). `tests/midifileimport_tests.cpp`:
  parameter number and data entry read as registered and assignable controllers, an LSB alone, and those that stay
  control changes. `tests/midifile_tests.cpp`: MIDI file export writing the values of controller, poly pressure and
  parameter controller ramps, and leaving poly pressure ramp values in the gap between notes of its pitch out (#2550).
  `tests/midirecording_tests.cpp`: recorded controllers taking Type of New Controller Events, with CC 0, 32, 64, 98 to
  101 and 120 to 122 kept as steps. `tests/settings_tests.cpp`: the range of `midi.newControllerEvents`.
- Dynamics and SysEx (#737): `tests/controllerlanes_tests.cpp` checks the symbols as controller events, saved with the
  project and refused when unknown; the mapping's fields, undo and ranges and `dynamics.levels`; what a mapping plays,
  off and on: velocities, control changes on the notes' channels, a muted symbol and the notes' volume expression;
  Merge MIDI in Loop and MIDI file export writing the same; and pasting on the two lanes.
  `tests/controllerlanes_ui_tests.cpp` draws symbols and messages, changes symbols with the menu, the keys and the wheel, and drives the Dynamics Mapping
  Setup and the MIDI SysEx Editor from the lanes.
