# Rule editor and input transformers

Rule-based MIDI transforming (#178, reference manual pp. 1392-1423 and the track input transformer, pp. 1097-1099):
rules find MIDI events and change, copy or remove them, in MIDI parts (the rule editor) or in what a track's MIDI
input plays (the input transformers). A preset library holds named rules for both.

- **Rules** (`src/engine/midi/logical.h`) are filter lines, a function and action lines. They see an event as its type
  (note, poly pressure, controller, program change, aftertouch, pitch bend), its MIDI channel (1 to 16), its subtype and
  main value in MIDI 1.0's range (a note's pitch and velocity, poly pressure's pitch and pressure, a controller's number
  and value, a program change's program, aftertouch's pressure as the subtype, pitch bend's low and high 7 bits), its
  secondary value (a note's note-off velocity) and its position and length, in ticks of 480 to a quarter note from the
  project's start, as the reference shows them, so a preset means the same in every project. SysEx isn't seen.
  Registered (RPN) and assignable (NRPN) controllers (#737) are two more types, seen in parts as the subtype
  (parameter number, 0-16383) and the main value (their 14-bit value, 0-16383), which stay in those ranges instead of
  127; in parts they turn into each other, not into other events. Live input has none: the input transformers see only
  plain control changes, and a control change that a rule would turn into one stays as it is. The transformer MIDI
  effect sees them as events of their own too, one event each, not the four control changes (101 and 100, 99 and 98,
  6, 38) they play as when the track's events leave its sequencer; so its rules can change a number or a value, or
  turn one into a control change or another event, though not a control change into one.
  - **Filter lines** each test a target: equal, unequal, bigger, bigger or equal, less, less or equal, inside or outside
    a range (parameters 1 and 2, both included in the range) and, for the subtype, note is equal to (the same pitch
    class in any octave); the type is equal or unequal to a type; and the property is set or not set, which tests one of
    the event's flags by name (reference manual pp. 1411, 1415): `isMuted`, which a note's own Mute or a muted part
    makes, and `isQuantized`, which quantizing moved the event, and for notes `hasArticulation`, which has an attribute
    of its track's articulation map, and `hasExpression`, which has note expression points. `isQuantized`,
    `hasArticulation` and `hasExpression` are ours: the reference manual names only Inside NoteExp and Is valid VST 3
    for parts and events (pp. 1434-1435), which are not yet. The rule editor reads the properties out of the part its
    events are in, so a property line is the rule editor's; live input has none. A last event line reads a place in the
    run, not a value of the event (pp. 1411, 1415): its condition, every other event, finds every x-th of the events
    that reach the line, x its parameter 2, and its parameter 1 names the counter it reads (`eventCounter`). Each last
    event line has a counter of its own, and it counts only the events that reach it: the lines before it in its And
    group let an event through or stop it, and the lines are read from left to right, stopping at the first one that
    doesn't hold. So `Type is Note` and then `every 2nd event` finds every second note of the run, over any number of
    parts, since controllers never reach the line, while a last event line before `Type is Note` counts every event,
    controllers among them: the order of the lines matters. In an Or each side counts on its own, and a side after an
    Or is read even when the one before it holds, so what it counts doesn't depend on the others. The run goes through
    the events in the order they sound, over all the parts a command names (our reading: the manual doesn't say): by
    position, then by the place of the event's track in the track list, then by the position and id of the part it is
    in, then in the part's own order, where notes go by position, then pitch, then id, and controllers by position, then
    id, and a note comes before a controller that starts where it does. Live input is in no run that a command applies,
    so the input transformers count from when the module is switched on or its rules change, one counter for each line,
    over the live events that reach it in the order they come (our reading: the manual doesn't say). The engine makes
    those counters when it publishes the modules, off the audio thread, and a module whose rules change or that is
    switched off and on counts from 1 again; the counters allocate nothing and take no lock on the audio thread.
    Positions also test where the event lies in the
    project (#3375, reference manual pp. 1414-1415): inside or outside a bar range (parameters 1 and 2 as offsets into
    the event's own bar), before or beyond the cursor, inside or outside the locators, inside the track loop of the
    part's track, exactly where the cycle starts and ends, and inside the cycle marker the command names (`marker`, a
    cycle marker; the project window's selected one, or none, which finds nothing). Time bases other than ticks convert
    a position or a length into seconds, samples or frames with the project's tempo, sample rate and frame rate, so a
    line's parameters are in the base it names (`timeBase`, `ticks` unless a line says otherwise); lengths read them
    the same way. The position conditions that need the transport are the project rules' too, read by the same
    `midi::matchesTime`, and a context without the project's maps reads every base in ticks. Lines join with and or or,
    and binding more tightly than or, and up to three brackets open before and close after each line; brackets must
    match and nest at most three deep. No lines find every event.
  - **Functions:** delete (the input transformer's Filter), transform (found events change by the actions), insert
    (changed copies are added beside the events found), insert exclusive (found events change, the others go) and, in
    the rule editor only, select (finds and changes nothing). The rule editor also has copy, which leaves the events
    where they are and puts the changed copies into a part of their own, and extract to track and extract to lanes,
    which change the events they find and move them into a part of their own (#3375, p. 1419). One new track right below
    the events' track (copy, extract to track), or one new lane of their own track after its highest (extract to lanes),
    takes every part of a track that something was found in (pp. 1419-1420). Each new part lies where the one it came
    from does and is as long, in that track's time base, shows its name and plays what it plays: its transpose and
    velocity, its root key, its global transposition, its mute and its color; the new track takes its track's drum map,
    articulation map and name list. `midi.applyRules` returns the parts it added as `added`.
  - **Action lines** change a target in order, each from what the ones before left: add, subtract, multiply by, divide
    by (by 0 leaves the value), round by (to the nearest multiple), set random values between and set relative random
    values between (whole numbers in the range, either way round), set to fixed value, use subtype (main value only),
    use main value (subtype only), mirror around parameter 1 (subtype and main value), transpose to scale (subtype only:
    the closest pitch of the scale with root parameter 1 and the scale type of parameter 2, the lower one on a tie, as
    MIDI > Transpose Setup's scale correction finds it), add length (position only) and move to cursor (position only:
    the transport's cursor, p. 1422). The type can only be set to a fixed type. After the actions, a note whose pitch
    left 0 to 127 is deleted, as the transformer MIDI effect deletes it; velocities stay from 1 to 127, other values
    from 0 to 127, channels from 1 to 16, and positions the actions changed from 0 and lengths they changed from 1 tick
    (a note shorter than a tick keeps its length otherwise). Positions and lengths stay finite after every action, and
    in parts stop at the longest project (`longestProjectTicks`). Random values come from a generator seeded per
    command, so the same seed gives the same values on every platform; a command without `seed` takes a new one
    (`nextLogicalSeed`, counting from a random value when GNUbase starts), so that each Apply of Humanize gives new
    values, in every session (#1143).
  - JSON (`toJson`, `logicalRulesFromJson`, `logicalRulesSchema`): `{filters: [{open, target, condition, parameter1,
    parameter2, close, join, timeBase}], function, actions: [{target, operation, parameter1, parameter2}]}` with names
    in camel case (`mainValue`, `insideRange`, `insertExclusive`, `setRelativeRandom`); a type is its name (`"note"`), a
    scale type too (`"major"`).
- **Rule editor:** `midi.applyRules` applies rules, or a preset by name, to the notes of MIDI parts (all, or those
  given) and, without a note selection, to their controllers, pressure, pitch bend and program changes, in one undo
  step. Values the rules don't change keep their full resolution (a velocity left alone stays as precise as it was).
  Events don't move before their part's start; in parts, notes don't turn into other events or the other way round:
  an event whose type the rules change that way stays as it is, and insert adds no copy of it. Insert's copies get
  new ids. `midi.findByRules` returns the notes and controllers the filters find
  and changes nothing, which is what select does; `midi.applyRules` refuses select.
- **Input transformers:** a MIDI or instrument track's `inputTransformer` in `channel.set` and `project.get`, `{mode,
  modules}`: off, track (the track's own up to four modules) or project (the project's modules, set with
  `midi.setInputTransformer`, part of the project and its undo, in `project.get`'s `inputTransformer`). Each module is
  `{on, rules}`; the modules that are on change, in order, what the track's MIDI input plays (`midi.inject` and the MIDI
  thru), before it plays and records it. Both are saved in GNUbase's entry of the project file. The audio engine runs
  them on the audio thread (`processors::InputTransformerProcessor`, made on the command thread when a track first
  has rules and kept with the track from then on, while the rules come with each render snapshot), on buffers
  allocated beforehand.
  - **Live events** (`processors::LogicalStage`): rules see note-ons; a note-off, and the poly pressure of a held note
    that the rules don't find, go where its note-on went, so a note ends where it sounds even when the rules changed in
    between or insert played it twice. A note-on that became another kind of event loses its note-off. A controller or
    other event turned into a note plays a note-on for a main value above 0 and a note-off for 0, so a sustain pedal can
    play a bass drum; the note plays once while it is held, however the pedal moves, and counts as a held note. Where
    two held notes play one note (two keys transposed onto one pitch, a key and the pedal), it plays once and ends with
    the last of them. Note-offs and pedal releases take the places of other events in a full buffer, and a note-on that
    doesn't fit is left out with its note-off, so that inserts in several modules can't leave notes hanging unless more
    notes end in one block than a block holds (1024 events). This holds for input transformers and the transformer
    effect alike, as both play through `LogicalStage`.
  - **The transformer MIDI effect** (#135, [midi-effects.md](midi-effects.md)) is a rule of this kind with a fixed shape
    (type is note and a range of pitch, velocity or channel; one action or delete) and plays through the same
    `LogicalStage`.
- **Presets** belong to the user, as quantize presets do ([quantize.md](quantize.md)): `midiRules.presets` lists the
  factory presets, named by category (`Init`, `Delete/Short notes`, `Transform/Octave up`, `Transform/Aftertouch to
  modulation`, `Input/Sustain pedal to bass drum` and more), and the user's, each with its rules. The user's are user
  settings, `midi-rule-presets.json` in the settings folder (`logicalPresetsFormat()`), saved with
  `midiRules.savePreset` and removed with `midiRules.removePreset`; factory names can't be taken. Each change starts
  from the file as it is then, so GNUbase processes on one settings folder keep each other's presets. A preset this
  GNUbase can't read is skipped with a problem in `midiRules.presets` and stays in the file. One library serves the rule
  editor and the input transformers; input transformers refuse select, and position and length in filters and actions,
  since live events have neither. The MIDI editors' Focus menu applies a user preset's filters to their list, with
  `midi.findByRules` ([list-editor.md](list-editor.md), reference manual p. 1250).

## In the UI

MIDI > Rule Editor... (`midi.ruleEditor`) opens the rule editor (`resources/ui/rule-editor.rml`) for what the MIDI
functions work on ([midi-functions.md](midi-functions.md)): an editor's selected notes, or the selected MIDI parts. The
rule editor, the input transformers and the project rule editor share the document, whose Lua keeps its state in one
table, so one of them is open at a time in all windows (`AppUi::openOnce`). Project > Project Input Transformer...
(`project.inputTransformer`) opens the same document for the project's modules, with a Module list (1 to 4) and its On
switch; the inspector's Input Transformer, Open Panel..., opens it for the project's modules or, in track mode, as Track
Input Transformer for the track's own ([inspector.md](inspector.md)). A module keeps its edits while another one shows,
and OK sets every module edited (`midi.setInputTransformer`, or `channel.set` `inputTransformer` for the track's). The
input transformers' Edit button shows and hides the Event Target Filters and Event Transform Actions sections, which
start hidden (pp. 1098, 1395); the function stays visible. The document shows the presets through a field that opens the
presets browser (#3375, `resources/ui/presets-browser.rml`, p. 1406): the presets as a tree, the user's and the factory
ones, each preset under the folder of its category (the part of its name before the last `/`, so a user saving
`Mine/Slow` makes the folder `Mine`), with a search that narrows the tree to the presets whose name or category holds
the text, Expand All and Collapse All, and Show User Presets Location, which opens the settings folder that the file
`midiRules.presets` names. A double click on a preset is its OK, which hands it on or runs it. The preset chosen shows
in the field, its rules in the lines below and its name in the name field, and an asterisk after the field shows while
the lines differ from it (p. 1395). The input transformers' browser leaves out the presets they can't apply: those that
select, copy or extract, or have position or length in a line (#969). The document also shows the filter lines
(brackets, target, condition, parameters, base, and/or), the function (Filter instead of Delete for the input
transformer, which has neither Select nor the functions that make parts) and the action lines. A position's condition
list also offers the conditions that need the transport, and a position or a length line has a base (`ticks`, `seconds`,
`samples` or `frames`); the conditions that test a zone or the transport show no parameters but a bar range's two. A
last event line has its one condition and its counter, and the number of events as its parameter 2, which starts at 2
for a line that comes from another target (the engine refuses a number below 1). Insert adds a line,
Remove removes the lines whose check box is on, or the last one; a type or scale parameter is a drop-down list. Save
Preset saves what it shows under the name in the name field. Apply runs `midi.applyRules`, or for select shows how many
events `midi.findByRules` found; the input transformer's OK sets its modules. A value that isn't a number, or rules the
engine refuses, keep the dialog open with the message; for a value that isn't a number the module shown stays too, and
for rules the engine refuses the module it names shows (its messages say `modules[i]`, from 0). Choosing another module
puts that module's preset into its field (#1143).

MIDI > Apply Rule Preset... (`midi.applyRulePreset`) opens the same browser without the rule editor and runs
the preset chosen on what the MIDI functions work on, in one undo step (p. 1408); a preset whose function is select
shows how many events it found instead, as the rule editor's Apply does. The rule editor and the browser run rules
through `resources/ui/rule-apply.lua`, so the two cannot drift apart.

## Not yet

Filter targets beyond the event's values (Context Variable, the score editor's voices and
staves); the properties Inside NoteExp and Is valid VST 3 (pp. 1434-1435), which the project rules don't have either;
the operations for note expression, VST 3 values, the score editor and loop range ramps; the function Deselect, and
select changing an editor's selection; type changes between notes and other events in parts; dragging events into the
filter list; Save Changes as Preset in the presets browser, which the rule editor's Save Preset does instead;
renaming, deleting and moving user presets, which the manual leaves to the folder the browser opens (pp. 1395, 1408),
while ours are all in one file, so the folder doesn't help; the input transformer's resizable sections.

## Checks

`tests/logical_tests.cpp`: filter conditions, and before or, nested brackets; the property target with every property of
an event set and not set, the rules JSON that refuses a property line's other conditions, an unknown property and the
property in an action, and `midi.applyRules` finding a muted part's events, a note's own Mute and the others, a
quantized note beside one that isn't, a note's articulation and its note expression points, a controller that
quantizing moved with its note, and the commands' descriptions naming the two conditions and the four properties; the
last event target with every other event, a line that counts only the events that reach it (the notes after a type
line, and every event with the line first), the two sides of an Or counting on their own, `midi.applyRules` over the
parts in the order they sound (four notes made in the order 3, 1, 4, 2, two parts that overlap in time with controllers
in the first, and two parts given in the wrong order, which count as if given in the right one, and two parts of one
track with an event at the same position, which go by their position and id) and the lines the rules JSON refuses (a
condition, an unknown counter, a number below 1, the target in an action), and the input transformers that refuse it;
the positions and lengths in every time base, the bar ranges on a 4/4 and a 5/4 bar, the cursor, the
locators, the track loop and the selected marker, and the rules JSON that refuses a condition on the wrong target or a
base on another target; every operation, Move to Cursor among them, the value ranges and repeatable random values;
every factory preset round-tripping through JSON and the rules JSON refuses; `midi.applyRules` with presets and rules
(delete, transform, positions, insert, insert exclusive, copy and the two extracts to a new track and a new lane, one of
each for all the parts of a track that something was found in, with their controllers, at the position of the part they
came from and as long after a tempo change or at 130 BPM, with its transpose, velocity, root key, global transposition,
mute and color and its track's drum map, articulation map and name list, and one undo step, a note selection, pitches
leaving the range, seeds), on controllers with type changes, `midi.findByRules` and undo, and its positions in seconds,
samples and frames, before and beyond the cursor, inside and outside the locators, in a bar range and inside the cycle
marker it names; the preset library (listing, saving, removing, the file in the settings folder, a preset that can't be
read); input transformers in track and project mode through `midi.inject` and `midi.capture` (note-offs following
their note-ons while the rules change, modules in order, filter, insert, insert exclusive, a sustain pedal playing a
bass drum, a last event line counting the live events the lines before it let through and counting from 1 again once the
rules change or the module is switched off and on), undo, saving and loading, and what `channel.set` refuses;
the rule editor finding, changing, retyping and
deleting registered and assignable controllers with their 14-bit values, and an input transformer leaving an event that
a rule would turn into one as it is; an input transformer inserting past its buffers' capacity ending every note it
plays; fresh seeds, very short notes, positions at the longest project and refused type changes (#966); the module that
`midi.setInputTransformer`'s message names (#1143); the rule commands' descriptions naming the bracket depth (#1203).
`tests/midieffects_tests.cpp`'s golden files check that the transformer effect plays as before.
`tests/rtcheck_tests.cpp` runs input transformers without allocating. `tests/midirules_ui_tests.cpp` drives MIDI > Rule
Editor (a factory preset, lines put together, Remove, select, a value that isn't a number, the asterisk, Save Preset),
Project > Project Input Transformer (its preset list, modules keeping their edits, OK setting a module's edits while
another one shows, the module the engine refuses showing with its message, the name field following the module) and the
inspector's Input Transformer (modes, Open Panel..., the track's modules, a value that isn't a number and the module
`channel.set` refuses showing with its message) in the app with `ui::Automation`, and the input transformers' Edit
button showing and hiding the filters and actions.
`tests/presetsbrowser_ui_tests.cpp` drives the presets browser: the two roots and a preset's folder, Expand All and
Collapse All, the search by name and by category, the preset chosen coming into the rule editor with its rules, a user
preset in the folder its name makes, Show User Presets Location, MIDI > Apply Rule Preset running a preset,
the input transformer's browser leaving out what it can't apply, and no untranslated text in pseudo mode.
`tests/ruleeditor_ui_tests.cpp` has the rule editor's last event line with its one condition and its event counter,
which deletes every other note of a part, and Move to Cursor, whose action line has no parameters of its own and moves
the part's notes to the transport's cursor.
