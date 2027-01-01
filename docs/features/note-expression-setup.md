# Note expression setup of a track

A MIDI or instrument track's settings for its notes' per-note expression ([note-expression.md](note-expression.md)),
which the inspector's Note Expression section edits (#1513, reference manual pp. 1300-1302): its bypass, the input
assignments of the expressions, each with its value range, which expressions the editors show and in which colors.
They belong to the track and are saved with the project.

## In the engine

`noteExpression.set` changes them (MCP `noteExpression_set`, Lua `gnubase.noteExpression.set`), one undo step, "Change
note expression setup"; what a call leaves out stays as it was. `project.get` lists them as the channel's
`noteExpression`, `{bypass, recordMidi, overdub, latchBuffer, inputs, hidden, colors}`, and the project keeps them in
its GNUbase entry (`NoteExpressionSetup`, the channel's `noteExpression` in `src/engine/document/document.h`).

- **Bypass** (p. 1300) plays the track's notes without their expression points: the render snapshot leaves them out
  (`compilePart` in `src/engine/document/rendersnapshot.cpp`), so neither the instrument nor MIDI sends before the
  modifiers get them, nor the MPE initial values that come before a note of a channel whose notes express. The notes
  keep their points, which play again once the bypass is off.
- **Input assignments** (p. 1301): each common or MIDI expression has an input, the MIDI message mapped to it: `none`,
  `pitchBend`, `aftertouch`, `polyPressure` or a controller, `cc0` to `cc127`. And its value range, `min` and `max` in
  the expression's unit and range (`expressionRange`: volume 0-4, tuning -120 to 120 semitones, the others 0-1), the
  whole range by default; `min` above `max` reverses it. `inputs` lists only the expressions that have a message or a
  narrower range, sorted as the expressions are (the seven common kinds, then pitchBend, aftertouch, polyPressure and
  cc0-cc127), and an expression set back to no message and its whole range is no longer listed. `noteExpression.set`
  refuses other tracks, unknown expressions and messages and values out of range, changing nothing; a project file's
  values out of range load clamped, an unknown message as none and an unknown expression not at all.

- **The inspector's Note Expression section** (pp. 1300-1304, `src/ui/inspector.cpp`): its bypass button and a scrolling
  list of the seven common expressions, Pitchbend, Aftertouch, Poly Pressure and CC 0-127 (#2207). Each row has its
  visibility button and its input's short name in the In column (PB, AT, PP or the controller's number). A click selects
  an expression for Parameter Details: Parameter Color, Input (Off, Pitchbend, Aftertouch, Poly Pressure, CC 0-127),
  MIDI Learn and its Max. and Min. Value, in the expression's range. MIDI Learn listens to the MIDI inputs
  (`midi.activityListen`, `midi.activity`) until the next controller, pitch bend, aftertouch or poly pressure the track
  receives, which becomes the selected expression's input: from the inputs among all MIDI inputs (`midi.ports`
  `inAllInputs`) while the track's MIDI input is All MIDI Inputs, else none. It ends when another expression is selected
  or the inspector shows another track. The Global section has the switches Record MIDI as Note Expression, Overdub Note
  Expression and Latch Buffer, and Reset Latch Buffer. Every change is a `noteExpression.set`.
