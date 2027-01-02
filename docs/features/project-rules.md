# Project rule editor

Rule-based search and replace in the project window (#179, reference manual pp. 1424-1445): rules find tracks, parts
and events and delete, change, select or deselect them, with key commands that run before and after. A preset library
holds named rules, as the MIDI rules have one ([midi-rules.md](midi-rules.md)).

- **Rules** (`src/engine/document/projectrules.h`) are filter lines, a function, action lines and pre and post
  commands. They see the project's tracks from top to bottom, then its audio and MIDI parts, audio events and markers,
  and then each track's automation tracks and their points. Positions and lengths are in ticks of 480 to a quarter note
  from the project's start, as the MIDI rules have them.
  - **Filter lines** test a target: the media type (audio, MIDI for MIDI and instrument tracks and parts, automation for
    automation tracks and their points, marker, tempo, signature, arranger, transpose, chord, group, effect, VCA;
    folders, ruler tracks and standalone instrument returns have none) and the container type (folder, track, part,
    event) with equal, unequal or all types; the name (an audio event's own, or else its clip's, and an automation
    track's parameter's, as the manual's example searches it, p. 1438: the name the track list gives the lane, from its
    channel's parameters, so Volume, Send 1 level, a plugin's parameter's name, or Controller 7 for a MIDI track's) and
    the color name (the name the
    project's colors give the element's color, a part's or event's own or else its track's) with equal, unequal,
    contains and contains not, case sensitive; the position and length with the numeric conditions of the MIDI rules
    (tracks have neither, so they never match, and an automation point has where it lies and no length); and a property
    with is set or is not set: is muted (a track's channel or a folder's own mute, a part, an event), is selected and
    parent is selected (by the ids the command is given as `selected`: the project window's selection of tracks, parts,
    events and markers), is empty (tracks without events, parts or markers, folders without tracks, parts without
    notes, controllers or events), is hidden (track visibility), has track version (tracks with more than one version,
    pp. 1434-1435, which the track version indicator marks, p. 232), follows chord track and is disabled. A track's
    automation lane is an automation track, in the container type track, and its points are events of their own; a
    bus's lanes are no tracks, so the rules leave them out. A last event line reads a place in the run, not a value of
    an element (pp. 1397, 1411, 1415): its condition, every other event, is true for every x-th of the elements that
    reach it, x its parameter 2, and its parameter 1 names the counter it reads (`eventCounter`). Each line has a
    counter of its own, counting from 1 with each call, over the elements in the order the rules find them; the lines
    before it in its And group let an element through or stop it, and the lines are read from left to right, stopping
    at the first one that doesn't hold (our reading: the manual doesn't say how the project rules count). Brackets and
    and/or work as in the MIDI rules, through the same reader (`midi::evaluateLines`).
  - **Position conditions and time bases** are the MIDI rules' (#3375, reference manual p. 1436): a position tests
    inside or outside a bar range (parameters 1 and 2 as offsets into the element's own bar), before or beyond the
    cursor, inside or outside the locators, inside the track loop of the part's track, exactly where the cycle starts
    and ends, or inside the cycle marker the command names (`marker`, the project window's selected one); a length tests
    the numeric conditions, converting from where the element starts, so a tempo change in between counts. A position or
    a length line names its time base (`timeBase`: `ticks`, `seconds`, `samples` or `frames`), which `midi::matchesTime`
    reads with the project's tempo, signatures, sample rate and frame rate.
  - **Functions:** delete, transform, select and deselect. Select and deselect change nothing: the UI selects what was
    found, or deselects everything.
  - **Action lines** change, in order: position and length (add, subtract, multiply by, divide by, round by, random,
    relative random, fixed value, and a position's move to cursor, which sets it to the transport's cursor (p. 1443);
    each result stops at plus or minus the longest project, `time::g_maxPosition` samples, so that its ticks fit at any
    sample rate a project can have; it stops at the project's start when it is applied, where a cycle marker keeps its
    length, as a part does, and a cycle marker stays at least one sample long), name (replace, append, prepend, generate
    name: text and a number counting up from parameter 2 over the elements that are renamed, so locked parts and events
    take none, replace search string, erase before, erase after, erase the first or last character; a renamed audio
    event gets a name of its own), track operations (mute, solo, record, monitor, hide track, read, write: on, off or
    toggle, mute and solo of a folder without a group channel with its own buttons, hide track the project window's
    hidden tracks, which trackVisibility.set sets, folder: open, close or toggle, and read and write the reading of
    every automation lane of a track and its Write Automation, which automationLane.set and track.set set as the track
    list's Read and Write buttons do, nothing on a track without lanes or without a channel; time domain: musical,
    linear or toggle; a marker track's markers that move too take their positions in its new time domain) and color (a
    project color's name or `#rrggbb`, the next or previous project color), and trim (the values of the automation
    points of volume and send level lanes, in dB: add, subtract and set to fixed value, which the volume's increment and
    decrement in dB are too, their parameter 1 the step; a value stops at the parameter's range, from the project's
    minimum to its maximum volume, and a point at silence (-infinity) stays where it is. The points of the other lanes
    are found but left as they are, and the result says how many of them there are, in `unchanged`, as it does the
    locked tracks' points it finds and leaves alone. Trim has those five operations only: the others change no value,
    so the rules are refused. Trim changes the curve that a lane plays, not its trim curve, pp. 1441-1443).
  - **Pre and post commands:** up to four key commands each ([key-commands.md](key-commands.md)), engine or UI
    commands with parameters, kept with the rules and their presets. The UI runs them before and after the rules.
  - JSON (`toJson`, `projectRulesFromJson`, `projectRulesSchema`): `{filters: [{open, target, condition, parameter1,
    parameter2, close, join}], function, actions: [{target, operation, parameter1, parameter2}], pre: [{command,
    parameters}], post}`; parameter 1 is text for the text targets. Brackets must match and nest at most three deep,
    as the MIDI rules' do (#1143).
- **Commands:** `project.applyRules` applies rules, or a preset by name, in one undo step, through the commands that
  make such changes (`event.move`, `event.resize`, `event.set`, `event.remove`, `track.set`, `track.remove`,
  `channel.set`, `marker.set`, `marker.remove`, `automationLane.set`), so their checks and events are the same. Hiding
  tracks is the exception: it is the project window's setting (`trackVisibility.set`), whose own undo is Undo
  Visibility Change (`trackVisibility.undoVisibility`, p. 456), and the undo of the edit leaves the hidden tracks as
  they are, as it leaves the folded folders that Folder sets (`trackLayout.set`) folded or open. A found
  folder takes its tracks with it; locked parts and events stay on the tracks that stay, and so do a locked track's
  automation tracks and their points; an audio event inside a found
  audio part goes with the part, and an audio part that moves takes its events along. The active marker track is
  removed after the other marker tracks, so that no marker track that goes is activated in passing. `seed` makes random
  values repeatable; without it each call takes a new one, as `midi.applyRules` does. `project.findByRules` returns
  what the filters find (`tracks`, `events` for parts and audio events, `markers`) and changes nothing;
  `project.applyRules` refuses select and deselect. `event.set` renames parts (`name`) for the name actions.
  - **Locks inside audio parts** reach both ways, for delete and transform alike, so that a rule never changes what
    is locked (a lock guards against moving or editing by accident, reference manual p. 276): the events in a locked
    audio part stay as they are, found or not, and an audio part that holds a locked event neither goes, moves nor
    gets shorter (a part plays only what lies inside it), while it may get longer, its name and color change and the
    unlocked events found in it go or move alone. The
    rules are stricter here than `event.remove` and `event.move`, which refuse only locked items themselves: they
    remove or move a part with its locked events, and an event in a locked part on its own.
- **Presets** belong to the user: `projectRules.presets` lists the factory presets (`Init`, `Delete/Empty parts`,
  `Select/MIDI parts`, `Transform/Number the selected tracks` and more) and the user's, kept in
  `project-rule-presets.json` in the settings folder; `projectRules.savePreset` and `projectRules.removePreset` change
  them. The library (`src/engine/rulepresets.h`) is the MIDI rules' one, made generic: each change starts from the file
  as it is then, and presets this GNUbase can't read are skipped with a problem and stay in the file.

## In the UI

Project > Project Rule Editor... (`project.ruleEditor`) opens the rule editor document (`resources/ui/rule-editor.rml`)
for the project: the preset's field, filter lines, function, action lines and the pre and post commands, one command
name per field. Its lists offer every target and operation the rules have, so that a preset comes back as it went in
(#3375): the media types include automation, the targets the last event with its counter and x, and Trim has its five
operations, the target changing the operation list. Its field opens the presets browser (#3375, `resources/ui/presets-browser.rml`, pp. 1425-1426), with the
project rule presets as a tree, the user's and the factory ones, each preset under the folder of its category (the part
of its name before the last `/`), a search that narrows the tree to the presets whose name or category holds the text,
Expand All, Collapse All and Show User Presets Location, which opens the settings folder that the file
`projectRules.presets` names. A double click on a preset is its OK, which hands it to the rule editor or, in the Apply
Preset menus, runs it. Apply runs the pre commands with `gnubase.ui.command`, then `project.applyRules` (select and
deselect: `project.findByRules`, and the track list and the event display select what was found), then the post
commands, and closes; the browser runs a preset the same way, through `resources/ui/rule-apply.lua`, which the rule
editor uses too.

Project > Apply Project Rule Preset... (`project.applyRulePreset`) opens the browser without the rule editor
and runs the preset chosen on what the project window selects (p. 1426). The project window selects events or markers,
so found markers are selected when the rules find no parts or audio events, and Deselect deselects markers too. The
track list's, the event display's and the markers' selection go to the rules as `selected`.

## Not yet

Selecting parts or audio events together with markers, as long as the project window selects one or the other, and
selecting automation tracks and their points in the project window, which the rules find and return but the window shows
nothing of; a bus's automation lanes, which are no tracks; arranger, transpose, tempo, signature and chord events and
video and scale events; the properties Inside NoteExp and Is valid VST 3; EQ, inserts and sends bypass, insert and send
slots, Lanes Active, Connect Input and Output; Output Name; key commands for presets and Save Changes as Preset in the
presets browser, which the rule editor's Save Preset does instead; renaming, deleting and moving user presets, which the
manual leaves to the folder the browser opens (pp. 1395, 1408), while ours are all in one file, so the folder doesn't
help; dragging commands between the pre and post lists and a command browser.

## Checks

`tests/projectrules_tests.cpp`: every factory preset round-tripping through JSON with pre and post commands, and the
rules JSON refuses (brackets nesting too deep among it, a condition that needs the transport on a length, a time base
on a name, an operation its target has not, a folder operation other than open, close or toggle), which the commands'
descriptions name; `project.findByRules` on every filter target, brackets, properties and the selection, the positions
in seconds, samples and frames, the bar ranges, before and beyond the cursor, inside and outside the locators and
inside the cycle marker the command names; `project.applyRules` moving, resizing, renaming and coloring parts and
markers, track names, mute, solo, time domain and colors, Folder closing, opening and switching the folders found, Read
switching every automation lane of the tracks found and Write their Write Automation, also in one rule, where Write on
turns the reading on and Read off turns it off again, and in the order the lines have, where Read off and then Write on
ends with the lanes reading and Write on and then Read toggle turns them off, the automation media type's filters
(media type, name, position, is selected, parent is selected), the automation tracks' names as the channel's parameters
have them (a strip parameter's, a built-in insert's and a send's, and Controller 7 for a MIDI track's), deleting points
and an automation track with its points in one undo step, a locked track's automation staying as it is (its tracks and
its points), a rule that finds a track with its points removing them with it, moving the points found, trimming the
points of volume lanes in dB at their range's ends, leaving a point at silence alone and counting a locked track's
points as unchanged, the operations that change no value refused on trim (multiply by, divide by, round by and the
randoms), a last event line counting the elements that reach it and going from left to right, delete with
folders, locked
parts, audio parts that hold locked events (kept in place and as long, their unlocked events deleted and moved alone),
locked audio parts keeping their events and the active marker track last, generated names without gaps, new random
values without a seed, positions and lengths at the longest project, also on a linear track and at the lowest sample
rate, cycle markers made zero long on musical and linear tracks, at the lowest sample rate, at a tempo change and at 1
BPM, cycle markers moved before the start keeping their length, markers moved while their track changes its time domain
both ways, and repeatable random values, Move to Cursor moving the parts and the markers found to the cursor, folding
folders taking no undo step of its own, Hide Track hiding and showing the tracks found, which is the project window's
setting and so no undo step: the undo of the edit leaves the hidden tracks as they are, while Undo Visibility Change
(`trackVisibility.undoVisibility`) shows them again; `event.set` renaming parts; the preset library (listing, saving,
removing, the file in the settings folder, a preset that can't be read).
`tests/projectrules_ui_tests.cpp` drives Project > Project Rule Editor in the app with `ui::Automation`, selecting parts
and markers, moving them to the cursor and hiding a track, and opening the factory preset "Volume automation of the
selected tracks 3 dB down" as it is, which the editor's lists offer, applying it to a track's volume lane's points and
checking that no event moved and that the last event target's counter and x show; `tests/presetsbrowser_ui_tests.cpp`
drives Project > Apply Project Rule Preset.
