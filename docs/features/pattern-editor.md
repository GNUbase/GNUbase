# Pattern editor

The pattern editor (#181, reference manual pp. 895-937): patterns of steps on step lanes, in drum mode a lane per drum
sound and in melodic mode a lane per pitch, which pattern events play over and over. It is one of the MIDI editors'
contents ([midi-editors.md](midi-editors.md)).

## In the engine

**Patterns** (`src/engine/midi/patterns.h`) are part of the project (`Project::patterns`): `project.get` lists them as
`patterns`, they are saved in the project's GNUbase entry, and changing them is an undo step. Each belongs to a MIDI or
instrument track, whose pattern management lists it.

| Pattern field | What it is | Reference |
|---|---|---|
| `name` | Pattern 1, Pattern 2 and so on | p. 899 |
| `mode` | `drum`, `mono` or `poly`: drum mode, or melodic mode with one step at a time or chords | pp. 896, 906, 913 |
| `length` | Number of Steps, 1-128 (16) | p. 898 |
| `resolution` | Step Resolution, a note value up to 1/64 with triplets and dotted (1/16) | p. 898 |
| `direction` | Pattern Play Direction: `forward`, `backward` or `alternating` | p. 898 |
| `swing` | Pattern Swing, -1 to 1: every second step moves by that many half steps | p. 899 |
| `lanes` | The step lanes, one per pitch, below | pp. 904, 921 |

| Lane field | What it is | Reference |
|---|---|---|
| `pitch`, `name` | Select Pitch, and the lane's name (drum mode) | pp. 904, 921 |
| `mute`, `solo` | The lane doesn't play; only soloed lanes play | p. 921 |
| `length`, `resolution`, `direction` | The lane's own Number of Steps, Step Resolution and Play Direction; 0, `null` and `forward` follow the pattern's. In mono mode they are the pattern's | pp. 904, 922 |
| `swing`, `offset` | Swing added to the pattern's, and the whole lane moved by -1 to 1 steps | p. 906 |
| `steps` | `{index, length, velocity, repeats, offset, probability, velocityVariance, gate}`: where it starts, the steps tied to it, and the parameter lane's values (Velocity 1-127, Repeats 1-10, Offset -0.5 to 0.5 steps, Probability, Velocity Variance, Gate) | pp. 927, 929 |

| Command | What it does | Reference |
|---|---|---|
| `pattern.add` | New Pattern of a track (drum mode with a kick, a snare and closed and open hi-hats, named after the track's drum map; on a drum track a lane per pad that plays, named after the pad, [drum-track.md](drum-track.md)), or Duplicate Pattern (`copy`); with `part` the part plays it | p. 899 |
| `pattern.set` | Changes a pattern; `lanes` replaces the whole list. A shorter `length` without `lanes` drops the steps that no longer fit on the lanes that follow it and ends their ties at the end | pp. 897-929 |
| `pattern.generate` | Generators and Nudge: `generator` `every`, `euclidean`, `nudge`, `randomize`, `shape`, `variation`, `density` or `voices`, on `lane` or the `selection` given, with `seed` for repeatable random ones; one undo step | pp. 905-912 |
| `pattern.randomizeParameter` | Randomize Parameter: `parameter` (`velocity`, `repeats`, `offset`, `probability`, `velocityVariance` or `gate`) of the selected steps or the lane's steps, each random between `minimum` and `maximum`; `seed` repeats it; one undo step | p. 929 |
| `pattern.remove` | Removes a pattern and its pattern events | p. 899 |
| `pattern.convert` | Convert Pattern Event to MIDI Part | p. 937 |
| `pattern.export` | Save Preset: the track's patterns as a pattern preset file (`.patternpreset`, JSON) | p. 932 |
| `pattern.import` | Load Preset: a preset's patterns become new patterns of the track | p. 933 |
| `midiPart.add pattern`, `midiPart.set pattern` | Makes a MIDI part a pattern event of that pattern, 0 an ordinary part | pp. 934-935 |
| `track.set eventType`, `midiPart.add byEventType` | A MIDI or instrument track's Event Type, `midiPart` (the default) or `pattern` (also `track.add`'s, `sampler.create`'s and `drum.create`'s, saved with the project); with `byEventType` a part added without `pattern` on a track of pattern events is a pattern event of the track's first pattern, or of a new one when it has none, in the same undo step (#1122) | pp. 142-149, 251, 934 |

They emit `pattern.added`, `pattern.changed` and `pattern.removed` with the pattern (its id for removed).

The descriptions of `pattern.set` and `pattern.add` warn that a shorter `length` without `lanes` drops steps beyond it
on lanes that follow the pattern's length and cuts their ties at the new end; for `pattern.add` this applies to `copy`.
MCP tools and the Lua API reference include these descriptions.

- **Mode switches** (p. 913): between drum and melodic mode the pattern is cleared; from poly to mono mode the lowest
  step at each position stays and the lanes' own settings go; mono to poly changes nothing. In mono mode a step can't
  overlap another, ties included.
- **Generators** (`pattern.generate`, pp. 905-912): `every` (Add Every Nth Step) overwrites the lane with steps every
  `every` positions; `euclidean` distributes `pulses` (capped at the lane's length) evenly over the lane from
  `rotation`, or with no `pulses` rotates the lane's existing steps by `rotation` (-127 to 127, negative backward);
  `nudge` moves steps left or right by `by`, wrapping around, and replaces steps at the destinations (in mono mode all
  steps move together); drum `randomize` adds random steps on the lane with `density` 0-1 and an `instrument`, whose
  density scale varies by sound; melodic `randomize` generates a line over the pattern of length `length` with
  `density`, `ties` 0-1 choosing `tieMin` or `tieMax` step lengths (capped at the pattern's length, `tieMin` at
  `tieMax`), `repeats` 0-1 for repeating the previous pitch and `jumps` semitones around `pitch`; `shape` writes a
  predefined contour (`up`, `down`, `upDown`, `downUp`, `zigzag`, `steps`, `peak`, `valley`) of `stepAmount` steps from
  `pitch` with `pitchSpread` semitones between contour steps; `variation` moves steps' pitches by up to `amount` * 12
  semitones, keeping their timing and parameters; `density` -1 to 1 removes steps (negative) or adds them at free cells
  (positive), keeping the kept steps' parameters; `voices` adds up to four harmonic voices in poly mode, diatonic thirds
  above the highest step at each position, inheriting its parameters, or with `action` `remove` removes the highest
  voice. A `selection` of `{pitch, index}` steps limits `shape`, `variation`, `voices`, `nudge`, `randomize` and
  `density` to those steps: `shape` applies to the range from the first to the last selected step, drum `randomize`
  re-rolls only the selected steps, melodic `randomize` regenerates them in place, and `density` removes only selected
  steps and adds only on the selected lanes between their selected steps. The result's `selection` gives the new places
  of the selected steps. In melodic mode lanes without steps go. `seed` makes the random generators repeatable, and
  `dsp::Random` gives the same steps with a seed on every platform. `pattern.set` and the generators keep the pattern
  valid and refuse what it can't have.
- **Step input** (p. 920): in the pattern editor's view (`editor.set` `stepInput`) `stepPosition` is the step input
  cursor's step index on the pattern; `editor.input` adds the notes at it as steps (a lane per pitch in poly mode, only
  the lowest note in mono mode), `steps` ties a step that many cells longer, and the cursor moves on by the step's
  length, wrapping around the pattern; `editor.step` moves the cursor a cell left or right, wrapping. A cursor left
  beyond the pattern by a shorter Number of Steps wraps in `editor.input`, and a content that becomes the pattern starts
  it at the first step, not at the key editor's ticks. Its Delete and Shift+Left/Right keys, which clear the position or
  the next or previous one from all lanes, are the editor's (`pattern.set`).
- **Pattern events** are MIDI parts with a `pattern`: they play it from their start over and over instead of their own
  notes, each lane looping on its own length and resolution. Every change of the pattern is in its events at once. They
  move, copy, split, resize and undo as parts do (#1040): their `patternOffset` (`project.get`) is how many ticks of the
  pattern went before their start, so the pieces of a split, and a start sized later or earlier, continue the pattern
  instead of starting it again; another pattern, or none, starts from the part's start again (#1091). Glued to the
  pieces that continue it, a pattern event stays one; glued to anything else, the pattern events' steps become notes of
  the glued ordinary part, as they played.
- **Other tracks** (pp. 936-937): a pattern event copied or moved to another track, or on a duplicated track, plays a
  copy of its pattern on its own track, whose pattern management lists it (`midi::adoptPatterns` after every edit). A
  track without pattern events of its own gets copies of all the patterns of the event's track, one with pattern events
  only the event's pattern; a copy the track has already, made from that pattern and unchanged since, plays it again
  instead of another one (#1091). An equal pattern that isn't its copy doesn't count (#1202): equal patterns of the
  event's track each get a copy, and a track's own pattern doesn't play events copied there. Which pattern a copy was
  made from isn't saved, so in a loaded project the next copy is a new one. `midiPart.add` and `midiPart.set` return the
  part with the copy. Duplicate Track copies all of the track's patterns, those no event plays too, and the pattern
  events of all its versions play the copies (#1202). Removing a track removes its patterns. Moved back to the track it
  came from, a pattern event plays the pattern its copy was made from again, as long as neither changed since (#1347).
  Track export and import bring the tracks' patterns with their events, with new ids, which the pattern events of all
  their versions play; imported onto a track, the patterns become that track's (#1347). Track presets keep the sound
  only and bring none (pp. 238-240).
- **MIDI functions** read what a pattern event plays (`midi::playedNotes`): Merge, Dissolve Part and Bounce make notes
  of its steps. The functions that change notes (`midi.transpose` and the others) leave pattern events, whose steps
  the pattern editor edits, as they are; the controller functions (`midi.deleteControllers`,
  `midi.deleteContinuousControllers`, `midi.thinOut`) change their controllers, which play (#1091).
- **Playback** (`midi::patternNotes`, `src/engine/document/rendersnapshot.cpp`): each step plays a note of its lane's
  pitch from its position, as long as it and its ties times the gate, its repeats as that many sub-steps; backward a
  step plays where its last tied step is forward. The sub-steps of a tie that wraps past the lane's end play at the
  start of the next cycle, in a piece after a split too. Swing moves every second step, the step's and the lane's
  offsets move it by parts of a step: a step that a negative offset moves before the event's start plays at its start
  when the pattern starts with the event, and a step of the repeat after the event's end that it moves before the end
  plays. Probability and velocity variance are the notes' (#128), with their own chance in every repeat of the pattern.
  The notes then play as a part's do: through the track's drum map, articulation map and MIDI modifiers.

## In the UI

The pattern editor is `ui::PatternEditor` (`src/ui/patterneditor.h`): `ui::MidiEditor` makes it while the view's
content is `pattern`, which a closed editor opens with when its first part is a pattern event. It shows the active
part's pattern.

In the project window, the parts that the draw tool draws and a double click adds on a track whose Event Type is
Pattern Event are pattern events (`midiPart.add byEventType`, p. 251); the Add Track dialog's Instrument, Sampler, Drum
and MIDI pages set the Event Type ([add-track.md](add-track.md)).

```
.pattern-editor
  .toolbar.pattern-editor-toolbar
    #pattern-select                 Pattern Management: the pattern's name, menu #pattern-menu
    button.pattern-mode[pattern-mode=drum|mono|poly]     .checked for the pattern's
    button.pattern-tool[pattern-tool=select|draw]        Step Selection and Draw, .checked
    #pattern-inspector-toggle       Show/Hide Step Lane Inspector, .checked while the inspector shows
    #pattern-step-input              Step Input, melodic mode, .checked while it is on
    #pattern-length, #pattern-resolution, #pattern-direction   menus #pattern-length-menu, #pattern-resolution-menu,
                                    #pattern-direction-menu
    #pattern-double-length, #pattern-double-resolution, #pattern-tie, #pattern-split
    #pattern-add-lane, #pattern-remove-lane              drum mode
  .pattern-editor-main
    .pattern-inspector              the Inspector; .hidden when the toolbar button hides it
      .inspector-section[section]   section-header opens and closes it, .collapsed
        button[pattern-generator=every|euclidean|nudge|randomize|shape|variation|density|voices]
        valuefield[pattern-setting], select[pattern-setting=instrument], slider[pattern-setting=variation]
        button[pattern-generator=shape][shape], button[pattern-generator=voices][action=add|remove]
        button[pattern-edit=tie|split|legato|removeLegato|doubleResolution|doubleLength]   melodic mode
    .pattern-editor-content
      .pattern-editor-body
        .pattern-lane[pitch][contextmenu=pattern-lane-menu]   a step lane; .selected for the parameter lane's,
                                        .renaming while its name field is open
          .pattern-lane-controls        button.pattern-lane-mute, button.pattern-lane-solo (.checked),
                                        .pattern-lane-name, input.pattern-lane-name-field
          .pattern-lane-steps           a .pattern-step[index] per step: .on where a step starts, .tied where its ties
                                        are, .selected, .beat every fourth, .step-input at the step input cursor;
                                        contextmenu="pattern-step-menu"
      .pattern-parameter-lane
        button.pattern-parameter[parameter=velocity|repeats|offset|probability|velocityVariance|gate]   .checked
        valuefield[pattern-randomize=minimum|maximum], #pattern-randomize-parameter
        .pattern-bars                   a .pattern-bar-cell[index] per step of the selected lane, a .pattern-bar for
                                        each step, as high as its value
.pattern-editor-empty               instead, for a part without a pattern: #pattern-new-drum, #pattern-new-melodic
#pattern-menu                       menuitem[pattern-id] for the track's patterns, [checked] for the part's;
                                    menuitem[pattern-action=new|duplicate|remove|convert]
#pattern-lane-menu, #pattern-step-menu   the step lane's and step's context menus: menuitem[pattern-context=...]
```

- **Step display.** Drum mode shows the lanes in their order, named after their sound; melodic mode a row per pitch
  from C2 to C4 and the lanes' pitches, and adding a step to a pitch without a lane adds its lane. A lane of its own
  length has that many cells.
- **Draw tool** (p. 923): a click adds a step, or removes the one clicked; a drag to the right adds (or removes) more.
  A click on a step's end without a drag removes the step too, also where narrow cells make the whole cell the tie
  handle. In mono mode a step replaces the one at its position on another lane (p. 913); on a tie, the tied steps move
  to the new pitch from the position clicked, all of them at the tie's start.
- **Step selection tool** (pp. 924-926): a click selects a step, with Shift more, with Ctrl (Cmd) one on or off; a
  click on an empty cell deselects; a plain click on one of several selected steps selects only that one when the mouse
  moves nowhere; a double click adds or removes a step; Ctrl (Cmd)-A selects all steps and Ctrl (Cmd)-Shift-A drops the
  selection; Delete, Backspace and Edit > Delete delete the selected steps; Alt draws as the draw tool does. A drag of
  a selected step moves the selected steps by the cells dragged, with Alt held during the drag it copies them instead
  (in mono mode horizontally only), also when Alt goes down or up after the last mouse move (p. 926). In drum mode the
  drag moves the steps by the lanes' rows and leaves out the steps that would end beyond the last row. Ctrl (Cmd)-C,
  -X, -V and -D, the Edit menu's Cut, Copy, Paste, Duplicate, Select All and Select None and their keys act on the
  pattern editor while it has the focus: cut and copy the selected steps, paste at the selected step and duplicate the
  selected steps right after their span, the last step's ties included (p. 926). One helper places the steps of moves,
  pastes, duplicates and Copy Steps to Lane: the index wraps with the lane's length or is left out, the length is
  capped at the lane's, and the steps the cells cover go, on every lane in mono mode. The selection loses the steps
  the pattern shown no longer has, after a mode switch, a shorter Number of Steps, an undo or a script (#1615), and
  another pattern or part shown starts without one (#1693).
- **Ties** (pp. 927-928): at a step's end with the draw tool, or with the step selection tool and Alt, the pointer is a
  double arrow and a drag ties the cells the mouse covers into the step: dragging left of the step's start leaves it
  one cell, and past the pattern's end the tie wraps around it and ties the steps there into it. Over a tie's grid line
  the pointer is the scissors and a click cuts the tie into two steps; with the selection tool and Alt the selected
  steps' ties are cut at that line when the clicked tie's step is among them, otherwise only the clicked one is. Tie
  and Split remain on the toolbar and in the Inspector's Edit section.
- **Legato** (pp. 903, 909): Apply Legato makes every selected step, or every step, extend to the next step, wrapping
  around the pattern: in mono mode and on lanes that follow the pattern's length and resolution the next step is on
  any lane that follows it, on a lane of its own length or resolution the next step of that lane. Remove Legato sets
  their lengths back to one.
- **Step input** (p. 920): in melodic mode `#pattern-step-input` toggles the engine view's `stepInput`; the cursor's
  cells have `.step-input`, framed by the themes. `editor.input` and `editor.step` insert the steps at the cursor and
  move it; a click in the steps moves the cursor there, Right and Left Arrow move it a cell (wrapping), Delete clears
  all steps at it and Shift+Right/Left clears the next or previous column and moves there. These keys are the pattern
  editor's only while it has the keyboard focus, as the key editor's step keys are. A shorter Number of Steps wraps a
  cursor beyond the pattern into it.
- **Context menu** (pp. 901-904): right click on a step lane opens `#pattern-lane-menu`, on a step (or empty cell)
  `#pattern-step-menu`, which has the same options except the lane control ones; the menus are filled on the right
  click only. A right click on a step selects it and its lane. Tool options switch the tool; Step Lane Options copy the
  selected steps or else the lane's to another lane (drum and poly mode, the steps that fit its length), double the
  lane's resolution, length and steps (drum and poly mode), remove the lane (drum mode) and remove its steps; Pattern
  Options double the pattern's resolution or length and remove all steps; Step Selection Options cut, copy, paste at
  the cell clicked, delete and duplicate; Edit Options tie, split, apply and remove legato; Lane Control Options rename
  the lane in place (drum mode only, whose lanes have a name field; Enter keeps, Escape cancels, and a lane without a
  name keeps it empty without a name typed) and sort the lanes by pitch.
- **Edit functions** (pp. 903, 910): Tie joins adjacent steps, Split cuts tied steps into single ones, of the selected
  steps or else of all; Double Length repeats the steps of the lanes that follow the pattern's length, Double
  Resolution doubles the steps' indexes and lengths of the lanes that follow its resolution, and the lengths of those
  of their own length, so that every lane plays as before: one that can't double keeps the resolution it had as its
  own, and lanes of their own length (Double Length) or resolution (Double Resolution) stay as they are; one of its
  own resolution that follows the pattern's length gets the length it had as its own. The selected steps that Double
  Resolution moves stay selected where they go (#1693); its undo, or any other Step Resolution than the toolbar's,
  clears the selection, since the steps move back without it (#1753).
- **Parameter lane** (pp. 928-929): a click or drag in it sets the chosen parameter of the selected lane's steps, as
  high as the mouse is. Its Randomize Parameter fields hold the minimum and maximum of the chosen parameter (not saved,
  reset at restart) and `#pattern-randomize-parameter` sends `pattern.randomizeParameter` for the selected steps or the
  lane; a value outside the parameter's range or below the other bound clamps.
- **Inspector** (pp. 905-912): the selected lane's generator controls in Generate Steps (drum and poly melodic mode)
  or Lane Controls (poly melodic mode): Add Every 2nd, 3rd and 4th Step, Nudge Left and Right, and Euclidean pulses and
  rotation. Drum mode adds Randomization with Density, Select Instrument and Randomize. Melodic mode adds Shapes with
  Step Amount, Pitch Spread and the eight shape buttons; Randomization with Ties, Tie Range, Repeats, Jumps and
  Randomize; Edit in melodic mode with Tie, Split, Apply Legato, Remove Legato, Double Step Resolution and Double
  Length; Voices in poly mode (Add Voice and Remove Highest Voice); Variation with its Amount slider and Vary; and
  Density with its amount and Apply. The controls send `pattern.generate` with the selected lane, or the selected steps
  for the functions that apply to them (p. 923), and the engine's pattern shows when it answers; a gesture is not
  needed. Rotation sends `rotation` without `pulses`, by the change of its value, so it rotates a lane's steps when it
  has them and only sets the start of pulsing while it is empty; a value field's change is a `history.transaction` of
  the field's gesture, so wheel turns and held arrow keys are one undo step. The generators wait for their answer as a
  mode switch does, taking the pattern it returns, and a field change while one is out goes after it. The inspector is
  built anew only when the mode changes and otherwise keeps its scroll position, focus and closed sections, its fields
  updated in place. The section headers close and open their sections.
- A gesture edits a copy of the pattern and changes only the steps' classes while it goes on, so that its mouseup
  reaches the elements it started on; it ends with one `pattern.set` in a `history.transaction`, one undo step. A
  project change that comes while it goes on (a script's, an MCP client's, an undo) shows when it ends, without dropping
  what it changed: its `pattern.set` sends the lanes it edited and the others as the engine has them then (#1091); if
  the engine refuses its `pattern.set`, the engine's pattern shows again. A project read before the last `pattern.set`
  was answered (a `project.get` answered before it, or the project the editor has with a newer view) doesn't have its
  lanes yet: the editor shows, and the next gesture sends, the lanes it sent instead of that project's (#1202). Double
  Length and Double Resolution send theirs the same way, an undo step each (#1347), and a gesture right after them keeps
  the length and resolution they sent while that project shows (#1410). The mode buttons and the toolbar's menus send a
  `pattern.set` without lanes. A mode switch changes the lanes in the engine (between drum and melodic mode it clears
  them, to mono mode it keeps one step at each position), and so does a shorter Number of Steps, which drops steps:
  after those the editor takes no edit of the lanes until the answer (no gesture, double click, Delete, mute, solo, lane
  or edit function), and shows the pattern it returns until a project read after it comes (#1410); a project read
  before it that comes while it is out shows as it is (#1532). `ui::MidiEditor` tells it when it read the project
  (`EngineBinding::handed`).
- **Commands** (Edit menu, `app::AppUi`): `editor.openPattern` (Open Pattern Editor) opens the selected MIDI parts in
  the editor window's pattern editor; `pattern.loadPreset` and `pattern.savePreset` (Load and Save Pattern Preset...)
  load a preset into, and save the patterns of, the editor's active track through the OS's file dialogs. Edit > Cut,
  Copy, Paste, Duplicate, Select All, Select None and Delete act on the focused pattern editor's steps, like the
  pattern editor's own keys, and on the project window's events otherwise.

`resources/styles/patterneditor.rcss` lays the lanes and the parameter lane out; the themes color the steps and bars
(`tools/skin/generate.py`).

## Not yet

Play with Project and patterns without pattern events; overlapping pattern events playing only the topmost (p. 935); the
mode-switching rules and the drum lanes matched from top to bottom for pattern events copied to a track whose pattern
events are in another mode (p. 937); the pattern events' menu in the event display and Drag Pattern to Project; the
Inspector's Event Type (pp. 173-178); the Inspector's other sections (Select Pitch, Preview, the lane's own Number of
Steps, Step Resolution, Play Direction, Swing and Offset); the selection rectangle, Shift+double click for the
following steps, tied steps with the draw tool and Alt, editing several ties at once and from a step's start, editing
a parameter of all selected steps and Setup Lane Controls (pp. 924-928); the scale, pitch range and chord lane sections
of melodic mode and the chord lane's notes mode for the generators; Acoustic Feedback; Randomize Parameter's parameters
beyond the six (automation, MIDI controllers) and Add Parameter; Auto-Scroll and the playback cursor; the colors menu;
confirmation dialogs for mode switches that lose steps; the reference's own pattern bank files; the notes of pattern
events in MIDI file export and in the DAWproject content that other applications read, which have the parts' own
notes.

## Checks

- `tests/patterns_tests.cpp`: new, melodic and duplicated patterns, a part becoming a pattern event, steps with their
  parameters and every check, undo, removing a pattern with its events; mode switches; rendered playback of steps, ties,
  repeats, gate, offsets, swing, the play directions, a lane's own length and resolution, mute, solo, longer and muted
  events; split, sized and glued pattern events continuing their pattern, glued to ordinary parts, negative offsets at
  the event's edges; Bounce, Dissolve Part, Merge and the other functions on pattern events; pattern events copied and
  moved to other tracks, copied again, equal patterns that aren't copies, moved there and back, Duplicate Track with
  patterns no event plays and other versions, and removing a track; track export and import with patterns, onto a track
  too; the pattern offset after a change of pattern; a split's pieces against the whole event for a wrapping tie; the
  controller functions on pattern events; probability per repeat; Convert Pattern Event to MIDI Part; presets saved and
  loaded, with errors; the project file; the pattern editor content; the Event Type: `midiPart.add byEventType` with a
  new and with the track's first pattern and its undo, the refusals on other track types, `sampler.create` and
  `drum.create` with it, and the project file; `pattern.generate`: Add Every, Euclidean with and without pulses, its
  rotation's direction and the pulse cap, Nudge with its wrap, drum Randomization with its instrument and density,
  Shapes in synthetic and selected ranges, melodic Randomization with ties and a seed, Variation, Voices adding and
  removing with its poly check, Density adding and removing with parameters kept, selections across lanes with
  randomize, density, nudge, variation and their returned places, tie lengths capped, and one undo step each;
  `pattern.randomizeParameter` with its range, selection and seed; step input into a pattern through `editor.input` and
  `editor.step` at its cursor, with a tie, a chord, mono mode and wrapping.
- `tests/eventediting_tests.cpp` double-clicks a pattern event onto a track whose Event Type is Pattern Event.
  - `tests/patterneditor_ui_tests.cpp` drives the app with `ui::Automation`: the lanes of a drum pattern, the draw
  tool's click and drag with undo, a drag that the project changes under, on its lane and another, and one that is
  refused, a project read before the last `pattern.set` shown with and without a gesture going on, mono mode over a tie,
  Double Resolution and Double Length with lanes of their own length and resolution, a gesture right after Double
  Length, a mode switch and a shorter Number of Steps with a project read before them, a click on a step right after a
  mode switch and a shorter Number of Steps, a mute, a double click, Delete and a project read before it while a mode
  switch is out, a selection whose steps a script or a mode switch took, one that doesn't go along to another pattern or
  another part of the same pattern, one that Double Resolution moves and its undo clears, one that the toolbar's Step
  Resolution keeps, selecting, deleting and double-clicking steps, Tie and Split, mute, the parameter lane's velocity
  and probability, the toolbar's menus and Double Length, 12 Steps dropping a step at 14 from a 16-step lane and undo
  restoring it, Add Lane and melodic mode; New Melodic Pattern for a plain part, the pattern menu choosing, duplicating
  and converting; Open Pattern Editor and the Edit menu's entries; the inspector's show/hide toggle and collapsing
  sections, Add Every and Nudge on the selected lane, Euclidean and its rotation, rotation on a drawn lane with its
  velocities and a wheel gesture as one undo step, the inspector's scroll across answers, selected steps on two lanes
  with Nudge twice, Randomize and Density, drum Randomization, melodic Shapes, Randomization, Voices adding and
  removing, Variation with undo, Density, a step drawn right after a generator and a field change while one is out,
  each through `pattern.generate`; moving and copying steps by dragging, the clipboard's cut, copy, paste and
  duplicate, ties drawn at a step's end and cut with the scissors, dragging a tie left of its step's start, a click on
  a step's end without a drag where narrow cells make the whole cell the handle, cutting the clicked or the selected
  ties, a plain click on one of several selected steps, Alt pressed or released during a drag, moving, copying and
  pasting across drum rows, duplicating a tie past its span, copying a lane to a shorter one, pasting a tie in mono
  mode at the cell clicked in the context menu, Apply and Remove Legato on a selection and in mono mode, step input's
  toolbar button, click, arrows, Delete, Shift+Right and a shorter Number of Steps wrapping the cursor, the keys and
  Edit menu commands acting only with the pattern editor's focus and reaching it in the lower zone, the step lane's
  and step's context menus with Copy Steps to Lane, Rename (also an unnamed lane keeping its name empty), Sort Lanes by
  Pitch, Double Step Resolution of Step Lane, Remove Step Lane, clearing lanes and patterns and Duplicate, and
  Randomize Parameter with its range per parameter and selected steps. It also audits the editor, its inspector, its
  parameter lane, its context menus and all four other menus in pseudo mode.