- **Visibility** (p. 1301, #2120, #2207): `hidden` lists the common or MIDI expressions that the key editor doesn't
  show, in the expressions' order, none by default; a call with `hidden` replaces the list. Over a track's notes in the
  key editor and the in-place editors, a hidden expression draws no lines, and the expression editor's Parameter
  Selection lists only the expressions that the selected notes have points of or their tracks show (p. 1309). A change
  of the list emits `noteExpression.changed` besides `channel.changed`, so that the editors read the notes again, which
  they don't after a step of channels only. In the inspector each expression's row has its visibility button. The Global
  section's Show Additional Functions (p. 1302) opens a menu: Show only used Expressions shows only the rows of the
  expressions that the track's notes have points of, which are marked with an asterisk (\*) whether it is on or not;
  Make all Expressions visible empties `hidden`, and Make only edited Expression visible hides all but the selected
  expression.
- **Parameter Color** (p. 1301, #2120, #2207): `colors` lists the common or MIDI expressions that have a color of their
  own, `{type, color}` with the color as `#rrggbb`, in the expressions' order; a call's empty color gives the expression
  the theme's again. The key editor and the in-place editors draw the expression's lines over the notes and in the
  expression editor in it: the themes draw a line as the step's background, which the color replaces
  (`KeyEditor::stepsRml`). A change emits `noteExpression.changed` too, as one of `hidden` does. In the inspector's
  Parameter Details, the selected expression's Color offers Default and the colors of the project's color set
  ([colors.md](colors.md)), and its swatch shows the color; a color no longer in the set is listed by its value. Being
  user data, it is the one color the inspector's and the key editor's code set (`tests/stylerules_tests.cpp`).
- **Load and Save Input Assignment** (pp. 1302, 1304, #2120): `noteExpression.saveInputs` saves a track's input
  assignments as a file at a path, JSON `{inputs}` as `project.get` lists them, and `noteExpression.loadInputs` gives
  a track the file's assignments in place of its own, one undo step ("Load input assignment"), read as a project
  file's are; the bypass, visibility and colors stay. Show Additional Functions' Load Input Assignment... and Save
  Input Assignment... ask for the file (`.neinput`, GNUbase's own JSON, not the reference's format) and run them.
- **MIDI Controller Setup** (pp. 1165, 1302, #2120, #2207): Show Additional Functions' MIDI Controller Setup opens the
  dialog of the controller lanes ([controller-lanes.md](controller-lanes.md), `midi.controllerSetup`). The expression
  list leaves out the CC rows it hides (the user setting `ui.hiddenControllers`), even when their notes have points of
  them; common expressions, pitchbend, aftertouch and poly pressure remain available. Applying the dialog or changing
  the setting from another client updates the list immediately, without changing the track's points, input assignments,
  visibility or colors. Input also lists only the controllers it doesn't hide, and the expression's input when hidden.
- **Live input** (p. 1303): the track's MIDI input plays each assigned message as the expression of the notes the
  input holds on the message's channel, every one of them getting the same value, over the expression's range: the
  message's lowest value plays `min`, its highest `max`. The sequencer turns them into note expression events before
  the inserts above the divider and the sends before the modifiers get the input, in place of the message, which no
  longer plays (`MidiSequencer::assignExpression`, `src/engine/audio/sequencer.cpp`); one message can play several
  expressions, and a message with no note held plays nothing. The track records the input with them, so they record
  into the notes it records as their expression points (#1515). The bypass leaves the input's expression out of what
  plays, MPE input's too, but not out of what records.

- **Recording** (pp. 1302, 1316, #1515): what the input plays of an assigned message records into the notes that sound
  as their expression points, as MPE input does, and not as controller events; every note held on the message's channel
  gets the value, while poly pressure addresses only its key's held note. MIDI expression kinds play as ordinary MIDI
  after following their note through the track's modifiers, channel and drum output; the bypass suppresses playback but
  keeps the recorded points.

- **Record MIDI as Note Exp.** (`recordMidi`, p. 1302, #1515): a message that no expression has as its input is taken as
  the expression of its own MIDI kind, over that kind's range, while a note is held on its channel, live and in
  recordings. Without a note it stays an ordinary message, so nothing is lost. Controllers that are no expression of a
  note always do: bank select (0, 32), data entry and the parameter numbers (6, 38, 96 to 101), the pedals that hold
  notes (sustain 64, sostenuto 66, hold 2 69) and the channel mode messages (120 to 127).

- **Overdub Note Exp.** (`overdub`, p. 1307, #1515): recording on the track records only the assigned messages, as the
  expression of the notes that its parts play there, on whatever channel the message comes; poly pressure reaches its
  key's notes. Notes and other messages play but aren't recorded. In each note an expression's new points replace the
  old ones from the first to the last new one; a note's release phase takes them too (p. 1314). Muted and locked parts
  keep theirs. One undo step, "Record"; a recording that finds no note changes nothing. Meanwhile the messages play on
  the notes that sound, beside the notes' own points.
  - The sequencer keeps such messages for the recorder (`MidiSequencer::overdubbed`), apart from the track's input,
    which they leave as assigned messages always do. The recorder hands them to `recording.add` as the track's `overdub`
    (`MidiTakeBuilder::overdub`), which finds the notes and changes them through `note.replaceExpression`.
    The notes are compared with it where the track's delay played them (#2930, [playback.md](playback.md)).
  - MIDI sends before the modifiers don't play what is overdubbed until it is recorded, and an MPE port's expression,
    which belongs to the notes played on it, isn't overdubbed.

- **Latch Buffer** (`latchBuffer`, pp. 1307-1308, #1515): keeps the latest value of each assigned expression that the
  track received, also while the transport stands, but not poly pressure's, which is one key's. While the track
  overdubs, the notes that start get these values in place of their own points of these expressions, in playback and in
  the recording, up to the recording's end. `noteExpression.resetLatchBuffer` (Reset Latch Buffer) empties it, and so
  does the end of each lap of a recorded cycle, also while recording is punched out. The sequencer and the recorder each
  keep the buffer from the same events, which include the resets.

- **Convert to Note Expression** (p. 1316, #1515): `noteExpression.convert` turns a part's controller events whose
  message the setup assigns into points of the notes that sound at them on their channel, over the expression's range,
  including MIDI expression kinds, and removes them from the part, one undo step ("Convert to note expression"). Poly
  pressure converts only into notes of its key. An event that no note sounds at goes to the notes there that ended last
  before it, which get a release phase up to it ([note-expression.md](note-expression.md)), so that nothing is lost; one
  before every note stays. With `recordMidi` the messages without an assignment convert into their own MIDI kinds, those
  that recording takes. MIDI > Note Expression > Convert to Note Expression
  (`midi.convertToNoteExpression`, `src/app/appmidifunctions.cpp`) runs it on the parts the MIDI menu's functions take:
  an editor's (those with selected notes, else all it edits) or the project window's selected ones, several in one undo
  step.

`tests/noteexpression_tests.cpp` checks `noteExpression.set` with `project.get`, what a call leaves out, an expression
back at its default leaving the list, saving and loading, undo, the refusals and a file's values loaded clamped, and
that a bypassed track's note plays without its expression and plays it again with the bypass off, and that the input
plays a controller assigned to two expressions as the expression of the notes it holds, with and without the bypass,
records an assigned controller into the notes that sound, and that `noteExpression.convert` turns a part's assigned
controllers into its notes' points, those after a note into its release phase, leaves the others and those before every
note, and undoes in one step. It also checks the release phase in playback, through cuts, glue and saving; Record MIDI
as Note Expression live, recorded and converted; overdubbing with what it replaces, plays and leaves alone,
`recording.add` with overdubbed points, muted and locked parts; and the latch buffer set before a recording, its reset
by the command, the switch and the cycle's end. `tests/noteexpression_ui_tests.cpp` checks Convert to Note Expression in
the MIDI menu on an editor's two parts; the Global section's switches and Reset Latch Buffer; Parameter Selection and
the lines over the notes without the hidden expressions but those a note uses; and the inspector's visibility buttons,
the used expression's asterisk, Show Additional Functions' items with Load and Save Input Assignment through the file
dialog, MIDI Controller Setup and Input without the controllers it hides, and Parameter Color with its swatch; and the
key editor's lines in an expression's color. The engine tests check `hidden` and `colors` with their order, what a call
leaves out, `noteExpression.changed`, saving, loading and undo, and an input assignment saved as a file and loaded into
another track, and the files that `noteExpression.loadInputs` refuses. The MIDI input-assignment tests cover every
controller and pitch bend, aftertouch and poly pressure through project files, input-assignment files and undo; live
MIDI messages and recording with and without bypass; matching channels and poly pressure keys; reversed conversion
ranges, unmatched controllers kept and conversion undo. The MIDI-menu test converts the four MIDI expression families as
well as a common expression, on two parts in one undo step. Visibility and colors are checked for all 138 kinds through
a saved project and undo. The UI tests cover all CC row labels and representative MIDI rows' visibility, Parameter
Color, poly pressure input and In abbreviation, MIDI value range, Controller Setup adding rows, settings changes hiding
rows even when used, used asterisks and global visibility actions. The overlay and expression editor tests cover MIDI
Parameter Colors and visibility too. `tests/inspector_tests.cpp` also checks MIDI Learn assigning poly pressure to a
MIDI expression row and its In column.

## Not yet

- Overdubbing only into the selected notes: the reference manual has the user deselect the notes first so that all take
  the messages (p. 1307), and GNUbase's recording always takes all.
